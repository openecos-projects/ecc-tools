// SPDX-License-Identifier: MulanPSL-2.0

#include "design/geometry/DesignInstanceSpatialIndex.h"

#include <algorithm>
#include <limits>
#include <mutex>
#include <optional>
#include <unordered_map>

#include "design/DesignStore.h"
#include "design/geometry/SpatialRTree.h"
#include "library/cell_master/model/CellMasterComponents.h"

namespace eccdb {

std::optional<Rect> placedInstanceBounds(const LibraryRegistry& library, const DesignInstance& instance) noexcept
{
  switch (instance.placement_status) {
    case DesignPlacementStatus::kPlaced:
    case DesignPlacementStatus::kFixed:
    case DesignPlacementStatus::kCover:
      break;
    default:
      return std::nullopt;
  }
  const auto* master = library.registry().try_get<const LibraryCellMaster>(instance.master.entity());
  if (!master)
    return std::nullopt;
  const bool rotated = isQuarterTurnOrientation(instance.orientation);
  // DEF placement is the normalized lower-left corner of the oriented master.
  const auto x = instance.origin.x + static_cast<int64_t>(rotated ? master->height : master->width);
  const auto y = instance.origin.y + static_cast<int64_t>(rotated ? master->width : master->height);
  return Rect{instance.origin.x, instance.origin.y, static_cast<int32_t>(std::min<int64_t>(x, INT32_MAX)),
              static_cast<int32_t>(std::min<int64_t>(y, INT32_MAX))};
}

struct DesignInstanceSpatialIndex::Snapshot
{
  using Tree = detail::SpatialRTree<DesignInstanceId>;
  uint64_t epoch = 0;
  Tree tree;
  std::unordered_map<uint64_t, Rect> boxes;
};

DesignInstanceSpatialIndex::DesignInstanceSpatialIndex(const DesignStore& design) noexcept : _design(design)
{
}
DesignInstanceSpatialIndex::~DesignInstanceSpatialIndex() = default;

void DesignInstanceSpatialIndex::markChanged(DesignInstanceId id) noexcept
{
  std::unique_lock lock(_mutex);
  if (!id || _pending_count == _pending.size()) {
    _snapshot.reset();
    _pending_count = 0;
  } else if (_snapshot) {
    _pending[_pending_count++] = id;
  }
}

std::shared_lock<std::shared_mutex> DesignInstanceSpatialIndex::readCurrent() const
{
  const auto& registry = _design.designRegistry();
  const auto epoch = registry.instancesEpoch();
  for (;;) {
    std::shared_lock read(_mutex);
    if (_snapshot && _snapshot->epoch == epoch)
      return read;
    read.unlock();
    std::unique_lock write(_mutex);
    if (_snapshot && _snapshot->epoch == epoch)
      continue;

    const auto& instances = registry.registry();
    const auto& library = _design.libraryRegistry();
    if (!_snapshot) {
      auto next = std::make_unique<Snapshot>();
      const auto view = instances.view<const DesignInstance>();
      std::vector<Snapshot::Tree::value_type> values;
      values.reserve(view.size_hint());
      next->boxes.reserve(view.size_hint());
      for (const auto entity : view) {
        if (const auto box = placedInstanceBounds(library, view.get<const DesignInstance>(entity))) {
          values.emplace_back(detail::spatialBox(*box), DesignInstanceId{entity});
          next->boxes.emplace(DesignInstanceId{entity}.packed(), *box);
        }
      }
      next->tree = Snapshot::Tree(values.begin(), values.end());
      _snapshot = std::move(next);
    } else {
      try {
        for (std::size_t i = 0; i < _pending_count; ++i) {
          const auto id = _pending[i];
          const auto previous = _snapshot->boxes.find(id.packed());
          if (previous != _snapshot->boxes.end()) {
            _snapshot->tree.remove({detail::spatialBox(previous->second), id});
            _snapshot->boxes.erase(previous);
          }
          if (!instances.valid(id.entity()))
            continue;
          const auto* instance = instances.try_get<const DesignInstance>(id.entity());
          if (!instance)
            continue;
          if (const auto box = placedInstanceBounds(library, *instance)) {
            _snapshot->tree.insert({detail::spatialBox(*box), id});
            _snapshot->boxes.emplace(id.packed(), *box);
          }
        }
      } catch (...) {
        _snapshot.reset();
        _pending_count = 0;
        throw;
      }
    }
    _snapshot->epoch = epoch;
    _pending_count = 0;
  }
}

void DesignInstanceSpatialIndex::prepare() const
{
  const auto read = readCurrent();
}

std::vector<DesignInstanceId> DesignInstanceSpatialIndex::queryInstances(Rect box) const
{
  return queryInstancesPrefix(box, std::numeric_limits<std::size_t>::max()).handles;
}

SpatialQueryPrefix<DesignInstanceId> DesignInstanceSpatialIndex::queryInstancesPrefix(Rect box, std::size_t max_candidates,
                                                                                      const std::atomic<bool>* cancel) const
{
  SpatialQueryPrefix<DesignInstanceId> result;
  result.cancelled = detail::spatialQueryCancelled(cancel);
  if (result.cancelled || !box.isValid())
    return result;
  const auto read = readCurrent();
  result.cancelled = detail::spatialQueryCancelled(cancel);
  if (result.cancelled)
    return result;
  const auto& tree = _snapshot->tree;
  for (auto it = tree.qbegin(boost::geometry::index::intersects(detail::spatialBox(box))); it != tree.qend(); ++it) {
    if (result.handles.size() % detail::kSpatialCancelInterval == 0 && detail::spatialQueryCancelled(cancel)) {
      result.cancelled = true;
      break;
    }
    if (result.handles.size() == max_candidates) {
      result.truncated = true;
      break;
    }
    result.handles.push_back(it->second);
  }
  std::sort(result.handles.begin(), result.handles.end(), [](auto a, auto b) { return a.packed() < b.packed(); });
  return result;
}

}  // namespace eccdb

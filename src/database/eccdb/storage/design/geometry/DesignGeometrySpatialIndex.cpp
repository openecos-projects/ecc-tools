// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences; Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

#include "design/geometry/DesignGeometrySpatialIndex.h"

#include <array>
#include <boost/iterator/transform_iterator.hpp>
#include <mutex>
#include <unordered_map>
#include <unordered_set>

#include "design/DesignStore.h"
#include "design/geometry/SpatialRTree.h"

namespace eccdb {

namespace {

constexpr Rect kEmptyBounds{1, 1, 0, 0};

bool isVia(GeometryShapeKind kind) noexcept
{
  return kind == GeometryShapeKind::kVia || kind == GeometryShapeKind::kNetVia || kind == GeometryShapeKind::kPinVia;
}

void sortHandles(std::vector<ShapeHandle>& ids)
{
  std::sort(ids.begin(), ids.end(), [](ShapeHandle a, ShapeHandle b) { return a.packed() < b.packed(); });
}

}  // namespace

struct DesignGeometrySpatialIndex::Entry : GeometrySpatialRecord
{
  DesignNetId net;
  DesignWireId wire;
  GeometryOwner owner;
};

struct DesignGeometrySpatialIndex::LayerSpatialSlot
{
  using RTree = detail::SpatialRTree<std::size_t>;

  struct LayerRTreeSnapshot
  {
    uint64_t epoch;
    RTree tree;
  };

  // The directory read lock protects the contiguous records. Only snapshot
  // construction and publication take the layer lock.
  std::vector<Entry> records;
  Rect bbox = kEmptyBounds;
  uint64_t epoch = 1;
  mutable std::shared_mutex mutex;
  mutable std::shared_ptr<const LayerRTreeSnapshot> snapshot;

  [[nodiscard]] std::shared_ptr<const LayerRTreeSnapshot> tree(bool build) const
  {
    if (!build) {
      std::shared_lock lock(mutex, std::try_to_lock);
      return lock ? snapshot : nullptr;
    }
    {
      std::shared_lock lock(mutex);
      if (snapshot)
        return snapshot;
    }
    std::unique_lock lock(mutex);
    if (!snapshot) {
      struct ValueFor
      {
        const Entry* base;
        RTree::value_type operator()(const Entry& entry) const
        {
          return {detail::spatialBox(entry.bounds), static_cast<std::size_t>(&entry - base)};
        }
      };
      const ValueFor value{records.data()};
      snapshot = std::make_shared<const LayerRTreeSnapshot>(LayerRTreeSnapshot{
          epoch, RTree(boost::make_transform_iterator(records.begin(), value), boost::make_transform_iterator(records.end(), value))});
    }
    return snapshot;
  }

  void changed()
  {
    std::unique_lock lock(mutex);
    ++epoch;
    snapshot.reset();
  }

  template <class Visitor>
  bool visit(Rect box, Visitor&& visitor) const
  {
    if (box.contains(bbox)) {
      for (const auto& record : records) {
        if (!visitor(record))
          return false;
      }
    } else {
      const auto current = tree(true);
      const auto& index = current->tree;
      for (auto it = index.qbegin(boost::geometry::index::intersects(detail::spatialBox(box))); it != index.qend(); ++it) {
        if (!visitor(records[it->second]))
          return false;
      }
    }
    return true;
  }
};

struct DesignGeometrySpatialIndex::Directory
{
  struct Location
  {
    LayerSpatialSlot* slot;
    std::size_t index;
  };

  uint64_t epoch = 0;
  std::unordered_map<uint64_t, LayerSpatialSlot> layers;
  // The legacy broad-phase API uses one union box per via. Layer queries
  // use the physical layer records below and never build this tree.
  LayerSpatialSlot canonical_vias;
  std::unordered_map<uint64_t, Location> locations;
  std::unordered_multimap<uint64_t, Location> via_layers;
  std::unordered_set<uint64_t> removed_slots;

  static Location push(LayerSpatialSlot& slot, Entry entry)
  {
    const Location location{&slot, slot.records.size()};
    slot.records.push_back(std::move(entry));
    slot.bbox = slot.bbox.united(slot.records.back().bounds);
    return location;
  }

  void append(Entry entry, const DesignGeometryStorage& geometry, bool edited = false)
  {
    const auto id = entry.id.packed();
    auto& slot = isVia(entry.kind) ? canonical_vias : layers[entry.layer];
    locations.emplace(id, push(slot, entry));
    if (edited)
      slot.changed();
    if (!isVia(entry.kind))
      return;

    for (const auto& [layer, bounds] : geometry.viaLayerEnvelopes(entry.id)) {
      auto& physical_slot = layers[layer];
      entry.layer = layer;
      entry.bounds = bounds;
      via_layers.emplace(id, push(physical_slot, entry));
      if (edited)
        physical_slot.changed();
    }
  }

  template <class Locate>
  static void erase(Location location, Locate&& locate)
  {
    const auto [slot, index] = location;
    auto& records = slot->records;
    const auto old = records[index].bounds;
    if (index != records.size() - 1) {
      records[index] = std::move(records.back());
      locate(records[index]).index = index;
    }
    records.pop_back();
    if (old.ll_x == slot->bbox.ll_x || old.ll_y == slot->bbox.ll_y || old.ur_x == slot->bbox.ur_x || old.ur_y == slot->bbox.ur_y) {
      slot->bbox = kEmptyBounds;
      for (const auto& record : records)
        slot->bbox = slot->bbox.united(record.bounds);
    }
    slot->changed();
  }

  bool erase(ShapeId id)
  {
    const auto found = locations.find(id.packed());
    if (found == locations.end())
      return false;
    const auto locateEntry = [&](const Entry& entry, LayerSpatialSlot* slot) -> Location& {
      if (slot == &canonical_vias || !isVia(entry.kind))
        return locations.at(entry.id.packed());
      const auto [begin, end] = via_layers.equal_range(entry.id.packed());
      const auto layer = std::find_if(begin, end, [&](const auto& value) { return value.second.slot == slot; });
      return layer->second;
    };
    const auto remove
        = [&](Location location) { erase(location, [&](const Entry& entry) -> Location& { return locateEntry(entry, location.slot); }); };
    remove(found->second);
    locations.erase(found);
    const auto [begin, end] = via_layers.equal_range(id.packed());
    for (auto it = begin; it != end; ++it)
      remove(it->second);
    via_layers.erase(begin, end);
    return true;
  }
};

class DesignGeometrySpatialIndex::CompiledFilter
{
 public:
  explicit CompiledFilter(const GeometryQueryFilter& filter) : _filter(filter)
  {
    const auto design_via_bit = uint32_t{1} << static_cast<uint32_t>(GeometryOwnerDomain::kDesignVia);
    for (const auto& clause : _filter.kind_owner_masks) {
      if (clause.second == design_via_bit) _explicitly_requested_local_via_kinds |= clause.first;
      for (uint32_t owner_bit = 0; owner_bit < _accepted_kinds_by_owner.size(); ++owner_bit) {
        if ((clause.second & (uint32_t{1} << owner_bit)) != 0) {
          _accepted_kinds_by_owner[owner_bit] |= clause.first;
        }
      }
    }
  }

  [[nodiscard]] bool accepts(const Entry& entry) const noexcept
  {
    const auto kind_bit = uint32_t{1} << static_cast<uint32_t>(entry.kind);
    // Via-definition coordinates are local templates, not placed layout.
    // An exact DesignVia-only clause is an explicit request; broad aggregate
    // GUI masks must not accidentally expose template geometry.
    if (entry.owner.domain == GeometryOwnerDomain::kDesignVia && !_filter.include_local_vias
        && _filter.owner_domain != GeometryOwnerDomain::kDesignVia
        && (_explicitly_requested_local_via_kinds & kind_bit) == 0) {
      return false;
    }
    // A VIA owns geometry on multiple layers. It is a spatial candidate for
    // a layer-filtered payload query; expansion applies the exact layer test.
    if (!_filter.acceptsLayer(entry.layer) && !isVia(entry.kind))
      return false;
    if (!_filter.kind_owner_masks.empty()) {
      const auto owner_bit = static_cast<uint32_t>(entry.owner.domain);
      if (owner_bit >= _accepted_kinds_by_owner.size()
          || (_accepted_kinds_by_owner[owner_bit] & kind_bit) == 0) {
        return false;
      }
    }
    if (_filter.kind_mask != UINT32_MAX) {
      const auto bit = static_cast<uint32_t>(entry.kind);
      if (bit >= 32u || (_filter.kind_mask & (uint32_t{1} << bit)) == 0) return false;
    }
    if (_filter.owner_domain != GeometryOwnerDomain::kNone && entry.owner.domain != _filter.owner_domain) return false;
    if (_filter.owner != GeometryQueryFilter::kUnspecified && entry.owner.value != _filter.owner) return false;
    if (_filter.net != GeometryQueryFilter::kUnspecified && static_cast<uint64_t>(entry.net.packed()) != _filter.net) return false;
    if (_filter.wire != GeometryQueryFilter::kUnspecified && static_cast<uint64_t>(entry.wire.packed()) != _filter.wire) return false;
    return true;
  }

 private:
  const GeometryQueryFilter& _filter;
  uint32_t _explicitly_requested_local_via_kinds = 0;
  std::array<uint32_t, 32> _accepted_kinds_by_owner{};
};

DesignGeometrySpatialIndex::DesignGeometrySpatialIndex(const DesignStore& design) noexcept : _design(design)
{
}
DesignGeometrySpatialIndex::~DesignGeometrySpatialIndex() = default;

void DesignGeometrySpatialIndex::invalidate() noexcept
{
  std::unique_lock lock(_directory_mutex);
  _directory.reset();
}

std::shared_lock<std::shared_mutex> DesignGeometrySpatialIndex::readDirectory() const
{
  for (;;) {
    const auto& geometry = _design.geometryStorage();
    const auto epoch = geometry.geometryEpoch();
    std::shared_lock read(_directory_mutex);
    if (_directory && _directory->epoch == epoch)
      return read;
    read.unlock();

    std::unique_lock write(_directory_mutex);
    if (_directory && _directory->epoch == epoch)
      continue;
    auto next = std::make_unique<Directory>();
    const auto view = geometry.registry().registry().view<const GeometryShape>();
    next->locations.reserve(view.size());
    for (const auto entity : view)
      next->append(entryFor(ShapeId{entity}), geometry);
    const auto& routing = _design.routingStorage();
    for (const auto wire : routing.wires()) {
      const auto net = routing.wire(wire).net;
      routing.forEachShape(wire, [&](ShapeHandle id, const DesignRouteShape& route, const DesignRouteShapeAttributes*) {
        next->append(
            Entry{{id, geometry.boundsUncached(id), routeShapeKind(route), route.layer.packed()}, net, wire, designWireOwner(wire)},
            geometry);
      });
    }
    next->epoch = epoch;
    _directory = std::move(next);
  }
}

void DesignGeometrySpatialIndex::prepare() const
{
  const auto read = readDirectory();
}

void DesignGeometrySpatialIndex::rebuild() const
{
  const auto read = readDirectory();
  for (const auto& [layer, slot] : _directory->layers) {
    if (!slot.records.empty())
      static_cast<void>(slot.tree(true));
  }
  if (!_directory->canonical_vias.records.empty())
    static_cast<void>(_directory->canonical_vias.tree(true));
}

bool DesignGeometrySpatialIndex::isBuilt() const
{
  return indexedEpoch() != 0;
}

uint64_t DesignGeometrySpatialIndex::indexedEpoch() const
{
  std::shared_lock lock(_directory_mutex);
  return _directory ? _directory->epoch : 0;
}

std::size_t DesignGeometrySpatialIndex::indexedShapeCount() const
{
  std::shared_lock lock(_directory_mutex);
  return _directory ? _directory->locations.size() : 0;
}

std::size_t DesignGeometrySpatialIndex::pendingRestoreSlotCount() const
{
  std::shared_lock lock(_directory_mutex);
  return _directory ? _directory->removed_slots.size() : 0;
}

std::size_t DesignGeometrySpatialIndex::builtLayerCount() const
{
  std::shared_lock lock(_directory_mutex);
  if (!_directory || _directory->epoch != _design.geometryStorage().geometryEpoch())
    return 0;
  return std::count_if(_directory->layers.begin(), _directory->layers.end(),
                       [](const auto& layer) { return bool(layer.second.tree(false)); });
}

std::optional<Rect> DesignGeometrySpatialIndex::bounds(ShapeId id) const
{
  const auto read = readDirectory();
  const auto found = _directory->locations.find(id.packed());
  if (found == _directory->locations.end())
    return std::nullopt;
  return found->second.slot->records[found->second.index].bounds;
}

DesignGeometrySpatialIndex::Entry DesignGeometrySpatialIndex::entryFor(ShapeId id) const
{
  const auto& geometry = _design.geometryStorage();
  const auto& metadata = geometry.metadata(id);
  Entry entry{
      {id, geometry.boundsUncached(id), metadata.kind, metadata.layer ? metadata.layer.packed() : geometry.effectiveLayer(id).packed()},
      {},
      {},
      metadata.owner};
  const auto entity = static_cast<DesignEntity>(metadata.owner.value);
  switch (metadata.owner.domain) {
    case GeometryOwnerDomain::kDesignWire:
      entry.wire = DesignWireId{entity};
      entry.net = _design.routingStorage().wire(entry.wire).net;
      break;
    case GeometryOwnerDomain::kDesignNet:
    case GeometryOwnerDomain::kDesignGuide:
    case GeometryOwnerDomain::kDesignTrackAssignment: entry.net = DesignNetId{entity}; break;
    case GeometryOwnerDomain::kDesignBlockPin: {
      const auto& pin = _design.netlistStorage().blockPin(DesignBlockPinId{entity});
      const auto& term = _design.netlistStorage().blockTerm(pin.term);
      entry.net = term.net ? term.net : term.special_net;
      break;
    }
    default: break;
  }
  return entry;
}

void DesignGeometrySpatialIndex::applyChange(ShapeId id, Rect, uint64_t previous_epoch) const
{
  std::unique_lock lock(_directory_mutex);
  if (!_directory || _directory->epoch != previous_epoch)
    return;
  auto& directory = *_directory;
  // Invalidate the published epoch first. If allocation fails, the next
  // reader reconstructs the directory from canonical storage.
  directory.epoch = 0;
  if (directory.erase(id))
    directory.removed_slots.insert(id.packed());
  const auto& geometry = _design.geometryStorage();
  if (geometry.contains(id)) {
    directory.append(entryFor(id), geometry, true);
    directory.removed_slots.erase(id.packed());
  }
  directory.epoch = _design.geometryStorage().geometryEpoch();
}

void DesignGeometrySpatialIndex::forgetRemovedSlot(ShapeId id) const noexcept
{
  std::unique_lock lock(_directory_mutex);
  if (_directory)
    _directory->removed_slots.erase(id.packed());
}

template <class Visitor>
bool DesignGeometrySpatialIndex::visit(Rect box, const GeometryQueryFilter& filter, Visitor&& visitor) const
{
  if (!box.isValid())
    return true;
  const auto read = readDirectory();
  for (const auto& [layer, slot] : _directory->layers) {
    if (!filter.acceptsLayer(layer) || !slot.bbox.intersects(box))
      continue;
    if (!slot.visit(box, [&](const Entry& entry) { return isVia(entry.kind) || visitor(entry); }))
      return false;
  }
  const auto& vias = _directory->canonical_vias;
  return !vias.bbox.intersects(box) || vias.visit(box, visitor);
}

std::vector<DesignGeometrySpatialIndex::ShapeId> DesignGeometrySpatialIndex::query(Rect box) const
{
  return query(box, {});
}

std::vector<DesignGeometrySpatialIndex::ShapeId> DesignGeometrySpatialIndex::query(Rect box, const GeometryQueryFilter& filter) const
{
  std::vector<ShapeId> result;
  const CompiledFilter compiled{filter};
  visit(box, filter, [&](const Entry& entry) {
    if (compiled.accepts(entry))
      result.push_back(entry.id);
    return true;
  });
  sortHandles(result);
  return result;
}

std::optional<DesignGeometrySpatialIndex::ShapeId> DesignGeometrySpatialIndex::queryFirst(
    Rect box, const GeometryQueryFilter& filter, const ShapePredicate& predicate) const
{
  std::optional<ShapeId> result;
  const CompiledFilter compiled{filter};
  visit(box, filter, [&](const Entry& entry) {
    if (!compiled.accepts(entry) || (predicate && !predicate(entry.id)))
      return true;
    result = entry.id;
    return false;
  });
  return result;
}

bool DesignGeometrySpatialIndex::any(Rect box, const GeometryQueryFilter& filter, const ShapePredicate& predicate) const
{
  return queryFirst(box, filter, predicate).has_value();
}

std::vector<GeometrySpatialRecord> DesignGeometrySpatialIndex::queryRecords(Rect box) const
{
  std::vector<GeometrySpatialRecord> result;
  visit(box, {}, [&](const Entry& entry) {
    result.push_back(entry);
    return true;
  });
  return result;
}

void DesignGeometrySpatialIndex::forEachLayerRecord(uint64_t layer, const std::function<void(const GeometrySpatialRecord&)>& visitor) const
{
  const auto read = readDirectory();
  if (const auto found = _directory->layers.find(layer); found != _directory->layers.end()) {
    for (const auto& entry : found->second.records)
      visitor(entry);
  }
}

std::vector<DesignGeometrySpatialIndex::ShapeId> DesignGeometrySpatialIndex::queryLayerSample(uint64_t layer, Rect box,
                                                                                              std::size_t max_candidates) const
{
  if (!box.isValid() || max_candidates == 0)
    return {};
  const auto read = readDirectory();
  const auto found = _directory->layers.find(layer);
  if (found == _directory->layers.end() || !found->second.bbox.intersects(box))
    return {};
  const auto& slot = found->second;
  std::vector<ShapeId> result;
  const auto budget = std::min(max_candidates, slot.records.size());
  result.reserve(budget);
  const auto snapshot = slot.tree(false);
  if (snapshot && !box.contains(slot.bbox)) {
    const auto& tree = snapshot->tree;
    for (auto it = tree.qbegin(boost::geometry::index::intersects(detail::spatialBox(box))); it != tree.qend() && result.size() < budget;
         ++it) {
      const auto& record = slot.records[it->second];
      if (record.owner.domain != GeometryOwnerDomain::kDesignVia)
        result.push_back(record.id);
    }
  } else {
    // Select one record from the middle of each stratum, in at most budget
    // probes, even when most of the layer is outside the viewport.
    const auto stride = slot.records.size() / budget;
    const auto remainder = slot.records.size() % budget;
    std::size_t offset = 0;
    for (std::size_t i = 0; i < budget; ++i) {
      const auto width = stride + (i < remainder);
      const auto& record = slot.records[offset + width / 2];
      if (record.owner.domain != GeometryOwnerDomain::kDesignVia && record.bounds.intersects(box)) {
        result.push_back(record.id);
      }
      offset += width;
    }
  }
  sortHandles(result);
  return result;
}

SpatialQueryPrefix<DesignGeometrySpatialIndex::ShapeId> DesignGeometrySpatialIndex::queryLayerPrefix(uint64_t layer, Rect box,
                                                                                                     std::size_t max_candidates,
                                                                                                     const std::atomic<bool>* cancel) const
{
  SpatialQueryPrefix<ShapeId> result;
  result.cancelled = detail::spatialQueryCancelled(cancel);
  if (result.cancelled || !box.isValid())
    return result;
  const auto read = readDirectory();
  const auto found = _directory->layers.find(layer);
  if (found == _directory->layers.end() || !found->second.bbox.intersects(box))
    return result;

  std::size_t examined = 0;
  found->second.visit(box, [&](const Entry& entry) {
    if (examined++ % detail::kSpatialCancelInterval == 0 && detail::spatialQueryCancelled(cancel)) {
      result.cancelled = true;
      return false;
    }
    if (entry.owner.domain == GeometryOwnerDomain::kDesignVia)
      return true;
    if (result.handles.size() == max_candidates) {
      result.truncated = true;
      return false;
    }
    result.handles.push_back(entry.id);
    return true;
  });
  sortHandles(result.handles);
  return result;
}

std::vector<DesignGeometrySpatialIndex::ShapeId> DesignGeometrySpatialIndex::query(DesignNetId net, Rect box) const
{
  GeometryQueryFilter filter;
  filter.net = static_cast<uint64_t>(net.packed());
  return query(box, filter);
}

std::vector<DesignGeometrySpatialIndex::ShapeId> DesignGeometrySpatialIndex::query(DesignWireId wire, Rect box) const
{
  GeometryQueryFilter filter;
  filter.wire = static_cast<uint64_t>(wire.packed());
  return query(box, filter);
}

std::vector<DesignGeometrySpatialIndex::ShapeId> DesignGeometrySpatialIndex::query(GeometryOwner owner, Rect box) const
{
  GeometryQueryFilter filter;
  filter.owner_domain = owner.domain;
  filter.owner = owner.value;
  return query(box, filter);
}

}  // namespace eccdb

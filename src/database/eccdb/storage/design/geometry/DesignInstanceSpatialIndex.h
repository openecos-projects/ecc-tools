// SPDX-License-Identifier: MulanPSL-2.0
#pragma once

#include <array>
#include <memory>
#include <optional>
#include <shared_mutex>

#include "common/GeometryTypes.h"
#include "design/common/DesignTypes.h"
#include "design/geometry/SpatialQuery.h"

namespace eccdb {

class DesignStore;
class LibraryRegistry;
struct DesignInstance;

// Physical master footprint in DEF placement coordinates.
[[nodiscard]] std::optional<Rect> placedInstanceBounds(const LibraryRegistry& library, const DesignInstance& instance) noexcept;

class DesignInstanceSpatialIndex
{
 public:
  explicit DesignInstanceSpatialIndex(const DesignStore& design) noexcept;
  ~DesignInstanceSpatialIndex();

  void prepare() const;
  [[nodiscard]] std::vector<DesignInstanceId> queryInstances(Rect box) const;
  [[nodiscard]] SpatialQueryPrefix<DesignInstanceId> queryInstancesPrefix(Rect box, std::size_t max_candidates,
                                                                          const std::atomic<bool>* cancel = nullptr) const;

 private:
  friend class DesignRegistry;

  struct Snapshot;
  void markChanged(DesignInstanceId id) noexcept;
  [[nodiscard]] std::shared_lock<std::shared_mutex> readCurrent() const;

  const DesignStore& _design;
  mutable std::shared_mutex _mutex;
  mutable std::unique_ptr<Snapshot> _snapshot;
  // Coalesce small edits lazily. Bulk edits can skip the journal and pack
  // directly from the current instance storage on the next query.
  mutable std::array<DesignInstanceId, 256> _pending{};
  mutable std::size_t _pending_count = 0;
};

}  // namespace eccdb

// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences; Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

#pragma once

#include <cstdint>
#include <span>
#include <string>
#include <vector>

#include "context/DatabaseContext.h"
#include "design/netlist/model/NetlistComponents.h"

namespace eccdb {

class DesignStore;

struct InstancePlacement
{
  DesignInstanceId instance;
  Point origin;
  DesignOrientation orientation;
  DesignPlacementStatus status;
};

// Coordinates instance lifecycle changes that span the design netlist,
// connectivity, geometry-cache and pin-access stores.  Read-only instance and
// terminal traversal remains on DesignNetlistStorage; this service owns the
// cross-storage mutation contract.
class InstanceService
{
 public:
  explicit InstanceService(DatabaseContext& context) noexcept;

  [[nodiscard]] DesignInstanceId create(DesignInstance instance, std::span<const Rect> region_bounds = {});
  [[nodiscard]] bool destroy(DesignInstanceId instance);

  // Update the complete instance value. A non-empty region_bounds span or
  // owner vector replaces inline REGION; empty inputs keep installed bounds.
  void update(DesignInstanceId instance, DesignInstance value, std::span<const Rect> region_bounds = {});

  void place(DesignInstanceId instance,
             Point origin,
             DesignOrientation orientation,
             DesignPlacementStatus placement_status);
  // Validate and allocate before publishing any placement in the batch.
  void placeBatch(std::span<const InstancePlacement> placements);
  void move(DesignInstanceId instance, int32_t dx, int32_t dy);
  void rename(DesignInstanceId instance, std::string name);

  // Retarget a compatible master while preserving every Term entity ID and
  // its regular/special Net relation.  Pin-access selections are derived from
  // the old master and are cleared after a successful retarget.
  void swapMasterCompatible(DesignInstanceId instance, LibraryCellMasterId master);
  // Preserve compatible term IDs, otherwise rebuild terms and optionally
  // reattach matching regular and special connections by terminal name.
  void replaceMaster(DesignInstanceId instance, LibraryCellMasterId master, bool preserve_pins = true);

 private:
  friend class PlaceSession;

  // The placement adapter prepares permutations of existing instance pins
  // under the same write guard. Publish them with the placement notification.
  struct PinPermutation
  {
    DesignNetId net;
    DesignNetInstanceTerms pins;
  };
  void placeOrderedBatch(std::span<const InstancePlacement> placements, std::span<PinPermutation> permutations);

  [[nodiscard]] DesignStore& design() const noexcept;
  void ensureInstance(DesignInstanceId instance) const;
  [[nodiscard]] std::vector<DesignNetId> connectedNets(DesignInstanceId instance) const;
  void clearPinAccess(DesignInstanceId instance) const;
  void notifyBefore(DatabaseChangeDomain domains,
                    std::span<const DesignInstanceId> instances,
                    std::span<const DesignNetId> nets) noexcept;
  void notifyAfter(DatabaseChangeDomain domains,
                   std::span<const DesignInstanceId> instances,
                   std::span<const DesignNetId> nets,
                   std::span<const GeometryOwner> replacements = {}) noexcept;

  DatabaseContext& _context;
};

}  // namespace eccdb

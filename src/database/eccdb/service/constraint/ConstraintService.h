// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences; Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

#pragma once

#include <optional>
#include <span>

#include "context/DatabaseContext.h"
#include "design/constraint/model/ConstraintComponents.h"

namespace eccdb {

class DesignStore;

// Coordinates constraint lifecycle operations whose ownership crosses the
// constraint and instance stores. The native constraint storage
// remains the source of truth for individual Region/Group/Blockage payload
// validation; this service owns relationship cleanup and change boundaries.
class ConstraintService
{
 public:
  explicit ConstraintService(DatabaseContext& context) noexcept;

  [[nodiscard]] DesignRegionId createRegion(DesignRegion region);
  void updateRegion(DesignRegionId region, DesignRegion value);
  // Detaches named Region references from Instances and Groups before
  // deleting the Region and its rectangle values.
  [[nodiscard]] bool deleteRegion(DesignRegionId region);

  [[nodiscard]] DesignGroupId createGroup(DesignGroup group);
  void updateGroup(DesignGroupId group, DesignGroup value);
  // Removes the Group entity only. Its member Instances remain unchanged.
  [[nodiscard]] bool deleteGroup(DesignGroupId group);
  void replaceGroupMembers(DesignGroupId group, std::span<const DesignInstanceId> members);
  void assignGroupRegion(DesignGroupId group, std::optional<DesignRegionId> region);

  [[nodiscard]] DesignBlockageId createBlockage(DesignBlockage blockage);
  void updateBlockage(DesignBlockageId blockage, DesignBlockage value);
  // Removes blockage-owned geometry but preserves the referenced Instance.
  [[nodiscard]] bool deleteBlockage(DesignBlockageId blockage);

  // std::nullopt clears the named REGION relationship. A separate clear
  // operation reports whether there was state to remove.
  void assignInstanceRegion(DesignInstanceId instance, std::optional<DesignRegionId> region);
  [[nodiscard]] bool clearInstanceRegion(DesignInstanceId instance);

 private:
  [[nodiscard]] DesignStore& design() const noexcept;
  void ensureRegion(DesignRegionId region) const;
  void ensureGroup(DesignGroupId group) const;
  void ensureBlockage(DesignBlockageId blockage) const;
  void ensureInstance(DesignInstanceId instance) const;
  void notifyBefore(DatabaseChangeDomain domains,
                    std::span<const DesignInstanceId> instances,
                    std::span<const GeometryOwner> replacements = {}) noexcept;
  void notifyAfter(DatabaseChangeDomain domains,
                   std::span<const DesignInstanceId> instances,
                   std::span<const GeometryOwner> replacements = {}) noexcept;

  DatabaseContext& _context;
};

}  // namespace eccdb

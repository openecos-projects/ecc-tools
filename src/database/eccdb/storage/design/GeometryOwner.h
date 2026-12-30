// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences; Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

#pragma once

#include <cstdint>
#include <limits>

namespace eccdb {

enum class GeometryShapeKind : uint8_t
{
  kInvalid,
  kSegment,
  kVia,
  kPatch,
  kPoint,
  kRectangle,
  kPolygon,
  kNetVia,
  kPinVia,
  kBoundary,
  kGuide,
  kTrackAssignment,
  kLibraryVia,
};

enum class GeometryOwnerDomain : uint8_t
{
  kNone,
  kDesignWire,
  kDesignNet,
  kLibraryMaster,
  kTechnologyVia,
  kDesignBlockPin,
  kDesignVia,
  kDesignInstance,
  kDesignRegion,
  kDesignBlockage,
  kDesignFill,
  kDesignDieArea,
  kDesignCoreArea,
  kDesignGuide,
  kDesignTrackAssignment,
};

// Owner identity for change notifications, queries and projections.
// The value is the entity value in the owning business registry.
struct GeometryOwner
{
  GeometryOwnerDomain domain = GeometryOwnerDomain::kNone;
  uint64_t value = std::numeric_limits<uint64_t>::max();

  friend bool operator==(GeometryOwner, GeometryOwner) = default;

  [[nodiscard]] bool valid() const noexcept { return domain != GeometryOwnerDomain::kNone; }

  template <typename Id>
  [[nodiscard]] static GeometryOwner from(GeometryOwnerDomain owner_domain, Id id) noexcept
  {
    return {owner_domain, static_cast<uint64_t>(id.packed())};
  }
};

}  // namespace eccdb

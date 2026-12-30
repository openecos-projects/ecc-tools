// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences; Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

#pragma once

#include <cstdint>
#include <vector>

#include "common/GeometryTypes.h"
#include "design/DesignIds.h"
#include "design/GeometryOwner.h"
#include "tech/TechIds.h"

namespace eccdb {

namespace DesignRouteGuideFlag {
constexpr uint32_t kCongested = 1u << 0;
constexpr uint32_t kJumper = 1u << 1;
constexpr uint32_t kConnectedToTerm = 1u << 2;
}  // namespace DesignRouteGuideFlag

// One ODB dbGuide-like global-routing region. A null via_layer means the
// guide does not carry an explicit layer transition target.
struct DesignRouteGuide
{
  Rect box;
  TechRoutingLayerId layer;
  TechRoutingLayerId via_layer;
  uint32_t flags = 0;

  friend bool operator==(const DesignRouteGuide&, const DesignRouteGuide&) = default;
};

[[nodiscard]] inline GeometryOwner designGuideOwner(DesignNetId id) noexcept
{
  return GeometryOwner::from(GeometryOwnerDomain::kDesignGuide, id);
}

// Optional ordered source values, replaced as a complete net-local result.
struct DesignNetRouteGuides
{
  std::vector<DesignRouteGuide> values;
};

// One ODB dbNetTrack-like result from track assignment. Unlike guides, a
// track can be represented by a horizontal or vertical degenerate box.
struct DesignTrackAssignmentShape
{
  TechRoutingLayerId layer;
  Rect box;

  friend bool operator==(const DesignTrackAssignmentShape&, const DesignTrackAssignmentShape&) = default;
};

[[nodiscard]] inline GeometryOwner designTrackAssignmentOwner(DesignNetId id) noexcept
{
  return GeometryOwner::from(GeometryOwnerDomain::kDesignTrackAssignment, id);
}

// Optional component owned by one DesignNet entity.
struct DesignNetTrackAssignments
{
  std::vector<DesignTrackAssignmentShape> values;
};

}  // namespace eccdb

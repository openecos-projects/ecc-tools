// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences; Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

#pragma once

#include <cstdint>
#include <vector>

#include "common/PlanarGeometry.h"
#include "design/DesignIds.h"
#include "design/GeometryOwner.h"
#include "tech/TechIds.h"

namespace eccdb {

namespace DesignFillFlag {
constexpr uint32_t kOpc = 1u << 0;
constexpr uint32_t kHasMask = 1u << 1;
}  // namespace DesignFillFlag

// DEF 5.8 FILL clause:
//   FILLS count ;
//     - LAYER layerName [ + MASK mask ] [ + OPC ]
//       RECT pt pt ... ;
//   END FILLS
//
// Layer geometry or VIA origins share the MASK and OPC options of one entry.
struct DesignFill
{
  TechLayerId layer;
  uint32_t flags = 0;
  uint32_t mask = 0;
  PlanarGeometry geometry;
  TechViaMasterId tech_via;
  DesignViaId design_via;
  std::vector<Point> origins;
  uint64_t source_order = 0;

  [[nodiscard]] bool isVia() const noexcept { return tech_via || design_via; }
};

[[nodiscard]] inline GeometryOwner designFillOwner(DesignFillId id) noexcept
{
  return GeometryOwner::from(GeometryOwnerDomain::kDesignFill, id);
}

}  // namespace eccdb

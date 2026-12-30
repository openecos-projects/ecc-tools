// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences; Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

#pragma once

#include "tech/via_master/model/ViaMasterComponents.h"

namespace eccdb {

// Write-side layer geometry for one fixed or generated VIA. Storage validates
// layer roles and moves these values onto the owning VIA definition.
struct TechViaMasterShapeInput
{
  TechConductorLayerRef bottom_layer;
  PlanarGeometry bottom_geometry;

  TechCutLayerId cut_layer;
  PlanarGeometry cut_geometry;

  TechConductorLayerRef top_layer;
  PlanarGeometry top_geometry;
};

[[nodiscard]] TechViaGeometry makeViaGeometry(TechViaMasterShapeInput shapes);

}  // namespace eccdb

// ***************************************************************************************
// Copyright (c) 2023-2025 Peng Cheng Laboratory
// Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip
//
// iEDA is licensed under Mulan PSL v2.
// You may obtain a copy of the Mulan PSL v2 at:
// http://license.coscl.org.cn/MulanPSL2
//
// THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
// EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF
// MERCHANTABILITY OR FITNESS FOR A PARTICULAR PURPOSE.
// ***************************************************************************************
/** @file WrapperClockPinAccessChannels.hh
 *  @brief Channel obstruction data and pinched-channel indexing.
 */
#pragma once

#include <cstdint>
#include <vector>

#include "wire/ClockWireTechnology.hh"

namespace icts {

using LayerBoxes = std::vector<std::vector<ClockWireRect>>;

auto intersectObstructionFaces(const LayerBoxes& layers) -> std::vector<ClockWireRect>;

struct MacroRouteObstructions
{
  ClockWireRect bounds;
  LayerBoxes layers;
  int64_t lower_halo = 0;
  int64_t upper_halo = 0;
  int64_t route_halo = 0;
  std::vector<ClockWireRect> saturated_faces;

  auto channelBoxes() -> const std::vector<ClockWireRect>&;
};

// Append open channel slabs between facing macro obstructions within halo reach.
auto appendPinchedChannels(std::vector<MacroRouteObstructions>& macros, bool vertical, std::vector<ClockWireRect>& blocked, bool placement_halo_only) -> void;

}  // namespace icts

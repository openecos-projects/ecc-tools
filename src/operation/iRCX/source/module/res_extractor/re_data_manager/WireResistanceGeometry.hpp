// ***************************************************************************************
// Copyright (c) 2023-2025 Peng Cheng Laboratory
// Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip
//
// iEDA is licensed under Mulan PSL v2.
// You can use this software according to the terms and conditions of the Mulan PSL v2.
// You may obtain a copy of Mulan PSL v2 at:
// http://license.coscl.org.cn/MulanPSL2
//
// THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
// EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT,
// MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
// See the Mulan PSL v2 for more details.
// ***************************************************************************************
#pragma once

#include <cstdint>
#include <span>
#include <utility>
#include <vector>

#include "NetResistanceContext.hpp"
#include "TopoEdge.hpp"
#include "TopoPool.hpp"

namespace ircx {

struct ActiveWireSpans
{
  double segment_start_um = 0.0;
  double segment_end_um = 0.0;
  int32_t seg_lo_dbu = 0;
  int32_t seg_hi_dbu = 0;
  bool touched_stdcell_pin = false;
  bool lo_via_landing = false;
  bool hi_via_landing = false;
  std::vector<std::pair<double, double>> spans_um;
};

// Normalize wire endpoints and clip standard-cell pin pad masks, short
// perpendicular pin bridges, and dangling terminal pin stubs to produce the
// active resistive spans in scaled microns.
ActiveWireSpans computeActiveWireSpans(TopoPool& topo_pool, TopoEdge& edge, const WireEndpoints& endpoints,
                                       std::span<const GTLRectInt> same_layer_stdcell_pins, double dbu_to_scaled_um);

}  // namespace ircx

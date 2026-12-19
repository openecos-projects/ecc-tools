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
//
// See the Mulan PSL v2 for more details.
// ***************************************************************************************
/**
 * @file ClockRouteSegmentRC.hh
 * @author Dawn Li (dawnli619215645@gmail.com)
 * @date 2026-05-19
 * @brief Clock route segment unit RC data used by CTS routing algorithms.
 */

#pragma once

#include <cstdint>
#include <optional>

#include "ClockWireTechnology.hh"

namespace icts {

inline constexpr double kOhmPfToNs = 1e-3;

struct ClockRouteSegmentRc
{
  int32_t dbu_per_um = 0;
  double resistance_per_um_ohm = 0.0;
  double capacitance_per_um_pf = 0.0;
  // Driver capacitance under the selected clock timing coupling convention.
  // The legacy factory retains its grounded one-micron sample; the affine
  // factory supplies the coupled-corner length coefficient (lateral share
  // counted twice) and the separate segment-end contribution.
  double timing_capacitance_per_um_pf = 0.0;
  double capacitance_end_pf = 0.0;
  double timing_capacitance_end_pf = 0.0;
  std::optional<ClockWireCouplingLayer> coupling_layer = std::nullopt;
  double metal_width_um = 0.0;
  std::optional<double> configured_width_um = std::nullopt;

  // For affine-only routing, a lower bound on the landing metal
  // below the selected wire layer. Unknown stacks stay unpriced.
  std::optional<double> access_stack_pf = std::nullopt;

  auto operator==(const ClockRouteSegmentRc& rhs) const -> bool = default;
};

}  // namespace icts

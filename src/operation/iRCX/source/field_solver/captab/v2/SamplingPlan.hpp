// ***************************************************************************************
// Copyright (c) 2023-2025 Peng Cheng Laboratory
// Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip
//
// iEDA is licensed under Mulan PSL v2.
// You can use this software according to the terms and conditions of the Mulan PSL v2.
// You may obtain a copy of the License at:
// http://license.coscl.org.cn/MulanPSL2
//
// THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
// EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT,
// MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
// See the Mulan PSL v2 for more details.
// ***************************************************************************************
#pragma once

#include <cstddef>
#include <vector>

#include "FieldLayer.hpp"
#include "FieldStack.hpp"
#include "v2/CapLibrary.hpp"

namespace ircx::field_solver::v2 {

enum class SamplingPreset
{
  kAccurate,
  kCompact,
  kFast,
};

struct LayerSamplingGrid
{
  std::vector<double> iso_master_widths;
  std::vector<double> side_master_widths;
  std::vector<double> side_gaps;
  std::vector<double> side_neighbor_widths;

  std::vector<std::size_t> joint_w_indices;
  std::vector<std::size_t> joint_g_indices;
  std::vector<std::size_t> joint_wn_indices;
  std::vector<std::size_t> side_w_to_iso_indices;

  // Compact width/gap slices for cross-layer finite conductor pair tensors.
  std::vector<double> pair_widths;
  std::vector<double> pair_side_widths;
  std::vector<double> pair_side_gaps;
  std::vector<double> pair_both_gaps;
};

struct GlobalPairAndScreenAxes
{
  std::vector<double> pair_xi_abs;        // [0 .. xi_max], PCHIP
  std::vector<double> pair_xi_signed;     // [-xi_max .. +xi_max], PCHIP
  std::vector<double> pair_both_xi_abs;   // coarse [0 .. xi_max]
  std::vector<double> retention_cov;      // [0 .. 1]
  std::vector<double> transmission_cov;   // [0 .. 1]
  std::vector<double> pitch_over_h;       // [0.5, 1.5, 4.0]
  std::vector<double> two_screen_cov;     // coarse [0.0, 0.25, 0.5, 0.75]
  std::vector<double> two_screen_align;   // [0.0 (staggered), 0.5, 1.0 (aligned)]
};

LayerSamplingGrid buildLayerSamplingGrid(const FieldLayer& layer, double lateral_window_um, SamplingPreset preset);
GlobalPairAndScreenAxes buildGlobalPairAndScreenAxes(SamplingPreset preset);
bool requires5DJointResidual(const FieldStack& stack, const cap_v2::ContextId& ctx, SamplingPreset preset);

}  // namespace ircx::field_solver::v2

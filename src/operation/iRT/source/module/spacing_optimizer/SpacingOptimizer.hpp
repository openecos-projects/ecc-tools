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
#pragma once

#include <cstdint>
#include <functional>
#include <map>
#include <set>
#include <vector>

#include "PlanarRect.hpp"
#include "Segment.hpp"

#define RTSO (irt::SpacingOptimizer::getInst())

namespace irt {

struct SpacingOptimizerConfig
{
  int32_t max_passes = 2;
  bool enable_half_track = true;
  bool enable_double_track = true;
  int32_t via_keepout_pitches = 3;
  int32_t min_shift_span_pitches = 8;
  int32_t min_jog_gap_pitches = 3;
  int32_t max_coupling_search_pitches = 3;
  double jog_penalty_weight = 0.65;
  bool enable_drc_rollback = true;
  bool skip_existing_violation_nets = true;
  int32_t max_drc_rollback_iterations = 32;
  bool freeze_clock_nets = true;
};

struct SpacingOptimizerStats
{
  int64_t wire_length_before_dbu = 0;
  int64_t wire_length_after_dbu = 0;
  int64_t via_count_before = 0;
  int64_t via_count_after = 0;
  int64_t prl_1p_before_dbu = 0;
  int64_t prl_1p_after_dbu = 0;
  int64_t prl_1p5_after_dbu = 0;
  int64_t prl_1p_long10_before_dbu = 0;
  int64_t prl_1p_long10_after_dbu = 0;
  int64_t prl_1p_long20_before_dbu = 0;
  int64_t prl_1p_long20_after_dbu = 0;
  int64_t shifted_trunks = 0;
  int64_t shifted_subintervals = 0;
  int64_t half_pitch_shifts = 0;
  int64_t full_pitch_shifts = 0;
  int64_t double_pitch_shifts = 0;
  int64_t jogs_added = 0;
  int64_t modified_nets = 0;
  int64_t drc_rollback_nets = 0;
  int64_t drc_before = 0;
  int64_t drc_after = 0;
  bool prl_after_exact = true;  // False when final PRL counters are unavailable (-1).
};

struct SpacingLayerRule
{
  int32_t layer_idx;
  bool is_prefer_h;
  int32_t pitch;
  int32_t min_width;
  int32_t min_prl_spacing;
  int32_t eol_spacing;
  int32_t notch_spacing;
  int32_t manufacture_grid;
  PlanarRect die_rect;
  // A supplied callback must support concurrent reads on different layers.
  std::function<int32_t(int32_t)> prl_spacing_for_width;
  int32_t cut_grid_origin = 0;
  int32_t cut_grid_step = 0;
};

struct SpacingStaticObstacle
{
  int32_t net_idx;
  PlanarRect rect;
  int32_t required_spacing;
};

using SpacingDRCCheckFn
    = std::function<std::vector<std::set<int32_t>>(const std::map<int32_t, std::vector<Segment<LayerCoord>>>& routes, const std::set<int32_t>& modified_nets)>;

class SpacingOptimizer
{
 public:
  static void initInst();
  static SpacingOptimizer& getInst();
  static void destroyInst();

  SpacingOptimizerStats optimize(const SpacingOptimizerConfig& config = {});

  static SpacingOptimizerStats optimizeDetailedRoutes(const std::vector<SpacingLayerRule>& layer_rules,
                                                      const std::map<int32_t, std::vector<SpacingStaticObstacle>>& layer_obstacles,
                                                      const std::set<int32_t>& frozen_nets, std::map<int32_t, std::vector<Segment<LayerCoord>>>& net_result_map,
                                                      const SpacingOptimizerConfig& config = {}, const SpacingDRCCheckFn& drc_check_fn = {});

 private:
  SpacingOptimizer() = default;
  SpacingOptimizer(const SpacingOptimizer&) = delete;
  SpacingOptimizer& operator=(const SpacingOptimizer&) = delete;
};
}

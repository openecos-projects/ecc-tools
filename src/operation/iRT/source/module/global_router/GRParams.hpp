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

namespace irt {

struct GRParams
{
  static constexpr double kInf = 1e18;
  static constexpr double kEpsilon = 1e-6;

  // Default global routing cost parameters.
  static constexpr double kDefaultUnitWireCost = 1.0;
  static constexpr double kDefaultInitialCostWeight = 10.0;
  static constexpr double kDefaultCongestionHotspotRatio = 0.9;
  static constexpr double kDefaultViaBaseCost = 2.0;
  static constexpr double kDefaultViaDemand = 0.5;
  static constexpr double kDefaultLayerBalanceWeight = 8.0;
  static constexpr double kDefaultLayerBalanceStartUtil = 0.55;
  static constexpr double kDefaultLayerBalanceFullUtil = 0.80;
  static constexpr double kDefaultClockLayerBalanceWeight = 5.0;
  static constexpr double kDefaultClockUpperTargetUtil = 0.75;
  static constexpr int32_t kDefaultClockBalanceMinGcells = 4;

  double unit_wire_cost = kDefaultUnitWireCost;
  double initial_cost_weight = kDefaultInitialCostWeight;
  double cost_weight = initial_cost_weight;
  double max_cost_weight = 40.0;
  double congestion_hotspot_ratio = kDefaultCongestionHotspotRatio;
  double via_base_cost = kDefaultViaBaseCost;
  double via_demand = kDefaultViaDemand;
  double maze_wire_length_weight = 0.5;
  double maze_detour_ratio_weight = 10.0;
  double maze_detour_ratio_free = 1.5;
  double maze_detour_ratio_reweight_start = 1.5;
  int32_t maze_detour_ratio_power = 2;
  int32_t max_detour_offset = 4;
  double max_detour_length_ratio = 0.25;
  bool enable_u_pattern = true;
  bool enable_inner_3bend = true;
  int32_t max_inner_3bend_point = 64;
  int32_t max_shift_round = 1;
  double cleanup_detour_ratio = 2.0;
  double cleanup_min_excess_length = 20.0;
  double cleanup_accept_length_ratio = 0.9;
  int32_t cleanup_max_net_num = 2000;
  bool enable_supply_trial = true;
  bool trial_ghost_failed_net = true;
  int32_t trial_smooth_radius = 2;
  double trial_smooth_neighbor_ratio = 0.75;
  double trial_reserve_start_ratio = 0.6;
  bool trial_keep_last_track = true;
};

}  // namespace irt

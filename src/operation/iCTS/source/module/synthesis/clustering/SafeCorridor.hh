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
// EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF
// MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.
//
// See the Mulan PSL v2 for more details.
// ***************************************************************************************

#pragma once

#include <optional>
#include <span>

#include "synthesis/model/RouteEstimator.hh"
#include "synthesis/model/StageTimingModel.hh"

namespace icts::clustering {

auto IsSafeCorridorTrunk(bool has_built, std::span<const ClockLoad> loads) -> bool;
auto ExceedsSafeCorridor(const MasterTiming& master, bool trunk, double wirelength_um) -> bool;
auto NeedsCorridorAlternative(bool no_best, bool all_clean, double overlap_um, double crossing_um, bool corridor_detour) -> bool;
template <typename LegAttempt>
auto NeedsCorridorAlternative(const std::optional<LegAttempt>& best, bool corridor_detour) -> bool
{
  return NeedsCorridorAlternative(!best, best && best->all_clean, best ? best->overlap_um : 0.0, best ? best->crossing_um : 0.0, corridor_detour);
}
struct SafeCorridorPlacement
{
  const MasterTiming& master;
  bool has_built = false;
  std::span<const ClockLoad> loads;
  bool robust = false;
  bool leaf = false;
  double hpwl_um = 0.0;
  double pin_cap_pf = 0.0;
  double min_routed = 0.0;
  double routed_limit = 0.0;
  double cap_limit = 0.0;
  const NetParasitics* route = nullptr;
};
auto SafeCorridorPlacementEligible(const SafeCorridorPlacement& placement) -> bool;
auto CorridorDetourRequiresAlternative(const RouteEstimator& routing, const Point<int>& source, const ClockLoad& load, double min_cell_span_dbu,
                                       double minimum_route_pitch_dbu) -> bool;

}  // namespace icts::clustering

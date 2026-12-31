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

#include "SafeCorridor.hh"

#include <algorithm>
#include <ranges>

namespace icts::clustering {

auto IsSafeCorridorTrunk(bool has_built, std::span<const ClockLoad> loads) -> bool
{
  return has_built || std::ranges::any_of(loads, [](const auto& load) -> bool { return load.kind == LoadKind::kExistingClockBranch; });
}

auto ExceedsSafeCorridor(const MasterTiming& master, bool trunk, double wirelength_um) -> bool
{
  // Hard-trunk fallback may relax the broad closure envelope, but it cannot
  // relax the characterized operating envelope of a built-buffer edge. A
  // route beyond the master's physical reach must be split upstream, while a
  // safe stronger master remains eligible for the same placement.
  return trunk && wirelength_um > master.safe_wirelength_um;
}

auto NeedsCorridorAlternative(bool no_best, bool all_clean, double overlap_um, double crossing_um, bool corridor_detour) -> bool
{
  return no_best || !all_clean || overlap_um > 0.0 || crossing_um > 0.0 || corridor_detour;
}

auto SafeCorridorPlacementEligible(const SafeCorridorPlacement& placement) -> bool
{
  const bool trunk = IsSafeCorridorTrunk(placement.has_built, placement.loads);
  if (placement.robust && placement.hpwl_um > placement.master.wireLimitUm(placement.leaf)) {
    return false;
  }
  if (ExceedsSafeCorridor(placement.master, trunk, placement.hpwl_um)) {
    return false;
  }
  if (placement.min_routed > 0.0 && placement.pin_cap_pf + placement.hpwl_um * placement.min_routed > placement.routed_limit) {
    return false;
  }
  if (placement.route == nullptr || (placement.robust && placement.route->wirelength_um > placement.master.wireLimitUm(placement.leaf))
      || std::max(placement.route->physical_load_pf, placement.route->timing_load_pf) > placement.cap_limit) {
    return false;
  }
  return !ExceedsSafeCorridor(placement.master, trunk, placement.route->wirelength_um);
}

auto CorridorDetourRequiresAlternative(const RouteEstimator& routing, const Point<int>& source, const ClockLoad& load, double min_cell_span_dbu,
                                       double minimum_route_pitch_dbu) -> bool
{
  // A routed leg can be electrically legal while a macro detour consumes
  // most of the available reach. Treat that geometry as a corridor leg so
  // the entry/exit escape candidates are evaluated and a station can be
  // placed on each side of the obstruction. Compact legs with no measured
  // detour retain the original single-net path.
  return routing.detourLowerBound(source, load.access_geom.point) > std::max(min_cell_span_dbu, minimum_route_pitch_dbu);
}

}  // namespace icts::clustering

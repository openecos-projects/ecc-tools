// ***************************************************************************************
// Copyright (c) 2023-2025 Peng Cheng Laboratory
// Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip
// ***************************************************************************************
#include "ClusterSynthesizerHelpers.hh"

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <ranges>
#include <unordered_set>
#include <utility>

#include "config/Config.hh"

namespace icts::clustering {

auto SynthPositive(double value) -> bool
{
  return std::isfinite(value) && value > 0.0;
}

auto SynthNonnegative(double value) -> bool
{
  return std::isfinite(value) && value >= 0.0;
}

auto SynthValidPoint(const Point<int>& point) -> bool
{
  return point.get_x() >= 0 && point.get_y() >= 0;
}

auto SynthValidInput(const ClusterSynthInput& input) -> bool
{
  if (input.root_net == nullptr || input.root_net->get_driver() == nullptr || input.loads.empty() || (!input.timing && input.masters.empty())
      || input.max_fanout < Config::kMinFanout || input.max_fanout > Config::kMaxFanout || !SynthValidPoint(input.source.point)
      || input.source.point != input.root_net->get_driver()->get_location() || !SynthPositive(input.source.cap_limit_pf) || !SynthPositive(input.max_cap_pf)
      || !SynthPositive(input.max_slew_ns) || !SynthNonnegative(input.target_skew_ns) || !std::ranges::all_of(input.source.slew_ns, SynthNonnegative)
      || (input.source.early_slew_ns && !std::ranges::all_of(*input.source.early_slew_ns, SynthNonnegative)) || input.route_rc.dbu_per_um <= 0
      || input.minimum_route_pitch_dbu <= 0.0 || !std::isfinite(input.minimum_route_pitch_dbu)) {
    return false;
  }
  const auto& rc = input.route_rc;
  const std::array coefficients{rc.resistance_per_um_ohm, rc.capacitance_per_um_pf, rc.timing_capacitance_per_um_pf, rc.capacitance_end_pf,
                                rc.timing_capacitance_end_pf};
  if (!std::ranges::all_of(coefficients, SynthNonnegative)) {
    return false;
  }
  const auto valid_obstruction = [](const ClockWireRect& box) -> bool {
    constexpr int lower = std::numeric_limits<int>::min();
    constexpr int upper = std::numeric_limits<int>::max();
    return box.xmin >= lower && box.ymin >= lower && box.xmax <= upper && box.ymax <= upper && box.xmin < box.xmax && box.ymin < box.ymax;
  };
  if (!std::ranges::all_of(input.routeObstructions().horizontal_blocked, valid_obstruction)
      || !std::ranges::all_of(input.routeObstructions().vertical_blocked, valid_obstruction)) {
    return false;
  }
  std::unordered_set<const Pin*> pins;
  std::size_t weight = 0U;
  for (const auto& load : input.loads) {
    if (load.pin == nullptr || load.pin == input.root_net->get_driver() || !pins.insert(load.pin).second || load.kind == LoadKind::kBuiltBuffer
        || !SynthValidPoint(load.access_geom.point) || load.access_geom.point != load.pin->get_location() || !SynthNonnegative(load.pin_cap_pf)
        || !SynthPositive(load.slew_limit_ns) || !std::isfinite(load.arrival_min_ns) || !std::isfinite(load.arrival_max_ns)
        || load.arrival_max_ns < load.arrival_min_ns || load.sink_weight == 0U || load.sink_weight > std::numeric_limits<std::size_t>::max() - weight) {
      return false;
    }
    weight += load.sink_weight;
  }
  return true;
}

auto SynthFailure(std::string reason) -> ClockBuildResult
{
  ClockBuildResult result;
  result.summary.failure_reason = std::move(reason);
  return result;
}

}  // namespace icts::clustering

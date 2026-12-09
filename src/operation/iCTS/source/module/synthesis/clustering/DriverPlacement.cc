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
 * @file DriverPlacement.cc
 * @brief Score legal load-derived anchors and explicit closure points.
 */

#include "DriverPlacement.hh"

#include <algorithm>
#include <cmath>
#include <limits>
#include <numeric>
#include <utility>

namespace icts::clustering {
namespace {

auto terminal(const ClockLoad& load) -> bool
{
  return load.kind == LoadKind::kSinkFF || load.kind == LoadKind::kSinkMacro;
}

auto terminalAt(const LocalLegalization::CellPlacement& pose, const Point<int>& offset) -> Point<int>
{
  return {pose.origin.get_x() + offset.get_x(), pose.origin.get_y() + offset.get_y()};
}

auto median(std::vector<int>& coordinates) -> int
{
  const auto middle = coordinates.begin() + static_cast<std::ptrdiff_t>(coordinates.size() / 2U);
  std::nth_element(coordinates.begin(), middle, coordinates.end());
  return *middle;
}

auto place(const std::shared_ptr<const LocalLegalization::PreparedCellEnvironment>& environment, const DriverAnchor& anchor, const ClockCellGeometry& geometry)
    -> std::optional<LocalLegalization::CellPlacement>
{
  const auto result = LocalLegalization::planCellAnchors({
      .cells = {{.name = "clock_driver", .desired_output = anchor.point, .geometry = geometry}},
      .prepared_environment = environment,
      .additional_reserved_rects = {},
  });
  return result.success ? std::optional{result.placements.front()} : std::nullopt;
}

auto evaluateSite(const DriverMaster& master, const StageTimingModel& timing, const NetParasitics& route, std::span<const ClockLoad> loads,
                  double slew_limit_ns, std::optional<double> built_buffer_wire_slew_limit_ns) -> std::optional<ArrivalWindow>
{
  const auto& cell = master.liberty;
  const auto late_driver = StageTimingModel::evaluateDriver(cell, timing.referenceSlew(), route.timing_load_pf, FastStaAnalysisKind::kLate);
  const auto fallback = std::min(slew_limit_ns, UsableElectricalLimit(cell.output_slew_limit_ns).value_or(slew_limit_ns));
  if (!late_driver || !late_driver->acceptsSlew(master.output_limits.slew_ns, fallback)) {
    return std::nullopt;
  }
  const bool multi_arc = cell.timing_arcs.size() > 1U && std::ranges::none_of(cell.timing_arcs, [](const auto& arc) -> bool { return arc.conditional; });
  if (!multi_arc) {
    return EvaluateNet(*late_driver, *late_driver, route, loads, built_buffer_wire_slew_limit_ns);
  }
  const auto early_driver = StageTimingModel::evaluateDriver(cell, timing.referenceSlew(), route.timing_load_pf, FastStaAnalysisKind::kEarly);
  if (!early_driver || !early_driver->acceptsSlew(master.output_limits.slew_ns, fallback)) {
    return std::nullopt;
  }
  return EvaluateNet(*early_driver, *late_driver, route, loads, built_buffer_wire_slew_limit_ns);
}

}  // namespace

auto MakeDriverAnchors(std::span<const ClockLoad> loads, const RouteEstimator& routing) -> std::vector<DriverAnchor>
{
  if (loads.empty()) {
    return {};
  }
  std::vector<int> xs;
  std::vector<int> ys;
  xs.reserve(loads.size());
  ys.reserve(loads.size());
  double earliest = std::numeric_limits<double>::infinity();
  double latest = -earliest;
  for (const auto& load : loads) {
    xs.push_back(load.access_geom.point.get_x());
    ys.push_back(load.access_geom.point.get_y());
    earliest = std::min(earliest, load.arrival_max_ns);
    latest = std::max(latest, load.arrival_max_ns);
  }
  const Point<int> center(median(xs), median(ys));
  std::vector<DriverAnchor> anchors{{AnchorKind::kMedian, center}};
  if (latest > earliest) {
    double sum_weights = 0.0;
    double x = 0.0;
    double y = 0.0;
    for (const auto& load : loads) {
      const double weight = load.arrival_max_ns - earliest;
      sum_weights += weight;
      x += weight * load.access_geom.point.get_x();
      y += weight * load.access_geom.point.get_y();
    }
    anchors.push_back({AnchorKind::kLateWeighted, {static_cast<int>(std::round(x / sum_weights)), static_cast<int>(std::round(y / sum_weights))}});
  }
  if (const auto escape = routing.escapeAnchor(center, loads); escape && std::ranges::find(anchors, *escape, &DriverAnchor::point) == anchors.end()) {
    anchors.push_back({AnchorKind::kMacroEscape, *escape});
  }
  return anchors;
}

auto EvaluateNet(const DriverTiming& driver, const NetParasitics& route, std::span<const ClockLoad> loads) -> std::optional<ArrivalWindow>
{
  return EvaluateNet(driver, driver, route, loads);
}

auto EvaluateNet(const DriverTiming& early_driver, const DriverTiming& late_driver, const NetParasitics& route, std::span<const ClockLoad> loads,
                 std::optional<double> built_buffer_wire_slew_limit_ns) -> std::optional<ArrivalWindow>
{
  ArrivalWindow window{std::numeric_limits<double>::infinity(), -std::numeric_limits<double>::infinity()};
  const bool separate_early = &early_driver != &late_driver;
  for (std::size_t index = 0U; index < loads.size(); ++index) {
    const auto& load = loads[index];
    const auto within_robust_trunk = [&](const DriverTiming& driver, const EdgeValues& slews) -> bool {
      if (!built_buffer_wire_slew_limit_ns || load.kind != LoadKind::kBuiltBuffer) {
        return true;
      }
      for (std::size_t edge = 0U; edge < slews.size(); ++edge) {
        const double driver_slew = std::max(driver.slew_ns[edge], driver.worst_slew_ns[edge]);
        if (slews[edge] - driver_slew > *built_buffer_wire_slew_limit_ns) {
          return false;
        }
      }
      return true;
    };
    const auto late_timing = StageTimingModel::evaluateChild(late_driver, route.elmore_ns[index], load.receiver_cell);
    if (!load.acceptsSlew(late_timing.worst_slew_ns) || !within_robust_trunk(late_driver, late_timing.worst_slew_ns)) {
      return std::nullopt;
    }
    if (separate_early) {
      const auto early_timing = StageTimingModel::evaluateChild(early_driver, route.elmore_ns[index], load.receiver_cell);
      if (!load.acceptsSlew(early_timing.worst_slew_ns) || !within_robust_trunk(early_driver, early_timing.worst_slew_ns)) {
        return std::nullopt;
      }
      window.min_ns = std::min(window.min_ns, std::ranges::min(early_timing.delay_ns) + load.arrival_min_ns);
    } else {
      window.min_ns = std::min(window.min_ns, std::ranges::min(late_timing.delay_ns) + load.arrival_min_ns);
    }
    window.max_ns = std::max(window.max_ns, std::ranges::max(late_timing.delay_ns) + load.arrival_max_ns);
  }
  return window;
}

DriverPlacement::DriverPlacement(const StageTimingModel& timing, const RouteEstimator& routing, const CellPlacementEnvironment& environment,
                                 const Point<int>& source, double slew_limit_ns, const std::optional<std::vector<int32_t>>& source_layers)
    : _timing(&timing),
      _routing(&routing),
      _environment(LocalLegalization::prepareCellEnvironment(environment)),
      _source(source),
      _source_layers(source_layers),
      _slew_limit_ns(slew_limit_ns)
{
  _masters_by_area.reserve(timing.masters().size());
  for (const auto& master : timing.masters()) {
    _masters_by_area.push_back(&master);
  }
  std::ranges::stable_sort(_masters_by_area,
                           [](const auto* lhs, const auto* rhs) -> bool { return lhs->driver.liberty.area_um2 < rhs->driver.liberty.area_um2; });
}

auto DriverPlacement::select(std::span<const ClockLoad> loads, Polarity upstream_polarity) const -> std::optional<DriverChoice>
{
  const auto anchors = MakeDriverAnchors(loads, *_routing);
  return selectFrom(loads, upstream_polarity, anchors, Selection::kLevel);
}

auto DriverPlacement::selectAt(std::span<const ClockLoad> loads, Polarity upstream_polarity, const Point<int>& point) const -> std::optional<DriverChoice>
{
  const DriverAnchor anchor{AnchorKind::kExplicit, point};
  return selectFrom(loads, upstream_polarity, std::span(&anchor, 1U), Selection::kClosure);
}

auto DriverPlacement::selectRobustAt(std::span<const ClockLoad> loads, Polarity upstream_polarity, const Point<int>& point) const -> std::optional<DriverChoice>
{
  const DriverAnchor anchor{AnchorKind::kExplicit, point};
  return selectWithLimits(loads, upstream_polarity, std::span(&anchor, 1U), Selection::kLevel, true);
}

auto DriverPlacement::certify(const MasterTiming& master, const DriverAnchor& anchor, std::span<const ClockLoad> loads, Polarity polarity, std::size_t weight,
                              bool robust, bool enforce_trunk_slew) const -> std::optional<DriverChoice>
{
  const auto pose = place(_environment, anchor, master.driver.geometry);
  if (!pose) {
    return std::nullopt;
  }
  const auto output = terminalAt(*pose, pose->geometry.output_offset_dbu);
  const auto input = terminalAt(*pose, pose->geometry.input_offset_dbu);
  if (!_routing->outsideObstructions(input) || !_routing->outsideObstructions(output)) {
    return std::nullopt;
  }
  const double cap_limit = LoadConstrainedCap(robust ? master.safe_cap_pf : master.hard_cap_pf, master.driver.output_limits.cap_forced, loads);
  const double slew_limit = robust ? std::min(_timing->robustSlewLimit(), _slew_limit_ns) : _slew_limit_ns;
  if (_routing->pinAccessDetours(output, loads) > 0U) {
    return std::nullopt;
  }
  auto route = _routing->measure(output, loads, master.driver.output_layers);
  if (!route || (robust && route->wirelength_um > master.safe_wirelength_um) || std::max(route->physical_load_pf, route->timing_load_pf) > cap_limit) {
    return std::nullopt;
  }
  // A trunk receiver drives another stage. Check the calibrated stage operating
  // point under a fully occupied neighborhood before relying on a shorter hop.
  if (robust && enforce_trunk_slew && route->fullTrackLoadPf() > cap_limit
      && std::ranges::any_of(loads, [](const auto& load) -> bool { return load.kind == LoadKind::kBuiltBuffer; })) {
    return std::nullopt;
  }
  const std::optional<double> trunk_wire_slew_limit
      = (robust && enforce_trunk_slew) ? std::optional{RobustTrunkWireSlewLimit(_timing->robustSlewLimit())} : std::nullopt;
  const auto window = evaluateSite(master.driver, *_timing, *route, loads, slew_limit, trunk_wire_slew_limit);
  if (!window) {
    return std::nullopt;
  }
  ClockLoad load{
      .kind = LoadKind::kBuiltBuffer,
      .access_geom = {.point = input, .pin_layers = master.driver.input_layers},
      .pin_cap_pf = master.driver.liberty.input_cap_pf,
      .slew_limit_ns = master.safe_input_slew_ns,
      .arrival_min_ns = window->min_ns,
      .arrival_max_ns = window->max_ns,
      .polarity = polarity,
      .sink_weight = weight,
      .receiver_cell = &master.driver.liberty,
      .electrical = master.driver.input_limits,
  };
  return DriverChoice{&master, *pose, anchor.kind, load, output, std::move(*route), 0.0};
}

auto DriverPlacement::minSingleEntryCapFromSource() const -> std::optional<double>
{
  std::optional<double> minimum;
  const DriverAnchor source_anchor{AnchorKind::kExplicit, _source};
  for (const auto* master : _masters_by_area) {
    const auto& cell = master->driver.liberty;
    if (!cell.timing_arc.positive_unate) {
      continue;
    }
    const auto pose = place(_environment, source_anchor, master->driver.geometry);
    if (!pose) {
      continue;
    }
    const auto input = terminalAt(*pose, pose->geometry.input_offset_dbu);
    const ClockLoad load{
        .kind = LoadKind::kBuiltBuffer,
        .access_geom = {.point = input, .pin_layers = master->driver.input_layers},
        .pin_cap_pf = cell.input_cap_pf,
    };
    const auto route = _routing->measure(_source, std::span(&load, 1U), _source_layers);
    if (!route) {
      continue;
    }
    const double cap = std::max(route->physical_load_pf, route->timing_load_pf);
    minimum = minimum ? std::min(*minimum, cap) : cap;
  }
  return minimum;
}

auto DriverPlacement::selectRepeaterAt(const ClockLoad& child, const Point<int>& point, double input_cap_limit_pf, SingleLoadFallback fallback) const
    -> std::optional<DriverChoice>
{
  const DriverAnchor anchor{AnchorKind::kExplicit, point};
  if (auto choice = selectRepeater(child, anchor, input_cap_limit_pf, true, true)) {
    return choice;
  }
  if (fallback == SingleLoadFallback::kDisallow) {
    return std::nullopt;
  }
  if (auto choice = selectRepeater(child, anchor, input_cap_limit_pf, true, false)) {
    return choice;
  }
  return fallback == SingleLoadFallback::kAllow ? selectRepeater(child, anchor, input_cap_limit_pf, false, false) : std::nullopt;
}

auto DriverPlacement::selectRepeater(const ClockLoad& child, const DriverAnchor& anchor, double input_cap_limit_pf, bool robust, bool enforce_trunk_slew) const
    -> std::optional<DriverChoice>
{
  std::optional<DriverChoice> best;
  for (const auto* master : _masters_by_area) {
    const auto& cell = master->driver.liberty;
    if (best && cell.area_um2 > best->master->driver.liberty.area_um2) {
      break;
    }
    const double cap_limit = robust ? master->safe_cap_pf : master->hard_cap_pf;
    if (!cell.timing_arc.positive_unate || child.pin_cap_pf > cap_limit || cell.input_cap_pf > input_cap_limit_pf) {
      continue;
    }
    auto choice = certify(*master, anchor, std::span(&child, 1U), child.polarity, child.sink_weight, robust, enforce_trunk_slew);
    if (!choice || choice->load.access_geom.point == child.access_geom.point) {
      continue;
    }
    // Compare delay and wire only among the minimum-area legal masters.
    choice->score_ns = choice->load.arrival_max_ns - child.arrival_max_ns;
    if (!best || std::pair{choice->score_ns, choice->route.wirelength_um} < std::pair{best->score_ns, best->route.wirelength_um}) {
      best = std::move(choice);
    }
  }
  return best;
}

auto DriverPlacement::selectFrom(std::span<const ClockLoad> loads, Polarity upstream_polarity, std::span<const DriverAnchor> anchors, Selection selection) const
    -> std::optional<DriverChoice>
{
  auto choice = selectWithLimits(loads, upstream_polarity, anchors, selection, true);
  return !choice && loads.size() == 1U ? selectWithLimits(loads, upstream_polarity, anchors, selection, false) : std::move(choice);
}

auto DriverPlacement::selectWithLimits(std::span<const ClockLoad> loads, Polarity upstream_polarity, std::span<const DriverAnchor> anchors, Selection selection,
                                       bool robust) const -> std::optional<DriverChoice>
{
  if (loads.empty() || std::ranges::any_of(loads, [&](const auto& load) -> bool { return load.polarity != loads.front().polarity; })) {
    return std::nullopt;
  }
  const bool invert = upstream_polarity != loads.front().polarity;
  const auto weight
      = std::accumulate(loads.begin(), loads.end(), std::size_t{0U}, [](std::size_t sum, const auto& load) -> std::size_t { return sum + load.sink_weight; });
  const auto pin_cap = std::accumulate(loads.begin(), loads.end(), 0.0, [](double sum, const auto& load) -> double { return sum + load.pin_cap_pf; });
  const auto& upstream_master = _timing->masters().front();
  const bool prices_source = selection == Selection::kClosure;
  const bool prices_source_wire = prices_source && !std::ranges::all_of(loads, terminal);
  std::optional<DriverChoice> minimum;
  std::pair<double, double> minimum_key;
  for (const auto* entry : _masters_by_area) {
    const auto& master = *entry;
    const auto& cell = master.driver.liberty;
    // Full-tree timing can identify critical trunks after source closure.
    if (minimum && cell.area_um2 > minimum->master->driver.liberty.area_um2) {
      break;
    }
    const double cap_limit = robust ? master.safe_cap_pf : master.hard_cap_pf;
    if (cell.timing_arc.negative_unate != invert || pin_cap > cap_limit) {
      continue;
    }
    for (const auto& anchor : anchors) {
      auto choice = certify(master, anchor, loads, upstream_polarity, weight, robust);
      if (!choice) {
        continue;
      }
      const auto& load = choice->load;
      const double stage_cost = load.arrival_max_ns + upstream_master.slope_ns_per_pf * cell.input_cap_pf;
      choice->score_ns = stage_cost + (load.arrival_max_ns - load.arrival_min_ns);
      if (prices_source) {
        const double distance_um = _routing->distance(_source, load.access_geom.point) / _routing->rc().dbu_per_um;
        choice->score_ns += _timing->bufferedDelayPerUm() * distance_um;
      }
      double wire = choice->route.wirelength_um;
      if (prices_source_wire) {
        const auto source_route = _routing->measure(_source, std::span(&load, 1U), _source_layers);
        if (!source_route) {
          continue;
        }
        wire += source_route->wirelength_um;
      }
      // Keep explicit closure joins ordered on their real source leg.
      const auto key = prices_source_wire ? std::pair{wire, choice->score_ns} : std::pair{choice->score_ns, wire};
      if (!minimum || key < minimum_key) {
        minimum_key = key;
        minimum = std::move(choice);
      }
    }
  }
  return minimum;
}

}  // namespace icts::clustering

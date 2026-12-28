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
#include <array>
#include <atomic>
#include <bit>
#include <cmath>
#include <limits>
#include <numeric>
#include <unordered_map>
#include <utility>

namespace icts::clustering {
namespace {

std::atomic<std::uint64_t> placement_revision{0U};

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

auto evaluateSite(const MasterTiming& master, const NetParasitics& route, std::span<const ClockLoad> loads, double slew_limit_ns, double hard_slew_limit_ns,
                  std::optional<double> built_buffer_wire_slew_limit_ns, EdgeValues& input_limits, bool& safe_output_slew,
                  std::vector<ArrivalWindow>* child_delays) -> std::optional<ArrivalWindow>
{
  const auto& cell = master.driver.liberty;
  // Price arrival at the fixed point, while certifying every input slew
  // that an upstream stage may legally deliver.
  const EdgeValues input_slew{master.safe_slew_ns, master.safe_slew_ns};
  auto late_driver = StageTimingModel::evaluateDriver(cell, input_slew, route.timing_load_pf, FastStaAnalysisKind::kLate);
  const auto liberty_limit = UsableElectricalLimit(cell.output_slew_limit_ns);
  const auto fallback = std::min(slew_limit_ns, liberty_limit.value_or(slew_limit_ns));
  const auto hard_fallback = std::min(hard_slew_limit_ns, liberty_limit.value_or(hard_slew_limit_ns));
  const auto& limits = master.driver.output_limits.slew_ns;
  if (!late_driver || !late_driver->acceptsSlew(limits, fallback)) {
    return std::nullopt;
  }
  const bool multi_arc = cell.timing_arcs.size() > 1U && std::ranges::none_of(cell.timing_arcs, [](const auto& arc) { return arc.conditional; });
  auto early_driver = multi_arc ? StageTimingModel::evaluateDriver(cell, input_slew, route.timing_load_pf, FastStaAnalysisKind::kEarly) : late_driver;
  if (!early_driver || !early_driver->acceptsSlew(limits, fallback)) {
    return std::nullopt;
  }
  const auto safe_limit = std::min(master.slewLimitNs(std::ranges::all_of(loads, terminal)), fallback);
  safe_output_slew = late_driver->acceptsSlew(limits, safe_limit) && early_driver->acceptsSlew(limits, safe_limit);
  const auto window = EvaluateNet(multi_arc ? *early_driver : *late_driver, *late_driver, route, loads, built_buffer_wire_slew_limit_ns, child_delays,
                                  cell.timing_arc.negative_unate);
  if (!window) {
    return std::nullopt;
  }
  const auto worst = master.worstOutputSlew(route.timing_load_pf);
  if (!worst) {
    return std::nullopt;
  }
  auto bounded_driver = *late_driver;
  for (std::size_t edge = 0U; edge < worst->size(); ++edge) {
    bounded_driver.worst_slew_ns[edge] = std::max(bounded_driver.worst_slew_ns[edge], (*worst)[edge]);
  }
  if (bounded_driver.acceptsSlew(limits, hard_fallback) && EvaluateNet(bounded_driver, bounded_driver, route, loads, built_buffer_wire_slew_limit_ns)) {
    return window;
  }

  // Back-propagate the electrical budget when a receiver needs a tighter
  // transition than the master's full characterized input range can supply.
  // The resulting limit becomes the actual input contract of the built load.
  EdgeValues output_limits{std::min(hard_fallback, limits[0].value_or(hard_fallback)), std::min(hard_fallback, limits[1].value_or(hard_fallback))};
  for (std::size_t i = 0U; i < loads.size(); ++i) {
    const auto wire = StageTimingModel::evaluateChild({}, route.elmore_ns[i], loads[i].receiver_cell);
    for (std::size_t edge = 0U; edge < output_limits.size(); ++edge) {
      const double limit = loads[i].electrical.slew_ns[edge].value_or(loads[i].slew_limit_ns);
      double available = limit - wire.worst_slew_ns[edge];
      if (available + wire.worst_slew_ns[edge] > limit) {
        available = std::nextafter(available, 0.0);
      }
      output_limits[edge] = std::min(output_limits[edge], available);
    }
  }
  const auto constrained = master.constrainInputSlew(route.timing_load_pf, output_limits);
  if (!constrained) {
    return std::nullopt;
  }
  input_limits = *constrained;
  return window;
}

}  // namespace

namespace {

auto bits(double value) -> std::uint64_t
{
  return std::bit_cast<std::uint64_t>(value);
}

auto sameOptionalDouble(std::optional<double> a, std::optional<double> b) -> bool
{
  return a.has_value() == b.has_value() && (!a || bits(*a) == bits(*b));
}

auto sameRect(const std::optional<Rect<int>>& a, const std::optional<Rect<int>>& b) -> bool
{
  return a.has_value() == b.has_value() && (!a || (a->get_lower_left() == b->get_lower_left() && a->get_upper_right() == b->get_upper_right()));
}

void combineHash(std::size_t& hash, std::size_t value)
{
  hash ^= value + 0x9e3779b9U + (hash << 6U) + (hash >> 2U);
}

auto placementHash(const Point<int>& point, const void* geometry) -> std::size_t
{
  auto hash = std::hash<const void*>{}(geometry);
  combineHash(hash, point.get_x());
  combineHash(hash, point.get_y());
  return hash;
}

}  // namespace

auto physicallyCongruentLoad(const ClockLoad& a, const ClockLoad& b) -> bool
{
  return a.kind == b.kind && a.polarity == b.polarity && a.sink_weight == b.sink_weight && a.pin == b.pin && a.receiver_cell == b.receiver_cell
         && a.access_geom.point == b.access_geom.point && a.access_geom.pin_layers == b.access_geom.pin_layers
         && sameRect(a.access_geom.macro_box, b.access_geom.macro_box) && sameRect(a.access_geom.cell_footprint, b.access_geom.cell_footprint)
         && bits(a.access_geom.movable_cell_span_dbu) == bits(b.access_geom.movable_cell_span_dbu) && bits(a.pin_cap_pf) == bits(b.pin_cap_pf)
         && bits(a.slew_limit_ns) == bits(b.slew_limit_ns) && a.electrical.cap_forced == b.electrical.cap_forced
         && sameOptionalDouble(a.electrical.cap_pf, b.electrical.cap_pf) && sameOptionalDouble(a.electrical.slew_ns[0], b.electrical.slew_ns[0])
         && sameOptionalDouble(a.electrical.slew_ns[1], b.electrical.slew_ns[1]);
}

struct DriverPlacement::CertificationCache
{
  struct Pose
  {
    const ClockCellGeometry* geometry;
    Point<int> anchor;
    std::optional<LocalLegalization::CellPlacement> placement;
  };

  struct Certificate
  {
    const MasterTiming* master;
    Point<int> anchor;
    Polarity polarity;
    bool robust;
    bool enforce_trunk_slew;
    std::vector<ClockLoad> loads;
    std::optional<DriverChoice> driver;
    std::vector<ArrivalWindow> delays;
  };

  std::unordered_multimap<std::size_t, Pose> poses;
  std::unordered_multimap<std::size_t, Certificate> certificates;
};

auto DriverPlacement::withCertificationReuse() const -> DriverPlacement
{
  // Compaction owns this copy and its cache. Parallel construction keeps
  // using the original placement and its thread-local anchor slots.
  auto copy = *this;
  copy._certifications = std::make_shared<CertificationCache>();
  return copy;
}

auto DriverPlacement::withoutCertificationReuse() const -> DriverPlacement
{
  auto copy = *this;
  copy._certifications.reset();
  return copy;
}

auto LoadBounds(std::span<const ClockLoad> loads) -> Rect<int>
{
  auto low = loads.front().access_geom.point;
  auto high = low;
  for (const auto& load : loads) {
    const auto& point = load.access_geom.point;
    low = {std::min(low.get_x(), point.get_x()), std::min(low.get_y(), point.get_y())};
    high = {std::max(high.get_x(), point.get_x()), std::max(high.get_y(), point.get_y())};
  }
  return {low, high};
}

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

auto IncludeRoutedArrival(ArrivalWindow& window, const ArrivalWindow& delay, const ClockLoad& load, bool inverts) -> void
{
  window.min_ns = std::min(window.min_ns, delay.min_ns + load.arrival_min_ns);
  window.max_ns = std::max(window.max_ns, delay.max_ns + load.arrival_max_ns);
  window.late.include(delay.late.followedBy(load.lateWindow(), inverts));
}

auto EvaluateNet(const DriverTiming& early_driver, const DriverTiming& late_driver, const NetParasitics& route, std::span<const ClockLoad> loads,
                 std::optional<double> built_buffer_wire_slew_limit_ns, std::vector<ArrivalWindow>* child_delays, bool inverts) -> std::optional<ArrivalWindow>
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
    double min_delay = std::ranges::min(late_timing.delay_ns);
    if (separate_early) {
      const auto early_timing = StageTimingModel::evaluateChild(early_driver, route.elmore_ns[index], load.receiver_cell);
      if (!load.acceptsSlew(early_timing.worst_slew_ns) || !within_robust_trunk(early_driver, early_timing.worst_slew_ns)) {
        return std::nullopt;
      }
      min_delay = std::ranges::min(early_timing.delay_ns);
    }
    const double max_delay = std::ranges::max(late_timing.delay_ns);
    auto late_delays = late_timing.delay_ns;
    if (inverts) {
      std::ranges::reverse(late_delays);
    }
    const ArrivalWindow delay{min_delay, max_delay, {late_delays, late_delays}};
    IncludeRoutedArrival(window, delay, load, inverts);
    if (child_delays != nullptr) {
      child_delays->push_back(delay);
    }
  }
  return window;
}

DriverPlacement::DriverPlacement(const StageTimingModel& timing, const RouteEstimator& routing, const CellPlacementEnvironment& environment,
                                 const Point<int>& source, double slew_limit_ns, const std::optional<std::vector<int32_t>>& source_layers,
                                 TrunkAnchors trunk_anchors, std::shared_ptr<const LocalLegalization::PreparedCellEnvironment> prepared,
                                 ExteriorPull exterior_pull, bool independent_route, TrunkAccess trunk_access, TrunkSizing trunk_sizing)
    : _timing(&timing),
      _routing(&routing),
      _environment(prepared ? std::move(prepared) : LocalLegalization::prepareCellEnvironment(environment)),
      _source(source),
      _source_layers(source_layers),
      _slew_limit_ns(slew_limit_ns),
      _trunk_anchors(trunk_anchors),
      _exterior_pull(exterior_pull),
      _independent_route(independent_route),
      _trunk_access(trunk_access),
      _trunk_sizing(trunk_sizing),
      _placement_revision(placement_revision.fetch_add(1U, std::memory_order_relaxed) + 1U)
{
  _masters_by_area.reserve(timing.masters().size());
  for (const auto& master : timing.masters()) {
    _masters_by_area.push_back(&master);
  }
  std::ranges::stable_sort(_masters_by_area,
                           [](const auto* lhs, const auto* rhs) -> bool { return lhs->driver.liberty.area_um2 < rhs->driver.liberty.area_um2; });
}

auto DriverPlacement::placeAnchor(const DriverAnchor& anchor, const ClockCellGeometry& geometry) const -> const std::optional<LocalLegalization::CellPlacement>&
{
  if (_certifications) {
    auto& poses = _certifications->poses;
    const auto hash = placementHash(anchor.point, &geometry);
    const auto [first, last] = poses.equal_range(hash);
    for (auto entry = first; entry != last; ++entry) {
      const auto& pose = entry->second;
      if (pose.geometry == &geometry && pose.anchor == anchor.point) {
        return pose.placement;
      }
    }
    return poses.emplace(hash, CertificationCache::Pose{&geometry, anchor.point, place(_environment, anchor, geometry)})->second.placement;
  }
  struct Entry
  {
    std::uint64_t revision = 0U;
    const ClockCellGeometry* geometry = nullptr;
    Point<int> point;
    std::optional<LocalLegalization::CellPlacement> placement;
  };
  static thread_local std::array<Entry, 512U> entries;
  const auto x = static_cast<std::uint64_t>(anchor.point.get_x());
  const auto y = static_cast<std::uint64_t>(anchor.point.get_y());
  const auto master = reinterpret_cast<std::uintptr_t>(&geometry);
  const auto key = (x * 0x9e3779b1U) ^ (y * 0x85ebca6bU) ^ (master >> 4U);
  auto& entry = entries[key % entries.size()];
  // The prepared rows are immutable. All other inputs to the single-cell
  // legalizer are the same for a master at this requested output location.
  if (entry.revision != _placement_revision || entry.geometry != &geometry || entry.point != anchor.point) {
    entry = {_placement_revision, &geometry, anchor.point, place(_environment, anchor, geometry)};
  }
  return entry.placement;
}

auto DriverPlacement::select(std::span<const ClockLoad> loads, Polarity upstream_polarity, bool pack) const -> std::optional<DriverChoice>
{
  auto anchors = MakeDriverAnchors(loads, *_routing);
  if (!anchors.empty() && pricesPromotedPartitions() && std::ranges::none_of(loads, terminal)) {
    const auto facing = LoadBounds(loads).clamp(_source);
    const auto median = anchors.front().point;
    const Point<int> compromise{std::midpoint(median.get_x(), facing.get_x()), std::midpoint(median.get_y(), facing.get_y())};
    for (const auto& point : {facing, compromise}) {
      if (std::ranges::find(anchors, point, &DriverAnchor::point) == anchors.end()) {
        anchors.push_back({AnchorKind::kSourceFacing, point});
      }
    }
  }
  auto centered = selectFrom(loads, upstream_polarity, anchors, pack ? Selection::kPack : Selection::kLevel);
  if (_trunk_anchors == TrunkAnchors::kSourceFacing && centered) {
    auto facing = pullTrunkWithinLoads(*centered, loads, 0.0);
    if (facing && facing->route.wirelength_um <= centered->route.wirelength_um && facing->route.physical_load_pf <= centered->route.physical_load_pf
        && facing->route.timing_load_pf <= centered->route.timing_load_pf && facing->route.fullTrackLoadPf() <= centered->route.fullTrackLoadPf()) {
      const auto& load = facing->load;
      facing->score_ns = load.arrival_max_ns + _timing->masters().front().slope_ns_per_pf * load.pin_cap_pf + (load.arrival_max_ns - load.arrival_min_ns);
      return facing;
    }
  }
  return centered;
}

auto DriverPlacement::selectIrreducibleSingleTerminal(const ClockLoad& load, Polarity upstream_polarity) const -> std::optional<DriverChoice>
{
  if (!terminal(load)) {
    return std::nullopt;
  }
  const auto loads = std::span(&load, 1U);
  const auto anchors = MakeDriverAnchors(loads, *_routing);
  if (anchors.empty()) {
    return std::nullopt;
  }
  const bool invert = upstream_polarity != load.polarity;
  std::optional<DriverChoice> best;
  std::tuple<bool, bool, double, double, double, double, double, double> best_key;
  for (const auto* entry : _masters_by_area) {
    const auto& master = *entry;
    const auto& cell = master.driver.liberty;
    if (cell.timing_arc.negative_unate != invert) {
      continue;
    }
    const double liberty_cap = UsableElectricalLimit(cell.output_cap_limit_pf).value_or(std::numeric_limits<double>::infinity());
    const double config_cap = LoadConstrainedCap(master.hard_cap_pf, master.driver.output_limits.cap_forced, loads);
    const double driver_slew_limit = std::min(_slew_limit_ns, UsableElectricalLimit(cell.output_slew_limit_ns).value_or(_slew_limit_ns));
    const auto& output_slew_limits = master.driver.output_limits.slew_ns;
    const EdgeValues input_slew{master.safe_slew_ns, master.safe_slew_ns};
    const bool multi_arc = cell.timing_arcs.size() > 1U && std::ranges::none_of(cell.timing_arcs, [](const auto& arc) { return arc.conditional; });
    const auto consider = [&](const DriverAnchor& anchor) {
      const auto& pose = placeAnchor(anchor, master.driver.geometry);
      if (!pose) {
        return;
      }
      const auto output = terminalAt(*pose, pose->geometry.output_offset_dbu);
      const auto input = terminalAt(*pose, pose->geometry.input_offset_dbu);
      if (!_routing->outsideObstructions(input) || !_routing->outsideObstructions(output)) {
        return;
      }
      auto route = _routing->measure(output, loads, master.driver.output_layers);
      if (!route || !(route->wirelength_um > 0.0)) {
        return;
      }
      const auto late_driver = StageTimingModel::evaluateDriver(cell, input_slew, route->timing_load_pf, FastStaAnalysisKind::kLate);
      if (!late_driver) {
        return;
      }
      const auto early_driver = multi_arc ? StageTimingModel::evaluateDriver(cell, input_slew, route->timing_load_pf, FastStaAnalysisKind::kEarly) : late_driver;
      if (!early_driver) {
        return;
      }
      const auto late_child = StageTimingModel::evaluateChild(*late_driver, route->elmore_ns[0U], load.receiver_cell);
      const auto early_child = multi_arc ? StageTimingModel::evaluateChild(*early_driver, route->elmore_ns[0U], load.receiver_cell) : late_child;
      ArrivalWindow delay;
      delay.min_ns = std::min(early_child.delay_ns[0U], early_child.delay_ns[1U]);
      delay.max_ns = std::max(late_child.delay_ns[0U], late_child.delay_ns[1U]);
      delay.late = {late_child.delay_ns, late_child.delay_ns};
      ArrivalWindow window{std::numeric_limits<double>::infinity(), -std::numeric_limits<double>::infinity()};
      IncludeRoutedArrival(window, delay, load, invert);

      const double measured_cap = std::max(route->physical_load_pf, route->timing_load_pf);
      const double liberty_cap_excess = std::max(0.0, measured_cap - liberty_cap);
      const double config_cap_excess = std::max(0.0, measured_cap - config_cap);
      double driver_slew_excess = 0.0;
      double child_slew_excess = 0.0;
      for (std::size_t edge = 0U; edge < late_child.worst_slew_ns.size(); ++edge) {
        const double drv_limit = std::min(driver_slew_limit, output_slew_limits[edge].value_or(driver_slew_limit));
        driver_slew_excess = std::max(driver_slew_excess, std::max(0.0, late_driver->worst_slew_ns[edge] - drv_limit));
        const double recv_limit = load.electrical.slew_ns[edge].value_or(load.slew_limit_ns);
        child_slew_excess = std::max(child_slew_excess, std::max(0.0, late_child.worst_slew_ns[edge] - recv_limit));
      }

      const EdgeValues input_limits{master.driver.input_limits.slew_ns[0U].value_or(master.safe_input_slew_ns),
                                    master.driver.input_limits.slew_ns[1U].value_or(master.safe_input_slew_ns)};
      ClockLoad built{
          .kind = LoadKind::kBuiltBuffer,
          .access_geom = {.point = input,
                          .pin_layers = master.driver.input_layers,
                          .movable_cell_span_dbu = CellSpanDbu(pose->geometry),
                          .cell_footprint = Rect<int>{pose->origin, {pose->origin.get_x() + pose->geometry.width_dbu, pose->origin.get_y() + pose->geometry.height_dbu}}},
          .pin_cap_pf = cell.input_cap_pf,
          .slew_limit_ns = std::ranges::min(input_limits),
          .arrival_min_ns = window.min_ns,
          .arrival_max_ns = window.max_ns,
          .polarity = upstream_polarity,
          .sink_weight = load.sink_weight,
          .receiver_cell = &cell,
          .electrical = master.driver.input_limits,
          .late_arrivals = window.late,
      };
      built.electrical.slew_ns = {input_limits[0U], input_limits[1U]};
      const double wire_um = route->wirelength_um;
      const double stage_cost = built.arrival_max_ns + _timing->masters().front().slope_ns_per_pf * cell.input_cap_pf;
      const auto key = std::tuple{liberty_cap_excess > 0.0, driver_slew_excess > 0.0, child_slew_excess, liberty_cap_excess, config_cap_excess,
                                  window.max_ns, wire_um, cell.area_um2};
      if (!best || key < best_key) {
        best_key = key;
        best = DriverChoice{&master,
                            *pose,
                            anchor.kind,
                            std::move(built),
                            output,
                            std::move(*route),
                            stage_cost + (window.max_ns - window.min_ns),
                            0U,
                            _placement_revision,
                            false};
      }
    };
    std::ranges::for_each(anchors, consider);
    if (_routing->hasRoutingObstructions()) {
      if (const auto& pose = placeAnchor(anchors.front(), master.driver.geometry)) {
        const auto output = terminalAt(*pose, pose->geometry.output_offset_dbu);
        for (const auto& escape : _routing->detourEscapeAnchors(output, loads)) {
          if (std::ranges::find(anchors, escape, &DriverAnchor::point) == anchors.end()) {
            consider({AnchorKind::kMacroEscape, escape});
          }
        }
      }
    }
  }
  return best;
}

auto DriverPlacement::selectDepthDriver(std::span<const ClockLoad> loads, Polarity upstream_polarity) const -> std::optional<DriverChoice>
{
  auto anchors = MakeDriverAnchors(loads, *_routing);
  if (anchors.empty()) {
    return std::nullopt;
  }
  const auto corner = LoadBounds(loads).clamp(_source);
  if (std::ranges::find(anchors, corner, &DriverAnchor::point) == anchors.end()) {
    anchors.push_back({AnchorKind::kSourceFacing, corner});
  }
  // This candidate competes against the ordinary minimum-area ascent after
  // complete closure. Use characterized drive and real receiver slew budgets.
  return selectWithLimits(loads, upstream_polarity, anchors, Selection::kDepth, false);
}

auto DriverPlacement::selectRadialAt(std::span<const ClockLoad> loads, Polarity upstream_polarity, const Point<int>& point, double area_price,
                                     double input_cap_price) const -> std::optional<DriverChoice>
{
  if (loads.empty() || std::ranges::any_of(loads, [&](const auto& load) { return load.polarity != loads.front().polarity; })) {
    return std::nullopt;
  }
  const auto weight = std::accumulate(loads.begin(), loads.end(), std::size_t{0U}, [](auto sum, const auto& load) { return sum + load.sink_weight; });
  const DriverAnchor anchor{AnchorKind::kSourceFacing, point};
  const double unit_area = _masters_by_area.front()->driver.liberty.area_um2;
  PinAccessCache access;
  std::optional<DriverChoice> best;
  for (const auto* master : _masters_by_area) {
    const auto& cell = master->driver.liberty;
    if (cell.timing_arc.negative_unate != (upstream_polarity != loads.front().polarity)) {
      continue;
    }
    auto choice = certify(*master, anchor, loads, upstream_polarity, weight, false, true, &access);
    if (!choice || choice->route.fullTrackLoadPf() > LoadConstrainedCap(master->hard_cap_pf, master->driver.output_limits.cap_forced, loads)) {
      continue;
    }
    const auto wave = StageTimingModel::evaluateDriver(cell, _timing->referenceSlew(), choice->route.timing_load_pf, FastStaAnalysisKind::kLate);
    if (!wave) {
      continue;
    }
    double delay = 0.0;
    for (std::size_t i = 0; i < loads.size(); ++i) {
      const auto child = StageTimingModel::evaluateChild(*wave, choice->route.elmore_ns[i], loads[i].receiver_cell);
      const double slew_cost = loads[i].receiver_cell ? std::ranges::max(child.slew_ns) / 4.0 : 0.0;
      delay += loads[i].sink_weight * (std::ranges::max(child.delay_ns) + slew_cost);
    }
    // A stage that serves more sinks can justify more area for the same gain.
    const double area = (cell.area_um2 / unit_area - 1.0) * area_price / std::sqrt(std::max(1.0, static_cast<double>(weight)));
    choice->score_ns = delay / std::max(1.0, static_cast<double>(weight)) + area + input_cap_price * cell.input_cap_pf;
    if (!best || std::tie(choice->pin_access_detours, choice->score_ns) < std::tie(best->pin_access_detours, best->score_ns)) {
      best = std::move(choice);
    }
  }
  return best;
}

auto DriverPlacement::selectMerge(std::span<const ClockLoad> loads, Polarity upstream_polarity, std::optional<double> replacement_area) const
    -> std::optional<DriverChoice>
{
  if (_certifications && !loads.empty()) {
    const double pin_cap = std::accumulate(loads.begin(), loads.end(), 0.0, [](double sum, const ClockLoad& load) { return sum + load.pin_cap_pf; });
    const bool invert = upstream_polarity != loads.front().polarity;
    const auto bounds = LoadBounds(loads);
    const double dbu = _routing->rc().dbu_per_um;
    const double span_um = dbu > 0.0 ? ManhattanDbu(bounds.get_lower_left(), bounds.get_upper_right()) / dbu : 0.0;
    const double wire_cap = _routing->minFullTrackCapPerUm();
    const bool built = std::ranges::any_of(loads, [](const ClockLoad& load) { return load.kind == LoadKind::kBuiltBuffer; });
    const auto could_certify = [&](const MasterTiming* master) {
      if (master->driver.liberty.timing_arc.negative_unate != invert) {
        return false;
      }
      const auto force = master->driver.output_limits.cap_forced;
      const auto cap_limit = LoadConstrainedCap(master->hard_cap_pf, force, loads);
      if (built && wire_cap > 0.0 && pin_cap + span_um * wire_cap > cap_limit - TrunkCapReservePf(*_routing, master->driver.geometry, loads)) {
        return false;
      }
      return loads.size() == 1U ? pin_cap <= cap_limit
                                : pin_cap <= LoadConstrainedCap(master->loadLimitPf(std::ranges::all_of(loads, terminal)), force, loads)
                                      && span_um <= master->wireLimitUm(std::ranges::all_of(loads, terminal));
    };
    if (std::ranges::none_of(_masters_by_area, could_certify)) {
      return std::nullopt;
    }
  }
  auto anchors = MakeDriverAnchors(loads, *_routing);
  if (loads.size() >= 2U) {
    const auto corner
        = loads.size() == 2U ? RectilinearJunction(_source, loads.front().access_geom.point, loads.back().access_geom.point) : LoadBounds(loads).clamp(_source);
    if (std::ranges::find(anchors, corner, &DriverAnchor::point) == anchors.end()) {
      anchors.push_back({AnchorKind::kSourceFacing, corner});
    }
  }
  if (replacement_area) {
    return selectWithLimits(loads, upstream_polarity, anchors, Selection::kContraction, false, *replacement_area);
  }
  return selectFrom(loads, upstream_polarity, anchors, Selection::kMerge);
}

auto DriverPlacement::selectMergeAt(std::span<const ClockLoad> loads, Polarity upstream_polarity, const Point<int>& point) const -> std::optional<DriverChoice>
{
  const DriverAnchor anchor{AnchorKind::kSourceFacing, point};
  return selectFrom(loads, upstream_polarity, std::span(&anchor, 1U), Selection::kMerge);
}

auto DriverPlacement::sourceDistanceUm(const ClockLoad& load) const -> double
{
  const auto route = _routing->measure(_source, std::span(&load, 1U), _source_layers);
  return route ? route->wirelength_um : std::numeric_limits<double>::infinity();
}

auto DriverPlacement::selectAt(std::span<const ClockLoad> loads, Polarity upstream_polarity, const Point<int>& point, bool allow_hard_trunk) const
    -> std::optional<DriverChoice>
{
  const DriverAnchor anchor{AnchorKind::kExplicit, point};
  auto choice = selectFrom(loads, upstream_polarity, std::span(&anchor, 1U), Selection::kClosure);
  return !choice && allow_hard_trunk ? selectWithLimits(loads, upstream_polarity, std::span(&anchor, 1U), Selection::kClosure, false) : std::move(choice);
}

auto DriverPlacement::selectRobustAt(std::span<const ClockLoad> loads, Polarity upstream_polarity, const Point<int>& point) const -> std::optional<DriverChoice>
{
  const DriverAnchor anchor{AnchorKind::kExplicit, point};
  return selectWithLimits(loads, upstream_polarity, std::span(&anchor, 1U), Selection::kLocal, true);
}

auto DriverPlacement::repositionRobustAt(const DriverChoice& driver, std::span<const ClockLoad> loads, const Point<int>& point,
                                         std::vector<ArrivalWindow>* child_delays, const DriverChoice* other_legal_pose) const -> std::optional<DriverChoice>
{
  if (_certifications && driver.placement_revision == _placement_revision && !loads.empty() && _routing->rc().dbu_per_um > 0.0) {
    const auto upper_displacement = [&](const DriverChoice& legal) {
      // The geometric seed on this certified row has displacement no larger
      // than the witness. Its overlap penalty is at most the cell width.
      return ManhattanDbu(point, legal.output) + legal.placement.geometry.width_dbu;
    };
    double movement = upper_displacement(driver);
    if (other_legal_pose != nullptr && other_legal_pose->master == driver.master && other_legal_pose->placement_revision == _placement_revision) {
      movement = std::min(movement, upper_displacement(*other_legal_pose));
    }
    const auto bounds = LoadBounds(loads);
    const auto low = bounds.get_lower_left();
    const auto high = bounds.get_upper_right();
    const auto distance = ManhattanDbu(low, high) + ManhattanDbu(point, bounds.clamp(point));
    const auto lower_wire = (distance - movement) / _routing->rc().dbu_per_um;
    if (lower_wire > driver.master->wireLimitUm(std::ranges::all_of(loads, terminal))) {
      return std::nullopt;
    }
    const auto min_full_track = _routing->minFullTrackCapPerUm();
    if (lower_wire > 0.0 && min_full_track > 0.0 && std::ranges::any_of(loads, [](const auto& load) { return load.kind == LoadKind::kBuiltBuffer; })) {
      const auto pin_cap = std::accumulate(loads.begin(), loads.end(), 0.0, [](double sum, const auto& load) { return sum + load.pin_cap_pf; });
      const auto hard_cap = LoadConstrainedCap(driver.master->hard_cap_pf, driver.master->driver.output_limits.cap_forced, loads);
      if (pin_cap + lower_wire * min_full_track > hard_cap) {
        return std::nullopt;
      }
    }
  }
  auto moved = certify(*driver.master, {AnchorKind::kExplicit, point}, loads, driver.load.polarity, driver.load.sink_weight, true, true, nullptr, child_delays);
  return moved && moved->pin_access_detours <= driver.pin_access_detours ? std::move(moved) : std::nullopt;
}

auto DriverPlacement::routedStageDelays(const DriverChoice& driver, std::span<const ClockLoad> loads) const -> std::vector<ArrivalWindow>
{
  const auto& master = *driver.master;
  const auto& cell = master.driver.liberty;
  const EdgeValues input{master.safe_slew_ns, master.safe_slew_ns};
  const auto late = StageTimingModel::evaluateDriver(cell, input, driver.route.timing_load_pf, FastStaAnalysisKind::kLate);
  const bool multi_arc = cell.timing_arcs.size() > 1U && std::ranges::none_of(cell.timing_arcs, [](const auto& arc) { return arc.conditional; });
  const auto early = multi_arc ? StageTimingModel::evaluateDriver(cell, input, driver.route.timing_load_pf, FastStaAnalysisKind::kEarly) : late;
  std::vector<ArrivalWindow> delays;
  if (early && late) {
    delays.reserve(loads.size());
    if (!EvaluateNet(multi_arc ? *early : *late, *late, driver.route, loads, std::nullopt, &delays, cell.timing_arc.negative_unate)) {
      delays.clear();
    }
  }
  return delays;
}

auto DriverPlacement::pullTrunkWithinLoads(const DriverChoice& current, std::span<const ClockLoad> loads, double target_skew_ns) const
    -> std::optional<DriverChoice>
{
  if (loads.size() < 2U || std::ranges::all_of(loads, terminal)) {
    return std::nullopt;
  }
  const auto bounds = LoadBounds(loads);
  const auto corner = bounds.clamp(_source);
  const auto origin = bounds.clamp(current.output);
  const double source_um = sourceDistanceUm(current.load);
  const double crossings = _routing->trunkPinAccessCrossingUm(current.output, loads);
  const double skew_budget = std::max(target_skew_ns, current.load.arrival_max_ns - current.load.arrival_min_ns);
  const Point<int> middle{std::midpoint(corner.get_x(), origin.get_x()), std::midpoint(corner.get_y(), origin.get_y())};
  for (const auto& point : {corner, middle}) {
    if (point == current.output) {
      continue;
    }
    auto moved = certify(*current.master, {AnchorKind::kSourceFacing, point}, loads, current.load.polarity, current.load.sink_weight, true);
    if (!moved || moved->output != bounds.clamp(moved->output) || moved->pin_access_detours > current.pin_access_detours
        || (!_independent_route && _routing->trunkPinAccessCrossingUm(moved->output, loads) > crossings) || blocksTrunkAccessMove(current.output, moved->output)
        || moved->load.arrival_max_ns - moved->load.arrival_min_ns > skew_budget) {
      continue;
    }
    const double next_source_um = sourceDistanceUm(moved->load);
    if (next_source_um < source_um && moved->route.wirelength_um + next_source_um < current.route.wirelength_um + source_um) {
      return moved;
    }
  }
  return std::nullopt;
}

auto CellSpanDbu(const ClockCellGeometry& geometry) -> double
{
  return static_cast<double>(geometry.width_dbu) + geometry.height_dbu;
}

namespace {

auto footprint(const LocalLegalization::CellPlacement& pose) -> Rect<int>
{
  return {pose.origin, {pose.origin.get_x() + pose.geometry.width_dbu, pose.origin.get_y() + pose.geometry.height_dbu}};
}

auto overlapsArea(const Rect<int>& first, const Rect<int>& second) -> bool
{
  const auto overlap = first.intersect(second);
  return overlap && overlap->get_min_x() < overlap->get_max_x() && overlap->get_min_y() < overlap->get_max_y();
}

}  // namespace

auto TrunkCapReservePf(const RouteEstimator& routing, const ClockCellGeometry& geometry, std::span<const ClockLoad> loads,
                       const LocalLegalization::CellPlacement* parent) -> double
{
  double displacement_dbu = 0.0;
  bool trunk = false;
  const auto parent_box = parent ? footprint(*parent) : Rect<int>{};
  for (const auto& load : loads) {
    trunk = trunk || load.kind == LoadKind::kBuiltBuffer;
    if (load.access_geom.movable_cell_span_dbu <= 0.0) {
      continue;
    }
    const auto& box = load.access_geom.cell_footprint;
    if (!box || (parent && overlapsArea(*box, parent_box)) || std::ranges::any_of(loads, [&](const ClockLoad& other) {
          return &load != &other && other.access_geom.cell_footprint && overlapsArea(*box, *other.access_geom.cell_footprint);
        })) {
      displacement_dbu += load.access_geom.movable_cell_span_dbu;
    }
  }
  // Reserve translation for unresolved or overlapping footprints. The
  // materialized trunk is checked again after joint placement.
  return trunk ? routing.fullTrackExtensionCapPf(CellSpanDbu(geometry) + displacement_dbu) : 0.0;
}

auto DriverPlacement::pullTrunkTowardSource(const DriverChoice& current, std::span<const ClockLoad> loads, double target_skew_ns, double min_step_dbu,
                                            TrunkPull objective, double max_requested_pull_dbu, std::optional<ArrivalWindow> arrival_window) const
    -> std::optional<DriverChoice>
{
  if (loads.empty() || std::ranges::all_of(loads, terminal) || current.master == nullptr) {
    return std::nullopt;
  }
  const auto& rc = _routing->rc();
  const double dbu = rc.dbu_per_um;
  if (!(dbu > 0.0)) {
    return std::nullopt;
  }
  const double old_source_um = sourceDistanceUm(current.load);
  if (!std::isfinite(old_source_um) || old_source_um * dbu <= min_step_dbu) {
    return std::nullopt;
  }
  const auto& master = *current.master;
  const bool limits_trunk_pull = _exterior_pull == ExteriorPull::kBoundedLeavesAndTrunks;
  const bool wire_neutral = objective == TrunkPull::kWireNeutral;
  const bool radial_deficit = objective == TrunkPull::kRadialDeficit;
  const double safe_cap = LoadConstrainedCap(master.safe_cap_pf, master.driver.output_limits.cap_forced, loads);
  const double hard_cap = LoadConstrainedCap(master.hard_cap_pf, master.driver.output_limits.cap_forced, loads)
                          - TrunkCapReservePf(*_routing, master.driver.geometry, loads, &current.placement);
  const double routed_load = limits_trunk_pull ? RouteEstimator::projectedDetailedLoadPf(current.route, hard_cap, true) : current.route.fullTrackLoadPf();
  const double cap_headroom = std::min(safe_cap - std::max(current.route.physical_load_pf, current.route.timing_load_pf), hard_cap - routed_load);
  const double full_track_cap_per_um = limits_trunk_pull ? _routing->promotedTrackExtensionCapPf(dbu) : _routing->fullTrackExtensionCapPf(dbu);
  if (!(full_track_cap_per_um > 0.0)) {
    return std::nullopt;
  }
  const double wl_headroom_um = std::min(master.safe_wirelength_um - current.route.wirelength_um, cap_headroom / full_track_cap_per_um);
  const auto radial_headroom = [&](const MasterTiming& candidate) {
    const auto forced = candidate.driver.output_limits.cap_forced;
    const auto cap = LoadConstrainedCap(candidate.hard_cap_pf, forced, loads)
                     - TrunkCapReservePf(*_routing, candidate.driver.geometry, loads, &candidate == &master ? &current.placement : nullptr);
    return (cap - current.route.fullTrackLoadPf()) / full_track_cap_per_um * dbu;
  };
  double radial_headroom_dbu = 0.0;
  if (radial_deficit) {
    for (const auto* candidate : _masters_by_area) {
      if (candidate->driver.liberty.timing_arc.negative_unate == master.driver.liberty.timing_arc.negative_unate) {
        radial_headroom_dbu = std::max(radial_headroom_dbu, radial_headroom(*candidate));
      }
    }
  }
  const bool preserve_crossings = !_independent_route || (radial_deficit && !usesPromotedTrunkAccess());
  const double old_crossing_um = preserve_crossings ? _routing->trunkPinAccessCrossingUm(current.output, loads) : 0.0;
  const double step_floor_dbu = std::max(min_step_dbu, CellSpanDbu(current.placement.geometry));
  const double old_skew = current.load.arrival_max_ns - current.load.arrival_min_ns;
  const double skew_budget = arrival_window ? arrival_window->spread() : std::max(target_skew_ns, old_skew);
  const double old_total_wire_um = current.route.wirelength_um + old_source_um;
  const double snap_tol_um = arrival_window ? 0.0 : step_floor_dbu / dbu;

  std::optional<DriverChoice> best;
  double best_source_um = old_source_um;
  const ClockLoad output{.access_geom = {.point = current.output}};
  const auto radial = _routing->repeaterPath(_source, output);
  const auto search = [&](const std::vector<Point<int>>& path) {
    if (path.size() < 2U) {
      return;
    }
    const auto distances = RoutePathDistances(path);
    const double wire_budget_dbu = radial_deficit ? radial_headroom_dbu : wire_neutral || limits_trunk_pull ? wl_headroom_um * dbu : distances.back();
    const double max_pull_dbu = std::min({distances.back(), wire_budget_dbu, max_requested_pull_dbu});
    if (!(max_pull_dbu >= step_floor_dbu)) {
      return;
    }
    const auto try_pull = [&](double pull_dbu) -> bool {
      const auto point = RoutePathPoint(path, distances, distances.back() - pull_dbu);
      if (blocksTrunkAccessMove(current.output, point)) {
        return false;
      }
      auto moved = certify(master, {AnchorKind::kSourceFacing, point}, loads, current.load.polarity, current.load.sink_weight, true);
      if (!moved && radial_deficit) {
        moved = certify(master, {AnchorKind::kSourceFacing, point}, loads, current.load.polarity, current.load.sink_weight, false);
      }
      if ((!moved || (radial_deficit && pull_dbu > radial_headroom(*moved->master))) && !wire_neutral) {
        moved = selectMergeAt(loads, current.load.polarity, point);
      }
      if (!moved || (limits_trunk_pull && RouteEstimator::projectedDetailedLoadPf(moved->route, hard_cap, true) > hard_cap)
          || (radial_deficit && ManhattanDbu(current.output, moved->output) > std::min(max_pull_dbu, radial_headroom(*moved->master)))
          || moved->pin_access_detours > current.pin_access_detours || blocksTrunkAccessMove(current.output, moved->output)
          || (preserve_crossings && _routing->trunkPinAccessCrossingUm(moved->output, loads) > old_crossing_um)
          || moved->load.arrival_max_ns - moved->load.arrival_min_ns > skew_budget) {
        return false;
      }
      if (arrival_window && (moved->load.arrival_max_ns > arrival_window->max_ns || moved->load.arrival_min_ns < arrival_window->min_ns)) {
        return false;
      }
      const double next_source_um = sourceDistanceUm(moved->load);
      if (!std::isfinite(next_source_um) || old_source_um - next_source_um < min_step_dbu / dbu) {
        return false;
      }
      if (wire_neutral && moved->route.wirelength_um + next_source_um > old_total_wire_um + snap_tol_um) {
        return false;
      }
      if (next_source_um < best_source_um) {
        best_source_um = next_source_um;
        best = std::move(moved);
      }
      return true;
    };

    if (try_pull(max_pull_dbu)) {
      return;
    }
    double lo = 0.0;
    double hi = max_pull_dbu;
    while (hi - lo > step_floor_dbu) {
      const double mid = std::midpoint(lo, hi);
      if (try_pull(mid)) {
        lo = mid;
      } else {
        hi = mid;
      }
    }
  };
  const bool search_radial = !wire_neutral || arrival_window.has_value();
  if (search_radial) {
    search(radial);
  }
  const auto orthogonal = _routing->path(_source, output);
  if (!search_radial || orthogonal != radial) {
    search(orthogonal);
  }
  if (!wire_neutral || arrival_window) {
    const auto alternate = _routing->alternatePath(_source, output);
    if (alternate != radial && alternate != orthogonal) {
      search(alternate);
    }
  }
  return best;
}

auto DriverPlacement::certify(const MasterTiming& master, const DriverAnchor& anchor, std::span<const ClockLoad> loads, Polarity polarity, std::size_t weight,
                              bool robust, bool enforce_trunk_slew, PinAccessCache* access_cache, std::vector<ArrivalWindow>* child_delays) const
    -> std::optional<DriverChoice>
{
  if (!_certifications) {
    return certifyUncached(master, anchor, loads, polarity, weight, robust, enforce_trunk_slew, access_cache, child_delays);
  }

  auto hash = placementHash(anchor.point, &master);
  combineHash(hash, static_cast<std::size_t>(polarity));
  combineHash(hash, robust);
  combineHash(hash, enforce_trunk_slew);
  for (const auto& load : loads) {
    combineHash(hash, load.access_geom.point.get_x());
    combineHash(hash, load.access_geom.point.get_y());
    combineHash(hash, std::hash<const void*>{}(load.receiver_cell));
    combineHash(hash, bits(load.pin_cap_pf));
    combineHash(hash, bits(load.slew_limit_ns));
  }
  auto& certificates = _certifications->certificates;
  const auto [first, last] = certificates.equal_range(hash);
  for (auto entry = first; entry != last; ++entry) {
    const auto& cached = entry->second;
    if (cached.master != &master || cached.anchor != anchor.point || cached.polarity != polarity || cached.robust != robust
        || cached.enforce_trunk_slew != enforce_trunk_slew || !std::ranges::equal(loads, cached.loads, physicallyCongruentLoad)) {
      continue;
    }
    auto driver = cached.driver;
    if (driver) {
      driver->anchor = anchor.kind;
      driver->load.sink_weight = weight;
      ArrivalWindow window{std::numeric_limits<double>::infinity(), -std::numeric_limits<double>::infinity()};
      for (std::size_t i = 0; i < loads.size(); ++i) {
        IncludeRoutedArrival(window, cached.delays[i], loads[i], master.driver.liberty.timing_arc.negative_unate);
      }
      driver->load.arrival_min_ns = window.min_ns;
      driver->load.arrival_max_ns = window.max_ns;
      driver->load.late_arrivals = window.late;
      if (child_delays != nullptr) {
        *child_delays = cached.delays;
      }
    }
    return driver;
  }

  std::vector<ArrivalWindow> delays;
  auto driver = certifyUncached(master, anchor, loads, polarity, weight, robust, enforce_trunk_slew, access_cache, &delays);
  if (driver && child_delays != nullptr) {
    *child_delays = delays;
  }
  certificates.emplace(hash, CertificationCache::Certificate{
                                 &master, anchor.point, polarity, robust, enforce_trunk_slew, {loads.begin(), loads.end()}, driver, std::move(delays)});
  return driver;
}

auto DriverPlacement::certifyUncached(const MasterTiming& master, const DriverAnchor& anchor, std::span<const ClockLoad> loads, Polarity polarity,
                                      std::size_t weight, bool robust, bool enforce_trunk_slew, PinAccessCache* access_cache,
                                      std::vector<ArrivalWindow>* child_delays) const -> std::optional<DriverChoice>
{
  const bool leaf = std::ranges::all_of(loads, terminal);
  const double cap_limit = LoadConstrainedCap(robust ? master.loadLimitPf(leaf) : master.hard_cap_pf, master.driver.output_limits.cap_forced, loads);
  const double full_track_limit = LoadConstrainedCap(master.hard_cap_pf, master.driver.output_limits.cap_forced, loads);
  int min_x = std::numeric_limits<int>::max();
  int min_y = min_x;
  int max_x = std::numeric_limits<int>::min();
  int max_y = max_x;
  double pin_cap = 0.0;
  bool has_built = false;
  for (const auto& load : loads) {
    const auto p = load.access_geom.point;
    min_x = std::min(min_x, p.get_x());
    max_x = std::max(max_x, p.get_x());
    min_y = std::min(min_y, p.get_y());
    max_y = std::max(max_y, p.get_y());
    pin_cap += load.pin_cap_pf;
    has_built = has_built || load.kind == LoadKind::kBuiltBuffer;
  }
  const double dbu = _routing->rc().dbu_per_um;
  const auto hpwl = [dbu](int lo_x, int hi_x, int lo_y, int hi_y) -> double {
    return dbu > 0.0 ? (static_cast<double>(hi_x) - lo_x + (static_cast<double>(hi_y) - lo_y)) / dbu : 0.0;
  };
  // The load-only span and pin cap apply at every legal placement.
  const double load_span = loads.empty() ? 0.0 : hpwl(min_x, max_x, min_y, max_y);
  if (pin_cap > cap_limit || (robust && load_span > master.wireLimitUm(leaf))) {
    return std::nullopt;
  }
  const double min_full_track = has_built ? _routing->minFullTrackCapPerUm() : 0.0;
  if (_certifications && min_full_track > 0.0
      && pin_cap + load_span * min_full_track > full_track_limit - TrunkCapReservePf(*_routing, master.driver.geometry, loads)) {
    return std::nullopt;
  }
  const auto& pose = placeAnchor(anchor, master.driver.geometry);
  if (!pose) {
    return std::nullopt;
  }
  const auto output = terminalAt(*pose, pose->geometry.output_offset_dbu);
  const auto input = terminalAt(*pose, pose->geometry.input_offset_dbu);
  if (!_routing->outsideObstructions(input) || !_routing->outsideObstructions(output)) {
    return std::nullopt;
  }
  const double hard_cap_limit = full_track_limit - TrunkCapReservePf(*_routing, master.driver.geometry, loads, &*pose);
  const double slew_limit = robust ? std::min(master.slewLimitNs(leaf), _slew_limit_ns) : _slew_limit_ns;
  const double hpwl_um
      = hpwl(std::min(min_x, output.get_x()), std::max(max_x, output.get_x()), std::min(min_y, output.get_y()), std::max(max_y, output.get_y()));
  if (robust && hpwl_um > master.wireLimitUm(leaf)) {
    return std::nullopt;
  }
  if (min_full_track > 0.0 && pin_cap + hpwl_um * min_full_track > hard_cap_limit) {
    return std::nullopt;
  }
  PinAccess uncached;
  auto& access = access_cache == nullptr ? uncached : (*access_cache)[{output.get_x(), output.get_y()}];
  if (!access.fixed_sink_detour) {
    access.fixed_sink_detour = _routing->hasPinAccessDetour(output, loads);
  }
  if (*access.fixed_sink_detour) {
    return std::nullopt;
  }
  auto route = _routing->measure(output, loads, master.driver.output_layers);
  if (!route || (robust && route->wirelength_um > master.wireLimitUm(leaf)) || std::max(route->physical_load_pf, route->timing_load_pf) > cap_limit) {
    return std::nullopt;
  }
  if (has_built && route->fullTrackLoadPf() > hard_cap_limit) {
    return std::nullopt;
  }
  // Reach recovery builds provisional groups before their drivers have
  // row sites. Use the measured pin/wire load and the hard trunk track
  // budget above for those anchors. The detailed detour and drop reserves
  // depend on the eventual sites and are priced in assignDriverSites and
  // rechecked on the materialized routes.
  const bool trunk = has_built || std::ranges::any_of(loads, [](const auto& load) { return load.kind == LoadKind::kExistingClockBranch; });
  const bool provisional = usesPromotedReach() || _trunk_access == TrunkAccess::kDepthReach;
  const bool checks_projected = (_routing->hasPinAccessObstructions() || _routing->hasTrackPromotion()) && _routing->hasSpatialCoupling() && !provisional;
  const auto projected = checks_projected ? RouteEstimator::projectedDriverLoadPf(*route, full_track_limit, trunk, !trunk, _independent_route)
                                          : (trunk ? route->fullTrackLoadPf() : std::max(route->physical_load_pf, route->timing_load_pf));
  if (projected > full_track_limit) {
    return std::nullopt;
  }
  // A weaker master can run out of transition before the net runs out
  // of capacitance. Try the other legal strengths before asking the
  // clusterer to split. The parent is priced with this master's Cin.
  const bool operating = master.reservesAccess();
  const double working_load = operating ? master.operatingLoadPf(*route, projected, trunk ? 0U : loads.size()) : projected;
  if (operating && working_load > std::min(full_track_limit, master.loadLimitPf(leaf)))
    return std::nullopt;
  const std::optional<double> trunk_wire_slew_limit
      = (robust && enforce_trunk_slew) ? std::optional{RobustTrunkWireSlewLimit(master.safe_slew_ns)} : std::nullopt;
  EdgeValues input_limits{master.driver.input_limits.slew_ns[0].value_or(master.safe_input_slew_ns),
                          master.driver.input_limits.slew_ns[1].value_or(master.safe_input_slew_ns)};
  bool safe_output_slew = false;
  const auto window = evaluateSite(master, *route, loads, slew_limit, _slew_limit_ns, trunk_wire_slew_limit, input_limits, safe_output_slew, child_delays);
  if (!window) {
    return std::nullopt;
  }
  // A repeater or a reach-limited trunk must propagate the projected
  // input budget immediately. Local forks can still redistribute loads.
  // Check those at site assignment once their children have row sites.
  if ((operating || (checks_projected && trunk && (loads.size() == 1U || needsLongTrunk()))) && working_load > route->timing_load_pf) {
    const auto worst = master.worstOutputSlew(working_load);
    const auto limit = std::min(operating ? master.operatingLimitNs(leaf) : _slew_limit_ns,
                                UsableElectricalLimit(master.driver.liberty.output_slew_limit_ns).value_or(_slew_limit_ns));
    const auto& pins = master.driver.output_limits.slew_ns;
    const EdgeValues ceilings{std::min(limit, pins[0].value_or(limit)), std::min(limit, pins[1].value_or(limit))};
    if (!worst || (*worst)[0] > ceilings[0] || (*worst)[1] > ceilings[1]) {
      const auto allowed = master.constrainInputSlew(working_load, ceilings);
      if (!allowed) {
        return std::nullopt;
      }
      for (std::size_t edge = 0; edge < input_limits.size(); ++edge) {
        input_limits[edge] = std::min(input_limits[edge], (*allowed)[edge]);
      }
    }
  }
  ClockLoad load{
      .kind = LoadKind::kBuiltBuffer,
      .access_geom
      = {.point = input, .pin_layers = master.driver.input_layers, .movable_cell_span_dbu = CellSpanDbu(pose->geometry), .cell_footprint = footprint(*pose)},
      .pin_cap_pf = master.driver.liberty.input_cap_pf,
      .slew_limit_ns = std::ranges::min(input_limits),
      .arrival_min_ns = window->min_ns,
      .arrival_max_ns = window->max_ns,
      .polarity = polarity,
      .sink_weight = weight,
      .receiver_cell = &master.driver.liberty,
      .electrical = master.driver.input_limits,
      .late_arrivals = window->late,
  };
  load.electrical.slew_ns = {input_limits[0], input_limits[1]};
  if (has_built && !usesPromotedTrunkAccess() && !pricesPromotedPartitions() && (!usesPromotedReach() || loads.size() > 1U) && !access.built_buffer_detours) {
    access.built_buffer_detours = _routing->pinAccessDetours(output, loads, PinAccessLoads::kBuiltBuffers);
  }
  return DriverChoice{&master,         *pose, anchor.kind, load, output, std::move(*route), 0.0, access.built_buffer_detours.value_or(0U), _placement_revision,
                      safe_output_slew};
}

auto DriverPlacement::recertifyAt(const DriverChoice& current, const MasterTiming& master, std::span<const ClockLoad> loads) const
    -> std::optional<DriverChoice>
{
  if (master.driver.liberty.timing_arc.negative_unate != current.master->driver.liberty.timing_arc.negative_unate) {
    return std::nullopt;
  }
  return certify(master, {AnchorKind::kExplicit, current.output}, loads, current.load.polarity, current.load.sink_weight, false);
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
    const auto& pose = placeAnchor(source_anchor, master->driver.geometry);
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

auto DriverPlacement::minSingleEntrySourceCap(const std::shared_ptr<const LocalLegalization::PreparedCellEnvironment>& placement_override, double cap_limit_pf,
                                              bool independent_routes) const -> std::optional<SingleEntrySourceCap>
{
  std::optional<SingleEntrySourceCap> minimum;
  const DriverAnchor source_anchor{AnchorKind::kExplicit, _source};
  for (const auto* master : _masters_by_area) {
    const auto& cell = master->driver.liberty;
    if (!cell.timing_arc.positive_unate) {
      continue;
    }
    const auto placed
        = placement_override ? place(placement_override, source_anchor, master->driver.geometry) : placeAnchor(source_anchor, master->driver.geometry);
    if (!placed) {
      continue;
    }
    const auto input = terminalAt(*placed, placed->geometry.input_offset_dbu);
    const ClockLoad load{
        .kind = LoadKind::kBuiltBuffer,
        .access_geom = {.point = input, .pin_layers = master->driver.input_layers},
        .pin_cap_pf = cell.input_cap_pf,
    };
    const auto route = _routing->measure(_source, std::span(&load, 1U), _source_layers);
    if (!route) {
      continue;
    }
    const double actual = std::max(route->physical_load_pf, route->timing_load_pf);
    if (cap_limit_pf > 0.0 && actual > cap_limit_pf) {
      continue;
    }
    double full_track = route->fullTrackLoadPf();
    if ((_routing->hasPinAccessObstructions() || _routing->hasTrackPromotion()) && _routing->hasSpatialCoupling() && cap_limit_pf > 0.0) {
      full_track = std::max(full_track, RouteEstimator::projectedDriverLoadPf(*route, cap_limit_pf, true, false, independent_routes));
    }
    if (!minimum || full_track < minimum->full_track_pf || (full_track == minimum->full_track_pf && actual < minimum->actual_pf)) {
      minimum = SingleEntrySourceCap{.actual_pf = actual, .full_track_pf = full_track};
    }
  }
  return minimum;
}

auto DriverPlacement::selectRepeaterAt(const ClockLoad& child, const Point<int>& point, double input_cap_limit_pf, SingleLoadFallback fallback,
                                       const MasterTiming* required_master, bool optimize_delay) const -> std::optional<DriverChoice>
{
  const DriverAnchor anchor{AnchorKind::kExplicit, point};
  if (auto choice = selectRepeater(child, anchor, input_cap_limit_pf, true, true, required_master, optimize_delay)) {
    return choice;
  }
  if (fallback == SingleLoadFallback::kDisallow) {
    return std::nullopt;
  }
  if (auto choice = selectRepeater(child, anchor, input_cap_limit_pf, true, false, required_master, optimize_delay)) {
    return choice;
  }
  return fallback == SingleLoadFallback::kAllow ? selectRepeater(child, anchor, input_cap_limit_pf, false, false, required_master, optimize_delay)
                                                : std::nullopt;
}

auto DriverPlacement::selectRepeater(const ClockLoad& child, const DriverAnchor& anchor, double input_cap_limit_pf, bool robust, bool enforce_trunk_slew,
                                     const MasterTiming* required_master, bool optimize_delay) const -> std::optional<DriverChoice>
{
  std::optional<DriverChoice> best;
  for (const auto* master : _masters_by_area) {
    if (required_master != nullptr && master != required_master) {
      continue;
    }
    const auto& cell = master->driver.liberty;
    if (!optimize_delay && best && cell.area_um2 > best->master->driver.liberty.area_um2) {
      break;
    }
    const double cap_limit = robust ? master->loadLimitPf(terminal(child)) : master->hard_cap_pf;
    if (!cell.timing_arc.positive_unate || child.pin_cap_pf > cap_limit || cell.input_cap_pf > input_cap_limit_pf) {
      continue;
    }
    auto choice = certify(*master, anchor, std::span(&child, 1U), child.polarity, child.sink_weight, robust, enforce_trunk_slew);
    if (!choice || choice->load.access_geom.point == child.access_geom.point || choice->output == child.access_geom.point) {
      continue;
    }
    // Include the loading cost on the previous repeater when pricing a long edge.
    choice->score_ns = choice->load.arrival_max_ns - child.arrival_max_ns;
    if (optimize_delay) {
      choice->score_ns += master->slope_ns_per_pf * cell.input_cap_pf;
    }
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
  const bool aggregate_trunks = (selection == Selection::kPack || selection == Selection::kMerge)
                                && std::ranges::any_of(loads, [](const auto& load) { return load.kind == LoadKind::kBuiltBuffer; });
  // A packed trunk can use more of its characterized slew range while the
  // driver, every receiver and the full-track route still pass their hard limits.
  return !choice && (loads.size() == 1U || aggregate_trunks) ? selectWithLimits(loads, upstream_polarity, anchors, selection, false) : std::move(choice);
}

auto DriverPlacement::selectWithLimits(std::span<const ClockLoad> loads, Polarity upstream_polarity, std::span<const DriverAnchor> anchors, Selection selection,
                                       bool robust, double max_area) const -> std::optional<DriverChoice>
{
  if (loads.empty() || std::ranges::any_of(loads, [&](const auto& load) -> bool { return load.polarity != loads.front().polarity; })) {
    return std::nullopt;
  }
  const bool invert = upstream_polarity != loads.front().polarity;
  const auto weight
      = std::accumulate(loads.begin(), loads.end(), std::size_t{0U}, [](std::size_t sum, const auto& load) -> std::size_t { return sum + load.sink_weight; });
  const auto pin_cap = std::accumulate(loads.begin(), loads.end(), 0.0, [](double sum, const auto& load) -> double { return sum + load.pin_cap_pf; });
  const auto& upstream_master = _timing->masters().front();
  const bool all_terminal = std::ranges::all_of(loads, terminal);
  const bool hard_trunk = !robust && std::ranges::any_of(loads, [](const auto& load) { return load.kind == LoadKind::kBuiltBuffer; });
  const bool contraction = selection == Selection::kContraction;
  const bool depth = selection == Selection::kDepth;
  const bool upper_partition = !all_terminal && pricesPromotedPartitions();
  const bool upper_merge
      = upper_partition || (!usesPromotedReach() && _independent_route && _routing->hasTrackPromotion() && (selection == Selection::kMerge || depth));
  const bool prices_crossing = !_independent_route && !all_terminal && _routing->hasPinAccessObstructions()
                               && (selection == Selection::kMerge || selection == Selection::kClosure || depth);
  const bool prices_source = selection == Selection::kClosure || selection == Selection::kMerge || contraction || depth;
  // A wide local trunk trades drive strength against routed delay and
  // the input load passed to the next stage. Closure and leaf choices
  // continue to use their area and source-route objectives.
  const bool prices_trunk_delay = needsLongTrunk() && !all_terminal && loads.size() >= 2U
                                  && (selection == Selection::kLevel || selection == Selection::kPack || selection == Selection::kMerge);
  const bool prices_source_wire = selection == Selection::kClosure && !all_terminal;
  std::optional<DriverChoice> minimum;
  std::tuple<std::size_t, bool, double, double, double, double> minimum_key;
  PinAccessCache access_cache;
  auto* cached = _routing->hasPinAccessObstructions() && loads.size() > 1U ? &access_cache : nullptr;
  std::optional<double> fully_legal_area;
  for (const auto* entry : _masters_by_area) {
    const auto& master = *entry;
    const auto& cell = master.driver.liberty;
    if (cell.area_um2 > max_area) {
      break;
    }
    if (!contraction && !depth && !hard_trunk && !prices_trunk_delay
        && ((minimum && (upper_merge || minimum->pin_access_detours == 0U) && cell.area_um2 > minimum->master->driver.liberty.area_um2)
            || (fully_legal_area && cell.area_um2 > *fully_legal_area))) {
      break;
    }
    const double cap_limit = robust ? master.loadLimitPf(all_terminal) : master.hard_cap_pf;
    if (cell.timing_arc.negative_unate != invert || pin_cap > cap_limit) {
      continue;
    }
    bool all_anchors_legal = true;
    const auto consider = [&](const DriverAnchor& anchor) {
      auto choice = certify(master, anchor, loads, upstream_polarity, weight, robust, true, cached);
      if (!choice) {
        all_anchors_legal = false;
        return;
      }
      const auto& load = choice->load;
      const double stage_cost = load.arrival_max_ns + upstream_master.slope_ns_per_pf * cell.input_cap_pf;
      choice->score_ns = stage_cost + (load.arrival_max_ns - load.arrival_min_ns);
      if (upper_partition && (selection == Selection::kLevel || selection == Selection::kPack)) {
        const double limit = LoadConstrainedCap(master.hard_cap_pf, master.driver.output_limits.cap_forced, loads);
        const double projected = RouteEstimator::projectedDriverLoadPf(choice->route, limit, true, false, true);
        choice->score_ns += master.slope_ns_per_pf * std::max(0.0, projected - choice->route.timing_load_pf);
      }
      if (prices_source) {
        const double distance_um = _routing->distance(_source, load.access_geom.point) / _routing->rc().dbu_per_um;
        choice->score_ns += _timing->bufferedDelayPerUm() * distance_um;
      }
      double wire = choice->route.wirelength_um;
      if (prices_source_wire) {
        const auto source_route = _routing->measure(_source, std::span(&load, 1U), _source_layers);
        if (!source_route) {
          all_anchors_legal = false;
          return;
        }
        wire += source_route->wirelength_um;
      }
      // Keep explicit closure joins ordered on their real source leg.
      const auto [first, second] = prices_source_wire ? std::pair{wire, choice->score_ns} : std::pair{choice->score_ns, wire};
      // A qualified upper merge is already priced on the capacity-aware map.
      const auto crossing_cost = upper_merge ? 0U : choice->pin_access_detours;
      const double crossing_um = prices_crossing ? _routing->trunkPinAccessCrossingUm(choice->output, loads)
                                                       + (prices_source_wire ? _routing->pinAccessCrossingUm(_source, load.access_geom.point) : 0.0)
                                                 : 0.0;
      // A hard-slew fallback compares end-to-end delay before area.
      const auto key = contraction || depth || prices_trunk_delay ? std::tuple{crossing_cost, false, crossing_um, choice->score_ns, cell.area_um2, wire}
                       : hard_trunk && !choice->safe_output_slew  ? std::tuple{crossing_cost, true, crossing_um, stage_cost, cell.area_um2, wire}
                                                                  : std::tuple{crossing_cost, false, crossing_um, cell.area_um2, first, second};
      if (!minimum || key < minimum_key) {
        minimum_key = key;
        minimum = std::move(choice);
      }
    };
    std::ranges::for_each(anchors, consider);
    // When legalization pushes a single-load driver onto the far side of a
    // routing obstacle, offer the obstacle-bypass corners as escape anchors.
    if (_routing->hasRoutingObstructions() && loads.size() == 1U && selection != Selection::kClosure && !anchors.empty()) {
      if (const auto& pose = placeAnchor(anchors.front(), master.driver.geometry)) {
        const auto output = terminalAt(*pose, pose->geometry.output_offset_dbu);
        for (const auto& escape : _routing->detourEscapeAnchors(output, loads)) {
          if (std::ranges::find(anchors, escape, &DriverAnchor::point) == anchors.end()) {
            consider({AnchorKind::kMacroEscape, escape});
          }
        }
      }
    }
    // Legalization can snap a median across a wall. The load locations
    // provide additional local anchors when the usual candidates cross it.
    if (!all_terminal && minimum
        && ((minimum->pin_access_detours != 0U && (selection == Selection::kLevel || selection == Selection::kPack || selection == Selection::kMerge))
            || (std::get<2>(minimum_key) > 0.0 && ((selection == Selection::kMerge && anchors.size() > 1U) || depth)))) {
      for (const auto& load : loads) {
        const auto point = load.access_geom.point;
        if (std::ranges::find(anchors, point, &DriverAnchor::point) == anchors.end()) {
          consider({AnchorKind::kExplicit, point});
        }
      }
    }
    // Once a master can drive every tried anchor, wider cells are unnecessary
    // to unlock a load-side placement that failed certification.
    if (all_anchors_legal && minimum && minimum->master == entry) {
      fully_legal_area = cell.area_um2;
    }
  }
  return minimum;
}

}  // namespace icts::clustering

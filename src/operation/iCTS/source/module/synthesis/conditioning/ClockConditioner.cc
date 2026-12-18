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
/**
 * @file ClockConditioner.cc
 * @brief Authorized root-buffer absorption and root-mux sizing and placement.
 */
#include "synthesis/conditioning/ClockConditioner.hh"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <limits>
#include <map>
#include <numeric>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_set>
#include <utility>
#include <vector>

#include "LogTable.hh"
#include "Logger.hh"
#include "adapter/fast_sta/liberty/FastSTALiberty.hh"
#include "config/Config.hh"
#include "constraints/ElectricalLimits.hh"
#include "design/Clock.hh"
#include "design/Design.hh"
#include "design/InstEditAuthority.hh"
#include "io/Wrapper.hh"
#include "routing/legalization/ClockCellPlacement.hh"
#include "routing/legalization/LocalLegalization.hh"
#include "synthesis/model/StageTimingModel.hh"

namespace icts {
namespace {

auto retireable(const Design& design, const Clock& clock, const Wrapper& wrapper, const Net& net) -> bool
{
  return clock.get_clock_source_net() != &net && clock.get_clock_net_name() != net.get_name() && !design.constrained_nets().contains(net.get_name())
         && !design.dont_touch_nets().contains(net.get_name()) && wrapper.hasOnlyClockDesignNetPins(design, net.get_name())
         && !wrapper.hasPreexistingNetRouting(net.get_name());
}

auto absorbBuffer(Design& design, Clock& clock, const ClockPropagationArc& arc, Wrapper& wrapper) -> bool
{
  if (arc.origin != ClockPropagationOrigin::kTracedInput || arc.kind != ClockPropagationKind::kBuffer || !arc.inst->is_buffer()
      || wrapper.hasNonPgSpecialNetConnection(arc.inst->get_name())) {
    return false;
  }
  const auto ports = wrapper.queryBufferPorts(arc.inst->get_cell_master());
  const auto geometry = wrapper.queryCellMasterGeometry(arc.inst->get_cell_master());
  auto* upstream = arc.input_pin->get_net();
  auto* downstream = arc.output_pin->get_net();
  if (!ports || !geometry || geometry->signal_pin_offsets.size() != 2U || ports->input != arc.input_pin->get_name()
      || ports->output != arc.output_pin->get_name() || upstream == nullptr || downstream == nullptr || upstream == downstream
      || wrapper.hasPreexistingNetRouting(upstream->get_name()) || wrapper.hasPreexistingNetRouting(downstream->get_name())) {
    return false;
  }
  const bool serial = upstream->get_loads().size() == 1U && upstream->get_loads().front() == arc.input_pin && upstream->get_ignore_loads().empty();
  const auto drivers = wrapper.countClockNetDrivers(upstream->get_name());
  const InstEditContext authority{.input_driver_count = drivers, .constraints_unresolved = !design.edit_constraints_resolved()};
  if (serial && retireable(design, clock, wrapper, *upstream)) {
    return design.absorbPreexistingClockBuffer(clock, *arc.inst, *upstream, authority);
  }
  // The downstream net is only dispensable when the upstream net must keep
  // its identity. An unmodeled branch on a nominally serial stage is not a
  // safe basis for changing the driver's load.
  if (retireable(design, clock, wrapper, *downstream)
      && (!serial || design.constrained_nets().contains(upstream->get_name()) || clock.get_clock_source_net() == upstream
          || clock.get_clock_net_name() == upstream->get_name())) {
    return design.absorbPreexistingClockBuffer(clock, *arc.inst, *downstream, authority);
  }
  return false;
}

auto absorbInverterPair(Design& design, Clock& clock, const std::vector<ClockPropagationArc>& arcs, Wrapper& wrapper) -> bool
{
  for (const auto& first : arcs) {
    if (first.origin != ClockPropagationOrigin::kTracedInput || first.kind != ClockPropagationKind::kInverter || !first.inst->is_inverter()) {
      continue;
    }
    const auto first_ports = wrapper.queryBufferPorts(first.inst->get_cell_master());
    const auto first_geom = wrapper.queryCellMasterGeometry(first.inst->get_cell_master());
    auto* upstream = first.input_pin->get_net();
    auto* mid = first.output_pin->get_net();
    if (!first_ports || !first_geom || first_geom->signal_pin_offsets.size() != 2U || first_ports->input != first.input_pin->get_name()
        || first_ports->output != first.output_pin->get_name() || upstream == nullptr || mid == nullptr || upstream == mid || mid->get_loads().size() != 1U
        || !mid->get_ignore_loads().empty()) {
      continue;
    }
    auto* second_input = mid->get_loads().front();
    const auto* second = clock.findPropagationArc(second_input);
    if (second == nullptr || second->inst == first.inst || second->input_pin != second_input || second->origin != ClockPropagationOrigin::kTracedInput
        || second->kind != ClockPropagationKind::kInverter || !second->inst->is_inverter()) {
      continue;
    }
    const auto second_ports = wrapper.queryBufferPorts(second->inst->get_cell_master());
    const auto second_geom = wrapper.queryCellMasterGeometry(second->inst->get_cell_master());
    auto* downstream = second->output_pin->get_net();
    if (!second_ports || !second_geom || second_geom->signal_pin_offsets.size() != 2U || second_ports->input != second->input_pin->get_name()
        || second_ports->output != second->output_pin->get_name() || downstream == nullptr || downstream == mid || downstream == upstream
        || wrapper.hasNonPgSpecialNetConnection(first.inst->get_name()) || wrapper.hasNonPgSpecialNetConnection(second->inst->get_name())) {
      continue;
    }
    if (!retireable(design, clock, wrapper, *mid) || !retireable(design, clock, wrapper, *downstream)
        || wrapper.hasPreexistingNetRouting(upstream->get_name())) {
      continue;
    }
    const InstEditContext authority{.input_driver_count = wrapper.countClockNetDrivers(upstream->get_name()),
                                    .constraints_unresolved = !design.edit_constraints_resolved()};
    if (design.absorbPreexistingInverterPair(clock, *first.inst, *second->inst, authority)) {
      return true;
    }
  }
  return false;
}

auto isPreservedEditReason(InstEditReason reason) -> bool
{
  return reason == InstEditReason::kForbiddenPlacementFixed || reason == InstEditReason::kForbiddenPlacementCover
         || reason == InstEditReason::kForbiddenPlacementUnknown || reason == InstEditReason::kForbiddenDontTouch
         || reason == InstEditReason::kForbiddenSizeOnly;
}

auto reportDissolveSummary(const Design& design, const Clock& clock, const Wrapper& wrapper, std::size_t dissolved_buffers, std::size_t dissolved_inv_pairs)
    -> void
{
  std::size_t preserved = 0U;
  std::size_t skipped = 0U;
  std::map<std::string, std::size_t> reason_counts;
  for (const auto& arc : clock.get_propagation_arcs()) {
    if (arc.origin != ClockPropagationOrigin::kTracedInput || arc.inst == nullptr
        || (arc.kind != ClockPropagationKind::kBuffer && arc.kind != ClockPropagationKind::kInverter)) {
      continue;
    }
    auto* upstream = arc.input_pin == nullptr ? nullptr : arc.input_pin->get_net();
    auto* downstream = arc.output_pin == nullptr ? nullptr : arc.output_pin->get_net();
    InstEditContext context;
    context.constraints_unresolved = !design.edit_constraints_resolved();
    context.input_driver_count = upstream == nullptr ? 0U : wrapper.countClockNetDrivers(upstream->get_name());
    if (downstream != nullptr) {
      context.output_net_is_constrained = design.constrained_nets().contains(downstream->get_name())
                                          || design.dont_touch_nets().contains(downstream->get_name()) || clock.get_clock_source_net() == downstream
                                          || clock.get_clock_net_name() == downstream->get_name();
    }
    const auto decision = JudgeInstEdit(*arc.inst, InstEditAction::kRemove, context);
    std::string reason;
    if (!decision.allowed) {
      if (isPreservedEditReason(decision.reason)) {
        ++preserved;
        reason = ToString(decision.reason);
      } else {
        ++skipped;
        if (arc.kind == ClockPropagationKind::kInverter && decision.reason == InstEditReason::kForbiddenPolarityFlip) {
          reason = "single_inverter";
        } else {
          reason = ToString(decision.reason);
        }
      }
    } else {
      ++skipped;
      reason = "net_not_retireable";
    }
    ++reason_counts[reason];
  }
  EmitLogTable(
      Loc::current(), "CTS Clock Source Dissolve", {"Clock", "Dissolved Buffers", "Dissolved INV Pairs", "Preserved", "Skipped"},
      {{clock.get_clock_name(), ToLogTableCell(dissolved_buffers), ToLogTableCell(dissolved_inv_pairs), ToLogTableCell(preserved), ToLogTableCell(skipped)}});
  if (!reason_counts.empty()) {
    LogTableRows reason_rows;
    reason_rows.reserve(reason_counts.size());
    for (const auto& [reason, count] : reason_counts) {
      reason_rows.push_back({clock.get_clock_name(), reason, ToLogTableCell(count)});
    }
    EmitLogTable(Loc::current(), "CTS Clock Source Dissolve Reasons", {"Clock", "Reason", "Count"}, reason_rows);
  }
}

auto distributionLoads(const Clock& clock, const Net& root) -> std::vector<const Pin*>
{
  std::vector<const Net*> pending{&root};
  std::unordered_set<const Net*> visited;
  std::vector<const Pin*> sinks;
  while (!pending.empty()) {
    const auto* net = pending.back();
    pending.pop_back();
    if (!visited.insert(net).second) {
      continue;
    }
    for (const auto* pin : net->get_loads()) {
      const auto* arc = clock.findPropagationArc(pin);
      if (arc != nullptr && arc->input_pin == pin && (arc->kind == ClockPropagationKind::kBuffer || arc->kind == ClockPropagationKind::kInverter)
          && arc->output_pin->get_net() != nullptr) {
        pending.push_back(arc->output_pin->get_net());
      } else {
        sinks.push_back(pin);
      }
    }
  }
  return sinks;
}

auto median(std::vector<double> values) -> double
{
  std::ranges::sort(values);
  return std::midpoint(values[(values.size() - 1U) / 2U], values[values.size() / 2U]);
}

auto midpoint(const Point<int>& lhs, const Point<int>& rhs) -> Point<int>
{
  return {std::midpoint(lhs.get_x(), rhs.get_x()), std::midpoint(lhs.get_y(), rhs.get_y())};
}

using Distance = std::int64_t;
using PlacementRank = std::tuple<Distance, Distance, Distance>;

auto l1(const Point<int>& a, const Point<int>& b) -> Distance
{
  return std::abs(static_cast<Distance>(a.get_x()) - b.get_x()) + std::abs(static_cast<Distance>(a.get_y()) - b.get_y());
}

struct GeometryScore
{
  Distance radius;
  Distance distance_sum;
  Distance upstream;

  auto rank(Distance count) const -> PlacementRank { return {(upstream + radius) * count + distance_sum, radius, upstream}; }
};

struct AxisDistances
{
  std::vector<Distance> coordinates;
  std::vector<Distance> prefix;

  auto prepare() -> void
  {
    std::ranges::sort(coordinates);
    prefix.resize(coordinates.size() + 1U);
    std::partial_sum(coordinates.begin(), coordinates.end(), prefix.begin() + 1);
  }

  auto median() const -> Distance { return std::midpoint(coordinates[(coordinates.size() - 1U) / 2U], coordinates[coordinates.size() / 2U]); }

  auto sum(Distance value) const -> Distance
  {
    const auto left = std::ranges::upper_bound(coordinates, value) - coordinates.begin();
    const auto left_sum = prefix.at(static_cast<std::size_t>(left));
    return left * value - left_sum + prefix.back() - left_sum - (std::ssize(coordinates) - left) * value;
  }
};

template <typename Rank>
auto minimizeLine(Distance lo, Distance hi, const Rank& rank) -> Distance
{
  while (hi - lo > 2) {
    const auto third = (hi - lo) / 3;
    const auto left = lo + third;
    const auto right = hi - third;
    if (rank(left) <= rank(right)) {
      hi = right;
    } else {
      lo = left + 1;
    }
  }
  auto best = lo;
  for (auto pos = lo + 1; pos <= hi; ++pos) {
    if (rank(pos) < rank(best)) {
      best = pos;
    }
  }
  return best;
}

auto floorHalf(Distance value) -> Distance
{
  return value / 2 - (value % 2 < 0 ? 1 : 0);
}

struct RootPlacement
{
  AxisDistances xs;
  AxisDistances ys;
  Distance min_sum = std::numeric_limits<Distance>::max();
  Distance max_sum = std::numeric_limits<Distance>::lowest();
  Distance min_dif = std::numeric_limits<Distance>::max();
  Distance max_dif = std::numeric_limits<Distance>::lowest();
  Point<int> farthest;
  Point<int> driver;

  RootPlacement(const Point<int>& upstream, const Point<int>& original, const std::vector<const Pin*>& loads)
      : farthest(loads.front()->get_location()), driver(upstream)
  {
    xs.coordinates.reserve(loads.size());
    ys.coordinates.reserve(loads.size());
    for (const auto* pin : loads) {
      const auto p = pin->get_location();
      const Distance x = p.get_x();
      const Distance y = p.get_y();
      xs.coordinates.push_back(x);
      ys.coordinates.push_back(y);
      min_sum = std::min(min_sum, x + y);
      max_sum = std::max(max_sum, x + y);
      min_dif = std::min(min_dif, x - y);
      max_dif = std::max(max_dif, x - y);
      if (l1(p, original) > l1(farthest, original)) {
        farthest = p;
      }
    }
    xs.prepare();
    ys.prepare();
  }

  auto score(Distance x, Distance y) const -> GeometryScore
  {
    return {.radius = std::max({x + y - min_sum, max_sum - (x + y), x - y - min_dif, max_dif - (x - y)}),
            .distance_sum = xs.sum(x) + ys.sum(y),
            .upstream = std::abs(x - driver.get_x()) + std::abs(y - driver.get_y())};
  }

  auto score(const Point<int>& point) const -> GeometryScore { return score(point.get_x(), point.get_y()); }

  auto rank(Distance x, Distance y) const -> PlacementRank { return score(x, y).rank(std::ssize(xs.coordinates)); }

  auto minimize(const Point<int>& bbox, const Point<int>& med, const Point<int>& original) const -> Point<int>
  {
    const auto lo_x = std::min(xs.coordinates.front(), static_cast<Distance>(driver.get_x()));
    const auto hi_x = std::max(xs.coordinates.back(), static_cast<Distance>(driver.get_x()));
    const auto lo_y = std::min(ys.coordinates.front(), static_cast<Distance>(driver.get_y()));
    const auto hi_y = std::max(ys.coordinates.back(), static_cast<Distance>(driver.get_y()));
    Distance best_x = bbox.get_x();
    Distance best_y = bbox.get_y();
    const auto consider = [&](Distance x, Distance y) -> void {
      if (rank(x, y) < rank(best_x, best_y)) {
        best_x = x;
        best_y = y;
      }
    };
    constexpr std::array directions{std::pair{1, 0}, std::pair{0, 1}, std::pair{1, 1}, std::pair{1, -1}};
    for (const auto& start : {bbox, med, original}) {
      auto x = std::clamp<Distance>(start.get_x(), lo_x, hi_x);
      auto y = std::clamp<Distance>(start.get_y(), lo_y, hi_y);
      for (;;) {
        const auto previous = std::pair{x, y};
        for (const auto& [dx, dy] : directions) {
          auto lo = dx == 0 ? lo_y - y : lo_x - x;
          auto hi = dx == 0 ? hi_y - y : hi_x - x;
          if (dy != 0) {
            lo = std::max(lo, dy > 0 ? lo_y - y : y - hi_y);
            hi = std::min(hi, dy > 0 ? hi_y - y : y - lo_y);
          }
          const auto line = [&](Distance step) -> PlacementRank { return rank(x + dx * step, y + dy * step); };
          const auto step = minimizeLine(lo, hi, line);
          if (line(step) < line(0)) {
            x += dx * step;
            y += dy * step;
          }
        }
        if (previous == std::pair{x, y}) {
          break;
        }
      }
      consider(x, y);
    }

    // For fixed x the radius is a constant plus |y - center|. Together
    // with |y - driver_y| this clamps a median to the interval between
    // the two breakpoints. An integer optimum is therefore a median,
    // driver_y, or the floor or ceiling of center. Both median endpoints
    // preserve the radius tie-break when the mean is flat between them.
    // The radius's two envelopes switch at these x values. Between
    // switches the rounded centers are affine with integer slope, so
    // minimizing on those lines also certifies the global lattice minimum.
    const auto rise_switch = floorHalf(max_dif + min_sum) + 1;
    const auto fall_switch = floorHalf(max_sum + min_dif) + 1;
    std::array boundaries{lo_x, std::clamp(rise_switch, lo_x, hi_x + 1), std::clamp(fall_switch, lo_x, hi_x + 1), hi_x + 1};
    std::ranges::sort(boundaries);
    for (std::size_t i = 1; i < boundaries.size(); ++i) {
      const auto lo = boundaries.at(i - 1);
      const auto hi = boundaries.at(i) - 1;
      if (lo > hi) {
        continue;
      }
      const auto twice_center = [&](Distance x) -> Distance { return std::max(x - min_dif, max_sum - x) - std::max(x - min_sum, max_dif - x); };
      const auto center = twice_center(lo);
      const auto slope = lo < hi ? (twice_center(lo + 1) - center) / 2 : 0;
      const auto& ys_sorted = ys.coordinates;
      const std::array lines{std::pair{Distance{0}, ys_sorted[(ys_sorted.size() - 1U) / 2U]}, std::pair{Distance{0}, ys_sorted[ys_sorted.size() / 2U]},
                             std::pair{Distance{0}, static_cast<Distance>(driver.get_y())}, std::pair{slope, floorHalf(center)},
                             std::pair{slope, -floorHalf(-center)}};
      for (const auto& [dy, y0] : lines) {
        const auto y_at = [&](Distance x) -> Distance { return y0 + dy * (x - lo); };
        const auto x = minimizeLine(lo, hi, [&](Distance x) -> PlacementRank { return rank(x, y_at(x)); });
        consider(x, y_at(x));
      }
    }
    return {static_cast<int>(best_x), static_cast<int>(best_y)};
  }

  auto targets(const Point<int>& original) const -> std::vector<Point<int>>
  {
    const Point<int> bbox{static_cast<int>(std::midpoint(xs.coordinates.front(), xs.coordinates.back())),
                          static_cast<int>(std::midpoint(ys.coordinates.front(), ys.coordinates.back()))};
    const Point<int> med{static_cast<int>(xs.median()), static_cast<int>(ys.median())};
    const Point<int> center{static_cast<int>((min_sum + max_sum + min_dif + max_dif) / 4), static_cast<int>((min_sum + max_sum - min_dif - max_dif) / 4)};
    const auto project = [&](const Point<int>& p) -> Point<int> {
      return {std::clamp(p.get_x(), std::min(driver.get_x(), farthest.get_x()), std::max(driver.get_x(), farthest.get_x())),
              std::clamp(p.get_y(), std::min(driver.get_y(), farthest.get_y()), std::max(driver.get_y(), farthest.get_y()))};
    };
    std::vector<Point<int>> points;
    for (const auto& point :
         {minimize(bbox, med, original), center, bbox, med, midpoint(bbox, med), midpoint(med, driver), project(bbox), project(med), original}) {
      if (std::ranges::find(points, point) == points.end()) {
        points.push_back(point);
      }
    }
    return points;
  }
};

auto tighter(double lhs, double rhs) -> double
{
  return lhs > 0.0 && rhs > 0.0 ? std::min(lhs, rhs) : std::max(lhs, rhs);
}

struct InputSafety
{
  std::string port;
  WrapperInputDriverNet net;
  double original_cap;
  std::vector<FastStaLibertyCell> driver_arcs;
};

auto inputSafety(Wrapper& wrapper, const std::string& instance, const std::string& master, const std::string& output, const WrapperCellMasterGeometry& geometry)
    -> std::optional<std::vector<InputSafety>>
{
  std::vector<InputSafety> result;
  for (const auto& [port, offset] : geometry.signal_pin_offsets) {
    if (port == output) {
      continue;
    }
    const auto cap = wrapper.queryMasterPinCapacitance(master, port);
    auto driver = wrapper.queryInstInputDriverNet(instance, port);
    if (!cap || !driver) {
      return std::nullopt;
    }
    InputSafety input{.port = port, .net = std::move(*driver), .original_cap = *cap, .driver_arcs = {}};
    for (const auto& from : input.net.driver_input_ports) {
      if (auto model = FastStaLiberty::extractCellArc(wrapper, input.net.driver_master, from, input.net.driver_port); model) {
        input.driver_arcs.push_back(std::move(*model));
      }
    }
    result.push_back(std::move(input));
  }
  return result;
}

auto characterizedAt(const FastStaLibertyArc& arc, double slew_ns, double cap_pf) -> bool
{
  for (const auto* tables : {&arc.delay_tables, &arc.slew_tables}) {
    for (const auto& table : *tables) {
      for (const auto& axis : table.axes) {
        if (axis.values.empty()) {
          continue;
        }
        if ((axis.kind == FastStaLibertyAxisKind::kInputSlew && slew_ns > axis.values.back())
            || (axis.kind == FastStaLibertyAxisKind::kOutputLoad && cap_pf > axis.values.back())) {
          return false;
        }
      }
    }
  }
  return true;
}

auto isBoundaryStageKind(ClockPropagationKind kind) -> bool
{
  return kind == ClockPropagationKind::kClockGate || kind == ClockPropagationKind::kIoPad || kind == ClockPropagationKind::kClockMux;
}

auto activeInputBufferedByCts(const Design& design, const Clock& clock, const Wrapper& wrapper, const Config& config, const Net& upstream) -> bool
{
  if (design.dont_touch_nets().contains(upstream.get_name()) || wrapper.isPreexistingRoutedNet(upstream.get_name()) || upstream.get_driver() == nullptr) {
    return false;
  }
  const auto* driver = upstream.get_driver();
  const ClockPropagationArc* driver_arc = nullptr;
  for (const auto& arc : clock.get_propagation_arcs()) {
    if (arc.origin == ClockPropagationOrigin::kTracedInput && arc.output_pin == driver) {
      driver_arc = &arc;
      break;
    }
  }
  if (driver_arc != nullptr && isBoundaryStageKind(driver_arc->kind)) {
    return true;
  }
  const bool over_fanout_tree_stage
      = driver_arc != nullptr && (driver_arc->kind == ClockPropagationKind::kBuffer || driver_arc->kind == ClockPropagationKind::kInverter)
        && config.get_max_fanout() != 0U && upstream.get_loads().size() + upstream.get_ignore_loads().size() > config.get_max_fanout();
  if (driver_arc != nullptr && !over_fanout_tree_stage) {
    return false;
  }
  return std::ranges::any_of(clock.get_loads(), [&](const Pin* load) -> bool { return load != nullptr && load->get_net() == &upstream; });
}

auto checkInputs(Wrapper& wrapper, const Config& config, const Clock& clock, const ClockRouteSegmentRc& clock_rc, const std::vector<InputSafety>& inputs,
                 const std::string& master, const std::string& active, bool active_input_buffered, const std::map<std::string, Point<int>>& positions,
                 const WrapperSignalRoutingAuthority& signal, double buffer_safe_cap) -> InstEditContext
{
  InstEditContext result{.constraints_unresolved = false};
  for (const auto& input : inputs) {
    const auto cap = wrapper.queryMasterPinCapacitance(master, input.port);
    if (!cap) {
      result.breaks_cap_bound = true;
      continue;
    }
    const auto& upstream = input.net;
    const auto original = upstream.original_input_location;
    const bool boundary_input = input.port == active;
    const bool buffered_input = boundary_input && active_input_buffered;
    const auto wire = [&](const Point<int>& location) -> std::pair<double, double> {
      const double x = std::abs(static_cast<double>(location.get_x()) - upstream.driver_location.get_x()) / clock_rc.dbu_per_um;
      const double y = std::abs(static_cast<double>(location.get_y()) - upstream.driver_location.get_y()) / clock_rc.dbu_per_um;
      if (boundary_input) {
        const double length_um = x + y;
        const double grounded_cap = length_um > 0.0 ? clock_rc.capacitance_end_pf + length_um * clock_rc.capacitance_per_um_pf : 0.0;
        const double timing_cap
            = length_um > 0.0 ? std::max(grounded_cap, clock_rc.timing_capacitance_end_pf + length_um * clock_rc.timing_capacitance_per_um_pf) : 0.0;
        return std::pair{timing_cap, length_um * clock_rc.resistance_per_um_ohm};
      }
      return std::pair{x * signal.horizontal->capacitance_pf_per_um + y * signal.vertical->capacitance_pf_per_um,
                       x * signal.horizontal->resistance_ohm_per_um + y * signal.vertical->resistance_ohm_per_um};
    };
    const auto [old_wire_cap, old_resistance] = wire(original);
    // An active clock input driven by a CTS-synthesized boundary region is re-routed and
    // buffered by CTS; all other clock and signal inputs keep their existing driver net and
    // must remain electrically legal at the candidate's moved coordinates.
    const auto [wire_cap, resistance] = wire(buffered_input ? original : positions.at(input.port));
    const double total = *cap + wire_cap + upstream.other_load_cap_pf + upstream.other_wire_cap_pf;
    double cap_limit = tighter(upstream.driver_cap_limit_pf.value_or(0.0), config.get_sdc_max_cap_pf());
    const double old_cap = input.original_cap + old_wire_cap + upstream.other_load_cap_pf + upstream.other_wire_cap_pf;
    if (boundary_input) {
      result.breaks_cap_bound |= *cap > std::min(config.get_max_cap(), buffer_safe_cap);
      if (!buffered_input) {
        cap_limit = tighter(cap_limit, config.get_max_cap());
      }
    }
    if (cap_limit > 0.0) {
      result.breaks_cap_bound |= (buffered_input && input.driver_arcs.empty() ? *cap : total) > cap_limit;
    }
    double slew_limit = tighter(upstream.driver_slew_limit_ns.value_or(0.0), config.get_sdc_max_transition_ns());
    if (const auto& receiver_pin = wrapper.queryLibertyElectricalPin(master, input.port); receiver_pin.max_slew_ns && *receiver_pin.max_slew_ns > 0.0) {
      slew_limit = tighter(slew_limit, *receiver_pin.max_slew_ns);
    }
    if (boundary_input && !buffered_input) {
      const double clock_slew_limit
          = tighter(tighter(config.get_max_buf_tran(), config.get_clock_buf_tran(clock.get_clock_name())), config.get_max_sink_tran());
      slew_limit = tighter(slew_limit, clock_slew_limit);
    }
    const double wire_delay = resistance * (*cap + wire_cap / 2.0) / 1000.0;
    const double old_wire_delay = old_resistance * (input.original_cap + old_wire_cap / 2.0) / 1000.0;
    if (input.driver_arcs.empty()) {
      if (upstream.top_level && boundary_input) {
        if (!buffered_input && slew_limit > 0.0) {
          const double root_slew = std::max(0.0, config.get_root_input_slew());
          const auto child = StageTimingModel::evaluateChild(
              DriverTiming{.delay_ns = {0.0, 0.0}, .slew_ns = {root_slew, root_slew}, .worst_slew_ns = {root_slew, root_slew}}, wire_delay, nullptr);
          result.breaks_slew_bound |= std::ranges::max(child.worst_slew_ns) > slew_limit;
        }
      } else {
        // A pin-only macro Liberty model has no waveform to extrapolate.
        // Preserve or improve both its modeled total load and receiver RC.
        result.breaks_slew_bound |= !buffered_input && (total > old_cap || wire_delay > old_wire_delay);
      }
      continue;
    }
    for (const auto& model : input.driver_arcs) {
      auto driver = model;
      const auto arcs = model.timing_arcs.empty() ? std::vector{model.timing_arc} : model.timing_arcs;
      driver.timing_arcs.clear();
      const double slew_in = tighter(driver.input_slew_limit_ns, config.get_max_sink_tran());
      for (const auto& variant : arcs) {
        driver.timing_arc = variant;
        driver.timing_arc.conditional = false;
        if (!characterizedAt(driver.timing_arc, slew_in, total)) {
          result.breaks_cap_bound = true;
          continue;
        }
        const auto timing = StageTimingModel::evaluateDriver(driver, {slew_in, slew_in}, total, FastStaAnalysisKind::kLate);
        if (!timing) {
          result.breaks_slew_bound = true;
          continue;
        }
        const auto child = StageTimingModel::evaluateChild(*timing, wire_delay, nullptr);
        result.breaks_slew_bound |= slew_limit > 0.0 && std::ranges::max(child.worst_slew_ns) > slew_limit;
      }
    }
  }
  return result;
}

auto timingFamily(Wrapper& wrapper, const Config& config, const ClockRouteSegmentRc& rc, double slew) -> std::optional<StageTimingModel>
{
  std::vector<DriverMaster> drivers;
  for (const auto& name : config.get_buffer_types()) {
    auto liberty = FastStaLiberty::extractBufferCell(wrapper, name);
    if (liberty) {
      if (auto geometry = wrapper.queryClockBufferGeometry(name, liberty->input_port, liberty->output_port); geometry) {
        drivers.push_back({.liberty = std::move(*liberty), .geometry = std::move(*geometry)});
      }
    }
  }
  const auto cap = config.has_sdc_max_cap() ? config.get_sdc_max_cap_pf() : config.get_max_cap();
  const double design_limit = config.has_sdc_max_transition() ? config.get_sdc_max_transition_ns() : config.get_max_buf_tran();
  return StageTimingModel::calibrate(drivers, rc, cap, slew, design_limit);
}

auto safeMuxCap(Wrapper& wrapper, const StageTimingModel& family, const ClockRouteSegmentRc& rc, const std::string& master, const std::string& input,
                const std::string& output, double cap, double slew) -> std::optional<double>
{
  auto liberty = FastStaLiberty::extractCellArc(wrapper, master, input, output);
  const auto geometry = wrapper.queryClockBufferGeometry(master, input, output);
  if (!liberty || !geometry) {
    return std::nullopt;
  }
  const auto arcs = liberty->timing_arcs.empty() ? std::vector{liberty->timing_arc} : liberty->timing_arcs;
  double safe = std::numeric_limits<double>::infinity();
  for (const auto& variant : arcs) {
    liberty->timing_arc = variant;
    liberty->timing_arc.conditional = false;
    const auto result = family.characterize({.liberty = *liberty, .geometry = *geometry}, rc, cap, slew);
    if (!result) {
      return std::nullopt;
    }
    safe = std::min(safe, result->safe_cap_pf);
  }
  return safe;
}

struct MuxPose
{
  LocalLegalization::CellPlacement placement;
  std::map<std::string, Point<int>> pins;
  GeometryScore cost;
  InstEditContext bounds;
};

auto normalizeMux(Design& design, Clock& clock, const ClockPropagationArc& arc, Wrapper& wrapper, const Config& config, ClockPlacementCache* placement_cache)
    -> std::string_view
{
  auto& inst = *arc.inst;
  if (wrapper.queryCombinationalClockGate(inst.get_cell_master(), arc.input_pin->get_name(), arc.output_pin->get_name())) {
    return "clock_gate_requires_built_tree";
  }
  const InstEditContext authority{.constraints_unresolved = !design.edit_constraints_resolved()};
  const auto move = JudgeInstEdit(inst, InstEditAction::kMove, authority);
  if (!move.allowed) {
    return ToString(move.reason);
  }
  if (design.preexisting_clock_edits().inst_edits.contains(inst.get_name())) {
    return "already_normalized";
  }
  const auto* upstream = arc.input_pin->get_net();
  const auto* downstream = arc.output_pin->get_net();
  if (upstream == nullptr || upstream->get_driver() == nullptr || downstream == nullptr) {
    return "missing_clock_path";
  }
  if (wrapper.hasPreexistingNetRouting(upstream->get_name()) || wrapper.hasPreexistingNetRouting(downstream->get_name())
      || wrapper.hasPreexistingRoutedInstConnection(inst.get_name())) {
    return "preexisting_routed_net";
  }
  const auto loads = distributionLoads(clock, *downstream);
  if (loads.empty()) {
    return "missing_distribution_loads";
  }
  const auto rc = wrapper.queryConfiguredClockRouteSegmentRcAffine(config);
  const double slew = config.has_sdc_max_transition() ? config.get_sdc_max_transition_ns() : config.get_max_buf_tran();
  const double target_slew = std::min(slew, config.get_clock_buf_tran(clock.get_clock_name()));
  auto family = timingFamily(wrapper, config, rc, target_slew);
  if (!family && target_slew < slew) {
    family = timingFamily(wrapper, config, rc, slew);
  }
  if (!family || rc.dbu_per_um <= 0) {
    return "buffer_family";
  }
  std::vector<double> caps;
  double safe_wire_um = 0.0;
  for (const auto& master : family->masters()) {
    caps.push_back(master.safe_cap_pf);
    safe_wire_um = std::max(safe_wire_um, master.safe_wirelength_um);
  }
  const auto buffer_safe_cap = std::ranges::max(caps);
  double total_cap = 0.0;
  for (const auto* load : loads) {
    const auto cap = wrapper.queryPinCapacitance(load);
    if (!cap) {
      return "missing_load_capacitance";
    }
    total_cap += *cap;
  }
  const auto origin = inst.get_location();
  const auto driver = upstream->get_driver()->get_location();
  const RootPlacement root(driver, origin, loads);
  const auto span = root.xs.coordinates.back() - root.xs.coordinates.front() + root.ys.coordinates.back() - root.ys.coordinates.front();
  if (loads.size() <= config.get_max_fanout() && total_cap <= buffer_safe_cap && static_cast<double>(span) / rc.dbu_per_um <= safe_wire_um) {
    return "single_stage";
  }
  const auto cap_limit = config.has_sdc_max_cap() ? config.get_sdc_max_cap_pf() : config.get_max_cap();
  const auto old_master = inst.get_cell_master();
  const auto input = arc.input_pin->get_name();
  const auto output = arc.output_pin->get_name();
  const auto original_geometry = wrapper.queryCellMasterGeometry(old_master);
  const auto original_cap = safeMuxCap(wrapper, *family, rc, old_master, input, output, cap_limit, slew);
  const auto cached = placement_cache == nullptr ? nullptr : placement_cache->environment(wrapper);
  auto environment = cached ? std::optional{*cached} : wrapper.queryClockPlacementEnvironment();
  const auto signal = wrapper.queryConfiguredSignalRoutingAuthority();
  if (!original_geometry || !original_cap) {
    return "original_master_model";
  }
  if (!environment || !signal.complete()) {
    return "physical_authority";
  }
  const auto inputs = inputSafety(wrapper, inst.get_name(), old_master, output, *original_geometry);
  if (!inputs) {
    return "input_driver_model";
  }
  if (std::ranges::any_of(*inputs, [&](const auto& candidate) -> bool { return wrapper.hasPreexistingNetRouting(candidate.net.net_name); })) {
    return "preexisting_routed_input_net";
  }
  if (std::ranges::any_of(*inputs, [&](const auto& candidate) -> bool { return design.dont_touch_nets().contains(candidate.net.net_name); })) {
    return "protected_input_net";
  }
  std::erase_if(environment->placed_instances, [&](const auto& placed) -> bool {
    return placed.name == inst.get_name() || design.preexisting_clock_edits().absorbed_insts.contains(placed.name)
           || design.preexisting_clock_edits().inst_edits.contains(placed.name);
  });
  for (const auto& [name, edit] : design.preexisting_clock_edits().inst_edits) {
    const auto geometry = wrapper.queryCellMasterGeometry(edit.new_master);
    const auto oriented = geometry && edit.new_orientation ? geometry->oriented(*edit.new_orientation) : std::nullopt;
    if (!oriented) {
      return "occupied_pose_geometry";
    }
    const auto origin = edit.new_location;
    environment->placed_instances.push_back(
        {.name = name,
         .cell_master = edit.new_master,
         .origin = origin,
         .orientation = *edit.new_orientation,
         .bounds = {origin.get_x(), origin.get_y(), origin.get_x() + oriented->footprint.width_dbu, origin.get_y() + oriented->footprint.height_dbu}});
  }
  const auto inst_fence_rects = wrapper.queryInstFenceRects(inst.get_name());
  if (!inst_fence_rects.has_value()) {
    return "fence_region_unavailable";
  }
  if (!inst_fence_rects->empty()) {
    environment->reserved_rects.clear();
    for (const auto& fence : environment->fence_regions) {
      if (std::ranges::binary_search(fence.inst_names, inst.get_name())) {
        continue;
      }
      environment->reserved_rects.insert(environment->reserved_rects.end(), fence.rects.begin(), fence.rects.end());
    }
  }
  const auto prepared = LocalLegalization::prepareCellEnvironment(*environment);
  const auto original_orientation = wrapper.queryInstOrientation(inst.get_name());
  if (!original_orientation) {
    return "original_orientation";
  }
  const auto original_cost = root.score(origin);
  const auto points = root.targets(origin);
  const auto count = std::ssize(loads);
  const auto original_rank = original_cost.rank(count);
  const auto target_cap = median(std::move(caps));
  const bool active_input_buffered = activeInputBufferedByCts(design, clock, wrapper, config, *upstream);
  bool master_eligible = false;
  bool legal_pose = false;
  bool improving_pose = false;
  const auto pose = [&](const std::string& master, const Point<int>& target) -> std::optional<MuxPose> {
    const auto master_geometry = wrapper.queryCellMasterGeometry(master);
    if (!master_geometry) {
      return std::nullopt;
    }
    auto geometry = master_geometry->footprint;
    geometry.input_offset_dbu = master_geometry->signal_pin_offsets.at(input);
    geometry.output_offset_dbu = master_geometry->signal_pin_offsets.at(output);
    LocalLegalization::CellRequest request{
        .name = inst.get_name(),
        .desired_output = target + geometry.output_offset_dbu,
        .geometry = geometry,
        .allowed_region_rects = *inst_fence_rects,
    };
    const auto result = LocalLegalization::planCellAnchors({.cells = {request}, .prepared_environment = prepared, .additional_reserved_rects = {}});
    if (!result.success || result.placements.size() != 1U) {
      return std::nullopt;
    }
    const auto& placement = result.placements.front();
    auto transformed = master_geometry->oriented(placement.orientation);
    if (!transformed) {
      return std::nullopt;
    }
    for (auto& [name, pin] : transformed->signal_pin_offsets) {
      pin += placement.origin;
    }
    legal_pose = true;
    return MuxPose{.placement = placement, .pins = std::move(transformed->signal_pin_offsets), .cost = root.score(placement.origin), .bounds = {}};
  };
  const auto best_pose = [&](const std::string& master) -> std::optional<MuxPose> {
    std::optional<MuxPose> best;
    for (const auto& point : points) {
      auto candidate = pose(master, point);
      if (!candidate) {
        continue;
      }
      const auto& cost = candidate->cost;
      const auto row = std::ranges::find_if(environment->rows, [&](const auto& item) -> bool {
        const int y = candidate->placement.origin.get_y() - item.origin.get_y();
        return item.site_name == candidate->placement.geometry.site_name
               && (item.count_y == 1 ? y == 0 : y >= 0 && item.pitch_y_dbu > 0 && y % item.pitch_y_dbu == 0 && y / item.pitch_y_dbu < item.count_y);
      });
      const auto rank = cost.rank(count);
      if (row == environment->rows.end() || cost.upstream + cost.radius > original_cost.upstream + original_cost.radius + row->site_height_dbu
          || cost.radius >= original_cost.radius || cost.distance_sum > original_cost.distance_sum || std::get<0>(rank) >= std::get<0>(original_rank)) {
        continue;
      }
      improving_pose = true;
      candidate->bounds = checkInputs(wrapper, config, clock, rc, *inputs, master, input, active_input_buffered, candidate->pins, signal, buffer_safe_cap);
      const auto action = master == old_master ? InstEditAction::kMove : InstEditAction::kResize;
      if (JudgeInstEdit(inst, action, candidate->bounds).allowed && (!best || rank < best->cost.rank(count))) {
        best = std::move(candidate);
      }
    }
    return best;
  };
  std::optional<MuxPose> winner;
  std::string winner_master;
  std::optional<std::tuple<bool, double, double, std::string>> winner_rank;
  const auto compatible = wrapper.queryCompatibleMasters(old_master, input, output);
  for (const auto& name : compatible) {
    const auto safe = safeMuxCap(wrapper, *family, rc, name, input, output, cap_limit, slew);
    const auto area = wrapper.queryCellAreaUm2(name);
    if (!safe || !area || *safe < *original_cap) {
      continue;
    }
    master_eligible = true;
    const bool meets_target = *safe >= target_cap;
    const auto rank = std::tuple{!meets_target, meets_target ? *area : -*safe, meets_target ? -*safe : *area, name};
    if (winner_rank && rank >= *winner_rank) {
      continue;
    }
    if (auto candidate = best_pose(name); candidate) {
      winner_rank = rank;
      winner_master = name;
      winner = std::move(candidate);
    }
  }
  if (!winner) {
    if (!master_eligible) {
      return "compatible_masters";
    }
    if (!legal_pose) {
      return "placement_legality";
    }
    return improving_pose ? "input_bounds" : "no_improving_pose";
  }
  const auto& placement = winner->placement;
  const PreexistingInstEdit edit{.inst_name = inst.get_name(),
                                 .original_master = old_master,
                                 .new_master = winner_master,
                                 .original_location = origin,
                                 .new_location = placement.origin,
                                 .original_orientation = original_orientation,
                                 .new_orientation = placement.orientation};
  if (!design.editPreexistingClockMux(clock, inst, edit, winner->pins, winner->bounds)) {
    return "edit_rejected";
  }
  const auto to_um = [&](Distance distance) -> double { return static_cast<double>(distance) / rc.dbu_per_um; };
  CTSLOG.info(Loc::current(), "Clock source normalization: moved/resized inst=", edit.inst_name, ", master=", old_master, "->", winner_master,
              ", origin=", origin, "->", placement.origin, ", orient=", static_cast<int>(placement.orientation), ", R_down=", to_um(original_cost.radius), "->",
              to_um(winner->cost.radius), " um, D_mean=", to_um(original_cost.distance_sum) / static_cast<double>(count), "->",
              to_um(winner->cost.distance_sum) / static_cast<double>(count), " um, L_up=", to_um(original_cost.upstream), "->", to_um(winner->cost.upstream),
              " um");
  return {};
}

}  // namespace

auto ConditionClockNetwork(Design& design, Clock& clock, Wrapper& wrapper, const Config& config, ClockPlacementCache* placement_cache) -> std::string
{
  if (!design.edit_constraints_resolved() || design.findClock(clock.get_clock_name(), clock.get_clock_net_name()) != &clock) {
    return {};
  }
  std::size_t dissolved_buffers = 0U;
  std::size_t dissolved_inv_pairs = 0U;
  for (;;) {
    auto arcs = clock.get_propagation_arcs();
    if (std::ranges::any_of(arcs, [&](const auto& arc) -> bool { return absorbBuffer(design, clock, arc, wrapper); })) {
      ++dissolved_buffers;
      continue;
    }
    if (absorbInverterPair(design, clock, arcs, wrapper)) {
      ++dissolved_inv_pairs;
      continue;
    }
    break;
  }
  if (dissolved_buffers != 0U) {
    CTSLOG.info(Loc::current(), "Clock source normalization: clock=", clock.get_clock_name(), ", absorbed_buffers=", dissolved_buffers,
                ", retired_nets=", dissolved_buffers);
  }
  reportDissolveSummary(design, clock, wrapper, dissolved_buffers, dissolved_inv_pairs);
  if ((dissolved_buffers != 0U || dissolved_inv_pairs != 0U) && !design.rebuildClockDAG()) {
    return design.get_clock_dag().get_status();
  }
  for (const auto& arc : clock.get_propagation_arcs()) {
    if (arc.origin == ClockPropagationOrigin::kTracedInput && arc.kind == ClockPropagationKind::kClockMux && arc.inst->is_mux()) {
      if (const auto reason = normalizeMux(design, clock, arc, wrapper, config, placement_cache); !reason.empty()) {
        CTSLOG.info(Loc::current(), "Clock source normalization: skipped inst=", arc.inst->get_name(), ", reason=", reason);
      }
    }
  }
  return {};
}

}  // namespace icts

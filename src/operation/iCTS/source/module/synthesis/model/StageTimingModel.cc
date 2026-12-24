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
 * @file StageTimingModel.cc
 * @brief Calibrate the compact timing model from the supplied Liberty tables.
 */

#include "StageTimingModel.hh"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <limits>
#include <numeric>
#include <utility>
#include <vector>

#include "RouteEstimator.hh"
#include "timing/FastSTADmpCeff.hh"

namespace icts {

auto NetParasitics::projectedTrunkLoadPf(double receiver_cap_pf, double span_um, double cap_limit_pf) const -> double
{
  const double full_track = fullTrackLoadPf();
  const double wire_cap = full_track - receiver_cap_pf;
  if (wirelength_um <= 0.0 || wire_cap <= receiver_cap_pf || wire_cap <= cap_limit_pf / 2.0) {
    return full_track;
  }
  // Long source-to-receiver runs can move to neighboring tracks or pick up
  // extra vias during detailed routing. Weight their exposure by the share
  // of the tree on that run and by the wire share of the load. Include
  // sidewall exposure on the displaced run and the measured via footprint.
  const double exposure = std::clamp(span_um / wirelength_um, 0.0, 1.0) * wire_cap / full_track;
  return full_track + exposure * (std::max(0.0, remaining_coupling.physicalPf()) + occupied_sidewall_cap_pf + via_cap_pf);
}

namespace {

constexpr std::array kTransitions{FastStaTransition::kRise, FastStaTransition::kFall};

auto findTable(const std::vector<FastStaLibertyTable>& tables, FastStaTransition transition) -> const FastStaLibertyTable*
{
  const auto table = std::ranges::find(tables, transition, &FastStaLibertyTable::transition);
  return table == tables.end() ? nullptr : &*table;
}

auto bound(double value, double limit) -> double
{
  return limit > 0.0 ? std::min(value, limit) : value;
}

auto modeledArcs(const FastStaLibertyCell& cell) -> std::span<const FastStaLibertyArc>
{
  if (cell.timing_arcs.size() > 1U && std::ranges::none_of(cell.timing_arcs, [](const auto& arc) { return arc.conditional; })) {
    return cell.timing_arcs;
  }
  return std::span(&cell.timing_arc, 1U);
}

// A launch arc starts both output edges from its trigger edge.
auto inputEdge(const FastStaLibertyArc& arc, std::size_t output_edge) -> std::size_t
{
  if (arc.edge_triggered) {
    return arc.trigger_transition == FastStaTransition::kFall ? 1U : 0U;
  }
  return arc.negative_unate ? 1U - output_edge : output_edge;
}

auto tableUpperBound(const FastStaLibertyCell& cell, FastStaLibertyAxisKind kind) -> double
{
  double upper = std::numeric_limits<double>::infinity();
  for (const auto& arc : modeledArcs(cell)) {
    for (const auto* tables : {&arc.delay_tables, &arc.slew_tables}) {
      for (const auto& table : *tables) {
        for (const auto& axis : table.axes) {
          if (axis.kind == kind && !axis.values.empty()) {
            upper = std::min(upper, axis.values.back());
          }
        }
      }
    }
  }
  return upper;
}

auto worst(const EdgeValues& values) -> double
{
  return std::max(values.front(), values.back());
}

auto resistanceForTiming(const ClockRouteSegmentRc& rc) -> double
{
  return rc.resistance_per_um_ohm * 1e-3;
}

auto repeaterQuadratic(const ClockRouteSegmentRc& rc) -> double
{
  return resistanceForTiming(rc) * rc.timing_capacitance_per_um_pf * 0.5;
}

auto median(std::vector<double>& values) -> double
{
  std::ranges::sort(values);
  return std::midpoint(values[(values.size() - 1U) / 2U], values[values.size() / 2U]);
}

auto slewTables(const FastStaLibertyCell& cell) -> std::vector<const FastStaLibertyTable*>
{
  std::vector<const FastStaLibertyTable*> tables;
  for (const auto& arc : modeledArcs(cell)) {
    for (const auto transition : kTransitions) {
      if ((transition == FastStaTransition::kRise && arc.fall_only) || (transition == FastStaTransition::kFall && arc.rise_only)) {
        continue;
      }
      if (const auto* table = findTable(arc.slew_tables, transition)) {
        tables.push_back(table);
      }
    }
  }
  return tables;
}

auto slewKnots(std::span<const FastStaLibertyTable* const> tables, FastStaLibertyAxisKind kind, double limit) -> std::vector<double>
{
  std::vector<double> knots{0.0, limit};
  for (const auto* table : tables) {
    for (const auto& axis : table->axes) {
      if (axis.kind == kind) {
        for (const double knot : axis.values) {
          if (knot > 0.0 && knot < limit) {
            knots.push_back(knot);
          }
        }
      }
    }
  }
  std::ranges::sort(knots);
  knots.erase(std::unique(knots.begin(), knots.end()), knots.end());
  return knots;
}

// At constant load, each transition's output slew minus its input slew
// is linear between consecutive Liberty knots. Find their first shared
// intersection with the half planes where output slew is no greater.
auto fixedPoint(const FastStaLibertyCell& cell, double typical_cap, double slew_ceiling) -> std::optional<double>
{
  const auto tables = slewTables(cell);
  const auto knots = slewKnots(tables, FastStaLibertyAxisKind::kInputSlew, slew_ceiling);
  const auto feasible = [&](double slew) -> bool {
    return std::ranges::all_of(tables, [&](const auto* table) {
      const auto output = table->lookup(slew, typical_cap);
      return output && *output >= 0.0 && *output <= slew;
    });
  };
  double lo = 0.0;
  for (const double hi : std::span<const double>(knots).subspan(1U)) {
    double lower_fraction = 0.0;
    double upper_fraction = 1.0;
    for (const auto* table : tables) {
      const auto low_slew = table->lookup(lo, typical_cap);
      const auto high_slew = table->lookup(hi, typical_cap);
      if (!low_slew || !high_slew || !std::isfinite(*low_slew) || !std::isfinite(*high_slew) || *low_slew < 0.0 || *high_slew < 0.0) {
        return std::nullopt;
      }
      const double f0 = *low_slew - lo;
      const double f1 = *high_slew - hi;
      if (f0 > 0.0) {
        lower_fraction = f1 > 0.0 ? std::numeric_limits<double>::infinity() : std::max(lower_fraction, f0 / (f0 - f1));
      } else if (f1 > 0.0) {
        upper_fraction = std::min(upper_fraction, f0 / (f0 - f1));
      }
    }
    if (lower_fraction <= upper_fraction) {
      double lower = std::lerp(lo, hi, lower_fraction);
      if (feasible(lower)) {
        return lower;
      }
      // Table lookup can round the interpolated crossing to the infeasible
      // side. Find a representable solution inside the same feasible interval.
      double upper = std::lerp(lo, hi, upper_fraction);
      if (feasible(upper)) {
        for (double mid = std::midpoint(lower, upper); mid != lower && mid != upper; mid = std::midpoint(lower, upper)) {
          if (feasible(mid)) {
            upper = mid;
          } else {
            lower = mid;
          }
        }
        return upper;
      }
    }
    lo = hi;
  }
  return std::nullopt;
}

auto driverCapLimit(const DriverMaster& driver, double design_cap) -> double
{
  const double hard_cap = bound(UsableElectricalLimit(design_cap).value_or(std::numeric_limits<double>::infinity()), driver.liberty.output_cap_limit_pf);
  return std::min(hard_cap, driver.output_limits.cap_pf.value_or(hard_cap));
}

auto capLimit(const DriverMaster& driver, double design_cap) -> double
{
  const auto table_limit = tableUpperBound(driver.liberty, FastStaLibertyAxisKind::kOutputLoad);
  return std::min(table_limit, driverCapLimit(driver, design_cap));
}

auto outputSlewLimit(const DriverMaster& driver, double design_slew) -> EdgeValues
{
  const auto fallback = bound(design_slew, driver.liberty.output_slew_limit_ns);
  return {std::min(fallback, driver.output_limits.slew_ns[0].value_or(fallback)), std::min(fallback, driver.output_limits.slew_ns[1].value_or(fallback))};
}

auto inputSlewLimits(const DriverMaster& driver, double design_slew) -> EdgeValues
{
  const auto& cell = driver.liberty;
  const auto fallback = std::min(tableUpperBound(cell, FastStaLibertyAxisKind::kInputSlew), bound(design_slew, cell.input_slew_limit_ns));
  const auto& limits = driver.input_limits.slew_ns;
  return {std::min(fallback, limits[0].value_or(fallback)), std::min(fallback, limits[1].value_or(fallback))};
}

// At fixed output load, a Liberty slew table is piecewise affine in its
// input slew. Between consecutive output-load knots the maximum of those
// affine curves is convex and the minimum is concave. Interpolating their
// endpoint extrema therefore bounds all admissible input waveforms.
auto makeSlewEnvelope(const FastStaLibertyCell& cell, const EdgeValues& input_limits, double cap_limit) -> std::vector<SlewEnvelopePoint>
{
  const auto tables = slewTables(cell);
  const auto load_knots = slewKnots(tables, FastStaLibertyAxisKind::kOutputLoad, cap_limit);
  std::vector<SlewEnvelopePoint> envelope;
  envelope.reserve(load_knots.size());
  for (const double cap : load_knots) {
    envelope.push_back({cap, {std::numeric_limits<double>::infinity(), std::numeric_limits<double>::infinity()}, {0.0, 0.0}});
  }
  for (const auto& arc : modeledArcs(cell)) {
    for (std::size_t edge = 0U; edge < kTransitions.size(); ++edge) {
      if ((edge == 0U && arc.fall_only) || (edge == 1U && arc.rise_only)) {
        continue;
      }
      const auto* table = findTable(arc.slew_tables, kTransitions[edge]);
      if (table == nullptr || !table->valid()) {
        return {};
      }
      const auto input_knots = slewKnots(std::span(&table, 1U), FastStaLibertyAxisKind::kInputSlew, input_limits[inputEdge(arc, edge)]);
      for (auto& point : envelope) {
        for (const double slew : input_knots) {
          const auto value = table->lookup(slew, point.load_pf);
          if (!value || !std::isfinite(*value)) {
            return {};
          }
          point.min_ns[edge] = std::min(point.min_ns[edge], *value);
          point.max_ns[edge] = std::max(point.max_ns[edge], *value);
        }
      }
    }
  }
  return envelope;
}

auto stageSlewCeiling(const DriverMaster& driver, double design_slew) -> double
{
  return std::min(std::ranges::min(inputSlewLimits(driver, design_slew)), std::ranges::min(outputSlewLimit(driver, design_slew)));
}

auto capAtSlew(const FastStaLibertyCell& cell, double reference, double limit, double slew_limit) -> double
{
  const auto tables = slewTables(cell);
  double legal_cap = 0.0;
  const auto knots = slewKnots(tables, FastStaLibertyAxisKind::kOutputLoad, limit);
  for (const double next_cap : std::span<const double>(knots).subspan(1U)) {
    double limit_fraction = 1.0;
    for (const auto* table : tables) {
      const auto last = table->lookup(reference, legal_cap);
      const auto next = table->lookup(reference, next_cap);
      if (!last || !next || !std::isfinite(*last) || !std::isfinite(*next) || *last > slew_limit || *last < 0.0 || *next < 0.0) {
        return 0.0;
      }
      if (*next > slew_limit) {
        limit_fraction = std::min(limit_fraction, (slew_limit - *last) / (*next - *last));
      }
    }
    if (limit_fraction < 1.0) {
      return std::lerp(legal_cap, next_cap, limit_fraction);
    }
    legal_cap = next_cap;
  }
  return legal_cap;
}

struct StageOperatingPoint
{
  double load_pf;
  double slew_ns;
};

auto legalStage(const FastStaLibertyCell& cell, double characterized_cap, double slew_ceiling) -> std::optional<StageOperatingPoint>
{
  if (!std::isfinite(characterized_cap) || characterized_cap <= 0.0 || !std::isfinite(slew_ceiling) || slew_ceiling <= 0.0) {
    return std::nullopt;
  }
  const auto unloaded = StageTimingModel::evaluateDriver(cell, {slew_ceiling, slew_ceiling}, 0.0, FastStaAnalysisKind::kLate);
  if (!unloaded) {
    return std::nullopt;
  }
  double hi = capAtSlew(cell, slew_ceiling, characterized_cap, slew_ceiling);
  if (hi <= 0.0) {
    return std::nullopt;
  }
  if (const auto slew = fixedPoint(cell, hi, slew_ceiling)) {
    return StageOperatingPoint{hi, *slew};
  }

  // Interpolation at the transition boundary can round the load above the fixed point.
  const auto unloaded_point = fixedPoint(cell, 0.0, slew_ceiling);
  if (!unloaded_point) {
    return std::nullopt;
  }
  StageOperatingPoint best{0.0, *unloaded_point};
  while (true) {
    const double mid = std::midpoint(best.load_pf, hi);
    if (mid == best.load_pf || mid == hi) {
      break;
    }
    if (const auto slew = fixedPoint(cell, mid, slew_ceiling)) {
      best = {mid, *slew};
    } else {
      hi = mid;
    }
  }
  return best.load_pf > 0.0 ? std::optional{best} : std::nullopt;
}

auto isStageBuffer(const FastStaLibertyCell& cell) -> bool
{
  return cell.timing_arc.positive_unate && std::isfinite(cell.input_cap_pf) && cell.input_cap_pf > 0.0 && !cell.cell_master.empty();
}

// A family can be limited by slew well before its nominal pin capacitance
// limit. In that regime a resize can change both the achievable wire
// length and the landing position. Price an escape across one replaceable
// clock station on each end of a run, in the same RC corner as the wire.
auto stationSpan(std::span<const DriverMaster> drivers, const ClockRouteSegmentRc& rc, double design_cap, double design_slew) -> double
{
  if (rc.dbu_per_um <= 0 || std::max(rc.capacitance_per_um_pf, rc.timing_capacitance_per_um_pf) <= 0.0)
    return 0.0;
  bool transition_limited = false;
  double span = 0.0;
  for (const auto& d : drivers) {
    if (!isStageBuffer(d.liberty))
      continue;
    span = std::max(span, static_cast<double>(d.geometry.width_dbu) + d.geometry.height_dbu);
    const double limit = capLimit(d, design_cap);
    // A clock-specific transition target may already tighten both pin
    // limits. Classify the family with the design and Liberty limits
    // only. makeMaster still enforces every tighter pin and clock bound.
    const auto& cell = d.liberty;
    const double slew = std::min({bound(design_slew, cell.input_slew_limit_ns), bound(design_slew, cell.output_slew_limit_ns),
                                  tableUpperBound(cell, FastStaLibertyAxisKind::kInputSlew)});
    if (limit > 0.0 && std::isfinite(limit) && slew > 0.0 && capAtSlew(d.liberty, slew, limit, slew) < limit)
      transition_limited = true;
  }
  return transition_limited ? span / rc.dbu_per_um : 0.0;
}

auto makeMaster(const DriverMaster& driver, const ClockRouteSegmentRc& rc, double design_cap, double design_slew, double station_um)
    -> std::optional<MasterTiming>
{
  const auto& cell = driver.liberty;
  const auto input_limits = inputSlewLimits(driver, design_slew);
  if (!std::isfinite(cell.input_cap_pf) || cell.input_cap_pf <= 0.0 || cell.cell_master.empty()) {
    return std::nullopt;
  }
  const double hard_cap = driverCapLimit(driver, design_cap);
  // Solve each cell at its own electrical limits. A stronger cell's
  // settled slew is neither a transfer characteristic nor a limit here.
  const double ceiling = stageSlewCeiling(driver, design_slew);
  const bool guarded = station_um > 0.0 && isStageBuffer(cell);
  const auto point = legalStage(cell, capLimit(driver, design_cap), ceiling);
  if (!point) {
    return std::nullopt;
  }
  const EdgeValues input{point->slew_ns, point->slew_ns};
  const auto unloaded = StageTimingModel::evaluateDriver(cell, input, 0.0, FastStaAnalysisKind::kLate);
  if (!unloaded) {
    return std::nullopt;
  }
  const double safe_cap = capAtSlew(cell, point->slew_ns, point->load_pf, point->slew_ns);
  const auto loaded = StageTimingModel::evaluateDriver(cell, input, safe_cap, FastStaAnalysisKind::kLate);
  if (!loaded || safe_cap <= 0.0) {
    return std::nullopt;
  }
  const double cap_per_um = std::max(rc.capacitance_per_um_pf, rc.timing_capacitance_per_um_pf);
  const double end_cap = std::max(rc.capacitance_end_pf, rc.timing_capacitance_end_pf);
  const double access = guarded ? 2.0 * (station_um * cap_per_um + end_cap + rc.access_stack_pf.value_or(0.0)) : 0.0;
  const double remaining_cap = std::max(0.0, safe_cap - cell.input_cap_pf - end_cap - access);
  MasterTiming master{
      .driver = driver,
      .intercept_ns = worst(unloaded->delay_ns),
      .slope_ns_per_pf = std::max(0.0, (worst(loaded->delay_ns) - worst(unloaded->delay_ns)) / safe_cap),
      .safe_cap_pf = safe_cap,
      .hard_cap_pf = hard_cap,
      .safe_slew_ns = point->slew_ns,
      .safe_input_slew_ns = std::ranges::min(input_limits),
      .safe_wirelength_um = cap_per_um > 0.0 ? remaining_cap / cap_per_um : std::numeric_limits<double>::infinity(),
  };
  if (guarded) {
    master.access_pf = access;
    // The fallback stack is supplied only if the router has no layer
    // technology for explicit via pricing.
    master.terminal_stack_pf = rc.access_stack_pf.value_or(0.0);
    master.transition_budget_ns = ceiling;
  }
  master.driver.input_limits.slew_ns = {input_limits[0], input_limits[1]};
  master.slew_envelope = makeSlewEnvelope(cell, input_limits, hard_cap);
  if (master.slew_envelope.empty()) {
    return std::nullopt;
  }
  if (guarded) {
    // A leaf output is not fed back as the input of another identical
    // stage. Intersect the one-pass NLDM envelope (all legal input slews)
    // with both output limits, before subtracting pin and access loads.
    const auto limits = outputSlewLimit(driver, design_slew);
    master.terminal_slew_ns = std::ranges::min(limits);
    master.terminal_cap_pf = capLimit(driver, design_cap);
    for (std::size_t i = 0; i < master.slew_envelope.size(); ++i) {
      const auto& at = master.slew_envelope[i];
      if (worst(at.max_ns) <= master.terminal_slew_ns) {
        continue;
      }
      if (i == 0U) {
        master.terminal_cap_pf = 0.0;
        break;
      }
      const auto& prev = master.slew_envelope[i - 1];
      for (std::size_t edge = 0; edge < limits.size(); ++edge) {
        if (at.max_ns[edge] > master.terminal_slew_ns) {
          const double fraction = (master.terminal_slew_ns - prev.max_ns[edge]) / (at.max_ns[edge] - prev.max_ns[edge]);
          master.terminal_cap_pf = std::min(master.terminal_cap_pf, std::lerp(prev.load_pf, at.load_pf, fraction));
        }
      }
      break;
    }
    // The perturbed corner must tolerate all legal input slews. The
    // nominal chain reaches a fixed point at the load left after access
    // at its two ends. Do not apply that nominal slew to the corner.
    master.safe_cap_pf = std::min(master.safe_cap_pf, master.terminal_cap_pf);
    const double nominal = std::max(0.0, master.safe_cap_pf - access);
    const auto settled = fixedPoint(cell, nominal, ceiling);
    if (!settled)
      return std::nullopt;
    master.safe_slew_ns = *settled;
    master.safe_wirelength_um = std::max(0.0, nominal - cell.input_cap_pf - end_cap) / cap_per_um;
    master.terminal_wirelength_um = std::max(0.0, master.terminal_cap_pf - end_cap - master.accessReservePf(1U)) / cap_per_um;
  }
  return master;
}

}  // namespace

auto MasterTiming::operatingLoadPf(const NetParasitics& route, double projected_pf, std::size_t terminal_drops) const -> double
{
  const double actual = std::max(route.physical_load_pf, route.timing_load_pf);
  // Existing vias and routed detours are already in the measured load.
  // Price alternate access and layer promotion as competing scenarios.
  // Competing detour, promotion and displacement scenarios share wire.
  const double access = route.wirelength_um > 0.0 ? accessReservePf(terminal_drops) : 0.0;
  return std::max({projected_pf, route.fullTrackLoadPf(), actual + access});
}

auto MasterTiming::worstOutputSlew(double load_pf) const -> std::optional<EdgeValues>
{
  if (slew_envelope.empty() || !std::isfinite(load_pf) || load_pf < 0.0 || load_pf > slew_envelope.back().load_pf) {
    return std::nullopt;
  }
  const auto upper = std::ranges::lower_bound(slew_envelope, load_pf, {}, &SlewEnvelopePoint::load_pf);
  const auto lower = upper == slew_envelope.begin() ? upper : std::prev(upper);
  const double fraction = upper == lower ? 0.0 : (load_pf - lower->load_pf) / (upper->load_pf - lower->load_pf);
  EdgeValues worst{};
  for (std::size_t edge = 0U; edge < worst.size(); ++edge) {
    const double minimum = std::lerp(lower->min_ns[edge], upper->min_ns[edge], fraction);
    worst[edge] = std::lerp(lower->max_ns[edge], upper->max_ns[edge], fraction);
    if (!std::isfinite(minimum) || minimum < 0.0 || !std::isfinite(worst[edge])) {
      return std::nullopt;
    }
  }
  return worst;
}

auto MasterTiming::constrainInputSlew(double load_pf, const EdgeValues& output_limits) const -> std::optional<EdgeValues>
{
  EdgeValues limits{driver.input_limits.slew_ns[0].value_or(safe_input_slew_ns), driver.input_limits.slew_ns[1].value_or(safe_input_slew_ns)};
  for (const auto& arc : modeledArcs(driver.liberty)) {
    for (std::size_t edge = 0U; edge < kTransitions.size(); ++edge) {
      if ((edge == 0U && arc.fall_only) || (edge == 1U && arc.rise_only)) {
        continue;
      }
      const auto* table = findTable(arc.slew_tables, kTransitions[edge]);
      if (table == nullptr) {
        return std::nullopt;
      }
      auto& limit = limits[inputEdge(arc, edge)];
      const auto knots = slewKnots(std::span(&table, 1U), FastStaLibertyAxisKind::kInputSlew, limit);
      const auto at = [&](double input) { return table->lookup(input, load_pf); };
      double lo = 0.0;
      const auto low_slew = at(lo);
      const auto legal = [&](const std::optional<double>& slew) { return slew && std::isfinite(*slew) && *slew >= 0.0 && *slew <= output_limits[edge]; };
      if (!legal(low_slew)) {
        return std::nullopt;
      }
      for (const double hi : std::span<const double>(knots).subspan(1U)) {
        const auto high_slew = at(hi);
        if (!legal(high_slew)) {
          // Each interval is affine. Find the last legal representable input
          // before the first crossing, including non-monotone tables.
          double upper = hi;
          while (true) {
            const double mid = std::midpoint(lo, upper);
            if (mid == lo || mid == upper) {
              break;
            }
            if (legal(at(mid))) {
              lo = mid;
            } else {
              upper = mid;
            }
          }
          limit = lo;
          break;
        }
        lo = hi;
      }
      if (limit < safe_slew_ns) {
        return std::nullopt;
      }
    }
  }
  return limits;
}

static auto measureLibraryStageTiming(std::span<const DriverMaster> masters, double cap_limit_pf, double slew_limit_ns, bool use_family_slew)
    -> std::optional<LibraryStageTiming>
{
  if (!std::isfinite(slew_limit_ns) || slew_limit_ns <= 0.0) {
    return std::nullopt;
  }
  std::optional<StageOperatingPoint> strongest;
  for (const auto& master : masters) {
    const auto& cell = master.liberty;
    if (!isStageBuffer(cell)) {
      continue;
    }
    const auto stage = legalStage(cell, capLimit(master, cap_limit_pf), stageSlewCeiling(master, slew_limit_ns));
    if (stage && (!strongest || stage->load_pf > strongest->load_pf || (stage->load_pf == strongest->load_pf && stage->slew_ns < strongest->slew_ns))) {
      strongest = stage;
    }
  }
  if (!strongest) {
    return std::nullopt;
  }
  const double robust = std::min(slew_limit_ns, strongest->slew_ns);
  std::vector<double> nominal_loads;
  std::vector<double> nominal_slews;
  std::vector<double> nominal_delays;
  double fastest_delay = std::numeric_limits<double>::infinity();
  for (const auto& master : masters) {
    const auto& cell = master.liberty;
    if (!isStageBuffer(cell)) {
      continue;
    }
    const auto nominal = legalStage(cell, capLimit(master, cap_limit_pf), stageSlewCeiling(master, use_family_slew ? robust : slew_limit_ns));
    if (nominal && nominal->slew_ns > 0.0) {
      const auto stage = StageTimingModel::evaluateDriver(cell, {nominal->slew_ns, nominal->slew_ns}, nominal->load_pf, FastStaAnalysisKind::kLate);
      if (stage && worst(stage->delay_ns) > 0.0) {
        nominal_loads.push_back(nominal->load_pf);
        nominal_slews.push_back(nominal->slew_ns);
        nominal_delays.push_back(worst(stage->delay_ns));
      }
    }
    const auto light = StageTimingModel::evaluateDriver(cell, {}, cell.input_cap_pf, FastStaAnalysisKind::kLate);
    if (light) {
      for (const double delay : light->delay_ns) {
        if (delay > 0.0) {
          fastest_delay = std::min(fastest_delay, delay);
        }
      }
    }
  }
  if (nominal_slews.empty() || !std::isfinite(fastest_delay)) {
    return std::nullopt;
  }
  const double median_slew = median(nominal_slews);
  std::vector<double> unit_delays;
  for (const auto& master : masters) {
    const auto& cell = master.liberty;
    if (!isStageBuffer(cell)) {
      continue;
    }
    const double unit_load = std::min(cell.input_cap_pf, capLimit(master, cap_limit_pf));
    const auto unit = StageTimingModel::evaluateDriver(cell, {median_slew, median_slew}, unit_load, FastStaAnalysisKind::kLate);
    if (unit) {
      const double avg_delay = std::midpoint(unit->delay_ns[0], unit->delay_ns[1]);
      if (avg_delay > 0.0 && std::isfinite(avg_delay)) {
        unit_delays.push_back(avg_delay);
      }
    }
  }
  return LibraryStageTiming{.median_load_pf = median(nominal_loads),
                            .median_slew_ns = median_slew,
                            .median_delay_ns = median(nominal_delays),
                            .fastest_delay_ns = fastest_delay,
                            .robust_slew_limit_ns = robust,
                            .unit_buffer_delay_ns = unit_delays.empty() ? fastest_delay : median(unit_delays)};
}

auto MeasureLibraryStageTiming(std::span<const DriverMaster> masters, double cap_limit_pf, double slew_limit_ns, [[maybe_unused]] const ClockRouteSegmentRc* rc)
    -> std::optional<LibraryStageTiming>
{
  return measureLibraryStageTiming(masters, cap_limit_pf, slew_limit_ns, true);
}

auto StageTimingModel::calibrate(std::span<const DriverMaster> drivers, const ClockRouteSegmentRc& rc, double cap_limit_pf, double slew_limit_ns,
                                 std::optional<double> design_slew_ns) -> std::optional<StageTimingModel>
{
  return calibrateWithStage(drivers, rc, cap_limit_pf, slew_limit_ns, MeasureLibraryStageTiming(drivers, cap_limit_pf, slew_limit_ns, &rc),
                            design_slew_ns.value_or(slew_limit_ns));
}

auto StageTimingModel::calibrateTopology(std::span<const DriverMaster> drivers, const ClockRouteSegmentRc& rc, double cap_limit_pf, double slew_limit_ns,
                                         std::optional<double> design_slew_ns) -> std::optional<StageTimingModel>
{
  return calibrateWithStage(drivers, rc, cap_limit_pf, slew_limit_ns, measureLibraryStageTiming(drivers, cap_limit_pf, slew_limit_ns, false),
                            design_slew_ns.value_or(slew_limit_ns));
}

auto StageTimingModel::calibrateWithStage(std::span<const DriverMaster> drivers, const ClockRouteSegmentRc& rc, double cap_limit_pf, double slew_limit_ns,
                                          const std::optional<LibraryStageTiming>& stage, double design_slew_ns) -> std::optional<StageTimingModel>
{
  if (!std::isfinite(cap_limit_pf) || cap_limit_pf <= 0.0 || !std::isfinite(slew_limit_ns) || slew_limit_ns <= 0.0) {
    return std::nullopt;
  }
  if (!stage || !std::isfinite(stage->median_slew_ns) || stage->median_slew_ns <= 0.0 || !std::isfinite(stage->median_delay_ns)
      || stage->median_delay_ns <= 0.0) {
    return std::nullopt;
  }
  StageTimingModel model;
  model._robust_slew_limit_ns = stage->robust_slew_limit_ns;
  model._station_span_um = stationSpan(drivers, rc, cap_limit_pf, design_slew_ns);
  model._reference_slew_ns = stage->median_slew_ns;
  model._stage_delay_ns = stage->median_delay_ns;
  double propagation = std::numeric_limits<double>::infinity();
  for (const auto& driver : drivers) {
    if (auto master = makeMaster(driver, rc, cap_limit_pf, slew_limit_ns, model._station_span_um)) {
      if (driver.liberty.timing_arc.positive_unate && master->safe_wirelength_um > 0.0) {
        // Minimize (intrinsic + linear wire cost + quadratic wire cost) / length
        // over the master's electrically usable repeater hop.
        const double pin_cap = driver.liberty.input_cap_pf + rc.timing_capacitance_end_pf;
        const double resistance = resistanceForTiming(rc);
        const double constant = master->delay(pin_cap);
        const double linear = master->slope_ns_per_pf * rc.timing_capacitance_per_um_pf + resistance * pin_cap;
        const double quadratic = repeaterQuadratic(rc);
        const double optimum = quadratic > 0.0 ? std::sqrt(constant / quadratic) : master->safe_wirelength_um;
        const double hop = std::min(optimum, master->safe_wirelength_um);
        if (hop > 0.0) {
          propagation = std::min(propagation, constant / hop + linear + (std::isfinite(hop) ? quadratic * hop : 0.0));
        }
      }
      model._masters.push_back(std::move(*master));
    }
  }
  std::ranges::sort(model._masters, [](const auto& lhs, const auto& rhs) -> bool {
    const auto& a = lhs.driver.liberty;
    const auto& b = rhs.driver.liberty;
    if (lhs.safe_cap_pf != rhs.safe_cap_pf) {
      return lhs.safe_cap_pf < rhs.safe_cap_pf;
    }
    if (a.area_um2 != b.area_um2) {
      return a.area_um2 < b.area_um2;
    }
    return a.cell_master < b.cell_master;
  });
  if (std::ranges::none_of(model._masters, [](const auto& master) -> bool { return master.driver.liberty.timing_arc.positive_unate; })) {
    return std::nullopt;
  }
  model._buffered_delay_ns_per_um = std::isfinite(propagation) ? propagation : 0.0;
  return model;
}

auto StageTimingModel::characterize(const DriverMaster& driver, const ClockRouteSegmentRc& rc, double cap_limit_pf, double slew_limit_ns) const
    -> std::optional<MasterTiming>
{
  return makeMaster(driver, rc, cap_limit_pf, slew_limit_ns, _station_span_um);
}

auto StageTimingModel::unbufferedPortCapLimit(double source_cap_pf) const -> double
{
  if (!std::isfinite(source_cap_pf) || source_cap_pf <= 0.0) {
    return source_cap_pf;
  }
  double min_safe_cap = std::numeric_limits<double>::infinity();
  double max_safe_cap = 0.0;
  double max_input_cap = 0.0;
  for (const auto& master : _masters) {
    const auto& cell = master.driver.liberty;
    if (!cell.timing_arc.positive_unate) {
      continue;
    }
    min_safe_cap = std::min(min_safe_cap, master.safe_cap_pf);
    max_safe_cap = std::max(max_safe_cap, master.safe_cap_pf);
    max_input_cap = std::max(max_input_cap, cell.input_cap_pf);
  }
  if (!std::isfinite(min_safe_cap) || max_safe_cap <= 0.0) {
    return source_cap_pf;
  }
  // A standalone block's unbuffered primary clock input port has no Liberty driver
  // model or explicit SDC port max_capacitance. Budget at most 1/3 of a parent
  // clock stage's safe load (and no wider than the smallest clock buffer's safe
  // cap), floored at two clock buffer input pins so tiny 1x buffers do not choke
  // port closure.
  const double share_ceiling = std::min(source_cap_pf, max_safe_cap) / 3.0;
  const double entry_floor = std::min(source_cap_pf, 2.0 * max_input_cap);
  return std::min(source_cap_pf, std::max(entry_floor, std::min(min_safe_cap, share_ceiling)));
}

auto StageTimingModel::evaluateDriver(const FastStaLibertyCell& cell, const EdgeValues& input_slew_ns, double output_load_pf, FastStaAnalysisKind analysis)
    -> std::optional<DriverTiming>
{
  const auto evaluate_arc = [&](const FastStaLibertyArc& arc) -> std::optional<DriverTiming> {
    if (arc.conditional || arc.rise_only || arc.fall_only || arc.positive_unate == arc.negative_unate || !std::isfinite(output_load_pf)
        || output_load_pf < 0.0) {
      return std::nullopt;
    }
    DriverTiming result;
    for (std::size_t edge = 0; edge < kTransitions.size(); ++edge) {
      const double slew_in = input_slew_ns[inputEdge(arc, edge)];
      const auto* delay_table = findTable(arc.delay_tables, kTransitions[edge]);
      const auto* slew_table = findTable(arc.slew_tables, kTransitions[edge]);
      if (delay_table == nullptr || slew_table == nullptr) {
        return std::nullopt;
      }
      const auto delay = delay_table->lookup(slew_in, output_load_pf);
      const auto slew = slew_table->lookup(slew_in, output_load_pf);
      if (!delay || !std::isfinite(*delay) || !slew || !std::isfinite(*slew) || *slew < 0.0) {
        return std::nullopt;
      }
      result.delay_ns[edge] = *delay;
      result.slew_ns[edge] = *slew;
      result.worst_slew_ns[edge] = *slew;
    }
    return result;
  };
  const auto arcs = modeledArcs(cell);
  if (arcs.size() == 1U) {
    return evaluate_arc(cell.timing_arc);
  }
  if (!std::isfinite(output_load_pf) || output_load_pf < 0.0) {
    return std::nullopt;
  }
  DriverTiming selected;
  std::array<bool, 2U> edge_seen{false, false};
  for (const auto& arc : arcs) {
    if (arc.conditional || (arc.rise_only && arc.fall_only) || arc.positive_unate == arc.negative_unate || arc.positive_unate != cell.timing_arc.positive_unate
        || arc.negative_unate != cell.timing_arc.negative_unate) {
      return std::nullopt;
    }
    for (std::size_t edge = 0U; edge < kTransitions.size(); ++edge) {
      if ((edge == 0U && arc.fall_only) || (edge == 1U && arc.rise_only)) {
        continue;
      }
      const double slew_in = input_slew_ns[inputEdge(arc, edge)];
      const auto* delay_table = findTable(arc.delay_tables, kTransitions[edge]);
      const auto* slew_table = findTable(arc.slew_tables, kTransitions[edge]);
      if (delay_table == nullptr || slew_table == nullptr) {
        return std::nullopt;
      }
      const auto delay = delay_table->lookup(slew_in, output_load_pf);
      const auto slew = slew_table->lookup(slew_in, output_load_pf);
      if (!delay || !std::isfinite(*delay) || !slew || !std::isfinite(*slew) || *slew < 0.0) {
        return std::nullopt;
      }
      if (!edge_seen[edge]) {
        selected.delay_ns[edge] = *delay;
        selected.slew_ns[edge] = *slew;
        selected.worst_slew_ns[edge] = *slew;
        edge_seen[edge] = true;
        continue;
      }
      selected.worst_slew_ns[edge] = std::max(selected.worst_slew_ns[edge], *slew);
      const bool late = analysis == FastStaAnalysisKind::kLate;
      const bool wins = late ? *delay > selected.delay_ns[edge] : *delay < selected.delay_ns[edge];
      const bool wins_tie = late && *delay == selected.delay_ns[edge] && *slew > selected.slew_ns[edge];
      if (wins || wins_tie) {
        selected.delay_ns[edge] = *delay;
        selected.slew_ns[edge] = *slew;
      }
    }
  }
  return edge_seen[0] && edge_seen[1] ? std::optional{selected} : std::nullopt;
}

auto StageTimingModel::projectedTransition(double distributed_ns, double nominal_ns, double projected_ns) -> double
{
  return distributed_ns + std::max(0.0, projected_ns - nominal_ns);
}

auto StageTimingModel::projectedDriverSlew(const FastStaLibertyCell& cell, const EdgeValues& input_slew_ns, const FastStaPiModel& pi, double nominal_pf,
                                           double projected_pf, FastStaAnalysisKind analysis) -> std::optional<EdgeValues>
{
  const auto nominal = evaluateDriver(cell, input_slew_ns, nominal_pf, analysis);
  const auto projected = projected_pf > nominal_pf ? evaluateDriver(cell, input_slew_ns, projected_pf, analysis) : nominal;
  if (!nominal || !projected) {
    return std::nullopt;
  }
  // FastSTA measures the nominal waveform on the RC tree. The extra
  // track exposure has no known spatial distribution. Only its Liberty
  // transition increment is added, just as in DetailedOutputSlew.
  EdgeValues result{};
  for (const auto& arc : modeledArcs(cell)) {
    for (std::size_t edge = 0; edge < kTransitions.size(); ++edge) {
      if ((edge == 0U && arc.fall_only) || (edge == 1U && arc.rise_only)) {
        continue;
      }
      const auto slew = input_slew_ns[inputEdge(arc, edge)];
      const auto driver = FastStaDmpCeff::calcDriverTiming(cell, arc, pi, kTransitions[edge], slew);
      if (!driver.valid) {
        return std::nullopt;
      }
      result[edge] = std::max(result[edge], projectedTransition(driver.driver_slew_ns, nominal->worst_slew_ns[edge], projected->worst_slew_ns[edge]));
    }
  }
  return result;
}

auto StageTimingModel::evaluateChild(const DriverTiming& driver, double elmore_ns, const FastStaLibertyCell* receiver) -> ChildTiming
{
  ChildTiming result;
  for (std::size_t edge = 0; edge < kTransitions.size(); ++edge) {
    const auto load = FastStaDmpCeff::calcInputPortDelaySlew(driver.slew_ns[edge], elmore_ns, kTransitions[edge], receiver);
    result.delay_ns[edge] = driver.delay_ns[edge] + load.wire_delay_ns;
    result.slew_ns[edge] = load.load_slew_ns;
    const double worst_slew = std::max(driver.slew_ns[edge], driver.worst_slew_ns[edge]);
    result.worst_slew_ns[edge] = worst_slew == driver.slew_ns[edge]
                                     ? load.load_slew_ns
                                     : FastStaDmpCeff::calcInputPortDelaySlew(worst_slew, elmore_ns, kTransitions[edge], receiver).load_slew_ns;
  }
  return result;
}

auto BalancingWorkpoints(const StageTimingModel& timing, const ClockRouteSegmentRc& rc, double full_track_cap_per_um, double slew_limit_ns,
                         bool use_settled_waveform) -> std::vector<BalancingWorkpoint>
{
  std::vector<BalancingWorkpoint> workpoints;
  const double cap_rate = std::max({full_track_cap_per_um, rc.capacitance_per_um_pf, rc.timing_capacitance_per_um_pf});
  const double end_cap = std::max(rc.capacitance_end_pf, rc.timing_capacitance_end_pf);
  if (!(cap_rate > 0.0 && rc.dbu_per_um > 0.0)) {
    return workpoints;
  }
  for (const auto& master : timing.masters()) {
    const auto& cell = master.driver.liberty;
    if (!cell.timing_arc.positive_unate || cell.area_um2 <= 0.0) {
      continue;
    }
    const double cap_limit = std::min(master.safe_cap_pf, master.hard_cap_pf);
    const double pin_cap = cell.input_cap_pf + end_cap;
    const double output_limit = std::min(master.safe_slew_ns, slew_limit_ns);
    const double input_limit = std::min(slew_limit_ns, master.safe_input_slew_ns);
    // A chain uses input anchors. Allow for the driver's pin separation
    // before budgeting the wire to the following anchor. The final route
    // is rechecked after the legal orientation and origin are known.
    const auto& geometry = master.driver.geometry;
    const auto separation = ManhattanDbu(geometry.input_offset_dbu, geometry.output_offset_dbu) / rc.dbu_per_um;
    const double maximum_reach = std::min(master.safe_wirelength_um, (cap_limit - pin_cap) / cap_rate) - separation;
    const auto delay_at = [&](double reach) -> std::optional<double> {
      const double load = pin_cap + cap_rate * reach;
      const double wire_delay = resistanceForTiming(rc) * reach * (pin_cap + 0.5 * cap_rate * reach);
      // Use the settled input waveform of a repeated hop. The per-edit
      // route and slew checks still certify the actual first and last hops.
      EdgeValues input{};
      if (!use_settled_waveform) {
        input.fill(output_limit);
      }
      for (int iteration = 0; iteration < std::numeric_limits<double>::digits; ++iteration) {
        const auto driver = StageTimingModel::evaluateDriver(cell, input, load, FastStaAnalysisKind::kLate);
        if (!driver || worst(driver->worst_slew_ns) > output_limit) {
          return std::nullopt;
        }
        const auto child = StageTimingModel::evaluateChild(*driver, wire_delay, &cell);
        if (worst(child.worst_slew_ns) > input_limit) {
          return std::nullopt;
        }
        const double epsilon = std::sqrt(std::numeric_limits<double>::epsilon()) * input_limit;
        if (!use_settled_waveform || (child.slew_ns[0] <= input[0] + epsilon && child.slew_ns[1] <= input[1] + epsilon)) {
          return worst(child.delay_ns);
        }
        input = {std::max(input[0], child.slew_ns[0]), std::max(input[1], child.slew_ns[1])};
      }
      return std::nullopt;
    };
    if (maximum_reach * rc.dbu_per_um < 1.0) {
      continue;
    }
    if (const auto delay = delay_at(maximum_reach)) {
      workpoints.push_back({&master, maximum_reach, *delay});
      continue;
    }
    double lower = 0.0;
    double upper = maximum_reach;
    std::optional<double> delay;
    while ((upper - lower) * rc.dbu_per_um >= 1.0) {
      const double reach = std::midpoint(lower, upper);
      if (const auto candidate = delay_at(reach)) {
        lower = reach;
        delay = candidate;
      } else {
        upper = reach;
      }
    }
    if (delay && lower * rc.dbu_per_um >= 1.0) {
      workpoints.push_back({&master, lower, *delay});
    }
  }
  std::ranges::stable_sort(workpoints, [&timing](const auto& lhs, const auto& rhs) {
    if (timing.reservesAccess()) {
      // Maximize delay per unit area, then delay per available stage.
      const auto cost = [](const auto& pad) { return std::pair{pad.master->driver.liberty.area_um2 / pad.delay_ns, -pad.delay_ns}; };
      return cost(lhs) < cost(rhs);
    }
    return std::pair{-lhs.delay_ns, lhs.master->driver.liberty.area_um2} < std::pair{-rhs.delay_ns, rhs.master->driver.liberty.area_um2};
  });
  return workpoints;
}

auto BalancingAnchors(const Point<int>& source, const Point<int>& sink, std::size_t stages, double reach_dbu, double direction) -> std::vector<Point<int>>
{
  const double dx = static_cast<double>(sink.get_x()) - source.get_x();
  const double dy = static_cast<double>(sink.get_y()) - source.get_y();
  const bool horizontal = std::abs(dx) >= std::abs(dy);
  const double step = (std::abs(dx) + std::abs(dy)) / static_cast<double>(stages + 1U);
  const double available = std::max(0.0, reach_dbu - step);
  // The intermediate legs span two lateral offsets. Limit the first
  // offset independently to preserve the incumbent driver's wire budget.
  const double offset = direction * (stages == 1U ? available : 0.5 * available);
  const double source_room = step * static_cast<double>(stages);
  const auto coordinate = [](double position) {
    return static_cast<int>(
        std::clamp(std::round(position), static_cast<double>(std::numeric_limits<int>::min()), static_cast<double>(std::numeric_limits<int>::max())));
  };
  std::vector<Point<int>> points;
  points.reserve(stages);
  for (std::size_t i = 0U; i < stages; ++i) {
    const double t = static_cast<double>(i + 1U) / static_cast<double>(stages + 1U);
    const double alternating = i % 2U == 0U ? offset : -offset;
    const double across = i == 0U && stages > 1U ? std::clamp(alternating, -source_room, source_room) : alternating;
    points.emplace_back(coordinate(source.get_x() + t * dx + (horizontal ? 0.0 : across)), coordinate(source.get_y() + t * dy + (horizontal ? across : 0.0)));
  }
  return points;
}

}  // namespace icts

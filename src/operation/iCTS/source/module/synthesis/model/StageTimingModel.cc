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

#include "timing/FastSTADmpCeff.hh"

namespace icts {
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

auto tableUpperBound(const FastStaLibertyArc& arc, FastStaLibertyAxisKind kind) -> double
{
  double upper = std::numeric_limits<double>::infinity();
  for (const auto* tables : {&arc.delay_tables, &arc.slew_tables}) {
    for (const auto& table : *tables) {
      for (const auto& axis : table.axes) {
        if (axis.kind == kind && !axis.values.empty()) {
          upper = std::min(upper, axis.values.back());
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

auto slewKnots(const FastStaLibertyCell& cell, FastStaLibertyAxisKind kind, double limit) -> std::vector<double>
{
  std::vector<double> knots{0.0, limit};
  for (const auto& table : cell.timing_arc.slew_tables) {
    for (const auto& axis : table.axes) {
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
  return knots;
}

// At constant load, each transition's output slew minus its input slew
// is linear between consecutive Liberty knots. Find their first shared
// intersection with the half planes where output slew is no greater.
auto fixedPoint(const FastStaLibertyCell& cell, double typical_cap, double slew_ceiling) -> std::optional<double>
{
  const auto knots = slewKnots(cell, FastStaLibertyAxisKind::kInputSlew, slew_ceiling);
  const auto initial = StageTimingModel::evaluateDriver(cell, {}, typical_cap, FastStaAnalysisKind::kLate);
  if (!initial) {
    return std::nullopt;
  }
  if (worst(initial->worst_slew_ns) == 0.0) {
    return 0.0;
  }
  EdgeValues previous = initial->worst_slew_ns;
  double lo = 0.0;
  for (const double hi : std::span<const double>(knots).subspan(1U)) {
    const auto timing = StageTimingModel::evaluateDriver(cell, {hi, hi}, typical_cap, FastStaAnalysisKind::kLate);
    if (!timing) {
      return std::nullopt;
    }
    double lower_fraction = 0.0;
    double upper_fraction = 1.0;
    for (std::size_t edge = 0U; edge < previous.size(); ++edge) {
      const double f0 = previous[edge] - lo;
      const double f1 = timing->worst_slew_ns[edge] - hi;
      if (f0 > 0.0) {
        lower_fraction = f1 > 0.0 ? std::numeric_limits<double>::infinity() : std::max(lower_fraction, f0 / (f0 - f1));
      } else if (f1 > 0.0) {
        upper_fraction = std::min(upper_fraction, f0 / (f0 - f1));
      }
    }
    if (lower_fraction <= upper_fraction) {
      return std::lerp(lo, hi, lower_fraction);
    }
    previous = timing->worst_slew_ns;
    lo = hi;
  }
  return std::nullopt;
}

auto driverCapLimit(const DriverMaster& driver, double design_cap) -> double
{
  return driver.output_limits.cap_pf.value_or(bound(design_cap, driver.liberty.output_cap_limit_pf));
}

auto capLimit(const DriverMaster& driver, double design_cap) -> double
{
  const auto table_limit = tableUpperBound(driver.liberty.timing_arc, FastStaLibertyAxisKind::kOutputLoad);
  if (driver.output_limits.cap_pf) {
    return std::min(table_limit, *driver.output_limits.cap_pf);
  }
  return bound(bound(table_limit, design_cap), driver.liberty.output_cap_limit_pf);
}

auto outputSlewLimit(const DriverMaster& driver, double design_slew) -> EdgeValues
{
  const auto fallback = bound(design_slew, driver.liberty.output_slew_limit_ns);
  return {driver.output_limits.slew_ns[0].value_or(fallback), driver.output_limits.slew_ns[1].value_or(fallback)};
}

auto inputSlewLimit(const DriverMaster& driver, double design_slew) -> double
{
  const auto& cell = driver.liberty;
  const auto fallback = bound(design_slew, cell.input_slew_limit_ns);
  const auto& limits = driver.input_limits.slew_ns;
  return std::min({tableUpperBound(cell.timing_arc, FastStaLibertyAxisKind::kInputSlew), limits[0].value_or(fallback), limits[1].value_or(fallback)});
}

auto stageSlewCeiling(const DriverMaster& driver, double design_slew) -> double
{
  return std::min({design_slew, inputSlewLimit(driver, design_slew), std::ranges::min(outputSlewLimit(driver, design_slew))});
}

auto capAtSlew(const FastStaLibertyCell& cell, double reference, double limit, const EdgeValues& slew_limits, const EdgeValues& unloaded_slew) -> double
{
  if (unloaded_slew[0] > slew_limits[0] || unloaded_slew[1] > slew_limits[1]) {
    return 0.0;
  }
  auto last_slew = unloaded_slew;
  double legal_cap = 0.0;
  const auto knots = slewKnots(cell, FastStaLibertyAxisKind::kOutputLoad, limit);
  for (const double next_cap : std::span<const double>(knots).subspan(1U)) {
    const auto next = StageTimingModel::evaluateDriver(cell, {reference, reference}, next_cap, FastStaAnalysisKind::kLate);
    if (!next) {
      return 0.0;
    }
    if (next->worst_slew_ns[0] > slew_limits[0] || next->worst_slew_ns[1] > slew_limits[1]) {
      double limit_fraction = 1.0;
      for (std::size_t edge = 0U; edge < last_slew.size(); ++edge) {
        if (next->worst_slew_ns[edge] > slew_limits[edge]) {
          limit_fraction = std::min(limit_fraction, (slew_limits[edge] - last_slew[edge]) / (next->worst_slew_ns[edge] - last_slew[edge]));
        }
      }
      legal_cap = std::lerp(legal_cap, next_cap, limit_fraction);
      break;
    }
    legal_cap = next_cap;
    last_slew = next->worst_slew_ns;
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
  double hi = capAtSlew(cell, slew_ceiling, characterized_cap, {slew_ceiling, slew_ceiling}, unloaded->worst_slew_ns);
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

auto makeMaster(const DriverMaster& driver, double reference, const ClockRouteSegmentRc& rc, double design_cap, double design_slew, double robust_slew)
    -> std::optional<MasterTiming>
{
  const auto& cell = driver.liberty;
  const double input_limit = inputSlewLimit(driver, design_slew);
  if (!std::isfinite(cell.input_cap_pf) || cell.input_cap_pf <= 0.0 || reference > input_limit || cell.cell_master.empty()) {
    return std::nullopt;
  }
  const double hard_cap = driverCapLimit(driver, design_cap);
  const double characterized_cap = capLimit(driver, design_cap);
  const auto unloaded = StageTimingModel::evaluateDriver(cell, {reference, reference}, 0.0, FastStaAnalysisKind::kLate);
  const auto slew_limits = outputSlewLimit(driver, design_slew);
  if (characterized_cap <= 0.0 || !unloaded || (unloaded->worst_slew_ns[0] > slew_limits[0] || unloaded->worst_slew_ns[1] > slew_limits[1])) {
    return std::nullopt;
  }
  const double repeater_cap = capAtSlew(cell, reference, characterized_cap, slew_limits, unloaded->worst_slew_ns);
  const double safe_cap = capAtSlew(cell, reference, repeater_cap, EdgeValues{std::min(slew_limits[0], robust_slew), std::min(slew_limits[1], robust_slew)},
                                    unloaded->worst_slew_ns);
  const auto loaded = StageTimingModel::evaluateDriver(cell, {reference, reference}, repeater_cap, FastStaAnalysisKind::kLate);
  if (!loaded || repeater_cap <= 0.0) {
    return std::nullopt;
  }
  const double cap_per_um = std::max(rc.capacitance_per_um_pf, rc.timing_capacitance_per_um_pf);
  const double end_cap = std::max(rc.capacitance_end_pf, rc.timing_capacitance_end_pf);
  const double remaining_cap = std::max(0.0, repeater_cap - cell.input_cap_pf - end_cap);
  return MasterTiming{
      .driver = driver,
      .intercept_ns = worst(unloaded->delay_ns),
      .slope_ns_per_pf = std::max(0.0, (worst(loaded->delay_ns) - worst(unloaded->delay_ns)) / repeater_cap),
      .safe_cap_pf = safe_cap,
      .hard_cap_pf = hard_cap,
      .safe_input_slew_ns = input_limit,
      .safe_wirelength_um = cap_per_um > 0.0 ? remaining_cap / cap_per_um : std::numeric_limits<double>::infinity(),
  };
}

}  // namespace

auto MeasureLibraryStageTiming(std::span<const DriverMaster> masters, double cap_limit_pf, double slew_limit_ns, [[maybe_unused]] const ClockRouteSegmentRc* rc)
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
    const auto nominal = legalStage(cell, capLimit(master, cap_limit_pf), stageSlewCeiling(master, robust));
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
  return LibraryStageTiming{.median_load_pf = median(nominal_loads),
                            .median_slew_ns = median(nominal_slews),
                            .median_delay_ns = median(nominal_delays),
                            .fastest_delay_ns = fastest_delay,
                            .robust_slew_limit_ns = robust};
}

auto StageTimingModel::calibrate(std::span<const DriverMaster> drivers, const ClockRouteSegmentRc& rc, double cap_limit_pf, double slew_limit_ns)
    -> std::optional<StageTimingModel>
{
  if (!std::isfinite(cap_limit_pf) || cap_limit_pf <= 0.0 || !std::isfinite(slew_limit_ns) || slew_limit_ns <= 0.0) {
    return std::nullopt;
  }
  std::vector<const DriverMaster*> positive_drivers;
  double max_slew_ceiling = 0.0;
  for (const auto& driver : drivers) {
    const auto& cell = driver.liberty;
    if (isStageBuffer(cell) && capLimit(driver, cap_limit_pf) > 0.0 && evaluateDriver(cell, {}, 0.0, FastStaAnalysisKind::kLate)) {
      positive_drivers.push_back(&driver);
      max_slew_ceiling = std::max(max_slew_ceiling, stageSlewCeiling(driver, slew_limit_ns));
    }
  }
  const auto stage = MeasureLibraryStageTiming(drivers, cap_limit_pf, slew_limit_ns, &rc);
  if (!stage || !std::isfinite(stage->median_slew_ns) || stage->median_slew_ns <= 0.0 || !std::isfinite(stage->median_delay_ns) || stage->median_delay_ns <= 0.0
      || max_slew_ceiling <= 0.0) {
    return std::nullopt;
  }
  StageTimingModel model;
  model._robust_slew_limit_ns = stage->robust_slew_limit_ns;
  model._reference_slew_ns = std::min(stage->median_slew_ns, max_slew_ceiling);
  model._stage_delay_ns = stage->median_delay_ns;
  const auto supports_reference = [&](const DriverMaster* driver) -> bool {
    return model._reference_slew_ns <= stageSlewCeiling(*driver, slew_limit_ns)
           && makeMaster(*driver, model._reference_slew_ns, rc, cap_limit_pf, slew_limit_ns, model.robustSlewLimit()).has_value();
  };
  if (std::ranges::none_of(positive_drivers, supports_reference)) {
    // A characterized input can still leave no legal output load. In that
    // case use the highest supported fixed point for a single receiver.
    std::optional<double> fallback;
    for (const auto* driver : positive_drivers) {
      const auto& cell = driver->liberty;
      const double load = std::min(cell.input_cap_pf, capLimit(*driver, cap_limit_pf));
      const auto reference = fixedPoint(cell, load, std::min(model._reference_slew_ns, stageSlewCeiling(*driver, slew_limit_ns)));
      if (reference && (!fallback || *reference > *fallback) && makeMaster(*driver, *reference, rc, cap_limit_pf, slew_limit_ns, model.robustSlewLimit())) {
        fallback = reference;
      }
    }
    if (!fallback) {
      return std::nullopt;
    }
    model._reference_slew_ns = *fallback;
  }
  double propagation = std::numeric_limits<double>::infinity();
  for (const auto& driver : drivers) {
    if (auto master = makeMaster(driver, model._reference_slew_ns, rc, cap_limit_pf, slew_limit_ns, model.robustSlewLimit())) {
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
  return makeMaster(driver, _reference_slew_ns, rc, cap_limit_pf, slew_limit_ns, _robust_slew_limit_ns);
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
    if (arc.conditional || arc.edge_triggered || arc.rise_only || arc.fall_only || arc.positive_unate == arc.negative_unate || !std::isfinite(output_load_pf)
        || output_load_pf < 0.0) {
      return std::nullopt;
    }
    DriverTiming result;
    for (std::size_t edge = 0; edge < kTransitions.size(); ++edge) {
      const double slew_in = input_slew_ns[arc.negative_unate ? 1U - edge : edge];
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
  if (cell.timing_arcs.size() <= 1U || std::ranges::any_of(cell.timing_arcs, [](const auto& arc) -> bool { return arc.conditional; })) {
    return evaluate_arc(cell.timing_arc);
  }
  if (!std::isfinite(output_load_pf) || output_load_pf < 0.0) {
    return std::nullopt;
  }
  DriverTiming selected;
  std::array<bool, 2U> edge_seen{false, false};
  for (const auto& arc : cell.timing_arcs) {
    if (arc.conditional || arc.edge_triggered || (arc.rise_only && arc.fall_only) || arc.positive_unate == arc.negative_unate
        || arc.positive_unate != cell.timing_arc.positive_unate || arc.negative_unate != cell.timing_arc.negative_unate) {
      return std::nullopt;
    }
    for (std::size_t edge = 0U; edge < kTransitions.size(); ++edge) {
      if ((edge == 0U && arc.fall_only) || (edge == 1U && arc.rise_only)) {
        continue;
      }
      const double slew_in = input_slew_ns[arc.negative_unate ? 1U - edge : edge];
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

}  // namespace icts

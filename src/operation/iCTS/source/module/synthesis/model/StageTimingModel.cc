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

auto modeledArcs(const FastStaLibertyCell& cell) -> std::span<const FastStaLibertyArc>
{
  if (cell.timing_arcs.size() > 1U && std::ranges::none_of(cell.timing_arcs, [](const auto& arc) { return arc.conditional; })) {
    return cell.timing_arcs;
  }
  return std::span(&cell.timing_arc, 1U);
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
      const auto input_knots = slewKnots(std::span(&table, 1U), FastStaLibertyAxisKind::kInputSlew, input_limits[arc.negative_unate ? 1U - edge : edge]);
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

auto makeMaster(const DriverMaster& driver, const ClockRouteSegmentRc& rc, double design_cap, double design_slew) -> std::optional<MasterTiming>
{
  const auto& cell = driver.liberty;
  const auto input_limits = inputSlewLimits(driver, design_slew);
  if (!std::isfinite(cell.input_cap_pf) || cell.input_cap_pf <= 0.0 || cell.cell_master.empty()) {
    return std::nullopt;
  }
  const double hard_cap = driverCapLimit(driver, design_cap);
  const auto point = legalStage(cell, capLimit(driver, design_cap), stageSlewCeiling(driver, design_slew));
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
  const double remaining_cap = std::max(0.0, safe_cap - cell.input_cap_pf - end_cap);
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
  master.driver.input_limits.slew_ns = {input_limits[0], input_limits[1]};
  master.slew_envelope = makeSlewEnvelope(cell, input_limits, hard_cap);
  if (master.slew_envelope.empty()) {
    return std::nullopt;
  }
  return master;
}

}  // namespace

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
      auto& limit = limits[arc.negative_unate ? 1U - edge : edge];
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
  const auto stage = MeasureLibraryStageTiming(drivers, cap_limit_pf, slew_limit_ns, &rc);
  if (!stage || !std::isfinite(stage->median_slew_ns) || stage->median_slew_ns <= 0.0 || !std::isfinite(stage->median_delay_ns)
      || stage->median_delay_ns <= 0.0) {
    return std::nullopt;
  }
  StageTimingModel model;
  model._robust_slew_limit_ns = stage->robust_slew_limit_ns;
  model._reference_slew_ns = stage->median_slew_ns;
  model._stage_delay_ns = stage->median_delay_ns;
  double propagation = std::numeric_limits<double>::infinity();
  for (const auto& driver : drivers) {
    if (auto master = makeMaster(driver, rc, cap_limit_pf, slew_limit_ns)) {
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
  return makeMaster(driver, rc, cap_limit_pf, slew_limit_ns);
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

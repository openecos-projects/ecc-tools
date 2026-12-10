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
 * @file FastSTADmpCeff.cc
 * @author Dawn Li (dawnli619215645@gmail.com)
 * @date 2026-05-18
 * @brief DMP effective capacitance and load slew calculation for CTS timing.
 */

#include "FastSTADmpCeff.hh"

#include <algorithm>
#include <bit>
#include <cmath>
#include <optional>
#include <string>
#include <utility>

#include "FastSTAClockTiming.hh"
#include "FastSTADmpCeffSolver.hh"
#include "FastSTATypes.hh"
#include "liberty_model/FastSTALibertyModel.hh"

namespace icts {
namespace {

using fast_sta_dmp::DmpExp;
using fast_sta_dmp::FindRoot;
using fast_sta_dmp::InputThreshold;
using fast_sta_dmp::kEpsilon;
using fast_sta_dmp::kFindRootMaxIter;
using fast_sta_dmp::kThresholdTimeTolerance;
using fast_sta_dmp::SlewDerate;
using fast_sta_dmp::SlewLowerThreshold;
using fast_sta_dmp::SlewUpperThreshold;

struct LoadRampCoefficients
{
  double d1 = 0.0;
  double d3 = 0.0;
  double d4 = 0.0;
  double d5 = 0.0;
  bool valid = false;
};

auto loadRampCoefficients(const FastStaDmpDriverResult& state, double p3_per_ns) -> LoadRampCoefficients
{
  const auto denom1 = state.pole1_per_ns - p3_per_ns;
  if (std::abs(denom1) <= kEpsilon || std::abs(p3_per_ns) <= kEpsilon) {
    return {};
  }
  if (state.algorithm == FastStaDmpAlgorithm::kPi) {
    const auto denom2 = state.pole2_per_ns - p3_per_ns;
    if (std::abs(denom2) <= kEpsilon) {
      return {};
    }
    return {.d1 = state.waveform_scale * (state.waveform_offset - state.waveform_slope / p3_per_ns),
            .d3 = -p3_per_ns * state.waveform_scale * state.first_pole_weight / denom1,
            .d4 = -p3_per_ns * state.waveform_scale * state.second_pole_weight / denom2,
            .d5 = state.waveform_scale
                  * (state.waveform_slope / p3_per_ns - state.waveform_offset + p3_per_ns * state.first_pole_weight / denom1
                     + p3_per_ns * state.second_pole_weight / denom2),
            .valid = true};
  }
  if (state.algorithm == FastStaDmpAlgorithm::kZeroNearCap) {
    return {.d1 = state.waveform_scale * (state.waveform_offset - state.waveform_slope / p3_per_ns),
            .d3 = -p3_per_ns * state.waveform_scale * state.first_pole_weight / denom1,
            .d5 = state.waveform_scale * (state.waveform_slope / p3_per_ns - state.waveform_offset + p3_per_ns * state.first_pole_weight / denom1),
            .valid = true};
  }
  return {};
}

auto loadRampIntegral(const FastStaDmpDriverResult& state, const LoadRampCoefficients& coefficients, double t_ns, double p3_per_ns) -> std::pair<double, double>
{
  if (!coefficients.valid) {
    return {0.0, 0.0};
  }
  const auto [d1, d3, d4, d5, valid] = coefficients;
  const auto exp_p1 = DmpExp(-state.pole1_per_ns * t_ns);
  if (state.algorithm == FastStaDmpAlgorithm::kPi) {
    const auto exp_p2 = DmpExp(-state.pole2_per_ns * t_ns);
    const auto exp_p3 = DmpExp(-p3_per_ns * t_ns);
    return {d1 + t_ns + d3 * exp_p1 + d4 * exp_p2 + d5 * exp_p3,
            1.0 - d3 * state.pole1_per_ns * exp_p1 - d4 * state.pole2_per_ns * exp_p2 - d5 * p3_per_ns * exp_p3};
  }
  const auto exp_p3 = DmpExp(-p3_per_ns * t_ns);
  return {d1 + t_ns + d3 * exp_p1 + d5 * exp_p3, 1.0 - d3 * state.pole1_per_ns * exp_p1 - d5 * p3_per_ns * exp_p3};
}

auto loadRampResponse(const FastStaDmpDriverResult& state, const LoadRampCoefficients& coefficients, double t_ns, double p3_per_ns) -> std::pair<double, double>
{
  const auto t1_ns = t_ns - state.ramp_start_ns;
  if (t1_ns <= 0.0 || state.ramp_duration_ns <= kEpsilon) {
    return {0.0, 0.0};
  }
  const auto [value, deriv] = loadRampIntegral(state, coefficients, t1_ns, p3_per_ns);
  if (t1_ns <= state.ramp_duration_ns) {
    return {value / state.ramp_duration_ns, deriv / state.ramp_duration_ns};
  }
  const auto [dt_value, dt_deriv] = loadRampIntegral(state, coefficients, t1_ns - state.ramp_duration_ns, p3_per_ns);
  return {(value - dt_value) / state.ramp_duration_ns, (deriv - dt_deriv) / state.ramp_duration_ns};
}

auto findLoadThresholdTime(const FastStaDmpDriverResult& state, const LoadRampCoefficients& coefficients, double p3_per_ns, double threshold, double lower,
                           double upper) -> std::optional<double>
{
  if (upper <= lower) {
    upper = lower + std::max(state.ramp_duration_ns, 1e-6);
  }
  return FindRoot(
      [&](double t, double& y_value, double& dy_value) -> void {
        const auto [vl_value, dvl_dt] = loadRampResponse(state, coefficients, t, p3_per_ns);
        y_value = vl_value - threshold;
        dy_value = dvl_dt;
      },
      lower, upper, kThresholdTimeTolerance, kFindRootMaxIter);
}

auto loadThresholdUpperBound(const FastStaDmpDriverResult& state, double elmore_delay_ns) -> double
{
  if (state.algorithm == FastStaDmpAlgorithm::kPi) {
    return state.ramp_start_ns + state.ramp_duration_ns + (state.near_cap_pf + state.far_cap_pf) * (state.rd_ns_per_pf + state.rpi_ns_per_pf) * 2.0
           + elmore_delay_ns * 2.0;
  }
  if (state.algorithm == FastStaDmpAlgorithm::kZeroNearCap) {
    return state.ramp_start_ns + state.ramp_duration_ns + state.far_cap_pf * (state.rd_ns_per_pf + state.rpi_ns_per_pf) * 2.0 + elmore_delay_ns * 2.0;
  }
  return state.ramp_start_ns + state.ramp_duration_ns + elmore_delay_ns * 2.0;
}

auto applyThresholdAdjust(const FastStaDmpDriverResult& driver_timing, const FastStaLibertyCell* load_cell, double& wire_delay_ns, double& load_slew_ns) -> void
{
  if (load_cell == nullptr
      || (!driver_timing.driver_library_name.empty() && !load_cell->library_name.empty() && driver_timing.driver_library_name == load_cell->library_name)) {
    return;
  }
  const auto load_vth = InputThreshold(*load_cell, driver_timing.transition);
  const auto load_lower = SlewLowerThreshold(*load_cell, driver_timing.transition);
  const auto load_upper = SlewUpperThreshold(*load_cell, driver_timing.transition);
  const auto load_derate = SlewDerate(*load_cell);
  const auto driver_span = driver_timing.slew_upper_threshold - driver_timing.slew_lower_threshold;
  const auto load_span = load_upper - load_lower;
  if (driver_span <= kEpsilon || load_span <= kEpsilon) {
    return;
  }

  const auto delay_delta = load_slew_ns * ((load_vth - driver_timing.output_threshold) / driver_span);
  wire_delay_ns += driver_timing.transition == FastStaTransition::kRise ? delay_delta : -delay_delta;
  load_slew_ns *= (load_span / load_derate) / (driver_span / driver_timing.slew_derate);
  wire_delay_ns = std::max(0.0, wire_delay_ns);
  load_slew_ns = std::max(0.0, load_slew_ns);
}

}  // namespace

auto FastStaDmpCeff::calcDriverTiming(const FastStaLibertyCell& driver_cell, const FastStaPiModel& pi, FastStaTransition transition, double input_slew_ns)
    -> FastStaDmpDriverResult
{
  return calcDriverTiming(driver_cell, driver_cell.timing_arc, pi, transition, input_slew_ns);
}

auto FastStaDmpCeff::calcDriverTiming(const FastStaLibertyCell& driver_cell, const FastStaLibertyArc& timing_arc, const FastStaPiModel& pi,
                                      FastStaTransition transition, double input_slew_ns) -> FastStaDmpDriverResult
{
  fast_sta_dmp::DriverRampSolver solver(driver_cell, timing_arc, pi, transition, input_slew_ns);
  return solver.solve();
}

auto FastStaDmpCeff::calcDriverTiming(const FastStaLibertyCell& driver_cell, const FastStaLibertyArc& timing_arc, const FastStaPiModel& pi,
                                      FastStaTransition transition, double input_slew_ns, FastStaDriverTables::TransitionTables tables)
    -> FastStaDmpDriverResult
{
  fast_sta_dmp::DriverRampSolver solver(driver_cell, timing_arc, pi, transition, input_slew_ns, tables.delay, tables.slew);
  return solver.solve();
}

auto FastStaDmpCeff::sameLoadWaveform(const FastStaDmpDriverResult& lhs, const FastStaDmpDriverResult& rhs) -> bool
{
  const auto bits = [](const FastStaDmpDriverResult& state) {
    const std::array values{state.driver_slew_ns,
                            state.driver_waveform_delay_ns,
                            state.driver_waveform_slew_ns,
                            state.ramp_start_ns,
                            state.ramp_duration_ns,
                            state.near_cap_pf,
                            state.far_cap_pf,
                            state.rpi_ns_per_pf,
                            state.rd_ns_per_pf,
                            state.output_threshold,
                            state.slew_lower_threshold,
                            state.slew_upper_threshold,
                            state.slew_derate,
                            state.pole1_per_ns,
                            state.pole2_per_ns,
                            state.waveform_scale,
                            state.waveform_offset,
                            state.waveform_slope,
                            state.first_pole_weight,
                            state.second_pole_weight};
    return std::bit_cast<std::array<std::uint64_t, values.size()>>(values);
  };
  return lhs.valid == rhs.valid && lhs.driver_waveform_valid == rhs.driver_waveform_valid && lhs.algorithm == rhs.algorithm && lhs.transition == rhs.transition
         && lhs.driver_library_name == rhs.driver_library_name && bits(lhs) == bits(rhs);
}

auto FastStaDmpCeff::calcLoadDelaySlew(const FastStaDmpDriverResult& driver_timing, double elmore_delay_ns, const FastStaLibertyCell* load_cell)
    -> FastStaDmpLoadResult
{
  const auto elmore_ns = std::max(0.0, elmore_delay_ns);
  auto wire_delay_ns = elmore_ns;
  auto load_slew_ns = std::max(0.0, driver_timing.driver_slew_ns);

  if (driver_timing.valid && driver_timing.driver_waveform_valid && elmore_ns > 0.0 && elmore_ns >= std::max(0.0, driver_timing.driver_slew_ns) * 1e-3) {
    const auto p3_per_ns = 1.0 / elmore_ns;
    const auto coefficients = loadRampCoefficients(driver_timing, p3_per_ns);
    const auto upper = loadThresholdUpperBound(driver_timing, elmore_ns);
    const auto load_delay = findLoadThresholdTime(driver_timing, coefficients, p3_per_ns, driver_timing.output_threshold, driver_timing.ramp_start_ns, upper);
    if (load_delay.has_value()) {
      const auto tl
          = findLoadThresholdTime(driver_timing, coefficients, p3_per_ns, driver_timing.slew_lower_threshold, driver_timing.ramp_start_ns, *load_delay);
      const auto th = findLoadThresholdTime(driver_timing, coefficients, p3_per_ns, driver_timing.slew_upper_threshold, *load_delay, upper);
      if (tl.has_value() && th.has_value()) {
        wire_delay_ns = *load_delay - driver_timing.driver_waveform_delay_ns;
        const auto waveform_slew_ns = (*th - *tl) / driver_timing.slew_derate;
        load_slew_ns += waveform_slew_ns - driver_timing.driver_waveform_slew_ns;
        if (wire_delay_ns < 0.0) {
          wire_delay_ns = elmore_ns;
        }
        load_slew_ns = std::max(load_slew_ns, driver_timing.driver_slew_ns);
      }
    }
  }

  applyThresholdAdjust(driver_timing, load_cell, wire_delay_ns, load_slew_ns);
  return FastStaDmpLoadResult{.valid = true, .wire_delay_ns = std::max(0.0, wire_delay_ns), .load_slew_ns = std::max(0.0, load_slew_ns)};
}

auto FastStaDmpCeff::calcInputPortDelaySlew(double input_slew_ns, double elmore_delay_ns, FastStaTransition transition, const FastStaLibertyCell* load_cell)
    -> FastStaDmpLoadResult
{
  const auto elmore_ns = std::max(0.0, elmore_delay_ns);
  const auto vth = load_cell != nullptr ? fast_sta_dmp::InputThreshold(*load_cell, transition) : 0.5;
  const auto vl_threshold = load_cell != nullptr ? fast_sta_dmp::SlewLowerThreshold(*load_cell, transition) : 0.2;
  const auto vh_threshold = load_cell != nullptr ? fast_sta_dmp::SlewUpperThreshold(*load_cell, transition) : 0.8;
  const auto derate = load_cell != nullptr ? fast_sta_dmp::SlewDerate(*load_cell) : 1.0;
  auto wire_delay_ns = 0.0;
  auto load_slew_ns = std::max(0.0, input_slew_ns);
  if (elmore_ns > 0.0 && vth > 0.0 && vth < 1.0 && vl_threshold > 0.0 && vh_threshold > vl_threshold && vh_threshold < 1.0) {
    struct PortThresholds
    {
      double input = 0.0;
      double lower = 0.0;
      double upper = 0.0;
      double delay_log = 0.0;
      double slew_log = 0.0;
    };
    static thread_local PortThresholds by_edge[2];
    auto& thresholds = by_edge[transition == FastStaTransition::kRise ? 0U : 1U];
    if (thresholds.input != vth || thresholds.lower != vl_threshold || thresholds.upper != vh_threshold) {
      thresholds = {vth, vl_threshold, vh_threshold, std::log(1.0 - vth), std::log((1.0 - vl_threshold) / (1.0 - vh_threshold))};
    }
    wire_delay_ns = -elmore_ns * thresholds.delay_log;
    load_slew_ns += elmore_ns * thresholds.slew_log / derate;
  }
  return FastStaDmpLoadResult{.valid = true, .wire_delay_ns = std::max(0.0, wire_delay_ns), .load_slew_ns = std::max(0.0, load_slew_ns)};
}

}  // namespace icts

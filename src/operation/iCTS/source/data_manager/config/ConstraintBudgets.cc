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
 * @file ConstraintBudgets.cc
 * @brief Native design-rule results override JSON independently of tightness.
 */
#include "ConstraintBudgets.hh"

#include <cmath>
#include <map>
#include <optional>
#include <string>
#include <utility>

#include "Config.hh"
#include "constraints/TimingConstraints.hh"

namespace icts {
namespace {

struct ClockTransitionValues
{
  std::optional<double> both;
  std::optional<double> rise;
  std::optional<double> fall;
  bool invalid = false;
};

auto retainClockTransition(std::optional<double>& slot, double value) -> bool
{
  if (!slot.has_value()) {
    slot = value;
    return true;
  }
  return *slot == value;
}

auto resolveClockTransition(const ClockTransitionValues& values) -> std::optional<double>
{
  if (values.invalid) {
    return std::nullopt;
  }
  std::optional<double> resolved;
  const auto take = [&](const std::optional<double>& value) -> bool {
    if (!value.has_value()) {
      return true;
    }
    if (!resolved.has_value()) {
      resolved = value;
      return true;
    }
    return *resolved == *value;
  };
  // A single edge-specific constraint cannot certify a common CTS bound. Both
  // edges, or a native `-both` constraint, must agree before it is consumed.
  if (values.both.has_value()) {
    return take(values.both) && (!values.rise.has_value() || take(values.rise)) && (!values.fall.has_value() || take(values.fall)) ? resolved : std::nullopt;
  }
  if (!values.rise.has_value() || !values.fall.has_value() || !take(values.rise) || !take(values.fall)) {
    return std::nullopt;
  }
  return resolved;
}

auto designLimit(const std::vector<SdcElectricalLimit>& limits, SdcElectricalRule rule) -> std::optional<double>
{
  if (rule == SdcElectricalRule::kTransition) {
    ClockTransitionValues values;
    bool found = false;
    for (const auto& limit : limits) {
      if (limit.scope != SdcElectricalScope::kDesign || limit.rule != rule) {
        continue;
      }
      found = true;
      if (!std::isfinite(limit.value) || limit.value <= 0.0) {
        return limit.value;
      }
      bool accepted = false;
      switch (limit.transition) {
        case SdcTransition::kBoth:
          accepted = retainClockTransition(values.both, limit.value);
          break;
        case SdcTransition::kRise:
          accepted = retainClockTransition(values.rise, limit.value);
          break;
        case SdcTransition::kFall:
          accepted = retainClockTransition(values.fall, limit.value);
          break;
      }
      values.invalid = values.invalid || !accepted;
    }
    return found ? resolveClockTransition(values) : std::nullopt;
  }
  for (const auto& limit : limits) {
    if (limit.scope == SdcElectricalScope::kDesign && limit.rule == rule) {
      return limit.value;
    }
  }
  return std::nullopt;
}

auto acceptLimit(const std::optional<double>& value, ConstraintBudget& row) -> bool
{
  if (!value.has_value()) {
    return false;
  }
  if (!std::isfinite(*value) || *value <= 0.0) {
    row.rejected = true;
    return false;
  }
  row.value = *value;
  row.from_sdc = true;
  return true;
}

}  // namespace

auto ApplyConstraintBudgets(const std::vector<SdcElectricalLimit>& limits, Config& config) -> std::vector<ConstraintBudget>
{
  ConstraintBudget fanout{.rule = "max_fanout", .value = static_cast<double>(config.get_max_fanout()), .configured = config.has_max_fanout()};
  const auto fanout_limit = designLimit(limits, SdcElectricalRule::kFanout);
  if (fanout_limit.has_value()) {
    if (std::isfinite(*fanout_limit) && *fanout_limit >= Config::kMinFanout && *fanout_limit <= Config::kMaxFanout) {
      config.set_max_fanout(static_cast<unsigned>(std::floor(*fanout_limit)));
      fanout.value = config.get_max_fanout();
      fanout.from_sdc = true;
    } else {
      fanout.rejected = true;
    }
  }
  ConstraintBudget transition{.rule = "max_transition", .value = config.get_max_buf_tran(), .configured = config.has_max_buf_tran()};
  if (acceptLimit(designLimit(limits, SdcElectricalRule::kTransition), transition)) {
    config.set_max_buf_tran(transition.value);
    config.set_max_sink_tran(transition.value);
    config.set_sdc_max_transition_ns(transition.value);
  }
  ConstraintBudget cap{.rule = "max_capacitance", .value = config.get_max_cap(), .configured = config.has_max_cap()};
  if (acceptLimit(designLimit(limits, SdcElectricalRule::kCapacitance), cap)) {
    config.set_max_cap(cap.value);
    config.set_sdc_max_cap_pf(cap.value);
  }
  return {std::move(fanout), std::move(transition), std::move(cap)};
}

auto ApplyClockTransitionBudgets(const std::vector<SdcClockTransition>& transitions, Config& config) -> std::vector<ClockTransitionBudget>
{
  std::map<std::string, ClockTransitionValues> values_by_clock;
  for (const auto& transition : transitions) {
    if (!transition.max) {
      continue;
    }
    for (const auto& object : transition.clocks) {
      if (object.kind != SdcObjectKind::kClock || object.name.empty()) {
        continue;
      }
      auto& values = values_by_clock[object.name];
      if (!std::isfinite(transition.value_ns) || transition.value_ns <= 0.0) {
        values.invalid = true;
        continue;
      }
      bool accepted = false;
      switch (transition.transition) {
        case SdcTransition::kBoth:
          accepted = retainClockTransition(values.both, transition.value_ns);
          break;
        case SdcTransition::kRise:
          accepted = retainClockTransition(values.rise, transition.value_ns);
          break;
        case SdcTransition::kFall:
          accepted = retainClockTransition(values.fall, transition.value_ns);
          break;
      }
      values.invalid = values.invalid || !accepted;
    }
  }

  std::vector<ClockTransitionBudget> result;
  result.reserve(values_by_clock.size());
  for (const auto& [clock_name, values] : values_by_clock) {
    ClockTransitionBudget row{.clock_name = clock_name};
    const auto resolved = resolveClockTransition(values);
    if (!resolved.has_value()) {
      row.rejected = true;
    } else {
      row.value_ns = *resolved;
      row.from_sdc = true;
      config.set_sdc_clock_transition_ns(clock_name, *resolved);
    }
    result.push_back(std::move(row));
  }
  return result;
}

}  // namespace icts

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
 * @file ClockCellPolicy.cc @brief Cell policy implementation. */
#include "ClockCellPolicy.hh"

#include <algorithm>
#include <cmath>
#include <ranges>
#include <tuple>

namespace icts {
namespace {

auto finite(double value) -> bool
{
  return std::isfinite(value);
}

auto le(double lhs, double rhs) -> bool
{
  return finite(lhs) && finite(rhs) && lhs <= rhs;
}

auto ge(double lhs, double rhs) -> bool
{
  return finite(lhs) && finite(rhs) && lhs >= rhs;
}

auto strictlyLess(double lhs, double rhs) -> bool
{
  return finite(lhs) && finite(rhs) && lhs < rhs;
}

auto metricsCharacterized(const ClockCellMetrics& metrics) -> bool
{
  return metrics.characterized && finite(metrics.drive_limit) && finite(metrics.input_pin_cap_pf) && finite(metrics.area_um2) && finite(metrics.leakage)
         && std::ranges::all_of(metrics.delay_ns, finite) && std::ranges::all_of(metrics.slew_ns, finite)
         && std::ranges::all_of(metrics.delay_samples_ns, finite) && std::ranges::all_of(metrics.slew_samples_ns, finite)
         && (metrics.delay_samples_ns.empty() == metrics.slew_samples_ns.empty())
         && (metrics.delay_samples_ns.empty() || metrics.delay_samples_ns.size() == metrics.slew_samples_ns.size());
}

template <typename Predicate>
auto compareSamples(const std::vector<double>& lhs, const std::vector<double>& rhs, Predicate predicate) -> bool
{
  if (lhs.empty() || lhs.size() != rhs.size()) {
    return true;
  }
  return std::ranges::equal(lhs, rhs, predicate);
}

template <typename Predicate>
auto dominatesBy(const ClockCellMetrics& lhs, const ClockCellMetrics& rhs, Predicate extra) -> bool
{
  if (!metricsCharacterized(lhs) || !metricsCharacterized(rhs) || !extra(lhs, rhs)) {
    return false;
  }
  if (!ge(lhs.drive_limit, rhs.drive_limit) || !le(lhs.input_pin_cap_pf, rhs.input_pin_cap_pf) || !le(lhs.area_um2, rhs.area_um2)) {
    return false;
  }
  bool strict
      = strictlyLess(rhs.drive_limit, lhs.drive_limit) || strictlyLess(lhs.input_pin_cap_pf, rhs.input_pin_cap_pf) || strictlyLess(lhs.area_um2, rhs.area_um2);
  for (std::size_t edge = 0U; edge < lhs.delay_ns.size(); ++edge) {
    if (!le(lhs.delay_ns[edge], rhs.delay_ns[edge]) || !le(lhs.slew_ns[edge], rhs.slew_ns[edge])) {
      return false;
    }
    strict = strict || strictlyLess(lhs.delay_ns[edge], rhs.delay_ns[edge]) || strictlyLess(lhs.slew_ns[edge], rhs.slew_ns[edge]);
  }
  if (!compareSamples(lhs.delay_samples_ns, rhs.delay_samples_ns, [](double left, double right) -> bool { return left <= right; })
      || !compareSamples(lhs.slew_samples_ns, rhs.slew_samples_ns, [](double left, double right) -> bool { return left <= right; })) {
    return false;
  }
  return strict;
}

auto roleAllowed(const ClockCellCandidate& candidate, const ClockCellPolicyConfig& config) -> bool
{
  const auto* selected = &config.clock_buffer_types;
  if (candidate.role == ClockCellRole::kInverter) {
    selected = &config.clock_inverter_types;
  } else if (candidate.role == ClockCellRole::kClockGate) {
    selected = &config.clock_gate_types;
  }
  return selected->empty() || selected->contains(candidate.name);
}

}  // namespace

auto ClockCellPolicy::structurallyEquivalent(const ClockCellCandidate& lhs, const ClockCellCandidate& rhs) -> bool
{
  return lhs.role == rhs.role && lhs.family_key == rhs.family_key && !lhs.family_key.empty();
}

auto ClockCellPolicy::timingDominates(const ClockCellCandidate& lhs, const ClockCellCandidate& rhs) -> bool
{
  return structurallyEquivalent(lhs, rhs)
         && dominatesBy(lhs.metrics, rhs.metrics, [](const ClockCellMetrics&, const ClockCellMetrics&) -> bool { return true; });
}

auto ClockCellPolicy::recoveryDominates(const ClockCellCandidate& lhs, const ClockCellCandidate& rhs) -> bool
{
  if (!structurallyEquivalent(lhs, rhs) || !metricsCharacterized(lhs.metrics) || !metricsCharacterized(rhs.metrics)
      || !ge(lhs.metrics.drive_limit, rhs.metrics.drive_limit) || !le(lhs.metrics.input_pin_cap_pf, rhs.metrics.input_pin_cap_pf)
      || !le(lhs.metrics.area_um2, rhs.metrics.area_um2) || !le(lhs.metrics.leakage, rhs.metrics.leakage)) {
    return false;
  }
  bool strict = strictlyLess(rhs.metrics.drive_limit, lhs.metrics.drive_limit) || strictlyLess(lhs.metrics.input_pin_cap_pf, rhs.metrics.input_pin_cap_pf)
                || strictlyLess(lhs.metrics.area_um2, rhs.metrics.area_um2) || strictlyLess(lhs.metrics.leakage, rhs.metrics.leakage);
  for (std::size_t edge = 0U; edge < lhs.metrics.delay_ns.size(); ++edge) {
    if (!le(lhs.metrics.delay_ns[edge], rhs.metrics.delay_ns[edge]) || !le(lhs.metrics.slew_ns[edge], rhs.metrics.slew_ns[edge])) {
      return false;
    }
    strict
        = strict || strictlyLess(lhs.metrics.delay_ns[edge], rhs.metrics.delay_ns[edge]) || strictlyLess(lhs.metrics.slew_ns[edge], rhs.metrics.slew_ns[edge]);
  }
  if (!compareSamples(lhs.metrics.delay_samples_ns, rhs.metrics.delay_samples_ns, [](double left, double right) -> bool { return left <= right; })
      || !compareSamples(lhs.metrics.slew_samples_ns, rhs.metrics.slew_samples_ns, [](double left, double right) -> bool { return left <= right; })) {
    return false;
  }
  return strict;
}

auto ClockCellPolicy::mayEdit(ClockInstanceAuthority authority, bool topology_change) -> bool
{
  if (authority == ClockInstanceAuthority::kDontTouch) {
    return false;
  }
  return authority != ClockInstanceAuthority::kSizeOnly || !topology_change;
}

auto ClockCellPolicy::lowerLeakageCandidates(const ClockCellCandidate& current, const ClockCellPolicyResult& result) -> std::vector<ClockCellCandidate>
{
  std::vector<ClockCellCandidate> candidates;
  for (const auto& candidate : result.leakage_recovery_pool) {
    if (structurallyEquivalent(candidate, current) && strictlyLess(candidate.metrics.leakage, current.metrics.leakage)) {
      candidates.push_back(candidate);
    }
  }
  return candidates;
}

auto ClockCellPolicy::frontier(const std::vector<ClockCellCandidate>& candidates, bool recovery) -> std::vector<ClockCellCandidate>
{
  std::vector<ClockCellCandidate> result;
  for (const auto& candidate : candidates) {
    if (!metricsCharacterized(candidate.metrics)) {
      continue;
    }
    const bool dominated = std::ranges::any_of(
        candidates, [&](const auto& other) -> bool { return recovery ? recoveryDominates(other, candidate) : timingDominates(other, candidate); });
    if (!dominated) {
      result.push_back(candidate);
    }
  }
  std::ranges::sort(result, [](const auto& lhs, const auto& rhs) -> bool { return std::tie(lhs.family_key, lhs.name) < std::tie(rhs.family_key, rhs.name); });
  return result;
}

auto ClockCellPolicy::build(const std::vector<ClockCellCandidate>& candidates, const ClockCellPolicyConfig& config) -> ClockCellPolicyResult
{
  ClockCellPolicyResult result;
  result.discovered = candidates;
  const auto eligible = [&]() -> std::vector<ClockCellCandidate> {
    std::vector<ClockCellCandidate> values;
    for (const auto& candidate : candidates) {
      if (candidate.dont_use) {
        result.decisions.push_back({candidate.name, "excluded", "dont_use"});
      } else if (!roleAllowed(candidate, config)) {
        result.decisions.push_back({candidate.name, "excluded", "allow_list"});
      } else {
        values.push_back(candidate);
      }
    }
    return values;
  }();
  result.timing_frontier = frontier(eligible, false);
  result.recovery_frontier = frontier(eligible, true);
  result.timing_active_pool = result.timing_frontier;
  result.leakage_recovery_pool = result.recovery_frontier;
  for (const auto& candidate : result.timing_active_pool) {
    result.decisions.push_back({candidate.name, "timing_active_pool", "timing_pareto_frontier_5d"});
  }
  for (const auto& candidate : result.leakage_recovery_pool) {
    result.decisions.push_back({candidate.name, "leakage_recovery_pool", "recovery_pareto_frontier_6d"});
  }
  return result;
}

}  // namespace icts

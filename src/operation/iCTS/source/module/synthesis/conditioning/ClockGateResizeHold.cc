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
 * @file ClockGateResizeHold.cc
 * @brief Hold verification for clock-gate resize trials.
 */
#include <algorithm>
#include <cmath>
#include <limits>

#include "ClockGateResize.hh"
#include "FastSTA.hh"
#include "Logger.hh"
#include "timing/FastSTAHoldCoi.hh"

namespace icts {

auto PrepareFastStaHoldCoi(FastSTA& sta, FastStaContextId source, std::span<const ClockGateHoldCheck> checks) -> FastStaHoldCoiCertificate
{
  std::vector<FastStaGateResizeTarget> targets;
  std::vector<std::string> required_relations;
  targets.reserve(checks.size());
  for (const auto& check : checks) {
    targets.push_back(check.target);
    for (const auto& [relation, _] : check.minimum_slack_ns) {
      required_relations.push_back(relation);
    }
  }
  const auto result = sta.collectHoldCoi(source, targets, required_relations);
  CTSLOG.info(Loc::current(), "Clock gate hold COI: certified=", result.certified, ", visited_logic_node_count=", result.stats.visited_logic_node_count,
              ", selected_relation_count=", result.stats.selected_relation_count, ", boundary_count=", result.stats.boundary_count,
              ", workspace_bytes=", result.stats.workspace_bytes, ", fallback_reason=", result.stats.fallback_reason);
  return result;
}

auto ClockGateResize::verifyHold(FastSTA& sta, const HoldVerificationInput& input) -> bool
{
  const auto coi = PrepareFastStaHoldCoi(sta, input.source, input.checks);
  const auto pending = sta.beginContextTransaction(input.source);
  if (!pending.ok() || !pending.context_id) {
    return false;
  }
  ScopedFastStaContext transaction(&sta, *pending.context_id);
  if (!sta.synchronizeClockContext(*pending.context_id,
                                   {.clock = input.design.findClock(std::string(input.clock_name), std::string(input.net_name)),
                                    .constraints = &input.constraints,
                                    .require_power = sta.contextRequiresPower(input.source),
                                    .committed_design = &input.design,
                                    .committed_layout = &input.layout,
                                    .propagate_all_clocks = true,
                                    .compact_trial_timing = !coi.certified,
                                    .optional_power = !sta.contextRequiresPower(input.source) && input.verified_timing != nullptr},
                                   coi.certified ? input.reusable_routes : std::nullopt)
           .ok()) {
    return false;
  }
  for (const auto& check : input.checks) {
    const auto after = sta.measureClockGateResize(*pending.context_id, check.target);
    if (!after) {
      CTSLOG.info(Loc::current(), "Clock gate measurement unavailable: output=", check.target.output_pin);
      return false;
    }
    double minimum = std::numeric_limits<double>::infinity();
    for (const auto& [relation, before] : check.minimum_slack_ns) {
      const auto measured = after->hold_slack_ns.find(relation);
      if (measured == after->hold_slack_ns.end()) {
        CTSLOG.info(Loc::current(), "Clock gate relation missing: output=", check.target.output_pin, ", relation=", relation);
        return false;
      }
      if (!std::isfinite(measured->second) || measured->second < before) {
        CTSLOG.info(Loc::current(), "Clock gate hold rejected: output=", check.target.output_pin, ", relation=", relation, ", floor_ns=", before,
                    ", slack_ns=", measured->second);
        return false;
      }
      minimum = std::min(minimum, measured->second);
    }
    CTSLOG.info(Loc::current(), "Clock gate hold after optimization: output=", check.target.output_pin, ", checked_relations=", check.minimum_slack_ns.size(),
                ", minimum_slack_ns=", minimum);
  }
  if (input.verified_timing != nullptr) {
    *input.verified_timing = std::move(transaction);
  }
  return true;
}

}  // namespace icts

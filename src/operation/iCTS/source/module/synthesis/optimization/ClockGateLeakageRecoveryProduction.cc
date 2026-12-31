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
 * @file ClockGateLeakageRecoveryProduction.cc @brief Production clock-gate leakage recovery pass. */
#include "ClockOptSession.hh"
#include "LogTable.hh"
#include "Logger.hh"
#include "synthesis/conditioning/ClockGateLeakageRecovery.hh"

namespace icts::optimization {
namespace {

auto queryGateMargins(DataManager& manager, FastStaContextId context, const FastStaGateResizeTarget& target) -> LeakageRecoveryMargins
{
  LeakageRecoveryMargins margins;
  const auto local = manager.getFastSTA().measureClockGateLocalMargins(context, target);
  margins.setup_slack_ns = local.setup_slack_ns;
  margins.hold_slack_ns = local.hold_slack_ns;
  margins.pulse_margin_ns = local.pulse_margin_ns;
  margins.slew_margin_ns = local.slew_margin_ns;
  margins.cap_margin_pf = local.cap_margin_pf;
  margins.setup_available = local.setup_available;
  margins.hold_available = local.hold_available;
  margins.pulse_available = local.pulse_available;
  margins.slew_available = local.slew_available;
  margins.cap_available = local.cap_available;
  return margins;
}

struct RecoveryTrialContext
{
  DataManager* manager;
  std::unique_ptr<Design>* retained_design;
  ClockLayout* layout;
  std::optional<std::vector<ClockEvalState>>* retained;
  std::optional<ClockOptContext>* facts;
  ScopedFastStaContext* retained_context;
  std::function<bool(std::size_t, std::string_view, const std::string&)> certify_override;
};

auto tryRecoverGateMaster(RecoveryTrialContext& context, std::size_t clock_index, std::string_view instance_name, const std::string& master) -> bool
{
  if (context.certify_override) {
    return context.certify_override(clock_index, instance_name, master);
  }
  auto trial = context.retained_design->get()->clone();
  auto* inst = trial->findInst(std::string(instance_name));
  if (inst == nullptr) {
    return false;
  }
  inst->set_cell_master(master);
  const auto batch = context.manager->buildClockProposalBatch(*trial, *context.layout, context.retained_context->id(), true);
  if (!batch.ok()) {
    return false;
  }
  std::optional<FastStaContextId> proposal_id = batch.shared_context_id;
  if (!proposal_id.has_value() && clock_index < batch.clock_context_ids.size()) {
    proposal_id = batch.clock_context_ids[clock_index];
  }
  if (!proposal_id.has_value()) {
    return false;
  }
  ScopedFastStaContext proposal_context(&context.manager->getFastSTA(), *proposal_id);
  ScopedFastStaContext measured_context;
  if (!context.facts->has_value() || !context.retained->has_value()) {
    return false;
  }
  auto measured = collect(*context.manager, *trial, *context.layout, **context.facts, measured_context, proposal_id, nullptr, nullptr);
  if (!measured || clock_index >= measured->size() || clock_index >= context.retained->value().size()) {
    return false;
  }
  const auto& before = context.retained->value().at(clock_index);
  const auto& after = measured->at(clock_index);
  if (after.violations.total() > before.violations.total() || after.native_violations > before.native_violations
      || after.endpoints.latest() > before.endpoints.latest() + kTimingEpsilonNs) {
    return false;
  }
  const auto path_count = std::min(before.clock_paths.size(), after.clock_paths.size());
  for (std::size_t path = 0U; path < path_count; ++path) {
    if (after.clock_paths[path].timing.slack_ns < before.clock_paths[path].timing.slack_ns - kTimingEpsilonNs) {
      return false;
    }
  }
  context.retained_design->swap(trial);
  *context.retained = std::move(measured);
  *context.retained_context = std::move(measured_context);
  return true;
}

auto makeRecoveryCertifier(RecoveryTrialContext trial, std::size_t clock_index, std::string instance_name) -> LeakageSwapCertifier
{
  return [trial = std::move(trial), clock_index, instance_name = std::move(instance_name)](const std::string& master) mutable -> bool {
    return tryRecoverGateMaster(trial, clock_index, instance_name, master);
  };
}

auto collectRecoveryRequests(DataManager& manager, std::unique_ptr<Design>& retained_design, std::optional<std::vector<ClockEvalState>>& retained,
                             std::optional<ClockOptContext>& facts, ScopedFastStaContext& retained_context, RecoveryTrialContext& trial)
    -> std::vector<ClockGateLeakageRecoveryRequest>
{
  std::vector<ClockGateLeakageRecoveryRequest> requests;
  std::unordered_set<std::string> seen;
  const auto& policy = manager.getClockCellPolicy();
  const auto find_current = [&](const std::string& master) -> const ClockCellCandidate* {
    const auto found = std::ranges::find_if(
        policy.discovered, [&](const auto& candidate) -> bool { return candidate.name == master && candidate.role == ClockCellRole::kClockGate; });
    return found == policy.discovered.end() ? nullptr : &*found;
  };
  if (!retained.has_value() || !facts.has_value()) {
    return requests;
  }
  const auto& retained_states = *retained;
  const auto clocks = retained_design->get_clocks();
  for (std::size_t clock_index = 0U; clock_index < clocks.size(); ++clock_index) {
    const auto* clock = clocks[clock_index];
    if (clock == nullptr) {
      continue;
    }
    const auto state = std::ranges::find_if(retained_states, [&](const auto& item) -> bool { return item.clock_name == clock->get_clock_name(); });
    const auto context = manager.getClockTimingContext(clock->get_clock_name(), clock->get_clock_net_name());
    const auto context_id = retained_context.id().value_or(context.value_or(FastStaContextId{}));
    if (state == retained_states.end() || (!retained_context.id().has_value() && !context.has_value())) {
      continue;
    }
    for (const auto& arc : clock->get_propagation_arcs()) {
      if (arc.kind != ClockPropagationKind::kClockGate || arc.inst == nullptr || !seen.insert(arc.inst->get_name()).second) {
        continue;
      }
      const auto* current = find_current(arc.inst->get_cell_master());
      ClockCellCandidate current_value;
      std::vector<ClockCellCandidate> candidates;
      if (current == nullptr) {
        current_value = {.name = arc.inst->get_cell_master(), .role = ClockCellRole::kClockGate};
      } else {
        current_value = *current;
        candidates = ClockCellPolicy::lowerLeakageCandidates(current_value, policy);
      }
      FastStaGateResizeTarget target{.clock_pin = Design::getPinFullName(arc.input_pin),
                                     .output_pin = Design::getPinFullName(arc.output_pin),
                                     .control_pins = {},
                                     .combinational_active_clock_level = std::nullopt,
                                     .combinational_active_control_level = std::nullopt,
                                     .changed_instances = {arc.inst->get_name()}};
      if (const auto controls
          = manager.getWrapper().queryIntegratedClockGateControls(arc.inst->get_cell_master(), arc.input_pin->get_name(), arc.output_pin->get_name())) {
        for (const auto& port : *controls) {
          target.control_pins.push_back(arc.inst->get_name() + "/" + port);
        }
      }
      requests.push_back({.instance_name = arc.inst->get_name(),
                          .dont_touch = arc.inst->is_dont_touch(),
                          .size_only = arc.inst->is_size_only(),
                          .placement_locked = arc.inst->get_placement_status() == PlacementStatus::kFixed
                                              || arc.inst->get_placement_status() == PlacementStatus::kCover
                                              || arc.inst->get_placement_status() == PlacementStatus::kUnknown,
                          .current = std::move(current_value),
                          .candidates = std::move(candidates),
                          .margins = queryGateMargins(manager, context_id, target),
                          .certify = {}});
      auto& request = requests.back();
      request.certify = makeRecoveryCertifier(trial, clock_index, request.instance_name);
    }
  }
  return requests;
}

}  // namespace

auto RunClockGateLeakageRecoveryProduction(DataManager& manager, std::unique_ptr<Design>& retained_design, ClockLayout& layout,
                                           std::optional<std::vector<ClockEvalState>>& retained, std::optional<ClockOptContext>& facts,
                                           ScopedFastStaContext& retained_context) -> bool
{
  if (!retained.has_value() || !facts.has_value() || retained_design == nullptr) {
    return true;
  }
  RecoveryTrialContext trial{&manager, &retained_design, &layout, &retained, &facts, &retained_context, {}};
  const auto stats = RunClockGateLeakageRecovery(collectRecoveryRequests(manager, retained_design, retained, facts, retained_context, trial));
  std::ostringstream rejection_summary;
  for (const auto& [reason, count] : stats.rejected_by_reason) {
    if (!rejection_summary.str().empty()) {
      rejection_summary << ',';
    }
    rejection_summary << reason << '=' << count;
  }
  EmitLogTable(Loc::current(), "CTS Clock Leakage Recovery", {"Property", "Value"},
               {{"total_gates", ToLogTableCell(stats.total_gates)},
                {"skipped_dont_touch", ToLogTableCell(stats.skipped_dont_touch)},
                {"attempted", ToLogTableCell(stats.attempted)},
                {"accepted", ToLogTableCell(stats.accepted)},
                {"rejected_by_reason", rejection_summary.str()},
                {"leakage_before", ToLogTableCell(stats.leakage_before)},
                {"leakage_after", ToLogTableCell(stats.leakage_after)}});
  return true;
}

auto makeClockGateLeakageRecoveryTestRequests() -> std::vector<ClockGateLeakageRecoveryRequest>
{
  const auto margins = LeakageRecoveryMargins{.setup_slack_ns = 1.0, .hold_slack_ns = 1.0, .pulse_margin_ns = 1.0, .slew_margin_ns = 1.0, .cap_margin_pf = 1.0};
  const auto current = ClockCellCandidate{.name = "test_gate_high_leakage",
                                          .family_key = "gate_family",
                                          .role = ClockCellRole::kClockGate,
                                          .metrics = {.area_um2 = 2.0, .leakage = 3.0, .characterized = true}};
  auto lower = current;
  lower.name = "test_gate_low_leakage";
  lower.metrics.leakage = 1.0;
  RecoveryTrialContext trial{};
  trial.certify_override = [](std::size_t, std::string_view, const std::string& master) -> bool { return master == "test_gate_low_leakage"; };
  std::vector<ClockGateLeakageRecoveryRequest> requests;
  const auto add_request = [&](std::string name, bool dont_touch, bool size_only, bool placement_locked) -> void {
    requests.push_back({.instance_name = std::move(name),
                        .dont_touch = dont_touch,
                        .size_only = size_only,
                        .placement_locked = placement_locked,
                        .current = current,
                        .candidates = {lower},
                        .margins = margins,
                        .certify = {}});
    requests.back().certify = makeRecoveryCertifier(trial, requests.size() - 1U, requests.back().instance_name);
  };
  add_request("mutable", false, false, false);
  add_request("size_only", false, true, false);
  add_request("dont_touch", true, false, false);
  add_request("fixed", false, false, true);
  add_request("cover", false, false, true);
  add_request("unknown", false, false, true);
  return requests;
}

}  // namespace icts::optimization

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
 * @file FastSTATiming.cc
 * @author Dawn Li (dawnli619215645@gmail.com)
 * @date 2026-05-18
 * @brief CTS fast STA timing propagation implementation.
 */

#include "FastSTATiming.hh"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <memory>
#include <optional>
#include <queue>
#include <ranges>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "FastSTAClockPropagation.hh"
#include "FastSTAClockState.hh"
#include "FastSTAClockTiming.hh"
#include "FastSTAConstraints.hh"
#include "FastSTADirtyRegion.hh"
#include "FastSTALogicAnalysis.hh"
#include "FastSTAParasitics.hh"
#include "Logger.hh"
#include "TimingConstraints.hh"
#include "liberty_model/FastSTALibertyModel.hh"
#include "utility/Utility.hh"

namespace icts {

using fast_sta::AnalyzeLogic;
using fast_sta::AnalyzeLogicRegion;
using fast_sta::FillLogicSummary;
using fast_sta::HasCompleteSinkTiming;
using fast_sta::HasTimingPropagationState;
using fast_sta::PropagateReadyQueue;
using fast_sta::PublishLogicAnalysis;
using fast_sta::ResetTiming;
using fast_sta::SeedClockSources;

namespace {

auto launchClockWaveform(const FastStaContext& context, FastStaNodeId id) -> FastStaLaunchClockWaveform
{
  FastStaLaunchClockWaveform result;
  if (id >= context.nodes.size())
    return result;
  const auto& node = context.nodes[id];
  result.active = node.domain == FastStaNodeDomain::kClock && !node.clock_inactive;
  result.scalar_valid = node.clockTiming().valid;
  for (std::size_t analysis = 0U; analysis < 2U; ++analysis)
    for (std::size_t edge = 0U; edge < 2U; ++edge) {
      const auto& state = analysis == 0U ? node.side().early_timing[edge] : node.side().late_timing[edge];
      result.states[analysis][edge] = {.valid = state.valid,
                                       .arrival_ns = state.arrival_ns,
                                       .slew_ns = state.slew_ns,
                                       .source_transition = state.launch_clock_transition,
                                       .clock_name = state.clockName()};
    }
  return result;
}

auto propagateTiming(FastStaContext& context, std::queue<FastStaNodeId>& ready_nodes, bool defer_logic_timing, bool compact_trial_timing) -> bool
{
  const auto start = std::chrono::steady_clock::now();
  const auto clock_start = start;
  const auto unsupported_gate = std::ranges::find_if(context.logicGraph().arcs, [&](const FastStaTimingArc& arc) -> bool {
    if (!arc.clock_gate_boundary) {
      return false;
    }
    const auto model = context.liberty_cell_by_master.find(context.symbol(arc.cell_master));
    return model == context.liberty_cell_by_master.end() || !model->second.clock_gate.has_value();
  });
  if (unsupported_gate != context.logicGraph().arcs.end()) {
    FastStaTimingSummary summary;
    summary.status = FastStaTimingStatus::kUnsupported;
    summary.unsupported_count = 1U;
    summary.fallback_reason = "clock_gate_control_timing_unavailable";
    summary.runtime_s = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
    context.timing_relations.clear();
    context.stored_checks.clear();
    context.timing_relation_seeds = {};
    context.timing_summary = std::move(summary);
    return false;
  }
  PropagateReadyQueue(context, ready_nodes, !HasTimingPropagationState(context));
  FastStaTimingSummary summary;
  summary.clock_propagation_runtime_s = std::chrono::duration<double>(std::chrono::steady_clock::now() - clock_start).count();
  if (defer_logic_timing || !HasTimingPropagationState(context)) {
    summary.status = FastStaTimingStatus::kComplete;
    summary.runtime_s = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
    context.timing_relations.clear();
    context.stored_checks.clear();
    context.timing_relation_seeds = {};
    context.timing_summary = std::move(summary);
    return true;
  }
  if (context.nodes.size() >= 65536U) {
    (void) Utility::releaseMemory();
  }
  auto analysis = AnalyzeLogic(context, {}, {}, compact_trial_timing, compact_trial_timing);
  FillLogicSummary(context, analysis, summary);
  if (!analysis.complete()) {
    summary.status = FastStaTimingStatus::kUnsupported;
    summary.unsupported_count = 1U;
    summary.fallback_reason = analysis.diagnostic;
    summary.runtime_s = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
    context.timing_summary = std::move(summary);
    return false;
  }
  PublishLogicAnalysis(context, std::move(analysis));
  summary.status = FastStaTimingStatus::kComplete;
  summary.runtime_s = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
  context.timing_summary = std::move(summary);
  return true;
}

}  // namespace

auto FastStaTiming::update(FastStaContext& context, bool defer_logic_timing, const FastStaContext* shared_live_graph, bool compact_trial_timing) -> bool
{
  return prepare(context, nullptr, shared_live_graph) && updatePrepared(context, defer_logic_timing, compact_trial_timing);
}

auto FastStaTiming::updateClockProjection(FastStaContext& context, const FastStaContext& complete_source, const FastStaContext* previous,
                                          const std::unordered_set<std::string>* dirty_nets, std::vector<bool>* updated_scopes) -> bool
{
  if (!prepare(context, &complete_source)) {
    return false;
  }
  if (previous != nullptr && dirty_nets != nullptr && !HasTimingPropagationState(context)
      && fast_sta::PropagateDirtyClockProjection(context, *previous, *dirty_nets, updated_scopes)) {
    context.skew = calcSkew(context);
    context.timing_valid = HasCompleteSinkTiming(context);
    context.clock_timing_valid = context.timing_valid;
    context.logic_tags_valid = context.timing_valid;
    context.timing_summary.max_skew_ns = context.skew.valid ? context.skew.skew_ns : 0.0;
    CTSLOG.info(Loc::current(), "FastSTA dirty clock projection: updated_nodes=", context.timing_summary.updated_clock_node_count,
                ", total_nodes=", context.nodes.size(), ", updated_nets=", context.timing_summary.updated_clock_net_count,
                ", total_nets=", context.nets.size());
    return context.timing_valid;
  }
  return updatePrepared(context);
}

auto FastStaTiming::prepare(FastStaContext& context, const FastStaContext* complete_source, const FastStaContext* shared_live_graph) -> bool
{
  auto failure = FastStaConstraints::prepare(context, complete_source);
  if (!failure) {
    failure = FastStaParasitics::rejectPreexistingRoutedClocks(context);
  }
  if (failure) {
    context.timing_valid = false;
    context.clock_timing_valid = false;
    context.timing_relations.clear();
    context.stored_checks.clear();
    const bool unsupported = failure->starts_with("unsupported_") || failure->starts_with("preexisting_routed_clock_net_unsupported:");
    context.timing_summary = {.status = unsupported ? FastStaTimingStatus::kUnsupported : FastStaTimingStatus::kInvalidInput, .fallback_reason = *failure};
    return false;
  }
  if (!FastStaParasitics::reduceAllNets(context, shared_live_graph)) {
    ResetTiming(context);
    context.timing_valid = false;
    context.clock_timing_valid = false;
    context.timing_summary.status = FastStaTimingStatus::kInvalidInput;
    return false;
  }
  if (!fast_sta::PrepareLogicTopology(context)) {
    context.timing_valid = false;
    context.clock_timing_valid = false;
    context.timing_summary = {.status = FastStaTimingStatus::kInvalidInput, .fallback_reason = context.logic_preparation->diagnostic};
    return false;
  }
  return true;
}

auto FastStaTiming::updatePrepared(FastStaContext& context, bool defer_logic_timing, bool compact_trial_timing) -> bool
{
  if (compact_trial_timing) {
    // A full analysis replaces the prior publication. The transaction keeps
    // its own copy for rollback, so there is no need to expand the old rows.
    context.compact_logic_timing.reset();
    context.logic_timing = {};
    context.stored_checks = {};
    context.timing_relations = {};
    context.timing_relation_seeds = {};
  } else {
    context.expandLogicTiming();
  }
  ResetTiming(context);
  SeedClockSources(context);

  std::queue<FastStaNodeId> ready_nodes;
  for (const auto source_id : context.clock_source_node_ids) {
    ready_nodes.push(source_id);
  }

  const auto unified_timing_valid = propagateTiming(context, ready_nodes, defer_logic_timing, compact_trial_timing);
  context.skew = calcSkew(context);
  context.timing_valid = HasCompleteSinkTiming(context) && unified_timing_valid;
  context.clock_timing_valid = context.timing_valid;
  context.logic_tags_valid = context.timing_valid && !defer_logic_timing;
  context.timing_summary.updated_clock_node_count
      = static_cast<std::size_t>(std::ranges::count_if(context.nodes, [](const auto& node) -> bool { return node.domain == FastStaNodeDomain::kClock; }));
  context.timing_summary.updated_clock_net_count
      = static_cast<std::size_t>(std::ranges::count_if(context.nets, [](const auto& net) -> bool { return net.domain == FastStaNetDomain::kClock; }));
  context.timing_summary.max_skew_ns = context.skew.valid ? context.skew.skew_ns : 0.0;
  return context.timing_valid;
}

auto FastStaTiming::captureLaunchClocks(const FastStaContext& context) -> FastStaLaunchClockSnapshot
{
  FastStaLaunchClockSnapshot snapshot{.reusable = context.timing_valid && context.logic_tags_valid, .case_values = context.case_values, .clocks = {}};
  if (!snapshot.reusable) {
    return snapshot;
  }
  snapshot.clocks.reserve(context.logicGraph().launches.size());
  for (const auto& launch : context.logicGraph().launches)
    snapshot.clocks.try_emplace(launch.clock_node_id, launchClockWaveform(context, launch.clock_node_id));
  return snapshot;
}

auto FastStaTiming::updateClockTopology(FastStaContext& context, const FastStaDirtyRegion& dirty_region,
                                        const FastStaLaunchClockSnapshot* previous_launch_clocks,
                                        const std::function<void(const fast_sta::LogicAnalysis&)>& before_publish, std::span<FastStaClockPathCapture> inspect,
                                        fast_sta::PendingLogicPublication* deferred, bool defer_logic_timing,
                                        const std::function<const FastStaTimingSummary*()>& reuse_logic, bool compact_trial_timing,
                                        const std::function<bool()>& reject_clock_trial, bool require_power) -> bool
{
  if (!dirty_region.valid) {
    return false;
  }
  const auto start = std::chrono::steady_clock::now();
  context.timing_valid = false;
  context.clock_timing_valid = false;
  context.power_valid = false;
  if (!fast_sta::PrepareLogicTopology(context)) {
    context.timing_summary = {.status = FastStaTimingStatus::kInvalidInput, .fallback_reason = context.logic_preparation->diagnostic};
    return false;
  }
  if (!FastStaParasitics::reduceClockNets(context, dirty_region.net_ids)) {
    context.timing_summary.status = FastStaTimingStatus::kInvalidInput;
    return false;
  }
  ResetTiming(context, dirty_region);
  SeedClockSources(context);
  std::queue<FastStaNodeId> ready;
  for (const auto source : context.clock_source_node_ids) {
    ready.push(source);
  }
  PropagateReadyQueue(context, ready, !HasTimingPropagationState(context));
  if (reject_clock_trial && reject_clock_trial()) {
    context.timing_summary.fallback_reason = "gate_trial_pulse_rejected";
    return false;
  }
  FastStaTimingSummary summary;
  summary.clock_propagation_runtime_s = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
  summary.updated_clock_node_count = dirty_region.node_ids.size();
  summary.updated_clock_net_count = dirty_region.net_ids.size();
  const auto* reused = reuse_logic ? reuse_logic() : nullptr;
  if (reused != nullptr) {
    const auto clock_s = summary.clock_propagation_runtime_s;
    const auto clock_nodes = summary.updated_clock_node_count;
    const auto clock_nets = summary.updated_clock_net_count;
    summary = *reused;
    summary.clock_propagation_runtime_s = clock_s;
    summary.updated_clock_node_count = clock_nodes;
    summary.updated_clock_net_count = clock_nets;
    summary.logic_propagation_runtime_s = 0.0;
    summary.relation_extraction_runtime_s = 0.0;
    summary.updated_logic_node_count = 0U;
    summary.visited_logic_node_count = 0U;
  } else if (!defer_logic_timing && HasTimingPropagationState(context)) {
    std::optional<std::vector<FastStaNodeId>> changed;
    if (!compact_trial_timing && previous_launch_clocks != nullptr && previous_launch_clocks->reusable
        && previous_launch_clocks->case_values == context.case_values) {
      changed.emplace();
      for (const auto& launch : context.logicGraph().launches) {
        const auto before = previous_launch_clocks->clocks.find(launch.clock_node_id);
        if (before == previous_launch_clocks->clocks.end() || before->second != launchClockWaveform(context, launch.clock_node_id))
          changed->push_back(launch.clock_node_id);
      }
      std::ranges::sort(*changed);
      changed->erase(std::ranges::unique(*changed).begin(), changed->end());
    }
    if (context.nodes.size() >= 65536U) {
      const auto memory = Utility::releaseMemory();
      CTSLOG.info(Loc::current(), "FastSTA before dependency propagation: rss_before_trim_mib=", memory.rss_before_mb,
                  ", rss_after_trim_mib=", memory.rss_after_mb);
    }
    const auto logic_started = std::chrono::steady_clock::now();
    auto analysis = compact_trial_timing ? AnalyzeLogic(context, {}, inspect, true, true, require_power)
                                         : AnalyzeLogicRegion(context, dirty_region, changed ? &*changed : nullptr, inspect, deferred != nullptr);
    if (!analysis.complete()) {
      context.timing_summary = {.status = FastStaTimingStatus::kUnsupported, .fallback_reason = analysis.diagnostic};
      return false;
    }
    const auto logic_done = std::chrono::steady_clock::now();
    const auto propagation_s = analysis.propagation_runtime_s;
    const auto extraction_s = analysis.relation_extraction_runtime_s;
    if (!inspect.empty()) {
      summary.updated_logic_node_count = analysis.updated_logic_node_count;
      summary.visited_logic_node_count = analysis.visited_logic_node_count;
    } else {
      FillLogicSummary(context, analysis, summary);
      if (deferred != nullptr) {
        *deferred = fast_sta::PrepareLogicPublication(std::move(analysis));
      } else {
        PublishLogicAnalysis(context, std::move(analysis), before_publish);
      }
    }
    CTSLOG.info(Loc::current(), "FastSTA topology analysis: clock_s=", summary.clock_propagation_runtime_s,
                ", logic_s=", std::chrono::duration<double>(logic_done - logic_started).count(), ", logic_propagation_s=", propagation_s,
                ", relation_extraction_s=", extraction_s,
                ", summary_and_publication_s=", std::chrono::duration<double>(std::chrono::steady_clock::now() - logic_done).count());
  } else if (!inspect.empty()) {
    for (auto& capture : inspect) {
      capture.limits = {};
    }
  } else if (deferred == nullptr) {
    if (before_publish) {
      before_publish(fast_sta::LogicAnalysis{});
    }
    context.timing_relations.clear();
    context.stored_checks.clear();
    context.timing_relation_seeds = {};
    context.logic_tags_valid = !defer_logic_timing;
  }
  context.skew = calcSkew(context);
  context.timing_valid = HasCompleteSinkTiming(context);
  context.clock_timing_valid = context.timing_valid;
  summary.status = context.timing_valid ? FastStaTimingStatus::kComplete : FastStaTimingStatus::kInvalidInput;
  if (!context.timing_valid) {
    std::size_t invalid_count = 0U;
    std::string invalid_sample;
    const auto valid_point
        = [](const auto& point) -> bool { return point.valid && std::isfinite(point.arrival_ns) && std::isfinite(point.slew_ns) && point.slew_ns >= 0.0; };
    for (const auto& node : context.nodes) {
      if (node.domain != FastStaNodeDomain::kClock || node.clock_inactive) {
        continue;
      }
      const auto has_sparse_local = [&](const auto& table) -> bool {
        for (std::size_t local_index = 0U; local_index < 2U; ++local_index) {
          if (!valid_point(table.at(0U).at(local_index)) && !valid_point(table.at(1U).at(local_index))) {
            return false;
          }
        }
        return true;
      };
      const bool valid = valid_point(node.clockTiming()) && has_sparse_local(node.side().clock_early_timing) && has_sparse_local(node.side().clock_late_timing);
      if (valid) {
        continue;
      }
      ++invalid_count;
      if (invalid_count > 16U) {
        continue;
      }
      if (!invalid_sample.empty()) {
        invalid_sample += " -> ";
      }
      invalid_sample += node.name() + "[kind=" + std::to_string(static_cast<int>(node.kind)) + ",clock=" + node.side().clock_name
                        + ",timing_valid=" + std::to_string(static_cast<int>(node.clockTiming().valid))
                        + ",arrival_ns=" + std::to_string(node.clockTiming().arrival_ns) + ",slew_ns=" + std::to_string(node.clockTiming().slew_ns)
                        + ",early=" + std::to_string(node.side().early_timing.size()) + ",late=" + std::to_string(node.side().late_timing.size()) + "]";
    }
    summary.fallback_reason = "clock_topology_incomplete_timing:" + std::to_string(invalid_count) + ":" + invalid_sample;
  }
  summary.max_skew_ns = context.skew.valid ? context.skew.skew_ns : 0.0;
  summary.runtime_s = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
  context.timing_summary = std::move(summary);
  return context.timing_valid;
}

}  // namespace icts

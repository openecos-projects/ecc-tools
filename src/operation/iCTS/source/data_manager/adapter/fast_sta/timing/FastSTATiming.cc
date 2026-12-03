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
#include "TimingConstraints.hh"
#include "liberty_model/FastSTALibertyModel.hh"

namespace icts {

using fast_sta::AnalyzeLogic;
using fast_sta::AnalyzeLogicRegion;
using fast_sta::FillLogicSummary;
using fast_sta::HasCompleteSinkTiming;
using fast_sta::HasTimingPropagationState;
using fast_sta::MakeLogicPreparation;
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
  result.scalar_valid = node.timing.valid;
  for (std::size_t analysis = 0U; analysis < 2U; ++analysis)
    for (std::size_t edge = 0U; edge < 2U; ++edge) {
      const auto& state = analysis == 0U ? node.early_timing[edge] : node.late_timing[edge];
      result.states[analysis][edge] = {.valid = state.valid,
                                       .arrival_ns = state.arrival_ns,
                                       .slew_ns = state.slew_ns,
                                       .source_transition = state.launch_clock_transition,
                                       .clock_name = state.clock_name};
    }
  return result;
}

auto propagateTiming(FastStaContext& context, std::queue<FastStaNodeId>& ready_nodes) -> bool
{
  const auto start = std::chrono::steady_clock::now();
  const auto clock_start = start;
  const auto unsupported_gate = std::ranges::find_if(context.timing_arcs, [&](const FastStaTimingArc& arc) -> bool {
    const auto model = context.liberty_cell_by_master.find(arc.cell_master);
    return arc.clock_gate_boundary && (model == context.liberty_cell_by_master.end() || !model->second.clock_gate.has_value());
  });
  if (unsupported_gate != context.timing_arcs.end()) {
    FastStaTimingSummary summary;
    summary.status = FastStaTimingStatus::kUnsupported;
    summary.unsupported_count = 1U;
    summary.fallback_reason = "clock_gate_control_timing_unavailable";
    summary.runtime_s = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
    context.timing_relations.clear();
    context.timing_relation_seeds = {};
    context.timing_summary = std::move(summary);
    return false;
  }
  PropagateReadyQueue(context, ready_nodes, !HasTimingPropagationState(context));
  FastStaTimingSummary summary;
  summary.clock_propagation_runtime_s = std::chrono::duration<double>(std::chrono::steady_clock::now() - clock_start).count();
  if (!HasTimingPropagationState(context)) {
    summary.status = FastStaTimingStatus::kComplete;
    summary.runtime_s = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
    context.timing_relations.clear();
    context.timing_relation_seeds = {};
    context.timing_summary = std::move(summary);
    return true;
  }
  auto analysis = AnalyzeLogic(context, {});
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

auto FastStaTiming::update(FastStaContext& context) -> bool
{
  return prepare(context) && updatePrepared(context);
}

auto FastStaTiming::updateClockProjection(FastStaContext& context, const FastStaContext& complete_source) -> bool
{
  return prepare(context, &complete_source) && updatePrepared(context);
}

auto FastStaTiming::prepare(FastStaContext& context, const FastStaContext* complete_source) -> bool
{
  auto failure = FastStaConstraints::prepare(context, complete_source);
  if (!failure) {
    failure = FastStaParasitics::rejectPreexistingRoutedClocks(context);
  }
  if (failure) {
    context.timing_valid = false;
    context.clock_timing_valid = false;
    context.timing_relations.clear();
    const bool unsupported = failure->starts_with("unsupported_") || failure->starts_with("preexisting_routed_clock_net_unsupported:");
    context.timing_summary = {.status = unsupported ? FastStaTimingStatus::kUnsupported : FastStaTimingStatus::kInvalidInput, .fallback_reason = *failure};
    return false;
  }
  FastStaParasitics::updateNetLoads(context);
  for (FastStaNetId net_id = 0U; net_id < context.nets.size(); ++net_id) {
    if (!FastStaParasitics::reduceToPiElmore(context, net_id)) {
      ResetTiming(context);
      context.timing_valid = false;
      context.clock_timing_valid = false;
      context.timing_summary.status = FastStaTimingStatus::kInvalidInput;
      return false;
    }
  }
  context.logic_preparation = MakeLogicPreparation(context);
  if (!context.logic_preparation->diagnostic.empty()) {
    context.timing_valid = false;
    context.clock_timing_valid = false;
    context.timing_summary = {.status = FastStaTimingStatus::kInvalidInput, .fallback_reason = context.logic_preparation->diagnostic};
    return false;
  }
  return true;
}

auto FastStaTiming::updatePrepared(FastStaContext& context) -> bool
{
  ResetTiming(context);
  SeedClockSources(context);

  std::queue<FastStaNodeId> ready_nodes;
  for (const auto source_id : context.clock_source_node_ids) {
    ready_nodes.push(source_id);
  }

  const auto unified_timing_valid = propagateTiming(context, ready_nodes);
  context.skew = calcSkew(context);
  context.timing_valid = HasCompleteSinkTiming(context) && unified_timing_valid;
  context.clock_timing_valid = context.timing_valid;
  context.logic_tags_valid = context.timing_valid;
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
  for (const auto& launch : context.timing_launches)
    snapshot.clocks.try_emplace(launch.clock_node_id, launchClockWaveform(context, launch.clock_node_id));
  return snapshot;
}

auto FastStaTiming::updateClockTopology(FastStaContext& context, const FastStaDirtyRegion& dirty_region,
                                        const FastStaLaunchClockSnapshot* previous_launch_clocks,
                                        const std::function<void(const std::vector<bool>&)>& before_logic) -> bool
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
  FastStaParasitics::updateNetLoads(context, dirty_region.net_ids);
  for (const auto id : dirty_region.net_ids) {
    if (!FastStaParasitics::reduceToPiElmore(context, id)) {
      context.timing_summary.status = FastStaTimingStatus::kInvalidInput;
      return false;
    }
  }
  ResetTiming(context, dirty_region);
  SeedClockSources(context);
  std::queue<FastStaNodeId> ready;
  for (const auto source : context.clock_source_node_ids) {
    ready.push(source);
  }
  PropagateReadyQueue(context, ready, !HasTimingPropagationState(context));
  FastStaTimingSummary summary;
  summary.clock_propagation_runtime_s = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
  summary.updated_clock_node_count = dirty_region.node_ids.size();
  summary.updated_clock_net_count = dirty_region.net_ids.size();
  if (HasTimingPropagationState(context)) {
    std::optional<std::vector<FastStaNodeId>> changed;
    if (previous_launch_clocks != nullptr && previous_launch_clocks->reusable && previous_launch_clocks->case_values == context.case_values) {
      changed.emplace();
      for (const auto& launch : context.timing_launches) {
        const auto before = previous_launch_clocks->clocks.find(launch.clock_node_id);
        if (before == previous_launch_clocks->clocks.end() || before->second != launchClockWaveform(context, launch.clock_node_id))
          changed->push_back(launch.clock_node_id);
      }
      std::ranges::sort(*changed);
      changed->erase(std::ranges::unique(*changed).begin(), changed->end());
    }
    auto analysis = AnalyzeLogicRegion(context, dirty_region, changed ? &*changed : nullptr, before_logic);
    if (!analysis.complete()) {
      context.timing_summary = {.status = FastStaTimingStatus::kUnsupported, .fallback_reason = analysis.diagnostic};
      return false;
    }
    FillLogicSummary(context, analysis, summary);
    PublishLogicAnalysis(context, std::move(analysis));
  } else {
    context.timing_relations.clear();
    context.timing_relation_seeds = {};
    context.logic_tags_valid = true;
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
      const bool valid = valid_point(node.timing) && has_sparse_local(node.clock_early_timing) && has_sparse_local(node.clock_late_timing);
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
      invalid_sample += node.name + "[kind=" + std::to_string(static_cast<int>(node.kind)) + ",clock=" + node.clock_name
                        + ",timing_valid=" + std::to_string(static_cast<int>(node.timing.valid)) + ",arrival_ns=" + std::to_string(node.timing.arrival_ns)
                        + ",slew_ns=" + std::to_string(node.timing.slew_ns) + ",early=" + std::to_string(node.early_timing.size())
                        + ",late=" + std::to_string(node.late_timing.size()) + "]";
    }
    summary.fallback_reason = "clock_topology_incomplete_timing:" + std::to_string(invalid_count) + ":" + invalid_sample;
  }
  summary.max_skew_ns = context.skew.valid ? context.skew.skew_ns : 0.0;
  summary.runtime_s = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
  context.timing_summary = std::move(summary);
  return context.timing_valid;
}

}  // namespace icts

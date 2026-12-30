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
 * @file FastSTALogicAnalysis.cc
 * @author Dawn Li (dawnli619215645@gmail.com)
 * @date 2026-09-13
 * @brief Build logic traversal and publish signed timing relations and summaries.
 */

#include <omp.h>

#include <algorithm>
#include <atomic>
#include <boost/unordered/unordered_flat_map.hpp>
#include <chrono>
#include <cmath>
#include <compare>
#include <cstddef>
#include <exception>
#include <functional>
#include <initializer_list>
#include <iomanip>
#include <iterator>
#include <limits>
#include <memory>
#include <numeric>
#include <optional>
#include <queue>
#include <set>
#include <string>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "FastSTAClockNetParasitic.hh"
#include "FastSTAClockState.hh"
#include "FastSTAClockTiming.hh"
#include "FastSTAConstraints.hh"
#include "FastSTADirtyRegion.hh"
#include "FastSTAEvents.hh"
#include "FastSTALiberty.hh"
#include "FastSTALogicAnalysis.hh"
#include "FastSTATiming.hh"
#include "FastSTATimingLookup.hh"
#include "Logger.hh"
#include "TimingConstraints.hh"
#include "io/Wrapper.hh"
#include "timing/FastSTAElectrical.hh"
#include "utility/Utility.hh"

namespace icts::fast_sta {
namespace {
constexpr double kP95Quantile = 0.95;
}

auto AffectedLogicNodes(const FastStaContext& context, const FastStaDirtyRegion& dirty_region, const FastStaLogicAdjacency<LogicEdge>& outgoing,
                        const std::vector<FastStaNodeId>* changed_launch_clocks) -> std::vector<bool>
{
  std::vector<bool> dirty_clock_nodes(context.nodes.size(), false);
  for (const auto node_id : changed_launch_clocks == nullptr ? dirty_region.node_ids : *changed_launch_clocks) {
    if (node_id < context.nodes.size()) {
      dirty_clock_nodes.at(node_id) = true;
    }
  }
  std::vector<bool> affected_nodes(context.nodes.size(), false);
  std::queue<FastStaNodeId> ready;
  const auto enqueue = [&](FastStaNodeId node_id) -> void {
    if (node_id < affected_nodes.size() && !affected_nodes.at(node_id)) {
      affected_nodes.at(node_id) = true;
      ready.push(node_id);
    }
  };
  // Clock pins can directly drive data paths and gating checks. They need not
  // have a sequential launch row to be a dependency of logic propagation.
  for (const auto node_id : dirty_region.node_ids) {
    enqueue(node_id);
  }
  for (const auto& launch : context.logicGraph().launches) {
    if (launch.clock_node_id < dirty_clock_nodes.size() && dirty_clock_nodes.at(launch.clock_node_id)) {
      enqueue(launch.output_node_id);
    }
  }
  while (!ready.empty()) {
    const auto node_id = ready.front();
    ready.pop();
    if (node_id < outgoing.size()) {
      for (const auto& edge : outgoing.at(node_id)) {
        enqueue(edge.to_node_id);
      }
    }
  }
  return affected_nodes;
}

auto AnalyzeLogicRegion(const FastStaContext& context, const FastStaDirtyRegion& dirty_region, const std::vector<FastStaNodeId>* changed_launch_clocks,
                        std::span<FastStaClockPathCapture> path_limits, bool compact_checks) -> LogicAnalysis
{
  if (!path_limits.empty() || (changed_launch_clocks == nullptr && !context.logic_tags_valid)
      || (context.has_reconvergent_crpr_winners && FastStaEvents::hasClockCrprDivergence(context))) {
    return AnalyzeLogic(context, {}, path_limits, compact_checks);
  }
  const auto propagation_start = std::chrono::steady_clock::now();
  LogicAnalysis result;
  const auto prepared = context.logic_preparation != nullptr ? context.logic_preparation : MakeLogicPreparation(context);
  result.diagnostic = prepared->diagnostic;
  if (!result.complete()) {
    return result;
  }
  const auto& traversal = prepared->traversal;
  const auto affected_nodes = AffectedLogicNodes(context, dirty_region, prepared->outgoing, changed_launch_clocks);

  LogicAnalysis slew_analysis;
  slew_analysis.initialize(context, false, &affected_nodes, true, !path_limits.empty(), {}, &traversal);
  SeedLogicRootSlew(context, traversal, slew_analysis);
  std::optional<LogicResponseCache> response_cache(std::in_place, context);
  LogicSlewSnapshot slew_snapshot;
  if (!SeedLogicTiming(context, {}, slew_analysis, &*response_cache)
      || !PropagateLogicTiming(context, traversal, slew_analysis, &*response_cache, nullptr, &slew_snapshot)) {
    return slew_analysis;
  }
  const auto slew_visits = slew_analysis.visited_logic_node_count;
  response_cache->releaseSlewSamples();
  decltype(response_cache->local_drivers){}.swap(response_cache->local_drivers);
  slew_snapshot.retainIndex(slew_analysis);
  slew_analysis = {};
  trimLogicScratch(context, "electrical_to_arrival");
  const bool compact = compact_checks && context.logic_timing.early.empty() && !context.compact_logic_timing;
  result.initialize(context, !context.constraints.clocks.empty(), &affected_nodes, false, !path_limits.empty(),
                    compact ? std::span<const unsigned char>{} : std::span<const unsigned char>(response_cache->complete_nets), &traversal, compact);
  if (!SeedLogicTiming(context, {}, result, &*response_cache) || !PropagateLogicTiming(context, traversal, result, &*response_cache, &slew_snapshot)) {
    return result;
  }
  slew_snapshot = {};
  response_cache.reset();
  if (result.path_timing) {
    decltype(result.path_timing->launch_heads){}.swap(result.path_timing->launch_heads);
  }
  trimLogicScratch(context, "arrival_to_checks");
  result.visited_logic_node_count += slew_visits;
  result.propagation_runtime_s = std::chrono::duration<double>(std::chrono::steady_clock::now() - propagation_start).count();
  const auto relation_start = std::chrono::steady_clock::now();
  if (!ExtractLogicRelations(context, {}, result, path_limits, compact_checks)) {
    return result;
  }
  result.relation_extraction_runtime_s = std::chrono::duration<double>(std::chrono::steady_clock::now() - relation_start).count();
  if (compact_checks) {
    trimLogicScratch(context, "checks_to_publication");
  }
  return result;
}

namespace {

auto buildSeedSet(const auto& relations) -> FastStaTimingSeedSet
{
  FastStaTimingSeedSet seeds;
  std::array<boost::unordered_flat_map<FastStaNodeId, std::size_t>, 2U> limiting;
  for (std::size_t index = 0U; index < relations.size(); ++index) {
    const auto& relation = relations.at(index);
    if (relation.slack_ns < 0.0) {
      seeds.relation_indexes.push_back(index);
    }
    auto& by_node = limiting[relation.check == FastStaTimingCheckKind::kSetup ? 0U : 1U];
    const auto iter = by_node.find(relation.capture_node_id);
    if (iter == by_node.end()) {
      by_node[relation.capture_node_id] = index;
      continue;
    }
    const auto& current = relations.at(iter->second);
    bool prefer = relation.slack_ns < current.slack_ns;
    if constexpr (requires { relation.relation_id; }) {
      prefer |= relation.slack_ns == current.slack_ns && relation.relation_id < current.relation_id;
    }
    // Stored checks are already ordered by relation identity.
    if (prefer) {
      iter->second = index;
    }
  }
  for (const auto& by_node : limiting) {
    for (const auto& [node, index] : by_node) {
      seeds.relation_indexes.push_back(index);
    }
  }
  std::ranges::sort(seeds.relation_indexes);
  seeds.relation_indexes.erase(std::ranges::unique(seeds.relation_indexes).begin(), seeds.relation_indexes.end());
  return seeds;
}

}  // namespace

const auto fillLogicSummaryImpl = [](const FastStaContext& context, const LogicAnalysis& analysis, FastStaTimingSummary& summary) -> void {
  summary.skipped_launch_arc_count = analysis.skipped_launch_arc_count;
  summary.conditional_fallback_arc_count = analysis.conditional_fallback_arc_count;
  summary.conditional_extrema_bundle_count = analysis.conditional_extrema_bundle_count;
  summary.logic_propagation_runtime_s = analysis.propagation_runtime_s;
  summary.relation_extraction_runtime_s = analysis.relation_extraction_runtime_s;
  summary.updated_logic_node_count = analysis.updated_logic_node_count;
  summary.visited_logic_node_count = analysis.visited_logic_node_count;
  summary.relation_count = analysis.relations.size() + analysis.stored_checks.size();
  summary.launch_count = context.logicGraph().launches.size();
  summary.endpoint_count = 0U;
  {
    std::vector<bool> endpoints(context.nodes.size());
    auto setup_wns = std::numeric_limits<double>::infinity();
    auto hold_wns = std::numeric_limits<double>::infinity();
    std::unordered_map<std::string, double> setup_by_endpoint;
    std::unordered_map<std::string, double> hold_by_endpoint;
    const auto summarize = [&](const auto& relation) {
      if (!endpoints.at(relation.capture_node_id)) {
        endpoints[relation.capture_node_id] = true;
        ++summary.endpoint_count;
      }
      auto& endpoint_slacks = relation.check == FastStaTimingCheckKind::kSetup ? setup_by_endpoint : hold_by_endpoint;
      const auto* endpoint_kind = relation.output_delay ? "|output" : "|cell";
      if (relation.clock_gating) {
        endpoint_kind = "|gating";
      }
      std::string endpoint_key = std::to_string(relation.capture_node_id) + "|";
      if constexpr (std::is_same_v<std::remove_cvref_t<decltype(relation)>, FastStaStoredCheck>) {
        endpoint_key.append(relation.captureClock(context));
      } else {
        endpoint_key.append(relation.capture_clock_name);
      }
      endpoint_key.append(endpoint_kind);
      const auto [iter, inserted] = endpoint_slacks.emplace(endpoint_key, relation.slack_ns);
      if (!inserted) {
        iter->second = std::min(iter->second, relation.slack_ns);
      }
      if (relation.check == FastStaTimingCheckKind::kSetup) {
        ++summary.setup_relation_count;
        setup_wns = std::min(setup_wns, relation.slack_ns);
      } else {
        ++summary.hold_relation_count;
        hold_wns = std::min(hold_wns, relation.slack_ns);
      }
    };
    std::ranges::for_each(analysis.relations, summarize);
    std::ranges::for_each(analysis.stored_checks, summarize);
    for (const auto& [endpoint, slack] : setup_by_endpoint) {
      (void) endpoint;
      summary.setup_tns_ns += std::min(0.0, slack);
      summary.setup_violation_count += slack < 0.0 ? 1U : 0U;
    }
    for (const auto& [endpoint, slack] : hold_by_endpoint) {
      (void) endpoint;
      summary.hold_tns_ns += std::min(0.0, slack);
      summary.hold_violation_count += slack < 0.0 ? 1U : 0U;
    }
    summary.setup_min_slack_ns = std::isfinite(setup_wns) ? std::optional{setup_wns} : std::nullopt;
    summary.hold_min_slack_ns = std::isfinite(hold_wns) ? std::optional{hold_wns} : std::nullopt;
    summary.setup_wns_ns = std::isfinite(setup_wns) ? setup_wns : 0.0;
    summary.hold_wns_ns = std::isfinite(hold_wns) ? hold_wns : 0.0;
  }
  const bool clock_scoped_slew = context.electrical_limits && context.electrical_limits->clockScoped(SdcElectricalRule::kTransition, false);
  const bool clock_scoped_cap = context.electrical_limits && context.electrical_limits->clockScoped(SdcElectricalRule::kCapacitance, false);
  const bool share_slew = context.electrical_limits && !clock_scoped_slew && !context.electrical_limits->hasNamedPinLimits(false);
  struct PinSlewLimits
  {
    double max_slew_ns = 0.0;
    std::array<std::optional<ResolvedElectricalLimit>, 2U> edges;
  };
  struct ElectricalSummary
  {
    FastStaTimingSummary values;
    std::exception_ptr error;
  };
  const auto workers = static_cast<int>(context.worker_count);
  std::vector<ElectricalSummary> electrical(workers);
  std::exception_ptr worker_exception;
  const bool run_parallel = !omp_in_parallel() && workers > 1 && context.live_pins;
#pragma omp parallel num_threads(workers) if (run_parallel)
  {
    auto& part = electrical[omp_get_thread_num()];
    auto& local = part.values;
    std::unordered_map<const FastStaPinModel*, PinSlewLimits> slew_by_model;
    LibertyElectricalLookup lookup;
    const auto summarize_node = [&](FastStaNodeId node_id) {
      const auto& node = context.nodes.at(node_id);
      if (node.domain != FastStaNodeDomain::kLogic) {
        return;
      }
      ++local.node_count;
      PinSlewLimits* shared = nullptr;
      if (share_slew && !node.top_level && node.source_model != nullptr && !node.hasSide()) {
        auto [entry, inserted] = slew_by_model.try_emplace(node.source_model, PinSlewLimits{.max_slew_ns = node.maxSlewNs(), .edges = {}});
        if (inserted || entry->second.max_slew_ns == node.maxSlewNs()) {
          shared = &entry->second;
        }
      }
      for (const auto transition : {FastStaTransition::kRise, FastStaTransition::kFall}) {
        const auto index = TransitionIndex(transition);
        local.max_slew_ns = std::max({local.max_slew_ns, analysis.point(node_id, true, index).slew_ns, analysis.point(node_id, false, index).slew_ns});
        bool violated = false;
        std::optional<ResolvedElectricalLimit> local_limit;
        auto& common_limit = shared == nullptr ? local_limit : shared->edges[index];
        for (const bool early : {true, false}) {
          FastStaTimingPoint scratch;
          for (const auto& point : TimingSources(analysis, node_id, index, early, scratch)) {
            if (point.valid) {
              if (clock_scoped_slew || !common_limit) {
                common_limit = ResolvePinSlewLimit(context, node, point.clockName(), false, index, &lookup);
              }
              violated |= common_limit->value && point.slew_ns > *common_limit->value;
            }
          }
        }
        local.slew_violation_count += static_cast<std::size_t>(violated);
      }
    };
    const auto summarize_net = [&](const FastStaNet& net) {
      if (net.domain != FastStaNetDomain::kLogic) {
        return;
      }
      ++local.net_count;
      if (const auto& compact = net.reducedSignal()) {
        local.logic_rc_node_count += compact->node_count;
        local.logic_rc_edge_count += compact->edge_count;
        local.logic_pin_cap_count += compact->pin_cap_count;
      } else {
        local.logic_rc_node_count += net.parasitic().rc_nodes.size();
        local.logic_rc_edge_count += net.parasitic().rc_edges.size();
        for (const auto& rc_node : net.parasitic().rc_nodes) {
          local.logic_pin_cap_count += rc_node.pin_cap_pf > 0.0 ? rc_node.details().terminals.size() : 0U;
        }
      }
      const auto cap_pf = LogicNetLoad(context, net);
      local.max_cap_pf = std::max(local.max_cap_pf, cap_pf);
      local.max_fanout = std::max(local.max_fanout, static_cast<double>(context.netLoads(net).size()));
      bool violated = false;
      for (std::size_t edge = 0U; edge < 2U; ++edge) {
        if (!clock_scoped_cap) {
          const auto& early = net.driverPi(0U, edge);
          const auto& late = net.driverPi(1U, edge);
          const auto limit = ResolveNetCapLimit(context, net, {}, false, edge, &lookup).net.value;
          violated |= limit && std::max(early.near_cap_pf + early.far_cap_pf, late.near_cap_pf + late.far_cap_pf) > *limit;
          continue;
        }
        for (const bool early : {true, false}) {
          const auto& pi = net.driverPi(early ? 0U : 1U, edge);
          const double edge_cap = pi.near_cap_pf + pi.far_cap_pf;
          const auto compare = [&](std::string_view clock_name) -> void {
            const auto limit = ResolveNetCapLimit(context, net, clock_name, false, edge, &lookup).net.value;
            violated |= limit && edge_cap > *limit;
          };
          FastStaTimingPoint scratch;
          const auto points = TimingSources(analysis, net.driver_node_id, edge, early, scratch);
          if (points.empty()) {
            compare({});
          } else {
            for (const auto& point : points) {
              compare(point.clockName());
            }
          }
        }
      }
      local.cap_violation_count += static_cast<std::size_t>(violated);
      local.fanout_violation_count += net.maxFanout() > 0.0 && static_cast<double>(context.netLoads(net).size()) > net.maxFanout() ? 1U : 0U;
    };
#pragma omp for schedule(static)
    for (std::ptrdiff_t id = 0; id < std::ssize(context.nodes); ++id) {
      try {
        summarize_node(id);
      } catch (...) {
        if (!part.error) {
          part.error = std::current_exception();
        }
        worker_exception = part.error;
      }
    }
#pragma omp for schedule(static)
    for (std::ptrdiff_t id = 0; id < std::ssize(context.nets); ++id) {
      try {
        summarize_net(context.nets[id]);
      } catch (...) {
        if (!part.error) {
          part.error = std::current_exception();
        }
        worker_exception = part.error;
      }
    }
  }
  if (worker_exception) {
    std::rethrow_exception(worker_exception);
  }
  for (const auto& part : electrical) {
    if (part.error) {
      std::rethrow_exception(part.error);
    }
    const auto& local = part.values;
    summary.node_count += local.node_count;
    summary.net_count += local.net_count;
    summary.logic_rc_node_count += local.logic_rc_node_count;
    summary.logic_rc_edge_count += local.logic_rc_edge_count;
    summary.logic_pin_cap_count += local.logic_pin_cap_count;
    summary.max_slew_ns = std::max(summary.max_slew_ns, local.max_slew_ns);
    summary.max_cap_pf = std::max(summary.max_cap_pf, local.max_cap_pf);
    summary.max_fanout = std::max(summary.max_fanout, local.max_fanout);
    summary.slew_violation_count += local.slew_violation_count;
    summary.cap_violation_count += local.cap_violation_count;
    summary.fanout_violation_count += local.fanout_violation_count;
  }
  struct Projection
  {
    double lower_ns = -std::numeric_limits<double>::infinity();
    double upper_ns = std::numeric_limits<double>::infinity();
  };
  std::unordered_map<FastStaNodeId, Projection> projections;
  const auto project = [&](const auto& relation) {
    if (relation.output_delay) {
      return;  // An external clock event has no adjustable capture pin.
    }
    auto& projection = projections[relation.capture_clock_node_id];
    if (relation.check == FastStaTimingCheckKind::kSetup) {
      projection.lower_ns = std::max(projection.lower_ns, -relation.slack_ns);
    } else {
      projection.upper_ns = std::min(projection.upper_ns, relation.slack_ns);
    }
  };
  std::ranges::for_each(analysis.relations, project);
  std::ranges::for_each(analysis.stored_checks, project);
  std::vector<double> widths;
  for (const auto& [node_id, projection] : projections) {
    (void) node_id;
    if (projection.lower_ns > projection.upper_ns) {
      ++summary.window_conflict_count;
    } else if (std::isfinite(projection.lower_ns) && std::isfinite(projection.upper_ns)) {
      widths.push_back(projection.upper_ns - projection.lower_ns);
    }
  }
  if (!widths.empty()) {
    std::ranges::sort(widths);
    summary.window_width_min_ns = widths.front();
    summary.window_width_median_ns = widths.at((widths.size() - 1U) / 2U);
    summary.window_width_p95_ns = widths.at(static_cast<std::size_t>(std::floor(kP95Quantile * static_cast<double>(widths.size() - 1U))));
    summary.window_width_max_ns = widths.back();
  }
};

auto FillLogicSummary(const FastStaContext& context, const LogicAnalysis& analysis, FastStaTimingSummary& summary) -> void
{
  fillLogicSummaryImpl(context, analysis, summary);
}

auto PrepareLogicPublication(LogicAnalysis analysis) -> PendingLogicPublication
{
  auto seeds = analysis.stored_checks.empty() ? buildSeedSet(analysis.relations) : buildSeedSet(analysis.stored_checks);
  std::shared_ptr<LogicAnalysis> destination;
  if (analysis.compact_publication) {
    destination = std::make_shared<LogicAnalysis>();
  }
  return {.analysis = std::move(analysis), .seeds = std::move(seeds), .compact_destination = std::move(destination)};
}

auto PublishLogicAnalysis(FastStaContext& context, LogicAnalysis analysis, const std::function<void(const LogicAnalysis&)>& before_publish) -> void
{
  auto publication = PrepareLogicPublication(std::move(analysis));
  if (before_publish) {
    before_publish(publication.analysis);
  }
  std::move(publication).apply(context);
}

auto publishLogicRows(FastStaContext& context, LogicAnalysis& analysis, bool compact, bool dense) -> void
{
  const auto workers = static_cast<int>(context.worker_count);
  std::vector<std::vector<std::pair<FastStaNodeId, FastStaNodeLogicTags>>> tag_batches(analysis.tagged ? static_cast<std::size_t>(std::max(workers, 1)) : 0U);
  std::exception_ptr worker_exception;
  const auto publish_node = [&](FastStaNodeId node_id) -> void {
    auto& node = context.nodes[node_id];
    if (node.domain != FastStaNodeDomain::kLogic || !analysis.includes(node_id)) {
      return;
    }
    if (!dense && !compact) {
      context.logic_timing.early[node_id] = std::move(analysis.mutableStates(node_id, true));
      context.logic_timing.late[node_id] = std::move(analysis.mutableStates(node_id, false));
      for (auto& pt : context.logic_timing.early[node_id]) {
        pt.window = 0U;
      }
      for (auto& pt : context.logic_timing.late[node_id]) {
        pt.window = 0U;
      }
    }
    if (analysis.tagged) {
      FastStaNodeLogicTags tags{analysis.takeTagStates(node_id, true), analysis.takeTagStates(node_id, false)};
      if (tags.early.hasValue() || tags.late.hasValue()) {
        for (std::size_t e = 0U; e < 2U; ++e) {
          for (auto& pt : tags.early.at(e)) {
            pt.window = 0U;
          }
          for (auto& pt : tags.late.at(e)) {
            pt.window = 0U;
          }
        }
        tag_batches.at(static_cast<std::size_t>(omp_get_thread_num())).emplace_back(node_id, std::move(tags));
      }
    }
  };
#pragma omp parallel num_threads(workers) if (!omp_in_parallel() && workers > 1 && context.nodes.size() > 1024U)
  {
    try {
#pragma omp for schedule(static)
      for (FastStaNodeId node_id = 0U; node_id < context.nodes.size(); ++node_id) {
        publish_node(node_id);
      }
    } catch (...) {
#pragma omp critical(icts_logic_publication_failure)
      {
        if (!worker_exception) {
          worker_exception = std::current_exception();
        }
      }
    }
  }
  if (worker_exception) {
    std::rethrow_exception(worker_exception);
  }
  std::erase_if(context.logic_tags_by_node, [&](const auto& entry) {
    return entry.first >= context.nodes.size() || (context.nodes[entry.first].domain == FastStaNodeDomain::kLogic && analysis.includes(entry.first));
  });
  for (auto& batch : tag_batches) {
    for (auto& [node_id, tags] : batch) {
      context.setLogicTags(node_id, true, std::move(tags.early));
      context.setLogicTags(node_id, false, std::move(tags.late));
    }
  }
}

void PendingLogicPublication::apply(FastStaContext& context) &&
{
  const bool clear_windows = analysis.track_launch_merges;
  analysis.launch_merges.reset();
  if (analysis.baseline != nullptr) {
    const bool compact = analysis.compact_publication;
    const bool dense = analysis.dense_publication;
    if (compact) {
      context.logic_timing = {};
    } else if (dense) {
      context.logic_timing = std::move(static_cast<LogicTimingBuffers&>(analysis));
      if (clear_windows) {
        for (auto& edges : context.logic_timing.early) {
          for (auto& pt : edges) {
            pt.window = 0U;
          }
        }
        for (auto& edges : context.logic_timing.late) {
          for (auto& pt : edges) {
            pt.window = 0U;
          }
        }
      }
    } else if (context.logic_timing.early.size() < context.nodes.size()) {
      context.logic_timing.resize(context.nodes.size());
    }
    publishLogicRows(context, analysis, compact, dense);
  }
  context.logic_tags_valid = true;
  context.has_reconvergent_crpr_winners = analysis.has_reconvergent_crpr_winners;
  context.timing_relations = std::move(analysis.relations);
  context.stored_checks = std::move(analysis.stored_checks);
  context.timing_relation_seeds = std::move(seeds);
  if (analysis.compact_publication) {
    if (clear_windows && analysis.path_timing) {
      for (std::size_t b = 0U; b < analysis.path_timing->points.blockCount(); ++b) {
        if (analysis.path_timing->points.hasBlock(b)) {
          for (auto& row : analysis.path_timing->points.block(b)) {
            row.windows.fill(0U);
          }
        }
      }
      for (std::size_t b = 0U; b < analysis.path_timing->waveforms.blockCount(); ++b) {
        if (analysis.path_timing->waveforms.hasBlock(b)) {
          for (auto& row : analysis.path_timing->waveforms.block(b)) {
            for (auto& edges : row) {
              for (auto& pt : edges) {
                pt.window = 0U;
              }
            }
          }
        }
      }
    }
    analysis.baseline = nullptr;
    analysis.tagged_early = {};
    analysis.tagged_late = {};
    *compact_destination = std::move(analysis);
    context.compact_logic_timing = std::move(compact_destination);
  } else if (analysis.baseline != nullptr) {
    context.compact_logic_timing.reset();
  }
}

}  // namespace icts::fast_sta

namespace icts {

auto FastStaContext::nodeTiming(FastStaNodeId id, bool early) const -> FastStaTimingEdges
{
  const auto& node = nodes.at(id);
  if (node.domain == FastStaNodeDomain::kLogic) {
    if (compact_logic_timing) {
      if (id < compact_logic_timing->node_count && compact_logic_timing->includes(id)) {
        return {compact_logic_timing->point(id, early, 0U), compact_logic_timing->point(id, early, 1U)};
      }
    } else if (const auto* states = logic_timing.find(id, early)) {
      return *states;
    }
  }
  return early ? node.side().early_timing.values() : node.side().late_timing.values();
}

auto FastStaContext::logicTimingSources(FastStaNodeId id, bool early, std::size_t edge, FastStaTimingPoint& scratch) const
    -> std::span<const FastStaTimingPoint>
{
  const auto& tags = logicTags(id, early).at(edge);
  if (!tags.empty()) {
    return tags;
  }
  scratch = nodeTiming(id, early)[edge];
  return {&scratch, scratch.valid ? 1U : 0U};
}

void FastStaContext::expandLogicTiming()
{
  if (!compact_logic_timing) {
    return;
  }
  logic_timing.resize(nodes.size());
  for (FastStaNodeId id = 0U; id < nodes.size(); ++id) {
    if (nodes[id].domain == FastStaNodeDomain::kLogic) {
      logic_timing.early[id] = nodeTiming(id, true);
      logic_timing.late[id] = nodeTiming(id, false);
    }
  }
  compact_logic_timing.reset();
}

}  // namespace icts

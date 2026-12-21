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

#include "FastSTALogicAnalysis.hh"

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
#include "FastSTATiming.hh"
#include "FastSTATimingLookup.hh"
#include "Logger.hh"
#include "TimingConstraints.hh"
#include "io/Wrapper.hh"
#include "timing/FastSTAElectrical.hh"
#include "utility/Utility.hh"

namespace icts {
namespace fast_sta {

namespace {

// Combinational loops cannot be ordered for timing propagation. A loop in the
// netlist (for example a gate whose output feeds its own input) is a design
// defect, but it must not abort timing for the whole clock: the standard
// treatment is to find the back edge that closes each loop, disable it, and
// propagate on the remaining acyclic graph.
//
// Back edges are found with a depth-first search over the logic nodes, marking
// nodes gray while they sit on the current search path and black once their
// subtree is finished. An edge reaching a gray node closes a loop. Removal is
// deliberately confined to those edges: the graph is only relaxed as far as
// needed to become orderable, so an acyclic design is never affected.
auto CollectLoopClosingEdges(const FastStaContext& context, const FastStaLogicAdjacency<LogicEdge>& outgoing,
                             std::set<std::pair<FastStaNodeId, std::size_t>>& disabled_edges) -> void
{
  enum class VisitState : unsigned char
  {
    kUnvisited,
    kOnPath,
    kFinished
  };
  std::vector<VisitState> state(context.nodes.size(), VisitState::kUnvisited);
  // Explicit stack keeps deeply chained logic graphs off the call stack.
  std::vector<std::pair<FastStaNodeId, std::size_t>> pending;
  const auto is_logic = [&](FastStaNodeId node_id) -> bool { return context.nodes.at(node_id).domain == FastStaNodeDomain::kLogic; };
  for (FastStaNodeId root_id = 0U; root_id < context.nodes.size(); ++root_id) {
    if (!is_logic(root_id) || state.at(root_id) != VisitState::kUnvisited) {
      continue;
    }
    state.at(root_id) = VisitState::kOnPath;
    pending.emplace_back(root_id, 0U);
    while (!pending.empty()) {
      auto& entry = pending.back();
      const auto node_id = entry.first;
      const auto& edges = outgoing.at(node_id);
      if (entry.second >= edges.size()) {
        state.at(node_id) = VisitState::kFinished;
        pending.pop_back();
        continue;
      }
      const auto edge_index = entry.second++;
      const auto to_node_id = edges[edge_index].to_node_id;
      if (to_node_id >= context.nodes.size()) {
        continue;
      }
      switch (state.at(to_node_id)) {
        case VisitState::kOnPath:
          disabled_edges.emplace(node_id, edge_index);
          break;
        case VisitState::kFinished:
          break;
        case VisitState::kUnvisited:
          state.at(to_node_id) = VisitState::kOnPath;
          pending.emplace_back(to_node_id, 0U);
          break;
      }
    }
  }
}

template <typename Visitor>
auto VisitLogicEdges(const FastStaContext& context, const Visitor& visit, std::string& diagnostic, std::size_t begin = 0U,
                     std::size_t end = std::numeric_limits<std::size_t>::max()) -> bool
{
  const auto arc_count = context.logicGraph().arcs.size();
  for (std::size_t index = begin; index < std::min(end, arc_count); ++index) {
    const auto& arc = context.logicGraph().arcs.at(index);
    if (arc.from_node_id >= context.nodes.size() || arc.to_node_id >= context.nodes.size()) {
      diagnostic = "timing_arc_node_id_out_of_range";
      return false;
    }
    if (context.nodes.at(arc.to_node_id).domain != FastStaNodeDomain::kLogic) {
      continue;
    }
    if (!visit(arc.from_node_id, LogicEdge{.to_node_id = FastStaPointIndexOf(arc.to_node_id), .model_index = FastStaPointIndexOf(index)})) {
      return false;
    }
  }
  const auto first_net = std::max(begin, arc_count) - arc_count;
  const auto last_net = std::max(end, arc_count) - arc_count;
  for (std::size_t index = first_net; index < std::min(last_net, context.nets.size()); ++index) {
    const auto& net = context.nets.at(index);
    if (net.domain != FastStaNetDomain::kLogic) {
      continue;
    }
    if (net.driver_node_id >= context.nodes.size() || !net.parasiticValid()) {
      diagnostic = "logic_net_parasitic_unavailable:" + net.name();
      return false;
    }
    for (std::size_t load_index = 0U; load_index < context.netLoads(net).size(); ++load_index) {
      const auto load_id = context.netLoads(net)[load_index];
      if (load_id >= context.nodes.size()) {
        diagnostic = "logic_net_node_id_out_of_range:" + net.name();
        return false;
      }
      if (context.nodes.at(load_id).domain != FastStaNodeDomain::kLogic) {
        continue;
      }
      if (!visit(net.driver_node_id,
                 LogicEdge{
                     .to_node_id = FastStaPointIndexOf(load_id), .model_index = FastStaPointIndexOf(index), .load_index = FastStaPointIndexOf(load_index)})) {
        return false;
      }
    }
  }
  return true;
}

auto logicEdgeOrder(const LogicEdge& edge)
{
  return std::tuple(edge.isNet(), edge.model_index, edge.load_index);
}

auto VisitLogicEdgeShards(const FastStaContext& context, int workers, const auto& visit, std::string& diagnostic) -> bool
{
  if (workers <= 1) {
    return VisitLogicEdges(context, visit, diagnostic);
  }
  struct Shard
  {
    std::string diagnostic;
    std::exception_ptr error;
    bool valid = false;
  };
  std::vector<Shard> shards(workers);
  const auto count = context.logicGraph().arcs.size() + context.nets.size();
#pragma omp parallel for schedule(static) num_threads(workers)
  for (int i = 0; i < workers; ++i) {
    auto& shard = shards[i];
    try {
      shard.valid = VisitLogicEdges(context, visit, shard.diagnostic, count * i / workers, count * (i + 1U) / workers);
    } catch (...) {
      shard.error = std::current_exception();
    }
  }
  for (auto& shard : shards) {
    if (shard.error) {
      std::rethrow_exception(shard.error);
    }
    if (!shard.valid) {
      diagnostic = std::move(shard.diagnostic);
      return false;
    }
  }
  return true;
}

auto logicTopologyWorkers(const FastStaContext& context) -> int
{
  return !omp_in_parallel() && context.nodes.size() >= 65536U ? static_cast<int>(context.worker_count) : 1;
}

auto makeLogicOrder(const FastStaContext& context, FastStaLogicAdjacency<LogicEdge>& outgoing, std::string& diagnostic, std::size_t& disabled_loop_edge_count)
    -> std::vector<FastStaNodeId>
{
  outgoing.offsets.assign(context.nodes.size() + 1U, 0U);
  const auto workers = logicTopologyWorkers(context);
  std::size_t logic_node_count = 0U;
#pragma omp parallel for schedule(static) num_threads(workers) if (workers > 1) reduction(+ : logic_node_count)
  for (std::size_t id = 0U; id < context.nodes.size(); ++id) {
    logic_node_count += context.nodes[id].domain == FastStaNodeDomain::kLogic ? 1U : 0U;
  }
  const auto advance = [workers](auto& value) { return workers == 1 ? value++ : std::atomic_ref(value).fetch_add(1U, std::memory_order_relaxed); };
  std::vector<std::size_t> remaining(context.nodes.size(), 0U);
  if (!VisitLogicEdgeShards(
          context, workers,
          [&](FastStaNodeId from, const LogicEdge& edge) -> bool {
            advance(outgoing.offsets.at(from + 1U));
            if (context.nodes.at(from).domain == FastStaNodeDomain::kLogic) {
              advance(remaining.at(edge.to_node_id));
            }
            return true;
          },
          diagnostic)) {
    std::ranges::fill(outgoing.offsets, 0U);
    return {};
  }
  std::partial_sum(outgoing.offsets.begin(), outgoing.offsets.end(), outgoing.offsets.begin());
  outgoing.edges.resize(outgoing.offsets.back());
  {
    auto next = outgoing.offsets;
    if (!VisitLogicEdgeShards(
            context, workers,
            [&](FastStaNodeId from, const LogicEdge& edge) -> bool {
              outgoing.edges.at(advance(next.at(from))) = edge;
              return true;
            },
            diagnostic)) {
      return {};
    }
  }
  if (workers > 1) {
#pragma omp parallel for schedule(static) num_threads(workers)
    for (std::size_t id = 0U; id < context.nodes.size(); ++id) {
      const auto begin = outgoing.offsets[id];
      auto row = std::span(outgoing.edges).subspan(begin, outgoing.offsets[id + 1U] - begin);
      std::ranges::sort(row, {}, logicEdgeOrder);
    }
  }
  std::vector<FastStaNodeId> order;
  order.reserve(logic_node_count);
  std::set<std::pair<FastStaNodeId, std::size_t>> disabled_edges;
  while (true) {
    order.clear();
    for (FastStaNodeId id = 0U; id < context.nodes.size(); ++id) {
      if (context.nodes[id].domain == FastStaNodeDomain::kLogic && remaining[id] == 0U) {
        order.push_back(id);
      }
    }
    // The insertion order within a level has no timing authority. Each target
    // still reduces its incoming edges in the canonical predecessor order.
    for (std::size_t i = 0U; i < order.size(); ++i) {
      const auto node_id = order[i];
      const auto& edges = outgoing.at(node_id);
      for (std::size_t edge_index = 0U; edge_index < edges.size(); ++edge_index) {
        if (!disabled_edges.empty() && disabled_edges.contains(std::make_pair(node_id, edge_index))) {
          continue;
        }
        const auto to_node_id = edges[edge_index].to_node_id;
        if (--remaining.at(to_node_id) == 0U) {
          order.push_back(to_node_id);
        }
      }
    }
    if (order.size() == logic_node_count) {
      disabled_loop_edge_count = disabled_edges.size();
      return order;
    }
    // The ordering stalled, so the remaining nodes sit on at least one loop.
    // Disable the back edges that close those loops and order again.
    const auto disabled_before = disabled_edges.size();
    CollectLoopClosingEdges(context, outgoing, disabled_edges);
    if (disabled_edges.size() == disabled_before) {
      // No back edge could be identified. A stall without a closing edge means
      // an unprocessed edge still feeds a node that can never be released; that
      // is a domain-crossing edge, not a loop, so report which one it is.
      std::size_t mixed_domain_edges = 0U;
      std::string mixed_domain_samples;
      for (FastStaNodeId source_id = 0U; source_id < context.nodes.size(); ++source_id) {
        const auto& source = context.nodes.at(source_id);
        const auto& edges = outgoing.at(source_id);
        for (std::size_t edge_index = 0U; edge_index < edges.size(); ++edge_index) {
          const auto to_node_id = edges[edge_index].to_node_id;
          if (disabled_edges.contains(std::make_pair(source_id, edge_index)) || remaining.at(to_node_id) == 0U) {
            continue;
          }
          const auto& sink = context.nodes.at(to_node_id);
          if (source.domain == sink.domain) {
            continue;
          }
          if (mixed_domain_edges < 4U) {
            mixed_domain_samples += ':';
            mixed_domain_samples += source.name();
            mixed_domain_samples += "->";
            mixed_domain_samples += sink.name();
          }
          ++mixed_domain_edges;
        }
      }
      if (mixed_domain_edges > 0U) {
        diagnostic = "logic_ordering_stalled_on_mixed_domain_edges:";
        diagnostic += std::to_string(mixed_domain_edges);
        diagnostic += mixed_domain_samples;
      } else {
        diagnostic = "logic_timing_graph_contains_cycle:";
        diagnostic += std::to_string(order.size());
        diagnostic += '/';
        diagnostic += std::to_string(logic_node_count);
      }
      return {};
    }
    std::ranges::fill(remaining, 0U);
    for (FastStaNodeId node_id = 0U; node_id < context.nodes.size(); ++node_id) {
      if (context.nodes.at(node_id).domain != FastStaNodeDomain::kLogic) {
        continue;
      }
      const auto& edges = outgoing.at(node_id);
      for (std::size_t edge_index = 0U; edge_index < edges.size(); ++edge_index) {
        if (disabled_edges.contains(std::make_pair(node_id, edge_index))) {
          continue;
        }
        ++remaining.at(edges[edge_index].to_node_id);
      }
    }
  }
}

auto makeLogicTraversal(const FastStaContext& context, const std::vector<FastStaNodeId>& order, const FastStaLogicAdjacency<LogicEdge>& outgoing)
    -> LogicTraversal
{
  LogicTraversal traversal;
  auto& incoming = traversal.incoming;
  incoming.offsets.assign(context.nodes.size() + 1U, 0U);
  for (FastStaNodeId node_id = 0U; node_id < context.nodes.size(); ++node_id) {
    if (context.nodes.at(node_id).domain == FastStaNodeDomain::kLogic) {
      continue;
    }
    for (const auto& edge : outgoing.at(node_id)) {
      ++incoming.offsets.at(edge.to_node_id + 1U);
    }
  }
  for (const auto node_id : order) {
    for (const auto& edge : outgoing.at(node_id)) {
      ++incoming.offsets.at(edge.to_node_id + 1U);
    }
  }
  std::partial_sum(incoming.offsets.begin(), incoming.offsets.end(), incoming.offsets.begin());
  incoming.edges.resize(incoming.offsets.back());
  auto next = incoming.offsets;
  std::vector<std::size_t> node_level(context.nodes.size(), 0U);
  std::size_t maximum_level = 0U;
  for (FastStaNodeId node_id = 0U; node_id < context.nodes.size(); ++node_id) {
    if (context.nodes.at(node_id).domain == FastStaNodeDomain::kLogic) {
      continue;
    }
    for (const auto& edge : outgoing.at(node_id)) {
      incoming.edges.at(next.at(edge.to_node_id)++) = {FastStaPointIndexOf(node_id), edge};
    }
  }
  for (const auto node_id : order) {
    for (const auto& edge : outgoing.at(node_id)) {
      incoming.edges.at(next.at(edge.to_node_id)++) = {FastStaPointIndexOf(node_id), edge};
      node_level.at(edge.to_node_id) = std::max(node_level.at(edge.to_node_id), node_level.at(node_id) + 1U);
      maximum_level = std::max(maximum_level, node_level.at(edge.to_node_id));
    }
  }
  for (std::size_t node = 0U; node < incoming.size(); ++node) {
    const auto start = incoming.offsets[node];
    const auto node_incoming = std::span{incoming.edges}.subspan(start, incoming.offsets[node + 1U] - start);
    std::ranges::sort(node_incoming, [](const auto& lhs, const auto& rhs) -> bool {
      return std::tuple(lhs.first, lhs.second.isNet(), lhs.second.model_index, lhs.second.load_index)
             < std::tuple(rhs.first, rhs.second.isNet(), rhs.second.model_index, rhs.second.load_index);
    });
  }
  traversal.nodes_by_level.resize(maximum_level + 1U);
  for (const auto node_id : order) {
    traversal.nodes_by_level.at(node_level.at(node_id)).push_back(FastStaPointIndexOf(node_id));
  }
  return traversal;
}

auto MatchesLogicTopology(const FastStaContext& context, const FastStaLogicPreparation& prepared) -> bool
{
  const auto old_size = prepared.node_domains.size();
  const auto size = context.nodes.size();
  if (!prepared.diagnostic.empty() || prepared.outgoing.size() != old_size || prepared.traversal.incoming.size() != old_size) {
    return false;
  }
  const auto common_size = std::min(old_size, size);
  const auto workers = logicTopologyWorkers(context);
  bool differs = false;
  std::exception_ptr domain_exception;
#pragma omp parallel for schedule(static) num_threads(workers) if (workers > 1) reduction(|| : differs)
  for (FastStaNodeId id = 0U; id < common_size; ++id) {
    try {
      differs |= prepared.node_domains[id] != context.nodes[id].domain;
    } catch (...) {
#pragma omp critical
      if (!domain_exception) {
        domain_exception = std::current_exception();
      }
    }
  }
  if (domain_exception) {
    std::rethrow_exception(domain_exception);
  }
  if (differs) {
    return false;
  }
  // Clock-only suffix changes do not add a logic vertex. Edges from those
  // vertices into logic still participate in the exact comparison below.
  for (FastStaNodeId id = common_size; id < old_size; ++id) {
    if (prepared.node_domains[id] == FastStaNodeDomain::kLogic || !prepared.outgoing.at(id).empty() || !prepared.traversal.incoming.at(id).empty()) {
      return false;
    }
  }
  for (FastStaNodeId id = common_size; id < size; ++id) {
    if (context.nodes[id].domain == FastStaNodeDomain::kLogic) {
      return false;
    }
  }
  std::vector<FastStaPointIndex> used(common_size, 0U);
  std::string diagnostic;
  if (!VisitLogicEdgeShards(
          context, workers,
          [&](FastStaNodeId from, const LogicEdge& edge) -> bool {
            if (from >= common_size || edge.to_node_id >= common_size) {
              return false;
            }
            auto& index = used[from];
            const auto edges = prepared.outgoing.at(from);
            if (workers > 1) {
              const auto found = std::ranges::lower_bound(edges, logicEdgeOrder(edge), {}, logicEdgeOrder);
              if (found == edges.end() || logicEdgeOrder(*found) != logicEdgeOrder(edge) || found->to_node_id != edge.to_node_id) {
                return false;
              }
              std::atomic_ref(index).fetch_add(1U, std::memory_order_relaxed);
              return true;
            }
            if (index >= edges.size()) {
              return false;
            }
            const auto& previous = edges[index++];
            return previous.to_node_id == edge.to_node_id && logicEdgeOrder(previous) == logicEdgeOrder(edge);
          },
          diagnostic)) {
    return false;
  }
  std::exception_ptr count_exception;
#pragma omp parallel for schedule(static) num_threads(workers) if (workers > 1) reduction(|| : differs)
  for (FastStaNodeId id = 0U; id < common_size; ++id) {
    try {
      differs |= used[id] != prepared.outgoing.at(id).size();
    } catch (...) {
#pragma omp critical
      if (!count_exception) {
        count_exception = std::current_exception();
      }
    }
  }
  if (count_exception) {
    std::rethrow_exception(count_exception);
  }
  return !differs;
}

// A negative result must exclude both directions. Keep every possible
// propagation edge, including conditional arcs, and leave exceptions,
// transition selection and finite slack to AnalyzeLogic.
auto mayReachClockCheck(const FastStaContext& context, std::span<const FastStaNodeId> late, std::span<const FastStaNodeId> early) -> bool
{
  enum Origin : std::uint8_t
  {
    kLate = 1U,
    kEarly = 2U
  };
  const auto count = context.nodes.size();
  std::vector<std::uint8_t> pins(count);
  const auto mark = [&](auto ids, Origin role) {
    for (const auto id : ids) {
      if (id >= count) {
        return false;
      }
      if (!context.nodes[id].clock_inactive) {
        pins[id] |= role;
      }
    }
    return true;
  };
  if (!mark(late, kLate) || !mark(early, kEarly)) {
    return true;
  }

  // Use the prepared fanout if available. Otherwise build just the target
  // IDs, without initializing slew, arrival or per-path timing storage.
  const auto* prepared = context.logic_preparation.get();
  if (prepared && !prepared->diagnostic.empty()) {
    return true;
  }
  FastStaLogicAdjacency<FastStaPointIndex> fanout;
  if (!prepared) {
    std::string diagnostic;
    auto& offsets = fanout.offsets;
    offsets.resize(count + 1U);
    if (!VisitLogicEdges(
            context,
            [&](auto from, const auto&) {
              ++offsets[from + 1U];
              return true;
            },
            diagnostic)) {
      return true;
    }
    std::partial_sum(offsets.begin(), offsets.end(), offsets.begin());
    fanout.edges.resize(offsets.back());
    VisitLogicEdges(
        context,
        [&](auto from, const auto& edge) {
          fanout.edges[--offsets[from + 1U]] = edge.to_node_id;
          return true;
        },
        diagnostic);
    std::shift_left(offsets.begin(), offsets.end(), 1);
    offsets.back() = fanout.edges.size();
  }
  std::vector<std::uint8_t> reached(count);
  std::queue<FastStaPointIndex> pending;
  const auto visit = [&](FastStaPointIndex id, std::uint8_t origins) {
    if ((origins & ~reached[id]) && !context.nodes[id].case_value && !context.nodes[id].clock_inactive) {
      reached[id] |= origins;
      pending.push(id);
    }
  };
  const auto& graph = context.logicGraph();
  for (const auto& launch : graph.launches) {
    if (launch.clock_node_id >= count || launch.output_node_id >= count) {
      return true;
    }
    visit(launch.output_node_id, pins[launch.clock_node_id]);
  }
  // As in SeedLogicTiming, a propagated clock used as data carries the
  // original launch pin, which can differ from the pin driving the wire.
  for (FastStaNodeId id = 0; id < count; ++id) {
    const auto& node = context.nodes[id];
    if (node.domain != FastStaNodeDomain::kClock || node.clock_inactive || node.case_value) {
      continue;
    }
    const auto seed = [&](const auto& states) {
      for (const auto& point : states.values()) {
        if (point.valid && point.launch_clock_node_id < count) {
          visit(FastStaPointIndexOf(id), pins[point.launch_clock_node_id]);
        }
      }
    };
    seed(node.side().early_timing);
    seed(node.side().late_timing);
  }
  while (!pending.empty()) {
    const auto id = pending.front();
    pending.pop();
    if (prepared) {
      // A reused preparation can omit a clock-only suffix with no logic edges.
      if (id >= prepared->outgoing.size()) {
        continue;
      }
      for (const auto& edge : prepared->outgoing.at(id)) {
        visit(edge.to_node_id, reached[id]);
      }
    } else {
      for (const auto next : fanout.at(id)) {
        visit(next, reached[id]);
      }
    }
  }
  for (const auto& check : graph.checks) {
    if (check.clock_node_id >= count || check.data_node_id >= count) {
      return true;
    }
    const bool setup = check.kind == FastStaTimingCheckKind::kSetup;
    if ((pins[check.clock_node_id] & (setup ? kEarly : kLate)) && (reached[check.data_node_id] & (setup ? kLate : kEarly))) {
      return true;
    }
  }
  return false;
}

}  // namespace

auto CollectDeferredClockPathLimits(const FastStaContext& context, std::span<const FastStaNodeId> late, std::span<const FastStaNodeId> early)
    -> std::optional<FastStaClockPathLimits>
{
  if (!late.empty() && !early.empty() && !mayReachClockCheck(context, late, early)) {
    return std::nullopt;
  }
  FastStaClockPathCapture capture{.clock_name = context.clock_name, .limits = {}};
  auto analysis = AnalyzeLogic(context, {}, std::span{&capture, 1U});
  return analysis.complete() ? std::optional{std::move(capture.limits)} : std::nullopt;
}

auto MakeLogicPreparation(const FastStaContext& context) -> std::shared_ptr<const FastStaLogicPreparation>
{
  auto prepared = std::make_shared<FastStaLogicPreparation>();
  prepared->node_domains.resize(context.nodes.size());
  const auto workers = logicTopologyWorkers(context);
#pragma omp parallel for schedule(static) num_threads(workers) if (workers > 1)
  for (FastStaNodeId id = 0U; id < context.nodes.size(); ++id) {
    prepared->node_domains[id] = context.nodes[id].domain;
  }
  const auto order = makeLogicOrder(context, prepared->outgoing, prepared->diagnostic, prepared->disabled_loop_edge_count);
  if (prepared->diagnostic.empty()) {
    prepared->traversal = makeLogicTraversal(context, order, prepared->outgoing);
  }
  return prepared;
}

auto PrepareLogicTopology(FastStaContext& context) -> bool
{
  if (context.logic_preparation == nullptr || !MatchesLogicTopology(context, *context.logic_preparation)) {
    context.logic_preparation = MakeLogicPreparation(context);
  }
  return context.logic_preparation->diagnostic.empty();
}

namespace {

auto extractLogicRelations(const FastStaContext& context, const std::unordered_map<FastStaNodeId, double>& clock_deltas, LogicAnalysis& result,
                           std::span<FastStaClockPathCapture> path_limits, bool compact_checks) -> bool
{
  // A context with more clock names can still publish the full relations.
  compact_checks &= context.timing_clock_names == nullptr
                    || context.timing_clock_names->names.size() <= static_cast<std::size_t>(std::numeric_limits<std::uint16_t>::max()) + 1U;
  std::unordered_map<std::string_view, std::size_t> clock_indices;
  for (std::size_t i = 0; i < path_limits.size(); ++i) {
    clock_indices.emplace(path_limits[i].clock_name, i);
  }
  struct PathRelation
  {
    std::string identity;
    std::size_t clock_index;
    double slack_ns;
    double adverse_skew_ns;
    FastStaPointIndex launch;
    FastStaPointIndex capture;
    FastStaTransition launch_edge;
    FastStaTransition capture_edge;
    bool setup;
  };
  struct IdentifiedCheck
  {
    std::string relation_id;
    FastStaStoredCheck check;
  };
  struct CheckShard
  {
    std::vector<FastStaTimingRelationFact> relations;
    std::vector<PathRelation> paths;
    std::vector<std::optional<FastStaTimingRelationFact>> worst_setup;
    std::vector<IdentifiedCheck> checks;
    std::string diagnostic;
    std::exception_ptr exception;
    std::size_t fallback_count = 0U;
    std::size_t extrema_count = 0U;
  };
  const auto extract = [&](const FastStaTimingCheck& check, CheckShard& shard) -> bool {
    if (check.data_node_id >= context.nodes.size() || check.clock_node_id >= context.nodes.size()) {
      shard.diagnostic = "timing_check_node_out_of_range";
      return false;
    }
    const auto& capture_node = context.nodes.at(check.clock_node_id);
    if (capture_node.clock_inactive || capture_node.domain != FastStaNodeDomain::kClock || context.nodes.at(check.data_node_id).case_value.has_value()) {
      return true;
    }
    const auto setup = check.kind == FastStaTimingCheckKind::kSetup;
    const auto& capture = setup ? capture_node.side().early_timing.at(TransitionIndex(check.clock_transition))
                                : capture_node.side().late_timing.at(TransitionIndex(check.clock_transition));
    if (!capture.valid) {
      shard.diagnostic = "capture_clock_state_unavailable:" + capture_node.name();
      return false;
    }
    for (const auto transition : {FastStaTransition::kRise, FastStaTransition::kFall}) {
      FastStaTimingPoint scratch;
      for (const auto& data : TimingSources(result, check.data_node_id, TransitionIndex(transition), !setup, scratch)) {
        if (!data.valid || (data.launch_clock_node_id == kInvalidFastStaPointIndex && data.clockName().empty())) {
          continue;
        }
        auto requirement = std::isnan(check.requirement_override_ns) ? std::nullopt : std::optional{check.requirement_override_ns};
        if (!requirement.has_value() && context.wrapper != nullptr) {
          const auto& data_node = context.nodes.at(check.data_node_id);
          const auto& master = data_node.cellMaster().empty() ? context.symbol(check.cell_master) : data_node.cellMaster();
          const auto measured
              = FastStaLiberty::queryTimingCheck(*context.wrapper, master, context.symbol(check.clock_port), context.symbol(check.data_port), check.kind,
                                                 check.clock_transition, transition, capture.slew_ns, data.slew_ns, shard.fallback_count, shard.extrema_count,
                                                 FastStaConstraints::caseLookup(context, context.nodes.at(check.data_node_id).instName()), check.asynchronous);
          if (measured.status == FastStaCheckStatus::kInactive) {
            continue;
          }
          if (measured.status == FastStaCheckStatus::kMeasured) {
            requirement = measured.requirement_ns;
          }
        }
        if (!requirement.has_value()) {
          shard.diagnostic = "timing_check_table_unavailable:" + context.symbol(check.cell_master) + ":" + context.symbol(check.clock_port) + ":"
                             + context.symbol(check.data_port);
          return false;
        }
        if (!path_limits.empty()) {
          const auto owner = clock_indices.find(capture.clockName());
          if (data.launch_clock_node_id < context.nodes.size() && data.clockName() == capture.clockName() && owner != clock_indices.end()) {
            const auto timing = FastStaEvents::measure(context, check, data, capture, *requirement, clock_deltas);
            auto& worst = shard.worst_setup[owner->second];
            if (setup && (!worst || timing.slack_ns < worst->slack_ns) && data.launch_node_id < context.nodes.size()) {
              worst = FastStaEvents::relation(context, check, transition, data, capture, *requirement, clock_deltas);
            }
            shard.paths.push_back({FastStaEvents::relationIdentity(context, check, transition, data, capture), owner->second, timing.slack_ns,
                                   timing.adverse_clock_skew_ns, data.launch_clock_node_id, FastStaPointIndexOf(check.clock_node_id),
                                   data.launch_clock_transition, capture.launch_clock_transition, setup});
          }
        } else if (compact_checks) {
          const auto timing = FastStaEvents::measure(context, check, data, capture, *requirement, clock_deltas);
          const auto clocks = static_cast<std::uint32_t>(context.timingClockIndex(data.clockName()))
                              | (static_cast<std::uint32_t>(context.timingClockIndex(capture.clockName())) << 16U);
          const FastStaStoredCheck stored{.slack_ns = timing.slack_ns,
                                          .arrival_ns = timing.arrival_ns,
                                          .required_ns = timing.required_ns,
                                          .requirement_ns = *requirement,
                                          .adverse_clock_skew_ns = timing.adverse_clock_skew_ns,
                                          .launch_node_id = data.launch_node_id,
                                          .capture_node_id = check.data_node_id,
                                          .launch_clock_node_id = data.launch_clock_node_id,
                                          .capture_clock_node_id = check.clock_node_id,
                                          .clocks = clocks,
                                          .check = check.kind,
                                          .data_transition = transition,
                                          .launch_clock_transition = data.launch_clock_transition,
                                          .capture_clock_transition = capture.launch_clock_transition,
                                          .reference_transition = check.clock_transition,
                                          .clock_gating = check.clock_gating,
                                          .asynchronous = check.asynchronous};
          shard.checks.push_back({FastStaEvents::relationIdentity(context, check, transition, data, capture), stored});
        } else if (auto relation = FastStaEvents::relation(context, check, transition, data, capture, *requirement, clock_deltas); relation.has_value()) {
          shard.relations.push_back(std::move(*relation));
        }
      }
    }
    return true;
  };
  // Load Liberty before workers take read-only views of the timing tables.
  if (context.wrapper != nullptr) {
    (void) context.wrapper->queryLibertyRevision();
  }
  const auto check_count = context.logicGraph().checks.size();
  const auto workers = std::clamp(context.worker_count, std::size_t{1}, std::size_t{16});
  const auto shard_count = std::min(workers, 1U + check_count / 1024U);
  std::vector<CheckShard> shards(shard_count);
#pragma omp parallel for schedule(static) num_threads(static_cast<int>(workers)) if (!omp_in_parallel() && shard_count > 1U)
  for (std::ptrdiff_t index = 0; index < std::ssize(shards); ++index) {
    auto& shard = shards[index];
    const auto begin = check_count * index / shard_count;
    const auto end = check_count * (index + 1) / shard_count;
    try {
      if (!path_limits.empty()) {
        shard.worst_setup.resize(path_limits.size());
        shard.paths.reserve(2U * (end - begin));
      } else if (compact_checks) {
        shard.checks.reserve(2U * (end - begin));
      } else {
        shard.relations.reserve(2U * (end - begin));
      }
      for (auto check = begin; check < end; ++check) {
        if (!extract(context.logicGraph().checks[check], shard)) {
          break;
        }
      }
    } catch (...) {
      shard.exception = std::current_exception();
    }
  }
  std::size_t relation_count = 0U;
  for (const auto& shard : shards) {
    if (shard.exception) {
      std::rethrow_exception(shard.exception);
    }
    if (!shard.diagnostic.empty()) {
      result.diagnostic = shard.diagnostic;
      return false;
    }
    relation_count += !path_limits.empty() ? shard.paths.size() : (compact_checks ? shard.checks.size() : shard.relations.size());
    result.conditional_fallback_arc_count += shard.fallback_count;
    result.conditional_extrema_bundle_count += shard.extrema_count;
  }
  // Keep one original data witness per clock, outside the compact path
  // table. The optimizer can match the same constraint by its clock pins
  // and zero-skew slack after common-path removal.
  const auto report_setup = [&](const FastStaTimingRelationFact& check) {
    if (check.launch_clock_node_id >= context.nodes.size() || check.capture_clock_node_id >= context.nodes.size()
        || check.launch_node_id >= context.nodes.size() || check.capture_node_id >= context.nodes.size()) {
      return;
    }
    std::size_t launch_fanout = 0;
    for (const auto id : context.nodes[check.launch_node_id].output_net_ids) {
      if (id < context.nets.size()) {
        launch_fanout += context.netLoads(context.nets[id]).size();
      }
    }
    const FastStaNetId net = context.nodes[check.capture_node_id].incoming_net_id;
    CTSLOG.info(Loc::current(), "Clock delay setup witness: clock=", check.launch_clock_name, ", launch=", check.launch_pin_name,
                ", capture=", check.capture_pin_name, ", launch_clock_pin=", context.nodes[check.launch_clock_node_id].name(),
                ", capture_clock_pin=", context.nodes[check.capture_clock_node_id].name(),
                ", slack_at_zero_skew_ns=", std::setprecision(std::numeric_limits<double>::max_digits10), check.slack_ns + check.adverse_clock_skew_ns,
                ", arrival_ns=", check.arrival_ns, ", required_ns=", check.required_ns, ", requirement_ns=", check.requirement_ns,
                ", captured_slack_ns=", check.slack_ns, ", launch_fanout=", launch_fanout,
                ", capture_net_fanout=", net < context.nets.size() ? context.netLoads(context.nets[net]).size() : 0U);
  };
  if (!path_limits.empty()) {
    // Retain the published relation order and deduplication without copying
    // launch/capture pin strings or storing the full timing facts.
    std::vector<std::vector<const PathRelation*>> paths_by_clock(path_limits.size());
    for (const auto& shard : shards) {
      for (const auto& path : shard.paths) {
        paths_by_clock[path.clock_index].push_back(&path);
      }
    }
    std::vector<FastStaPointIndex> pin_index(context.nodes.size(), kInvalidFastStaPointIndex);
    for (std::size_t i = 0; i < path_limits.size(); ++i) {
      auto& limits = path_limits[i].limits;
      const FastStaTimingRelationFact* selected = nullptr;
      for (const auto& shard : shards) {
        const auto& worst = shard.worst_setup[i];
        if (worst && (!selected || worst->slack_ns < selected->slack_ns)) {
          selected = &*worst;
        }
      }
      if (selected) {
        report_setup(*selected);
      }
      auto& paths = paths_by_clock[i];
      std::ranges::sort(paths,
                        [](const auto* lhs, const auto* rhs) { return std::tie(lhs->identity, lhs->slack_ns) < std::tie(rhs->identity, rhs->slack_ns); });
      const auto pin = [&](FastStaNodeId node) {
        auto& index = pin_index[node];
        if (index == kInvalidFastStaPointIndex) {
          index = FastStaPointIndexOf(limits.pins.size());
          limits.pins.push_back(context.nodes[node].name());
        }
        return index;
      };
      auto& checks = limits.checks;
      checks.reserve(paths.size());
      const PathRelation* previous = nullptr;
      for (const auto* path : paths) {
        if (previous != nullptr && previous->identity == path->identity) {
          continue;
        }
        previous = path;
        const auto launch = pin(path->launch);
        const auto capture = pin(path->capture);
        const double slack = path->slack_ns + path->adverse_skew_ns;
        checks.push_back(path->setup ? FastStaClockPathLimit{launch, capture, path->launch_edge, path->capture_edge, slack}
                                     : FastStaClockPathLimit{capture, launch, path->capture_edge, path->launch_edge, slack, FastStaTimingCheckKind::kHold});
      }
      const auto ends = [](const auto& check) { return std::tie(check.late_pin, check.early_pin, check.late_edge, check.early_edge, check.kind); };
      std::ranges::stable_sort(checks, [&](const auto& lhs, const auto& rhs) { return ends(lhs) < ends(rhs); });
      auto output = checks.begin();
      for (const auto& check : checks) {
        if (output == checks.begin() || ends(*std::prev(output)) != ends(check)) {
          *output++ = check;
        } else {
          auto& slack = std::prev(output)->slack_at_zero_skew_ns;
          slack = std::min(slack, check.slack_at_zero_skew_ns);
        }
      }
      checks.erase(output, checks.end());
      for (const auto* path : paths) {
        pin_index[path->launch] = kInvalidFastStaPointIndex;
        pin_index[path->capture] = kInvalidFastStaPointIndex;
      }
    }
    return true;
  }
  const auto merge = [&](auto& target, auto member) {
    if (shards.size() == 1U) {
      target = std::move(shards.front().*member);
    } else {
      target.reserve(relation_count);
      for (auto& shard : shards) {
        auto& values = shard.*member;
        std::ranges::move(values, std::back_inserter(target));
        std::remove_reference_t<decltype(values)>{}.swap(values);
      }
    }
    std::ranges::sort(target,
                      [](const auto& lhs, const auto& rhs) { return std::tie(lhs.relation_id, lhs.slack_ns) < std::tie(rhs.relation_id, rhs.slack_ns); });
    const auto identity = [](const auto& relation) -> const std::string& { return relation.relation_id; };
    target.erase(std::ranges::unique(target, {}, identity).begin(), target.end());
  };
  if (compact_checks) {
    std::vector<const IdentifiedCheck*> ordered;
    ordered.reserve(relation_count);
    for (const auto& shard : shards) {
      for (const auto& check : shard.checks) {
        ordered.push_back(&check);
      }
    }
    std::ranges::sort(ordered, [](const auto* lhs, const auto* rhs) {
      return std::tie(lhs->relation_id, lhs->check.slack_ns) < std::tie(rhs->relation_id, rhs->check.slack_ns);
    });
    result.stored_checks.reserve(relation_count);
    const IdentifiedCheck* previous = nullptr;
    const FastStaStoredCheck* worst = nullptr;
    for (const auto* row : ordered) {
      if (previous == nullptr || previous->relation_id != row->relation_id) {
        result.stored_checks.push_back(row->check);
        const auto& check = row->check;
        if (check.check == FastStaTimingCheckKind::kSetup && (!worst || check.slack_ns < worst->slack_ns) && check.launch_clock_node_id < context.nodes.size()
            && check.capture_clock_node_id < context.nodes.size() && check.launch_node_id < context.nodes.size()
            && check.launchClock(context) == check.captureClock(context)) {
          worst = &check;
        }
      }
      previous = row;
    }
    if (worst) {
      report_setup(worst->materialize(context));
    }
  } else {
    merge(result.relations, &CheckShard::relations);
  }
  return true;
}

auto trimLogicScratch(const FastStaContext& context, const char* phase) -> void
{
  if (context.nodes.size() < 65536U) {
    return;
  }
  const auto memory = Utility::releaseMemory();
  CTSLOG.info(Loc::current(), "FastSTA dependency memory: phase=", phase, ", rss_before_trim_mib=", memory.rss_before_mb,
              ", rss_after_trim_mib=", memory.rss_after_mb);
}

}  // namespace

LogicResponseCache::LogicResponseCache(const FastStaContext& context)
{
  if (context.live_pins != nullptr) {
    local_drivers.resize(std::clamp(context.worker_count, std::size_t{1}, std::size_t{16}));
    for (auto& entries : local_drivers) {
      entries.resize(2048U);
    }
  } else if (context.driver_response_memo) {
    driver_memo = context.driver_response_memo->prepare(context.liberty_cell_by_master);
  }
}

auto AnalyzeLogic(const FastStaContext& context, const std::unordered_map<FastStaNodeId, double>& clock_deltas, std::span<FastStaClockPathCapture> path_limits,
                  bool compact_checks, bool compact_replacement) -> LogicAnalysis
{
  const auto propagation_start = std::chrono::steady_clock::now();
  LogicAnalysis slew_analysis;
  const auto prepared = context.logic_preparation != nullptr ? context.logic_preparation : MakeLogicPreparation(context);
  slew_analysis.diagnostic = prepared->diagnostic;
  if (!slew_analysis.complete()) {
    return slew_analysis;
  }
  const auto& traversal = prepared->traversal;
  slew_analysis.initialize(context, false, nullptr, true, !path_limits.empty(), {}, &traversal);
  SeedLogicRootSlew(context, traversal, slew_analysis);
  std::optional<LogicResponseCache> response_cache(std::in_place, context);
  LogicSlewSnapshot slew_snapshot;
  if (!SeedLogicTiming(context, clock_deltas, slew_analysis, &*response_cache)
      || !PropagateLogicTiming(context, traversal, slew_analysis, &*response_cache, nullptr, &slew_snapshot)) {
    return slew_analysis;
  }

  const auto slew_visits = slew_analysis.visited_logic_node_count;
  response_cache->releaseSlewSamples();
  decltype(response_cache->local_drivers){}.swap(response_cache->local_drivers);
  slew_snapshot.retainIndex(slew_analysis);
  slew_analysis = {};
  trimLogicScratch(context, "electrical_to_arrival");
  LogicAnalysis result;
  const bool compact = compact_checks && (compact_replacement || (context.logic_timing.early.empty() && !context.compact_logic_timing));
  result.initialize(context, !context.constraints.clocks.empty(), nullptr, false, !path_limits.empty(),
                    compact ? std::span<const unsigned char>{} : std::span<const unsigned char>(response_cache->complete_nets), &traversal, compact);
  if (!SeedLogicTiming(context, clock_deltas, result, &*response_cache)
      || !PropagateLogicTiming(context, traversal, result, &*response_cache, &slew_snapshot)) {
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
  if (!extractLogicRelations(context, clock_deltas, result, path_limits, compact_checks)) {
    return result;
  }
  result.relation_extraction_runtime_s = std::chrono::duration<double>(std::chrono::steady_clock::now() - relation_start).count();
  if (compact_checks) {
    trimLogicScratch(context, "checks_to_publication");
  }
  return result;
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
  if (changed_launch_clocks == nullptr && !context.logic_tags_valid) {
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
  if (!extractLogicRelations(context, {}, result, path_limits, compact_checks)) {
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

auto FillLogicSummary(const FastStaContext& context, const LogicAnalysis& analysis, FastStaTimingSummary& summary) -> void
{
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
#pragma omp parallel num_threads(workers) if (!omp_in_parallel() && workers > 1 && context.live_pins)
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
      }
    }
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
    summary.window_width_p95_ns = widths.at(static_cast<std::size_t>(std::floor(0.95 * static_cast<double>(widths.size() - 1U))));
    summary.window_width_max_ns = widths.back();
  }
}

auto PrepareLogicPublication(LogicAnalysis analysis) -> PendingLogicPublication
{
  auto seeds = analysis.stored_checks.empty() ? buildSeedSet(analysis.relations) : buildSeedSet(analysis.stored_checks);
  auto destination = analysis.compact_publication ? std::make_shared<LogicAnalysis>() : nullptr;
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

void PendingLogicPublication::apply(FastStaContext& context) &&
{
  if (analysis.baseline != nullptr) {
    const bool compact = analysis.compact_publication;
    const bool dense = analysis.dense_publication;
    if (compact) {
      context.logic_timing = {};
    } else if (dense) {
      context.logic_timing = std::move(static_cast<LogicTimingBuffers&>(analysis));
    } else if (context.logic_timing.early.size() < context.nodes.size()) {
      context.logic_timing.resize(context.nodes.size());
    }
    const auto workers = static_cast<int>(context.worker_count);
    std::vector<std::vector<std::pair<FastStaNodeId, FastStaNodeLogicTags>>> tag_batches(analysis.tagged ? static_cast<std::size_t>(std::max(workers, 1)) : 0U);
#pragma omp parallel for schedule(static) num_threads(workers) if (!omp_in_parallel() && workers > 1 && context.nodes.size() > 1024U)
    for (FastStaNodeId node_id = 0U; node_id < context.nodes.size(); ++node_id) {
      auto& node = context.nodes[node_id];
      if (node.domain != FastStaNodeDomain::kLogic || !analysis.includes(node_id)) {
        continue;
      }
      if (!dense && !compact) {
        context.logic_timing.early[node_id] = std::move(analysis.mutableStates(node_id, true));
        context.logic_timing.late[node_id] = std::move(analysis.mutableStates(node_id, false));
      }
      if (analysis.tagged) {
        FastStaNodeLogicTags tags{analysis.takeTagStates(node_id, true), analysis.takeTagStates(node_id, false)};
        if (tags.early.hasValue() || tags.late.hasValue()) {
          tag_batches.at(static_cast<std::size_t>(omp_get_thread_num())).emplace_back(node_id, std::move(tags));
        }
      }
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
  context.logic_tags_valid = true;
  context.timing_relations = std::move(analysis.relations);
  context.stored_checks = std::move(analysis.stored_checks);
  context.timing_relation_seeds = std::move(seeds);
  if (analysis.compact_publication) {
    analysis.baseline = nullptr;
    analysis.tagged_early = {};
    analysis.tagged_late = {};
    *compact_destination = std::move(analysis);
    context.compact_logic_timing = std::move(compact_destination);
  } else if (analysis.baseline != nullptr) {
    context.compact_logic_timing.reset();
  }
}

}  // namespace fast_sta

}  // namespace icts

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

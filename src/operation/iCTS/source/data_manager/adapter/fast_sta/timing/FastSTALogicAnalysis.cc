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
auto LogicNetLoad(const FastStaContext& context, const FastStaNet& net) -> double
{
  auto pin_cap_pf = 0.0;
  for (const auto node_id : context.netLoads(net)) {
    if (node_id < context.nodes.size()) {
      pin_cap_pf += std::max(0.0, context.nodes.at(node_id).inputCapPf());
    }
  }
  return std::max({0.0, net.load_cap_pf, net.wire_cap_pf + pin_cap_pf});
}
auto ProposedDelta(const std::unordered_map<FastStaNodeId, double>& deltas, FastStaNodeId node_id) -> double
{
  const auto iter = deltas.find(node_id);
  return iter == deltas.end() ? 0.0 : iter->second;
}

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
  if (!late.empty() && !early.empty() && !mayReachClockCheck(context, late, early)
      && std::ranges::none_of(context.constraints.io_delays, [](const auto& delay) -> bool { return !delay.input; })) {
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

auto trimLogicScratch(const FastStaContext& context, const char* phase) -> void
{
  // Scoped views share the full context graph. Drop them before releasing
  // phase-local scratch so completed analysis phases do not retain clones.
  context.scoped_view_cache.invalidate();
  if (context.nodes.size() < 65536U) {
    return;
  }
  const auto memory = Utility::releaseMemory();
  CTSLOG.info(Loc::current(), "FastSTA dependency memory: phase=", phase, ", rss_before_trim_mib=", memory.rss_before_mb,
              ", rss_after_trim_mib=", memory.rss_after_mb);
}

LogicDriverCache::LogicDriverCache(const FastStaContext& context)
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
                  bool compact_checks, bool compact_replacement, bool require_power) -> LogicAnalysis
{
  const auto propagation_start = std::chrono::steady_clock::now();
  LogicAnalysis slew_analysis;
  const auto prepared = context.logic_preparation != nullptr ? context.logic_preparation : MakeLogicPreparation(context);
  slew_analysis.diagnostic = prepared->diagnostic;
  if (!slew_analysis.complete()) {
    return slew_analysis;
  }
  const auto& traversal = prepared->traversal;
  const bool timing_only = !path_limits.empty() || (compact_replacement && !require_power);
  slew_analysis.initialize(context, false, nullptr, true, timing_only, {}, &traversal);
  SeedLogicRootSlew(context, traversal, slew_analysis);
  std::optional<LogicResponseCache> response_cache;
  if (path_limits.empty())
    response_cache.emplace(context);
  auto* cache = response_cache ? &*response_cache : nullptr;
  LogicSlewSnapshot slew_snapshot;
  if (!SeedLogicTiming(context, clock_deltas, slew_analysis, cache)
      || !PropagateLogicTiming(context, traversal, slew_analysis, cache, nullptr, &slew_snapshot)) {
    return slew_analysis;
  }

  const auto slew_visits = slew_analysis.visited_logic_node_count;
  if (cache) {
    cache->releaseSlewSamples();
    decltype(cache->local_drivers){}.swap(cache->local_drivers);
  }
  slew_snapshot.retainIndex(slew_analysis);
  slew_analysis = {};
  trimLogicScratch(context, "electrical_to_arrival");
  LogicAnalysis result;
  // A path capture also serves as the resize baseline. Keep the compact
  // publication in that pass so stored checks and logic timing remain usable
  // after the capture transaction is handed to the gate-resize search.
  const bool compact = compact_checks && (compact_replacement || (context.logic_timing.early.empty() && !context.compact_logic_timing));
  const auto complete_nets = cache == nullptr || (compact && !timing_only) || !response_cache.has_value()
                                 ? std::span<const unsigned char>{}
                                 : std::span<const unsigned char>(response_cache->complete_nets);
  result.initialize(context, !context.constraints.clocks.empty(), nullptr, false, timing_only, complete_nets, &traversal, compact, true, !path_limits.empty());
  if (!path_limits.empty()) {
    if (context.nodes.size() > CompactLaunchMerge::kMerge) {
      result.diagnostic = "launch_window_node_index_overflow";
      return result;
    }
    if (result.launch_merges) {
      result.launch_merges->merges.reserve(8U * context.logicGraph().arcs.size());
    }
  }
  if (!SeedLogicTiming(context, clock_deltas, result, cache) || !PropagateLogicTiming(context, traversal, result, cache, &slew_snapshot)) {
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
  if (!ExtractLogicRelations(context, clock_deltas, result, path_limits, compact_checks)) {
    return result;
  }
  result.relation_extraction_runtime_s = std::chrono::duration<double>(std::chrono::steady_clock::now() - relation_start).count();
  if (compact_checks || compact_replacement) {
    trimLogicScratch(context, "checks_to_publication");
  }
  return result;
}

}  // namespace fast_sta
}  // namespace icts

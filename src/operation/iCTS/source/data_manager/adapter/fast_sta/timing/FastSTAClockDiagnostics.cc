// ***************************************************************************************
// Copyright (c) 2023-2025 Peng Cheng Laboratory
// Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip
//
// iEDA is licensed under Mulan PSL v2.
// You may use this software according to the terms and conditions of the Mulan PSL v2.
// You may obtain a copy of Mulan PSL v2 at:
// http://license.coscl.org.cn/MulanPSL2
//
// THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
// EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO, NON-INFRINGEMENT,
// FITNESS FOR A PARTICULAR PURPOSE, OR NONINFRINGEMENT.
//
// See the Mulan PSL v2 for more details.
// ***************************************************************************************
#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <ranges>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include "FastSTAClockPropagation.hh"
#include "FastSTAClockState.hh"
#include "FastSTAConstraints.hh"
#include "FastSTALiberty.hh"
#include "FastSTATiming.hh"

namespace icts::fast_sta {

namespace {

auto validTimingTable(const auto& table) -> bool
{
  return table.valid();
}

auto diagnoseClockArc(const FastStaContext& context, const FastStaNode& first, const FastStaNet& net) -> std::string
{
  const auto liberty = context.liberty_cell_by_master.find(first.cellMaster());
  if (liberty == context.liberty_cell_by_master.end()) {
    return "missing_liberty_cell";
  }
  const auto& cell = liberty->second;
  std::vector<const FastStaLibertyArc*> arcs;
  if (!cell.timing_arc.from_port.empty() || !cell.timing_arc.to_port.empty()) {
    arcs.push_back(&cell.timing_arc);
  }
  for (const auto& arc : cell.timing_arcs) {
    arcs.push_back(&arc);
  }
  const auto matching = std::ranges::find_if(arcs, [&](const auto* arc) -> bool {
    return (first.side().clock_from_port.empty() || arc->from_port.empty() || arc->from_port == first.side().clock_from_port)
           && (first.side().clock_to_port.empty() || arc->to_port.empty() || arc->to_port == first.side().clock_to_port);
  });
  if (matching == arcs.end()) {
    return "clock_arc_filtered_or_unmatched";
  }
  if ((*matching)->edge_triggered && (*matching)->trigger_transition != first.clock_trigger_transition) {
    return "edge_or_polarity_mismatch";
  }
  if ((*matching)->delay_tables.empty() || (*matching)->slew_tables.empty()
      || !std::ranges::all_of((*matching)->delay_tables, [](const auto& table) -> bool { return validTimingTable(table); })
      || !std::ranges::all_of((*matching)->slew_tables, [](const auto& table) -> bool { return validTimingTable(table); })) {
    return "missing_nldm_table";
  }
  return !net.parasiticValid() && net.has_routed_clock_geometry ? "dmp_eval_failed" : "clock_arc_filtered_or_unmatched";
}

auto diagnoseIncompleteCode(const FastStaContext& context, const FastStaNode* first, FastStaNetId first_net_id) -> std::string
{
  if (context.clock_source_node_ids.empty() || context.source_node_id >= context.nodes.size()
      || !context.nodes.at(context.source_node_id).clockTiming().valid) {
    return "zero_or_unpropagated_clock_source";
  }
  if (first == nullptr) {
    return "unknown_timing_failure";
  }
  if (first->cellMaster().empty()) {
    return "missing_liberty_cell";
  }
  if (first_net_id == kInvalidFastStaNetId || first_net_id >= context.nets.size()) {
    return "disconnected_or_unrouted_net";
  }
  const auto& net = context.nets.at(first_net_id);
  const auto driver_id = static_cast<FastStaNodeId>(net.driver_node_id);
  if (driver_id >= context.nodes.size() || context.nodes.at(driver_id).clock_inactive) {
    return "missing_or_disabled_driver";
  }
  return diagnoseClockArc(context, *first, net);
}

}  // namespace

auto DiagnoseIncompleteSinkTiming(const FastStaContext& context) -> Diagnostic
{
  std::size_t affected = 0U;
  const FastStaNode* first = nullptr;
  FastStaNetId first_net_id = kInvalidFastStaNetId;
  for (const auto& node : context.nodes) {
    if (node.domain != FastStaNodeDomain::kClock || node.clock_inactive) {
      continue;
    }
    const auto& timing = node.clockTiming();
    const bool valid = timing.valid && std::isfinite(timing.arrival_ns) && std::isfinite(timing.slew_ns);
    if (!valid) {
      ++affected;
      if (first == nullptr) {
        first = &node;
        first_net_id = node.incoming_net_id;
      }
    }
  }

  const std::string code = diagnoseIncompleteCode(context, first, first_net_id);

  Diagnostic diagnostic{code, "Clock timing is incomplete"};
  diagnostic.fields.push_back({"affected_nodes", std::to_string(affected)});
  if (first != nullptr) {
    diagnostic.fields.push_back({"pin", first->name()});
    diagnostic.fields.push_back({"instance", first->instName().empty() ? "<top>" : first->instName()});
    diagnostic.fields.push_back({"port", first->portName().empty() ? "<unknown>" : first->portName()});
    diagnostic.fields.push_back({"master", first->cellMaster().empty() ? "<none>" : first->cellMaster()});
    diagnostic.fields.push_back({"clock", first->side().clock_name.empty() ? context.clock_name : first->side().clock_name});
    if (first_net_id != kInvalidFastStaNetId && first_net_id < context.nets.size()) {
      diagnostic.fields.push_back({"net", context.nets.at(first_net_id).name()});
      const auto driver = static_cast<FastStaNodeId>(context.nets.at(first_net_id).driver_node_id);
      if (driver < context.nodes.size()) {
        diagnostic.fields.push_back({"driver", context.nodes.at(driver).name()});
      }
    }
  }
  return diagnostic;
}

}  // namespace icts::fast_sta

namespace icts {
namespace {
auto appendCrossCornerBufferChildren(const FastStaContext& context, const FastStaNode& node, FastStaNodeId node_id, std::size_t count,
                                     std::vector<FastStaNodeId>& children) -> bool
{
  if (const auto direct = context.clock_cell_output_by_input.find(node_id); direct != context.clock_cell_output_by_input.end()) {
    for (const auto output_id : direct->second) {
      if (output_id < count && output_id != node_id) {
        children.push_back(output_id);
      }
    }
  }
  if (!children.empty()) {
    return true;
  }
  const auto output = context.buffer_output_node_id_by_inst.find(node.instName());
  if (output != context.buffer_output_node_id_by_inst.end() && output->second < count && output->second != node_id) {
    children.push_back(output->second);
  }
  return true;
}

auto appendCrossCornerNetChildren(const FastStaContext& context, const FastStaNode& node, std::size_t count, std::vector<FastStaNodeId>& children) -> void
{
  for (const auto net_id : node.output_net_ids) {
    if (net_id >= context.nets.size() || context.nets[net_id].domain != FastStaNetDomain::kClock) {
      continue;
    }
    for (const auto load_id : context.netLoads(context.nets[net_id])) {
      if (load_id < count && context.nodes[load_id].domain == FastStaNodeDomain::kClock) {
        children.push_back(load_id);
      }
    }
  }
}

auto collectCrossCornerChildren(const FastStaContext& context, FastStaNodeId node_id, std::size_t count, std::vector<FastStaNodeId>& children) -> void
{
  children.clear();
  const auto& node = context.nodes[node_id];
  if (node.kind == FastStaNodeKind::kSink)
    return;
  if (node.kind == FastStaNodeKind::kBufferInput) {
    if (appendCrossCornerBufferChildren(context, node, node_id, count, children)) {
      return;
    }
    return;
  }
  appendCrossCornerNetChildren(context, node, count, children);
}

auto rankCrossCornerChildren(const std::vector<FastStaNodeId>& children, FastStaNodeId node_id, std::vector<double>& latest, std::vector<double>& earliest)
    -> std::pair<std::array<FastStaNodeId, 2U>, std::array<FastStaNodeId, 2U>>
{
  std::array<FastStaNodeId, 2U> late_rank{kInvalidFastStaNodeId, kInvalidFastStaNodeId};
  std::array<FastStaNodeId, 2U> early_rank{kInvalidFastStaNodeId, kInvalidFastStaNodeId};
  for (const auto child : children) {
    if (latest[child] == -std::numeric_limits<double>::infinity()) {
      continue;
    }
    latest[node_id] = std::max(latest[node_id], latest[child]);
    earliest[node_id] = std::min(earliest[node_id], earliest[child]);
    if (late_rank[0] == kInvalidFastStaNodeId || latest[child] > latest[late_rank[0]]) {
      late_rank[1] = late_rank[0];
      late_rank[0] = child;
    } else if (late_rank[1] == kInvalidFastStaNodeId || latest[child] > latest[late_rank[1]]) {
      late_rank[1] = child;
    }
    if (early_rank[0] == kInvalidFastStaNodeId || earliest[child] < earliest[early_rank[0]]) {
      early_rank[1] = early_rank[0];
      early_rank[0] = child;
    } else if (early_rank[1] == kInvalidFastStaNodeId || earliest[child] < earliest[early_rank[1]]) {
      early_rank[1] = child;
    }
  }
  return {late_rank, early_rank};
}

auto updateCrossCornerNode(const FastStaContext& context, FastStaNodeId node_id, const std::vector<char>& owned, std::vector<double>& latest,
                           std::vector<double>& earliest, std::vector<FastStaNodeId>& children, double& cross_ns) -> void
{
  const auto& node = context.nodes[node_id];
  const auto& late = node.side().late_timing.at(0U);
  const auto& early = node.side().early_timing.at(0U);
  if (node.kind == FastStaNodeKind::kSink) {
    if (node.domain == FastStaNodeDomain::kClock && (owned.empty() || owned[node_id] != 0) && late.valid && early.valid) {
      latest[node_id] = late.arrival_ns;
      earliest[node_id] = early.arrival_ns;
    }
    return;
  }
  collectCrossCornerChildren(context, node_id, context.nodes.size(), children);
  const auto [late_rank, early_rank] = rankCrossCornerChildren(children, node_id, latest, earliest);
  const double shared_ns = late.valid && early.valid ? late.arrival_ns - early.arrival_ns : 0.0;
  for (const auto late_child : late_rank) {
    for (const auto early_child : early_rank) {
      if (late_child != kInvalidFastStaNodeId && early_child != kInvalidFastStaNodeId && late_child != early_child) {
        cross_ns = std::max(cross_ns, latest[late_child] - earliest[early_child] - shared_ns);
      }
    }
  }
}

auto CrossCornerSkewNs(const FastStaContext& context) -> double
{
  constexpr double unset = std::numeric_limits<double>::infinity();
  const auto count = context.nodes.size();
  std::vector<double> latest(count, -unset);
  std::vector<double> earliest(count, unset);
  std::vector<char> owned;
  if (context.owner_clock_scope_available) {
    owned.assign(count, 0);
    for (const auto node_id : context.owned_clock_sink_node_ids)
      if (node_id < count)
        owned[node_id] = 1;
  }
  double cross_ns = 0.0;
  std::vector<char> visited(count, 0);
  std::vector<std::pair<FastStaNodeId, bool>> stack;
  std::vector<FastStaNodeId> children;
  for (const auto source_id : context.clock_source_node_ids)
    if (source_id < count)
      stack.emplace_back(source_id, false);
  while (!stack.empty()) {
    const auto [node_id, leaving] = stack.back();
    if (!leaving) {
      if (visited[node_id] != 0) {
        stack.pop_back();
        continue;
      }
      visited[node_id] = 1;
      stack.back().second = true;
      collectCrossCornerChildren(context, node_id, count, children);
      for (const auto child : children)
        if (visited[child] == 0)
          stack.emplace_back(child, false);
      continue;
    }
    stack.pop_back();
    updateCrossCornerNode(context, node_id, owned, latest, earliest, children, cross_ns);
  }
  return cross_ns;
}

}  // namespace

}  // namespace icts

namespace icts {
auto FastStaTiming::calcSkew(const FastStaContext& context) -> FastStaSkewSummary
{
  // A declaration-scoped complete view retains whole-design timing, but does
  // not own a physical clock span. In particular, do not mix other clocks'
  // sinks into an apparent skew certificate or an other-clock veto.
  if (context.propagate_all_clocks && !context.owner_clock_scope_available)
    return {};
  FastStaSkewSummary summary;
  summary.min_arrival_ns = std::numeric_limits<double>::infinity();
  summary.max_arrival_ns = -std::numeric_limits<double>::infinity();
  const auto consider = [&](FastStaNodeId node_id) -> void {
    if (node_id >= context.nodes.size()) {
      return;
    }
    const auto& node = context.nodes.at(node_id);
    if (node.domain != FastStaNodeDomain::kClock || node.kind != FastStaNodeKind::kSink || !node.clockTiming().valid) {
      return;
    }
    if (node.clockTiming().arrival_ns < summary.min_arrival_ns) {
      summary.min_arrival_ns = node.clockTiming().arrival_ns;
      summary.min_sink_node_id = node_id;
      summary.min_sink_name = node.name();
    }
    if (node.clockTiming().arrival_ns > summary.max_arrival_ns) {
      summary.max_arrival_ns = node.clockTiming().arrival_ns;
      summary.max_sink_node_id = node_id;
      summary.max_sink_name = node.name();
    }
  };
  if (context.owner_clock_scope_available) {
    for (const auto node_id : context.owned_clock_sink_node_ids) {
      consider(node_id);
    }
  } else {
    for (FastStaNodeId node_id = 0U; node_id < context.nodes.size(); ++node_id) {
      consider(node_id);
    }
  }
  summary.valid = summary.min_sink_node_id != kInvalidFastStaNodeId && summary.max_sink_node_id != kInvalidFastStaNodeId;
  if (summary.valid) {
    summary.skew_ns = std::max(0.0, summary.max_arrival_ns - summary.min_arrival_ns);
    // The reported arrivals are the late (coupled) corner. Balance must also hold
    // when two branches sit at opposite corners below their divergence point.
    summary.skew_ns = std::max(summary.skew_ns, CrossCornerSkewNs(context));
  } else {
    summary.min_arrival_ns = 0.0;
    summary.max_arrival_ns = 0.0;
  }
  return summary;
}

}  // namespace icts

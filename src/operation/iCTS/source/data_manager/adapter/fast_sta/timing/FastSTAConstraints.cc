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
 * @file FastSTAConstraints.cc
 * @author Dawn Li (dawnli619215645@gmail.com)
 * @date 2026-09-05
 * @brief Case propagation, clock-domain resolution, and event properties.
 */

#include "FastSTAConstraints.hh"

#include <omp.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstddef>
#include <queue>
#include <ranges>
#include <span>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "FastSTACondition.hh"
#include "Logger.hh"
#include "SDCGeneratedClockResolver.hh"
#include "TimingConstraints.hh"
#include "clock_state/FastSTAClockState.hh"
#include "liberty/FastSTALibertyModel.hh"

namespace icts {
namespace {

auto validateConstraintObjects(const FastStaContext& context) -> std::optional<std::string>
{
  std::optional<std::string> failure;
  const auto validate = [&](const std::vector<SdcObjectRef>& objects, std::string_view command, std::string_view field) -> void {
    if (failure.has_value()) {
      return;
    }
    for (const auto& object : objects) {
      bool found = false;
      if (object.kind == SdcObjectKind::kClock) {
        found = std::ranges::any_of(context.constraints.clocks, [&](const auto& clock) -> bool {
          return FastStaConstraints::matches(context, object, kInvalidFastStaNodeId, clock.clock_name);
        });
        if (context.constraints.clocks.empty()) {
          found = FastStaConstraints::matches(context, object, kInvalidFastStaNodeId, context.clock_name);
        }
      } else if (object.kind == SdcObjectKind::kNet) {
        found = std::ranges::any_of(context.nets, [&](const auto& net) -> bool { return object.name == net.name; });
      } else {
        for (FastStaNodeId node_id = 0U; node_id < context.nodes.size() && !found; ++node_id) {
          found = FastStaConstraints::matches(context, object, node_id);
        }
      }
      if (!found) {
        failure = "sdc_object_unresolved:" + std::string(command) + ":" + std::string(field) + ":" + object.name;
        return;
      }
    }
  };
  for (const auto& clock : context.constraints.clocks) {
    validate(clock.generated_sources, "create_generated_clock", "source");
  }
  for (const auto& transition : context.constraints.clock_transitions) {
    validate(transition.clocks, "set_clock_transition", "objects");
  }
  validate(context.constraints.propagated_clocks, "set_propagated_clock", "objects");
  return failure;
}

auto expandedGateFunction(const FastStaClockGateModel& gate) -> std::string
{
  std::string result;
  for (std::size_t position = 0U; position < gate.output_expression.size();) {
    const auto token = gate.output_expression[position];
    if (std::isspace(static_cast<unsigned char>(token)) != 0 || std::string_view("!~'&*|+^()").find(token) != std::string_view::npos) {
      result += token;
      ++position;
      continue;
    }
    const auto begin = position;
    while (position < gate.output_expression.size() && std::isspace(static_cast<unsigned char>(gate.output_expression[position])) == 0
           && std::string_view("!~'&*|+^()").find(gate.output_expression[position]) == std::string_view::npos) {
      ++position;
    }
    const auto name = gate.output_expression.substr(begin, position - begin);
    if (!gate.state.empty() && name == gate.state) {
      result += "(" + gate.data_expression + ")";
    } else if (!gate.inverted_state.empty() && name == gate.inverted_state) {
      result += "!(" + gate.data_expression + ")";
    } else {
      result += name;
    }
  }
  return result;
}

auto resolveCaseValues(FastStaContext& context) -> std::optional<std::string>
{
  context.case_values.clear();
  for (auto& node : context.nodes) {
    node.case_value.reset();
    node.clock_inactive = false;
  }
  std::unordered_map<std::string, FastStaLogicValue> unknown_input_values;
  const auto evaluate = [&](const FastStaNode& node, const std::string& expression) {
    if (!context.case_values.empty()) {
      return FastStaCondition::evaluate(expression, FastStaConstraints::caseLookup(context, node.instName()));
    }
    const auto cached = unknown_input_values.find(expression);
    if (cached != unknown_input_values.end()) {
      return cached->second;
    }
    const auto value = FastStaCondition::evaluate(expression, [](const std::string&) -> std::optional<bool> { return std::nullopt; });
    unknown_input_values.emplace(expression, value);
    return value;
  };
  for (const auto& assignment : context.constraints.case_analyses) {
    if (assignment.value != SdcCaseValue::kZero && assignment.value != SdcCaseValue::kOne) {
      return "case_analysis_value_not_boolean";
    }
    for (const auto& object : assignment.objects) {
      bool found = false;
      for (FastStaNodeId node_id = 0U; node_id < context.nodes.size(); ++node_id) {
        if (FastStaConstraints::matches(context, object, node_id)) {
          auto& node = context.nodes.at(node_id);
          const auto value = assignment.value == SdcCaseValue::kOne;
          if (node.case_value.has_value() && *node.case_value != value) {
            return "conflicting_case_analysis:" + node.name();
          }
          context.editPreparedNode(node_id).case_value = value;
          context.case_values[node.name()] = value;
          found = true;
        }
      }
      if (!found) {
        return "case_analysis_object_unresolved:" + object.name;
      }
    }
  }
  bool changed = true;
  while (changed) {
    changed = false;
    for (const auto& net : context.nets) {
      if (net.driver_node_id >= context.nodes.size()) {
        return "case_net_driver_unavailable:" + net.name;
      }
      const auto source = context.nodes.at(net.driver_node_id).case_value;
      if (!source.has_value()) {
        continue;
      }
      for (const auto node_id : net.load_node_ids) {
        auto& load = context.nodes.at(node_id);
        if (load.case_value.has_value() && load.case_value != source) {
          return "conflicting_case_connectivity:" + load.name;
        }
        if (!load.case_value.has_value()) {
          load.case_value = source;
          context.case_values[load.name] = *source;
          changed = true;
        }
      }
    }
    for (auto& node : context.nodes) {
      if (node.case_value.has_value() || node.logic_function.empty()) {
        continue;
      }
      auto expression = node.logic_function;
      const auto cell = context.liberty_cell_by_master.find(node.cell_master);
      if (cell != context.liberty_cell_by_master.end() && cell->second.clock_gate.has_value()) {
        const auto& gate = *cell->second.clock_gate;
        if (gate.output_port == node.port_name && (!gate.latch_based || !gate.data_expression.empty())) {
          expression = expandedGateFunction(gate);
        }
      }
      const auto value = FastStaCondition::evaluate(expression, FastStaConstraints::caseLookup(context, node.inst_name));
      if (value == FastStaLogicValue::kInvalid) {
        return "invalid_liberty_function:" + node.name + ":" + expression;
      }
      if (value == FastStaLogicValue::kZero || value == FastStaLogicValue::kOne) {
        node.case_value = value == FastStaLogicValue::kOne;
        context.case_values[node.name] = *node.case_value;
        changed = true;
      }
    }
  }
  return std::nullopt;
}

auto resolveClockDomains(FastStaContext& context) -> std::optional<std::string>
{
  const auto clear_clock_facts = [](FastStaNode& node) {
    const auto& facts = node.side();
    if (!facts.clock_name.empty() || !facts.clock_from_port.empty() || !facts.clock_to_port.empty()) {
      auto& side = node.editSide();
      side.clock_name.clear();
      side.clock_from_port.clear();
      side.clock_to_port.clear();
    }
    node.clock_edge_triggered = false;
  };
  if (!context.clock_domain_initialized) {
    for (FastStaNodeId id = 0U; id < context.nodes.size(); ++id) {
      const auto& node = context.nodes[id];
      const auto& facts = node.side();
      if (node.clock_edge_triggered || !facts.clock_name.empty() || !facts.clock_from_port.empty() || !facts.clock_to_port.empty()) {
        clear_clock_facts(context.editPreparedNode(id));
      }
    }
    context.initial_buffer_inputs = context.buffer_input_node_id_by_inst;
    context.initial_buffer_outputs = context.buffer_output_node_id_by_inst;
    context.clock_domain_initialized = true;
  }
  for (const auto& [id, state] : context.initial_clock_nodes) {
    auto& node = context.editPreparedNode(id);
    node.kind = state.first;
    node.domain = state.second;
    clear_clock_facts(node);
  }
  context.initial_clock_nodes.clear();
  for (const auto& [id, domain] : context.initial_clock_nets) {
    context.nets.at(id).domain = domain;
  }
  context.initial_clock_nets.clear();
  context.buffer_input_node_id_by_inst = context.initial_buffer_inputs;
  context.buffer_output_node_id_by_inst = context.initial_buffer_outputs;
  context.clock_source_node_ids.clear();
  std::vector<std::string> declared_clock(context.nodes.size());
  for (const auto& declaration : context.constraints.clocks) {
    for (const auto& target : declaration.targets) {
      bool found = false;
      for (FastStaNodeId node_id = 0U; node_id < context.nodes.size(); ++node_id) {
        const auto net_driver_target = target.kind != SdcObjectKind::kNet
                                       || std::ranges::any_of(context.nodes.at(node_id).output_net_ids,
                                                              [&](const auto net_id) -> bool { return target.name == context.nets.at(net_id).name; });
        if (!net_driver_target || !FastStaConstraints::matches(context, target, node_id)) {
          continue;
        }
        if (!declared_clock.at(node_id).empty() && declared_clock.at(node_id) != declaration.clock_name) {
          return "multiple_clocks_on_one_source:" + context.nodes.at(node_id).name;
        }
        declared_clock[node_id] = declaration.clock_name;
        if (declaration.kind == SdcClockDecl::Kind::kPrimary) {
          context.clock_source_node_ids.push_back(node_id);
        }
        found = true;
      }
      if (!found && !declaration.is_virtual && declaration.clock_name == context.clock_name && target.name == context.clock_net_name
          && context.source_node_id < context.nodes.size()) {
        // A clock sizing context intentionally omits the data-path timing
        // graph. Preserve the already identified physical source when the
        // source net is the declared clock target, so the clock-only context
        // uses the same SDC authority as its complete parent context.
        declared_clock[context.source_node_id] = declaration.clock_name;
        context.clock_source_node_ids.push_back(context.source_node_id);
        found = true;
      }
      if (!found && !declaration.is_virtual) {
        return "clock_target_unresolved:" + declaration.clock_name + ":" + target.name;
      }
    }
  }
  if (context.clock_source_node_ids.empty() && context.source_node_id < context.nodes.size()) {
    context.clock_source_node_ids.push_back(context.source_node_id);
  }
  std::ranges::sort(context.clock_source_node_ids);
  context.clock_source_node_ids.erase(std::ranges::unique(context.clock_source_node_ids).begin(), context.clock_source_node_ids.end());
  if (context.source_node_id == kInvalidFastStaNodeId && !context.clock_source_node_ids.empty()) {
    context.source_node_id = context.clock_source_node_ids.front();
    context.clock_name = declared_clock.at(context.source_node_id);
    const auto* declaration = FastStaConstraints::clock(context, context.clock_name);
    if (declaration != nullptr) {
      context.clock_period_ns = declaration->period_ns;
    }
  }
  std::vector<std::vector<std::size_t>> cell_arcs(context.nodes.size());
  std::vector<std::vector<std::size_t>> launch_arcs(context.nodes.size());
  for (std::size_t index = 0U; index < context.timing_launches.size(); ++index) {
    const auto& launch = context.timing_launches.at(index);
    if (launch.clock_node_id >= context.nodes.size() || launch.output_node_id >= context.nodes.size()) {
      return "clock_launch_node_out_of_range";
    }
    launch_arcs.at(launch.clock_node_id).push_back(index);
  }
  for (std::size_t arc_index = 0U; arc_index < context.timing_arcs.size(); ++arc_index) {
    const auto& arc = context.timing_arcs.at(arc_index);
    if (arc.from_node_id >= context.nodes.size() || arc.to_node_id >= context.nodes.size()) {
      return "clock_arc_node_out_of_range";
    }
    cell_arcs.at(arc.from_node_id).push_back(arc_index);
  }
  std::queue<FastStaNodeId> ready;
  std::vector<bool> clock_sources(context.nodes.size(), false);
  std::vector<bool> reached(context.nodes.size(), false);
  const auto seed = [&](FastStaNodeId node_id) -> void {
    clock_sources.at(node_id) = true;
    auto& node = context.nodes.at(node_id);
    node.clock_name = declared_clock.at(node_id).empty() ? context.clock_name : declared_clock.at(node_id);
    node.domain = FastStaNodeDomain::kClock;
    // A characterization topology deliberately starts at a buffer's input.
    // Only an explicit create_clock target cuts the upstream propagation arc.
    if (!declared_clock.at(node_id).empty()) {
      node.kind = FastStaNodeKind::kSource;
    }
    ready.push(node_id);
    reached.at(node_id) = true;
  };
  for (const auto node_id : context.clock_source_node_ids) {
    seed(node_id);
  }
  const auto reach = [&](FastStaNodeId node_id, const std::string& parent_clock) -> void {
    if (clock_sources.at(node_id)) {
      return;
    }
    auto& node = context.nodes.at(node_id);
    node.domain = FastStaNodeDomain::kClock;
    node.clock_name = declared_clock.at(node_id).empty() ? parent_clock : declared_clock.at(node_id);
    if (!reached.at(node_id)) {
      reached.at(node_id) = true;
      ready.push(node_id);
    }
  };
  const auto propagate = [&]() -> std::optional<std::string> {
    while (!ready.empty()) {
      const auto node_id = ready.front();
      ready.pop();
      auto& node = context.nodes.at(node_id);
      for (const auto net_id : node.output_net_ids) {
        auto& net = context.nets.at(net_id);
        net.domain = FastStaNetDomain::kClock;
        for (const auto load_id : net.load_node_ids) {
          reach(load_id, node.clock_name);
        }
      }
      for (const auto arc_index : cell_arcs.at(node_id)) {
        const auto& arc = context.timing_arcs.at(arc_index);
        if (clock_sources.at(arc.to_node_id)) {
          continue;
        }
        auto& output = context.nodes.at(arc.to_node_id);
        const auto& model = context.liberty_cell_by_master.at(arc.cell_master);
        const auto active = std::ranges::any_of(model.timing_arcs, [&](const auto& variant) -> bool {
          return variant.from_port == arc.from_port && variant.to_port == arc.to_port
                 && FastStaCondition::evaluate(variant.when, FastStaConstraints::caseLookup(context, output.inst_name)) != FastStaLogicValue::kZero;
        });
        if (!active && !model.clock_gate.has_value()) {
          continue;
        }
        const auto existing = context.buffer_input_node_id_by_inst.find(output.inst_name);
        if (existing != context.buffer_input_node_id_by_inst.end() && existing->second != node_id) {
          // The clock tree already decided which input this instance takes the clock from,
          // from the trace's own propagation arc: a clock gate, an IO pad, or a stage whose
          // select is not pinned. A second clock-capable input is the other side of that
          // same stage, not a second clock entering it.
          continue;
        }
        node.kind = FastStaNodeKind::kBufferInput;
        output.kind = FastStaNodeKind::kBufferOutput;
        context.buffer_input_node_id_by_inst[output.inst_name] = node_id;
        context.buffer_output_node_id_by_inst[output.inst_name] = arc.to_node_id;
        output.clock_from_port = arc.from_port;
        output.clock_to_port = arc.to_port;
        reach(arc.to_node_id, node.clock_name);
      }
      for (const auto launch_index : launch_arcs.at(node_id)) {
        const auto& launch = context.timing_launches.at(launch_index);
        if (declared_clock.at(launch.output_node_id).empty() || clock_sources.at(launch.output_node_id)) {
          continue;
        }
        const auto* declaration = FastStaConstraints::clock(context, declared_clock.at(launch.output_node_id));
        if (declaration != nullptr && declaration->combinational) {
          return "generated_combinational_clock_crosses_sequential_arc:" + declaration->clock_name;
        }
        auto& output = context.nodes.at(launch.output_node_id);
        node.kind = FastStaNodeKind::kBufferInput;
        output.kind = FastStaNodeKind::kBufferOutput;
        output.clock_from_port = launch.clock_port;
        output.clock_to_port = launch.output_port;
        output.clock_edge_triggered = true;
        output.clock_trigger_transition = launch.clock_transition;
        context.buffer_input_node_id_by_inst[output.inst_name] = node_id;
        context.buffer_output_node_id_by_inst[output.inst_name] = launch.output_node_id;
        reach(launch.output_node_id, node.clock_name);
      }
      if (node.kind == FastStaNodeKind::kBufferInput) {
        const auto output = context.buffer_output_node_id_by_inst.find(node.inst_name);
        if (output != context.buffer_output_node_id_by_inst.end() && !clock_sources.at(output->second)) {
          reach(output->second, node.clock_name);
        }
      }
    }
    return std::nullopt;
  };
  if (auto error = propagate(); error.has_value()) {
    return error;
  }
  std::vector<FastStaNodeId> promoted_generated_sources;
  for (const auto& declaration : context.constraints.clocks) {
    if (declaration.kind != SdcClockDecl::Kind::kGenerated) {
      continue;
    }
    for (FastStaNodeId node_id = 0U; node_id < declared_clock.size(); ++node_id) {
      if (declared_clock.at(node_id) != declaration.clock_name || reached.at(node_id)) {
        continue;
      }
      // A generated clock whose target is separated from its master by a black
      // box has no physical clock path to that target. Seed the declared target
      // itself so downstream physical clock tree nodes retain the generated
      // clock identity and timing.
      seed(node_id);
      context.clock_source_node_ids.push_back(node_id);
      promoted_generated_sources.push_back(node_id);
    }
  }
  if (!promoted_generated_sources.empty()) {
    std::ranges::sort(context.clock_source_node_ids);
    context.clock_source_node_ids.erase(std::ranges::unique(context.clock_source_node_ids).begin(), context.clock_source_node_ids.end());
    if (auto error = propagate(); error.has_value()) {
      return error;
    }
  }
  std::vector<std::vector<FastStaNodeId>> clock_edges(context.nodes.size());
  std::vector<std::size_t> indegree(context.nodes.size(), 0U);
  std::size_t clock_node_count = 0U;
  for (FastStaNodeId node_id = 0U; node_id < context.nodes.size(); ++node_id) {
    clock_edges.offsets[node_id] = clock_edges.edges.size();
    const auto& node = context.nodes.at(node_id);
    if (node.domain != FastStaNodeDomain::kClock) {
      continue;
    }
    ++clock_node_count;
    if (node.kind == FastStaNodeKind::kBufferInput) {
      const auto output = context.buffer_output_node_id_by_inst.find(node.inst_name);
      if (output != context.buffer_output_node_id_by_inst.end() && !clock_sources.at(output->second)) {
        clock_edges.at(node_id).push_back(output->second);
        ++indegree.at(output->second);
      }
    }
    for (const auto net_id : node.output_net_ids) {
      for (const auto load_id : context.netLoads(context.nets.at(net_id))) {
        if (clock_sources.at(load_id)) {
          continue;
        }
        clock_edges.edges.push_back(FastStaPointIndexOf(load_id));
        ++indegree.at(load_id);
      }
    }
  }
  for (FastStaNodeId node_id = 0U; node_id < context.nodes.size(); ++node_id) {
    if (context.nodes.at(node_id).domain == FastStaNodeDomain::kClock && indegree.at(node_id) == 0U) {
      ready.push(node_id);
    }
  }
  std::size_t visited = 0U;
  std::size_t visited_all = 0U;
  while (!ready.empty()) {
    const auto node_id = ready.front();
    ready.pop();
    ++visited_all;
    if (context.nodes.at(node_id).domain == FastStaNodeDomain::kClock) {
      ++visited;
    }
    for (const auto child : clock_edges.at(node_id)) {
      if (--indegree.at(child) == 0U) {
        ready.push(child);
      }
    }
  }
  if (visited == clock_node_count && visited_all != clock_node_count) {
    CTSLOG.info(Loc::current(), "FastSTA clock graph: clock_nodes=", clock_node_count, ", visited_all=", visited_all,
                ", ignored_non_clock_targets=", visited_all - clock_node_count, ".");
  }
  if (visited != clock_node_count) {
    std::vector<unsigned char> color(context.nodes.size(), 0U);
    std::vector<FastStaNodeId> parent(context.nodes.size(), kInvalidFastStaNodeId);
    std::vector<FastStaNodeId> cycle;
    for (FastStaNodeId start = 0U; start < context.nodes.size() && cycle.empty(); ++start) {
      if (context.nodes.at(start).domain != FastStaNodeDomain::kClock || indegree.at(start) == 0U || color.at(start) != 0U) {
        continue;
      }
      std::vector<std::pair<FastStaNodeId, std::size_t>> stack;
      color.at(start) = 1U;
      stack.emplace_back(start, 0U);
      while (!stack.empty() && cycle.empty()) {
        auto& [node_id, next_edge] = stack.back();
        const auto& edges = clock_edges.at(node_id);
        if (next_edge >= edges.size()) {
          color.at(node_id) = 2U;
          stack.pop_back();
          continue;
        }
        const auto child = edges.at(next_edge++);
        if (color.at(child) == 0U) {
          color.at(child) = 1U;
          parent.at(child) = node_id;
          stack.emplace_back(child, 0U);
          continue;
        }
        if (color.at(child) == 1U) {
          for (auto current = node_id; current != child; current = parent.at(current)) {
            cycle.push_back(current);
          }
          cycle.push_back(child);
          std::ranges::reverse(cycle);
        }
      }
    }
    if (!cycle.empty()) {
      std::string detail;
      for (const auto node_id : cycle) {
        const auto& node = context.nodes.at(node_id);
        if (!detail.empty()) {
          detail += " -> ";
        }
        detail += node.name + "[kind=" + std::to_string(static_cast<int>(node.kind)) + ",clock=" + node.clock_name
                  + ",indegree=" + std::to_string(indegree.at(node_id)) + "]";
      }
      CTSLOG.error(Loc::current(), "FastSTA clock cycle: ", detail, ".");
    } else {
      std::string residual;
      std::size_t residual_count = 0U;
      for (FastStaNodeId node_id = 0U; node_id < context.nodes.size(); ++node_id) {
        const auto& node = context.nodes.at(node_id);
        if (node.domain != FastStaNodeDomain::kClock || indegree.at(node_id) == 0U) {
          continue;
        }
        ++residual_count;
        if (residual_count > 16U) {
          continue;
        }
        if (!residual.empty()) {
          residual += " -> ";
        }
        residual += node.name + "[kind=" + std::to_string(static_cast<int>(node.kind)) + ",clock=" + node.clock_name
                    + ",indegree=" + std::to_string(indegree.at(node_id)) + ",outdegree=" + std::to_string(clock_edges.at(node_id).size()) + "]";
      }
      CTSLOG.error(Loc::current(), "FastSTA clock cycle details unavailable: clock_nodes=", clock_node_count, ", visited_clock=", visited,
                   ", visited_all=", visited_all, ", residual_clock_nodes=", residual_count, ", sample=", residual, ".");
    }
    return "clock_timing_graph_contains_cycle";
  }
  for (auto& declaration : context.constraints.clocks) {
    if (declaration.kind != SdcClockDecl::Kind::kGenerated) {
      continue;
    }
    std::string master;
    std::vector<FastStaNodeId> source_nodes;
    for (const auto& source : declaration.generated_sources) {
      for (FastStaNodeId node_id = 0U; node_id < context.nodes.size(); ++node_id) {
        const auto& node = context.nodes.at(node_id);
        if (node.side().clock_name.empty() || node.side().clock_name == declaration.clock_name
            || !FastStaConstraints::matches(context, source, node_id, node.side().clock_name)) {
          continue;
        }
        if (!master.empty() && master != node.side().clock_name) {
          return "generated_clock_master_ambiguous:" + declaration.clock_name;
        }
        master = node.side().clock_name;
        source_nodes.push_back(node_id);
      }
    }
    if (master.empty()) {
      return "generated_clock_source_unavailable:" + declaration.clock_name;
    }
    if (!declaration.master_clock_name.empty() && declaration.master_clock_name != master) {
      return "generated_clock_source_master_mismatch:" + declaration.clock_name;
    }
    std::vector<bool> source_reachable(context.nodes.size(), false);
    for (const auto source_node : source_nodes) {
      if (!source_reachable.at(source_node)) {
        source_reachable.at(source_node) = true;
        ready.push(source_node);
      }
    }
    while (!ready.empty()) {
      const auto node_id = ready.front();
      ready.pop();
      for (const auto child : clock_edges.at(node_id)) {
        if (!source_reachable.at(child)) {
          source_reachable.at(child) = true;
          ready.push(child);
        }
      }
    }
    for (const auto& [node_id, name] : declared_clock) {
      if (name == declaration.clock_name && !source_reachable.at(node_id)) {
        // The target cannot be reached from the source through the clock graph. That is
        // expected when a black box sits in between, as with a PLL output, and is not
        // evidence that the declaration is wrong: the waveform is resolved from the
        // declaration itself. Report it, and keep the source checks above fatal.
        CTSLOG.warn(Loc::current(), "FastSTA: generated clock \"", declaration.clock_name, "\" target \"", context.nodes.at(node_id).name(),
                    "\" is not reachable from its source through the clock graph; a black-box boundary is assumed.");
      }
    }
    declaration.master_clock_name = master;
  }
  SDCGeneratedClockResolver::resolve(context.constraints);
  for (const auto& declaration : context.constraints.clocks) {
    if (!declaration.period_resolved || !std::isfinite(declaration.period_ns) || declaration.period_ns <= 0.0 || !declaration.waveform_resolved
        || declaration.waveform_ns.size() != 2U) {
      return "clock_waveform_unresolved:" + declaration.clock_name;
    }
  }
  if (const auto* declaration = FastStaConstraints::clock(context, context.clock_name); declaration != nullptr) {
    context.clock_period_ns = declaration->period_ns;
  }
  return std::nullopt;
}

}  // namespace

auto FastStaConstraints::caseLookup(const FastStaContext& context, const std::string& inst_name) -> FastStaCondition::PinValueLookup
{
  if (context.case_values.empty()) {
    return [](const std::string&) -> std::optional<bool> { return std::nullopt; };
  }
  return [&context, inst_name](const std::string& port) -> std::optional<bool> {
    const auto name = inst_name.empty() ? port : inst_name + "/" + port;
    const auto found = context.case_values.find(name);
    return found == context.case_values.end() ? std::nullopt : std::optional<bool>{found->second};
  };
}

auto FastStaConstraints::gateActive(const FastStaContext& context, const std::string& inst_name, const FastStaClockGateModel& gate) -> FastStaLogicValue
{
  // A valid CK-to-ECK timing arc can be available even when Liberty omits the
  // Boolean/latch activity model. Keep timing propagation conservative instead
  // of rejecting a gate whose exact activity cannot be evaluated.
  if (gate.output_expression.empty() && !gate.clock_port.empty() && !gate.output_port.empty()) {
    return FastStaLogicValue::kUnknown;
  }
  if (gate.latch_based && (gate.state.empty() || gate.data_expression.empty() || gate.latch_enable_expression.empty())) {
    return FastStaLogicValue::kInvalid;
  }
  return FastStaCondition::isSensitized(expandedGateFunction(gate), gate.clock_port, caseLookup(context, inst_name));
}

auto FastStaConstraints::transitionMatches(SdcTransition selection, FastStaTransition transition) -> bool
{
  return selection == SdcTransition::kBoth || (selection == SdcTransition::kRise) == (transition == FastStaTransition::kRise);
}

auto FastStaConstraints::matches(const FastStaContext& context, const SdcObjectRef& object, FastStaNodeId node_id, const std::string& clock_name) -> bool
{
  if (object.kind == SdcObjectKind::kClock) {
    return !clock_name.empty() && (object.name == clock_name);
  }
  if (node_id >= context.nodes.size()) {
    return false;
  }
  const auto& node = context.nodes.at(node_id);
  if (object.kind == SdcObjectKind::kPort && !node.top_level) {
    return false;
  }
  if (object.kind == SdcObjectKind::kPin && node.top_level) {
    return false;
  }
  if (object.kind == SdcObjectKind::kNet) {
    if (node.incoming_net_id < context.nets.size() && (object.name == context.nets.at(node.incoming_net_id).name())) {
      return true;
    }
    return std::ranges::any_of(node.output_net_ids,
                               [&](auto net_id) -> bool { return net_id < context.nets.size() && (object.name == context.nets.at(net_id).name()); });
  }
  return node.name() == object.name;
}

auto FastStaConstraints::clock(const FastStaContext& context, const std::string& name) -> const SdcClockDecl*
{
  const auto found = std::ranges::find(context.constraints.clocks, name, &SdcClockDecl::clock_name);
  return found == context.constraints.clocks.end() ? nullptr : &*found;
}

auto FastStaConstraints::period(const FastStaContext& context, const std::string& name) -> double
{
  const auto* declaration = clock(context, name);
  return declaration == nullptr ? context.clock_period_ns : declaration->period_ns;
}

auto FastStaConstraints::isPropagated(const FastStaContext& context, const std::string& name) -> bool
{
  return context.propagate_all_clocks || context.constraints.clocks.empty()
         || std::ranges::any_of(context.constraints.propagated_clocks,
                                [&](const auto& object) -> bool { return matches(context, object, kInvalidFastStaNodeId, name); });
}

auto FastStaConstraints::phase(const FastStaContext& context, const std::string& name, FastStaTransition transition) -> double
{
  const auto* declaration = clock(context, name);
  if (declaration != nullptr && declaration->waveform_ns.size() >= 2U) {
    return declaration->waveform_ns.at(transition == FastStaTransition::kRise ? 0U : 1U);
  }
  return transition == FastStaTransition::kRise ? 0.0 : 0.5 * context.clock_period_ns;
}

auto FastStaConstraints::prepare(FastStaContext& context) -> std::optional<std::string>
{
  if (!context.constraints.ok()) {
    // Name the issue that actually rejected the constraints rather than relying on
    // `diagnostics` happening to hold fatal messages only.
    const auto& issues = context.constraints.issues;
    return "invalid_sdc_constraints:" + (issues.empty() ? std::string{"unspecified"} : issues.front().command + ":" + issues.front().detail);
  }
  for (const auto& clock : context.constraints.clocks) {
    if (clock.waveform_ns.size() > 2U) {
      return "unsupported_sdc_field:clock.waveform_ns:multiple_rise_fall_pairs";
    }
  }
  // Collection syntax is normalized before the timing graph exists. Resolve
  // identity here without requiring an eligible timing path through the object.
  if (auto error = validateConstraintObjects(context); error.has_value()) {
    return error;
  }
  if (auto error = resolveCaseValues(context); error.has_value()) {
    return error;
  }
  for (const auto& node : context.nodes) {
    const auto model = context.liberty_cell_by_master.find(node.cell_master);
    if (model == context.liberty_cell_by_master.end()) {
      continue;
    }
    const auto lookup = caseLookup(context, node.instName());
    for (const auto& arc : model->second.timing_arcs) {
      if (FastStaCondition::evaluate(arc.when, lookup) == FastStaLogicValue::kInvalid) {
        return "invalid_liberty_when:" + node.name();
      }
    }
    if (model->second.clock_gate && gateActive(context, node.instName(), *model->second.clock_gate) == FastStaLogicValue::kInvalid) {
      return "invalid_liberty_clock_gate:" + node.name();
    }
    return std::nullopt;
  };
  const auto workers = !omp_in_parallel() && context.nodes.size() >= 65536U ? static_cast<int>(context.worker_count) : 1;
  if (workers > 1) {
    std::vector<std::unordered_map<std::string_view, FastStaNodeId>> first_models(workers);
    std::vector<std::exception_ptr> errors(workers);
#pragma omp parallel for schedule(static) num_threads(workers)
    for (int shard = 0; shard < workers; ++shard) {
      try {
        const auto end = context.nodes.size() * (shard + 1U) / workers;
        for (FastStaNodeId id = context.nodes.size() * shard / workers; id < end; ++id) {
          first_models[shard].try_emplace(context.nodes[id].cellMaster(), id);
        }
      } catch (...) {
        errors[shard] = std::current_exception();
      }
    }
    std::unordered_set<std::string_view> seen;
    std::vector<FastStaNodeId> first_nodes;
    for (int shard = 0; shard < workers; ++shard) {
      if (errors[shard]) {
        std::rethrow_exception(errors[shard]);
      }
      for (const auto& [master, id] : first_models[shard]) {
        if (seen.insert(master).second) {
          first_nodes.push_back(id);
        }
      }
    }
    std::ranges::sort(first_nodes);
    for (const auto id : first_nodes) {
      if (auto error = validate_model(context.nodes[id])) {
        return error;
      }
    }
  } else {
    std::unordered_set<std::string_view> seen;
    for (const auto& node : context.nodes) {
      if (seen.insert(node.cellMaster()).second) {
        if (auto error = validate_model(node)) {
          return error;
        }
      }
    }
  }
  for (const auto& [node_id, caps] : context.unconstrained_io_caps) {
    auto& node = context.editPreparedNode(node_id);
    node.setInputCaps(caps);
    node.setInputCapPf(std::max({caps.at(0).at(0), caps.at(0).at(1), caps.at(1).at(0), caps.at(1).at(1)}));
  }
  if (auto error = resolveClockDomains(context); error.has_value()) {
    return error;
  }
  return std::nullopt;
}

}  // namespace icts

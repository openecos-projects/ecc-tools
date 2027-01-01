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
#include <compare>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <map>
#include <numeric>
#include <queue>
#include <ranges>
#include <span>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "FastSTAClockState.hh"
#include "FastSTAConstraintHelpers.hh"
#include "Logger.hh"
#include "SDCGeneratedClockResolver.hh"
#include "TimingConstraints.hh"
#include "liberty_model/FastSTACondition.hh"
#include "liberty_model/FastSTALibertyModel.hh"
namespace icts {
namespace {
auto ensureGraphNameIndexes(FastStaContext& context) -> void
{
  // Built contexts already maintain these indexes. Standalone graphs can
  // reach timing preparation with only the node and net vectors populated.
  if (!context.live_pins && context.node_id_by_name.size() < context.nodes.size()) {
    context.node_id_by_name.reserve(context.nodes.size());
    for (FastStaNodeId id = 0U; id < context.nodes.size(); ++id) {
      context.node_id_by_name.try_emplace(context.nodes.at(id).name(), id);
    }
  }
  if (!context.live_pins && context.net_id_by_name.size() < context.nets.size()) {
    context.net_id_by_name.reserve(context.nets.size());
    for (FastStaNetId id = 0U; id < context.nets.size(); ++id) {
      context.net_id_by_name.try_emplace(context.nets.at(id).name(), id);
    }
  }
}
auto containsConstraintObject(const FastStaContext& context, const SdcObjectRef& object) -> bool
{
  if (object.kind == SdcObjectKind::kClock)
    return std::ranges::any_of(context.constraints.clocks, [&](const auto& clock) -> bool { return clock.clock_name == object.name; });
  if (object.kind == SdcObjectKind::kNet)
    return context.findNetId(object.name) != kInvalidFastStaNetId;
  return FastStaConstraints::matches(context, object, context.findNodeId(object.name));
}
auto validateConstraintObjects(const FastStaContext& context) -> std::optional<std::string>
{
  std::unordered_set<std::string_view> declarations;
  declarations.reserve(context.constraints.clocks.size());
  for (const auto& declaration : context.constraints.clocks) {
    declarations.insert(declaration.clock_name);
  }
  std::optional<std::string> failure;
  const auto validate = [&](const std::vector<SdcObjectRef>& objects, std::string_view command, std::string_view field) -> void {
    if (failure.has_value()) {
      return;
    }
    for (const auto& object : objects) {
      const bool found = object.kind == SdcObjectKind::kClock
                             ? !object.name.empty() && (declarations.empty() ? object.name == context.clock_name : declarations.contains(object.name))
                             : containsConstraintObject(context, object);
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
auto resolveCaseValues(FastStaContext& context, const FastStaContext* complete_source) -> std::optional<std::string>
{
  // Values outside a physical clock projection are already resolved by the
  // unchanged complete SDC/data graph (for example a mux's static select pin).
  // Recompute every pin inside the edited projection from its actual topology.
  context.case_values = complete_source == nullptr ? std::unordered_map<std::string, bool>{} : complete_source->case_values;
  for (FastStaNodeId id = 0U; id < context.nodes.size(); ++id) {
    const auto& node = context.nodes[id];
    if (!context.case_values.empty()) {
      context.case_values.erase(node.name());
    }
    if (node.case_value.has_value() || node.clock_inactive) {
      auto& edited = context.editPreparedNode(id);
      edited.case_value.reset();
      edited.clock_inactive = false;
    }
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
      if (!found && (complete_source == nullptr || !containsConstraintObject(*complete_source, object))) {
        return "case_analysis_object_unresolved:" + object.name;
      }
    }
  }
  // A Boolean fact can become known only once. Propagate that fact along its
  // wires and reevaluate functions of the same cell instead of rescanning the
  // entire placed graph until a long control chain happens to settle.
  std::vector<FastStaPointIndex> first_net(context.nodes.size(), kInvalidFastStaPointIndex);
  std::vector<FastStaPointIndex> next_net(context.nets.size(), kInvalidFastStaPointIndex);
  for (auto id = context.nets.size(); id > 0U; --id) {
    const auto net_id = id - 1U;
    const auto& net = context.nets.at(net_id);
    if (net.domain == FastStaNetDomain::kAbsorbed) {
      continue;
    }
    if (net.driver_node_id >= context.nodes.size())
      return "case_net_driver_unavailable:" + net.name();
    next_net.at(net_id) = first_net.at(net.driver_node_id);
    first_net.at(net.driver_node_id) = FastStaPointIndexOf(net_id);
  }
  std::optional<std::unordered_map<std::string_view, std::vector<FastStaNodeId>>> functions;
  const auto function_pins = [&](const std::string& instance) -> std::span<const FastStaNodeId> {
    if (!functions) {
      // Only a newly known value can revisit another pin on its instance.
      // Build the dependency index on the first such event, in node order.
      functions.emplace();
      for (FastStaNodeId id = 0U; id < context.nodes.size(); ++id) {
        const auto& node = context.nodes[id];
        if (!node.logicFunction().empty() || !node.threeStateFunction().empty()) {
          (*functions)[node.instName()].push_back(id);
        }
      }
    }
    const auto found = functions->find(instance);
    return found == functions->end() ? std::span<const FastStaNodeId>{} : std::span<const FastStaNodeId>(found->second);
  };
  std::queue<FastStaNodeId> ready;
  std::vector<bool> pending(context.nodes.size(), false);
  const auto enqueue = [&](FastStaNodeId id) -> void {
    if (!pending.at(id)) {
      pending.at(id) = true;
      ready.push(id);
    }
  };
  for (FastStaNodeId id = 0U; id < context.nodes.size(); ++id) {
    const auto& node = context.nodes.at(id);
    // Evaluate initially even with no known input, since a function can be a
    // constant or a tautology. Later evaluations are dependency driven.
    if (node.case_value.has_value() || !node.logicFunction().empty())
      enqueue(id);
  }
  std::unordered_map<const std::string*, const FastStaClockGateModel*> source_gates;
  const auto clock_gate = [&](const FastStaNode& node) -> const FastStaClockGateModel* {
    const auto& master = node.cellMaster();
    const auto find_gate = [&]() -> const FastStaClockGateModel* {
      const auto cell = context.liberty_cell_by_master.find(master);
      return cell != context.liberty_cell_by_master.end() && cell->second.clock_gate ? &*cell->second.clock_gate : nullptr;
    };
    if (node.source_model == nullptr || node.hasSide()) {
      return find_gate();
    }
    // Unmodified live pin models share the interned master name.
    const auto [entry, inserted] = source_gates.try_emplace(&master);
    if (inserted) {
      entry->second = find_gate();
    }
    return entry->second;
  };
  while (!ready.empty()) {
    const auto id = ready.front();
    ready.pop();
    pending.at(id) = false;
    auto& node = context.nodes.at(id);
    if (!node.threeStateFunction().empty() && evaluate(node, node.threeStateFunction()) == FastStaLogicValue::kInvalid) {
      return "invalid_liberty_three_state:" + node.name() + ":" + node.threeStateFunction();
    }
    if (!node.case_value.has_value() && !node.logicFunction().empty()) {
      // Matching iSTA LogicSimulator: an output/inout with a three_state
      // attribute does not internally drive a constant unless three_state is
      // known false (0); unknown or disabled (1) leaves the pin undriven by function.
      const bool driver_enabled = node.threeStateFunction().empty() || evaluate(node, node.threeStateFunction()) == FastStaLogicValue::kZero;
      if (driver_enabled) {
        const auto* expression = &node.logicFunction();
        std::string expanded;
        if (const auto* gate = clock_gate(node); gate && gate->output_port == node.portName() && (!gate->latch_based || !gate->data_expression.empty())) {
          expanded = expandedGateFunction(*gate);
          expression = &expanded;
        }
        const auto value = evaluate(node, *expression);
        if (value == FastStaLogicValue::kInvalid)
          return "invalid_liberty_function:" + node.name() + ":" + *expression;
        if (value == FastStaLogicValue::kZero || value == FastStaLogicValue::kOne) {
          context.editPreparedNode(id).case_value = value == FastStaLogicValue::kOne;
          context.case_values[node.name()] = *node.case_value;
        }
      }
    }
    if (!node.case_value.has_value())
      continue;
    for (auto net_id = first_net.at(id); net_id != kInvalidFastStaPointIndex; net_id = next_net.at(net_id)) {
      for (const auto load_id : context.netLoads(context.nets.at(net_id))) {
        auto& load = context.nodes.at(load_id);
        if (load.case_value.has_value() && load.case_value != node.case_value)
          return "conflicting_case_connectivity:" + load.name();
        if (!load.case_value.has_value()) {
          context.editPreparedNode(load_id).case_value = node.case_value;
          context.case_values[load.name()] = *node.case_value;
          enqueue(load_id);
        }
      }
    }
    for (const auto output : function_pins(node.instName())) {
      if (!context.nodes.at(output).case_value.has_value()) {
        enqueue(output);
      }
    }
  }
  return std::nullopt;
}
auto resetClockDomainState(FastStaContext& context) -> void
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
  context.clock_cell_inputs_by_output.clear();
  context.clock_cell_output_by_input.clear();
  context.clock_source_node_ids.clear();
  context.clock_tags_by_node.clear();
  context.has_resident_owned_clock_nodes = false;
  context.has_reconvergent_clock_cells = false;
  context.active_clock_scope_index.reset();
  for (auto& scope : context.clock_scopes) {
    scope.query_index_valid = false;
    scope.has_resident_owned_nodes = false;
  }
}
using DeclaredClocks = std::map<FastStaNodeId, std::string>;
using ClockAdjacency = FastStaLogicAdjacency<FastStaPointIndex>;
auto declaredClock(const DeclaredClocks& declarations, FastStaNodeId id) -> const std::string&
{
  static const std::string empty;
  const auto declaration = declarations.find(id);
  return declaration == declarations.end() ? empty : declaration->second;
}
auto buildClockAdjacency(std::size_t nodes, const auto& visit_edges) -> ClockAdjacency
{
  ClockAdjacency result;
  result.offsets.resize(nodes + 1U);
  visit_edges([&](FastStaNodeId from, std::size_t) { ++result.offsets[from + 1U]; });
  std::partial_sum(result.offsets.begin(), result.offsets.end(), result.offsets.begin());
  result.edges.resize(result.offsets.back());
  // Fill from row starts, then restore the offsets from the row ends.
  visit_edges([&](FastStaNodeId from, std::size_t to) { result.edges[result.offsets[from]++] = FastStaPointIndexOf(to); });
  std::move_backward(result.offsets.begin(), std::prev(result.offsets.end()), result.offsets.end());
  result.offsets.front() = 0U;
  return result;
}
auto appendClockTag(FastStaContext& context, DeclaredClocks& declared_clock, FastStaNodeId node_id, std::string_view clock_name, bool source) -> void
{
  auto& tags = context.clock_tags_by_node[node_id];
  if (std::ranges::find(tags, clock_name) == tags.end()) {
    tags.emplace_back(clock_name);
  }
  if (declaredClock(declared_clock, node_id).empty()) {
    declared_clock[node_id] = clock_name;
  }
  if (source) {
    context.clock_source_node_ids.push_back(node_id);
  }
}

auto resolveDeclaredTarget(const FastStaContext& context, const SdcObjectRef& target) -> FastStaNodeId
{
  if (target.kind == SdcObjectKind::kNet) {
    const auto net = context.findNetId(target.name);
    return net == kInvalidFastStaNetId ? kInvalidFastStaNodeId : context.nets.at(net).driver_node_id;
  }
  const auto node = context.findNodeId(target.name);
  return FastStaConstraints::matches(context, target, node) ? node : kInvalidFastStaNodeId;
}

auto bindDeclaredTarget(FastStaContext& context, const FastStaContext* complete_source, DeclaredClocks& declared_clock, const SdcClockDecl& declaration,
                        const SdcObjectRef& target) -> std::optional<std::string>
{
  const auto node_id = resolveDeclaredTarget(context, target);
  if (node_id < context.nodes.size()) {
    appendClockTag(context, declared_clock, node_id, declaration.clock_name, declaration.kind == SdcClockDecl::Kind::kPrimary);
    return std::nullopt;
  }
  if (!declaration.is_virtual && declaration.clock_name == context.clock_name && target.name == context.clock_net_name
      && context.source_node_id < context.nodes.size()) {
    appendClockTag(context, declared_clock, context.source_node_id, declaration.clock_name, true);
    return std::nullopt;
  }
  if (!declaration.is_virtual) {
    for (const auto& scope : context.clock_scopes) {
      if (declaration.clock_name != scope.clock_name || target.name != scope.clock_net_name || scope.source_node_id >= context.nodes.size()) {
        continue;
      }
      appendClockTag(context, declared_clock, scope.source_node_id, declaration.clock_name, true);
      return std::nullopt;
    }
  }
  if (!declaration.is_virtual && (complete_source == nullptr || !containsConstraintObject(*complete_source, target))) {
    return "clock_target_unresolved:" + declaration.clock_name + ":" + target.name;
  }
  return std::nullopt;
}

auto bindDeclaredClockTargets(FastStaContext& context, const FastStaContext* complete_source, DeclaredClocks& declared_clock) -> std::optional<std::string>
{
  for (const auto& declaration : context.constraints.clocks) {
    for (const auto& target : declaration.targets) {
      const auto error = bindDeclaredTarget(context, complete_source, declared_clock, declaration, target);
      if (error.has_value()) {
        return error;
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
    context.clock_name = declaredClock(declared_clock, context.source_node_id);
    if (const auto* declaration = FastStaConstraints::clock(context, context.clock_name); declaration != nullptr) {
      context.clock_period_ns = declaration->period_ns;
    }
  }
  return std::nullopt;
}
auto recordClockCellArc(FastStaContext& context, FastStaNodeId input_id, FastStaNodeId output_id, const std::string& from_port, const std::string& to_port,
                        bool edge_triggered, FastStaTransition trigger_transition) -> void
{
  auto& arcs = context.clock_cell_inputs_by_output[output_id];
  const auto existing_arc = std::ranges::find(arcs, input_id, &FastStaClockCellArc::input_node_id);
  if (existing_arc == arcs.end()) {
    arcs.push_back(FastStaClockCellArc{
        .input_node_id = input_id,
        .from_port = from_port,
        .to_port = to_port,
        .edge_triggered = edge_triggered,
        .trigger_transition = trigger_transition,
    });
  } else if (existing_arc->from_port.empty() && !from_port.empty()) {
    existing_arc->from_port = from_port;
    existing_arc->to_port = to_port;
    existing_arc->edge_triggered = edge_triggered;
    existing_arc->trigger_transition = trigger_transition;
  }
  auto& outputs = context.clock_cell_output_by_input[input_id];
  if (std::ranges::find(outputs, output_id) == outputs.end()) {
    outputs.push_back(output_id);
  }
}
auto findClockCellOutput(const FastStaContext& context, FastStaNodeId input_id, const FastStaNode& input_node) -> FastStaNodeId
{
  if (const auto direct = context.clock_cell_output_by_input.find(input_id); direct != context.clock_cell_output_by_input.end()) {
    return direct->second.empty() ? kInvalidFastStaNodeId : direct->second.front();
  }
  // Only the pre-bound input may use the implicit arc. Other inputs need an
  // explicit enabled arc in the same clock domain.
  const auto primary = context.buffer_input_node_id_by_inst.find(input_node.instName());
  if (primary != context.buffer_input_node_id_by_inst.end() && primary->second != input_id) {
    return kInvalidFastStaNodeId;
  }
  if (const auto fallback = context.buffer_output_node_id_by_inst.find(input_node.instName()); fallback != context.buffer_output_node_id_by_inst.end()) {
    return fallback->second;
  }
  return kInvalidFastStaNodeId;
}
auto mergeSourceLibertyCell(const FastStaLibertyCell& source, FastStaContext& context) -> void
{
  auto [iter, inserted] = context.liberty_cell_by_master.try_emplace(source.cell_master, source);
  if (inserted) {
    return;
  }
  auto& target = iter->second;
  for (const auto& arc : source.timing_arcs) {
    const auto exists = std::ranges::find_if(target.timing_arcs, [&](const auto& current) -> bool {
      return current.from_port == arc.from_port && current.to_port == arc.to_port && current.edge_triggered == arc.edge_triggered
             && current.trigger_transition == arc.trigger_transition && current.variant_index == arc.variant_index
             && current.positive_unate == arc.positive_unate && current.negative_unate == arc.negative_unate && current.conditional == arc.conditional
             && current.library_name == arc.library_name;
    });
    if (exists == target.timing_arcs.end()) {
      target.timing_arcs.push_back(arc);
    }
  }
}
auto copyCompleteSourceClockArcs(FastStaContext& context, const FastStaContext& complete_source) -> void
{
  for (const auto& [src_out_id, src_arcs] : complete_source.clock_cell_inputs_by_output) {
    if (src_out_id >= complete_source.nodes.size()) {
      continue;
    }
    const auto& src_out = complete_source.nodes.at(src_out_id);
    const auto dst_out_it = context.node_id_by_name.find(src_out.name());
    if (dst_out_it == context.node_id_by_name.end() || context.nodes.at(dst_out_it->second).cellMaster() != src_out.cellMaster()) {
      continue;
    }
    auto& dst_out = context.editClockDomainNode(dst_out_it->second);
    const auto existing_in = context.buffer_input_node_id_by_inst.find(dst_out.instName());
    const bool has_existing_in = existing_in != context.buffer_input_node_id_by_inst.end();
    std::optional<FastStaNodeId> first_copied_in;
    std::string first_from_port;
    std::string first_to_port;
    bool existing_in_copied = false;
    for (const auto& arc : src_arcs) {
      if (arc.input_node_id >= complete_source.nodes.size()) {
        continue;
      }
      const auto& src_in = complete_source.nodes.at(arc.input_node_id);
      const auto dst_in_it = context.node_id_by_name.find(src_in.name());
      if (dst_in_it == context.node_id_by_name.end() || context.nodes.at(dst_in_it->second).instName() != dst_out.instName()) {
        continue;
      }
      if (!first_copied_in.has_value()) {
        first_copied_in = dst_in_it->second;
        first_from_port = arc.from_port;
        first_to_port = arc.to_port;
      }
      if (has_existing_in && existing_in->second == dst_in_it->second) {
        existing_in_copied = true;
      }
      auto& dst_in = context.editClockDomainNode(dst_in_it->second);
      dst_in.kind = FastStaNodeKind::kBufferInput;
      dst_in.input = true;
      dst_in.inout = src_in.inout;
      dst_in.setPortName(src_in.portName());
      if (!dst_in.input_cap_profile_available && src_in.input_cap_profile_available) {
        dst_in.setInputCapPf(src_in.inputCapPf());
        dst_in.setInputCaps(src_in.inputCaps());
        dst_in.input_cap_profile_available = true;
      }
      if ((dst_in.slew_limit_from_master || dst_in.maxSlewNs() <= 0.0) && src_in.maxSlewNs() > 0.0) {
        dst_in.setUniformSlewLimit(src_in.maxSlewNs(), src_in.slew_limit_from_master);
      }
      dst_out.kind = FastStaNodeKind::kBufferOutput;
      dst_out.clock_edge_triggered = dst_out.clock_edge_triggered || arc.edge_triggered;
      if (arc.edge_triggered) {
        dst_out.clock_trigger_transition = arc.trigger_transition;
      }
      if (dst_out.side().clock_from_port.empty()) {
        dst_out.editSide().clock_from_port = arc.from_port;
        dst_out.editSide().clock_to_port = arc.to_port;
      }
      recordClockCellArc(context, dst_in_it->second, dst_out_it->second, arc.from_port, arc.to_port, arc.edge_triggered, arc.trigger_transition);
    }
    if (first_copied_in.has_value()) {
      dst_out.output = true;
      dst_out.inout = src_out.inout;
      dst_out.setPortName(src_out.portName());
      if (!src_out.logicFunction().empty() && dst_out.logicFunction().empty()) {
        dst_out.setLogicFunction(src_out.logicFunction());
      }
      if (!src_out.threeStateFunction().empty() && dst_out.threeStateFunction().empty()) {
        dst_out.setThreeStateFunction(src_out.threeStateFunction());
      }
      if (!dst_out.cellMaster().empty()) {
        if (const auto model = complete_source.liberty_cell_by_master.find(dst_out.cellMaster()); model != complete_source.liberty_cell_by_master.end()) {
          mergeSourceLibertyCell(model->second, context);
        }
      }
      if (!dst_out.instName().empty()) {
        context.buffer_output_node_id_by_inst.try_emplace(dst_out.instName(), dst_out_it->second);
        if (has_existing_in && !existing_in_copied) {
          if (existing_in->second < context.nodes.size()) {
            auto& stale = context.nodes.at(existing_in->second);
            if (stale.kind == FastStaNodeKind::kBufferInput && !context.clock_cell_output_by_input.contains(existing_in->second)) {
              context.editClockDomainNode(existing_in->second).kind = FastStaNodeKind::kSink;
            }
          }
          context.buffer_input_node_id_by_inst[dst_out.instName()] = *first_copied_in;
          dst_out.editSide().clock_from_port = first_from_port;
          dst_out.editSide().clock_to_port = first_to_port;
        } else if (!has_existing_in) {
          context.buffer_input_node_id_by_inst.try_emplace(dst_out.instName(), *first_copied_in);
        }
      }
    }
  }
}
auto seedClockSourceNode(FastStaContext& context, const DeclaredClocks& declared_clock, std::vector<bool>& clock_sources, std::vector<bool>& reached,
                         FastStaNodeId node_id) -> void
{
  clock_sources.at(node_id) = true;
  auto& node = context.editClockDomainNode(node_id);
  node.editSide().clock_name = declaredClock(declared_clock, node_id).empty() ? context.clock_name : declaredClock(declared_clock, node_id);
  node.domain = FastStaNodeDomain::kClock;
  // A characterization topology deliberately starts at a buffer's input.
  // Only an explicit create_clock target cuts the upstream propagation arc.
  if (!declaredClock(declared_clock, node_id).empty()) {
    node.kind = FastStaNodeKind::kSource;
  }
  reached.at(node_id) = true;
}
auto reachClockNode(FastStaContext& context, const DeclaredClocks& declared_clock, const std::vector<bool>& clock_sources, std::vector<bool>& reached,
                    std::queue<FastStaNodeId>& ready, FastStaNodeId node_id, const std::string& parent_clock) -> void
{
  if (clock_sources.at(node_id)) {
    return;
  }
  auto& node = context.editClockDomainNode(node_id);
  node.domain = FastStaNodeDomain::kClock;
  node.editSide().clock_name = declaredClock(declared_clock, node_id).empty() ? parent_clock : declaredClock(declared_clock, node_id);
  if (!reached.at(node_id)) {
    reached.at(node_id) = true;
    ready.push(node_id);
  }
}

struct DeferredClockArc
{
  std::string clock_name;
  std::string node_name;
  FastStaNodeId node_id;
  FastStaPointIndex arc_index;
  auto operator<=>(const DeferredClockArc&) const = default;
};

struct ClockWork
{
  std::queue<FastStaNodeId> ready;
  // Unique by input and arc, ordered for deterministic fallback if the traced input stays unreachable.
  std::map<DeferredClockArc, FastStaNodeId> deferred_reconvergent;
};

auto connectClockCellArc(FastStaContext& context, const DeclaredClocks& declared_clock, const std::vector<bool>& clock_sources, std::vector<bool>& reached,
                         ClockWork& work, const FastStaTimingArc& arc, FastStaNodeId primary_id) -> void
{
  auto& node = context.editClockDomainNode(arc.from_node_id);
  auto& output = context.editClockDomainNode(arc.to_node_id);
  node.kind = FastStaNodeKind::kBufferInput;
  output.kind = FastStaNodeKind::kBufferOutput;
  if (primary_id == arc.from_node_id) {
    context.buffer_input_node_id_by_inst[output.instName()] = primary_id;
    context.buffer_output_node_id_by_inst[output.instName()] = arc.to_node_id;
    output.editSide().clock_from_port = context.symbol(arc.from_port);
    output.editSide().clock_to_port = context.symbol(arc.to_port);
  } else {
    const auto& from = output.side().clock_from_port.empty() ? context.nodes.at(primary_id).portName() : output.side().clock_from_port;
    const auto& to = output.side().clock_to_port.empty() ? context.symbol(arc.to_port) : output.side().clock_to_port;
    recordClockCellArc(context, primary_id, arc.to_node_id, from, to, output.clock_edge_triggered, output.clock_trigger_transition);
  }
  recordClockCellArc(context, arc.from_node_id, arc.to_node_id, context.symbol(arc.from_port), context.symbol(arc.to_port), false, FastStaTransition::kRise);
  reachClockNode(context, declared_clock, clock_sources, reached, work.ready, arc.to_node_id, node.side().clock_name);
}

auto promoteDeferredClockArcs(FastStaContext& context, const DeclaredClocks& declared_clock, const std::vector<bool>& clock_sources,
                              std::vector<bool>& reached, ClockWork& work, bool allow_unreached) -> void
{
  std::string fallback_clock;
  std::erase_if(work.deferred_reconvergent, [&](const auto& pending) {
    const auto& [entry, existing_id] = pending;
    const auto& arc = context.logicGraph().arcs.at(entry.arc_index);
    const auto& clock = context.nodes.at(entry.node_id).side().clock_name;
    const auto& output = context.nodes.at(arc.to_node_id);
    if (clock_sources.at(arc.to_node_id) || (!output.side().clock_name.empty() && output.side().clock_name != clock)) {
      return true;
    }
    auto primary = context.buffer_input_node_id_by_inst.at(output.instName());
    if (primary == existing_id && !reached.at(existing_id)) {
      // Let each fallback clock reach downstream MUXes before starting the next one.
      if (!allow_unreached || (!fallback_clock.empty() && fallback_clock != clock)) {
        return false;
      }
      fallback_clock = clock;
      context.editClockDomainNode(existing_id).kind = FastStaNodeKind::kSink;
      primary = entry.node_id;
    }
    const auto& primary_clock = context.nodes.at(primary).side().clock_name;
    if (!primary_clock.empty() && primary_clock == clock) {
      connectClockCellArc(context, declared_clock, clock_sources, reached, work, arc, primary);
    }
    return true;
  });
}

auto propagateClockCellArcs(FastStaContext& context, const DeclaredClocks& declared_clock, const ClockAdjacency& cell_arcs,
                            const std::vector<bool>& clock_sources, std::vector<bool>& reached, ClockWork& work, FastStaNodeId node_id,
                            const FastStaNode& node) -> void
{
  for (const auto arc_index : cell_arcs.at(node_id)) {
    const auto& arc = context.logicGraph().arcs.at(arc_index);
    if (clock_sources.at(arc.to_node_id)) {
      continue;
    }
    const auto& output = context.nodes.at(arc.to_node_id);
    const auto& model = context.liberty_cell_by_master.at(context.symbol(arc.cell_master));
    const auto lookup = FastStaConstraints::caseLookup(context, output.instName());
    if (!output.threeStateFunction().empty() && FastStaCondition::evaluate(output.threeStateFunction(), lookup) == FastStaLogicValue::kOne) {
      continue;
    }
    const auto arc_enabled = [&](const std::string& from_port, const std::string& to_port) -> bool {
      if (model.clock_gate.has_value()) {
        return true;
      }
      const auto variant_enabled = [&](const auto& variant) -> bool {
        return variant.from_port == from_port && variant.to_port == to_port && FastStaCondition::evaluate(variant.when, lookup) != FastStaLogicValue::kZero;
      };
      const bool active = model.timing_arcs.empty() ? variant_enabled(model.timing_arc) : std::ranges::any_of(model.timing_arcs, variant_enabled);
      if (!active) {
        return false;
      }
      return output.logicFunction().empty() || FastStaCondition::isSensitized(output.logicFunction(), from_port, lookup) != FastStaLogicValue::kZero;
    };
    if (!arc_enabled(context.symbol(arc.from_port), context.symbol(arc.to_port))) {
      continue;
    }
    const auto existing = context.buffer_input_node_id_by_inst.find(output.instName());
    if (existing != context.buffer_input_node_id_by_inst.end() && existing->second != node_id) {
      const auto existing_output = context.buffer_output_node_id_by_inst.find(output.instName());
      const bool valid_existing = existing->second < context.nodes.size() && existing_output != context.buffer_output_node_id_by_inst.end()
                                  && existing_output->second == arc.to_node_id;
      if (!valid_existing || model.clock_gate.has_value() || output.clock_edge_triggered) {
        continue;
      }
      const auto& existing_input = context.nodes.at(existing->second);
      const auto& primary_from = output.side().clock_from_port.empty() ? existing_input.portName() : output.side().clock_from_port;
      const auto& primary_to = output.side().clock_to_port.empty() ? context.symbol(arc.to_port) : output.side().clock_to_port;
      if (arc_enabled(primary_from, primary_to)) {
        if (node.side().clock_name.empty() || (!output.side().clock_name.empty() && output.side().clock_name != node.side().clock_name)
            || context.symbol(arc.from_port) == existing_input.portName()) {
          continue;
        }
        // An unvisited pre-bound input may belong to a later clock group.
        const auto& primary_clock = existing_input.side().clock_name;
        if (primary_clock.empty()) {
          work.deferred_reconvergent.try_emplace(DeferredClockArc{node.side().clock_name, node.name(), node_id, arc_index}, existing->second);
        } else if (primary_clock == node.side().clock_name) {
          connectClockCellArc(context, declared_clock, clock_sources, reached, work, arc, existing->second);
        }
        continue;
      }
      if (!context.clock_cell_output_by_input.contains(existing->second) && context.nodes.at(existing->second).kind == FastStaNodeKind::kBufferInput) {
        context.editClockDomainNode(existing->second).kind = FastStaNodeKind::kSink;
      }
    }
    connectClockCellArc(context, declared_clock, clock_sources, reached, work, arc, node_id);
  }
}
auto propagateClockGraph(FastStaContext& context, const DeclaredClocks& declared_clock, const ClockAdjacency& cell_arcs, const ClockAdjacency& launch_arcs,
                         const std::vector<bool>& clock_sources, std::vector<bool>& reached, ClockWork& work) -> std::optional<std::string>
{
  auto& ready = work.ready;
  while (!ready.empty()) {
    const auto node_id = ready.front();
    ready.pop();
    auto& node = context.editClockDomainNode(node_id);
    for (const auto net_id : node.output_net_ids) {
      auto& net = context.nets.at(net_id);
      if (net.domain != FastStaNetDomain::kClock) {
        context.initial_clock_nets.try_emplace(net_id, net.domain);
        net.domain = FastStaNetDomain::kClock;
      }
      for (const auto load_id : context.netLoads(net)) {
        reachClockNode(context, declared_clock, clock_sources, reached, ready, load_id, node.side().clock_name);
      }
    }
    propagateClockCellArcs(context, declared_clock, cell_arcs, clock_sources, reached, work, node_id, node);
    for (const auto launch_index : launch_arcs.at(node_id)) {
      const auto& launch = context.logicGraph().launches.at(launch_index);
      if (declaredClock(declared_clock, launch.output_node_id).empty() || clock_sources.at(launch.output_node_id)) {
        continue;
      }
      const auto* declaration = FastStaConstraints::clock(context, declaredClock(declared_clock, launch.output_node_id));
      if (declaration != nullptr && declaration->combinational) {
        return "generated_combinational_clock_crosses_sequential_arc:" + declaration->clock_name;
      }
      auto& output = context.editClockDomainNode(launch.output_node_id);
      node.kind = FastStaNodeKind::kBufferInput;
      output.kind = FastStaNodeKind::kBufferOutput;
      output.editSide().clock_from_port = context.symbol(launch.clock_port);
      output.editSide().clock_to_port = context.symbol(launch.output_port);
      output.clock_edge_triggered = true;
      output.clock_trigger_transition = launch.clock_transition;
      context.buffer_input_node_id_by_inst[output.instName()] = node_id;
      context.buffer_output_node_id_by_inst[output.instName()] = launch.output_node_id;
      recordClockCellArc(context, node_id, launch.output_node_id, context.symbol(launch.clock_port), context.symbol(launch.output_port), true,
                         launch.clock_transition);
      reachClockNode(context, declared_clock, clock_sources, reached, ready, launch.output_node_id, node.side().clock_name);
    }
    // An implicit pre-bound arc must not bypass case analysis on a modeled cell.
    if (node.kind == FastStaNodeKind::kBufferInput && (cell_arcs.at(node_id).empty() || context.clock_cell_output_by_input.contains(node_id))) {
      const auto output_id = findClockCellOutput(context, node_id, node);
      if (output_id < context.nodes.size() && !clock_sources.at(output_id)) {
        reachClockNode(context, declared_clock, clock_sources, reached, ready, output_id, node.side().clock_name);
      }
    }
  }
  return std::nullopt;
}
auto reportClockCycleDiagnostic(const FastStaContext& context, const ClockAdjacency& clock_edges, const std::vector<std::size_t>& indegree,
                                std::size_t clock_node_count, std::size_t visited, std::size_t visited_all) -> void
{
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
      const auto child = edges[next_edge++];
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
      detail += node.name() + "[kind=" + std::to_string(static_cast<int>(node.kind)) + ",clock=" + node.side().clock_name
                + ",indegree=" + std::to_string(indegree.at(node_id)) + "]";
    }
    CTSLOG.warn(Loc::current(), "FastSTA clock cycle: ", detail, ".");
    return;
  }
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
    residual += node.name() + "[kind=" + std::to_string(static_cast<int>(node.kind)) + ",clock=" + node.side().clock_name
                + ",indegree=" + std::to_string(indegree.at(node_id)) + ",outdegree=" + std::to_string(clock_edges.at(node_id).size()) + "]";
  }
  CTSLOG.warn(Loc::current(), "FastSTA clock cycle details unavailable: clock_nodes=", clock_node_count, ", visited_clock=", visited,
              ", visited_all=", visited_all, ", residual_clock_nodes=", residual_count, ", sample=", residual, ".");
}
auto buildAndValidateClockGraph(const FastStaContext& context, const std::vector<bool>& clock_sources, ClockAdjacency& clock_edges)
    -> std::optional<std::string>
{
  clock_edges.offsets.resize(context.nodes.size() + 1U);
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
      const auto output_id = findClockCellOutput(context, node_id, node);
      if (output_id < context.nodes.size() && !clock_sources.at(output_id)) {
        clock_edges.edges.push_back(FastStaPointIndexOf(output_id));
        ++indegree.at(output_id);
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
  clock_edges.offsets.back() = clock_edges.edges.size();
  std::queue<FastStaNodeId> ready;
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
    reportClockCycleDiagnostic(context, clock_edges, indegree, clock_node_count, visited, visited_all);
    return "clock_timing_graph_contains_cycle";
  }
  return std::nullopt;
}
struct OwnedClockScopeScratch
{
  std::vector<std::uint32_t> forward_mark;
  std::vector<std::uint32_t> backward_mark;
  std::vector<std::uint32_t> owned_mark;
  std::vector<FastStaNodeId> queue;
  std::vector<FastStaNodeId> forward_visited;
  std::vector<FastStaNodeId> additions;
  std::uint32_t generation = 0U;
};
auto expandOwnedClockScopeFor(const FastStaContext& context, const ClockAdjacency& clock_edges, const ClockAdjacency& reverse_edges,
                              OwnedClockScopeScratch& scratch, const std::string& clock_name, std::vector<FastStaNodeId>& owned_nodes) -> void
{
  if (owned_nodes.empty()) {
    return;
  }
  const auto node_count = context.nodes.size();
  const auto same_owner_clock = [&](FastStaNodeId id) -> bool {
    if (id >= node_count) {
      return false;
    }
    const auto& node = context.nodes.at(id);
    return node.domain == FastStaNodeDomain::kClock && (clock_name.empty() || node.side().clock_name == clock_name);
  };
  ++scratch.generation;
  if (scratch.generation == 0U) {
    std::ranges::fill(scratch.forward_mark, 0U);
    std::ranges::fill(scratch.backward_mark, 0U);
    std::ranges::fill(scratch.owned_mark, 0U);
    scratch.generation = 1U;
  }
  const auto gen = scratch.generation;
  for (const auto id : owned_nodes) {
    if (id < node_count) {
      scratch.owned_mark.at(id) = gen;
    }
  }
  scratch.forward_visited.clear();
  const auto run_bfs = [&](const ClockAdjacency& adj, std::vector<std::uint32_t>& mark, bool record_visited) -> void {
    scratch.queue.clear();
    for (const auto id : owned_nodes) {
      if (same_owner_clock(id) && mark.at(id) != gen) {
        mark.at(id) = gen;
        scratch.queue.push_back(id);
        if (record_visited) {
          scratch.forward_visited.push_back(id);
        }
      }
    }
    for (std::size_t cursor = 0U; cursor < scratch.queue.size(); ++cursor) {
      const auto cur = scratch.queue.at(cursor);
      for (const auto next : adj.at(cur)) {
        if (same_owner_clock(next) && mark.at(next) != gen) {
          mark.at(next) = gen;
          scratch.queue.push_back(next);
          if (record_visited) {
            scratch.forward_visited.push_back(next);
          }
        }
      }
    }
  };
  run_bfs(clock_edges, scratch.forward_mark, true);
  run_bfs(reverse_edges, scratch.backward_mark, false);
  scratch.additions.clear();
  for (const auto id : scratch.forward_visited) {
    if (scratch.backward_mark.at(id) == gen && scratch.owned_mark.at(id) != gen) {
      scratch.owned_mark.at(id) = gen;
      scratch.additions.push_back(id);
    }
  }
  std::ranges::sort(scratch.additions);
  owned_nodes.insert(owned_nodes.end(), scratch.additions.begin(), scratch.additions.end());
}
auto expandOwnedClockScope(FastStaContext& context, const ClockAdjacency& clock_edges) -> void
{
  const bool has_primary = context.owner_clock_scope_available && !context.owned_clock_node_ids.empty();
  const bool has_scoped = std::ranges::any_of(context.clock_scopes, [](const auto& scope) { return !scope.owned_clock_node_ids.empty(); });
  if (!has_primary && !has_scoped) {
    return;
  }
  const auto node_count = context.nodes.size();
  const auto reverse_edges = buildClockAdjacency(node_count, [&](const auto& add) {
    for (FastStaNodeId from = 0U; from < clock_edges.size(); ++from) {
      for (const auto to : clock_edges.at(from)) {
        if (context.nodes[to].domain == FastStaNodeDomain::kClock) {
          add(to, from);
        }
      }
    }
  });
  OwnedClockScopeScratch scratch;
  scratch.forward_mark.assign(node_count, 0U);
  scratch.backward_mark.assign(node_count, 0U);
  scratch.owned_mark.assign(node_count, 0U);
  if (context.owner_clock_scope_available) {
    expandOwnedClockScopeFor(context, clock_edges, reverse_edges, scratch, context.clock_name, context.owned_clock_node_ids);
  }
  for (auto& scope : context.clock_scopes) {
    expandOwnedClockScopeFor(context, clock_edges, reverse_edges, scratch, scope.clock_name, scope.owned_clock_node_ids);
  }
}
auto cacheResidentClockBridgeFacts(FastStaContext& context) -> void
{
  context.clock_overlay_membership.reset();
  auto membership = std::make_shared<FastStaClockOverlayMembership>();
  if (context.clock_overlay_node_ids.size() != context.nodes.size()) {
    membership->nodes.resize(context.nodes.size());
    for (const auto id : context.clock_overlay_node_ids) {
      membership->nodes.at(id) = true;
    }
  }
  const auto collect = [&](const std::vector<FastStaNodeId>& owned_nodes, bool& resident, bool& reconvergent) -> void {
    resident = false;
    reconvergent = false;
    for (const auto id : owned_nodes) {
      resident |= !membership->nodes.empty() && !membership->nodes.at(id);
      const auto arcs = context.clock_cell_inputs_by_output.find(id);
      reconvergent |= arcs != context.clock_cell_inputs_by_output.end() && arcs->second.size() > 1U;
    }
  };
  collect(context.owned_clock_node_ids, context.has_resident_owned_clock_nodes, context.has_reconvergent_clock_cells);
  for (auto& scope : context.clock_scopes) {
    collect(scope.owned_clock_node_ids, scope.has_resident_owned_nodes, scope.has_reconvergent_clock_cells);
  }
  if (context.has_resident_owned_clock_nodes || std::ranges::any_of(context.clock_scopes, &FastStaClockScope::has_resident_owned_nodes)) {
    membership->nets.resize(context.nets.size());
    for (const auto id : context.clock_overlay_net_ids) {
      membership->nets.at(id) = true;
    }
    context.clock_overlay_membership = std::move(membership);
  }
}
auto resolveGeneratedClocks(FastStaContext& context, const DeclaredClocks& declared_clock, const ClockAdjacency& clock_edges) -> std::optional<std::string>
{
  std::queue<FastStaNodeId> ready;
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
  for (auto& scope : context.clock_scopes) {
    if (const auto* declaration = FastStaConstraints::clock(context, scope.clock_name); declaration != nullptr) {
      scope.clock_period_ns = declaration->period_ns;
    }
  }
  return std::nullopt;
}
auto resolveClockDomains(FastStaContext& context, const FastStaContext* complete_source) -> std::optional<std::string>
{
  resetClockDomainState(context);
  DeclaredClocks declared_clock;
  if (auto error = bindDeclaredClockTargets(context, complete_source, declared_clock); error.has_value()) {
    return error;
  }
  for (const auto& launch : context.logicGraph().launches) {
    if (launch.clock_node_id >= context.nodes.size() || launch.output_node_id >= context.nodes.size()) {
      return "clock_launch_node_out_of_range";
    }
  }
  for (const auto& arc : context.logicGraph().arcs) {
    if (arc.from_node_id >= context.nodes.size() || arc.to_node_id >= context.nodes.size()) {
      return "clock_arc_node_out_of_range";
    }
  }
  auto cell_arcs = buildClockAdjacency(context.nodes.size(), [&](const auto& add) {
    for (std::size_t i = 0U; i < context.logicGraph().arcs.size(); ++i) {
      add(context.logicGraph().arcs[i].from_node_id, i);
    }
  });
  auto launch_arcs = buildClockAdjacency(context.nodes.size(), [&](const auto& add) {
    for (std::size_t i = 0U; i < context.logicGraph().launches.size(); ++i) {
      const auto& launch = context.logicGraph().launches[i];
      if (declared_clock.contains(launch.output_node_id)) {
        add(launch.clock_node_id, i);
      }
    }
  });
  std::vector<bool> clock_sources(context.nodes.size(), false);
  std::vector<bool> reached(context.nodes.size(), false);
  for (const auto node_id : context.clock_source_node_ids) {
    seedClockSourceNode(context, declared_clock, clock_sources, reached, node_id);
  }
  if (complete_source != nullptr && context.logicGraph().arcs.empty()) {
    copyCompleteSourceClockArcs(context, *complete_source);
  }

  ClockWork work;
  const auto drain = [&](bool allow_unreached) -> std::optional<std::string> {
    do {
      if (auto error = propagateClockGraph(context, declared_clock, cell_arcs, launch_arcs, clock_sources, reached, work)) {
        return error;
      }
      promoteDeferredClockArcs(context, declared_clock, clock_sources, reached, work, allow_unreached);
    } while (!work.ready.empty() || (allow_unreached && !work.deferred_reconvergent.empty()));
    return std::nullopt;
  };

  // Keep the public source index sorted by ID for binary search. Clock ownership
  // at an unselected MUX must depend only on names, independent of buffer depth.
  const auto propagate_groups = [&](const std::vector<FastStaNodeId>& sources) -> std::optional<std::string> {
    std::map<std::string, std::vector<FastStaNodeId>> groups;
    for (const auto id : sources) {
      groups[context.nodes.at(id).side().clock_name].push_back(id);
    }
    for (auto& [clock, ids] : groups) {
      std::ranges::sort(ids, {}, [&](FastStaNodeId id) { return std::pair{context.nodes.at(id).name(), id}; });
      for (const auto id : ids) {
        work.ready.push(id);
      }
      if (auto error = drain(false)) {
        return error;
      }
    }
    return std::nullopt;
  };
  if (auto error = propagate_groups(context.clock_source_node_ids)) {
    return error;
  }
  const auto promoteUnreachedGeneratedSources = [&](bool skip_deferred_outputs) -> std::optional<std::string> {
    std::unordered_set<FastStaNodeId> deferred_outputs;
    if (skip_deferred_outputs) {
      for (const auto& entry : work.deferred_reconvergent | std::views::keys) {
        deferred_outputs.insert(context.logicGraph().arcs.at(entry.arc_index).to_node_id);
      }
    }
    std::vector<FastStaNodeId> promoted;
    // Primary targets were seeded above. Only generated targets can still be unreached.
    for (const auto node_id : declared_clock | std::views::keys) {
      if (reached.at(node_id) || deferred_outputs.contains(node_id)) {
        continue;
      }
      seedClockSourceNode(context, declared_clock, clock_sources, reached, node_id);
      context.clock_source_node_ids.push_back(node_id);
      promoted.push_back(node_id);
    }
    if (promoted.empty()) {
      return std::nullopt;
    }
    std::ranges::sort(context.clock_source_node_ids);
    context.clock_source_node_ids.erase(std::ranges::unique(context.clock_source_node_ids).begin(), context.clock_source_node_ids.end());
    return propagate_groups(promoted);
  };
  // A black-box source may drive a pre-bound input. Give it priority, but keep
  // deferred outputs open until their physical input arcs have been resolved.
  if (auto error = promoteUnreachedGeneratedSources(true)) {
    return error;
  }
  if (!work.deferred_reconvergent.empty()) {
    if (auto error = drain(true)) {
      return error;
    }
  }
  if (auto error = promoteUnreachedGeneratedSources(false)) {
    return error;
  }
  for (auto& [output_id, arcs] : context.clock_cell_inputs_by_output) {
    if (arcs.size() <= 1U || output_id >= context.nodes.size()) {
      continue;
    }
    const auto& output = context.nodes.at(output_id);
    const auto primary = context.buffer_input_node_id_by_inst.find(output.instName());
    const auto primary_id = primary != context.buffer_input_node_id_by_inst.end() ? primary->second : kInvalidFastStaNodeId;
    std::erase_if(arcs, [&](const FastStaClockCellArc& arc) -> bool {
      if (arc.input_node_id == primary_id || arc.input_node_id >= context.nodes.size()) {
        return false;
      }
      const auto& input = context.nodes.at(arc.input_node_id);
      if (input.side().clock_name == output.side().clock_name) {
        return false;
      }
      context.editPreparedNode(arc.input_node_id).kind = context.initialNodeState(arc.input_node_id).first;
      context.clock_cell_output_by_input.erase(arc.input_node_id);
      return true;
    });
  }
  cell_arcs = {};
  launch_arcs = {};
  ClockAdjacency clock_edges;
  if (auto error = buildAndValidateClockGraph(context, clock_sources, clock_edges); error.has_value()) {
    return error;
  }
  expandOwnedClockScope(context, clock_edges);
  cacheResidentClockBridgeFacts(context);
  return resolveGeneratedClocks(context, declared_clock, clock_edges);
}
}  // namespace
auto FastStaConstraints::derate(const FastStaContext& context, bool early, bool clock_path, FastStaTransition transition, SdcDerateDelayKind kind,
                                std::string_view instance, std::string_view lib_cell, std::string_view net) -> double
{
  const auto& entries = context.constraints.timing_derates;
  if (entries.empty()) {
    if (clock_path) {
      const auto analysis_idx = early ? 0U : 1U;
      const auto edge_idx = transition == FastStaTransition::kRise ? 0U : 1U;
      return context.constraints.clock_path_derate.at(analysis_idx).at(edge_idx);
    }
    return 1.0;
  }
  const auto resolve = [&](bool increment) -> double {
    const auto find_exact = [&](SdcDerateObjectKind scope, std::string_view name) -> std::optional<double> {
      std::optional<double> both_match;
      std::optional<double> exact_match;
      for (const auto& entry : entries) {
        if (entry.early != early || entry.clock_path != clock_path || entry.delay_kind != kind || entry.increment != increment
            || entry.object_kind != scope || !transitionMatches(entry.transition, transition)) {
          continue;
        }
        if (scope != SdcDerateObjectKind::kDesign && entry.object_name != name) {
          continue;
        }
        if (entry.transition == SdcTransition::kBoth) {
          both_match = entry.factor;
        } else {
          exact_match = entry.factor;
        }
      }
      return exact_match.has_value() ? exact_match : both_match;
    };
    if (kind == SdcDerateDelayKind::kNet) {
      if (!net.empty()) {
        if (auto value = find_exact(SdcDerateObjectKind::kNet, net)) {
          return *value;
        }
      }
    } else {
      if (!instance.empty()) {
        if (auto value = find_exact(SdcDerateObjectKind::kCell, instance)) {
          return *value;
        }
      }
      if (!lib_cell.empty()) {
        if (auto value = find_exact(SdcDerateObjectKind::kLibCell, lib_cell)) {
          return *value;
        }
      }
    }
    auto enclosed = kind == SdcDerateDelayKind::kNet ? net : instance;
    for (auto slash = enclosed.rfind('/'); slash != std::string_view::npos; slash = enclosed.rfind('/')) {
      enclosed = enclosed.substr(0U, slash);
      if (auto value = find_exact(SdcDerateObjectKind::kHierarchy, enclosed)) {
        return *value;
      }
    }
    return find_exact(SdcDerateObjectKind::kDesign, {}).value_or(increment ? 0.0 : 1.0);
  };
  return resolve(false) + resolve(true);
}
auto FastStaConstraints::applyDerate(double nominal, const FastStaContext& context, bool early, bool clock_path, FastStaTransition transition,
                                     SdcDerateDelayKind kind, std::string_view instance, std::string_view lib_cell, std::string_view net) -> double
{
  if (context.constraints.timing_derates.empty()) {
    if (clock_path) {
      const auto analysis_idx = early ? 0U : 1U;
      const auto edge_idx = transition == FastStaTransition::kRise ? 0U : 1U;
      const double factor = context.constraints.clock_path_derate.at(analysis_idx).at(edge_idx);
      return factor == 1.0 ? nominal : nominal + (factor - 1.0) * std::abs(nominal);
    }
    return nominal;
  }
  const double scale = derate(context, early, clock_path, transition, kind, instance, lib_cell, net);
  return scale == 1.0 ? nominal : nominal * scale;
}
auto FastStaConstraints::prepare(FastStaContext& context, const FastStaContext* complete_source, const std::function<void(FastStaNodeId)>& record)
    -> std::optional<std::string>
{
  struct ResetJournal
  {
    FastStaContext& context;
    ~ResetJournal() { context.prepare_node_undo = nullptr; }
  } reset{context};
  context.prepare_node_undo = record ? &record : nullptr;
  if (complete_source != nullptr) {
    if (!complete_source->timing_valid || !context.propagate_all_clocks || !complete_source->propagate_all_clocks
        || context.input_constraints != complete_source->input_constraints || context.clock_name != complete_source->clock_name
        || context.clock_net_name != complete_source->clock_net_name || !context.logicGraph().arcs.empty() || !context.logicGraph().launches.empty())
      return "clock_projection_constraint_authority_mismatch";
    context.constraints = complete_source->constraints;
  }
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
  for (const auto& delay : context.constraints.io_delays) {
    if (!delay.input) {
      context.timingClockName(delay.clock_name);
    }
  }
  // Collection syntax is normalized before the timing graph exists. Resolve
  // identity here without requiring an eligible timing path through the object.
  ensureGraphNameIndexes(context);
  if (auto error = validateConstraintObjects(context); error.has_value()) {
    return error;
  }
  if (auto error = resolveCaseValues(context, complete_source); error.has_value()) {
    return error;
  }
  auto error = validateClockModels(context);
  if (error.has_value()) {
    return error;
  }
  for (const auto& [node_id, caps] : context.unconstrained_io_caps) {
    auto& node = context.editPreparedNode(node_id);
    node.setInputCaps(caps);
    node.setInputCapPf(std::max({caps.at(0).at(0), caps.at(0).at(1), caps.at(1).at(0), caps.at(1).at(1)}));
  }
  if (auto error = resolveClockDomains(context, complete_source); error.has_value()) {
    return error;
  }
  return std::nullopt;
}
}  // namespace icts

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
 * @file FastSTAContextStore.cc
 * @author Dawn Li (dawnli619215645@gmail.com)
 * @date 2026-09-13
 * @brief Capture and restore exact clock, logic and topology transaction state.
 */

#include "FastSTAContextStore.hh"

#include <cstddef>
#include <memory>
#include <ranges>
#include <unordered_set>
#include <utility>
#include <vector>

#include "FastSTAClockNetParasitic.hh"
#include "FastSTAClockState.hh"
#include "FastSTAClockTiming.hh"
#include "FastSTADirtyRegion.hh"
#include "timing/FastSTATiming.hh"

namespace icts {

FastStaContextStore::LogicTimingState::LogicTimingState(FastStaNodeId node_id, FastStaContext& context, bool preserve_logic) : id(node_id)
{
  auto& node = context.nodes.at(id);
  if (node.hasSide()) {
    auto& side = node.editSide();
    scalar = std::move(side.clock_scalar_timing);
    early = side.early_timing;
    late = side.late_timing;
    clock_worst_slew = std::move(side.clock_worst_slew_timing);
  }
  tagged_early = context.takeLogicTags(id, true);
  tagged_late = context.takeLogicTags(id, false);
  if (preserve_logic && context.logic_timing.find(id, true)) {
    logic_edges = std::make_unique<LogicEdges>(LogicEdges{context.logic_timing.early[id], context.logic_timing.late[id]});
  }
}

void FastStaContextStore::LogicTimingState::swap(FastStaContext& context)
{
  auto& node = context.nodes.at(id);
  if (node.hasSide() || scalar.hasValue() || early.hasValue() || late.hasValue() || !clock_worst_slew.empty()) {
    auto& side = node.editSide();
    std::swap(scalar, side.clock_scalar_timing);
    std::swap(early, side.early_timing);
    std::swap(late, side.late_timing);
    std::swap(clock_worst_slew, side.clock_worst_slew_timing);
  }
  context.swapLogicTags(id, true, tagged_early);
  context.swapLogicTags(id, false, tagged_late);
  if (logic_edges) {
    std::swap(logic_edges->early, context.logic_timing.early.at(id));
    std::swap(logic_edges->late, context.logic_timing.late.at(id));
  }
}

FastStaContextStore::NodePrepState::NodePrepState(FastStaNodeId node_id, const FastStaNode& node)
    : id(node_id),
      input_cap(node.inputCapPf()),
      kind(node.kind),
      domain(node.domain),
      case_value(node.case_value.has_value() ? std::optional<bool>{*node.case_value} : std::nullopt),
      clock_inactive(node.clock_inactive),
      clock_edge_triggered(node.clock_edge_triggered),
      clock_trigger_transition(node.clock_trigger_transition),
      cap_available(node.input_cap_profile_available)
{
  const auto& facts = node.side();
  if (facts.caps || !facts.clock_name.empty() || !facts.clock_from_port.empty() || !facts.clock_to_port.empty()) {
    pin_facts = std::make_unique<PinFacts>(PinFacts{facts.clock_name, facts.clock_from_port, facts.clock_to_port, facts.caps});
  }
}

auto FastStaContextStore::NodePrepState::matches(const FastStaNode& node) const -> bool
{
  if (kind != node.kind || domain != node.domain || case_value != node.case_value || input_cap != node.inputCapPf() || clock_inactive != node.clock_inactive
      || clock_edge_triggered != node.clock_edge_triggered || clock_trigger_transition != node.clock_trigger_transition
      || cap_available != node.input_cap_profile_available) {
    return false;
  }
  const auto& side = node.side();
  if (!pin_facts) {
    return !side.caps && side.clock_name.empty() && side.clock_from_port.empty() && side.clock_to_port.empty();
  }
  return pin_facts->caps == side.caps && pin_facts->clock_name == side.clock_name && pin_facts->clock_from_port == side.clock_from_port
         && pin_facts->clock_to_port == side.clock_to_port;
}

void FastStaContextStore::NodePrepState::swap(FastStaContext& context)
{
  auto& node = context.nodes.at(id);
  node.kind = std::exchange(kind, static_cast<decltype(kind)>(node.kind));
  node.domain = std::exchange(domain, static_cast<decltype(domain)>(node.domain));
  const auto& facts = node.side();
  if (pin_facts || facts.caps || !facts.clock_name.empty() || !facts.clock_from_port.empty() || !facts.clock_to_port.empty()) {
    if (!pin_facts) {
      pin_facts = std::make_unique<PinFacts>();
    }
    auto& side = node.editSide();
    std::swap(pin_facts->clock_name, side.clock_name);
    std::swap(pin_facts->clock_from_port, side.clock_from_port);
    std::swap(pin_facts->clock_to_port, side.clock_to_port);
    std::swap(pin_facts->caps, side.caps);
  }
  const auto current_case_value = node.case_value.has_value() ? std::optional<bool>{*node.case_value} : std::nullopt;
  node.case_value = case_value;
  case_value = current_case_value;
  node.setInputCapPf(std::exchange(input_cap, node.inputCapPf()));
  node.clock_inactive = std::exchange(clock_inactive, bool(node.clock_inactive));
  node.clock_edge_triggered = std::exchange(clock_edge_triggered, bool(node.clock_edge_triggered));
  node.clock_trigger_transition = std::exchange(clock_trigger_transition, static_cast<decltype(clock_trigger_transition)>(node.clock_trigger_transition));
  node.input_cap_profile_available = std::exchange(cap_available, bool(node.input_cap_profile_available));
}

FastStaContextStore::ClockTopologyState::ClockTopologyState(const FastStaContext& context)
    : node_suffix(context.nodes.begin() + static_cast<std::ptrdiff_t>(context.input_node_count), context.nodes.end()),
      net_suffix(context.nets.begin() + static_cast<std::ptrdiff_t>(context.input_net_count), context.nets.end()),
      initial_clock_nodes(context.initial_clock_nodes),
      initial_clock_nets(context.initial_clock_nets),
      clock_domain_initialized(context.clock_domain_initialized),
      initial_inputs(context.initial_buffer_inputs),
      initial_outputs(context.initial_buffer_outputs),
      inputs(context.buffer_input_node_id_by_inst),
      outputs(context.buffer_output_node_id_by_inst),
      clock_cell_inputs(context.clock_cell_inputs_by_output),
      clock_cell_outputs(context.clock_cell_output_by_input),
      case_values(context.case_values),
      io_caps(context.unconstrained_io_caps),
      clock_receiver_liberty_by_master(context.clock_receiver_liberty_by_master),
      constraints(context.constraints),
      clock_sources(context.clock_source_node_ids),
      owned_nodes(context.owned_clock_node_ids),
      owned_sinks(context.owned_clock_sink_node_ids),
      overlay_nodes(context.clock_overlay_node_ids),
      overlay_nets(context.clock_overlay_net_ids),
      routes(context.clock_routes),
      logic_preparation(context.logic_preparation),
      source(context.source_node_id),
      clock_name(context.clock_name),
      clock_net_name(context.clock_net_name),
      period(context.clock_period_ns),
      owner_scope(context.owner_clock_scope_available),
      has_resident_owned_clock_nodes(context.has_resident_owned_clock_nodes),
      has_reconvergent_clock_cells(context.has_reconvergent_clock_cells),
      clock_overlay_membership(context.clock_overlay_membership),
      clock_scopes(context.clock_scopes),
      active_clock_scope_index(context.active_clock_scope_index),
      clock_tags_by_node(context.clock_tags_by_node),
      endpoint_insertion_delay_ns(context.endpoint_insertion_delay_ns)
{
}

void FastStaContextStore::ClockTopologyState::pruneUnchangedPreparation(const FastStaContext& context)
{
  std::erase_if(preparation, [&](const auto& state) {
    const auto& node = context.nodes[state.id];
    const bool on_clock_net = node.incoming_net_id < context.nets.size() && context.nets[node.incoming_net_id].domain == FastStaNetDomain::kClock;
    return node.domain != FastStaNodeDomain::kClock && !on_clock_net && state.matches(node);
  });
  preparation.shrink_to_fit();
}

void FastStaContextStore::ClockTopologyState::swap(FastStaContext& context)
{
  // Name indices for the stable prefix are never rebuilt.
  // Only the synthesized suffix leaves/enters the maintained maps.
  std::vector<FastStaNode> current_nodes;
  current_nodes.reserve(context.nodes.size() - context.input_node_count);
  for (FastStaNodeId id = context.input_node_count; id < context.nodes.size(); ++id) {
    auto& node = context.nodes.at(id);
    context.node_id_by_name.erase(node.name());
    current_nodes.push_back(std::move(node));
  }
  context.nodes.resize(context.input_node_count);
  for (auto& node : node_suffix) {
    const auto id = context.nodes.size();
    context.node_id_by_name.emplace(node.name(), id);
    context.nodes.push_back(std::move(node));
  }
  node_suffix = std::move(current_nodes);
  std::vector<FastStaNet> current_nets;
  current_nets.reserve(context.nets.size() - context.input_net_count);
  for (FastStaNetId id = context.input_net_count; id < context.nets.size(); ++id) {
    auto& net = context.nets.at(id);
    context.net_id_by_name.erase(net.name());
    current_nets.push_back(std::move(net));
  }
  context.nets.resize(context.input_net_count);
  for (auto& net : net_suffix) {
    context.net_id_by_name.emplace(net.name(), context.nets.size());
    context.nets.push_back(std::move(net));
  }
  net_suffix = std::move(current_nets);
  for (auto& state : preparation) {
    state.swap(context);
  }
  std::swap(initial_clock_nodes, context.initial_clock_nodes);
  std::swap(initial_clock_nets, context.initial_clock_nets);
  std::swap(clock_domain_initialized, context.clock_domain_initialized);
  std::swap(initial_inputs, context.initial_buffer_inputs);
  std::swap(initial_outputs, context.initial_buffer_outputs);
  std::swap(inputs, context.buffer_input_node_id_by_inst);
  std::swap(outputs, context.buffer_output_node_id_by_inst);
  std::swap(clock_cell_inputs, context.clock_cell_inputs_by_output);
  std::swap(clock_cell_outputs, context.clock_cell_output_by_input);
  std::swap(case_values, context.case_values);
  std::swap(io_caps, context.unconstrained_io_caps);
  std::swap(clock_receiver_liberty_by_master, context.clock_receiver_liberty_by_master);
  std::swap(constraints, context.constraints);
  std::swap(clock_sources, context.clock_source_node_ids);
  std::swap(owned_nodes, context.owned_clock_node_ids);
  std::swap(owned_sinks, context.owned_clock_sink_node_ids);
  std::swap(overlay_nodes, context.clock_overlay_node_ids);
  std::swap(overlay_nets, context.clock_overlay_net_ids);
  std::swap(routes, context.clock_routes);
  std::swap(logic_preparation, context.logic_preparation);
  std::swap(source, context.source_node_id);
  std::swap(clock_name, context.clock_name);
  std::swap(clock_net_name, context.clock_net_name);
  std::swap(period, context.clock_period_ns);
  std::swap(owner_scope, context.owner_clock_scope_available);
  std::swap(has_resident_owned_clock_nodes, context.has_resident_owned_clock_nodes);
  std::swap(has_reconvergent_clock_cells, context.has_reconvergent_clock_cells);
  std::swap(clock_overlay_membership, context.clock_overlay_membership);
  std::swap(clock_scopes, context.clock_scopes);
  std::swap(active_clock_scope_index, context.active_clock_scope_index);
  std::swap(clock_tags_by_node, context.clock_tags_by_node);
  std::swap(endpoint_insertion_delay_ns, context.endpoint_insertion_delay_ns);
}

FastStaContextStore::TimingEditState::TimingEditState(FastStaContext& context, const FastStaDirtyRegion* region, bool preserve_power,
                                                      bool preserve_compact_logic)
    : skew(context.skew),
      summary(context.timing_summary),
      power(context.power),
      timing_valid(context.timing_valid),
      power_valid(context.power_valid),
      logic_tags_valid(context.logic_tags_valid),
      clock_timing_valid(context.clock_timing_valid)
{
  if (!preserve_compact_logic) {
    context.expandLogicTiming();
  }
  // Only explicit recovery from an invalid starting state needs a cold
  // snapshot. Normal complete updates keep unchanged logic topology/RC resident.
  if (region == nullptr) {
    cold_state = std::make_unique<FastStaContext>(context);
    return;
  }
  // Node and net IDs are compact integer indexes. Flat marks avoid building
  // hash buckets and make the arc scan below a cache-friendly O(1) lookup.
  std::vector<std::uint8_t> node_marks(context.nodes.size(), 0U);
  std::vector<std::uint8_t> net_marks(context.nets.size(), 0U);
  nodes.reserve(region->node_ids.size());
  for (const auto id : region->node_ids) {
    if (id < node_marks.size() && node_marks[id] == 0U) {
      node_marks[id] = 1U;
      nodes.emplace_back(id, context.nodes.at(id));
    }
  }
  nets.reserve(region->net_ids.size());
  for (const auto id : region->net_ids) {
    if (id < net_marks.size() && net_marks[id] == 0U) {
      net_marks[id] = 1U;
      nets.emplace_back(id, context.nets.at(id));
    }
  }
  if (preserve_power) {
    for (FastStaNodeId id = 0U; id < context.nodes.size(); ++id) {
      const auto& node = context.nodes.at(id);
      if (!node.hasSide() || node_marks[id] != 0U) {
        continue;
      }
      additional_node_power.push_back({id, {node.side().internal_power_w, node.side().leakage_power_w, node.side().area_um2}});
    }
    for (FastStaNetId id = 0U; id < context.nets.size(); ++id) {
      if (net_marks[id] == 0U && context.nets.at(id).domain == FastStaNetDomain::kClock) {
        additional_net_power.emplace_back(id, context.nets.at(id).clockState().switching_power_w);
      }
    }
  }
  for (std::size_t index = 0; index < context.logicGraph().arcs.size(); ++index) {
    const auto& arc = context.logicGraph().arcs.at(index);
    if ((arc.from_node_id < node_marks.size() && node_marks[arc.from_node_id] != 0U)
        || (arc.to_node_id < node_marks.size() && node_marks[arc.to_node_id] != 0U)) {
      arcs.emplace_back(index, arc);
    }
  }
}

void FastStaContextStore::TimingEditState::swap(FastStaContext& context)
{
  context.scoped_view_cache.invalidate();
  if (cold_state != nullptr) {
    std::swap(context, *cold_state);
    return;
  }
  if (topology != nullptr) {
    topology->swap(context);
  }
  if (signal_rc_storage) {
    std::swap(context.signal_rc_storage, *signal_rc_storage);
  }
  for (auto& [id, node] : nodes) {
    std::swap(context.nodes.at(id), node);
  }
  for (auto& [id, net] : nets) {
    std::swap(context.nets.at(id), net);
  }
  for (auto& [id, arc] : arcs) {
    std::swap(context.editLogicGraph().arcs.at(id), arc);
  }
  for (auto& state : logic) {
    state.swap(context);
  }
  if (logic_publication) {
    std::swap(context.logic_timing, logic_publication->timing);
    std::swap(context.compact_logic_timing, logic_publication->compact_timing);
    std::swap(context.logic_tags_by_node, logic_publication->tags);
  }
  for (auto& [id, values] : additional_node_power) {
    auto& node = context.nodes.at(id);
    std::swap(node.editSide().internal_power_w, values.at(0U));
    std::swap(node.editSide().leakage_power_w, values.at(1U));
    std::swap(node.editSide().area_um2, values.at(2U));
  }
  for (auto& [id, value] : additional_net_power) {
    std::swap(context.nets.at(id).editClockState().switching_power_w, value);
  }
  if (complete) {
    std::swap(context.timing_relations, relations);
    std::swap(context.stored_checks, stored_checks);
    std::swap(context.timing_relation_seeds, seeds);
  }
  std::swap(context.skew, skew);
  std::swap(context.timing_summary, summary);
  std::swap(context.power, power);
  std::swap(context.timing_valid, timing_valid);
  std::swap(context.clock_timing_valid, clock_timing_valid);
  std::swap(context.power_valid, power_valid);
  std::swap(context.logic_tags_valid, logic_tags_valid);
}

void FastStaContextStore::ContextTransaction::activate(FastStaContext& context, bool pending)
{
  if (pending == pending_active) {
    return;
  }
  context.scoped_view_cache.invalidate();
  if (pending) {
    for (auto& edit : edits) {
      edit.swap(context);
    }
  } else {
    for (auto& edit : std::views::reverse(edits)) {
      edit.swap(context);
    }
  }
  pending_active = pending;
}

}  // namespace icts

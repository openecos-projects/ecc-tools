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
 * @file FastSTAGraphImport.cc
 * @author Dawn Li (dawnli619215645@gmail.com)
 * @date 2026-09-13
 * @brief Join physical nodes, nets, timing arcs, launches and checks.
 */

#include "FastSTAGraphImport.hh"

#include <algorithm>
#include <array>
#include <boost/container_hash/hash.hpp>
#include <boost/unordered/unordered_flat_map.hpp>
#include <cstddef>
#include <optional>
#include <ranges>
#include <set>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "FastSTAClockNetParasitic.hh"
#include "FastSTAClockOverlay.hh"
#include "FastSTAClockState.hh"
#include "FastSTALiberty.hh"
#include "FastSTAParasitics.hh"
#include "FastSTATypes.hh"
#include "Logger.hh"
#include "Monitor.hh"
#include "design/ClockLayout.hh"
#include "design/Design.hh"
#include "io/Wrapper.hh"
#include "liberty_model/FastSTALibertyModel.hh"
#include "utility/Utility.hh"

namespace icts {

auto FastStaNode::name() const -> std::string
{
  return source_pin ? Wrapper::timingPinName(source_pin) : side().name;
}

auto FastStaNode::instName() const -> const std::string&
{
  return source_pin ? Wrapper::timingPinInstance(source_pin) : side().inst_name;
}

auto FastStaNet::name() const -> const std::string&
{
  return source_net ? Wrapper::timingNetName(source_net) : clockState().name;
}

auto FastStaContext::findNodeId(const std::string& name) const -> FastStaNodeId
{
  if (const auto named = node_id_by_name.find(name); named != node_id_by_name.end()) {
    return named->second;
  }
  if (live_pins && wrapper) {
    const auto found = live_pins->ids.find(wrapper->findTimingPin(name));
    if (found != live_pins->ids.end() && nodes.at(found->second).domain != FastStaNodeDomain::kAbsorbed) {
      return found->second;
    }
  }
  return kInvalidFastStaNodeId;
}

auto FastStaContext::findNetId(const std::string& name) const -> FastStaNetId
{
  if (const auto named = net_id_by_name.find(name); named != net_id_by_name.end()) {
    return named->second;
  }
  if (live_pins && wrapper) {
    const auto* source = wrapper->findTimingNet(name);
    const auto found = live_pins->nets.find(source);
    if (found != live_pins->nets.end() && nets[found->second].source_net == source && nets[found->second].domain != FastStaNetDomain::kAbsorbed) {
      return found->second;
    }
  }
  return kInvalidFastStaNetId;
}

}  // namespace icts

namespace icts::fast_sta {
namespace {

auto toFastStaTransition(WrapperTimingTransition transition) -> FastStaTransition
{
  return transition == WrapperTimingTransition::kRise ? FastStaTransition::kRise : FastStaTransition::kFall;
}

struct SnapshotNode
{
  FastStaPoint location;
  FastStaNodeId id;
};

struct SnapshotNodes
{
  const FastStaContext& context;
  std::size_t clock_node_count;
  std::unordered_map<FastStaNodeId, FastStaPoint> overlapped;
  std::unordered_map<std::string, std::unordered_map<std::string, const FastStaPinModel*>> live_pin_models;

  auto idOf(const std::string& name, const idb::IdbPin* pin = nullptr) const -> FastStaNodeId
  {
    if (pin && context.live_pins) {
      const auto found = context.live_pins->ids.find(pin);
      if (found != context.live_pins->ids.end()) {
        return found->second;
      }
    }
    return context.findNodeId(name);
  }

  auto find(const std::string& name, const idb::IdbPin* pin = nullptr) const -> std::optional<SnapshotNode>
  {
    const auto id = idOf(name, pin);
    if (id == kInvalidFastStaNodeId) {
      return std::nullopt;
    }
    if (id >= clock_node_count) {
      return SnapshotNode{context.nodes.at(id).location, id};
    }
    const auto input = overlapped.find(id);
    if (input == overlapped.end()) {
      return std::nullopt;
    }
    return SnapshotNode{input->second, id};
  }

  auto contains(const std::string& name, const idb::IdbPin* pin) const -> bool { return find(name, pin).has_value(); }
};

auto matchesSnapshotNet(const WrapperTimingNet& snapshot, const FastStaNet& net, const FastStaContext& context, const SnapshotNodes& snapshot_nodes) -> bool
{
  // The input graph lists every pin of the net, including ignore terminals
  // (top-level pins that are not clock loads). They take part in the identity
  // check so that an unchanged net keeps its input RC; they are never attached
  // as RC terminals.
  const auto terminal_count = context.netLoads(net).size() + net.clockState().ignore_terminals.size();
  if (net.driver_node_id >= context.nodes.size() || context.nodes.at(net.driver_node_id).name() != snapshot.driver_pin
      || terminal_count != snapshot.load_pins.size()) {
    return false;
  }
  const std::unordered_set<std::string> load_names(snapshot.load_pins.begin(), snapshot.load_pins.end());
  const auto snapshot_at = [&](const std::string& name, const FastStaPoint& location) -> bool {
    const auto source = snapshot_nodes.find(name);
    return source && source->location.x_dbu == location.x_dbu && source->location.y_dbu == location.y_dbu;
  };
  const auto& nodes = context.nodes;
  return snapshot_at(nodes.at(net.driver_node_id).name(), nodes.at(net.driver_node_id).location) && load_names.size() == terminal_count
         && std::ranges::all_of(
             context.netLoads(net),
             [&](auto id) -> bool { return load_names.contains(nodes.at(id).name()) && snapshot_at(nodes.at(id).name(), nodes.at(id).location); })
         && std::ranges::all_of(net.clockState().ignore_terminals, [&](const auto& terminal) -> bool {
              return load_names.contains(terminal.name) && snapshot_at(terminal.name, terminal.location);
            });
}

auto validateTimingGraphJoins(const WrapperTimingGraph& graph, const SnapshotNodes& snapshot_nodes) -> std::optional<std::string>
{
  for (const auto& launch : graph.launches) {
    if (!snapshot_nodes.contains(launch.output_pin, launch.source_output)) {
      return "timing_graph_launch_output_node_unindexed:" + launch.output_pin;
    }
    if (snapshot_nodes.idOf(launch.clock_pin, launch.source_clock) == kInvalidFastStaNodeId) {
      return "timing_graph_launch_clock_node_unindexed:" + launch.clock_pin;
    }
  }
  for (const auto& check : graph.checks) {
    if (!snapshot_nodes.contains(check.data_pin, check.source_data)) {
      return "timing_graph_check_data_node_unindexed:" + check.data_pin;
    }
    if (snapshot_nodes.idOf(check.clock_pin, check.source_clock) == kInvalidFastStaNodeId) {
      return "timing_graph_check_clock_node_unindexed:" + check.clock_pin;
    }
  }
  return std::nullopt;
}

}  // namespace

namespace {

auto appendSignalSegments(const WrapperTimingNet& source, std::vector<FastStaRcSegment>& segments) -> void
{
  for (const auto& segment : source.rc_segments) {
    segments.push_back(FastStaRcSegment{
        .begin = {.x_dbu = segment.begin_x_dbu, .y_dbu = segment.begin_y_dbu},
        .end = {.x_dbu = segment.end_x_dbu, .y_dbu = segment.end_y_dbu},
        .resistance_ohm = segment.resistance_ohm,
        .capacitance_pf = segment.capacitance_pf,
        .electrical_values_valid = true,
    });
  }
}

}  // namespace

auto ApplySignalNetRc(const WrapperTimingNet& source, FastStaNetId net_id, FastStaContext& context, std::string& failure_reason, double max_fanout) -> bool
{
  auto segments = std::make_shared<std::vector<FastStaRcSegment>>();
  segments->reserve(source.rc_segments.size());
  appendSignalSegments(source, *segments);
  if (!FastStaParasitics::buildNetParasiticFromSegments(context, net_id, *segments)) {
    failure_reason = (source.physically_zero_length ? "timing_graph_zero_length_rc_failed:" : "timing_graph_rc_tree_failed:") + source.net_name + ":"
                     + context.timing_summary.fallback_reason;
    return false;
  }
  auto& net = context.nets.at(net_id);
  if (net.domain == FastStaNetDomain::kLogic) {
    auto signal = std::make_shared<FastStaSignalRc>();
    signal->segment_count = FastStaPointIndexOf(segments->size());
    signal->segment_storage = std::move(segments);
    signal->wire_resistance_ohm = source.wire_resistance_ohm;
    signal->total_wirelength_dbu = source.total_wirelength_dbu;
    signal->max_fanout = max_fanout;
    net.signal_rc = signal.get();
    context.signal_rc_storage.push_back(std::move(signal));
  } else {
    net.editClockState().wire_resistance_ohm = source.wire_resistance_ohm;
    net.editClockState().total_wirelength_dbu = source.total_wirelength_dbu;
  }
  net.wire_cap_pf = source.wire_cap_pf;
  return true;
}

auto MergeLibertyCell(FastStaLibertyCell model, FastStaContext& context) -> void
{
  const auto master = model.cell_master;
  auto [iter, inserted] = context.liberty_cell_by_master.try_emplace(master, std::move(model));
  if (inserted) {
    return;
  }
  auto& target = iter->second;
  for (auto& arc : model.timing_arcs) {
    const auto exists = std::ranges::find_if(target.timing_arcs, [&](const auto& current) -> bool {
      return current.from_port == arc.from_port && current.to_port == arc.to_port && current.edge_triggered == arc.edge_triggered
             && current.trigger_transition == arc.trigger_transition && current.variant_index == arc.variant_index
             && current.positive_unate == arc.positive_unate && current.negative_unate == arc.negative_unate && current.conditional == arc.conditional
             && current.library_name == arc.library_name;
    });
    if (exists == target.timing_arcs.end()) {
      target.timing_arcs.push_back(std::move(arc));
    }
  }
}

namespace {

auto appendTimingBatch(const FastStaEnvironment& environment, const WrapperTimingGraph& graph, FastStaContext& context, SnapshotNodes& snapshot_nodes,
                       std::string& failure_reason) -> bool
{
  context.clock_wire_physical_environment.reset();
  if (!graph.complete()) {
    failure_reason = graph.diagnostic.empty() ? "timing_graph_unavailable" : graph.diagnostic;
    return false;
  }
  auto& wrapper = *environment.wrapper;
  if (!graph.nodes.empty()) {
    const auto expected = std::max(context.nodes.size() + graph.nodes.size(), graph.node_capacity_hint + snapshot_nodes.clock_node_count);
    if (context.nodes.capacity() < expected
        && (graph.node_capacity_hint == 0U || context.nodes.capacity() < graph.node_capacity_hint + snapshot_nodes.clock_node_count)) {
      context.nodes.reserve(expected);
      if (context.live_pins) {
        context.live_pins->ids.reserve(expected);
      } else {
        context.node_id_by_name.reserve(expected);
      }
    }
  }
  context.nets.reserve(std::max(context.nets.size() + graph.nets.size(), graph.net_capacity_hint));
  context.editLogicGraph().arcs.reserve(std::max(graph.arcs.size(), graph.arc_capacity_hint));
  context.editLogicGraph().launches.reserve(graph.launches.size());
  context.editLogicGraph().checks.reserve(graph.checks.size());
  if (context.live_pins && graph.net_capacity_hint != 0U && context.live_pins->nets.empty()) {
    context.live_pins->nets.reserve(graph.net_capacity_hint);
  }
  for (const auto& source_node : graph.nodes) {
    if (source_node.pin_name.empty()) {
      failure_reason = "timing_graph_node_name_empty";
      return false;
    }
    if (source_node.source_pin && context.live_pins && context.live_pins->ids.contains(source_node.source_pin)) {
      continue;
    }
    if (const auto existing = context.node_id_by_name.find(source_node.pin_name); existing != context.node_id_by_name.end()) {
      if (source_node.source_pin != nullptr && context.live_pins) {
        context.live_pins->ids.try_emplace(source_node.source_pin, FastStaPointIndexOf(existing->second));
      }
      auto& node = context.nodes.at(existing->second);
      // The complete graph owns non-clock pin facts. Physical buffer pairs are
      // retained, while clock reachability is re-established by the SDC/DAG
      // resolver instead of making every pin on a clock inst a clock signal.
      node.domain = FastStaNodeDomain::kLogic;
      if (node.cellMaster() == source_node.cell_master) {
        node.setInputCapPf(source_node.input_cap_pf);
        node.setInputCaps(source_node.input_cap_pf_by_timing);
        node.input_cap_profile_available = source_node.input_cap_profile_available;
        node.setUniformSlewLimit(source_node.max_slew_ns, source_node.slew_limit_from_master);
      }
      node.setPortName(source_node.port_name);
      node.setLogicFunction(source_node.logic_function);
      node.setThreeStateFunction(source_node.three_state_function);
      node.input = source_node.input;
      node.output = source_node.output;
      node.inout = source_node.inout;
      node.clock_pin = source_node.clock_pin;
      node.top_level = source_node.top_level;
      if (existing->second < snapshot_nodes.clock_node_count) {
        snapshot_nodes.overlapped.try_emplace(existing->second, FastStaPoint{source_node.x_dbu, source_node.y_dbu});
      }
      continue;
    }
    const auto node_id = context.nodes.size();
    if (source_node.source_pin != nullptr && context.live_pins) {
      context.live_pins->ids.try_emplace(source_node.source_pin, FastStaPointIndexOf(node_id));
    } else {
      context.node_id_by_name.emplace(source_node.pin_name, node_id);
    }
    FastStaNode node;
    node.source_pin = source_node.source_pin;
    const double cap = std::max(0.0, source_node.input_cap_pf);
    const double slew = std::max(0.0, source_node.max_slew_ns);
    const auto make_model = [&] {
      return context.pinModel(source_node.cell_master, source_node.port_name, source_node.logic_function, source_node.three_state_function,
                              source_node.input_cap_pf_by_timing, cap, slew);
    };
    // Live snapshots read model facts from one immutable Liberty port for
    // each master and pin name. Synthetic snapshots may supply per-pin facts.
    if (context.live_pins && node.source_pin != nullptr && !source_node.top_level) {
      auto [entry, inserted] = snapshot_nodes.live_pin_models[source_node.cell_master].try_emplace(source_node.port_name);
      if (inserted) {
        entry->second = make_model();
      }
      const auto* port_model = entry->second;
      node.source_model = port_model->input_cap_pf == cap && port_model->max_slew_ns == slew
                              ? port_model
                              : context.pinModel(source_node.cell_master, source_node.port_name, source_node.logic_function, source_node.three_state_function,
                                                 port_model->capacitance, cap, slew);
    } else {
      node.source_model = make_model();
    }
    if (node.source_pin == nullptr) {
      node.setName(source_node.pin_name);
      node.setInstName(source_node.inst_name);
    }
    node.pin_name_is_canonical = true;
    node.location = {source_node.x_dbu, source_node.y_dbu};
    node.physical_orientation = source_node.physical_orientation;
    node.input_cap_profile_available = source_node.input_cap_profile_available;
    node.slew_limit_from_master = source_node.slew_limit_from_master;
    node.top_level = source_node.top_level;
    node.domain = FastStaNodeDomain::kLogic;
    node.input = source_node.input;
    node.output = source_node.output;
    node.inout = source_node.inout;
    node.clock_pin = source_node.clock_pin;
    context.nodes.push_back(std::move(node));
  }
  if (const auto join_failure = validateTimingGraphJoins(graph, snapshot_nodes); join_failure.has_value()) {
    failure_reason = join_failure.value();
    return false;
  }

  struct SignalBatch
  {
    std::shared_ptr<std::vector<FastStaRcSegment>> segments = std::make_shared<std::vector<FastStaRcSegment>>();
    std::vector<FastStaSignalRc> nets;
  };
  std::shared_ptr<SignalBatch> signal_batch;
  if (!graph.nets.empty()) {
    signal_batch = std::make_shared<SignalBatch>();
    context.signal_rc_storage.push_back(signal_batch);
    signal_batch->nets.reserve(graph.nets.size());
    std::size_t segment_count = 0U;
    for (const auto& net : graph.nets) {
      segment_count += net.rc_segments.size();
    }
    signal_batch->segments->reserve(segment_count);
  }
  for (const auto& source_net : graph.nets) {
    if (source_net.net_name.empty() || source_net.driver_pin.empty() || source_net.load_pins.empty()) {
      failure_reason = "timing_graph_net_is_incomplete:" + source_net.net_name;
      return false;
    }
    if (source_net.source_net && context.live_pins && context.live_pins->nets.contains(source_net.source_net)) {
      continue;
    }
    if (const auto existing = context.net_id_by_name.find(source_net.net_name); existing != context.net_id_by_name.end()) {
      const auto& net = context.nets.at(existing->second);
      // A routed candidate owns its RC. An unchanged, unrouted clock net may
      // reuse the physical input RC only with identical terminals and positions.
      if (!net.external_pad_boundary && net.parasitic().rc_nodes.empty() && matchesSnapshotNet(source_net, net, context, snapshot_nodes)
          && !ApplySignalNetRc(source_net, existing->second, context, failure_reason)) {
        return false;
      }
      continue;
    }
    const auto driver_iter = snapshot_nodes.find(source_net.driver_pin, source_net.source_driver);
    if (!driver_iter) {
      failure_reason = "timing_graph_driver_pin_unindexed:" + source_net.driver_pin;
      return false;
    }
    const auto find_load = [&](std::size_t index) {
      return snapshot_nodes.find(source_net.load_pins[index], source_net.source_loads.empty() ? nullptr : source_net.source_loads[index]);
    };
    bool superseded = std::ranges::any_of(context.nodes.at(driver_iter->id).output_net_ids,
                                          [&](auto id) { return context.nets.at(id).domain == FastStaNetDomain::kClock; });
    for (std::size_t index = 0; !superseded && index < source_net.load_pins.size(); ++index) {
      if (const auto node = find_load(index)) {
        const auto incoming = context.nodes.at(node->id).incoming_net_id;
        superseded = incoming < context.nets.size() && context.nets.at(incoming).domain == FastStaNetDomain::kClock;
      }
    }
    if (superseded) {
      continue;
    }
    FastStaNet net;
    net.source_net = source_net.source_net;
    if (net.source_net == nullptr) {
      net.setName(source_net.net_name);
    }
    net.setDriver(driver_iter->id);
    net.domain = FastStaNetDomain::kLogic;
    const auto csr_begin = context.logicGraph().signal_net_loads.size();
    FastStaNodeId previous_load = kInvalidFastStaNodeId;
    for (std::size_t index = 0; index < source_net.load_pins.size(); ++index) {
      const auto load_iter = find_load(index);
      if (!load_iter || load_iter->id == net.driver_node_id) {
        failure_reason = "timing_graph_load_pin_unindexed:" + source_net.load_pins[index];
        return false;
      }
      if (load_iter->id != previous_load) {
        context.editLogicGraph().signal_net_loads.push_back(load_iter->id);
        previous_load = load_iter->id;
      }
      context.nodes.at(load_iter->id).incoming_net_id = context.nets.size();
    }
    net.load_begin = FastStaPointIndexOf(csr_begin);
    net.load_count = FastStaPointIndexOf(context.logicGraph().signal_net_loads.size() - csr_begin);
    const auto net_id = context.nets.size();
    if (net.source_net && context.live_pins) {
      context.live_pins->nets.emplace(net.source_net, FastStaPointIndexOf(net_id));
    } else {
      context.net_id_by_name.emplace(net.name(), net_id);
    }
    context.nodes.at(net.driver_node_id).output_net_ids.push_back(net_id);
    auto& signal = signal_batch->nets.emplace_back();
    signal.segment_storage = signal_batch->segments;
    signal.segment_begin = FastStaPointIndexOf(signal_batch->segments->size());
    signal.segment_count = FastStaPointIndexOf(source_net.rc_segments.size());
    signal.wire_resistance_ohm = source_net.wire_resistance_ohm;
    signal.total_wirelength_dbu = source_net.total_wirelength_dbu;
    signal.max_fanout = std::max(0.0, environment.max_fanout);
    appendSignalSegments(source_net, *signal_batch->segments);
    net.signal_rc = &signal;
    net.wire_cap_pf = source_net.wire_cap_pf;
    context.nets.push_back(std::move(net));
  }

  using ArcKey = std::tuple<std::string_view, std::string_view, std::string_view>;
  using ArcSymbols = std::array<FastStaSymbolId, 3>;
  boost::unordered_flat_map<ArcKey, ArcSymbols, boost::hash<ArcKey>> imported_arcs;
  using LaunchKey = std::tuple<std::string_view, std::string_view, std::string_view, WrapperTimingTransition>;
  boost::unordered_flat_map<LaunchKey, ArcSymbols, boost::hash<LaunchKey>> imported_launches;
  boost::unordered_flat_map<ArcKey, ArcSymbols, boost::hash<ArcKey>> imported_checks;
  const auto symbols = [&](const std::string& cell, const std::string& first, const std::string& second) {
    return ArcSymbols{context.intern(cell), context.intern(first), context.intern(second)};
  };
  for (const auto& source_arc : graph.arcs) {
    const auto from_iter = snapshot_nodes.find(source_arc.input_pin, source_arc.source_input);
    const auto to_iter = snapshot_nodes.find(source_arc.output_pin, source_arc.source_output);
    if (!from_iter || !to_iter || source_arc.cell_master.empty() || source_arc.input_port.empty() || source_arc.output_port.empty()) {
      failure_reason = "timing_graph_arc_is_incomplete:" + (source_arc.source_input ? wrapper.timingPinName(source_arc.source_input) : source_arc.inst_name);
      return false;
    }
    // Immutable signal connectivity does not make an original buffer master
    // immutable: accepted CTS sizing is owned by the current Design overlay.
    const auto& cell_master = context.nodes.at(from_iter->id).cellMaster();
    if (cell_master.empty() || context.nodes.at(to_iter->id).cellMaster() != cell_master) {
      failure_reason
          = "timing_graph_arc_master_join_invalid:" + (source_arc.source_input ? wrapper.timingPinName(source_arc.source_input) : source_arc.inst_name);
      return false;
    }
    const auto [entry, inserted] = imported_arcs.try_emplace({cell_master, source_arc.input_port, source_arc.output_port});
    if (inserted) {
      const auto liberty = context.liberty_cell_by_master.find(cell_master);
      const bool known = liberty != context.liberty_cell_by_master.end() && std::ranges::any_of(liberty->second.timing_arcs, [&](const auto& arc) {
                           return arc.from_port == source_arc.input_port && arc.to_port == source_arc.output_port;
                         });
      if (!known) {
        const auto model = FastStaLiberty::extractCellArc(wrapper, cell_master, source_arc.input_port, source_arc.output_port);
        if (!model) {
          failure_reason = "timing_graph_liberty_arc_unavailable:" + cell_master + ":" + source_arc.input_port + ":" + source_arc.output_port;
          return false;
        }
        MergeLibertyCell(*model, context);
      }
      entry->second = symbols(cell_master, source_arc.input_port, source_arc.output_port);
    }
    const auto& [master, from, to] = entry->second;
    context.editLogicGraph().arcs.push_back(FastStaTimingArc{.from_node_id = FastStaPointIndexOf(from_iter->id),
                                                             .to_node_id = FastStaPointIndexOf(to_iter->id),
                                                             .cell_master = master,
                                                             .from_port = from,
                                                             .to_port = to,
                                                             .positive_unate = source_arc.positive_unate,
                                                             .negative_unate = source_arc.negative_unate,
                                                             .clock_gate_boundary = source_arc.clock_gate_boundary});
  }
  for (const auto& source_launch : graph.launches) {
    const auto output_iter = snapshot_nodes.find(source_launch.output_pin, source_launch.source_output);
    const auto clock_iter = snapshot_nodes.idOf(source_launch.clock_pin, source_launch.source_clock);
    if (!output_iter || clock_iter == kInvalidFastStaNodeId) {
      failure_reason = "timing_graph_launch_node_join_invalid:" + source_launch.output_pin + ":" + source_launch.clock_pin;
      return false;
    }
    const auto [entry, inserted]
        = imported_launches.try_emplace({source_launch.cell_master, source_launch.clock_port, source_launch.output_port, source_launch.clock_transition});
    if (inserted) {
      const auto model = FastStaLiberty::extractLaunchArc(wrapper, source_launch.cell_master, source_launch.clock_port, source_launch.output_port,
                                                          toFastStaTransition(source_launch.clock_transition));
      if (!model.has_value()) {
        failure_reason = "timing_graph_launch_arc_unavailable:" + source_launch.cell_master + ":" + source_launch.clock_port + ":" + source_launch.output_port;
        return false;
      }
      MergeLibertyCell(*model, context);
      entry->second = symbols(source_launch.cell_master, source_launch.clock_port, source_launch.output_port);
    }
    const auto& [master, clock, output] = entry->second;
    context.editLogicGraph().launches.push_back(FastStaTimingLaunch{
        .output_node_id = FastStaPointIndexOf(output_iter->id),
        .clock_node_id = FastStaPointIndexOf(clock_iter),
        .cell_master = master,
        .clock_port = clock,
        .output_port = output,
        .clock_transition = toFastStaTransition(source_launch.clock_transition),
    });
  }
  for (const auto& source_check : graph.checks) {
    const auto data_iter = snapshot_nodes.find(source_check.data_pin, source_check.source_data);
    const auto clock_iter = snapshot_nodes.idOf(source_check.clock_pin, source_check.source_clock);
    if (!data_iter || clock_iter == kInvalidFastStaNodeId) {
      failure_reason = "timing_graph_check_node_join_invalid:" + source_check.data_pin + ":" + source_check.clock_pin;
      return false;
    }
    const auto [entry, inserted] = imported_checks.try_emplace({source_check.cell_master, source_check.clock_port, source_check.data_port});
    if (inserted) {
      entry->second = symbols(source_check.cell_master, source_check.clock_port, source_check.data_port);
    }
    const auto& [master, clock, data] = entry->second;
    context.editLogicGraph().checks.push_back(FastStaTimingCheck{
        .data_node_id = FastStaPointIndexOf(data_iter->id),
        .clock_node_id = FastStaPointIndexOf(clock_iter),
        .cell_master = master,
        .clock_port = clock,
        .data_port = data,
        .kind = source_check.kind == WrapperTimingCheckKind::kSetup ? FastStaTimingCheckKind::kSetup : FastStaTimingCheckKind::kHold,
        .clock_transition = toFastStaTransition(source_check.clock_transition),
        .clock_gating = source_check.clock_gating,
        .asynchronous = source_check.asynchronous,
    });
  }
  return true;
}

void orderChecks(FastStaContext& context)
{
  std::ranges::stable_sort(context.editLogicGraph().checks, {},
                           [](const auto& check) { return std::tuple{check.data_node_id, check.clock_node_id, check.clock_transition}; });
}

auto buildArcIndex(FastStaContext& context) -> void
{
  auto index = std::make_shared<std::vector<std::vector<std::size_t>>>(context.nodes.size());
  for (std::size_t arc_id = 0U; arc_id < context.logicGraph().arcs.size(); ++arc_id) {
    const auto from = context.logicGraph().arcs[arc_id].from_node_id;
    if (from < index->size()) {
      index->at(from).push_back(arc_id);
    }
  }
  context.arc_indices_by_from_node = std::move(index);
}

}  // namespace

auto AppendTimingGraph(const FastStaEnvironment& environment, const WrapperTimingGraph& graph, FastStaContext& context, std::string& failure_reason) -> bool
{
  SnapshotNodes nodes{.context = context, .clock_node_count = context.nodes.size(), .overlapped = {}, .live_pin_models = {}};
  if (!appendTimingBatch(environment, graph, context, nodes, failure_reason)) {
    return false;
  }
  orderChecks(context);
  buildArcIndex(context);
  for (auto& net : context.nets) {
    if (net.domain == FastStaNetDomain::kLogic && !net.signal_rc) {
      net.editClockState().max_fanout = std::max(0.0, environment.max_fanout);
    }
  }
  return true;
}

auto AppendLiveTimingGraph(const FastStaEnvironment& environment, FastStaContext& context, std::string& failure_reason) -> bool
{
  Monitor monitor;
  context.live_pins = std::make_shared<FastStaLivePins>();
  SnapshotNodes nodes{.context = context, .clock_node_count = context.nodes.size(), .overlapped = {}, .live_pin_models = {}};
  std::array<std::size_t, 5U> counts{};
  std::vector<ClockWireRect> signal_bounds;
  const bool build_occupancy = context.clock_wire_technology && !context.clock_wire_occupancy;
  const auto source = environment.wrapper->collectTimingGraph(
      [&](const WrapperTimingGraph& batch) {
        counts[0] += batch.nodes.size();
        counts[1] += batch.nets.size();
        counts[2] += batch.arcs.size();
        counts[3] += batch.launches.size();
        counts[4] += batch.checks.size();
        return appendTimingBatch(environment, batch, context, nodes, failure_reason);
      },
      build_occupancy ? &signal_bounds : nullptr);
  if (!source.complete()) {
    if (failure_reason.empty()) {
      failure_reason = source.diagnostic;
    }
    return false;
  }
  orderChecks(context);
  buildArcIndex(context);
  if (build_occupancy) {
    context.clock_wire_occupancy = environment.wrapper->buildClockWireOccupancy(*context.clock_wire_technology, signal_bounds);
  }
  std::vector<ClockWireRect>{}.swap(signal_bounds);
  (void) Utility::releaseMemory();
  CTSLOG.info(Loc::current(), "FastSTA timing graph: nodes=", counts[0], ", nets=", counts[1], ", arcs=", counts[2], ", launches=", counts[3],
              ", checks=", counts[4], ", graph_construction_runtime_s=", source.graph_construction_runtime_s,
              ", logic_rc_construction_runtime_s=", source.logic_rc_construction_runtime_s, ", snapshot_wall_s=", monitor.getElapsedSeconds(),
              ", snapshot_cpu_s=", monitor.getCPUSeconds(), ", phase=pre_synthesis.");
  return true;
}

auto CollectClocks(const FastStaBuildInput& input) -> std::vector<const Clock*>
{
  std::vector<const Clock*> clocks;
  if (input.clock != nullptr && !input.use_design_clock_order) {
    clocks.push_back(input.clock);
  }
  if (input.committed_design != nullptr) {
    for (const auto* clock : input.committed_design->get_clocks()) {
      if (clock != nullptr && (input.use_design_clock_order || clock != input.clock)) {
        clocks.push_back(clock);
      }
    }
  }
  return clocks;
}

auto CollectClockRouteGeometry(const ClockLayout& layout, std::size_t clock_index, const std::unordered_set<std::string>* dirty_nets)
    -> FastStaClockRouteGeometry
{
  FastStaClockRouteGeometry geometry{.design_dbu_per_um = layout.get_design_dbu_per_um(), .clock_nets = {}};
  const auto* clock = layout.findClock(clock_index);
  if (clock == nullptr || (dirty_nets != nullptr && dirty_nets->empty())) {
    return geometry;
  }
  geometry.clock_nets.reserve(dirty_nets == nullptr ? clock->nets.size() : std::min(clock->nets.size(), dirty_nets->size()));
  for (const auto& net : clock->nets) {
    if (dirty_nets != nullptr && !dirty_nets->contains(net.net_name)) {
      continue;
    }
    FastStaClockNetRouteGeometry route{.net_name = net.net_name, .routed_segments = {}};
    route.routed_segments.reserve(net.routed_segments.size());
    for (const auto& segment : net.routed_segments) {
      if (!segment.routed || segment.degraded) {
        continue;
      }
      route.routed_segments.push_back(
          FastStaRcSegment{.begin = {segment.begin.get_x(), segment.begin.get_y()}, .end = {segment.end.get_x(), segment.end.get_y()}});
    }
    if (!route.routed_segments.empty()) {
      geometry.clock_nets.push_back(std::move(route));
    }
  }
  return geometry;
}

auto CollectRoutes(const FastStaBuildInput& input, const std::unordered_set<std::string>* dirty_nets) -> std::vector<FastStaClockRouteGeometry>
{
  std::vector<FastStaClockRouteGeometry> routes;
  if (input.committed_design != nullptr && input.committed_layout != nullptr) {
    for (std::size_t index = 0U; index < input.committed_design->get_clocks().size(); ++index) {
      routes.push_back(CollectClockRouteGeometry(*input.committed_layout, index, dirty_nets));
    }
  } else if (input.route_geometry != nullptr) {
    routes.push_back(*input.route_geometry);
  }
  return routes;
}

auto RoutesMatch(const std::vector<FastStaClockRouteGeometry>& lhs, const std::vector<FastStaClockRouteGeometry>& rhs) -> bool
{
  if (lhs.size() != rhs.size()) {
    return false;
  }
  for (std::size_t index = 0U; index < lhs.size(); ++index) {
    const auto& first = lhs.at(index);
    const auto& second = rhs.at(index);
    if (first.design_dbu_per_um != second.design_dbu_per_um || first.clock_nets.size() != second.clock_nets.size()) {
      return false;
    }
    for (std::size_t net_index = 0U; net_index < first.clock_nets.size(); ++net_index) {
      const auto& first_net = first.clock_nets.at(net_index);
      const auto& second_net = second.clock_nets.at(net_index);
      if (first_net.net_name != second_net.net_name || first_net.routed_segments.size() != second_net.routed_segments.size()) {
        return false;
      }
      for (std::size_t segment_index = 0U; segment_index < first_net.routed_segments.size(); ++segment_index) {
        const auto& a = first_net.routed_segments.at(segment_index);
        const auto& b = second_net.routed_segments.at(segment_index);
        if (a.begin.x_dbu != b.begin.x_dbu || a.begin.y_dbu != b.begin.y_dbu || a.end.x_dbu != b.end.x_dbu || a.end.y_dbu != b.end.y_dbu
            || a.resistance_ohm != b.resistance_ohm || a.capacitance_pf != b.capacitance_pf || a.electrical_values_valid != b.electrical_values_valid) {
          return false;
        }
      }
    }
  }
  return true;
}

}  // namespace icts::fast_sta

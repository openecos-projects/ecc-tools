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
 * @file FastSTAClockOverlay.cc
 * @author Dawn Li (dawnli619215645@gmail.com)
 * @date 2026-09-13
 * @brief Validate, splice and extract dependency-matched clock topology.
 */

#include "FastSTAClockOverlay.hh"

#include <algorithm>
#include <array>
#include <cstddef>
#include <memory>
#include <optional>
#include <queue>
#include <set>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "FastSTABuilder.hh"
#include "FastSTAClockNetParasitic.hh"
#include "FastSTAClockState.hh"
#include "FastSTAClockTiming.hh"
#include "FastSTAClockTree.hh"
#include "FastSTAGraphImport.hh"
#include "FastSTALiberty.hh"
#include "FastSTAParasitics.hh"
#include "FastSTATypes.hh"
#include "TimingConstraints.hh"
#include "design/Clock.hh"
#include "design/ClockLayout.hh"
#include "design/Design.hh"
#include "io/Wrapper.hh"
#include "liberty_model/FastSTALibertyModel.hh"

namespace icts {
namespace fast_sta {

namespace {

auto collectClockSinkNodeIds(const FastStaContext& context, const Clock& clock) -> std::vector<FastStaNodeId>
{
  std::vector<FastStaNodeId> sink_ids;
  sink_ids.reserve(clock.get_loads().size());
  for (const auto* load : clock.get_loads()) {
    const auto node = context.node_id_by_name.find(Design::getPinFullName(load));
    if (node != context.node_id_by_name.end()) {
      sink_ids.push_back(node->second);
    }
  }
  return sink_ids;
}

}  // namespace

auto RequiresPropagationBufferModel(const FastStaNode& node) -> bool
{
  return node.kind == FastStaNodeKind::kBufferInput || node.kind == FastStaNodeKind::kBufferOutput;
}

auto AppendClock(const Clock& clock, bool owner, FastStaContext& context, std::string& failure_reason, FastStaClockScope* out_scope) -> bool
{
  context.clock_wire_physical_environment.reset();
  auto clock_graph = FastStaClockTree::buildFromClock(clock);
  const bool first_clock = context.nodes.empty() && context.nets.empty() && context.node_id_by_name.empty();
  if (first_clock) {
    context.nodes.reserve(clock_graph.nodes.size());
    context.nets.reserve(clock_graph.nets.size());
    // The first clock retains the graph's node IDs. Transfer its existing
    // indexes instead of allocating and hashing every pin a second time.
    context.node_id_by_name = std::move(clock_graph.node_id_by_name);
    context.buffer_input_node_id_by_inst = std::move(clock_graph.buffer_input_node_id_by_inst);
    context.buffer_output_node_id_by_inst = std::move(clock_graph.buffer_output_node_id_by_inst);
  }
  std::vector<FastStaNodeId> node_ids;
  node_ids.reserve(clock_graph.nodes.size());
  for (auto& source : clock_graph.nodes) {
    auto id = context.nodes.size();
    bool inserted = true;
    if (!first_clock) {
      const auto entry = context.node_id_by_name.try_emplace(source.name(), id);
      id = entry.first->second;
      inserted = entry.second;
    }
    node_ids.push_back(id);
    if (inserted) {
      source.incoming_net_id = kInvalidFastStaNetId;
      source.output_net_ids.clear();
      context.nodes.push_back(std::move(source));
    } else {
      auto& current = context.nodes.at(id);
      if (current.instName() != source.instName() || current.cellMaster() != source.cellMaster() || current.location.x_dbu != source.location.x_dbu
          || current.location.y_dbu != source.location.y_dbu || current.physical_orientation != source.physical_orientation) {
        failure_reason = "clock_overlay_pin_identity_conflict:" + source.name();
        return false;
      }
      // Shared/generated boundaries keep their physical propagation role. The SDC
      // resolver subsequently assigns clock-source semantics independently.
      if (RequiresPropagationBufferModel(source) || current.kind == FastStaNodeKind::kSink) {
        current.kind = source.kind;
      }
    }
    const auto& current = context.nodes.at(id);
    if (!first_clock && current.kind == FastStaNodeKind::kBufferInput) {
      context.buffer_input_node_id_by_inst[current.instName()] = id;
    } else if (!first_clock && current.kind == FastStaNodeKind::kBufferOutput) {
      context.buffer_output_node_id_by_inst[current.instName()] = id;
    }
  }
  if (owner || out_scope != nullptr) {
    auto sink_node_ids = collectClockSinkNodeIds(context, clock);
    if (owner) {
      context.owner_clock_scope_available = true;
      context.owned_clock_node_ids = node_ids;
      context.owned_clock_sink_node_ids = out_scope == nullptr ? std::move(sink_node_ids) : sink_node_ids;
    }
    if (out_scope != nullptr) {
      out_scope->clock_name = clock.get_clock_name();
      out_scope->clock_net_name = clock.get_clock_net_name();
      out_scope->clock_period_ns = clock.get_clock_period_ns();
      const auto source = context.node_id_by_name.find(Design::getPinFullName(clock.get_clock_source()));
      out_scope->source_node_id = source != context.node_id_by_name.end() ? source->second : kInvalidFastStaNodeId;
      out_scope->owned_clock_node_ids = node_ids;
      out_scope->owned_clock_sink_node_ids = std::move(sink_node_ids);
    }
  }
  // A node ID is dense within this overlay. Mark it with the current
  // net's visit number instead of allocating a hash table for every net.
  std::vector<std::size_t> load_visit(context.nodes.size(), 0U);
  std::size_t visit = 0U;
  for (auto& net : clock_graph.nets) {
    if (net.driver_node_id >= node_ids.size()) {
      failure_reason = "clock_overlay_driver_unavailable:" + net.name();
      return false;
    }
    net.setDriver(node_ids.at(net.driver_node_id));
    ++visit;
    auto& loads = net.mutableLoads();
    for (auto& load : loads) {
      if (load >= node_ids.size()) {
        failure_reason = "clock_overlay_load_unavailable:" + net.name();
        return false;
      }
      load = node_ids.at(load);
      if (load == net.driver_node_id || load_visit[load] == visit) {
        failure_reason = "clock_overlay_load_duplicate:" + net.name();
        return false;
      }
      load_visit[load] = visit;
    }
    if (const auto existing = context.net_id_by_name.find(net.name()); existing != context.net_id_by_name.end()) {
      const auto& current = context.nets.at(existing->second);
      if (current.driver_node_id != net.driver_node_id || current.external_pad_boundary != net.external_pad_boundary
          || context.netLoads(current).size() != loads.size()
          || !std::ranges::all_of(context.netLoads(current), [&](auto load) -> bool { return load_visit[load] == visit; })) {
        failure_reason = "clock_overlay_net_identity_conflict:" + net.name();
        return false;
      }
      continue;
    }
    const auto net_id = context.nets.size();
    for (const auto load : context.netLoads(net)) {
      auto& node = context.nodes.at(load);
      if (node.incoming_net_id != kInvalidFastStaNetId) {
        failure_reason = "clock_overlay_load_has_multiple_nets:" + node.name();
        return false;
      }
      node.incoming_net_id = net_id;
    }
    context.nodes.at(net.driver_node_id).output_net_ids.push_back(net_id);
    if (!first_clock) {
      context.net_id_by_name.emplace(net.name(), net_id);
    }
    context.nets.push_back(std::move(net));
  }
  if (first_clock) {
    context.net_id_by_name = std::move(clock_graph.net_id_by_name);
  }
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
      if (segment.routed && !segment.degraded) {
        route.routed_segments.push_back(
            FastStaRcSegment{.begin = {segment.begin.get_x(), segment.begin.get_y()}, .end = {segment.end.get_x(), segment.end.get_y()}});
      }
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

}  // namespace fast_sta

using fast_sta::AppendClock;
using fast_sta::CollectClocks;
using fast_sta::CollectRoutes;
using fast_sta::RoutesMatch;

namespace {

auto editedPinLocation(const Wrapper& wrapper, const PreexistingInstEdit& edit, const std::string& port) -> std::optional<FastStaPoint>
{
  const auto geometry = wrapper.queryCellMasterGeometry(edit.new_master);
  const auto oriented = geometry && edit.new_orientation ? geometry->oriented(*edit.new_orientation) : std::nullopt;
  if (!oriented || !oriented->signal_pin_offsets.contains(port)) {
    return std::nullopt;
  }
  const auto point = edit.new_location + oriented->signal_pin_offsets.at(port);
  return FastStaPoint{.x_dbu = point.get_x(), .y_dbu = point.get_y()};
}

auto sourceEditMatches(const Wrapper& wrapper, const FastStaNode& node, const PreexistingInstEdit& edit) -> bool
{
  const auto location = editedPinLocation(wrapper, edit, node.portName());
  return node.instName() == edit.inst_name && node.cellMaster() == edit.new_master && node.physical_orientation == edit.new_orientation && location
         && location->x_dbu == node.location.x_dbu && location->y_dbu == node.location.y_dbu;
}

auto updateResidentPin(const Wrapper& wrapper, FastStaNode& node, const PreexistingInstEdit& edit) -> bool
{
  const auto location = editedPinLocation(wrapper, edit, node.portName());
  if (!location || (node.cellMaster() != edit.original_master && node.cellMaster() != edit.new_master)) {
    return false;
  }
  node.setCellMaster(edit.new_master);
  node.location = *location;
  node.physical_orientation = edit.new_orientation;
  Inst cell(edit.inst_name, edit.new_master, InstType::kMux, edit.new_location);
  const Pin pin(node.portName(), node.input ? PinType::kIn : PinType::kOut, {location->x_dbu, location->y_dbu}, &cell);
  if (!edit.resize_input.empty()) {
    const auto slew = wrapper.queryLibertyPinSlewLimit(&pin);
    if (!slew) {
      return false;
    }
    node.setUniformSlewLimit(*slew, true);
  }
  if (node.input) {
    const auto cap = wrapper.queryPinCapacitance(&pin);
    if (!cap) {
      return false;
    }
    node.setInputCapPf(*cap);
    FastStaPinCaps caps;
    for (const auto& [i, early] : {std::pair{0U, true}, std::pair{1U, false}}) {
      for (const auto& [j, edge] : {std::pair{0U, WrapperTimingTransition::kRise}, std::pair{1U, WrapperTimingTransition::kFall}}) {
        const auto profile = wrapper.queryPinCapacitance(&pin, early, edge);
        if (!profile) {
          return false;
        }
        caps.at(i).at(j) = *profile;
      }
    }
    node.setInputCaps(caps);
    node.input_cap_profile_available = true;
    if (const auto slew = wrapper.queryLibertyPinSlewLimit(&pin); slew) {
      node.setUniformSlewLimit(*slew, true);
    }
  }
  return true;
}

auto detachNet(FastStaContext& context, FastStaNetId id) -> void
{
  const auto& net = context.nets.at(id);
  if (net.driver_node_id < context.nodes.size()) {
    context.nodes.at(net.driver_node_id).output_net_ids.erase(id);
  }
  for (const auto load : context.netLoads(net)) {
    if (context.nodes.at(load).incoming_net_id == id) {
      context.nodes.at(load).incoming_net_id = kInvalidFastStaNetId;
    }
  }
}

auto refreshResidentSignalNet(FastStaContext& context, FastStaNetId id, std::string& failure) -> bool
{
  auto& net = context.nets.at(id);
  if (net.driver_node_id >= context.nodes.size() || context.netLoads(net).empty()) {
    failure = "clock_topology_incident_signal_net_invalid:" + net.name();
    return false;
  }
  std::vector<Point<int>> terminals;
  const auto add = [&](FastStaNodeId node) -> void {
    const auto& location = context.nodes.at(node).location;
    terminals.emplace_back(location.x_dbu, location.y_dbu);
  };
  add(net.driver_node_id);
  for (const auto load : context.netLoads(net)) {
    add(load);
  }
  WrapperTimingNet rc{.net_name = net.name(), .load_pins = {}, .rc_segments = {}};
  if (!context.wrapper->rebuildSignalNetRc(terminals, rc)) {
    failure = "clock_topology_incident_signal_rc_unavailable:" + net.name();
    return false;
  }
  const auto max_fanout = net.maxFanout();
  net.clearParasitic();
  net.signal_rc = nullptr;
  return fast_sta::ApplySignalNetRc(rc, id, context, failure, max_fanout);
}

}  // namespace

auto FastStaBuilder::projectSourceEdits(Wrapper& wrapper, const PreexistingClockEdits& edits, WrapperTimingGraph& graph) -> std::optional<std::string>
{
  std::unordered_set<std::string> moved;
  std::unordered_map<std::string, Point<int>> coordinates;
  std::erase_if(graph.nodes, [&](const auto& node) -> bool { return edits.absorbsPin(node.pin_name); });
  for (auto& pin : graph.nodes) {
    if (const auto edit = edits.inst_edits.find(pin.inst_name); edit != edits.inst_edits.end()) {
      FastStaNode node;
      node.setName(pin.pin_name);
      node.setInstName(pin.inst_name);
      node.setCellMaster(pin.cell_master);
      node.setUniformSlewLimit(pin.max_slew_ns, node.slew_limit_from_master);
      node.setPortName(pin.port_name);
      node.input = pin.input;
      if (!updateResidentPin(wrapper, node, edit->second)) {
        return "clock_topology_edited_pin_unavailable:" + pin.pin_name;
      }
      moved.insert(pin.pin_name);
      pin.cell_master = node.cellMaster();
      pin.x_dbu = node.location.x_dbu;
      pin.y_dbu = node.location.y_dbu;
      pin.physical_orientation = node.physical_orientation;
      pin.input_cap_pf = node.inputCapPf();
      pin.input_cap_pf_by_timing = node.inputCaps();
      pin.input_cap_profile_available = node.input_cap_profile_available;
      pin.max_slew_ns = node.maxSlewNs();
    }
    coordinates.emplace(pin.pin_name, Point<int>{pin.x_dbu, pin.y_dbu});
  }
  std::erase_if(graph.nets,
                [&](const auto& net) -> bool { return edits.absorbed_preexisting_net_names.contains(net.net_name) || edits.absorbsPin(net.driver_pin); });
  std::erase_if(graph.arcs, [&](const auto& arc) -> bool { return edits.absorbsPin(arc.input_pin) || edits.absorbsPin(arc.output_pin); });
  for (auto& arc : graph.arcs) {
    if (const auto edit = edits.inst_edits.find(arc.inst_name); edit != edits.inst_edits.end()) {
      arc.cell_master = edit->second.new_master;
    }
  }
  for (auto& net : graph.nets) {
    const auto erased = std::erase_if(net.load_pins, [&](const auto& pin) -> bool { return edits.absorbsPin(pin); });
    if (net.load_pins.empty() || (erased == 0U && !moved.contains(net.driver_pin) && std::ranges::none_of(net.load_pins, [&](const auto& pin) -> bool {
                                    return moved.contains(pin);
                                  }))) {
      continue;
    }
    std::vector<Point<int>> points{coordinates.at(net.driver_pin)};
    for (const auto& pin : net.load_pins) {
      points.push_back(coordinates.at(pin));
    }
    if (!wrapper.rebuildSignalNetRc(points, net)) {
      return "clock_topology_incident_signal_rc_unavailable:" + net.net_name;
    }
  }
  std::erase_if(graph.nets, [](const auto& net) -> bool { return net.load_pins.empty(); });
  return std::nullopt;
}

auto FastStaBuilder::needsResidentSourceEdits(const FastStaContext& context, const PreexistingClockEdits& edits) -> bool
{
  for (const auto& [name, inst] : edits.absorbed_insts) {
    for (const auto& pin : inst.pin_names) {
      if (context.findNodeId(pin) != kInvalidFastStaNodeId) {
        return true;
      }
    }
  }
  for (const auto& name : edits.absorbed_preexisting_net_names) {
    if (context.findNetId(name) != kInvalidFastStaNetId) {
      return true;
    }
  }
  if (edits.inst_edits.empty()) {
    return false;
  }
  return std::ranges::any_of(context.nodes, [&](const auto& node) -> bool {
    const auto edit = edits.inst_edits.find(node.instName());
    return edit != edits.inst_edits.end() && !sourceEditMatches(*context.wrapper, node, edit->second);
  });
}

auto FastStaBuilder::spliceClockContext(FastStaContext& context, FastStaContext overlay, const SdcClockData& constraints,
                                        const PreexistingClockEdits* source_edits) -> std::optional<std::string>
{
  if (context.input_node_count > context.nodes.size() || context.input_net_count > context.nets.size() || context.liberty_revision != overlay.liberty_revision
      || context.wrapper != overlay.wrapper || context.dbu_per_um != overlay.dbu_per_um
      || context.owner_clock_scope_available != overlay.owner_clock_scope_available
      || (context.owner_clock_scope_available && (context.clock_name != overlay.clock_name || context.clock_net_name != overlay.clock_net_name))) {
    return "clock_topology_input_generation_mismatch";
  }
  const PreexistingClockEdits empty;
  const auto& edits = source_edits == nullptr ? empty : *source_edits;
  const bool apply_source_edits = needsResidentSourceEdits(context, edits);
  std::unordered_map<FastStaNodeId, FastStaNode> moved_pins;
  std::unordered_set<FastStaNetId> incident_signal_nets;
  std::unordered_set<FastStaNodeId> absorbed_pins;
  std::unordered_set<FastStaNetId> absorbed_nets;
  const std::unordered_set<FastStaNetId> old_clock_nets(context.clock_overlay_net_ids.begin(), context.clock_overlay_net_ids.end());
  for (const auto id : context.clock_overlay_node_ids) {
    if (id < context.input_node_count && !overlay.node_id_by_name.contains(context.nodes.at(id).name()) && !edits.absorbsPin(context.nodes.at(id).name())) {
      return "clock_topology_removed_input_pin:" + context.nodes.at(id).name();
    }
  }
  for (const auto id : context.clock_overlay_net_ids) {
    if (id < context.input_net_count && !overlay.net_id_by_name.contains(context.nets.at(id).name())
        && !edits.absorbed_preexisting_net_names.contains(context.nets.at(id).name())) {
      return "clock_topology_removed_input_net:" + context.nets.at(id).name();
    }
  }
  std::unordered_set<std::string_view> verified_masters;
  for (const auto& node : overlay.nodes) {
    const auto existing = context.findNodeId(node.name());
    if (existing >= context.input_node_count) {
      continue;
    }
    const auto& previous = context.nodes.at(existing);
    const auto edit = edits.inst_edits.find(node.instName());
    if (edit != edits.inst_edits.end()) {
      if (previous.instName() != node.instName() || !sourceEditMatches(*context.wrapper, node, edit->second)
          || (previous.cellMaster() != edit->second.original_master && previous.cellMaster() != edit->second.new_master)) {
        return "clock_topology_changed_input_pin:" + node.name();
      }
      if (previous.cellMaster() != node.cellMaster() && verified_masters.insert(node.instName()).second) {
        const auto to = overlay.liberty_cell_by_master.find(node.cellMaster());
        if (to == overlay.liberty_cell_by_master.end()) {
          return "clock_topology_incompatible_input_master:" + node.name();
        }
        const auto compatible
            = edit->second.resize_input.empty()
                  ? context.wrapper->queryCompatibleMasters(previous.cellMaster(), to->second.input_port, to->second.output_port)
                  : context.wrapper->queryClockResizeMasters(edit->second.original_master, edit->second.resize_input, edit->second.resize_output);
        if (std::ranges::find(compatible, node.cellMaster()) == compatible.end()) {
          return "clock_topology_incompatible_input_master:" + node.name();
        }
      }
      continue;
    }
    if (previous.instName() != node.instName() || previous.location.x_dbu != node.location.x_dbu || previous.location.y_dbu != node.location.y_dbu
        || previous.physical_orientation != node.physical_orientation) {
      return "clock_topology_changed_input_pin:" + node.name();
    }
    if (previous.cellMaster() != node.cellMaster()) {
      const auto from = context.liberty_cell_by_master.find(previous.cellMaster());
      const auto to = overlay.liberty_cell_by_master.find(node.cellMaster());
      if (context.wrapper == nullptr || !context.wrapper->queryBufferPorts(previous.cellMaster()) || !context.wrapper->queryBufferPorts(node.cellMaster())
          || from == context.liberty_cell_by_master.end() || to == overlay.liberty_cell_by_master.end() || from->second.input_port != to->second.input_port
          || from->second.output_port != to->second.output_port || from->second.timing_arc.positive_unate != to->second.timing_arc.positive_unate
          || from->second.timing_arc.negative_unate != to->second.timing_arc.negative_unate) {
        return "clock_topology_incompatible_input_master:" + node.name();
      }
    }
  }
  for (const auto& net : overlay.nets) {
    const auto existing = context.findNetId(net.name());
    if (existing < context.input_net_count && !old_clock_nets.contains(existing)) {
      return "clock_topology_replaces_logic_net:" + net.name();
    }
  }

  if (apply_source_edits) {
    for (const auto& [name, inst] : edits.absorbed_insts) {
      for (const auto& pin : inst.pin_names) {
        if (overlay.node_id_by_name.contains(pin)) {
          return "clock_topology_retired_pin_reintroduced:" + pin;
        }
        if (const auto found = context.findNodeId(pin); found != kInvalidFastStaNodeId) {
          absorbed_pins.insert(found);
        }
      }
    }
    for (const auto& name : edits.absorbed_preexisting_net_names) {
      if (overlay.net_id_by_name.contains(name)) {
        return "clock_topology_retired_net_reintroduced:" + name;
      }
      if (const auto found = context.findNetId(name); found != kInvalidFastStaNetId) {
        absorbed_nets.insert(found);
      }
    }
    for (FastStaNodeId id = 0; id < context.input_node_count; ++id) {
      const auto& resident = context.nodes.at(id);
      const auto edit = edits.inst_edits.find(resident.instName());
      if (edit == edits.inst_edits.end() || sourceEditMatches(*context.wrapper, resident, edit->second)) {
        continue;
      }
      auto node = resident;
      if (!updateResidentPin(*context.wrapper, node, edit->second)) {
        return "clock_topology_edited_pin_unavailable:" + node.name();
      }
      moved_pins.emplace(id, std::move(node));
      const auto collect = [&](FastStaNetId net) -> void {
        if (net < context.input_net_count && !old_clock_nets.contains(net) && !absorbed_nets.contains(net)) {
          incident_signal_nets.insert(net);
        }
      };
      collect(resident.incoming_net_id);
      for (const auto net : resident.output_net_ids) {
        collect(net);
      }
    }
    for (const auto& arc : context.logicGraph().arcs) {
      const auto moved = moved_pins.find(arc.from_node_id);
      if (moved == moved_pins.end()) {
        continue;
      }
      auto model = FastStaLiberty::extractCellArc(*context.wrapper, moved->second.cellMaster(), context.symbol(arc.from_port), context.symbol(arc.to_port));
      if (!model) {
        return "clock_topology_edited_liberty_arc_unavailable:" + moved->second.name();
      }
      fast_sta::MergeLibertyCell(std::move(*model), overlay);
    }
  }

  // Detach only the previous physical overlay. Original signal nets and RC
  // stay in their resident slots, including backlinks outside the clock tree.
  context.clock_wire_physical_environment.reset();
  for (const auto id : context.clock_overlay_net_ids) {
    detachNet(context, id);
  }
  for (const auto id : absorbed_nets) {
    detachNet(context, id);
    context.net_id_by_name.erase(context.nets.at(id).name());
    context.nets.at(id) = {};
    context.nets.at(id).domain = FastStaNetDomain::kAbsorbed;
    context.initial_clock_nets.erase(id);
  }
  for (const auto id : absorbed_pins) {
    auto& node = context.nodes.at(id);
    if (node.incoming_net_id != kInvalidFastStaNetId || !node.output_net_ids.empty()) {
      return "clock_topology_retired_pin_still_connected:" + node.name();
    }
    context.initial_buffer_inputs.erase(node.instName());
    context.initial_buffer_outputs.erase(node.instName());
    context.node_id_by_name.erase(node.name());
    node = {};
    node.domain = FastStaNodeDomain::kAbsorbed;
    context.initial_clock_nodes.erase(id);
  }
  if (!absorbed_pins.empty()) {
    std::erase_if(context.editLogicGraph().arcs,
                  [&](const auto& arc) -> bool { return absorbed_pins.contains(arc.from_node_id) || absorbed_pins.contains(arc.to_node_id); });
  }
  for (auto& [id, node] : moved_pins) {
    auto& resident = context.nodes.at(id);
    node.incoming_net_id = resident.incoming_net_id;
    node.output_net_ids = std::move(resident.output_net_ids);
    resident = std::move(node);
  }
  for (FastStaNodeId id = context.input_node_count; id < context.nodes.size(); ++id) {
    const auto& node = context.nodes.at(id);
    context.node_id_by_name.erase(node.name());
    context.initial_clock_nodes.erase(id);
  }
  for (FastStaNetId id = context.input_net_count; id < context.nets.size(); ++id) {
    context.net_id_by_name.erase(context.nets.at(id).name());
    context.initial_clock_nets.erase(id);
  }
  context.nodes.resize(context.input_node_count);
  context.nets.resize(context.input_net_count);
  std::erase_if(context.initial_buffer_inputs, [&](const auto& entry) -> bool { return entry.second >= context.input_node_count; });
  std::erase_if(context.initial_buffer_outputs, [&](const auto& entry) -> bool { return entry.second >= context.input_node_count; });
  std::vector<FastStaNodeId> node_ids;
  node_ids.reserve(overlay.nodes.size());
  const auto appended_nodes = std::ranges::count_if(overlay.nodes, [&](const auto& node) { return context.findNodeId(node.name()) == kInvalidFastStaNodeId; });
  context.nodes.reserve(context.nodes.size() + appended_nodes);
  const auto appended_nets = std::ranges::count_if(overlay.nets, [&](const auto& net) { return !context.net_id_by_name.contains(net.name()); });
  context.nets.reserve(context.nets.size() + appended_nets);
  for (const auto& source : overlay.nodes) {
    const auto existing = context.findNodeId(source.name());
    const bool inserted = existing == kInvalidFastStaNodeId;
    const auto id = inserted ? context.nodes.size() : existing;
    if (inserted) {
      context.node_id_by_name.emplace(source.name(), id);
    }
    node_ids.push_back(id);
    auto node = source;
    node.incoming_net_id = kInvalidFastStaNetId;
    node.output_net_ids.clear();
    if (inserted) {
      context.nodes.push_back(std::move(node));
    } else {
      auto& previous = context.nodes.at(id);
      node.incoming_net_id = previous.incoming_net_id;
      node.output_net_ids = std::move(previous.output_net_ids);
      node.top_level = previous.top_level;
      node.setPortName(previous.portName());
      node.input = previous.input;
      node.output = previous.output;
      node.inout = previous.inout;
      node.clock_pin = previous.clock_pin;
      if (node.cellMaster() == previous.cellMaster()) {
        node.setLogicFunction(previous.logicFunction());
        node.setThreeStateFunction(previous.threeStateFunction());
      }
      node.domain = context.initialNodeState(id).second;
      context.initial_clock_nodes.erase(id);
      previous = std::move(node);
    }
    if (source.kind == FastStaNodeKind::kBufferInput) {
      context.initial_buffer_inputs[source.instName()] = id;
    } else if (source.kind == FastStaNodeKind::kBufferOutput) {
      context.initial_buffer_outputs[source.instName()] = id;
    }
  }
  const auto remap = [&](FastStaNodeId id) -> FastStaNodeId { return id < node_ids.size() ? node_ids.at(id) : kInvalidFastStaNodeId; };
  context.clock_overlay_net_ids.clear();
  for (auto& net : overlay.nets) {
    net.setDriver(remap(net.driver_node_id));
    for (auto& id : net.mutableLoads()) {
      id = remap(id);
    }
    if (!net.parasitic().terminals_are_slots) {
      for (auto& rc : net.editParasitic().rc_nodes) {
        rc.terminal_node_id = remap(rc.terminal_node_id);
        for (auto& id : rc.details().terminals.empty() ? std::span<FastStaNodeId>{} : std::span(rc.editDetails().terminals)) {
          id = remap(id);
        }
      }
    }
    const auto [found, inserted] = context.net_id_by_name.try_emplace(net.name(), context.nets.size());
    const auto id = found->second;
    for (const auto load : context.netLoads(net)) {
      auto& node = context.nodes.at(load);
      if (node.incoming_net_id != kInvalidFastStaNetId) {
        return "clock_topology_load_has_multiple_nets:" + node.name();
      }
      node.incoming_net_id = id;
    }
    context.nodes.at(net.driver_node_id).output_net_ids.push_back(id);
    if (inserted) {
      context.nets.push_back(std::move(net));
    } else {
      context.initial_clock_nets.erase(id);
      context.nets.at(id) = std::move(net);
    }
    context.clock_overlay_net_ids.push_back(id);
  }
  context.clock_overlay_node_ids = std::move(node_ids);
  context.clock_scopes = std::move(overlay.clock_scopes);
  context.active_clock_scope_index.reset();
  for (auto& scope : context.clock_scopes) {
    if (scope.source_node_id < context.clock_overlay_node_ids.size()) {
      scope.source_node_id = context.clock_overlay_node_ids.at(scope.source_node_id);
    }
    for (auto& id : scope.owned_clock_node_ids) {
      id = context.clock_overlay_node_ids.at(id);
    }
    for (auto& id : scope.owned_clock_sink_node_ids) {
      id = context.clock_overlay_node_ids.at(id);
    }
  }
  context.owned_clock_node_ids.clear();
  context.owned_clock_sink_node_ids.clear();
  for (const auto id : overlay.owned_clock_node_ids) {
    context.owned_clock_node_ids.push_back(context.clock_overlay_node_ids.at(id));
  }
  for (const auto id : overlay.owned_clock_sink_node_ids) {
    context.owned_clock_sink_node_ids.push_back(context.clock_overlay_node_ids.at(id));
  }
  context.owner_clock_scope_available = overlay.owner_clock_scope_available;
  context.source_node_id
      = overlay.source_node_id < context.clock_overlay_node_ids.size() ? context.clock_overlay_node_ids.at(overlay.source_node_id) : kInvalidFastStaNodeId;
  context.clock_period_ns = overlay.clock_period_ns;
  context.clock_routes = std::move(overlay.clock_routes);
  context.constraints = constraints;
  context.buffer_input_node_id_by_inst = context.initial_buffer_inputs;
  context.buffer_output_node_id_by_inst = context.initial_buffer_outputs;
  context.clock_cell_inputs_by_output.clear();
  context.clock_cell_output_by_input.clear();
  for (auto& [name, model] : overlay.liberty_cell_by_master) {
    (void) name;
    fast_sta::MergeLibertyCell(std::move(model), context);
  }
  context.clock_receiver_liberty_by_master = std::move(overlay.clock_receiver_liberty_by_master);
  if (!moved_pins.empty() || !edits.inst_edits.empty()) {
    for (std::size_t id = 0; id < context.logicGraph().arcs.size(); ++id) {
      const auto& arc = context.logicGraph().arcs[id];
      const auto& master = context.nodes.at(arc.from_node_id).cellMaster();
      if (context.symbol(arc.cell_master) != master) {
        context.editLogicGraph().arcs[id].cell_master = context.intern(master);
      }
    }
  }
  for (const auto id : incident_signal_nets) {
    std::string failure;
    if (!refreshResidentSignalNet(context, id, failure)) {
      return failure;
    }
  }
  context.logic_preparation.reset();
  return std::nullopt;
}

auto FastStaBuilder::buildMatchingClockOverlay(const FastStaContext& context, const FastStaBuildInput& input) -> std::optional<MatchingClockOverlay>
{
  if (input.committed_design != nullptr && needsResidentSourceEdits(context, input.committed_design->preexisting_clock_edits())) {
    return std::nullopt;
  }
  if ((input.constraints != nullptr && context.input_constraints != *input.constraints) || context.propagate_all_clocks != input.propagate_all_clocks
      || context.owner_clock_scope_available != (input.clock != nullptr)
      || (input.clock != nullptr
          && (context.clock_name != input.clock->get_clock_name() || context.clock_net_name != input.clock->get_clock_net_name()
              || context.clock_period_ns != input.clock->get_clock_period_ns() || context.source_node_id >= context.nodes.size()
              || context.nodes.at(context.source_node_id).name() != Design::getPinFullName(input.clock->get_clock_source())))) {
    return std::nullopt;
  }
  MatchingClockOverlay matched;
  auto& overlay = matched.context;
  std::string reason;
  for (const auto* clock : CollectClocks(input)) {
    if (clock == nullptr || !AppendClock(*clock, clock == input.clock, overlay, reason)) {
      return std::nullopt;
    }
  }
  overlay.clock_routes = CollectRoutes(input);
  if (overlay.nodes.size() != context.clock_overlay_node_ids.size() || overlay.nets.size() != context.clock_overlay_net_ids.size()
      || !RoutesMatch(context.clock_routes, overlay.clock_routes)) {
    return std::nullopt;
  }
  matched.source_node_ids.reserve(overlay.nodes.size());
  matched.source_net_ids.reserve(overlay.nets.size());
  for (const auto& node : overlay.nodes) {
    const auto found = context.node_id_by_name.find(node.name());
    if (found == context.node_id_by_name.end()) {
      return std::nullopt;
    }
    const auto& current = context.nodes.at(found->second);
    if (node.instName() != current.instName() || node.cellMaster() != current.cellMaster() || node.location.x_dbu != current.location.x_dbu
        || node.location.y_dbu != current.location.y_dbu || node.physical_orientation != current.physical_orientation) {
      return std::nullopt;
    }
    matched.source_node_ids.push_back(found->second);
  }
  for (const auto& net : overlay.nets) {
    const auto found = context.net_id_by_name.find(net.name());
    if (found == context.net_id_by_name.end()) {
      return std::nullopt;
    }
    const auto& current = context.nets.at(found->second);
    if (context.netLoads(current).size() != overlay.netLoads(net).size()
        || context.nodes.at(current.driver_node_id).name() != overlay.nodes.at(net.driver_node_id).name()) {
      return std::nullopt;
    }
    for (std::size_t index = 0U; index < overlay.netLoads(net).size(); ++index) {
      if (context.nodes.at(context.netLoads(current)[index]).name() != overlay.nodes.at(overlay.netLoads(net)[index]).name()) {
        return std::nullopt;
      }
    }
    matched.source_net_ids.push_back(found->second);
  }
  return std::optional<MatchingClockOverlay>{std::move(matched)};
}

auto FastStaBuilder::matchesClockInput(const FastStaContext& context, const FastStaBuildInput& input) -> bool
{
  return buildMatchingClockOverlay(context, input).has_value();
}

auto FastStaBuilder::projectResidentClockBridges(FastStaContext& context, const FastStaContext& authority, const Design* committed_design,
                                                 std::vector<FastStaNodeId>* out_owned_nodes) -> void
{
  if (!authority.has_resident_owned_clock_nodes && !authority.has_reconvergent_clock_cells) {
    return;
  }
  const auto& owned = authority.owned_clock_node_ids;
  const auto* overlay = authority.clock_overlay_membership.get();
  const auto is_absorbed = [&](const FastStaNode& node) -> bool {
    return committed_design != nullptr && committed_design->preexisting_clock_edits().absorbed_insts.contains(node.instName());
  };
  const auto for_incident_nets = [&](FastStaNodeId id, const auto& visit) -> void {
    const auto& node = authority.nodes.at(id);
    if (node.incoming_net_id != kInvalidFastStaNetId) {
      visit(node.incoming_net_id);
    }
    for (const auto net : node.output_net_ids) {
      visit(net);
    }
  };

  std::unordered_set<FastStaNodeId> bridge_nodes;
  if (authority.has_resident_owned_clock_nodes && overlay != nullptr) {
    const std::unordered_set<FastStaNodeId> scope(owned.begin(), owned.end());
    std::vector<FastStaNodeId> seeds;
    std::unordered_set<FastStaNodeId> resident;
    for (const auto id : owned) {
      const auto& node = authority.nodes.at(id);
      if (node.domain != FastStaNodeDomain::kClock || is_absorbed(node)) {
        continue;
      }
      // The destination's freshly built overlay is a dense prefix. Bridges
      // appended for earlier scopes do not become seeds for this scope.
      const auto found = context.node_id_by_name.find(node.name());
      if (found != context.node_id_by_name.end() && found->second < context.clock_overlay_node_ids.size()) {
        seeds.push_back(id);
      } else if (!overlay->nodes.at(id)) {
        resident.insert(id);
      }
    }
    if (!seeds.empty() && !resident.empty()) {
      using Adjacency = std::unordered_map<FastStaNodeId, std::vector<FastStaNodeId>>;
      Adjacency forward;
      Adjacency reverse;
      const auto connect = [&](FastStaNodeId from, FastStaNodeId to) -> void {
        if (!scope.contains(from) || !scope.contains(to) || (!resident.contains(from) && !resident.contains(to))) {
          return;
        }
        forward[from].push_back(to);
        reverse[to].push_back(from);
      };
      std::unordered_set<FastStaNetId> visited_nets;
      for (const auto id : owned) {
        for_incident_nets(id, [&](FastStaNetId net_id) -> void {
          if (!overlay->nets.at(net_id) && visited_nets.insert(net_id).second) {
            const auto& net = authority.nets.at(net_id);
            if (net.domain == FastStaNetDomain::kClock) {
              for (const auto load : authority.netLoads(net)) {
                connect(net.driver_node_id, load);
              }
            }
          }
        });
        if (const auto arcs = authority.clock_cell_inputs_by_output.find(id); arcs != authority.clock_cell_inputs_by_output.end()) {
          for (const auto& arc : arcs->second) {
            connect(arc.input_node_id, id);
          }
        }
      }
      const auto reachable = [&](const Adjacency& adjacency) -> std::unordered_set<FastStaNodeId> {
        std::vector<FastStaNodeId> queue = seeds;
        std::unordered_set<FastStaNodeId> seen;
        for (std::size_t index = 0U; index < queue.size(); ++index) {
          if (const auto next = adjacency.find(queue.at(index)); next != adjacency.end()) {
            for (const auto id : next->second) {
              if (resident.contains(id) && seen.insert(id).second) {
                queue.push_back(id);
              }
            }
          }
        }
        return seen;
      };
      const auto forward_seen = reachable(forward);
      const auto backward_seen = reachable(reverse);
      for (const auto id : forward_seen) {
        if (backward_seen.contains(id)) {
          bridge_nodes.insert(id);
        }
      }
    }
  }

  std::set<FastStaNetId> bridge_nets;
  for (const auto src_id : owned) {
    if (bridge_nodes.contains(src_id)) {
      for_incident_nets(src_id, [&](FastStaNetId id) -> void {
        if (!overlay->nets.at(id)) {
          bridge_nets.insert(id);
        }
      });
      const auto& src_node = authority.nodes.at(src_id);
      FastStaNodeId dst_id = kInvalidFastStaNodeId;
      if (const auto existing = context.node_id_by_name.find(src_node.name()); existing != context.node_id_by_name.end()) {
        dst_id = existing->second;
      } else {
        FastStaNode copied = src_node;
        if (src_node.source_model) {
          copied.source_model = context.pinModel(src_node.cellMaster(), src_node.portName(), src_node.logicFunction(), src_node.threeStateFunction(),
                                                 src_node.inputCaps(), src_node.inputCapPf(), src_node.maxSlewNs());
        }
        copied.retainIdentity();
        copied.incoming_net_id = kInvalidFastStaNetId;
        copied.output_net_ids.clear();
        copied.setClockTiming({});
        copied.editSide().early_timing = {};
        copied.editSide().late_timing = {};
        copied.editSide().clock_early_timing = {};
        copied.editSide().clock_late_timing = {};
        copied.editSide().clock_worst_slew_timing = FastStaClockSlewStates<FastStaClockWorstWaveform>{};
        dst_id = context.nodes.size();
        context.node_id_by_name.emplace(copied.name(), dst_id);
        if (const auto io_caps = authority.unconstrained_io_caps.find(src_id); io_caps != authority.unconstrained_io_caps.end()) {
          context.unconstrained_io_caps.emplace(dst_id, io_caps->second);
        }
        if (!copied.cellMaster().empty()) {
          if (const auto receiver = authority.clock_receiver_liberty_by_master.find(copied.cellMaster());
              receiver != authority.clock_receiver_liberty_by_master.end()) {
            context.clock_receiver_liberty_by_master.try_emplace(copied.cellMaster(), receiver->second);
          }
        }
        context.nodes.push_back(std::move(copied));
      }
      if (out_owned_nodes != nullptr) {
        out_owned_nodes->push_back(dst_id);
      } else if (context.owner_clock_scope_available) {
        context.owned_clock_node_ids.push_back(dst_id);
      }
    }
  }

  const auto map_node = [&](FastStaNodeId src_id) -> FastStaNodeId {
    if (src_id >= authority.nodes.size()) {
      return kInvalidFastStaNodeId;
    }
    const auto found = context.node_id_by_name.find(authority.nodes.at(src_id).name());
    return found == context.node_id_by_name.end() ? kInvalidFastStaNodeId : found->second;
  };

  std::vector<FastStaNetId> appended_nets;
  bool retained_signal_storage = false;
  for (const auto src_net_id : bridge_nets) {
    const auto& src_net = authority.nets.at(src_net_id);
    if (src_net.domain != FastStaNetDomain::kClock || context.net_id_by_name.contains(src_net.name())) {
      continue;
    }
    const auto driver_dst_id = map_node(src_net.driver_node_id);
    if (driver_dst_id == kInvalidFastStaNodeId) {
      continue;
    }
    std::vector<FastStaNodeId> mapped_loads;
    std::unordered_set<FastStaNodeId> seen_loads;
    mapped_loads.reserve(authority.netLoads(src_net).size());
    for (const auto load_id : authority.netLoads(src_net)) {
      const auto load_dst_id = map_node(load_id);
      if (load_dst_id == kInvalidFastStaNodeId || load_dst_id == driver_dst_id || context.nodes.at(load_dst_id).incoming_net_id != kInvalidFastStaNetId
          || !seen_loads.insert(load_dst_id).second) {
        continue;
      }
      mapped_loads.push_back(load_dst_id);
    }
    if (mapped_loads.empty()) {
      continue;
    }
    FastStaNet copied = src_net;
    if (copied.signal_rc != nullptr && !retained_signal_storage) {
      context.signal_rc_storage.insert(context.signal_rc_storage.end(), authority.signal_rc_storage.begin(), authority.signal_rc_storage.end());
      retained_signal_storage = true;
    }
    copied.setDriver(driver_dst_id);
    copied.mutableLoads() = std::move(mapped_loads);
    copied.clearLoadRcNodes();
    copied.editClockState().clock_worst_slew_driver_timing.clear();

    std::unordered_set<FastStaNodeId> expected_dst_nodes{copied.driver_node_id};
    expected_dst_nodes.insert(context.netLoads(copied).begin(), context.netLoads(copied).end());

    const auto source_loads = authority.netLoads(src_net);
    copied.editParasitic().terminals_are_slots = false;
    for (auto& rc_node : copied.editParasitic().rc_nodes) {
      std::unordered_set<FastStaNodeId> orig_terms;
      if (rc_node.terminal_node_id != kInvalidFastStaNodeId) {
        orig_terms.insert(src_net.resolveRcTerminal(rc_node.terminal_node_id, source_loads));
      }
      for (const auto handle : rc_node.details().terminals) {
        orig_terms.insert(src_net.resolveRcTerminal(handle, source_loads));
      }

      const auto mapped_single = map_node(src_net.resolveRcTerminal(rc_node.terminal_node_id, source_loads));
      rc_node.terminal_node_id = expected_dst_nodes.contains(mapped_single) ? mapped_single : kInvalidFastStaNodeId;

      std::vector<FastStaNodeId> remapped_multi;
      remapped_multi.reserve(rc_node.details().terminals.size());
      for (const auto orig_term_id : rc_node.details().terminals) {
        const auto mapped_term_id = map_node(src_net.resolveRcTerminal(orig_term_id, source_loads));
        if (expected_dst_nodes.contains(mapped_term_id)) {
          remapped_multi.push_back(mapped_term_id);
        }
      }
      if (!rc_node.details().terminals.empty()) {
        rc_node.editDetails().terminals = std::move(remapped_multi);
      }

      for (const auto orig_term_id : orig_terms) {
        if (orig_term_id == src_net.driver_node_id || orig_term_id >= authority.nodes.size()) {
          continue;
        }
        const auto mapped_term_id = map_node(orig_term_id);
        if (!expected_dst_nodes.contains(mapped_term_id)) {
          const double cap = std::max(0.0, authority.nodes.at(orig_term_id).inputCapPf());
          rc_node.editDetails().ground_cap_pf += cap;
          rc_node.wire_cap_pf += cap;
          rc_node.driver_wire_cap_pf += cap;
        }
      }
    }

    auto& masters = copied.editParasitic().editTerminalCellMasters();
    masters.clear();
    masters.reserve(context.netLoads(copied).size() + 1U);
    masters.push_back(context.nodes.at(copied.driver_node_id).cellMaster());
    for (const auto load_dst_id : context.netLoads(copied)) {
      masters.push_back(context.nodes.at(load_dst_id).cellMaster());
    }

    const auto dst_net_id = context.nets.size();
    context.net_id_by_name.emplace(copied.name(), dst_net_id);
    context.nodes.at(copied.driver_node_id).output_net_ids.push_back(dst_net_id);
    for (const auto load_dst_id : context.netLoads(copied)) {
      context.nodes.at(load_dst_id).incoming_net_id = dst_net_id;
    }
    context.nets.push_back(std::move(copied));
    appended_nets.push_back(dst_net_id);
  }

  for (const auto src_out_id : owned) {
    const auto found_arcs = authority.clock_cell_inputs_by_output.find(src_out_id);
    if (found_arcs == authority.clock_cell_inputs_by_output.end()) {
      continue;
    }
    const auto& src_arcs = found_arcs->second;
    const auto dst_out_id = map_node(src_out_id);
    if (dst_out_id == kInvalidFastStaNodeId || context.nodes.at(dst_out_id).cellMaster() != authority.nodes.at(src_out_id).cellMaster()) {
      continue;
    }
    const auto& out_inst_name = context.nodes.at(dst_out_id).instName();
    std::vector<std::pair<FastStaNodeId, FastStaNodeId>> mapped;
    mapped.reserve(src_arcs.size());
    for (const auto& arc : src_arcs) {
      const auto dst_in_id = map_node(arc.input_node_id);
      if (dst_in_id != kInvalidFastStaNodeId && context.nodes.at(dst_in_id).instName() == out_inst_name) {
        mapped.emplace_back(dst_in_id, arc.input_node_id);
      }
    }
    if (mapped.empty()) {
      continue;
    }
    const bool needs_projection = mapped.size() > 1U || bridge_nodes.contains(src_out_id) || std::ranges::any_of(mapped, [&](const auto& pair) -> bool {
                                    return context.nodes.at(pair.first).kind != FastStaNodeKind::kBufferInput;
                                  });
    if (!needs_projection) {
      continue;
    }
    auto& dst_out = context.nodes.at(dst_out_id);
    const auto& src_out = authority.nodes.at(src_out_id);
    if (!src_out.logicFunction().empty()) {
      dst_out.setLogicFunction(src_out.logicFunction());
    }
    if (!src_out.threeStateFunction().empty()) {
      dst_out.setThreeStateFunction(src_out.threeStateFunction());
    }
    if (!dst_out.cellMaster().empty()) {
      if (const auto model = authority.liberty_cell_by_master.find(dst_out.cellMaster()); model != authority.liberty_cell_by_master.end()) {
        auto model_copy = model->second;
        fast_sta::MergeLibertyCell(std::move(model_copy), context);
      }
    }
    dst_out.kind = FastStaNodeKind::kBufferOutput;
    dst_out.output = true;
    dst_out.inout = src_out.inout;
    dst_out.setPortName(src_out.portName());
    for (const auto& [dst_in_id, src_in_id] : mapped) {
      auto& dst_in = context.nodes.at(dst_in_id);
      dst_in.kind = FastStaNodeKind::kBufferInput;
      dst_in.input = true;
      dst_in.inout = authority.nodes.at(src_in_id).inout;
      dst_in.setPortName(authority.nodes.at(src_in_id).portName());
    }
    if (!out_inst_name.empty()) {
      context.buffer_output_node_id_by_inst.try_emplace(out_inst_name, dst_out_id);
      auto primary_dst_in_id = mapped.front().first;
      if (const auto primary = authority.buffer_input_node_id_by_inst.find(out_inst_name); primary != authority.buffer_input_node_id_by_inst.end()) {
        const auto mapped_primary = map_node(primary->second);
        if (std::ranges::any_of(mapped, [&](const auto& pair) -> bool { return pair.first == mapped_primary; })) {
          primary_dst_in_id = mapped_primary;
        }
      }
      context.buffer_input_node_id_by_inst.try_emplace(out_inst_name, primary_dst_in_id);
    }
  }

  context.input_node_count = context.nodes.size();
  context.input_net_count = context.nets.size();
  FastStaParasitics::updateNetLoads(context, appended_nets);
}

}  // namespace icts

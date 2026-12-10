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
 * @file FastSTABuilder.cc
 * @author Dawn Li (dawnli619215645@gmail.com)
 * @date 2026-05-18
 * @brief Initialization bridge from committed CTS state to fast STA context.
 */

#include "FastSTABuilder.hh"

#include <omp.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <initializer_list>
#include <optional>
#include <ranges>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "FastSTAClockNetParasitic.hh"
#include "FastSTAClockOverlay.hh"
#include "FastSTAClockState.hh"
#include "FastSTAClockWire.hh"
#include "FastSTAGraphImport.hh"
#include "FastSTALiberty.hh"
#include "FastSTAParasitics.hh"
#include "FastSTATypes.hh"
#include "Inst.hh"
#include "Logger.hh"
#include "Net.hh"
#include "Pin.hh"
#include "TimingConstraints.hh"
#include "design/Clock.hh"
#include "design/Design.hh"
#include "io/Wrapper.hh"
#include "liberty_model/FastSTALibertyModel.hh"

namespace icts {

using fast_sta::AppendClock;
using fast_sta::AppendTimingGraph;
using fast_sta::CollectClocks;
using fast_sta::CollectRoutes;
using fast_sta::MergeLibertyCell;
using fast_sta::RequiresPropagationBufferModel;

namespace {

auto physicalClockWirelength(const FastStaContext& context) -> int64_t
{
  int64_t length = 0;
  for (const auto& net : context.nets) {
    if (net.domain != FastStaNetDomain::kClock)
      continue;
    for (const auto& edge : net.parasitic().rc_edges) {
      const auto& a = net.parasitic().rc_nodes.at(edge.from);
      const auto& b = net.parasitic().rc_nodes.at(edge.to);
      if (a.details().routing_layer >= 0 && a.details().routing_layer == b.details().routing_layer) {
        length += std::abs(static_cast<int64_t>(a.location.x_dbu) - b.location.x_dbu) + std::abs(static_cast<int64_t>(a.location.y_dbu) - b.location.y_dbu);
      }
    }
  }
  return length;
}

auto applyEnvironment(const FastStaEnvironment& environment, FastStaContext& context) -> void
{
  if (environment.wrapper == nullptr) {
    CTSLOG.error(Loc::current(), "FastStaBuilder: Wrapper is not bound.");
  }
  if (environment.dbu_per_um <= 0) {
    CTSLOG.error(Loc::current(), "FastStaBuilder: DBU-per-micron is unavailable.");
  }
  if (environment.routing_layer <= 0) {
    CTSLOG.error(Loc::current(), "FastStaBuilder: routing layer is not configured.");
  }
  context.wrapper = environment.wrapper;
  context.liberty_revision = environment.wrapper->queryLibertyRevision();
  context.dbu_per_um = environment.dbu_per_um;
  context.routing_layer = environment.routing_layer;
  context.clock_layers = environment.clock_layers;
  context.clock_wire_technology = environment.clock_wire_technology;
  context.clock_wire_occupancy = environment.clock_wire_occupancy;
  context.wire_width_um = environment.wire_width_um;
  context.root_input_slew_ns = std::max(0.0, environment.root_input_slew_ns);
  context.sdc_max_cap_pf = environment.sdc_max_cap_pf.has_value() && *environment.sdc_max_cap_pf > 0.0 ? environment.sdc_max_cap_pf : std::nullopt;
  context.sdc_max_transition_ns
      = environment.sdc_max_transition_ns.has_value() && *environment.sdc_max_transition_ns > 0.0 ? environment.sdc_max_transition_ns : std::nullopt;
  context.configured_max_cap_pf = environment.max_cap_pf;
  context.configured_buffer_slew_ns = environment.max_buf_tran_ns;
  context.configured_sink_slew_ns = environment.max_sink_tran_ns;
  context.clock_slew_targets_ns = environment.sdc_clock_transitions_ns;
  context.worker_count = std::max<std::size_t>(1U, environment.worker_count);
}

auto collectPropagationBufferModelsAndFanoutLimits(const FastStaEnvironment& environment, const std::vector<const Clock*>& clocks, FastStaContext& context,
                                                   std::string& failure_reason) -> bool
{
  auto& wrapper = *environment.wrapper;
  std::unordered_set<std::string> loaded_buffer_models;
  std::unordered_map<std::string, std::pair<std::string, std::string>> gate_ports_by_inst;
  for (const auto* clock : clocks) {
    for (const auto& arc : clock->get_propagation_arcs()) {
      // Any stage whose ports liberty cannot derive from bufferPorts needs its arc named
      // explicitly: a clock gate, an IO pad, or an undecidable-select stage. Only plain
      // buffers and inverters go through the buffer-model path.
      if (arc.kind != ClockPropagationKind::kBuffer && arc.kind != ClockPropagationKind::kInverter && arc.inst != nullptr && arc.input_pin != nullptr
          && arc.output_pin != nullptr) {
        gate_ports_by_inst.emplace(arc.inst->get_name(), std::pair{arc.input_pin->get_name(), arc.output_pin->get_name()});
      }
    }
  }
  for (auto& node : context.nodes) {
    // Sink pin capacitance and slew are mandatory but are resolved independently by collectSinkPinCaps. Only propagation buffers drive DMP timing and power.
    if (!RequiresPropagationBufferModel(node) || node.cellMaster().empty()) {
      continue;
    }
    if (!loaded_buffer_models.contains(node.cellMaster())) {
      const auto gate_ports = gate_ports_by_inst.find(node.instName());
      const auto model = gate_ports == gate_ports_by_inst.end()
                             ? FastStaLiberty::extractBufferCell(wrapper, node.cellMaster())
                             : FastStaLiberty::extractCellArc(wrapper, node.cellMaster(), gate_ports->second.first, gate_ports->second.second);
      if (!model.has_value()) {
        failure_reason = "liberty_cell_unavailable:" + node.cellMaster();
        return false;
      }
      MergeLibertyCell(*model, context);
      auto& cell = context.liberty_cell_by_master.at(node.cellMaster());
      if (cell.timing_arc.internal_power_tables.empty()) {
        // Power cannot be modeled for this stage later, so say so here where the model is
        // still in hand, naming the master the liberty lookup was made for.
        CTSLOG.warn(Loc::current(), "FastSTA: no internal power table extracted for master \"", node.cellMaster(), "\" on clock \"", context.clock_name, "\".");
      }
      cell.timing_arc = model->timing_arc;
      cell.input_port = model->input_port;
      cell.output_port = model->output_port;
      cell.input_cap_pf = model->input_cap_pf;
      cell.input_cap_pf_by_timing = model->input_cap_pf_by_timing;
      cell.input_cap_profile_available = model->input_cap_profile_available;
      cell.output_cap_limit_pf = model->output_cap_limit_pf;
      cell.input_slew_limit_ns = model->input_slew_limit_ns;
      cell.output_slew_limit_ns = model->output_slew_limit_ns;
      loaded_buffer_models.insert(node.cellMaster());
    }
    const auto& liberty_cell = context.liberty_cell_by_master.at(node.cellMaster());
    if (node.kind == FastStaNodeKind::kBufferInput) {
      node.setInputCapPf(liberty_cell.input_cap_pf);
      node.setInputCaps(liberty_cell.input_cap_pf_by_timing);
      node.input_cap_profile_available = liberty_cell.input_cap_profile_available;
      if (node.slew_limit_from_master || node.maxSlewNs() <= 0.0) {
        node.setUniformSlewLimit(liberty_cell.input_slew_limit_ns, true);
      }
      node.setPortName(liberty_cell.input_port);
      node.input = true;
    } else {
      if (node.slew_limit_from_master || node.maxSlewNs() <= 0.0) {
        node.setUniformSlewLimit(liberty_cell.output_slew_limit_ns, true);
      }
      node.setPortName(liberty_cell.output_port);
      node.output = true;
      if (!gate_ports_by_inst.contains(node.instName()) && liberty_cell.timing_arc.positive_unate != liberty_cell.timing_arc.negative_unate) {
        node.setLogicFunction((liberty_cell.timing_arc.negative_unate ? "!" : "") + liberty_cell.input_port);
      }
    }
  }
  for (auto& net : context.nets) {
    if (net.domain == FastStaNetDomain::kClock && environment.max_fanout_count) {
      net.editClockState().max_fanout = static_cast<double>(*environment.max_fanout_count);
    }
  }
  FastStaParasitics::updateNetLoads(context);
  return true;
}

auto collectSinkPinCaps(const FastStaEnvironment& environment, const Clock& clock, FastStaContext& context, std::string& failure_reason) -> bool
{
  auto& wrapper = *environment.wrapper;
  struct SinkPinFacts
  {
    double input_cap_pf = 0.0;
    std::array<std::array<double, 2U>, 2U> input_cap_pf_by_timing{};
    double max_slew_ns = 0.0;
  };
  // Liberty and the slew policy are constant throughout this build.
  std::unordered_map<std::string_view, std::unordered_map<std::string_view, SinkPinFacts>> facts_by_master_port;
  const auto collect = [&](const Pin* pin, bool retained_mux_input) -> bool {
    if (pin == nullptr) {
      return true;
    }
    const auto node_iter = context.node_id_by_name.find(Design::getPinFullName(pin));
    if (node_iter == context.node_id_by_name.end() || node_iter->second >= context.nodes.size()) {
      return true;
    }
    auto& node = context.nodes.at(node_iter->second);
    if (retained_mux_input && (node.kind != FastStaNodeKind::kSink || node.input_cap_profile_available)) {
      return true;
    }
    if (node.kind == FastStaNodeKind::kSink && !node.cellMaster().empty() && !context.liberty_cell_by_master.contains(node.cellMaster())
        && !context.clock_receiver_liberty_by_master.contains(node.cellMaster())) {
      if (auto receiver = FastStaLiberty::extractReceiverCell(wrapper, node.cellMaster())) {
        context.clock_receiver_liberty_by_master.emplace(node.cellMaster(), std::move(*receiver));
      }
    }
    const auto* inst = pin->get_inst();
    const auto [entry, inserted] = facts_by_master_port[inst == nullptr ? std::string_view{} : inst->get_cell_master()].try_emplace(pin->get_name());
    auto& facts = entry->second;
    if (inserted) {
      const auto input_cap_pf = wrapper.queryPinCapacitance(pin);
      if (!input_cap_pf.has_value()) {
        failure_reason = "sink_pin_capacitance_unavailable:" + Design::getPinFullName(pin);
        return false;
      }
      facts.input_cap_pf = *input_cap_pf;
      for (const auto& [analysis_index, early] : {std::pair{0U, true}, std::pair{1U, false}}) {
        for (const auto& [transition_index, transition] : {std::pair{0U, WrapperTimingTransition::kRise}, std::pair{1U, WrapperTimingTransition::kFall}}) {
          const auto cap = wrapper.queryPinCapacitance(pin, early, transition);
          if (!cap.has_value()) {
            failure_reason = "sink_pin_capacitance_profile_unavailable:" + Design::getPinFullName(pin);
            return false;
          }
          facts.input_cap_pf_by_timing.at(analysis_index).at(transition_index) = *cap;
        }
      }
      facts.max_slew_ns = wrapper.queryLibertyPinSlewLimit(pin).value_or(0.0);
    }
    node.setInputCapPf(facts.input_cap_pf);
    node.setInputCaps(facts.input_cap_pf_by_timing);
    node.input_cap_profile_available = true;
    node.setUniformSlewLimit(facts.max_slew_ns, true);
    return true;
  };
  for (const auto* pin : clock.get_loads()) {
    if (!collect(pin, false)) {
      return false;
    }
  }
  if (std::ranges::none_of(clock.get_propagation_arcs(), &ClockPropagationArc::mode_selected_mux)) {
    return true;
  }
  const auto collect_mux_loads = [&](const Net* net) -> bool {
    return net == nullptr || std::ranges::all_of(net->get_loads(), [&](const Pin* pin) -> bool {
             const auto* inst = pin != nullptr ? pin->get_inst() : nullptr;
             const auto* arc = inst != nullptr && inst->is_mux() ? clock.findPropagationArc(inst) : nullptr;
             return arc == nullptr || !arc->mode_selected_mux || pin == arc->input_pin || collect(pin, true);
           });
  };
  const auto* source = clock.get_clock_source_net();
  return collect_mux_loads(source) && std::ranges::all_of(clock.get_nets(), [&](const Net* net) -> bool { return net == source || collect_mux_loads(net); });
}

auto copyMatchingParasitic(FastStaContext& context, FastStaNet& net, const FastStaContext& prepared, const FastStaNet& previous, bool require_master_match,
                           bool certified_geometry = false, bool matching_constraints = false) -> bool
{
  const auto original_loads = prepared.netLoads(previous);
  const auto loads = context.netLoads(net);
  if ((!previous.parasiticValid() && (!require_master_match || previous.parasitic().rc_nodes.empty()))
      || previous.external_pad_boundary != net.external_pad_boundary || original_loads.size() != loads.size()
      || (require_master_match && previous.parasitic().terminalCellMasters().size() != loads.size() + 1U))
    return false;
  const auto same_pin = [&](FastStaNodeId current_id, FastStaNodeId previous_id) -> bool {
    if (current_id >= context.nodes.size()) {
      return false;
    }
    const auto& current = context.nodes[current_id];
    if (previous_id < prepared.nodes.size()) {
      const auto& original = prepared.nodes[previous_id];
      const bool same_name
          = current.source_pin == nullptr && original.source_pin == nullptr ? current.side().name == original.side().name : current.name() == original.name();
      return same_name && current.location == original.location && current.physical_orientation == original.physical_orientation
             && (!require_master_match || (current.kind == original.kind && current.cellMaster() == original.cellMaster()));
    }
    const auto found = prepared.route_source_nodes.find(previous_id);
    if (found == prepared.route_source_nodes.end()) {
      return false;
    }
    const auto& original = found->second;
    return (current.source_pin == nullptr ? current.side().name == original.name : current.name() == original.name) && current.location == original.location
           && current.physical_orientation == original.orientation
           && (!require_master_match || (current.kind == original.kind && current.cellMaster() == original.master));
  };
  if (!certified_geometry) {
    if (!same_pin(net.driver_node_id, previous.driver_node_id)
        || (require_master_match && context.nodes[net.driver_node_id].cellMaster() != previous.parasitic().terminalCellMasters().front())) {
      return false;
    }
    for (std::size_t i = 0; i < loads.size(); ++i) {
      if (!same_pin(loads[i], original_loads[i])
          || (require_master_match && context.nodes[loads[i]].cellMaster() != previous.parasitic().terminalCellMasters()[i + 1U])) {
        return false;
      }
    }
  }
  if (!previous.reducedSignal()
      && (previous.parasitic().terminals_are_slots
          || (require_master_match && net.driver_node_id == previous.driver_node_id && std::ranges::equal(loads, original_loads)))) {
    // Routed clock RC is built against exactly the driver and loads above.
    // Their unchanged IDs make the immutable reduction directly shareable.
    net.shareParasitic(previous);
    const bool identical_routed_load
        = require_master_match && previous.has_routed_clock_geometry && previous.parasitic().terminals_are_slots && matching_constraints;
    if ((certified_geometry || identical_routed_load) && previous.parasitic().valid && previous.loadRcNodes().size() == loads.size()) {
      net.load_cap_pf = previous.load_cap_pf;
      net.shareLoadRcNodes(previous);
      net.reuse_clock_reduction = previous.reduction_captured;
    }
    return true;
  }
  const auto remap = [&](FastStaNodeId id) -> FastStaNodeId {
    if (id == kInvalidFastStaNodeId) {
      return id;
    }
    if (id == previous.driver_node_id) {
      return net.driver_node_id;
    }
    if (original_loads.size() <= 32U) {
      // The positional join above has already checked terminal names and
      // locations. Most clock branches can remap without another name lookup.
      const auto terminal = std::ranges::find(original_loads, id);
      if (terminal != original_loads.end()) {
        return loads[terminal - original_loads.begin()];
      }
    }
    if (id < prepared.nodes.size()) {
      return std::as_const(context.node_id_by_name).at(prepared.nodes[id].name());
    }
    const auto pin = prepared.route_source_nodes.find(id);
    return pin == prepared.route_source_nodes.end() ? kInvalidFastStaNodeId : std::as_const(context.node_id_by_name).at(pin->second.name);
  };
  if (previous.reducedSignal()) {
    // Expand against the old terminal IDs, then remap the reconstructed RC.
    auto materialized = previous;
    if (!FastStaParasitics::materializeSignalNet(prepared, materialized)) {
      return false;
    }
    net.editParasitic() = std::move(materialized.editParasitic());
  } else {
    const auto stable_id = [&](FastStaNodeId id) { return remap(id) == id; };
    if (std::ranges::all_of(previous.parasitic().rc_nodes,
                            [&](const auto& node) { return stable_id(node.terminal_node_id) && std::ranges::all_of(node.details().terminals, stable_id); })) {
      net.shareParasitic(previous);
      return true;
    }
    net.editParasitic() = previous.parasitic();
  }
  for (auto& node : net.editParasitic().rc_nodes) {
    const auto old_primary = node.terminal_node_id;
    node.terminal_node_id = remap(old_primary);
    for (auto& id : node.details().terminals.empty() ? std::span<FastStaNodeId>{} : std::span(node.editDetails().terminals)) {
      id = id == old_primary ? node.terminal_node_id : remap(id);
    }
  }
  return true;
}

using ClockRouteIndex = std::unordered_map<std::string_view, const FastStaClockNetRouteGeometry*>;

auto applyClockRoutes(const FastStaClockRouteGeometry& geometry, FastStaContext& context, std::string& failure_reason, const FastStaContext* prepared,
                      const ClockRouteIndex& previous_routes, bool matching_constraints, std::size_t& reused, std::size_t& rebuilt,
                      std::vector<FastStaNetSegmentJob>* pending) -> bool
{
  if (geometry.clock_nets.empty()) {
    return true;
  }
  if (geometry.design_dbu_per_um != context.dbu_per_um) {
    failure_reason = "route_geometry_dbu_mismatch";
    return false;
  }
  struct RouteMatch
  {
    FastStaNetId net = kInvalidFastStaNetId;
    bool reused = false;
    std::exception_ptr error;
  };
  const auto match_route = [&](const FastStaClockNetRouteGeometry& route) -> RouteMatch {
    const auto net = std::as_const(context.net_id_by_name).find(route.net_name);
    if (net == context.net_id_by_name.end()) {
      return {};
    }
    if (route.routed_segments.empty()) {
      return {.net = net->second, .reused = false, .error = {}};
    }
    const auto previous = previous_routes.find(route.net_name);
    bool match = false;
    if (prepared != nullptr && previous != previous_routes.end() && *previous->second == route) {
      const auto id = prepared->findNetId(route.net_name);
      match = id < prepared->nets.size()
              && copyMatchingParasitic(context, context.nets[net->second], *prepared, prepared->nets[id], true, false, matching_constraints);
    }
    return {.net = net->second, .reused = match, .error = {}};
  };
  std::vector<RouteMatch> matches;
  if (pending != nullptr) {
    matches.resize(geometry.clock_nets.size());
    const auto workers = static_cast<int>(context.worker_count);
#pragma omp parallel for schedule(static) num_threads(workers) if (!omp_in_parallel() && workers > 1 && matches.size() >= 128U)
    for (std::ptrdiff_t index = 0; index < std::ssize(matches); ++index) {
      try {
        matches[index] = match_route(geometry.clock_nets[index]);
      } catch (...) {
        matches[index].error = std::current_exception();
      }
    }
  }
  for (std::size_t index = 0; index < geometry.clock_nets.size(); ++index) {
    const auto& route = geometry.clock_nets[index];
    const auto match = pending != nullptr ? matches[index] : match_route(route);
    if (match.error) {
      std::rethrow_exception(match.error);
    }
    if (match.net == kInvalidFastStaNetId) {
      failure_reason = "clock_route_net_unavailable:" + route.net_name;
      return false;
    }
    if (route.routed_segments.empty()) {
      continue;
    }
    context.nets[match.net].has_routed_clock_geometry = true;
    if (match.reused) {
      ++reused;
      continue;
    }
    ++rebuilt;
    if (pending != nullptr) {
      pending->push_back({match.net, &route.routed_segments});
    } else if (!FastStaParasitics::buildNetParasiticFromSegments(context, match.net, route.routed_segments)) {
      failure_reason = "clock_route_rc_tree_invalid:" + route.net_name + ":" + context.timing_summary.fallback_reason;
      return false;
    }
  }
  return true;
}

auto validateBuildEnvironment(const FastStaEnvironment& environment) -> std::optional<std::string>
{
  if (environment.wrapper == nullptr) {
    return "fast_sta_environment_wrapper_unavailable";
  }
  if (environment.dbu_per_um <= 0) {
    return "fast_sta_environment_dbu_unavailable";
  }
  if (environment.routing_layer <= 0) {
    return "fast_sta_environment_routing_layer_unavailable";
  }
  if (environment.max_cap_pf.has_value() && (!std::isfinite(*environment.max_cap_pf) || *environment.max_cap_pf <= 0.0)) {
    return "fast_sta_environment_cap_limit_invalid";
  }
  if (environment.max_fanout_count.has_value() && *environment.max_fanout_count == 0U) {
    return "fast_sta_environment_fanout_limit_invalid";
  }
  return std::nullopt;
}

auto initContextEnvironment(const FastStaEnvironment& environment, const SdcClockData* constraints, bool propagate_all_clocks,
                            const FastStaContext* prepared_context, FastStaContext& context, std::string& failure_reason) -> bool
{
  applyEnvironment(environment, context);
  if (prepared_context != nullptr
      && (prepared_context->wrapper != context.wrapper || prepared_context->liberty_revision != context.liberty_revision
          || prepared_context->dbu_per_um != context.dbu_per_um || prepared_context->routing_layer != context.routing_layer
          || prepared_context->wire_width_um != context.wire_width_um)) {
    failure_reason = "clock_topology_input_generation_mismatch";
    return false;
  }
  context.propagate_all_clocks = propagate_all_clocks;
  if (constraints != nullptr) {
    context.constraints = *constraints;
    context.input_constraints = *constraints;
  }
  context.electrical_limits = std::make_shared<const ScopedElectricalLimits>(context.input_constraints);
  return true;
}

auto populateClockOverlayRoutesAndRc(const FastStaEnvironment& environment, const std::vector<const Clock*>& clocks,
                                     std::vector<FastStaClockRouteGeometry> routes, const WrapperTimingGraph* timing_graph, const Design* committed_design,
                                     const FastStaContext* prepared_context, FastStaContext& context, std::chrono::steady_clock::time_point started,
                                     std::string& failure_reason, const FastStaContext* route_source_context = nullptr, bool read_live_timing_graph = false,
                                     const std::unordered_set<std::string>* dirty_nets = nullptr) -> bool
{
  for (FastStaNodeId id = 0U; id < context.nodes.size(); ++id) {
    context.clock_overlay_node_ids.push_back(id);
  }
  for (FastStaNetId id = 0U; id < context.nets.size(); ++id) {
    context.clock_overlay_net_ids.push_back(id);
    const auto& net = context.nets.at(id);
    if (context.wrapper != nullptr && context.wrapper->isPreexistingRoutedNet(net.name())) {
      failure_reason = "preexisting_routed_clock_net_unsupported:" + net.name();
      return false;
    }
  }
  context.clock_routes = std::move(routes);
  context.clock_routes_complete = dirty_nets == nullptr;
  ClockRouteIndex previous_routes;
  std::unordered_set<std::string_view> previously_routed_nets;
  if (prepared_context != nullptr) {
    for (const auto& geometry : prepared_context->clock_routes) {
      for (const auto& route : geometry.clock_nets) {
        if (!route.routed_segments.empty()) {
          previously_routed_nets.insert(route.net_name);
        }
      }
    }
  }
  // Proposal RC can supply only physically identical routed nets. Traced
  // input RC keeps its complete committed-context authority below.
  const auto* route_source = route_source_context != nullptr && route_source_context->wrapper == context.wrapper
                                     && route_source_context->liberty_revision == context.liberty_revision
                                     && route_source_context->dbu_per_um == context.dbu_per_um && route_source_context->routing_layer == context.routing_layer
                                     && route_source_context->wire_width_um == context.wire_width_um
                                     && route_source_context->clock_wire_technology == context.clock_wire_technology
                                     && route_source_context->clock_wire_occupancy == context.clock_wire_occupancy
                                 ? route_source_context
                                 : prepared_context;
  if (route_source != nullptr && dirty_nets == nullptr) {
    for (const auto& geometry : route_source->clock_routes) {
      for (const auto& route : geometry.clock_nets) {
        previous_routes.emplace(route.net_name, &route);
      }
    }
  }
  // Shared nets may appear in more than one scope; retain serial publication
  // for those overlays so repeated routes are applied and validated in order.
  std::unordered_set<std::string_view> route_names;
  const bool distinct_routes
      = (dirty_nets != nullptr && context.clock_routes.size() <= 1U) || std::ranges::all_of(context.clock_routes, [&](const auto& geometry) {
          return std::ranges::all_of(geometry.clock_nets,
                                     [&](const auto& route) { return route.routed_segments.empty() || route_names.insert(route.net_name).second; });
        });
  const auto route_started = std::chrono::steady_clock::now();
  std::size_t reused_routes = 0U;
  std::size_t rebuilt_routes = 0U;
  if (dirty_nets != nullptr && prepared_context != nullptr) {
    // The projection reported every changed terminal roster, master and pose.
    // Reattach unchanged RC in the new roster, remapping terminal IDs only
    // when an edit shifted the canonical node order.
    std::vector<std::exception_ptr> failures(context.nets.size());
    std::size_t reused = 0U;
    bool unmatched = false;
    const auto workers = static_cast<int>(context.worker_count);
#pragma omp parallel for schedule(static) num_threads(workers) if (!omp_in_parallel() && workers > 1 && context.nets.size() >= 128U) reduction(+ : reused) \
    reduction(|| : unmatched)
    for (std::ptrdiff_t index = 0; index < std::ssize(context.nets); ++index) {
      auto& net = context.nets[index];
      try {
        const auto& name = net.name();
        if (dirty_nets->contains(name)) {
          continue;
        }
        const auto prior = prepared_context->net_id_by_name.find(name);
        if (prior == prepared_context->net_id_by_name.end() || !prepared_context->nets[prior->second].has_routed_clock_geometry) {
          continue;
        }
        if (!copyMatchingParasitic(context, net, *prepared_context, prepared_context->nets[prior->second], true, true)) {
          unmatched = true;
          continue;
        }
        net.has_routed_clock_geometry = true;
        ++reused;
      } catch (...) {
        failures[index] = std::current_exception();
      }
    }
    for (const auto& failure : failures) {
      if (failure) {
        std::rethrow_exception(failure);
      }
    }
    if (unmatched) {
      failure_reason = "unchanged_clock_rc_unavailable";
      return false;
    }
    reused_routes += reused;
  }
  if (dirty_nets != nullptr && prepared_context != nullptr) {
    FastStaClockWire::reusePhysicalEnvironment(context, *prepared_context, *dirty_nets);
  }
  const auto dirty_routes_started = std::chrono::steady_clock::now();
  std::vector<FastStaNetSegmentJob> pending_routes;
  const bool matching_constraints = !previous_routes.empty() && (route_source == &context || route_source->input_constraints == context.input_constraints);
  for (const auto& geometry : context.clock_routes) {
    if (!applyClockRoutes(geometry, context, failure_reason, route_source, previous_routes, matching_constraints, reused_routes, rebuilt_routes,
                          distinct_routes ? &pending_routes : nullptr)) {
      return false;
    }
  }
  if (prepared_context != nullptr && dirty_nets == nullptr && pending_routes.size() == rebuilt_routes
      && reused_routes + rebuilt_routes == context.clock_overlay_net_ids.size()) {
    std::unordered_set<std::string> changed;
    changed.reserve(pending_routes.size());
    for (const auto& job : pending_routes) {
      changed.insert(context.nets[job.id].name());
    }
    for (const auto prior : previously_routed_nets) {
      const auto id = context.findNetId(std::string(prior));
      if (id == kInvalidFastStaNetId || !context.nets[id].has_routed_clock_geometry) {
        changed.emplace(prior);
      }
    }
    FastStaClockWire::reusePhysicalEnvironment(context, *prepared_context, changed);
  }
  if (auto failed = FastStaParasitics::buildClockNetParasitics(context, pending_routes)) {
    failure_reason = "clock_route_rc_tree_invalid:" + context.nets.at(*failed).name() + ":" + context.timing_summary.fallback_reason;
    return false;
  }

  const auto routes_done = std::chrono::steady_clock::now();
  if (read_live_timing_graph) {
    if (!fast_sta::AppendLiveTimingGraph(environment, context, failure_reason)) {
      return false;
    }
  } else if (timing_graph != nullptr) {
    const auto* graph = timing_graph;
    std::optional<WrapperTimingGraph> projected;
    if (committed_design != nullptr) {
      const auto& edits = committed_design->preexisting_clock_edits();
      if (!edits.inst_edits.empty() || !edits.absorbed_insts.empty()) {
        projected = *graph;
        if (const auto failure = FastStaBuilder::projectSourceEdits(*environment.wrapper, edits, *projected); failure) {
          failure_reason = *failure;
          return false;
        }
        graph = &*projected;
      }
    }
    if (!AppendTimingGraph(environment, *graph, context, failure_reason)) {
      return false;
    }
  }

  if (prepared_context != nullptr) {
    if (prepared_context->wrapper != context.wrapper || prepared_context->liberty_revision != context.liberty_revision
        || prepared_context->dbu_per_um != context.dbu_per_um) {
      failure_reason = "clock_topology_input_generation_mismatch";
      return false;
    }
    for (auto& net : context.nets) {
      if (!net.parasitic().rc_nodes.empty()) {
        continue;
      }
      const auto found = prepared_context->net_id_by_name.find(net.name());
      if (found == prepared_context->net_id_by_name.end() || found->second >= prepared_context->input_net_count) {
        continue;
      }
      // Unchanged traced-input nets retain the input graph's RC authority.
      // Removed synthesized route geometry must not reuse an older route.
      if (previously_routed_nets.contains(net.name()) || prepared_context->nets[found->second].has_routed_clock_geometry) {
        continue;
      }
      if (committed_design != nullptr) {
        const auto& edits = committed_design->preexisting_clock_edits().inst_edits;
        const auto is_resized = [&](FastStaNodeId id) -> bool {
          const auto found_edit = edits.find(context.nodes.at(id).instName());
          return found_edit != edits.end() && !found_edit->second.resize_input.empty();
        };
        if (is_resized(net.driver_node_id) || std::ranges::any_of(context.netLoads(net), is_resized)) {
          continue;
        }
      }
      // Input RC is a fixed external graph, including its terminal access.
      // Scalar master changes refresh receiver capacitance on that graph.
      (void) copyMatchingParasitic(context, net, *prepared_context, prepared_context->nets[found->second], false);
    }
  }

  if (committed_design != nullptr) {
    for (std::size_t net_id = 0U; net_id < context.nets.size(); ++net_id) {
      const auto& net = context.nets.at(net_id);
      if (net.domain == FastStaNetDomain::kClock && net.parasitic().rc_nodes.empty()
          && !FastStaParasitics::buildNetParasiticFromSegments(context, net_id, {})) {
        failure_reason = "clock_route_rc_unavailable:" + net.name();
        return false;
      }
    }
  }
  for (const auto* clock : clocks) {
    if (!collectSinkPinCaps(environment, *clock, context, failure_reason)) {
      return false;
    }
  }
  if (!clocks.empty() && !collectPropagationBufferModelsAndFanoutLimits(environment, clocks, context, failure_reason)) {
    return false;
  }
  for (auto& net : context.nets) {
    if (net.domain != FastStaNetDomain::kClock || (net.parasitic().rc_nodes.empty() && !net.parasitic().pre_reduced_pi_elmore)) {
      continue;
    }
    const auto loads = context.netLoads(net);
    const auto& prior = net.parasitic().terminalCellMasters();
    if (prior.size() == loads.size() + 1U && prior.front() == context.nodes[net.driver_node_id].cellMaster()
        && std::ranges::equal(std::span(prior).subspan(1U), loads, {}, std::identity{},
                              [&](auto id) -> const std::string& { return context.nodes[id].cellMaster(); })) {
      continue;
    }
    auto& masters = net.editParasitic().editTerminalCellMasters();
    masters.clear();
    masters.reserve(context.netLoads(net).size() + 1U);
    masters.push_back(context.nodes.at(net.driver_node_id).cellMaster());
    for (const auto id : context.netLoads(net)) {
      masters.push_back(context.nodes.at(id).cellMaster());
    }
  }
  context.input_node_count = context.nodes.size();
  context.input_net_count = context.nets.size();
  if (prepared_context != nullptr) {
    CTSLOG.info(Loc::current(), "FastSTA physical route reuse: reused_clock_nets=", reused_routes, ", rebuilt_clock_nets=", rebuilt_routes,
                ", physical_wirelength_dbu=", physicalClockWirelength(context), ", dbu_per_um=", context.dbu_per_um,
                ", build_wall_s=", std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count(),
                ", overlay_s=", std::chrono::duration<double>(route_started - started).count(),
                ", rc_match_and_build_s=", std::chrono::duration<double>(routes_done - route_started).count(),
                ", route_apply_s=", std::chrono::duration<double>(routes_done - dirty_routes_started).count(), ".");
  }
  return true;
}

}  // namespace

auto FastStaBuilder::buildContext(const FastStaEnvironment& environment, const FastStaBuildInput& input, const FastStaContext* prepared_context,
                                  const FastStaContext* route_source_context) -> BuildResult
{
  const auto started = std::chrono::steady_clock::now();
  if (const auto env_error = validateBuildEnvironment(environment); env_error.has_value()) {
    return BuildResult{.failure_reason = *env_error};
  }
  if (input.route_geometry != nullptr && input.route_geometry->design_dbu_per_um != environment.dbu_per_um) {
    return BuildResult{.failure_reason = "route_geometry_dbu_mismatch"};
  }
  FastStaContext context;
  std::string failure_reason;
  const auto clocks = CollectClocks(input);
  for (const auto* clock : clocks) {
    if (clock == nullptr) {
      return BuildResult{.failure_reason = "clock_context_is_null"};
    }
    auto* scope = input.collect_clock_scopes ? &context.clock_scopes.emplace_back() : nullptr;
    if (!AppendClock(*clock, clock == input.clock, context, failure_reason, scope)) {
      return BuildResult{.failure_reason = std::move(failure_reason)};
    }
  }
  if (input.clock != nullptr) {
    context.clock_name = input.clock->get_clock_name();
    context.clock_net_name = input.clock->get_clock_net_name();
    context.clock_period_ns = input.clock->get_clock_period_ns();
    const auto source = context.node_id_by_name.find(Design::getPinFullName(input.clock->get_clock_source()));
    if (source != context.node_id_by_name.end()) {
      context.source_node_id = source->second;
    }
  }
  if (!initContextEnvironment(environment, input.constraints, input.propagate_all_clocks, prepared_context, context, failure_reason)) {
    return BuildResult{.failure_reason = std::move(failure_reason)};
  }
  if (!populateClockOverlayRoutesAndRc(environment, clocks, CollectRoutes(input), input.timing_graph, input.committed_design, prepared_context, context,
                                       started, failure_reason, route_source_context, input.read_live_timing_graph)) {
    return BuildResult{.failure_reason = std::move(failure_reason)};
  }
  return BuildResult{.context = std::move(context), .failure_reason = {}};
}

auto FastStaBuilder::buildSharedClockOverlay(const FastStaEnvironment& environment, const Design& draft, const ClockLayout& layout,
                                             const SdcClockData& constraints, const FastStaContext* prepared_context,
                                             const std::unordered_set<std::string>* dirty_nets) -> BuildResult
{
  const auto started = std::chrono::steady_clock::now();
  if (const auto env_error = validateBuildEnvironment(environment); env_error.has_value()) {
    return BuildResult{.failure_reason = *env_error};
  }
  const auto& design_clocks = draft.get_clocks();
  if (design_clocks.empty()) {
    return BuildResult{.failure_reason = "clock_context_is_empty"};
  }
  FastStaContext context;
  std::string failure_reason;
  std::vector<const Clock*> clocks;
  clocks.reserve(design_clocks.size());
  context.clock_scopes.reserve(design_clocks.size());
  for (const auto* clock : design_clocks) {
    if (clock == nullptr) {
      return BuildResult{.failure_reason = "clock_context_is_null"};
    }
    FastStaClockScope scope;
    if (!AppendClock(*clock, false, context, failure_reason, &scope)) {
      return BuildResult{.failure_reason = std::move(failure_reason)};
    }
    clocks.push_back(clock);
    context.clock_scopes.push_back(std::move(scope));
  }
  const auto& first_scope = context.clock_scopes.front();
  context.clock_name = first_scope.clock_name;
  context.clock_net_name = first_scope.clock_net_name;
  context.clock_period_ns = first_scope.clock_period_ns;
  context.source_node_id = first_scope.source_node_id;
  context.owner_clock_scope_available = false;
  if (!initContextEnvironment(environment, &constraints, true, prepared_context, context, failure_reason)) {
    return BuildResult{.failure_reason = std::move(failure_reason)};
  }
  auto routes = CollectRoutes({.committed_design = &draft, .committed_layout = &layout}, dirty_nets);
  if (!populateClockOverlayRoutesAndRc(environment, clocks, std::move(routes), nullptr, &draft, prepared_context, context, started, failure_reason, nullptr,
                                       false, dirty_nets)) {
    if (dirty_nets != nullptr && failure_reason == "unchanged_clock_rc_unavailable") {
      return buildSharedClockOverlay(environment, draft, layout, constraints, prepared_context);
    }
    return BuildResult{.failure_reason = std::move(failure_reason)};
  }
  return BuildResult{.context = std::move(context), .failure_reason = {}};
}

}  // namespace icts

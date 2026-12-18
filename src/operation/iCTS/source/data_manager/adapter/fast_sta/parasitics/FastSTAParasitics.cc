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
 * @file FastSTAParasitics.cc
 * @author Dawn Li (dawnli619215645@gmail.com)
 * @date 2026-05-18
 * @brief RC network reduction for CTS timing.
 */

#include "FastSTAParasitics.hh"

#include <omp.h>

#include <algorithm>
#include <array>
#include <bit>
#include <boost/container/small_vector.hpp>
#include <boost/unordered/unordered_flat_map.hpp>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <limits>
#include <optional>
#include <ranges>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "FastSTAClockNetParasitic.hh"
#include "FastSTAClockState.hh"
#include "FastSTAClockWire.hh"
#include "Logger.hh"
#include "design/Net.hh"
#include "io/Wrapper.hh"
#include "wire/SteinerTree.hh"

namespace icts {
namespace {

struct PiReductionResult
{
  double total_cap_pf = 0.0;
  FastStaPiModel pi;
  bool valid = false;
};

auto finiteNonnegative(double value) -> bool
{
  return std::isfinite(value) && value >= 0.0;
}

auto lateRisePinCapPf(const FastStaNode& node) -> double
{
  return node.input_cap_profile_available ? node.inputCaps().at(1U).at(0U) : node.inputCapPf();
}

auto rejectParasitic(FastStaNet& net, std::string& failure, const std::string& reason) -> bool
{
  net.editParasitic().valid = false;
  net.clearLoadRcNodes();
  failure = "invalid_rc:" + net.name() + ":" + reason;
  return false;
}

auto publishParasiticFailure(FastStaContext& context, std::string failure) -> bool
{
  context.timing_valid = false;
  context.power_valid = false;
  context.timing_summary.status = FastStaTimingStatus::kInvalidInput;
  context.timing_summary.fallback_reason = std::move(failure);
  return false;
}

auto validateParasitic(const FastStaContext& context, const FastStaNet& net) -> std::optional<std::string>
{
  const auto& parasitic = net.parasitic();
  if (net.driver_node_id >= context.nodes.size() || parasitic.rc_nodes.empty() || parasitic.rootRcNodeId() >= parasitic.rc_nodes.size()) {
    return "driver_or_root_unavailable";
  }
  std::unordered_set<FastStaNodeId> expected{net.driver_node_id};
  for (const auto load : context.netLoads(net)) {
    if (load >= context.nodes.size() || !expected.insert(load).second) {
      return "load_identity_invalid_or_duplicated";
    }
  }
  for (const auto node_id : expected) {
    const auto& node = context.nodes.at(node_id);
    if (!finiteNonnegative(node.inputCapPf())) {
      return "pin_capacitance_invalid:" + node.name();
    }
    if (node.input_cap_profile_available) {
      for (const auto& caps : node.inputCaps()) {
        if (!std::ranges::all_of(caps, finiteNonnegative)) {
          return "pin_capacitance_profile_invalid:" + node.name();
        }
      }
    }
  }
  const auto loads = context.netLoads(net);
  std::unordered_map<FastStaNodeId, FastStaRcNodeId> terminal_locations;
  for (FastStaRcNodeId index = 0U; index < parasitic.rc_nodes.size(); ++index) {
    const auto& node = parasitic.rc_nodes.at(index);
    if (!finiteNonnegative(node.details().ground_cap_pf) || !finiteNonnegative(node.details().coupling_cap_pf) || !finiteNonnegative(node.wire_cap_pf)
        || !finiteNonnegative(node.driver_wire_cap_pf)) {
      return "wire_capacitance_invalid:" + FastStaRcNodeName(net.name(), node);
    }
    auto terminals = node.details().terminals;
    if (node.terminal_node_id != kInvalidFastStaNodeId) {
      terminals.push_back(node.terminal_node_id);
    }
    for (const auto handle : terminals) {
      const auto terminal = net.resolveRcTerminal(handle, loads);
      if (!expected.contains(terminal)) {
        return "unexpected_terminal:" + FastStaRcNodeName(net.name(), node);
      }
      const auto [iter, inserted] = terminal_locations.emplace(terminal, index);
      if (!inserted && iter->second != index) {
        return "terminal_attached_to_multiple_rc_nodes";
      }
    }
  }
  if (terminal_locations.size() != expected.size() || terminal_locations.at(net.driver_node_id) != parasitic.rootRcNodeId()) {
    return "terminal_missing_or_driver_not_root";
  }
  if (parasitic.pre_reduced_pi_elmore) {
    // An explicitly supplied Pi/terminal-Elmore model is not an RC edge graph.
    // It must nevertheless contain every real terminal and finite model facts.
    if (!finiteNonnegative(parasitic.pi.near_cap_pf) || !finiteNonnegative(parasitic.pi.far_cap_pf) || !finiteNonnegative(parasitic.pi.resistance_ohm)
        || !finiteNonnegative(parasitic.pi.near_cap_pf + parasitic.pi.far_cap_pf)
        || !std::ranges::all_of(parasitic.rc_nodes, [](const auto& node) -> bool { return finiteNonnegative(node.details().elmore_delay_ns); })) {
      return "pre_reduced_model_invalid";
    }
    return std::nullopt;
  }
  if (parasitic.rc_edges.size() != parasitic.rc_nodes.size() - 1U) {
    return "edge_count_not_a_tree";
  }
  boost::container::small_vector<boost::container::small_vector<FastStaRcNodeId, 3U>, 8U> adjacent(parasitic.rc_nodes.size());
  for (const auto& edge : parasitic.rc_edges) {
    if (edge.from >= adjacent.size() || edge.to >= adjacent.size() || edge.from == edge.to) {
      return "edge_endpoint_invalid";
    }
    if (!finiteNonnegative(edge.resistance_ohm) || !finiteNonnegative(edge.capacitance_pf) || !finiteNonnegative(edge.driver_capacitance_pf)
        || !finiteNonnegative(edge.ground_capacitance_pf) || !finiteNonnegative(edge.coupling_capacitance_pf)
        || !finiteNonnegative(edge.timing_coupling_factor)) {
      return "edge_electrical_value_invalid";
    }
    adjacent.at(edge.from).push_back(edge.to);
    adjacent.at(edge.to).push_back(edge.from);
  }
  std::vector<bool> seen(adjacent.size(), false);
  std::vector<FastStaRcNodeId> queue{parasitic.rootRcNodeId()};
  seen.at(parasitic.rootRcNodeId()) = true;
  for (std::size_t index = 0U; index < queue.size(); ++index) {
    for (const auto next : adjacent.at(queue.at(index))) {
      if (!seen.at(next)) {
        seen.at(next) = true;
        queue.push_back(next);
      }
    }
  }
  // A connected undirected graph with V-1 edges is a tree; this also rejects
  // parallel-edge cycles and disconnected islands without a traversal cutoff.
  return queue.size() == adjacent.size() ? std::nullopt : std::optional<std::string>{"disconnected_or_cyclic"};
}

using RcAdjacency = boost::container::small_vector<boost::container::small_vector<std::pair<FastStaRcNodeId, double>, 3U>, 8U>;

auto buildAdjacency(const FastStaNetParasitic& parasitic) -> RcAdjacency
{
  RcAdjacency adjacency(parasitic.rc_nodes.size());
  for (const auto& edge : parasitic.rc_edges) {
    if (edge.from >= parasitic.rc_nodes.size() || edge.to >= parasitic.rc_nodes.size()) {
      continue;
    }
    adjacency.at(edge.from).emplace_back(edge.to, edge.resistance_ohm);
    adjacency.at(edge.to).emplace_back(edge.from, edge.resistance_ohm);
  }
  return adjacency;
}

auto manhattanDistanceDbu(const FastStaPoint& lhs, const FastStaPoint& rhs) -> int
{
  const auto dx = std::abs(static_cast<int64_t>(lhs.x_dbu) - static_cast<int64_t>(rhs.x_dbu));
  const auto dy = std::abs(static_cast<int64_t>(lhs.y_dbu) - static_cast<int64_t>(rhs.y_dbu));
  const auto distance = dx + dy;
  return distance > static_cast<int64_t>(std::numeric_limits<int>::max()) ? std::numeric_limits<int>::max() : static_cast<int>(distance);
}

auto wireLengthUm(const FastStaContext& context, int wire_distance_dbu) -> double
{
  if (context.dbu_per_um <= 0) {
    CTSLOG.error(Loc::current(), "FastStaParasitics: DBU-per-micron is invalid.");
  }
  const auto dbu_per_um = context.dbu_per_um;
  return static_cast<double>(std::max(wire_distance_dbu, 0)) / static_cast<double>(dbu_per_um);
}

auto queryWireResistanceOhm(const FastStaContext& context, int wire_distance_dbu) -> double
{
  if (context.routing_layer <= 0) {
    CTSLOG.error(Loc::current(), "FastStaParasitics: routing layer is invalid.");
  }
  const auto wirelength_um = wireLengthUm(context, wire_distance_dbu);
  if (wirelength_um <= 0.0) {
    return 0.0;
  }
  if (context.wrapper == nullptr) {
    CTSLOG.error(Loc::current(), "FastStaParasitics: Wrapper is unavailable.");
  }
  return context.wrapper->queryRequiredWireResistance(context.routing_layer, wirelength_um, context.wire_width_um);
}

auto queryWireCapacitanceProfile(const FastStaContext& context, int wire_distance_dbu) -> Wrapper::WireCapacitanceProfile
{
  if (context.routing_layer <= 0) {
    CTSLOG.error(Loc::current(), "FastStaParasitics: routing layer is invalid.");
  }
  const auto wirelength_um = wireLengthUm(context, wire_distance_dbu);
  if (wirelength_um <= 0.0) {
    return {};
  }
  if (context.wrapper == nullptr) {
    CTSLOG.error(Loc::current(), "FastStaParasitics: Wrapper is unavailable.");
  }
  return context.wrapper->queryRequiredClockTimingWireCapacitanceProfile(context.routing_layer, wirelength_um, context.wire_width_um);
}

auto resetNetParasitic(FastStaNetParasitic& parasitic) -> void
{
  parasitic.terminals_are_slots = false;
  parasitic.resetReduction();
  parasitic.rc_nodes.clear();
  parasitic.rc_edges.clear();
  parasitic.setRootRcNodeId(kInvalidFastStaRcNodeId);
  parasitic.pi = FastStaPiModel{};
  parasitic.total_cap_pf = 0.0;
  parasitic.lateral_cap_pf = 0.0;
  parasitic.pre_reduced_pi_elmore = false;
  parasitic.valid = false;
}

auto appendRcEdgeWithCapacitanceProfile(const FastStaContext& context, FastStaNetParasitic& parasitic, FastStaRcNodeId from_id, FastStaRcNodeId to_id,
                                        int distance_dbu) -> void
{
  const auto resistance_ohm = queryWireResistanceOhm(context, distance_dbu);
  const auto capacitance_profile = queryWireCapacitanceProfile(context, distance_dbu);
  const auto capacitance_pf = capacitance_profile.total_cap_pf;
  const auto driver_capacitance_pf = capacitance_profile.timing_effective_cap_pf;
  parasitic.rc_edges.push_back(FastStaRcEdge{
      .from = from_id,
      .to = to_id,
      .resistance_ohm = resistance_ohm,
      .ground_capacitance_pf = capacitance_profile.ground_cap_pf,
      .coupling_capacitance_pf = capacitance_profile.coupling_cap_pf,
      .capacitance_pf = capacitance_pf,
      .timing_coupling_factor = capacitance_profile.timing_coupling_factor,
      .driver_capacitance_pf = driver_capacitance_pf,
  });
  parasitic.rc_nodes.at(from_id).editDetails().ground_cap_pf += capacitance_profile.ground_cap_pf / 2.0;
  parasitic.rc_nodes.at(to_id).editDetails().ground_cap_pf += capacitance_profile.ground_cap_pf / 2.0;
  parasitic.rc_nodes.at(from_id).editDetails().coupling_cap_pf += capacitance_profile.coupling_cap_pf / 2.0;
  parasitic.rc_nodes.at(to_id).editDetails().coupling_cap_pf += capacitance_profile.coupling_cap_pf / 2.0;
  parasitic.rc_nodes.at(from_id).wire_cap_pf += capacitance_pf / 2.0;
  parasitic.rc_nodes.at(to_id).wire_cap_pf += capacitance_pf / 2.0;
  parasitic.rc_nodes.at(from_id).driver_wire_cap_pf += driver_capacitance_pf / 2.0;
  parasitic.rc_nodes.at(to_id).driver_wire_cap_pf += driver_capacitance_pf / 2.0;
  parasitic.rc_nodes.at(from_id).lateral_cap_pf += capacitance_profile.edge_cap_pf / 2.0;
  parasitic.rc_nodes.at(to_id).lateral_cap_pf += capacitance_profile.edge_cap_pf / 2.0;
}

auto canonicalizeAffineRcTree(const FastStaContext& context, FastStaNetParasitic& parasitic) -> bool
{
  if (!FastStaClockWire::canonicalizeAffineGeometry(parasitic))
    return false;
  auto tree = std::move(parasitic.rc_edges);
  parasitic.rc_edges.clear();
  parasitic.rc_edges.reserve(tree.size());
  for (const auto& edge : tree) {
    const auto distance = manhattanDistanceDbu(parasitic.rc_nodes[edge.from].location, parasitic.rc_nodes[edge.to].location);
    appendRcEdgeWithCapacitanceProfile(context, parasitic, edge.from, edge.to, distance);
  }
  return true;
}

auto appendRcEdgeWithElectricalValues(FastStaNetParasitic& parasitic, FastStaRcNodeId from_id, FastStaRcNodeId to_id, double resistance_ohm,
                                      double capacitance_pf) -> void
{
  const auto cap_pf = capacitance_pf;
  parasitic.rc_edges.push_back(FastStaRcEdge{
      .from = from_id,
      .to = to_id,
      .resistance_ohm = resistance_ohm,
      .ground_capacitance_pf = cap_pf,
      .coupling_capacitance_pf = 0.0,
      .capacitance_pf = cap_pf,
      .timing_coupling_factor = 0.0,
      .driver_capacitance_pf = cap_pf,
  });
  parasitic.rc_nodes.at(from_id).editDetails().ground_cap_pf += cap_pf / 2.0;
  parasitic.rc_nodes.at(to_id).editDetails().ground_cap_pf += cap_pf / 2.0;
  parasitic.rc_nodes.at(from_id).wire_cap_pf += cap_pf / 2.0;
  parasitic.rc_nodes.at(to_id).wire_cap_pf += cap_pf / 2.0;
  parasitic.rc_nodes.at(from_id).driver_wire_cap_pf += cap_pf / 2.0;
  parasitic.rc_nodes.at(to_id).driver_wire_cap_pf += cap_pf / 2.0;
}

using RcNodeIndex = boost::unordered_flat_map<std::pair<int, int>, FastStaRcNodeId, FastStaPointKeyHash>;

auto appendRcNode(FastStaNet& net, RcNodeIndex& index, FastStaPoint point) -> FastStaRcNodeId
{
  auto& parasitic = net.editParasitic();
  const auto rc_node_id = parasitic.rc_nodes.size();
  const auto [entry, inserted] = index.try_emplace({point.x_dbu, point.y_dbu}, rc_node_id);
  if (!inserted) {
    return entry->second;
  }
  parasitic.rc_nodes.emplace_back();
  parasitic.rc_nodes.back().location = point;
  return rc_node_id;
}

auto attachNetTerminals(const FastStaContext& context, FastStaNet& net, const RcNodeIndex& index) -> bool
{
  const auto attach = [&](FastStaNodeId node_id) -> bool {
    if (node_id >= context.nodes.size()) {
      return false;
    }
    const auto point = context.nodes.at(node_id).location;
    const auto rc_iter = index.find({point.x_dbu, point.y_dbu});
    if (rc_iter == index.end() || rc_iter->second >= net.parasitic().rc_nodes.size()) {
      return false;
    }
    auto& rc_node = net.editParasitic().rc_nodes.at(rc_iter->second);
    if (rc_node.terminal_node_id == kInvalidFastStaNodeId) {
      rc_node.terminal_node_id = node_id;
    }
    if (std::ranges::find(rc_node.details().terminals, node_id) == rc_node.details().terminals.end()) {
      rc_node.editDetails().terminals.push_back(node_id);
    }
    return true;
  };
  if (!attach(net.driver_node_id)) {
    return false;
  }
  return std::ranges::all_of(context.netLoads(net), attach);
}

auto indexNetLoadRcNodes(const FastStaContext& context, FastStaNet& net) -> void
{
  const auto loads = context.netLoads(net);
  std::unordered_map<FastStaNodeId, FastStaRcNodeId> rc_node_by_terminal;
  for (FastStaRcNodeId rc_node_id = 0U; rc_node_id < net.parasitic().rc_nodes.size(); ++rc_node_id) {
    const auto& rc_node = net.parasitic().rc_nodes.at(rc_node_id);
    if (rc_node.terminal_node_id != kInvalidFastStaNodeId) {
      rc_node_by_terminal.try_emplace(net.resolveRcTerminal(rc_node.terminal_node_id, loads), rc_node_id);
    }
    for (const auto terminal_node_id : rc_node.details().terminals) {
      rc_node_by_terminal.try_emplace(net.resolveRcTerminal(terminal_node_id, loads), rc_node_id);
    }
  }
  auto& ids = net.editLoadRcNodes();
  ids.clear();
  ids.reserve(loads.size());
  for (const auto load_node_id : loads) {
    const auto iter = rc_node_by_terminal.find(load_node_id);
    ids.push_back(iter == rc_node_by_terminal.end() ? kInvalidFastStaRcNodeId : iter->second);
  }
}

auto allNetTerminalsCoincident(const FastStaContext& context, const FastStaNet& net) -> bool
{
  if (net.driver_node_id >= context.nodes.size()) {
    return false;
  }
  const auto location = context.nodes.at(net.driver_node_id).location;
  return std::ranges::all_of(context.netLoads(net), [&](FastStaNodeId node_id) -> bool {
    return node_id < context.nodes.size() && context.nodes.at(node_id).location.x_dbu == location.x_dbu
           && context.nodes.at(node_id).location.y_dbu == location.y_dbu;
  });
}

template <typename Visit>
auto visitRcTerminals(const FastStaRcNode& rc, const Visit& visit) -> void
{
  if (rc.details().terminals.empty()
      || (rc.details().terminals.size() == 1U && (rc.terminal_node_id == kInvalidFastStaNodeId || rc.details().terminals.front() == rc.terminal_node_id))) {
    const auto id = rc.details().terminals.empty() ? rc.terminal_node_id : rc.details().terminals.front();
    if (id != kInvalidFastStaNodeId) {
      visit(id);
    }
    return;
  }
  // Co-located terminals retain the existing capacitance summation order.
  std::unordered_set<FastStaNodeId> terminals(rc.details().terminals.begin(), rc.details().terminals.end());
  if (rc.terminal_node_id != kInvalidFastStaNodeId) {
    terminals.insert(rc.terminal_node_id);
  }
  for (const auto id : terminals) {
    visit(id);
  }
}

auto updateNetLoad(const FastStaContext& context, FastStaNet& net) -> void
{
  if (net.reuse_clock_reduction) {
    return;
  }
  if (!net.parasitic().rc_nodes.empty()) {
    const auto loads = context.netLoads(net);
    auto& parasitic = net.editParasitic();
    auto load_cap_pf = 0.0;
    std::unordered_set<FastStaNodeId> rc_terminal_nodes;
    for (auto& rc_node : parasitic.rc_nodes) {
      rc_node.pin_cap_pf = 0.0;
      visitRcTerminals(rc_node, [&](FastStaNodeId handle) {
        const auto terminal_node_id = net.resolveRcTerminal(handle, loads);
        if (terminal_node_id < context.nodes.size()) {
          rc_node.pin_cap_pf += lateRisePinCapPf(context.nodes.at(terminal_node_id));
          rc_terminal_nodes.insert(terminal_node_id);
        }
      });
      rc_node.editDetails().cap_pf = rc_node.wire_cap_pf + rc_node.pin_cap_pf;
      load_cap_pf += rc_node.details().cap_pf;
    }
    for (const auto load_node_id : context.netLoads(net)) {
      if (load_node_id < context.nodes.size() && !rc_terminal_nodes.contains(load_node_id)) {
        load_cap_pf += lateRisePinCapPf(context.nodes.at(load_node_id));
      }
    }
    parasitic.total_cap_pf = load_cap_pf;
    net.load_cap_pf = load_cap_pf;
    return;
  }

  auto load_cap_pf = 0.0;
  for (const auto load_node_id : context.netLoads(net)) {
    if (load_node_id >= context.nodes.size()) {
      continue;
    }
    load_cap_pf += lateRisePinCapPf(context.nodes.at(load_node_id));
  }
  load_cap_pf += net.wire_cap_pf;
  net.load_cap_pf = load_cap_pf;
}

auto timingNodeCapPf(const FastStaContext& context, const FastStaNet& net, const FastStaRcNode& rc_node, bool driver_cap, std::size_t analysis_index,
                     std::size_t transition_index) -> double
{
  auto cap_pf = std::max(0.0, driver_cap ? rc_node.driver_wire_cap_pf : rc_node.wire_cap_pf);
  // Early uses physical load. Late adds only the coplanar Miller increment
  // (the isolated fallback keeps its legacy LEF fringe increment).
  if (analysis_index == 1U)
    cap_pf += std::max(0.0, rc_node.lateral_cap_pf);
  const auto loads = context.netLoads(net);
  visitRcTerminals(rc_node, [&](FastStaNodeId handle) {
    const auto terminal_node_id = net.resolveRcTerminal(handle, loads);
    if (terminal_node_id < context.nodes.size()) {
      const auto& node = context.nodes.at(terminal_node_id);
      const auto profiled_cap = node.inputCaps().at(analysis_index).at(transition_index);
      cap_pf += std::max(0.0, node.input_cap_profile_available ? profiled_cap : node.inputCapPf());
    }
  });
  return cap_pf;
}

}  // namespace

auto FastStaParasitics::updateNetLoads(FastStaContext& context) -> void
{
  for (auto& net : context.nets) {
    updateNetLoad(context, net);
  }
}

auto FastStaParasitics::updateNetLoads(FastStaContext& context, const std::vector<FastStaNetId>& net_ids) -> void
{
  for (const auto net_id : net_ids) {
    if (net_id >= context.nets.size()) {
      continue;
    }
    auto& net = context.nets.at(net_id);
    updateNetLoad(context, net);
  }
}

namespace {

template <typename Expand>
auto buildNetParasitic(const FastStaContext& context, FastStaNet& net, std::span<const FastStaRcSegment> segments, std::string& failure, bool use_layered,
                       Expand expand) -> bool
{
  auto& parasitic = net.editParasitic();
  resetNetParasitic(parasitic);
  net.clearLoadRcNodes();
  const auto reject = [&](const std::string& reason) -> bool { return rejectParasitic(net, failure, reason); };
  thread_local RcNodeIndex index;
  index.clear();
  if (net.external_pad_boundary) {
    // An unlocated top port or a placed port directly overlapping the fixed
    // pad terminal is an electrical alias, not an in-chip route.
    if (!segments.empty() || net.driver_node_id >= context.nodes.size() || context.netLoads(net).size() != 1U
        || context.netLoads(net).front() >= context.nodes.size())
      return reject("external_pad_boundary_identity_or_geometry_invalid");
    const auto load = context.netLoads(net).front();
    const auto& driver_node = context.nodes.at(net.driver_node_id);
    const auto& load_node = context.nodes.at(load);
    if (driver_node.top_level == load_node.top_level)
      return reject("external_pad_boundary_identity_or_geometry_invalid");
    const auto located = [](FastStaPoint point) -> bool { return point.x_dbu >= 0 && point.y_dbu >= 0; };
    const auto anchor = driver_node.top_level ? load_node.location : driver_node.location;
    if (!located(anchor))
      return reject("external_pad_boundary_anchor_unavailable");
    parasitic.setRootRcNodeId(appendRcNode(net, index, anchor));
    auto& root = parasitic.rc_nodes.at(parasitic.rootRcNodeId());
    root.terminal_node_id = net.driver_node_id;
    root.editDetails().terminals = {net.driver_node_id, load};
    net.editLoadRcNodes() = {parasitic.rootRcNodeId()};
    if (const auto issue = validateParasitic(context, net); issue.has_value())
      return reject(*issue);
    updateNetLoad(context, net);
    return true;
  }

  if (segments.empty()) {
    if (!allNetTerminalsCoincident(context, net)) {
      return reject("segments_missing_for_noncoincident_terminals");
    }
    parasitic.setRootRcNodeId(appendRcNode(net, index, context.nodes.at(net.driver_node_id).location));
    if (!attachNetTerminals(context, net, index)) {
      resetNetParasitic(parasitic);
      return reject("terminal_attachment_failed");
    }
    if (use_layered) {
      if (const auto issue = expand(); issue)
        return reject(*issue);
    }
    if (const auto issue = validateParasitic(context, net); issue.has_value()) {
      return reject(*issue);
    }
    return true;
  }

  const bool geometry_only = std::ranges::none_of(segments, &FastStaRcSegment::electrical_values_valid);
  for (const auto& segment : segments) {
    if (segment.electrical_values_valid && (!finiteNonnegative(segment.resistance_ohm) || !finiteNonnegative(segment.capacitance_pf))) {
      return reject("segment_electrical_value_invalid");
    }
    const auto from_id = appendRcNode(net, index, segment.begin);
    const auto to_id = appendRcNode(net, index, segment.end);
    if (from_id == to_id) {
      if (segment.electrical_values_valid && (segment.resistance_ohm != 0.0 || segment.capacitance_pf != 0.0)) {
        return reject("self_loop_has_electrical_values");
      }
      continue;
    }
    const auto distance_dbu = manhattanDistanceDbu(segment.begin, segment.end);
    if (segment.electrical_values_valid) {
      appendRcEdgeWithElectricalValues(parasitic, from_id, to_id, segment.resistance_ohm, segment.capacitance_pf);
    } else if (geometry_only) {
      parasitic.rc_edges.push_back({.from = from_id, .to = to_id});
    } else {
      appendRcEdgeWithCapacitanceProfile(context, parasitic, from_id, to_id, distance_dbu);
    }
  }

  const bool affine = geometry_only && !use_layered;
  if (affine) {
    // A terminal may lie inside a shared segment, with no raw endpoint.
    for (const auto load : context.netLoads(net)) {
      if (load < context.nodes.size())
        appendRcNode(net, index, context.nodes[load].location);
    }
  }
  if (net.driver_node_id < context.nodes.size()) {
    const auto point = context.nodes.at(net.driver_node_id).location;
    if (affine) {
      parasitic.setRootRcNodeId(appendRcNode(net, index, point));
    } else if (const auto iter = index.find({point.x_dbu, point.y_dbu}); iter != index.end()) {
      parasitic.setRootRcNodeId(iter->second);
    }
  }
  if (parasitic.rootRcNodeId() == kInvalidFastStaRcNodeId) {
    return reject("driver_not_in_segments");
  }
  if (!attachNetTerminals(context, net, index)) {
    resetNetParasitic(parasitic);
    return reject("terminal_attachment_failed");
  }
  if (use_layered) {
    if (const auto issue = expand(); issue)
      return reject(*issue);
  }
  if (affine && !canonicalizeAffineRcTree(context, parasitic)) {
    return reject("affine_geometry_disconnected_or_invalid");
  }
  if (const auto issue = validateParasitic(context, net); issue.has_value()) {
    return reject(*issue);
  }
  return true;
}

auto bindRouteTerminalSlots(const FastStaContext& context, FastStaNet& net) -> void
{
  if (!net.has_routed_clock_geometry || std::ranges::any_of(net.parasitic().rc_nodes, [](const auto& node) {
        const auto& terms = node.details().terminals;
        return terms.size() > 1U || (!terms.empty() && terms.front() != node.terminal_node_id);
      })) {
    return;
  }
  const auto loads = context.netLoads(net);
  std::unordered_map<FastStaNodeId, FastStaNodeId> slots;
  slots.reserve(loads.size() + 1U);
  slots.emplace(net.driver_node_id, 0U);
  for (std::size_t index = 0U; index < loads.size(); ++index) {
    slots.emplace(loads[index], index + 1U);
  }
  auto& parasitic = net.editParasitic();
  for (auto& node : parasitic.rc_nodes) {
    if (node.terminal_node_id != kInvalidFastStaNodeId) {
      node.terminal_node_id = slots.at(node.terminal_node_id);
      if (!node.details().terminals.empty()) {
        node.editDetails().terminals.front() = node.terminal_node_id;
      }
    }
  }
  parasitic.terminals_are_slots = true;
}

}  // namespace

auto FastStaParasitics::buildNetParasiticFromSegments(FastStaContext& context, FastStaNetId net_id, const std::vector<FastStaRcSegment>& segments) -> bool
{
  if (net_id >= context.nets.size()) {
    return false;
  }
  context.timing_valid = false;
  context.power_valid = false;
  auto& net = context.nets.at(net_id);
  std::string failure;
  const bool clock_geometry
      = net.domain == FastStaNetDomain::kClock && !net.external_pad_boundary && std::ranges::none_of(segments, &FastStaRcSegment::electrical_values_valid);
  if (clock_geometry) {
    if (const auto issue = FastStaClockWire::prepareTechnology(context); issue) {
      rejectParasitic(net, failure, *issue);
      return publishParasiticFailure(context, std::move(failure));
    }
  }
  const bool use_layered = clock_geometry && static_cast<bool>(context.clock_wire_technology);
  const auto expand = [&] { return FastStaClockWire::expand(context, net); };
  if (!buildNetParasitic(context, net, segments, failure, use_layered, expand)) {
    return publishParasiticFailure(context, std::move(failure));
  }
  bindRouteTerminalSlots(context, net);
  return true;
}

auto FastStaParasitics::buildClockNetParasitics(FastStaContext& context, std::span<const FastStaNetSegmentJob> jobs) -> std::optional<FastStaNetId>
{
  if (jobs.empty()) {
    return std::nullopt;
  }
  const auto sequential = [&]() -> std::optional<FastStaNetId> {
    for (const auto& job : jobs) {
      if (!buildNetParasiticFromSegments(context, job.id, *job.segments)) {
        return job.id;
      }
    }
    return std::nullopt;
  };
  if (context.worker_count <= 1U || jobs.size() == 1U) {
    return sequential();
  }
  const auto layered = [&](const FastStaNetSegmentJob& job) {
    const auto& net = context.nets.at(job.id);
    return net.domain == FastStaNetDomain::kClock && !net.external_pad_boundary
           && std::ranges::none_of(*job.segments, &FastStaRcSegment::electrical_values_valid);
  };
  std::vector<const std::vector<ClockWirePinMetal>*> pins;
  const bool has_clock_geometry = std::ranges::any_of(jobs, layered);
  if (has_clock_geometry && FastStaClockWire::prepareTechnology(context)) {
    return sequential();
  }
  const bool use_layered = has_clock_geometry && static_cast<bool>(context.clock_wire_technology);
  if (use_layered) {
    if (FastStaClockWire::preparePhysicalEnvironment(context, *context.clock_wire_technology)) {
      return sequential();
    }
    pins.resize(context.nodes.size());
    std::vector<bool> prepared(context.nodes.size());
    const auto prepare_pin = [&](FastStaNodeId id) {
      if (id < pins.size() && !prepared[id]) {
        pins[id] = FastStaClockWire::pinMetal(context, id);
        prepared[id] = true;
      }
    };
    for (const auto& job : jobs) {
      if (layered(job)) {
        const auto& net = context.nets.at(job.id);
        prepare_pin(net.driver_node_id);
        for (const auto load : context.netLoads(net)) {
          prepare_pin(load);
        }
      }
    }
  }

  context.timing_valid = false;
  context.power_valid = false;
  std::vector<std::string> failures(jobs.size());
  std::vector<std::exception_ptr> errors(jobs.size());
  const auto workers = static_cast<int>(std::min(context.worker_count, Wrapper::queryParallelWorkerCount()));
  context.clock_pin_access_batch = pins;
#pragma omp parallel for schedule(static) num_threads(workers) if (!omp_in_parallel())
  for (std::ptrdiff_t index = 0; index < std::ssize(jobs); ++index) {
    try {
      const auto& job = jobs[index];
      auto& net = context.nets.at(job.id);
      const auto expand = [&] { return FastStaClockWire::expand(context, net); };
      if (buildNetParasitic(context, net, *job.segments, failures[index], use_layered && layered(job), expand)) {
        bindRouteTerminalSlots(context, net);
      }
    } catch (...) {
      errors[index] = std::current_exception();
    }
  }
  context.clock_pin_access_batch = {};
  for (std::size_t index = 0U; index < jobs.size(); ++index) {
    if (errors[index]) {
      std::rethrow_exception(errors[index]);
    }
    if (!failures[index].empty()) {
      publishParasiticFailure(context, std::move(failures[index]));
      return jobs[index].id;
    }
  }
  return std::nullopt;
}

auto FastStaParasitics::rejectPreexistingRoutedClocks(const FastStaContext& context) -> std::optional<std::string>
{
  if (context.wrapper == nullptr) {
    return std::nullopt;
  }
  for (const auto& net : context.nets) {
    if (net.domain == FastStaNetDomain::kClock && context.wrapper->isPreexistingRoutedNet(net.name())) {
      return "preexisting_routed_clock_net_unsupported:" + net.name();
    }
  }
  return std::nullopt;
}

namespace {

auto reduceRootMoments(const FastStaRcMoments& root_state) -> PiReductionResult
{
  PiReductionResult result{.total_cap_pf = root_state.y1, .pi = {}, .valid = true};
  if (std::abs(root_state.y2) <= 1e-18 || std::abs(root_state.y3) <= 1e-18) {
    result.pi.near_cap_pf = result.total_cap_pf;
    result.pi.far_cap_pf = 0.0;
    result.pi.resistance_ohm = 0.0;
    return result;
  }

  const auto c1 = root_state.y2 * root_state.y2 / root_state.y3;
  const auto c2 = root_state.y1 - c1;
  const auto rpi = -root_state.y3 * root_state.y3 / (root_state.y2 * root_state.y2 * root_state.y2);
  if (!std::isfinite(c1) || !std::isfinite(c2) || !std::isfinite(rpi)) {
    return PiReductionResult{};
  }
  result.pi.near_cap_pf = std::max(0.0, c2);
  result.pi.far_cap_pf = std::max(0.0, c1);
  result.pi.resistance_ohm = std::max(0.0, rpi);
  return result;
}

auto reduceBuiltNet(const FastStaContext& context, FastStaNet& net, std::string& failure) -> bool
{
  if (net.domain == FastStaNetDomain::kAbsorbed) {
    return true;
  }
  auto& parasitic = net.editParasitic();
  parasitic.valid = false;
  if (const auto issue = validateParasitic(context, net); issue.has_value()) {
    return rejectParasitic(net, failure, *issue);
  }
  if (parasitic.pre_reduced_pi_elmore) {
    auto total_cap_pf = 0.0;
    auto driver_total_cap_pf = 0.0;
    for (auto& rc_node : parasitic.rc_nodes) {
      for (auto& delays : rc_node.editDetails().elmore_delay_ns_by_timing) {
        delays.fill(rc_node.details().elmore_delay_ns);
      }
      rc_node.pin_cap_pf = 0.0;
      visitRcTerminals(rc_node, [&](FastStaNodeId handle) {
        const auto terminal_node_id = net.resolveRcTerminal(handle, context.netLoads(net));
        if (terminal_node_id < context.nodes.size()) {
          rc_node.pin_cap_pf += lateRisePinCapPf(context.nodes.at(terminal_node_id));
        }
      });
      rc_node.editDetails().cap_pf = rc_node.wire_cap_pf + rc_node.pin_cap_pf;
      const auto driver_cap_pf = rc_node.driver_wire_cap_pf + rc_node.pin_cap_pf;
      if (!finiteNonnegative(rc_node.details().cap_pf) || !finiteNonnegative(driver_cap_pf)) {
        return rejectParasitic(net, failure, "pre_reduced_capacitance_overflow");
      }
      total_cap_pf += rc_node.details().cap_pf;
      driver_total_cap_pf += driver_cap_pf;
    }
    if (!finiteNonnegative(total_cap_pf) || !finiteNonnegative(driver_total_cap_pf)) {
      return rejectParasitic(net, failure, "pre_reduced_total_capacitance_overflow");
    }
    parasitic.total_cap_pf = total_cap_pf;
    for (auto& models : parasitic.editDriverPiByTiming()) {
      models.fill(parasitic.pi);
    }
    net.load_cap_pf = total_cap_pf;
    parasitic.valid = true;
    net.reduction_captured = true;
    indexNetLoadRcNodes(context, net);
    return true;
  }
  const auto adjacency = buildAdjacency(parasitic);
  std::vector<FastStaRcNodeId> parents(parasitic.rc_nodes.size(), kInvalidFastStaRcNodeId);
  std::vector<double> parent_resistances(parasitic.rc_nodes.size(), 0.0);
  std::vector<FastStaRcNodeId> traversal{parasitic.rootRcNodeId()};
  parents.at(parasitic.rootRcNodeId()) = parasitic.rootRcNodeId();
  for (std::size_t index = 0U; index < traversal.size(); ++index) {
    const auto node_id = traversal.at(index);
    for (const auto& [next_id, resistance] : adjacency.at(node_id)) {
      if (parents.at(next_id) == kInvalidFastStaRcNodeId) {
        parents.at(next_id) = node_id;
        parent_resistances.at(next_id) = resistance;
        traversal.push_back(next_id);
      }
    }
  }

  auto reduce_pi_model
      = [&](bool use_driver_cap, std::size_t analysis_index, std::size_t transition_index, std::vector<double>& downstream_by_node) -> PiReductionResult {
    downstream_by_node.assign(parasitic.rc_nodes.size(), 0.0);
    std::vector<FastStaRcMoments> moments(parasitic.rc_nodes.size());
    for (const auto node_id : traversal | std::views::reverse) {
      auto& node = parasitic.rc_nodes.at(node_id);
      const auto node_cap_pf = timingNodeCapPf(context, net, node, use_driver_cap, analysis_index, transition_index);
      FastStaRcMoments state{
          .y1 = node_cap_pf,
          .y2 = 0.0,
          .y3 = 0.0,
          .downstream_cap = node_cap_pf,
      };

      for (const auto& [child_id, resistance_ohm] : adjacency.at(node_id)) {
        if (parents.at(child_id) != node_id || child_id == node_id) {
          continue;
        }
        const auto& child_state = moments.at(child_id);
        state.merge(child_state, resistance_ohm);
      }
      if (!finiteNonnegative(state.y1) || !std::isfinite(state.y2) || !std::isfinite(state.y3) || !finiteNonnegative(state.downstream_cap)) {
        return PiReductionResult{};
      }
      downstream_by_node.at(node_id) = state.downstream_cap;
      moments.at(node_id) = state;
    }

    const auto& root_state = moments.at(parasitic.rootRcNodeId());
    return reduceRootMoments(root_state);
  };

  parasitic.lateral_cap_pf = 0.0;
  for (const auto& node : parasitic.rc_nodes)
    parasitic.lateral_cap_pf += std::max(0.0, node.lateral_cap_pf);
  for (std::size_t analysis_index = 0U; analysis_index < 2U; ++analysis_index) {
    for (std::size_t transition_index = 0U; transition_index < 2U; ++transition_index) {
      std::vector<double> downstream_by_node;
      const auto physical_result = reduce_pi_model(false, analysis_index, transition_index, downstream_by_node);
      if (!physical_result.valid) {
        return rejectParasitic(net, failure, "pi_moment_numeric_overflow");
      }
      for (const auto node_id : traversal) {
        auto& elmore = parasitic.rc_nodes.at(node_id).editDetails().elmore_delay_ns_by_timing.at(analysis_index).at(transition_index);
        elmore = node_id == parasitic.rootRcNodeId()
                     ? 0.0
                     : parasitic.rc_nodes.at(parents.at(node_id)).details().elmore_delay_ns_by_timing.at(analysis_index).at(transition_index)
                           + parent_resistances.at(node_id) * downstream_by_node.at(node_id) * 1e-3;
        if (!finiteNonnegative(elmore)) {
          return rejectParasitic(net, failure, "elmore_numeric_overflow");
        }
      }

      std::vector<double> driver_downstream_by_node;
      const auto driver_result = reduce_pi_model(true, analysis_index, transition_index, driver_downstream_by_node);
      if (!driver_result.valid) {
        return rejectParasitic(net, failure, "driver_pi_moment_numeric_overflow");
      }
      parasitic.editDriverPiByTiming().at(analysis_index).at(transition_index) = driver_result.pi;
      if (analysis_index == 1U && transition_index == 0U) {
        // Preserve nominal capacitance for the net's stored load and power.
        // The electrical query can read the full late load from the pi models.
        parasitic.total_cap_pf = std::max(0.0, physical_result.total_cap_pf - parasitic.lateral_cap_pf);
        parasitic.pi = physical_result.pi;
        for (std::size_t node_id = 0U; node_id < parasitic.rc_nodes.size(); ++node_id) {
          auto& node = parasitic.rc_nodes.at(node_id);
          node.editDetails().downstream_cap_pf = downstream_by_node.at(node_id);
          node.editDetails().elmore_delay_ns = node.details().elmore_delay_ns_by_timing.at(analysis_index).at(transition_index);
        }
      }
    }
  }
  net.load_cap_pf = parasitic.total_cap_pf;
  parasitic.valid = true;
  net.reduction_captured = true;
  indexNetLoadRcNodes(context, net);
  return true;
}

auto buildImportedSignal(const FastStaContext& context, FastStaNet& net, std::string& failure) -> bool
{
  const auto segments = net.signal_rc->segments();
  // Imported segments already carry their authoritative electrical values,
  // even when a later clock view reclassifies the net.
  const auto unlayered = [] { return std::optional<std::string>{}; };
  if (!buildNetParasitic(context, net, segments, failure, false, unlayered)) {
    return false;
  }
  updateNetLoad(context, net);
  return true;
}

// Use the same moment operations as the general tree for a single edge.
auto storeSignalProfiles(FastStaSignalReduction& compact, std::vector<FastStaPiModel>& profiles, const FastStaTimingPiModels& values) -> void
{
  compact.profiles = &profiles;
  compact.profile_begin = FastStaPointIndexOf(profiles.size());
  const auto exact = [](double lhs, double rhs) { return std::bit_cast<std::uint64_t>(lhs) == std::bit_cast<std::uint64_t>(rhs); };
  for (std::size_t index = 0U; index < compact.profile_indices.size(); ++index) {
    const auto& value = values[index / 2U][index % 2U];
    const auto first = profiles.begin() + compact.profile_begin;
    const auto match = std::find_if(first, profiles.end(), [&](const auto& prior) {
      return exact(value.near_cap_pf, prior.near_cap_pf) && exact(value.resistance_ohm, prior.resistance_ohm) && exact(value.far_cap_pf, prior.far_cap_pf);
    });
    compact.profile_indices[index] = static_cast<unsigned char>(match - first);
    if (match == profiles.end()) {
      profiles.push_back(value);
    }
  }
}

auto reduceSingleSignalEdge(const FastStaContext& context, FastStaNet& net, FastStaSignalReduction& compact, std::vector<FastStaPiModel>& profiles,
                            std::span<FastStaElmoreProfile> loads) -> bool
{
  const auto segments = net.signal_rc->segments();
  const auto terminals = context.netLoads(net);
  if (segments.size() != 1U || terminals.size() != 1U || net.driver_node_id >= context.nodes.size() || terminals.front() >= context.nodes.size()
      || net.driver_node_id == terminals.front() || net.external_pad_boundary) {
    return false;
  }
  const auto& driver = context.nodes[net.driver_node_id];
  const auto& load = context.nodes[terminals.front()];
  const auto& edge = segments.front();
  if (!edge.electrical_values_valid || !finiteNonnegative(edge.resistance_ohm) || !finiteNonnegative(edge.capacitance_pf) || driver.location == load.location
      || !((edge.begin == driver.location && edge.end == load.location) || (edge.end == driver.location && edge.begin == load.location))) {
    return false;
  }
  FastStaRcNode root(edge.capacitance_pf / 2.0, net.driver_node_id);
  FastStaRcNode receiver(edge.capacitance_pf / 2.0, terminals.front());
  for (const auto* node : {&driver, &load}) {
    if (!finiteNonnegative(node->inputCapPf())
        || (node->input_cap_profile_available
            && (!std::ranges::all_of(node->inputCaps()[0], finiteNonnegative) || !std::ranges::all_of(node->inputCaps()[1], finiteNonnegative)))) {
      return false;
    }
  }
  auto load_cap_pf = 0.0;
  FastStaTimingPiModels driver_pi;
  for (std::size_t analysis = 0; analysis < 2U; ++analysis) {
    for (std::size_t transition = 0; transition < 2U; ++transition) {
      const auto near = timingNodeCapPf(context, net, root, false, analysis, transition);
      const auto far = timingNodeCapPf(context, net, receiver, false, analysis, transition);
      auto moments = FastStaRcMoments{.y1 = near, .downstream_cap = near};
      moments.merge({.y1 = far, .downstream_cap = far}, edge.resistance_ohm);
      const auto delay = 0.0 + edge.resistance_ohm * far * 1e-3;
      if (!finiteNonnegative(moments.y1) || !std::isfinite(moments.y2) || !std::isfinite(moments.y3) || !finiteNonnegative(delay)) {
        return false;
      }
      const auto reduced = reduceRootMoments(moments);
      if (!reduced.valid) {
        return false;
      }
      driver_pi[analysis][transition] = reduced.pi;
      loads.front()[analysis][transition] = delay;
      if (analysis == 1U && transition == 0U) {
        load_cap_pf = std::max(0.0, reduced.total_cap_pf - 0.0);
      }
    }
  }
  storeSignalProfiles(compact, profiles, driver_pi);
  compact.lateral_cap_pf = 0.0;
  compact.node_count = 2U;
  compact.edge_count = 1U;
  compact.pin_cap_count = static_cast<std::size_t>(lateRisePinCapPf(driver) > 0.0) + static_cast<std::size_t>(lateRisePinCapPf(load) > 0.0);
  compact.loads = loads.data();
  net.load_cap_pf = load_cap_pf;
  return true;
}

auto reduceNet(FastStaContext& context, FastStaNet& net, std::string& failure, FastStaSignalRc* compact = nullptr, std::span<FastStaElmoreProfile> loads = {},
               FastStaSignalReduction* reduction = nullptr, std::vector<FastStaPiModel>* profiles = nullptr) -> bool
{
  if (compact != nullptr && net.parasitic().rc_nodes.empty()) {
    *compact = *net.signal_rc;
    if (reduceSingleSignalEdge(context, net, *reduction, *profiles, loads)) {
      compact->reduction = reduction;
      net.signal_rc = compact;
      net.releaseSignalScratch();
      return true;
    }
  }
  if ((net.signal_rc && net.parasitic().rc_nodes.empty()) && !buildImportedSignal(context, net, failure)) {
    return false;
  }
  if (!reduceBuiltNet(context, net, failure)) {
    return false;
  }
  if (!net.signal_rc || net.domain != FastStaNetDomain::kLogic) {
    return true;
  }
  const auto& parasitic = net.parasitic();
  if (compact == nullptr) {
    struct SingleReduction
    {
      FastStaSignalRc rc;
      FastStaSignalReduction reduction;
      std::vector<FastStaPiModel> profiles;
      std::vector<FastStaElmoreProfile> loads;
    };
    auto storage = std::make_shared<SingleReduction>();
    storage->loads.resize(context.netLoads(net).size());
    compact = &storage->rc;
    context.signal_rc_storage.push_back(storage);
    loads = storage->loads;
    reduction = &storage->reduction;
    profiles = &storage->profiles;
  }
  *compact = *net.signal_rc;
  storeSignalProfiles(*reduction, *profiles, parasitic.driverPiByTiming());
  reduction->lateral_cap_pf = parasitic.lateral_cap_pf;
  reduction->node_count = FastStaPointIndexOf(parasitic.rc_nodes.size());
  reduction->edge_count = FastStaPointIndexOf(parasitic.rc_edges.size());
  std::size_t pin_cap_count = 0U;
  for (const auto& node : parasitic.rc_nodes) {
    if (node.pin_cap_pf > 0.0) {
      pin_cap_count += node.details().terminals.size();
    }
  }
  const auto& load_nodes = net.loadRcNodes();
  for (std::size_t index = 0U; index < load_nodes.size(); ++index) {
    loads[index] = parasitic.rc_nodes.at(load_nodes[index]).details().elmore_delay_ns_by_timing;
  }
  reduction->loads = loads.data();
  reduction->pin_cap_count = FastStaPointIndexOf(pin_cap_count);
  compact->reduction = reduction;
  net.signal_rc = compact;
  net.releaseSignalScratch();
  return true;
}

}  // namespace

auto FastStaRcMoments::merge(const FastStaRcMoments& child_state, double resistance_ohm) -> void
{
  y1 += child_state.y1;
  y2 += child_state.y2 - resistance_ohm * child_state.y1 * child_state.y1;
  y3 += child_state.y3 - 2.0 * resistance_ohm * child_state.y1 * child_state.y2
        + resistance_ohm * resistance_ohm * child_state.y1 * child_state.y1 * child_state.y1;
  downstream_cap += child_state.downstream_cap;
}

auto FastStaRcMoments::driverPi() const -> std::optional<FastStaPiModel>
{
  const auto result = reduceRootMoments(*this);
  return result.valid ? std::optional{result.pi} : std::nullopt;
}

auto FastStaParasitics::materializeSignalNet(const FastStaContext& context, FastStaNet& net) -> bool
{
  std::string failure;
  return !net.reducedSignal() || (buildImportedSignal(context, net, failure) && reduceBuiltNet(context, net, failure));
}

auto FastStaParasitics::reduceToPiElmore(FastStaContext& context, FastStaNetId net_id) -> bool
{
  if (net_id >= context.nets.size()) {
    return false;
  }
  auto& net = context.nets.at(net_id);
  if (net.domain != FastStaNetDomain::kAbsorbed && net.parasitic().rc_nodes.empty() && !net.parasitic().pre_reduced_pi_elmore && !net.signal_rc
      && !buildNetParasiticFromSegments(context, net_id, {})) {
    return false;
  }
  std::string failure;
  return reduceNet(context, net, failure) || publishParasiticFailure(context, std::move(failure));
}

auto FastStaParasitics::reduceClockNets(FastStaContext& context, std::span<const FastStaNetId> ids) -> bool
{
  std::vector<FastStaNetId> dirty;
  dirty.reserve(ids.size());
  for (const auto id : ids) {
    if (!context.nets[id].reuse_clock_reduction) {
      dirty.push_back(id);
    }
  }
  if (dirty.empty()) {
    return true;
  }
  if (std::ranges::any_of(dirty, [&](auto id) { return context.nets[id].parasitic().rc_nodes.empty(); })) {
    updateNetLoads(context, dirty);
    return std::ranges::all_of(dirty, [&](auto id) { return reduceToPiElmore(context, id); });
  }
  std::vector<std::string> failures(dirty.size());
  std::vector<std::exception_ptr> errors(dirty.size());
  const auto workers = static_cast<int>(std::clamp(context.worker_count, std::size_t{1}, std::size_t{16}));
#pragma omp parallel for schedule(dynamic, 32) num_threads(workers) if (!omp_in_parallel() && workers > 1 && dirty.size() >= 128U)
  for (std::ptrdiff_t i = 0; i < std::ssize(dirty); ++i) {
    try {
      auto& net = context.nets[dirty[i]];
      updateNetLoad(context, net);
      (void) reduceNet(context, net, failures[i]);
    } catch (...) {
      errors[i] = std::current_exception();
    }
  }
  for (std::size_t i = 0; i < dirty.size(); ++i) {
    if (errors[i]) {
      std::rethrow_exception(errors[i]);
    }
    if (!failures[i].empty()) {
      return publishParasiticFailure(context, std::move(failures[i]));
    }
  }
  return true;
}

auto FastStaParasitics::reduceAllNets(FastStaContext& context, const FastStaContext* shared_live_graph) -> bool
{
  const auto workers = static_cast<int>(std::min<std::size_t>(context.worker_count, std::numeric_limits<int>::max()));
  const auto same_load = [&](FastStaNodeId id) {
    if (id >= shared_live_graph->nodes.size()) {
      return false;
    }
    const auto& previous = shared_live_graph->nodes[id];
    const auto& current = context.nodes[id];
    return current.location == previous.location && current.inputCapPf() == previous.inputCapPf()
           && current.input_cap_profile_available == previous.input_cap_profile_available && current.inputCaps() == previous.inputCaps();
  };
  // Creating a missing clock tree can lazily populate shared technology and
  // pin access. Keep those operations in net order on the calling thread.
  std::vector<FastStaNetId> built;
  built.reserve(shared_live_graph == nullptr ? context.nets.size() : context.clock_overlay_net_ids.size());
  for (FastStaNetId id = 0U; id < context.nets.size(); ++id) {
    auto& net = context.nets.at(id);
    if (net.domain == FastStaNetDomain::kAbsorbed || net.reuse_clock_reduction) {
      continue;
    }
    if (shared_live_graph != nullptr && id < shared_live_graph->nets.size() && net.domain == FastStaNetDomain::kLogic && net.reducedSignal()) {
      const auto& prior = shared_live_graph->nets[id];
      if (prior.domain == net.domain && prior.signal_rc == net.signal_rc && prior.driver_node_id == net.driver_node_id && prior.load_begin == net.load_begin
          && prior.load_count == net.load_count && same_load(net.driver_node_id)
          && (&context.logicGraph() == &shared_live_graph->logicGraph() || std::ranges::equal(context.netLoads(net), shared_live_graph->netLoads(prior)))
          && std::ranges::all_of(context.netLoads(net), same_load)) {
        continue;
      }
    }
    if (net.parasitic().rc_nodes.empty() && !net.parasitic().pre_reduced_pi_elmore && !net.signal_rc) {
      updateNetLoad(context, net);
      if (!reduceToPiElmore(context, id)) {
        return false;
      }
    } else {
      built.push_back(id);
    }
  }

  struct ReductionBatch
  {
    std::vector<FastStaSignalRc> nets;
    std::vector<FastStaSignalReduction> facts;
    std::vector<std::vector<FastStaPiModel>> profiles;
    std::vector<FastStaElmoreProfile> loads;
  };
  auto reduction = std::make_shared<ReductionBatch>();
  std::vector<std::size_t> offsets;
  offsets.reserve(built.size() + 1U);
  offsets.push_back(0U);
  std::vector<FastStaPointIndex> slots(built.size(), kInvalidFastStaPointIndex);
  std::size_t count = 0U;
  for (std::size_t index = 0U; index < built.size(); ++index) {
    const auto& net = context.nets[built[index]];
    const bool signal = net.signal_rc && net.domain == FastStaNetDomain::kLogic;
    offsets.push_back(offsets.back() + (signal ? context.netLoads(net).size() : 0U));
    if (signal) {
      slots[index] = FastStaPointIndexOf(count++);
    }
  }
  reduction->nets.resize(count);
  reduction->facts.resize(count);
  reduction->profiles.resize(workers);
  for (auto& profiles : reduction->profiles) {
    profiles.reserve(count / workers);
  }
  reduction->loads.resize(offsets.back());
  if (count != 0U) {
    context.signal_rc_storage.push_back(reduction);
  }
  std::exception_ptr exception;
  auto first_failure = context.nets.size();
  std::string failure;
#pragma omp parallel for schedule(static) num_threads(workers) if (!omp_in_parallel() && workers > 1)
  for (std::ptrdiff_t index = 0; index < std::ssize(built); ++index) {
    const auto id = built.at(static_cast<std::size_t>(index));
    std::string net_failure;
    std::exception_ptr net_exception;
    try {
      auto& net = context.nets.at(id);
      updateNetLoad(context, net);
      auto loads = std::span(reduction->loads).subspan(offsets[index], offsets[index + 1U] - offsets[index]);
      auto* compact = slots[index] == kInvalidFastStaPointIndex ? nullptr : &reduction->nets[slots[index]];
      auto* facts = compact == nullptr ? nullptr : &reduction->facts[slots[index]];
      auto& profiles = reduction->profiles[omp_get_thread_num()];
      if (reduceNet(context, net, net_failure, compact, loads, facts, &profiles)) {
        continue;
      }
    } catch (...) {
      net_exception = std::current_exception();
    }
#pragma omp critical(icts_rc_reduction_failure)
    {
      if (id < first_failure) {
        first_failure = id;
        failure = std::move(net_failure);
        exception = std::move(net_exception);
      }
    }
  }
  if (exception) {
    std::rethrow_exception(exception);
  }
  for (auto& profiles : reduction->profiles) {
    profiles.shrink_to_fit();
  }
  return first_failure == context.nets.size() || publishParasiticFailure(context, std::move(failure));
}

}  // namespace icts

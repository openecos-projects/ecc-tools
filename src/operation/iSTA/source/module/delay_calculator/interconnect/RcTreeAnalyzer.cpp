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
// WHETHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT,
// MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
//
// See the Mulan PSL v2 for more details.
// ***************************************************************************************
#include "RcTreeAnalyzer.hpp"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <map>
#include <string>
#include <utility>
#include <vector>

#include "Logger.hpp"

namespace ista {

bool RcTreeAnalyzer::hasDisabledDriver(const std::string& name, const std::string& source) const
{
  const auto found = _database.network().nets().find(name);
  if (found == _database.network().nets().end())
    return false;
  const auto& drivers = found->second.get_driver_pin_list();
  return drivers.size() > 1
         && std::any_of(drivers.begin(), drivers.end(), [&](const auto& pin) { return pin != source && _database.graph().simValues().isDriverDisabled(pin); });
}

double RcTreeAnalyzer::balancedDelay(ParasiticNet& net, const std::string& source, const std::string& sink, AnalysisType analysis, TransType edge)
{
  selectNet(net.get_net_name());
  auto [entry, inserted] = _balanced_models.try_emplace({net.get_net_name(), source});
  auto& model = entry->second;
  if (inserted) {
    const auto found = _database.network().nets().find(net.get_net_name());
    if (found == _database.network().nets().end())
      return 0.;
    const auto& loads = found->second.get_load_pin_list();
    const auto count = std::count_if(loads.begin(), loads.end(), [&](const auto& pin) { return pin != source; });
    if (count == 0)
      return 0.;
    const double wire_cap = net.node_count() == 0 || hasIncompleteNetwork(net, source) ? wireCapacitance(net) : net.totalCapacitance();
    model = {totalResistance(net) * 1e-3 / count, wire_cap / count};
  }
  return model.resistance_per_load * (_pin_capacitance.pinCapacitance(sink, analysis, edge) + model.wire_capacitance_per_load);
}

double RcTreeAnalyzer::wireCapacitance(ParasiticNet& net) const
{
  // Detailed networks use the actual CAP entries, including isolated nodes.
  if (net.resistors().empty() && net.get_lumped_capacitance() > 0.)
    return net.get_lumped_capacitance();
  return net.totalCapacitance();
}

bool RcTreeAnalyzer::hasIncompleteNetwork(ParasiticNet& net, const std::string& source)
{
  selectNet(net.get_net_name());
  auto [entry, inserted] = _incomplete_networks.try_emplace({net.get_net_name(), source}, false);
  if (!inserted)
    return entry->second;
  const auto logical = _database.network().nets().find(net.get_net_name());
  if (logical == _database.network().nets().end())
    return false;
  auto root = nodeName(net, source);
  const auto& tree = rootedTree(net, root);
  // Floating branches and isolated capacitors matter even if all loads are reachable.
  if (!net.resistors().empty() && tree.nodes.size() < net.node_count()) {
    STALOG.warn(Loc::current(), "Incomplete SPEF connectivity on ", net.get_net_name(),
                ": disconnected RC nodes; using total wire R/C and all netlist loads in a balanced tree");
    entry->second = true;
    return true;
  }
  for (const auto& pin : logical->second.get_pin_name_list()) {
    const auto node = nodeName(net, pin);
    if (node.empty() || tree.indices.at(net.pinNode(node)) == net.node_count()) {
      entry->second = true;
      STALOG.warn(Loc::current(), "Incomplete SPEF connectivity on ", net.get_net_name(), ": ", pin,
                  "; using total wire R/C and all netlist loads in a balanced tree");
      break;
    }
  }
  return entry->second;
}

double RcTreeAnalyzer::totalResistance(ParasiticNet& parasitic_net)
{
  double resistance = 0.0;
  for (const auto& edge : parasitic_net.resistors()) resistance += edge.resistance;
  return resistance;
}

double RcTreeAnalyzer::nodeCapacitance(ParasiticNet& parasitic_net, const std::string& pin_name)
{
  const auto name = nodeName(parasitic_net, pin_name);
  if (name.empty()) return parasitic_net.get_lumped_capacitance();
  return parasitic_net.nodeCapacitances().at(parasitic_net.pinNode(name));
}

double RcTreeAnalyzer::nodeLoad(ParasiticNet& net, RcNodeId node, AnalysisType analysis, TransType trans)
{
  const auto& caps = _trees.at(net.get_net_name())->capacitances;
  const auto pin = pinName(net, node);
  return caps.at(node) + (pin.empty() ? 0. : _pin_capacitance.pinCapacitance(pin, analysis, trans));
}

const RcTreeAnalyzer::RcTiming* RcTreeAnalyzer::timing(const std::string& net, AnalysisType analysis, TransType trans) const
{
  const auto n = _timing.find(net);
  if (n == _timing.end())
    return nullptr;
  const auto a = n->second.find(analysis);
  if (a == n->second.end())
    return nullptr;
  const auto t = a->second.find(trans);
  return t == a->second.end() || !t->second.tree ? nullptr : &t->second;
}

double RcTreeAnalyzer::load(const std::string& net, AnalysisType analysis, TransType trans, const std::string& node) const
{
  const auto* values = timing(net, analysis, trans);
  if (values) {
    const auto id = values->tree->net->pinNode(node);
    if (id < values->tree->indices.size() && values->tree->indices[id] < values->loads.size())
      return values->loads[values->tree->indices[id]];
  }
  return 0.;
}

std::optional<double> RcTreeAnalyzer::delay(const std::string& net, AnalysisType analysis, TransType trans, const std::string& node) const
{
  const auto* values = timing(net, analysis, trans);
  if (values) {
    const auto id = values->tree->net->pinNode(node);
    if (id < values->tree->indices.size() && values->tree->indices[id] < values->delays.size())
      return values->delays[values->tree->indices[id]];
  }
  return std::nullopt;
}

std::optional<double> RcTreeAnalyzer::impulse(const std::string& net, AnalysisType analysis, TransType trans, const std::string& node) const
{
  const auto* values = timing(net, analysis, trans);
  if (values) {
    const auto id = values->tree->net->pinNode(node);
    if (id < values->tree->indices.size() && values->tree->indices[id] < values->impulses.size())
      return values->impulses[values->tree->indices[id]];
  }
  return std::nullopt;
}

void RcTreeAnalyzer::analyze(ParasiticNet& net, const std::string& root, AnalysisType analysis, TransType trans)
{
  selectNet(net.get_net_name());
  auto& values = _timing[net.get_net_name()][analysis][trans];
  if (values.tree && values.tree->root == net.pinNode(root) && !root.empty())
    return;
  values = RcTiming{};
  auto& tree = rootedTree(net, root);
  const auto count = tree.nodes.size();
  if (count == 0) return;
  std::vector<double> capacitance;
  capacitance.reserve(count);
  for (auto& node : tree.nodes)
    capacitance.push_back(nodeLoad(net, node, analysis, trans));
  auto loads = capacitance;
  auto driver = pinName(root);
  if (_database.network().pins().contains(driver)) {
    loads[0] -= _pin_capacitance.pinCapacitance(driver, analysis, trans);
    loads[0] += _pin_capacitance.driverCapacitance(driver, analysis, trans);
  }
  for (std::size_t node = count; node-- > 0;)
    for (const auto child : tree.children[node])
      loads[node] += loads[child];

  std::vector<double> delays(count, 0.);
  for (std::size_t node = 1; node < count; ++node)
    delays[node] = delays[tree.parents[node]] + tree.resistances[node] * loads[node] * 1E-3;

  std::vector<double> load_delays(count, 0.);
  for (std::size_t node = count; node-- > 0;) {
    load_delays[node] = capacitance[node] * delays[node];
    for (const auto child : tree.children[node])
      load_delays[node] += load_delays[child];
  }
  std::vector<double> beta(count, 0.);
  std::vector<double> impulses(count, 0.);
  for (std::size_t node = 0; node < count; ++node) {
    if (node != 0)
      beta[node] = beta[tree.parents[node]] + tree.resistances[node] * load_delays[node] * 1E-3;
    impulses[node] = std::max(0., 2. * beta[node] - std::pow(delays[node], 2));
  }
  values.loads = std::move(loads);
  values.delays = std::move(delays);
  values.impulses = std::move(impulses);
  values.tree = _trees.at(net.get_net_name());
}

double RcTreeAnalyzer::totalLoad(ParasiticNet& parasitic_net, AnalysisType analysis_type, TransType trans_type)
{
  double total_load = 0.0;
  const auto caps = parasitic_net.nodeCapacitances();
  for (RcNodeId id = 0; id < parasitic_net.node_count(); ++id) {
    total_load += caps[id];
    const auto pin = pinName(parasitic_net, id);
    if (!pin.empty()) total_load += _pin_capacitance.pinCapacitance(pin, analysis_type, trans_type);
  }
  return total_load;
}

std::string RcTreeAnalyzer::nodeName(ParasiticNet& net, const std::string& pin)
{
  if (net.pinNode(pin) != kRcGround) return pin;
  auto canonical = pinName(pin);
  return net.pinNode(canonical) != kRcGround ? canonical : "";
}

std::string RcTreeAnalyzer::pinName(const std::string& node_name)
{
  Database& database = _database;
  if (database.network().pins().count(node_name) > 0) {
    return node_name;
  }

  std::string pin_name = node_name;
  // Only the instance/pin separator changes; hierarchy and escaped slashes
  // remain part of their names. Try each split against actual connectivity.
  for (size_t slash = pin_name.rfind('/'); slash != std::string::npos; slash = slash == 0 ? std::string::npos : pin_name.rfind('/', slash - 1)) {
    pin_name[slash] = ':';
    if (database.network().pins().contains(pin_name))
      return pin_name;
    pin_name[slash] = '/';
  }
  return node_name;
}

RcTreeAnalyzer::RcTree& RcTreeAnalyzer::rootedTree(ParasiticNet& net, const std::string& root)
{
  selectNet(net.get_net_name());
  auto& cached = _trees[net.get_net_name()];
  const auto root_id = net.pinNode(root);
  if (cached && cached->root == root_id && !cached->nodes.empty()) return *cached;
  auto owned = std::make_shared<RcTree>();
  auto& tree = *owned;
  tree.net = &net;
  tree.root = root_id;
  tree.capacitances = net.nodeCapacitances();
  tree.pins.resize(net.node_count());
  for (const auto& binding : net.pins()) if (!tree.pins[binding.node].value) tree.pins[binding.node] = binding.pin;
  tree.indices.assign(net.node_count(), net.node_count());
  if (root_id >= net.node_count()) { cached = std::move(owned); return tree; }
  // Temporary CSR preserves input resistor order for deterministic DFS/sums.
  std::vector<std::size_t> offsets(net.node_count() + 1, 0);
  for (const auto& edge : net.resistors()) { ++offsets.at(edge.u + 1); ++offsets.at(edge.v + 1); }
  for (std::size_t i = 1; i < offsets.size(); ++i) offsets[i] += offsets[i-1];
  auto cursor = offsets;
  std::vector<std::pair<RcNodeId, double>> adjacency(offsets.back());
  for (const auto& edge : net.resistors()) {
    adjacency[cursor[edge.u]++] = {edge.v, edge.resistance};
    adjacency[cursor[edge.v]++] = {edge.u, edge.resistance};
  }
  tree.nodes.push_back(root_id); tree.indices[root_id] = 0;
  tree.parents.push_back(-1); tree.resistances.push_back(0.); tree.children.emplace_back();
  std::vector<std::pair<std::size_t, std::size_t>> stack{{0, offsets[root_id]}};
  while (!stack.empty()) {
    auto& [index, edge_index] = stack.back();
    const auto node = tree.nodes[index];
    if (edge_index == offsets[node+1]) { stack.pop_back(); continue; }
    const auto [next, resistance] = adjacency[edge_index++];
    if (tree.indices[next] != net.node_count()) continue;
    const auto child = tree.nodes.size(); tree.indices[next] = child;
    tree.children[index].push_back(child); tree.nodes.push_back(next);
    tree.parents.push_back(static_cast<int32_t>(index)); tree.resistances.push_back(resistance);
    tree.children.emplace_back(); stack.emplace_back(child, offsets[next]);
  }
  cached = std::move(owned);
  return tree;
}

void RcTreeAnalyzer::buildTree(ParasiticNet& net, const std::string& root, AnalysisType analysis, TransType trans, std::vector<RcNodeId>& names,
                               std::vector<int32_t>& parents, std::vector<double>& resistances, std::vector<double>& capacitances)
{
  auto& tree = rootedTree(net, root);
  if (tree.nodes.empty()) return;
  names.insert(names.end(), tree.nodes.begin(), tree.nodes.end());
  parents.insert(parents.end(), tree.parents.begin(), tree.parents.end());
  for (const auto resistance : tree.resistances)
    resistances.push_back(resistance * 1E-3);
  // Arnoldi's source capacitance retains the receiver capacitance of an inout
  // driver; preserve its original root formula separately from subtree loads.
  capacitances.push_back(tree.capacitances.at(net.pinNode(root)) + _pin_capacitance.driverCapacitance(pinName(root), analysis, trans));
  for (std::size_t node = 1; node < tree.nodes.size(); ++node)
    capacitances.push_back(nodeLoad(net, tree.nodes[node], analysis, trans));
}

}  // namespace ista

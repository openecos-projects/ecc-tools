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
#pragma once
#include <algorithm>
#include <cstdint>
#include <limits>
#include <map>
#include <memory>
#include <stdexcept>
#include <optional>
#include <string>
#include <vector>
#include "common/StringTable.hpp"

namespace ista {
using RcNodeId = uint32_t;
inline constexpr RcNodeId kRcGround = UINT32_MAX;
inline constexpr RcNodeId kRcExternal = uint32_t{1} << 31;
struct ResistorEdge {
  RcNodeId u, v;
  double resistance;
  double get_resistance() const { return resistance; }
  void set_resistance(double value) { resistance = value; }
};
struct CapacitorBranch {
  RcNodeId u, v; // v: local NodeId, kRcGround, or kRcExternal | external index.
  double capacitance;
};
struct PinBinding {
  RcNodeId node;
  StringId pin; // Existing iSTA identity; never an internal wire-node name.
};
struct ExternalRcNode {
  StringId net;
  RcNodeId node; // NodeId in the other net; not a local electrical vertex.
};
static_assert(sizeof(ResistorEdge) == 16 && sizeof(CapacitorBranch) == 16);
static_assert(sizeof(PinBinding) == 8 && sizeof(ExternalRcNode) == 8);

// Format-independent extracted circuit. Only the import builder knows wire
// node names. Derived capacitance vectors, CSR, trees and reduced models are
// calculation workspace, never members of this persistent record.
class ParasiticNet {
 public:
  void setNameStorage(std::shared_ptr<StringTable> strings) { _strings = std::move(strings); }
  const std::string& get_net_name() const { static const std::string empty; return _strings ? _strings->get(_net) : empty; }
  void set_net_name(const std::string& name) { if (!_strings) _strings = std::make_shared<StringTable>(); _net = _strings->intern(name); }
  RcNodeId addNode() {
    if (_nodes >= kRcExternal) throw std::length_error("RC local node ID space exhausted");
    return _nodes++;
  }
  RcNodeId node_count() const { return _nodes; }
  void bindPin(RcNodeId node, const std::string& pin) {
    if (node >= _nodes) throw std::out_of_range("RC pin binding node");
    if (!_strings) _strings = std::make_shared<StringTable>();
    const auto id = _strings->intern(pin);
    const auto found = std::lower_bound(_pins.begin(), _pins.end(), id, [](const auto& entry, StringId value) { return entry.pin.value < value.value; });
    if (found != _pins.end() && found->pin == id) { found->node = node; return; }
    _pins.insert(found, {node, id});
  }
  RcNodeId pinNode(const std::string& pin) const {
    for (const auto& entry : _pins) if (_strings->get(entry.pin) == pin) return entry.node;
    if (!_strings) return kRcGround;
    const auto id = _strings->find(pin);
    return id ? pinNode(*id) : kRcGround;
  }
  RcNodeId pinNode(StringId pin) const {
    const auto found = std::lower_bound(_pins.begin(),_pins.end(),pin,[](const auto& entry,StringId value){return entry.pin.value<value.value;});
    return found!=_pins.end() && found->pin==pin ? found->node : kRcGround;
  }
  const std::string& pinName(RcNodeId node) const {
    for (const auto& entry : _pins) if (entry.node == node) return _strings->get(entry.pin);
    static const std::string empty;
    return empty;
  }
  std::vector<ResistorEdge>& resistors() { return _resistors; }
  const std::vector<ResistorEdge>& resistors() const { return _resistors; }
  std::vector<CapacitorBranch>& capacitors() { return _capacitors; }
  const std::vector<CapacitorBranch>& capacitors() const { return _capacitors; }
  const std::string& identityName(StringId id) const { return _strings->get(id); }
  const std::vector<PinBinding>& pins() const { return _pins; }
  std::vector<ExternalRcNode>& externalNodes() { return _external; }
  const std::vector<ExternalRcNode>& externalNodes() const { return _external; }
  StringId internNet(const std::string& name) { return _strings->intern(name); }
  const std::string& netName(StringId name) const { return _strings->get(name); }
  std::vector<double> nodeCapacitances() const {
    std::vector<double> caps(_nodes, 0.);
    for (const auto& branch : _capacitors) {
      caps.at(branch.u) += branch.capacitance;
      if (branch.v < _nodes) caps[branch.v] += branch.capacitance;
    }
    for (double& value : caps) value = std::max(0., value);
    return caps;
  }
  double totalCapacitance() const {
    double total = 0.;
    for (double value : nodeCapacitances()) total += value;
    return total;
  }
  double get_lumped_capacitance() const { return _lumped; }
  void set_lumped_capacitance(double value) { _lumped = value; }
  void compact() {
    std::sort(_pins.begin(),_pins.end(),[](const auto& a,const auto& b){return a.pin.value<b.pin.value;});
    _resistors.shrink_to_fit(); _capacitors.shrink_to_fit();
    _pins.shrink_to_fit(); _external.shrink_to_fit();
  }
  // Editing helper for programmatically generated RC circuits; no name index.
  void setGroundCapacitance(RcNodeId node, double value) {
    for (auto& branch : _capacitors) if (branch.u == node && branch.v == kRcGround) { branch.capacitance = value; return; }
    _capacitors.push_back({node, kRcGround, value});
  }
  void removeIsolatedNode(RcNodeId node) {
    for (const auto& edge : _resistors) if (edge.u == node || edge.v == node) throw std::logic_error("remove connected RC node");
    std::erase_if(_capacitors, [&](const auto& edge) { return edge.u == node || edge.v == node; });
    std::erase_if(_pins, [&](const auto& binding) { return binding.node == node; });
    for (auto& edge : _resistors) { if (edge.u > node) --edge.u; if (edge.v > node) --edge.v; }
    for (auto& edge : _capacitors) { if (edge.u > node) --edge.u; if (edge.v < kRcExternal && edge.v > node) --edge.v; }
    for (auto& binding : _pins) if (binding.node > node) --binding.node;
    --_nodes;
  }
 private:
  // Shared table contains only net/pin names, including across independent copies.
  std::shared_ptr<StringTable> _strings;
  StringId _net;
  RcNodeId _nodes = 0;
  std::vector<ResistorEdge> _resistors;
  std::vector<CapacitorBranch> _capacitors;
  std::vector<PinBinding> _pins;
  std::vector<ExternalRcNode> _external;
  double _lumped = 0.;
};

class Parasitics {
 public:
  std::map<std::string, ParasiticNet>& nets() { return _nets; }
  const std::map<std::string, ParasiticNet>& nets() const { return _nets; }
  std::string& get_spef_file_path() { return _path; }
  std::string& get_capacitive_unit() { return _cap_unit; }
  std::string& get_resistance_unit() { return _res_unit; }
  void set_spef_file_path(const std::string& path) { _path = path; }
  void set_capacitive_unit(const std::string& unit) { _cap_unit = unit; }
  void set_resistance_unit(const std::string& unit) { _res_unit = unit; }
 private:
  std::string _path, _cap_unit, _res_unit;
  std::map<std::string, ParasiticNet> _nets;
};
} // namespace ista

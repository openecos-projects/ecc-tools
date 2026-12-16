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
#pragma once
#include "common/TimingValues.hpp"

#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "Database.hpp"
#include "PinCapacitanceCalculator.hpp"

namespace ista {
// Owns rooted RC loads, Elmore delays and impulse moments. Re-rooting invalidates root-dependent values.
class RcTreeAnalyzer
{
 public:
  RcTreeAnalyzer(Database& database, PinCapacitanceCalculator& pin_capacitance) : _database(database), _pin_capacitance(pin_capacitance) {}
  RcTreeAnalyzer(const RcTreeAnalyzer&) = delete;
  RcTreeAnalyzer& operator=(const RcTreeAnalyzer&) = delete;
  void clear()
  {

    _trees.clear();
    _timing.clear();
    _incomplete_networks.clear();
    _balanced_models.clear();
  }
  double load(const std::string& net, AnalysisType analysis, TransType trans, const std::string& node) const;
  std::optional<double> delay(const std::string& net, AnalysisType analysis, TransType trans, const std::string& node) const;
  std::optional<double> impulse(const std::string& net, AnalysisType analysis, TransType trans, const std::string& node) const;
  bool hasDisabledDriver(const std::string& net, const std::string& source) const;
  bool hasIncompleteNetwork(ParasiticNet& net, const std::string& source);
  double wireCapacitance(ParasiticNet& net) const;
  double balancedDelay(ParasiticNet& net, const std::string& source, const std::string& sink, AnalysisType analysis, TransType edge);
  double totalResistance(ParasiticNet& parasitic_net);
  double nodeCapacitance(ParasiticNet& parasitic_net, const std::string& pin_name);
  void analyze(ParasiticNet& parasitic_net, const std::string& source_node_name, AnalysisType analysis_type, TransType trans_type);
  double totalLoad(ParasiticNet& parasitic_net, AnalysisType analysis_type, TransType trans_type);
  std::string nodeName(ParasiticNet& parasitic_net, const std::string& pin_name);
  std::string pinName(const std::string& node_name);
  std::string pinName(const ParasiticNet& net, RcNodeId node) const {
    const auto found = _trees.find(net.get_net_name());
    if (found != _trees.end() && found->second && node < found->second->pins.size()) {
      const auto id = found->second->pins[node];
      return id.value ? net.identityName(id) : "";
    }
    return net.pinName(node);
  }
  void buildTree(ParasiticNet& parasitic_net, const std::string& source_node_name, AnalysisType analysis_type, TransType trans_type,
                 std::vector<RcNodeId>& node_name_list, std::vector<int32_t>& parent_idx_list, std::vector<double>& resistance_list,
                 std::vector<double>& capacitance_list);

 private:
  double nodeLoad(ParasiticNet& parasitic_net, RcNodeId node, AnalysisType analysis_type, TransType trans_type);
  // Node order and ordered children preserve the resistor-list DFS and the
  // floating-point summation order. Topology is independent of slew and corner.
  struct RcTree
  {
    const ParasiticNet* net = nullptr;
    RcNodeId root = kRcGround;
    std::vector<RcNodeId> nodes;
    std::vector<int32_t> parents;
    std::vector<double> resistances;
    std::vector<std::vector<std::size_t>> children;
    std::vector<std::size_t> indices;
    std::vector<double> capacitances;
    std::vector<StringId> pins;

  };
  struct RcTiming
  {
    // Different lanes may retain different roots. Keep their exact node order
    // alive when another lane re-roots the current tree.
    std::shared_ptr<const RcTree> tree;
    std::vector<double> loads;
    std::vector<double> delays;
    std::vector<double> impulses;
  };
  RcTree& rootedTree(ParasiticNet& net, const std::string& root);
  const RcTiming* timing(const std::string& net, AnalysisType analysis, TransType trans) const;
  void selectNet(const std::string& name) {
    if (_active_net != name) { clear(); _active_net = name; }
  }
  std::string _active_net;
  Database& _database;
  PinCapacitanceCalculator& _pin_capacitance;
  std::map<std::string, std::shared_ptr<RcTree>> _trees;
  std::map<std::pair<std::string, std::string>, bool> _incomplete_networks;
  struct BalancedModel
  {
    double resistance_per_load = 0.;
    double wire_capacitance_per_load = 0.;
  };
  std::map<std::pair<std::string, std::string>, BalancedModel> _balanced_models;
  std::map<std::string, SparseEnumTable<RcTiming, AnalysisType, TransType>> _timing;
};
}  // namespace ista

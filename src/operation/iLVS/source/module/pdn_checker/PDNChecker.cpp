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
// MERCHANTABILITY OR FITNESS FOR A PARTICULAR PURPOSE.
//
// See the Mulan PSL v2 for more details.
// ***************************************************************************************
#include "PDNChecker.hpp"

#include <algorithm>
#include <set>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "Die.hpp"
#include "LVSHeader.hpp"
#include "Logger.hpp"
#include "PhysicalGraph.hpp"
#include "Summary.hpp"
#include "Utility.hpp"

namespace ilvs {

struct PDNChecker::SupplyPoint
{
  // Component within the supply net, independent of global shorts.
  int32_t component_id = -1;
  int32_t net_id = -1;
  ConnectType connect_type = ConnectType::kNone;
};

struct PDNChecker::PCModel
{
  std::vector<SupplyPoint> supply_point_list;
  std::vector<Violation> violation_list;
};

// public

void PDNChecker::initInst()
{
  if (_pc_instance == nullptr) {
    _pc_instance = new PDNChecker();
  }
}

PDNChecker& PDNChecker::getInst()
{
  if (_pc_instance == nullptr) {
    LVSLOG.error(Loc::current(), "The instance not initialized!");
  }
  return *_pc_instance;
}

void PDNChecker::destroyInst()
{
  if (_pc_instance != nullptr) {
    delete _pc_instance;
    _pc_instance = nullptr;
  }
}

// function

void PDNChecker::check()
{
  Monitor monitor;
  LVSLOG.info(Loc::current(), "Starting...");

  PCModel pc_model = initPCModel();
  buildSupplyPoint(pc_model);
  checkSupplyConnectivity(pc_model, ConnectType::kPower);
  checkSupplyConnectivity(pc_model, ConnectType::kGround);
  updateSummary(pc_model);

  LVSLOG.info(Loc::current(), "Completed", monitor.getStatsInfo());
}

PDNChecker::PCModel PDNChecker::initPCModel()
{
  PCModel pc_model;
  return pc_model;
}

void PDNChecker::buildSupplyPoint(PCModel& pc_model)
{
  std::vector<SupplyPoint>& supply_point_list = pc_model.supply_point_list;
  supply_point_list = getSupplyPointList();
}

std::vector<PDNChecker::SupplyPoint> PDNChecker::getSupplyPointList()
{
  std::vector<SupplyPoint> supply_point_list;
  const DefData& def_data = LVSDM.getDatabase().get_def_data();
  const Die& die = def_data.get_die();
  if (die.get_real_ll_x() >= die.get_real_ur_x() || die.get_real_ll_y() >= die.get_real_ur_y()) {
    return supply_point_list;
  }
  int32_t center_x = static_cast<int32_t>((static_cast<int64_t>(die.get_real_ll_x()) + die.get_real_ur_x()) / 2);
  int32_t center_y = static_cast<int32_t>((static_cast<int64_t>(die.get_real_ll_y()) + die.get_real_ur_y()) / 2);
  const PhysicalGraph& physical_graph = def_data.get_physical_graph();
  for (ConnectType connect_type : {ConnectType::kPower, ConnectType::kGround}) {
    const auto& net_names = connect_type == ConnectType::kPower ? physical_graph.get_power_net_name_set() : physical_graph.get_ground_net_name_set();
    for (const auto& net_name : net_names) {
      const int32_t net_id = physical_graph.getNetId(net_name);
      const auto* routing_graph = physical_graph.getNetRoutingGraph(net_id);
      const auto* component_ids = physical_graph.getPGNetRoutingShapeComponentIdList(net_id);
      if (routing_graph == nullptr || component_ids == nullptr) {
        continue;
      }
      const int32_t component_id = getCenterSupplyComponent(*routing_graph, *component_ids, center_x, center_y);
      if (component_id >= 0) {
        supply_point_list.push_back({component_id, net_id, connect_type});
      }
    }
  }
  return supply_point_list;
}

int32_t PDNChecker::getCenterSupplyComponent(const NetRoutingGraph& routing_graph, const std::vector<int32_t>& component_ids, int32_t center_x,
                                             int32_t center_y)
{
  const auto& routing_shapes = routing_graph.get_routing_shape_list();
  const auto& via_pairs = routing_graph.get_via_shape_idx_pair_list();
  std::set<int32_t> layer_orders;
  for (const auto& [first, second] : via_pairs) {
    if (isValidRoutingShapeIdx(first, routing_shapes) && isValidRoutingShapeIdx(second, routing_shapes)) {
      layer_orders.insert(routing_shapes[first].get_layer_order());
      layer_orders.insert(routing_shapes[second].get_layer_order());
    }
  }
  if (layer_orders.size() < 2) {
    return -1;
  }
  const int32_t top_layer = *layer_orders.rbegin();
  const int32_t second_layer = *std::next(layer_orders.rbegin());
  int32_t best_idx = -1;
  int64_t best_distance = 0;
  for (const auto& via_pair : via_pairs) {
    const int32_t idx = getTopRoutingShapeIdx(routing_graph, via_pair, top_layer, second_layer);
    if (idx < 0 || idx >= static_cast<int32_t>(component_ids.size()) || component_ids[idx] < 0) {
      continue;
    }
    const int64_t distance = getShapeCenterDistance(routing_shapes[idx].get_shape(), center_x, center_y);
    if (best_idx < 0 || std::pair{distance, idx} < std::pair{best_distance, best_idx}) {
      best_idx = idx;
      best_distance = distance;
    }
  }
  return best_idx < 0 ? -1 : component_ids[best_idx];
}

int32_t PDNChecker::getTopRoutingShapeIdx(const NetRoutingGraph& routing_graph, const std::pair<int32_t, int32_t>& via_shape_idx_pair,
                                          const int32_t top_layer_order, const int32_t second_top_layer_order)
{
  const std::vector<RoutingShape>& routing_shape_list = routing_graph.get_routing_shape_list();
  int32_t first_routing_shape_idx = via_shape_idx_pair.first;
  int32_t second_routing_shape_idx = via_shape_idx_pair.second;
  if (!isValidRoutingShapeIdx(first_routing_shape_idx, routing_shape_list) || !isValidRoutingShapeIdx(second_routing_shape_idx, routing_shape_list)) {
    return -1;
  }

  const RoutingShape& first_routing_shape = routing_shape_list[first_routing_shape_idx];
  const RoutingShape& second_routing_shape = routing_shape_list[second_routing_shape_idx];
  if (first_routing_shape.get_layer_order() == top_layer_order && second_routing_shape.get_layer_order() == second_top_layer_order) {
    return first_routing_shape_idx;
  }
  if (second_routing_shape.get_layer_order() == top_layer_order && first_routing_shape.get_layer_order() == second_top_layer_order) {
    return second_routing_shape_idx;
  }
  return -1;
}

bool PDNChecker::isValidRoutingShapeIdx(const int32_t routing_shape_idx, const std::vector<RoutingShape>& routing_shape_list)
{
  return routing_shape_idx >= 0 && routing_shape_idx < static_cast<int32_t>(routing_shape_list.size());
}

int64_t PDNChecker::getShapeCenterDistance(const Shape& shape, const int32_t point_x, const int32_t point_y)
{
  int64_t shape_center_x = (static_cast<int64_t>(shape.get_ll_x()) + shape.get_ur_x()) / 2;
  int64_t shape_center_y = (static_cast<int64_t>(shape.get_ll_y()) + shape.get_ur_y()) / 2;
  int64_t delta_x = shape_center_x - point_x;
  int64_t delta_y = shape_center_y - point_y;
  return delta_x * delta_x + delta_y * delta_y;
}

void PDNChecker::checkSupplyConnectivity(PCModel& pc_model, const ConnectType connect_type)
{
  std::vector<SupplyPoint>& supply_point_list = pc_model.supply_point_list;
  std::vector<Violation>& violation_list = pc_model.violation_list;
  PhysicalGraph& physical_graph = LVSDM.getDatabase().get_def_data().get_physical_graph();
  std::unordered_map<std::string, std::string>& instance_pin_net_map
      = connect_type == ConnectType::kPower ? physical_graph.get_power_instance_pin_net_map() : physical_graph.get_ground_instance_pin_net_map();
  if (instance_pin_net_map.empty()) {
    return;
  }

  std::unordered_map<int32_t, std::set<int32_t>> net_supply_component_map;
  for (const SupplyPoint& supply_point : supply_point_list) {
    if (supply_point.connect_type == connect_type && supply_point.net_id >= 0 && supply_point.component_id >= 0) {
      net_supply_component_map[supply_point.net_id].insert(supply_point.component_id);
    }
  }

  std::unordered_map<std::string, std::vector<std::string>> net_terminal_map;
  net_terminal_map.reserve(instance_pin_net_map.size());
  for (const auto& [terminal_name, net_name] : instance_pin_net_map) {
    net_terminal_map[net_name].push_back(terminal_name);
  }
  std::unordered_set<std::string> waived_io_nets;
  const std::map<std::string, int32_t>& terminal_component_map = physical_graph.get_pg_terminal_component_map();
  const auto& io_supply_terminals = physical_graph.get_io_supply_terminal_set();
  for (const auto& [net_name, terminal_name_list] : net_terminal_map) {
    // Independent IO rails need a complete ring, not a connection to the core
    // supply reference. Classify every terminal from LEF, never from its name.
    if (net_supply_component_map.empty() || net_supply_component_map.contains(physical_graph.getNetId(net_name))
        || !std::all_of(terminal_name_list.begin(), terminal_name_list.end(),
                        [&](const std::string& terminal) { return io_supply_terminals.contains(terminal); })) {
      continue;
    }
    std::set<int32_t> component_id_set;
    bool complete = true;
    for (const std::string& terminal_name : terminal_name_list) {
      auto component_iter = terminal_component_map.find(terminal_name);
      if (component_iter == terminal_component_map.end() || component_iter->second < 0) {
        complete = false;
        break;
      }
      component_id_set.insert(component_iter->second);
    }
    if (complete && component_id_set.size() == 1) {
      waived_io_nets.insert(net_name);
    }
  }

  std::map<std::pair<std::string, int32_t>, std::vector<std::string>> disconnected_terminal_map;
  for (auto& [terminal_name, net_name] : instance_pin_net_map) {
    if (waived_io_nets.find(net_name) != waived_io_nets.end()) {
      continue;
    }
    auto component_iter = terminal_component_map.find(terminal_name);
    int32_t component_id = -1;
    if (component_iter != terminal_component_map.end()) {
      component_id = component_iter->second;
    }
    auto supply_iter = net_supply_component_map.find(physical_graph.getNetId(net_name));
    if (component_id >= 0 && supply_iter != net_supply_component_map.end() && LVSUTIL.exist(supply_iter->second, component_id)) {
      continue;
    }
    disconnected_terminal_map[{net_name, component_id}].push_back(terminal_name);
  }

  for (auto& [key, terminal_name_list] : disconnected_terminal_map) {
    std::sort(terminal_name_list.begin(), terminal_name_list.end());
    Violation violation;
    violation.set_violation_type(connect_type == ConnectType::kPower ? ViolationType::kPowerOpenVDD : ViolationType::kPowerOpenVSS);
    violation.set_net_name(key.first);
    violation.set_terminal_name_list(terminal_name_list);
    for (const std::string& terminal_name : terminal_name_list) {
      auto global_iter = physical_graph.get_terminal_component_map().find(terminal_name);
      if (global_iter != physical_graph.get_terminal_component_map().end() && global_iter->second >= 0) {
        violation.get_component_id_list().push_back(global_iter->second);
      }
    }
    violation.set_component_id_list(LVSUTIL.getSortedUniqueList(violation.get_component_id_list()));
    violation_list.push_back(std::move(violation));
  }
}

void PDNChecker::updateSummary(PCModel& pc_model)
{
  PCSummary& pc_summary = LVSDM.getDatabase().get_summary().pc_summary;
  pc_summary.reset();

  std::vector<Violation>& violation_list = pc_model.violation_list;
  for (Violation& violation : violation_list) {
    if (violation.get_violation_type() == ViolationType::kPowerOpenVDD) {
      pc_summary.open_vdd_num += violation.get_terminal_name_list().size();
    } else if (violation.get_violation_type() == ViolationType::kPowerOpenVSS) {
      pc_summary.open_vss_num += violation.get_terminal_name_list().size();
    }
  }
  pc_summary.violation_list = std::move(violation_list);
}

// private

PDNChecker* PDNChecker::_pc_instance = nullptr;

}  // namespace ilvs

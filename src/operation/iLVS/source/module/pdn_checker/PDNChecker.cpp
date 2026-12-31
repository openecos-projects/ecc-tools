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

namespace {

// The primary ID keeps the single-port path and directly supplied component
// maps inexpensive. Only multi-port terminals need the per-shape index.
template <class Visit>
void visitPGComponents(const PhysicalGraph& graph, int32_t net_id, const std::string& terminal, const Visit& visit)
{
  const auto* routing = graph.getNetRoutingGraph(net_id);
  const auto* ports = routing ? routing->findTerminalPorts(terminal) : nullptr;
  if (!ports) {
    const auto& ids = graph.get_pg_terminal_component_map();
    auto it = ids.find(terminal);
    visit(it == ids.end() ? -1 : it->second);
    return;
  }
  const auto* ids = graph.getPGNetRoutingShapeComponentIdList(net_id);
  std::set<int32_t> components;
  for (const auto& group : ports->groups) {
    const int32_t idx = ids ? NetRoutingGraph::getFirstValidShapeIdx(group, ids->size()) : -1;
    components.insert(idx < 0 ? -1 : (*ids)[idx]);
  }
  if (ports->must_join_all_ports && components.size() != 1) {
    visit(-1);
    return;
  }
  for (int32_t component : components) {
    visit(component);
  }
}

}  // namespace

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
  int32_t center_x = static_cast<int32_t>((static_cast<int64_t>(die.get_real_ll_x()) + die.get_real_ur_x()) / 2);
  int32_t center_y = static_cast<int32_t>((static_cast<int64_t>(die.get_real_ll_y()) + die.get_real_ur_y()) / 2);
  const PhysicalGraph& physical_graph = def_data.get_physical_graph();
  for (ConnectType connect_type : {ConnectType::kPower, ConnectType::kGround}) {
    const auto& net_names = connect_type == ConnectType::kPower ? physical_graph.get_power_net_name_set() : physical_graph.get_ground_net_name_set();
    const auto& pins = connect_type == ConnectType::kPower ? physical_graph.get_power_instance_pin_net_map() : physical_graph.get_ground_instance_pin_net_map();
    std::unordered_map<int32_t, std::unordered_map<int32_t, int64_t>> counts;
    for (const auto& [terminal, name] : pins) {
      const int32_t id = physical_graph.getNetId(name);
      visitPGComponents(physical_graph, id, terminal, [&](int32_t component) {
        if (component >= 0) {
          ++counts[id][component];
        }
      });
    }
    for (const auto& net_name : net_names) {
      const int32_t net_id = physical_graph.getNetId(net_name);
      const auto* routing_graph = physical_graph.getNetRoutingGraph(net_id);
      const auto* component_ids = physical_graph.getPGNetRoutingShapeComponentIdList(net_id);
      if (routing_graph == nullptr || component_ids == nullptr) {
        continue;
      }
      auto& terms = counts[net_id];
      std::set<int32_t> explicit_sources;
      for (const auto& [terminal, indices] : routing_graph->get_terminal_shape_idx_map()) {
        if (Utility::isIOName(terminal)) {
          for (int32_t idx : indices) {
            if (idx >= 0 && static_cast<size_t>(idx) < component_ids->size() && (*component_ids)[idx] >= 0) {
              explicit_sources.insert((*component_ids)[idx]);
            }
          }
        }
      }

      int32_t component_id = -1;
      if (explicit_sources.size() == 1) {
        component_id = *explicit_sources.begin();
      } else if (explicit_sources.empty()) {
        component_id = getCenterSupplyComponent(*routing_graph, *component_ids, center_x, center_y);
      }
      if (component_id >= 0 && explicit_sources.empty()) {
        // A tall internal via must not displace a heavily populated mesh.
        const auto via_count = terms[component_id];
        for (const auto& [id, count] : terms) {
          if (count >= 8 && count > 4 * via_count && std::pair{count, -id} > std::pair{terms.at(component_id), -component_id}) {
            component_id = id;
          }
        }
      } else if (component_id < 0) {
        const auto& shapes = routing_graph->get_routing_shape_list();
        // Abutting pin metal alone does not constitute a supply strap.
        // Complete pin-only IO rings are checked separately.
        if (explicit_sources.empty() && shapes.size() <= static_cast<size_t>(routing_graph->get_terminal_routing_shape_num())) {
          continue;
        }
        component_id = selectStrapComponent(shapes, *component_ids, explicit_sources, terms, center_x, center_y);
      }
      if (component_id >= 0) {
        supply_point_list.push_back({component_id, net_id, connect_type});
      }
    }
  }
  return supply_point_list;
}

int32_t PDNChecker::selectStrapComponent(const std::vector<RoutingShape>& shapes, const std::vector<int32_t>& ids, const std::set<int32_t>& sources,
                                         const std::unordered_map<int32_t, int64_t>& terms, int32_t center_x, int32_t center_y)
{
  struct Candidate
  {
    long double top_area = 0;
    int64_t distance = INT64_MAX;
  };
  const size_t size = std::min(shapes.size(), ids.size());
  auto eligible = [&](size_t idx) { return ids[idx] >= 0 && (sources.empty() || sources.contains(ids[idx])); };
  int32_t top_order = INT32_MIN;
  for (size_t idx = 0; idx < size; ++idx) {
    if (eligible(idx)) {
      top_order = std::max(top_order, shapes[idx].get_layer_order());
    }
  }
  std::unordered_map<int32_t, Candidate> candidates;
  for (size_t idx = 0; idx < size; ++idx) {
    if (!eligible(idx)) {
      continue;
    }
    auto& candidate = candidates[ids[idx]];
    const auto& rect = shapes[idx].get_shape();
    if (shapes[idx].get_layer_order() == top_order) {
      candidate.top_area += (static_cast<long double>(rect.get_ur_x()) - rect.get_ll_x()) * (static_cast<long double>(rect.get_ur_y()) - rect.get_ll_y());
    }
    candidate.distance = std::min(candidate.distance, getShapeCenterDistance(rect, center_x, center_y));
  }
  int32_t best = -1;
  auto score = [&](int32_t id) {
    const auto& candidate = candidates.at(id);
    const auto it = terms.find(id);
    return std::tuple{it == terms.end() ? 0 : it->second, candidate.top_area, -candidate.distance, -id};
  };
  for (const auto& [id, candidate] : candidates) {
    if (best < 0 || score(id) > score(best)) {
      best = id;
    }
  }
  return best;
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

  std::unordered_map<int32_t, std::set<int32_t>> net_supply_component_map;
  for (const SupplyPoint& supply_point : supply_point_list) {
    if (supply_point.connect_type == connect_type && supply_point.net_id >= 0 && supply_point.component_id >= 0) {
      net_supply_component_map[supply_point.net_id].insert(supply_point.component_id);
    }
  }

  // A pin-only IO rail is complete when all terminals can use one
  // common component, even when no other rail has a supply reference.
  struct Ring
  {
    size_t terminal_count = 0;
    bool io_only = true;
    std::unordered_map<int32_t, size_t> reachable;
  };
  std::unordered_map<std::string, Ring> rings;
  for (const auto& [terminal, name] : instance_pin_net_map) {
    const int32_t id = physical_graph.getNetId(name);
    if (net_supply_component_map.contains(id)) {
      continue;
    }
    auto& ring = rings[name];
    ++ring.terminal_count;
    ring.io_only &= physical_graph.get_io_supply_terminal_set().contains(terminal);
    if (ring.io_only) {
      visitPGComponents(physical_graph, id, terminal, [&](int32_t component) {
        if (component >= 0) {
          ++ring.reachable[component];
        }
      });
    }
  }
  std::unordered_set<std::string> waived_io_nets;
  for (const auto& [name, ring] : rings) {
    if (ring.io_only && std::any_of(ring.reachable.begin(), ring.reachable.end(), [&](const auto& entry) { return entry.second == ring.terminal_count; })) {
      waived_io_nets.insert(name);
    }
  }

  std::map<std::pair<std::string, int32_t>, std::vector<std::string>> disconnected_terminal_map;
  auto check_terminal = [&](const std::string& terminal_name, const std::string& net_name) {
    if (waived_io_nets.contains(net_name)) {
      return;
    }
    const int32_t id = physical_graph.getNetId(net_name);
    auto supply = net_supply_component_map.find(id);
    int32_t component_id = -1;
    bool connected = false;
    visitPGComponents(physical_graph, id, terminal_name, [&](int32_t component) {
      if (component_id < 0) {
        component_id = component;
      }
      connected |= supply != net_supply_component_map.end() && supply->second.contains(component);
    });
    if (!connected) {
      disconnected_terminal_map[{net_name, component_id}].push_back(terminal_name);
    }
  };
  for (const auto& [terminal, name] : instance_pin_net_map) {
    check_terminal(terminal, name);
  }
  // Supply ports are sources, outside the instance-pin totals. A split
  // multi-port source still needs an open diagnostic for its unjoined ports.
  const auto& nets = connect_type == ConnectType::kPower ? physical_graph.get_power_net_name_set() : physical_graph.get_ground_net_name_set();
  for (const auto& name : nets) {
    if (const auto* routing = physical_graph.getNetRoutingGraph(name)) {
      for (const auto& [terminal, ports] : routing->get_terminal_ports()) {
        if (ports.must_join_all_ports && Utility::isIOName(terminal) && !instance_pin_net_map.contains(terminal)) {
          check_terminal(terminal, name);
        }
      }
    }
  }

  for (auto& [key, terminal_name_list] : disconnected_terminal_map) {
    std::sort(terminal_name_list.begin(), terminal_name_list.end());
    Violation violation;
    violation.set_violation_type(connect_type == ConnectType::kPower ? ViolationType::kPowerOpenVDD : ViolationType::kPowerOpenVSS);
    violation.set_net_name(key.first);
    int32_t net_id = physical_graph.getNetId(key.first);
    const auto* routing = physical_graph.getNetRoutingGraph(net_id);
    const auto* local = physical_graph.getPGNetRoutingShapeComponentIdList(net_id);
    const auto* global = physical_graph.getNetRoutingShapeComponentIdList(net_id);
    const auto supply = net_supply_component_map.find(net_id);
    for (const std::string& terminal_name : terminal_name_list) {
      const auto* ports = routing ? routing->findTerminalPorts(terminal_name) : nullptr;
      if (ports && local && global) {
        for (const auto& group : ports->groups) {
          const auto idx = NetRoutingGraph::getFirstValidShapeIdx(group, std::min(local->size(), global->size()));
          if (idx >= 0 && (*global)[idx] >= 0 && (supply == net_supply_component_map.end() || !supply->second.contains((*local)[idx]))) {
            violation.get_component_id_list().push_back((*global)[idx]);
          }
        }
        continue;
      }
      int32_t component_id = physical_graph.findTerminalComponentId(net_id, terminal_name);
      if (component_id >= 0) {
        violation.get_component_id_list().push_back(component_id);
      }
    }
    violation.set_terminal_name_list(std::move(terminal_name_list));
    violation.set_component_id_list(LVSUTIL.getSortedUniqueList(std::move(violation.get_component_id_list())));
    violation_list.push_back(std::move(violation));
  }
}

void PDNChecker::updateSummary(PCModel& pc_model)
{
  auto& database = LVSDM.getDatabase();
  const auto& graph = database.get_def_data().get_physical_graph();
  PCSummary& pc_summary = database.get_summary().pc_summary;
  pc_summary.reset();

  // Retain source diagnostics, but count only the instance pins used by the report.
  for (const auto& violation : pc_model.violation_list) {
    const bool power = violation.get_violation_type() == ViolationType::kPowerOpenVDD;
    const auto& pins = power ? graph.get_power_instance_pin_net_map() : graph.get_ground_instance_pin_net_map();
    const auto& terminals = violation.get_terminal_name_list();
    auto& count = power ? pc_summary.open_vdd_num : pc_summary.open_vss_num;
    count += std::count_if(terminals.begin(), terminals.end(), [&](const std::string& name) { return pins.contains(name); });
  }
  pc_summary.violation_list = std::move(pc_model.violation_list);
}

// private

PDNChecker* PDNChecker::_pc_instance = nullptr;

}  // namespace ilvs

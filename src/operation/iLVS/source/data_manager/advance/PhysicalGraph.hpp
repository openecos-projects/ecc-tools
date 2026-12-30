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
#pragma once

#include "LVSHeader.hpp"
#include "NetRoutingGraph.hpp"
#include "Shape.hpp"

namespace ilvs {

struct PhysicalShapeRef
{
  int32_t net_id = -1;
  int32_t routing_shape_idx = -1;
};

struct ObstacleShape
{
  Shape shape;
  int32_t obs_instance_id = -1;
};

struct ShortMarker
{
  int32_t first_net_id = -1;
  int32_t second_net_id = -1;
  int32_t obs_instance_id = -1;
  Shape bounds;

  bool is_obstacle_short() const { return obs_instance_id >= 0; }
};

class PhysicalGraph
{
 public:
  PhysicalGraph() = default;
  // getter
  std::unordered_map<std::string, int32_t>& get_terminal_component_map()
  {
    materializeTerminalComponentMap();
    return _terminal_component_map;
  }
  std::unordered_map<std::string, int32_t>& get_pg_terminal_component_map() { return _pg_terminal_component_map; }
  std::vector<NetRoutingGraph>& get_net_routing_graph_list() { return _net_routing_graph_list; }
  std::set<std::string>& get_power_net_name_set() { return _power_net_name_set; }
  std::set<std::string>& get_ground_net_name_set() { return _ground_net_name_set; }
  std::unordered_map<std::string, std::string>& get_power_instance_pin_net_map() { return _power_instance_pin_net_map; }
  std::unordered_map<std::string, std::string>& get_ground_instance_pin_net_map() { return _ground_instance_pin_net_map; }
  std::map<std::string, std::string>& get_non_routing_supply_pin_net_map() { return _non_routing_supply_pin_net_map; }
  std::set<std::string>& get_io_supply_terminal_set() { return _io_supply_terminal_set; }
  std::unordered_map<int32_t, std::vector<int32_t>>& get_component_net_id_map() { return _component_net_id_map; }
  std::unordered_map<int32_t, std::vector<PhysicalShapeRef>>& get_component_shape_ref_map() { return _component_shape_ref_map; }
  std::vector<int32_t>& get_short_component_id_list() { return _short_component_id_list; }
  std::vector<ObstacleShape>& get_obstacle_shape_list() { return _obstacle_shape_list; }
  std::vector<ShortMarker>& get_short_marker_list() { return _short_marker_list; }
  // const getter
  const std::unordered_map<std::string, int32_t>& get_terminal_component_map() const
  {
    materializeTerminalComponentMap();
    return _terminal_component_map;
  }
  const std::unordered_map<std::string, int32_t>& get_pg_terminal_component_map() const { return _pg_terminal_component_map; }
  const std::vector<NetRoutingGraph>& get_net_routing_graph_list() const { return _net_routing_graph_list; }
  const std::set<std::string>& get_power_net_name_set() const { return _power_net_name_set; }
  const std::set<std::string>& get_ground_net_name_set() const { return _ground_net_name_set; }
  const std::unordered_map<std::string, std::string>& get_power_instance_pin_net_map() const { return _power_instance_pin_net_map; }
  const std::unordered_map<std::string, std::string>& get_ground_instance_pin_net_map() const { return _ground_instance_pin_net_map; }
  const std::map<std::string, std::string>& get_non_routing_supply_pin_net_map() const { return _non_routing_supply_pin_net_map; }
  const std::set<std::string>& get_io_supply_terminal_set() const { return _io_supply_terminal_set; }
  const std::unordered_map<int32_t, std::vector<int32_t>>& get_component_net_id_map() const { return _component_net_id_map; }
  const std::unordered_map<int32_t, std::vector<PhysicalShapeRef>>& get_component_shape_ref_map() const { return _component_shape_ref_map; }
  const std::vector<int32_t>& get_short_component_id_list() const { return _short_component_id_list; }
  const std::vector<ObstacleShape>& get_obstacle_shape_list() const { return _obstacle_shape_list; }
  const std::vector<ShortMarker>& get_short_marker_list() const { return _short_marker_list; }
  int32_t getNetId(const std::string& net_name) const
  {
    auto iter = _net_id_map.find(net_name);
    return iter == _net_id_map.end() ? -1 : iter->second;
  }
  int32_t getOrCreateNetId(const std::string& net_name)
  {
    int32_t net_id = getNetId(net_name);
    if (net_id >= 0) {
      return net_id;
    }
    net_id = static_cast<int32_t>(_net_name_list.size());
    _net_id_map.emplace(net_name, net_id);
    _net_name_list.push_back(net_name);
    _net_routing_graph_list.emplace_back();
    return net_id;
  }
  int32_t addUnconnectedPin(int32_t owner) { return addInternalConductor(owner, false); }
  int32_t addPassiveOverlay(int32_t owner) { return addInternalConductor(owner, true); }
  int32_t findTerminalOwner(const std::string& terminal) const
  {
    if (_obs_instance_id_map.empty() || terminal.starts_with("PIN/")) {
      return -1;
    }
    const auto split = terminal.rfind('/');
    if (split == std::string::npos) {
      return -1;
    }
    auto it = _obs_instance_id_map.find(std::string_view(terminal).substr(0, split));
    return it == _obs_instance_id_map.end() ? -1 : it->second;
  }
  void reserveNetNum(size_t net_num)
  {
    _net_id_map.reserve(net_num);
    _net_name_list.reserve(net_num);
    _net_routing_graph_list.reserve(net_num);
  }
  NetRoutingGraph& getOrCreateNetRoutingGraph(const std::string& net_name) { return _net_routing_graph_list[getOrCreateNetId(net_name)]; }
  NetRoutingGraph* getNetRoutingGraph(int32_t net_id)
  {
    return net_id >= 0 && net_id < static_cast<int32_t>(_net_routing_graph_list.size()) ? &_net_routing_graph_list[net_id] : nullptr;
  }
  const NetRoutingGraph* getNetRoutingGraph(int32_t net_id) const
  {
    return net_id >= 0 && net_id < static_cast<int32_t>(_net_routing_graph_list.size()) ? &_net_routing_graph_list[net_id] : nullptr;
  }
  NetRoutingGraph* getNetRoutingGraph(const std::string& net_name) { return getNetRoutingGraph(getNetId(net_name)); }
  const NetRoutingGraph* getNetRoutingGraph(const std::string& net_name) const { return getNetRoutingGraph(getNetId(net_name)); }
  void reserveNetRoutingShapeComponentIdLists(size_t net_num) { _net_routing_shape_component_id_lists.reserve(net_num); }
  std::vector<int32_t>& getOrCreateNetRoutingShapeComponentIdList(int32_t net_id)
  {
    if (net_id < 0) {
      throw std::out_of_range("Negative net ID");
    }
    size_t index = static_cast<size_t>(net_id);
    if (index >= _net_routing_shape_component_id_lists.size()) {
      _net_routing_shape_component_id_lists.resize(index + 1);
    }
    return _net_routing_shape_component_id_lists[index];
  }
  std::vector<int32_t>* getNetRoutingShapeComponentIdList(int32_t net_id)
  {
    return const_cast<std::vector<int32_t>*>(std::as_const(*this).getNetRoutingShapeComponentIdList(net_id));
  }
  const std::vector<int32_t>* getNetRoutingShapeComponentIdList(int32_t net_id) const
  {
    return net_id >= 0 && static_cast<size_t>(net_id) < _net_routing_shape_component_id_lists.size() ? &_net_routing_shape_component_id_lists[net_id] : nullptr;
  }
  void deferTerminalComponentMapBuild()
  {
    _terminal_component_map.clear();
    _terminal_component_map_pending = true;
  }
  int32_t findTerminalComponentId(int32_t net_id, const std::string& terminal_name) const
  {
    if (!_terminal_component_map_pending) {
      auto iter = _terminal_component_map.find(terminal_name);
      return iter == _terminal_component_map.end() ? -1 : iter->second;
    }
    const NetRoutingGraph* routing_graph = getNetRoutingGraph(net_id);
    const auto* component_ids = getNetRoutingShapeComponentIdList(net_id);
    if (routing_graph == nullptr || component_ids == nullptr) {
      return -1;
    }
    auto iter = routing_graph->get_terminal_shape_idx_map().find(terminal_name);
    if (iter == routing_graph->get_terminal_shape_idx_map().end()) {
      return -1;
    }
    int32_t shape_idx = NetRoutingGraph::getFirstValidShapeIdx(iter->second, component_ids->size());
    return shape_idx < 0 ? -1 : (*component_ids)[shape_idx];
  }
  void reservePGTerminalComponentMap(size_t terminal_num) { _pg_terminal_component_map.reserve(terminal_num); }
  void setPGTerminalComponentId(const std::string& terminal_name, int32_t component_id) { _pg_terminal_component_map[terminal_name] = component_id; }
  // PG component IDs describe connectivity within one net, independently of global shorts.
  std::vector<int32_t>& getOrCreatePGNetRoutingShapeComponentIdList(int32_t net_id) { return _pg_net_routing_shape_component_id_list_map[net_id]; }
  const std::vector<int32_t>* getPGNetRoutingShapeComponentIdList(int32_t net_id) const
  {
    auto iter = _pg_net_routing_shape_component_id_list_map.find(net_id);
    return iter == _pg_net_routing_shape_component_id_list_map.end() ? nullptr : &iter->second;
  }
  std::vector<std::string> get_component_net_name_list(int32_t component_id) const
  {
    auto component_iter = _component_net_id_map.find(component_id);
    if (component_iter == _component_net_id_map.end()) {
      return {};
    }
    std::vector<std::string> net_name_list;
    net_name_list.reserve(component_iter->second.size());
    for (int32_t net_id : component_iter->second) {
      if (net_id >= 0 && net_id < static_cast<int32_t>(_net_name_list.size()) && !_net_routing_graph_list[net_id].is_internal_conductor()) {
        net_name_list.push_back(_net_name_list[net_id]);
      }
    }
    return net_name_list;
  }
  std::vector<Shape> get_component_shape_list(int32_t component_id) const
  {
    auto component_iter = _component_shape_ref_map.find(component_id);
    if (component_iter == _component_shape_ref_map.end()) {
      return {};
    }
    std::vector<Shape> shape_list;
    shape_list.reserve(component_iter->second.size());
    int32_t current_net_id = -1;
    const std::vector<RoutingShape>* current_routing_shape_list = nullptr;
    for (const PhysicalShapeRef& shape_ref : component_iter->second) {
      if (shape_ref.net_id < 0 || shape_ref.net_id >= static_cast<int32_t>(_net_name_list.size())) {
        continue;
      }
      if (shape_ref.net_id != current_net_id) {
        current_net_id = shape_ref.net_id;
        current_routing_shape_list = &_net_routing_graph_list[shape_ref.net_id].get_routing_shape_list();
      }
      if (current_routing_shape_list == nullptr) {
        continue;
      }
      if (shape_ref.routing_shape_idx >= 0 && shape_ref.routing_shape_idx < static_cast<int32_t>(current_routing_shape_list->size())) {
        shape_list.push_back((*current_routing_shape_list)[shape_ref.routing_shape_idx].get_shape());
      }
    }
    return shape_list;
  }
  const std::string& get_net_name(int32_t net_id) const { return _net_name_list.at(net_id); }
  int32_t getOrCreateObsInstanceId(const std::string& instance_name)
  {
    auto iter = _obs_instance_id_map.find(instance_name);
    if (iter != _obs_instance_id_map.end()) {
      return iter->second;
    }
    int32_t obs_instance_id = static_cast<int32_t>(_obs_instance_name_list.size());
    _obs_instance_id_map.emplace(instance_name, obs_instance_id);
    _obs_instance_name_list.push_back(instance_name);
    return obs_instance_id;
  }
  const std::string& get_obs_instance_name(int32_t obs_instance_id) const { return _obs_instance_name_list.at(obs_instance_id); }
  void addObstacleShape(const Shape& shape, int32_t obs_instance_id) { _obstacle_shape_list.push_back({shape, obs_instance_id}); }
  // function
  void resetDerivedData()
  {
    _terminal_component_map.clear();
    _terminal_component_map_pending = false;
    _pg_terminal_component_map.clear();
    _net_routing_shape_component_id_lists.clear();
    _pg_net_routing_shape_component_id_list_map.clear();
    _component_net_id_map.clear();
    _component_shape_ref_map.clear();
    _short_component_id_list.clear();
    _short_marker_list.clear();
  }
  void reset()
  {
    resetDerivedData();
    _net_routing_graph_list.clear();
    _net_id_map.clear();
    _net_name_list.clear();
    _power_net_name_set.clear();
    _ground_net_name_set.clear();
    _power_instance_pin_net_map.clear();
    _ground_instance_pin_net_map.clear();
    _non_routing_supply_pin_net_map.clear();
    _io_supply_terminal_set.clear();
    _obstacle_shape_list.clear();
    _obs_instance_id_map.clear();
    _obs_instance_name_list.clear();
  }

 private:
  // Internal conductors have no lookup name and never enter the logical net map.
  int32_t addInternalConductor(int32_t owner, bool passive)
  {
    const int32_t id = static_cast<int32_t>(_net_name_list.size());
    _net_name_list.emplace_back();
    auto& routing = _net_routing_graph_list.emplace_back();
    routing.set_conductor_owner(owner);
    routing.set_passive_overlay(passive);
    return id;
  }

  // Only the compatibility getters materialize the full map. Production checks use the per-net index.
  void materializeTerminalComponentMap() const
  {
    if (!_terminal_component_map_pending) {
      return;
    }
    for (size_t net_id = 0; net_id < std::min(_net_routing_graph_list.size(), _net_routing_shape_component_id_lists.size()); ++net_id) {
      const auto& component_ids = _net_routing_shape_component_id_lists[net_id];
      for (const auto& [terminal_name, shape_idx_list] : _net_routing_graph_list[net_id].get_terminal_shape_idx_map()) {
        int32_t shape_idx = NetRoutingGraph::getFirstValidShapeIdx(shape_idx_list, component_ids.size());
        if (shape_idx >= 0) {
          _terminal_component_map[terminal_name] = component_ids[shape_idx];
        }
      }
    }
    _terminal_component_map_pending = false;
  }

  mutable std::unordered_map<std::string, int32_t> _terminal_component_map;
  mutable bool _terminal_component_map_pending = false;
  std::unordered_map<std::string, int32_t> _pg_terminal_component_map;
  std::vector<NetRoutingGraph> _net_routing_graph_list;
  std::vector<std::vector<int32_t>> _net_routing_shape_component_id_lists;
  std::unordered_map<int32_t, std::vector<int32_t>> _pg_net_routing_shape_component_id_list_map;
  std::set<std::string> _power_net_name_set;
  std::set<std::string> _ground_net_name_set;
  std::unordered_map<std::string, std::string> _power_instance_pin_net_map;
  std::unordered_map<std::string, std::string> _ground_instance_pin_net_map;
  std::map<std::string, std::string> _non_routing_supply_pin_net_map;
  std::set<std::string> _io_supply_terminal_set;
  std::unordered_map<std::string, int32_t> _net_id_map;
  std::vector<std::string> _net_name_list;
  struct NameHash
  {
    using is_transparent = void;
    size_t operator()(std::string_view name) const { return std::hash<std::string_view>{}(name); }
  };
  std::unordered_map<std::string, int32_t, NameHash, std::equal_to<>> _obs_instance_id_map;
  std::vector<std::string> _obs_instance_name_list;
  std::vector<ObstacleShape> _obstacle_shape_list;
  std::unordered_map<int32_t, std::vector<int32_t>> _component_net_id_map;
  std::unordered_map<int32_t, std::vector<PhysicalShapeRef>> _component_shape_ref_map;
  std::vector<int32_t> _short_component_id_list;
  std::vector<ShortMarker> _short_marker_list;
};

}  // namespace ilvs

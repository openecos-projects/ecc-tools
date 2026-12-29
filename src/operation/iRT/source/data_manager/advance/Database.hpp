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

#include <optional>

#include "CutLayer.hpp"
#include "Die.hpp"
#include "Logger.hpp"
#include "Macro.hpp"
#include "MacroObs.hpp"
#include "Net.hpp"
#include "Obstacle.hpp"
#include "RTHeader.hpp"
#include "RegionRoute.hpp"
#include "RoutingEdge.hpp"
#include "RoutingLayer.hpp"
#include "Row.hpp"
#include "Summary.hpp"
#include "Utility.hpp"
#include "ViaMaster.hpp"
#include "Violation.hpp"

namespace irt {

class Database
{
 public:
  static constexpr size_t kMegaScaleNetThreshold = 200000;

  using FixedRectRTree = bgi::rtree<std::pair<BGRectInt, std::pair<int32_t, EXTLayerRect*>>, bgi::quadratic<16>>;
  using AccessPointRTree = bgi::rtree<std::pair<BGRectInt, std::pair<int32_t, AccessPoint*>>, bgi::quadratic<16>>;
  using GlobalResultRTree = bgi::rtree<std::pair<BGRectInt, std::pair<int32_t, int32_t>>, bgi::quadratic<16>>;
  using ViolationRTree = bgi::rtree<std::pair<BGRectInt, Violation>, bgi::quadratic<16>>;

  Database() = default;
  ~Database() = default;
  // getter
  std::string& get_design_name() { return _design_name; }
  std::vector<std::string>& get_lef_file_path_list() { return _lef_file_path_list; }
  std::string& get_def_file_path() { return _def_file_path; }
  int32_t get_micron_dbu() const { return _micron_dbu; }
  int32_t get_manufacture_grid() const { return _manufacture_grid; }
  ScaleAxis& get_gcell_axis() { return _gcell_axis; }
  Die& get_die() { return _die; }
  Row& get_row() { return _row; }
  std::vector<RoutingLayer>& get_routing_layer_list() { return _routing_layer_list; }
  const auto& get_routing_layer_list() const { return _routing_layer_list; }
  std::vector<CutLayer>& get_cut_layer_list() { return _cut_layer_list; }
  const auto& get_cut_layer_list() const { return _cut_layer_list; }
  std::optional<int32_t> findRoutingIDBLayerId(int32_t routing_layer_idx) const
  {
    const auto it = std::ranges::find(_routing_idb_layer_id_to_idx_map, routing_layer_idx, &std::pair<const int32_t, int32_t>::second);
    return it == _routing_idb_layer_id_to_idx_map.end() ? std::nullopt : std::optional{it->first};
  }
  std::optional<std::pair<int32_t, int32_t>>& get_max_via_stack_routing_range() { return _max_via_stack_routing_range; }
  std::vector<bool>& get_cut_layer_has_fixed_pin() { return _cut_layer_has_fixed_pin; }
  std::map<int32_t, int32_t>& get_routing_idb_layer_id_to_idx_map() { return _routing_idb_layer_id_to_idx_map; }
  std::map<int32_t, int32_t>& get_cut_idb_layer_id_to_idx_map() { return _cut_idb_layer_id_to_idx_map; }
  std::map<std::string, int32_t>& get_routing_layer_name_to_idx_map() { return _routing_layer_name_to_idx_map; }
  std::map<int32_t, std::vector<int32_t>>& get_routing_to_adjacent_cut_map() { return _routing_to_adjacent_cut_map; }
  std::map<std::string, int32_t>& get_cut_layer_name_to_idx_map() { return _cut_layer_name_to_idx_map; }
  std::map<int32_t, std::vector<int32_t>>& get_cut_to_adjacent_routing_map() { return _cut_to_adjacent_routing_map; }
  std::vector<std::vector<ViaMaster>>& get_layer_via_master_list() { return _layer_via_master_list; }
  const auto& get_layer_via_master_list() const { return _layer_via_master_list; }
  std::map<int32_t, PlanarRect>& get_layer_enclosure_map() { return _layer_enclosure_map; }
  std::map<int32_t, PlanarRect>& get_layer_cut_shape_map() { return _layer_cut_shape_map; }
  std::vector<Obstacle>& get_routing_obstacle_list() { return _routing_obstacle_list; }
  const std::vector<Obstacle>& get_routing_obstacle_list() const { return _routing_obstacle_list; }
  std::vector<Obstacle>& get_cut_obstacle_list() { return _cut_obstacle_list; }
  const std::vector<Obstacle>& get_cut_obstacle_list() const { return _cut_obstacle_list; }
  std::vector<Macro>& get_macro_list() { return _macro_list; }
  std::vector<MacroObs>& get_macro_obs_list() { return _macro_obs_list; }
  std::vector<Net>& get_net_list() { return _net_list; }
  std::map<int32_t, std::vector<Segment<LayerCoord>>>& get_net_global_result_map() { return _net_global_result_map; }
  std::map<int32_t, std::vector<Segment<LayerCoord>>>& get_net_detailed_result_map() { return _net_detailed_result_map; }
  std::map<int32_t, double>& get_net_steiner_length_map() { return _net_steiner_length_map; }
  std::map<int32_t, std::vector<EXTLayerRect>>& get_net_detailed_patch_map() { return _net_detailed_patch_map; }
  RegionRoute& get_region_route() { return _region_route; }
  int32_t get_detection_distance() const { return _detection_distance; }
  GridMap<PlanarRect>& get_gcell_map() { return _gcell_map; }
  std::vector<GridMap<RoutingEdge>>& get_routing_h_edge_map() { return _routing_h_edge_map; }
  std::vector<GridMap<RoutingEdge>>& get_routing_v_edge_map() { return _routing_v_edge_map; }
  std::array<std::map<int32_t, FixedRectRTree>, 2>& get_type_layer_fixed_rect_rtree_map() { return _type_layer_fixed_rect_rtree_map; }
  const auto& get_type_layer_fixed_rect_rtree_map() const { return _type_layer_fixed_rect_rtree_map; }
  AccessPointRTree& get_access_point_rtree() { return _access_point_rtree; }
  GlobalResultRTree& get_global_result_rtree() { return _global_result_rtree; }
  ViolationRTree& get_violation_rtree() { return _violation_rtree; }
  Summary& get_summary() { return _summary; }
  // setter
  void set_design_name(const std::string& design_name) { _design_name = design_name; }
  void set_lef_file_path_list(const std::vector<std::string>& lef_file_path_list) { _lef_file_path_list = lef_file_path_list; }
  void set_def_file_path(const std::string& def_file_path) { _def_file_path = def_file_path; }
  void set_micron_dbu(const int32_t micron_dbu) { _micron_dbu = micron_dbu; }
  void set_manufacture_grid(const int32_t manufacture_grid) { _manufacture_grid = manufacture_grid; }
  void set_detection_distance(const int32_t detection_distance) { _detection_distance = detection_distance; }
  // function

 private:
  std::string _design_name;
  std::vector<std::string> _lef_file_path_list;
  std::string _def_file_path;
  int32_t _micron_dbu = -1;
  int32_t _manufacture_grid = -1;
  ScaleAxis _gcell_axis;
  Die _die;
  Row _row;
  std::vector<RoutingLayer> _routing_layer_list;
  std::vector<CutLayer> _cut_layer_list;
  std::optional<std::pair<int32_t, int32_t>> _max_via_stack_routing_range;
  std::vector<bool> _cut_layer_has_fixed_pin;
  std::map<int32_t, int32_t> _routing_idb_layer_id_to_idx_map;
  std::map<int32_t, int32_t> _cut_idb_layer_id_to_idx_map;
  std::map<std::string, int32_t> _routing_layer_name_to_idx_map;
  std::map<int32_t, std::vector<int32_t>> _routing_to_adjacent_cut_map;
  std::map<std::string, int32_t> _cut_layer_name_to_idx_map;
  std::map<int32_t, std::vector<int32_t>> _cut_to_adjacent_routing_map;
  std::vector<std::vector<ViaMaster>> _layer_via_master_list;
  std::map<int32_t, PlanarRect> _layer_enclosure_map;
  std::map<int32_t, PlanarRect> _layer_cut_shape_map;
  std::vector<Obstacle> _routing_obstacle_list;
  std::vector<Obstacle> _cut_obstacle_list;
  std::vector<Macro> _macro_list;
  std::vector<MacroObs> _macro_obs_list;
  std::vector<Net> _net_list;
  std::map<int32_t, std::vector<Segment<LayerCoord>>> _net_global_result_map;
  std::map<int32_t, std::vector<Segment<LayerCoord>>> _net_detailed_result_map;
  std::map<int32_t, double> _net_steiner_length_map;
  std::map<int32_t, std::vector<EXTLayerRect>> _net_detailed_patch_map;
  RegionRoute _region_route;
  int32_t _detection_distance = -1;
  GridMap<PlanarRect> _gcell_map;
  std::vector<GridMap<RoutingEdge>> _routing_h_edge_map;
  std::vector<GridMap<RoutingEdge>> _routing_v_edge_map;
  std::array<std::map<int32_t, FixedRectRTree>, 2> _type_layer_fixed_rect_rtree_map;
  AccessPointRTree _access_point_rtree;
  GlobalResultRTree _global_result_rtree;
  ViolationRTree _violation_rtree;
  Summary _summary;
};

}  // namespace irt

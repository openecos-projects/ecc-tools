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

#include "PABox.hpp"
#include "PAComParam.hpp"
#include "PAIterParam.hpp"
#include "PANet.hpp"
#include "RTHeader.hpp"

namespace irt {

class PAModel
{
 public:
  using AccessPointRTree = bgi::rtree<std::pair<BGRectInt, std::pair<int32_t, AccessPoint*>>, bgi::quadratic<16>>;

  using EnvironmentRTree = bgi::rtree<std::pair<BGRectInt, PABox*>, bgi::quadratic<16>>;

  using NetPinAccessResults = std::vector<std::vector<std::vector<Segment<LayerCoord>>>>;

  PAModel() = default;
  // getter
  PAComParam& get_pa_com_param() { return _pa_com_param; }
  std::vector<PANet>& get_pa_net_list() { return _pa_net_list; }
  bool get_initial_routing() const { return _initial_routing; }
  int32_t get_iter() const { return _iter; }
  PAIterParam& get_pa_iter_param() { return _pa_iter_param; }
  GridMap<PABox>& get_pa_box_map() { return _pa_box_map; }
  std::vector<std::vector<PABoxId>>& get_pa_box_id_list_list() { return _pa_box_id_list_list; }
  std::vector<int32_t>& get_gcell_x_box_idx_list() { return _gcell_x_box_idx_list; }
  std::vector<int32_t>& get_gcell_y_box_idx_list() { return _gcell_y_box_idx_list; }
  AccessPointRTree& get_access_point_rtree() { return _access_point_rtree; }
  EnvironmentRTree& get_environment_rtree() { return _environment_rtree; }
  NetPinAccessResults& get_net_pin_access_results() { return _net_pin_access_results; }
  std::map<int32_t, std::map<int32_t, std::vector<EXTLayerRect>>>& get_net_pin_access_patch_map() { return _net_pin_access_patch_map; }
  std::vector<Violation>& get_route_violation_list() { return _route_violation_list; }
  NetPinAccessResults& get_best_net_pin_access_results() { return _best_net_pin_access_results; }
  std::map<int32_t, std::map<int32_t, std::vector<EXTLayerRect>>>& get_best_net_pin_access_patch_map() { return _best_net_pin_access_patch_map; }
  std::vector<Violation>& get_best_route_violation_list() { return _best_route_violation_list; }
  bool get_best_result_valid() const { return _best_result_valid; }
  // setter
  void set_pa_com_param(const PAComParam& pa_com_param) { _pa_com_param = pa_com_param; }
  void set_pa_net_list(const std::vector<PANet>& pa_net_list) { set_pa_net_list(std::vector<PANet>(pa_net_list)); }
  void set_pa_net_list(std::vector<PANet>&& pa_net_list)
  {
    _pa_net_list = std::move(pa_net_list);
    _net_pin_access_results.resize(_pa_net_list.size());
    _best_net_pin_access_results.resize(_pa_net_list.size());
#pragma omp parallel for schedule(dynamic, 256)
    for (size_t net_idx = 0; net_idx < _pa_net_list.size(); net_idx++) {
      size_t pin_count = _pa_net_list[net_idx].get_pa_pin_list().size();
      _net_pin_access_results[net_idx].resize(pin_count);
      _best_net_pin_access_results[net_idx].resize(pin_count);
    }
  }
  void set_initial_routing(const bool initial_routing) { _initial_routing = initial_routing; }
  void set_iter(const int32_t iter) { _iter = iter; }
  void set_pa_iter_param(const PAIterParam& pa_iter_param) { _pa_iter_param = pa_iter_param; }
  void set_pa_box_map(const GridMap<PABox>& pa_box_map) { _pa_box_map = pa_box_map; }
  void set_pa_box_id_list_list(const std::vector<std::vector<PABoxId>>& pa_box_id_list_list) { _pa_box_id_list_list = pa_box_id_list_list; }
  void set_gcell_x_box_idx_list(const std::vector<int32_t>& gcell_x_box_idx_list) { _gcell_x_box_idx_list = gcell_x_box_idx_list; }
  void set_gcell_y_box_idx_list(const std::vector<int32_t>& gcell_y_box_idx_list) { _gcell_y_box_idx_list = gcell_y_box_idx_list; }
  void set_best_net_pin_access_patch_map(const std::map<int32_t, std::map<int32_t, std::vector<EXTLayerRect>>>& best_net_pin_access_patch_map)
  {
    _best_net_pin_access_patch_map = best_net_pin_access_patch_map;
  }
  void set_best_route_violation_list(const std::vector<Violation>& best_route_violation_list) { _best_route_violation_list = best_route_violation_list; }
  void set_best_result_valid(bool best_result_valid) { _best_result_valid = best_result_valid; }

 private:
  PAComParam _pa_com_param;
  std::vector<PANet> _pa_net_list;
  bool _initial_routing = true;
  int32_t _iter = -1;
  PAIterParam _pa_iter_param;
  GridMap<PABox> _pa_box_map;
  std::vector<std::vector<PABoxId>> _pa_box_id_list_list;
  std::vector<int32_t> _gcell_x_box_idx_list;
  std::vector<int32_t> _gcell_y_box_idx_list;
  AccessPointRTree _access_point_rtree;
  EnvironmentRTree _environment_rtree;
  NetPinAccessResults _net_pin_access_results;
  std::map<int32_t, std::map<int32_t, std::vector<EXTLayerRect>>> _net_pin_access_patch_map;
  std::vector<Violation> _route_violation_list;
  NetPinAccessResults _best_net_pin_access_results;
  std::map<int32_t, std::map<int32_t, std::vector<EXTLayerRect>>> _best_net_pin_access_patch_map;
  std::vector<Violation> _best_route_violation_list;
  bool _best_result_valid = false;
};

}  // namespace irt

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

#include <memory>

#include "PABoxId.hpp"
#include "Pin.hpp"

namespace irt {

class PAPin
{
 public:
  explicit PAPin(Pin* pin) : _origin_pin(std::shared_ptr<Pin>{}, pin), _access_point(pin->get_access_point()) {}
  explicit PAPin(const Pin& pin) : _origin_pin(std::make_shared<Pin>(pin)), _access_point(_origin_pin->get_access_point()) {}

  int32_t get_pin_idx() const { return _origin_pin->get_pin_idx(); }
  bool get_via_candidates_expanded() const { return _via_candidates_expanded; }
  bool needs_boundary_recovery() const { return _needs_boundary_recovery; }
  bool get_pa_conflict_risk() const { return _origin_pin->get_pa_conflict_risk(); }
  void set_pa_conflict_risk(bool risk) { _origin_pin->set_pa_conflict_risk(risk); }
  auto& get_conflict_candidate_access_point_list() { return _origin_pin->get_conflict_candidate_access_point_list(); }
  const auto& get_conflict_candidate_access_point_list() const { return _origin_pin->get_conflict_candidate_access_point_list(); }
  void set_conflict_candidate_access_point_list(std::vector<AccessPoint> points) { _origin_pin->set_conflict_candidate_access_point_list(std::move(points)); }
  bool get_is_core() const { return _origin_pin->get_is_core(); }
  bool get_is_macro() const { return _origin_pin->get_is_macro(); }
  bool get_is_pad() const { return _origin_pin->get_is_pad(); }
  const PlanarRect& get_inst_bbox() const { return _origin_pin->get_inst_bbox(); }
  MacroPinEdge get_macro_pin_edge() const { return _origin_pin->get_macro_pin_edge(); }
  Direction get_preferred_escape_direction() const { return _origin_pin->get_preferred_escape_direction(); }
  int32_t get_preferred_conn_layer_idx() const { return _origin_pin->get_preferred_conn_layer_idx(); }
  const std::vector<EXTLayerRect>& get_routing_shape_list() const { return _origin_pin->get_routing_shape_list(); }
  AccessPoint& get_access_point() { return _access_point; }
  void set_access_point(const AccessPoint& access_point) { _access_point = access_point; }

  // An explicitly empty owner result must survive splitting and best-result selection.
  bool has_empty_access_result() const { return _has_empty_access_result; }
  void set_has_empty_access_result(bool value) { _has_empty_access_result = value; }
  bool has_best_empty_access_result() const { return _has_best_empty_access_result; }
  void set_has_best_empty_access_result(bool value) { _has_best_empty_access_result = value; }

  bool has_access_patch_entry() const { return _has_access_patch_entry; }
  void set_has_access_patch_entry(bool value) { _has_access_patch_entry = value; }
  bool has_best_access_patch_entry() const { return _has_best_access_patch_entry; }
  void set_has_best_access_patch_entry(bool value) { _has_best_access_patch_entry = value; }

  // getter
  std::vector<AccessPoint>& get_access_point_list() { return _access_point_list; }
  const std::vector<AccessPoint>& get_access_point_list() const { return _access_point_list; }
  PlanarCoord& get_key_grid_coord() { return _key_grid_coord; }
  PABoxId& get_owner_pa_box_id() { return _owner_pa_box_id; }
  AccessPoint& get_best_access_point() { return _best_access_point; }
  // setter
  void set_via_candidates_expanded(bool expanded) { _via_candidates_expanded = expanded; }
  void set_needs_boundary_recovery(bool value) { _needs_boundary_recovery = value; }
  void set_key_grid_coord(const PlanarCoord& key_grid_coord) { _key_grid_coord = key_grid_coord; }
  void set_owner_pa_box_id(const PABoxId& owner_pa_box_id) { _owner_pa_box_id = owner_pa_box_id; }
  void set_best_access_point(const AccessPoint& best_access_point) { _best_access_point = best_access_point; }
  // function
 private:
  std::shared_ptr<Pin> _origin_pin;
  AccessPoint _access_point;
  std::vector<AccessPoint> _access_point_list;
  PlanarCoord _key_grid_coord;
  PABoxId _owner_pa_box_id;
  AccessPoint _best_access_point;
  bool _has_empty_access_result = false;
  bool _has_best_empty_access_result = false;
  bool _has_access_patch_entry = false;
  bool _has_best_access_patch_entry = false;
  bool _via_candidates_expanded = false;
  bool _needs_boundary_recovery = false;
};

}  // namespace irt

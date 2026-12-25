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

#include "Pin.hpp"

namespace irt {

class DRPin
{
 public:
  DRPin() : _pin(std::make_shared<Pin>()) {}
  explicit DRPin(const Pin& pin) : _pin(std::make_shared<Pin>(pin)) {}
  // The empty-owner alias borrows the database pin without taking ownership.
  explicit DRPin(Pin* pin) : _pin(std::shared_ptr<Pin>{}, pin) {}

  int32_t get_pin_idx() const { return _pin->get_pin_idx(); }
  bool get_pa_conflict_risk() const { return _pin->get_pa_conflict_risk(); }
  void set_pa_conflict_risk(bool risk) { _pin->set_pa_conflict_risk(risk); }
  auto& get_conflict_candidate_access_point_list() { return _pin->get_conflict_candidate_access_point_list(); }
  const auto& get_conflict_candidate_access_point_list() const { return _pin->get_conflict_candidate_access_point_list(); }
  void set_conflict_candidate_access_point_list(std::vector<AccessPoint> points) { _pin->set_conflict_candidate_access_point_list(std::move(points)); }
  bool get_is_core() const { return _pin->get_is_core(); }
  bool get_is_macro() const { return _pin->get_is_macro(); }
  MacroPinEdge get_macro_pin_edge() const { return _pin->get_macro_pin_edge(); }
  const std::vector<EXTLayerRect>& get_routing_shape_list() const { return _pin->get_routing_shape_list(); }
  AccessPoint& get_access_point() { return _pin->get_access_point(); }
  const AccessPoint& get_access_point() const { return _pin->get_access_point(); }
  std::vector<AccessPoint>& get_candidate_access_point_list() { return _pin->get_candidate_access_point_list(); }
  const std::vector<AccessPoint>& get_candidate_access_point_list() const { return _pin->get_candidate_access_point_list(); }
  size_t get_early_candidate_access_point_count() const { return _pin->get_early_candidate_access_point_count(); }

 private:
  std::shared_ptr<Pin> _pin;
};

}  // namespace irt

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

#include "EXTLayerRect.hpp"
#include "RTHeader.hpp"
#include "RoutingLayer.hpp"
#include "ViaMaster.hpp"

namespace irt {

class Obstacle : public EXTLayerRect
{
 public:
  Obstacle() = default;
  ~Obstacle() = default;
  int32_t get_net_idx() const { return _net_idx; }
  bool is_instance_obs() const { return _is_instance_obs; }
  bool is_def_blockage() const { return _is_def_blockage; }
  bool is_synthetic_keepout() const { return _is_synthetic_keepout; }
  bool is_keepout_blockage() const { return _is_def_blockage || _is_synthetic_keepout; }
  bool is_except_pgnet() const { return _is_except_pgnet; }
  int32_t get_min_spacing() const { return _min_spacing; }
  int32_t get_effective_width() const { return _effective_width; }

  void set_net_idx(int32_t net_idx) { _net_idx = net_idx; }
  void set_is_instance_obs(bool v) { _is_instance_obs = v; }
  void set_is_def_blockage(bool v) { _is_def_blockage = v; }
  void set_is_synthetic_keepout(bool v) { _is_synthetic_keepout = v; }
  void set_is_except_pgnet(bool v) { _is_except_pgnet = v; }
  void set_min_spacing(int32_t min_spacing) { _min_spacing = min_spacing; }
  void set_effective_width(int32_t effective_width) { _effective_width = effective_width; }

 private:
  // Fixed signal metal has an owner. Anonymous blockages and PG remain global.
  int32_t _net_idx = -1;
  int32_t _min_spacing = 0;
  int32_t _effective_width = 0;
  bool _is_instance_obs = false;
  bool _is_def_blockage = false;
  bool _is_synthetic_keepout = false;
  bool _is_except_pgnet = false;
};

}  // namespace irt

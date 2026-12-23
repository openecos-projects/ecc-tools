// ***************************************************************************************
// Copyright (c) 2023-2025 Peng Cheng Laboratory
// Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip
//
// iEDA is licensed under Mulan PSL v2.
// You can use this software according to the terms and conditions of the Mulan PSL v2.
// You may obtain a copy of Mulan PSL v2 at:
//
// http://license.coscl.org.cn/MulanPSL2
//
// THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
// EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT,
// MERCHANTABILITY OR FITNESS FOR A PARTICULAR PURPOSE.
// See the Mulan PSL v2 for more details.
// ***************************************************************************************
#pragma once

#include "PlanarRect.hpp"

namespace ifp {

struct PGDesignCutObstacle
{
  std::string layer_name;
  std::string net_name;  // Empty for a blockage with no owning net.
  PlanarRect rect;
  int32_t obs_spacing = 0;
};

class InstancePinShape : public PlanarRect
{
 public:
  InstancePinShape() = default;
  ~InstancePinShape() = default;
  // getter
  std::string& get_pin_name() { return _pin_name; }
  std::string& get_layer_name() { return _layer_name; }

  // const getter
  const std::string& get_pin_name() const { return _pin_name; }
  const std::string& get_layer_name() const { return _layer_name; }
  int32_t get_port_idx() const { return _port_idx; }
  int32_t get_obs_spacing() const { return _obs_spacing; }
  bool is_core_port() const { return _core_port; }

  // setter
  void set_pin_name(std::string pin_name) { _pin_name = pin_name; }
  void set_layer_name(std::string layer_name) { _layer_name = layer_name; }
  void set_port_idx(int32_t port_idx) { _port_idx = port_idx; }
  void set_obs_spacing(int32_t obs_spacing) { _obs_spacing = obs_spacing; }
  void set_core_port(bool core_port) { _core_port = core_port; }

  // function

 private:
  std::string _pin_name;
  std::string _layer_name;
  int32_t _port_idx = 0;
  int32_t _obs_spacing = 0;
  bool _core_port = false;
};

}  // namespace ifp

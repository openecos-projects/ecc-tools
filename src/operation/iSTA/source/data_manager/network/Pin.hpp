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

#include <cstdint>
#include <string>
#include <string_view>

#include "common/StringTable.hpp"

#include "common/TimingCaseValue.hpp"
#include "network/PinDirection.hpp"

namespace ista {

class Pin
{
 public:
  Pin() = default;
  ~Pin() = default;

  // Compatibility for pins in the active DataManager session. Standalone
  // databases and retained snapshots must pass their own table explicitly.
  const std::string& get_pin_name() const { return get_pin_name(sessionStrings()); }
  const std::string& get_full_name() const { return get_full_name(sessionStrings()); }
  const std::string& get_instance_name() const { return get_instance_name(sessionStrings()); }
  const std::string& get_net_name() const { return get_net_name(sessionStrings()); }
  void set_pin_name(std::string_view name) { set_pin_name(sessionStrings(), name); }
  void set_full_name(std::string_view name) { set_full_name(sessionStrings(), name); }
  void set_instance_name(std::string_view name) { set_instance_name(sessionStrings(), name); }
  void set_net_name(std::string_view name) { set_net_name(sessionStrings(), name); }

  // getter
  TimingCaseValue get_constant_value() const { return _constant_value; }
  int32_t get_load_vertex_idx() const { return _load_vertex_idx; }
  int32_t get_driver_vertex_idx() const { return _driver_vertex_idx; }
  PinDirection get_direction() const { return _direction; }
  double get_x() const { return _x; }
  double get_y() const { return _y; }
  bool get_is_port() const { return _is_port; }
  const std::string& get_pin_name(const StringTable& strings) const { return strings.get(_pin_name); }
  StringId get_pin_name_id() const { return _pin_name; }
  const std::string& get_full_name(const StringTable& strings) const { return strings.get(_full_name); }
  StringId get_full_name_id() const { return _full_name; }
  const std::string& get_instance_name(const StringTable& strings) const { return strings.get(_instance_name); }
  StringId get_instance_name_id() const { return _instance_name; }
  const std::string& get_net_name(const StringTable& strings) const { return strings.get(_net_name); }
  StringId get_net_name_id() const { return _net_name; }
  // setter
  void set_constant_value(TimingCaseValue value) { _constant_value = value; }
  void set_load_vertex_idx(int32_t idx) { _load_vertex_idx = idx; }
  void set_driver_vertex_idx(int32_t idx) { _driver_vertex_idx = idx; }
  void set_pin_name(StringTable& strings, std::string_view pin_name) { _pin_name = strings.intern(pin_name); }
  void set_full_name(StringTable& strings, std::string_view full_name) { _full_name = strings.intern(full_name); }
  void set_instance_name(StringTable& strings, std::string_view instance_name) { _instance_name = strings.intern(instance_name); }
  void set_net_name(StringTable& strings, std::string_view net_name) { _net_name = strings.intern(net_name); }
  void set_direction(const PinDirection& direction) { _direction = direction; }
  void set_x(const double x) { _x = x; }
  void set_y(const double y) { _y = y; }
  void set_is_port(const bool is_port) { _is_port = is_port; }
  // function

 private:
  static StringTable& sessionStrings();

  TimingCaseValue _constant_value = TimingCaseValue::kNone;
  int32_t _load_vertex_idx = -1;
  int32_t _driver_vertex_idx = -1;
  StringId _pin_name;
  StringId _full_name;
  StringId _instance_name;
  StringId _net_name;
  PinDirection _direction = PinDirection::kNone;
  double _x = 0.0;
  double _y = 0.0;
  bool _is_port = false;
};

}  // namespace ista

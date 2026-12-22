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

#include <limits>
#include <map>
#include <string>

#include "PowerValue.hpp"
#include "PWHeader.hpp"

namespace ipw {

class PeakPowerValue
{
 public:
  PeakPowerValue() = default;
  ~PeakPowerValue() = default;
  // getter
  double get_power() const { return _power_value.get_total_power(); }
  PowerValue& get_power_value() { return _power_value; }
  const PowerValue& get_power_value() const { return _power_value; }
  double get_begin_time() const { return _begin_time; }
  double get_end_time() const { return _end_time; }
  std::size_t get_window_index() const { return _window_index; }
  // 每电源轨峰值按 power pin 名索引；仅有多电源轨的实例写入。
  const std::map<std::string, PeakPowerValue>& get_rail_peak_value_list() const { return _rail_peak_value_list; }
  PeakPowerValue* findRailPeakValue(const std::string& power_pin)
  {
    auto found = _rail_peak_value_list.find(power_pin);
    return found == _rail_peak_value_list.end() ? nullptr : &found->second;
  }
  const PeakPowerValue* findRailPeakValue(const std::string& power_pin) const
  {
    auto found = _rail_peak_value_list.find(power_pin);
    return found == _rail_peak_value_list.end() ? nullptr : &found->second;
  }
  PeakPowerValue& getOrCreateRailPeakValue(const std::string& power_pin) { return _rail_peak_value_list[power_pin]; }
  // setter
  // function
  void update(
      const PowerValue& power_value,
      const double begin_time,
      const double end_time,
      const std::size_t window_index
  )
  {
    const double power = power_value.get_total_power();
    if (_window_index != kNoWindow
        && (power < get_power() || (power == get_power() && window_index >= _window_index))) {
      return;
    }
    _power_value = power_value;
    _begin_time = begin_time;
    _end_time = end_time;
    _window_index = window_index;
  }

  // Window results are merged in any order, so an equal power keeps the earliest window.
  // Aggregate and per-rail peaks merge independently: a rail may peak in a
  // different window than its instance total.
  void merge(const PeakPowerValue& other)
  {
    mergePower(other);
    for (const auto& [power_pin, rail_peak] : other._rail_peak_value_list) {
      getOrCreateRailPeakValue(power_pin).merge(rail_peak);
    }
    _power_value = other._power_value;
    _begin_time = other._begin_time;
    _end_time = other._end_time;
    _window_index = other._window_index;
  }

 private:
  void mergePower(const PeakPowerValue& other)
  {
    if (other._power_value.get_total_power() < _power_value.get_total_power()) {
      return;
    }
    _power_value = other._power_value;
    _begin_time = other._begin_time;
    _end_time = other._end_time;
    _window_index = other._window_index;
  }

  // Zero is a valid load, and signed design power can be negative. An idle
  // worker must never contribute a fictitious zero-power window.
  static constexpr std::size_t kNoWindow = std::numeric_limits<std::size_t>::max();
  PowerValue _power_value;
  double _begin_time = 0.0;
  double _end_time = 0.0;
  std::size_t _window_index = kNoWindow;
  std::map<std::string, PeakPowerValue> _rail_peak_value_list;
};

}  // namespace ipw

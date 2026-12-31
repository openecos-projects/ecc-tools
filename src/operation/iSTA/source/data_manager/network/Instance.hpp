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

#include <algorithm>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "liberty/TimingCellArc.hpp"
#include "liberty/TimingCheckArc.hpp"

namespace ista {

struct SequentialClockPort
{
  std::string clock_pin;
  std::string output_pin;
  std::string data_pin;
  TimingCellArc clock_to_q_arc;
  TransType trigger_trans = TransType::kRise;
};

class Instance
{
 public:
  Instance() = default;
  ~Instance() = default;
  // getter
  uint64_t get_instance_id() const { return _instance_id; }
  std::string& get_instance_name() { return _instance_name; }
  const std::string& get_instance_name() const { return _instance_name; }
  std::string& get_cell_name() { return _cell_name; }
  const std::string& get_cell_name() const { return _cell_name; }
  std::vector<std::string>& get_pin_name_list() { return _pin_name_list; }
  const std::vector<std::string>& get_pin_name_list() const { return _pin_name_list; }
  std::vector<TimingCheckArc>& get_check_arc_list() { return _check_arc_list; }
  const std::vector<TimingCheckArc>& get_check_arc_list() const { return _check_arc_list; }
  std::string& get_clock_pin_name() { return _clock_pin_name; }
  const std::string& get_clock_pin_name() const { return _clock_pin_name; }
  std::string& get_output_pin_name() { return _output_pin_name; }
  const std::string& get_output_pin_name() const { return _output_pin_name; }
  std::string& get_data_pin_name() { return _data_pin_name; }
  const std::string& get_data_pin_name() const { return _data_pin_name; }
  double get_clock_to_q_delay() const { return _clock_to_q_delay; }
  TimingCellArc& get_clock_to_q_arc() { return _clock_to_q_arc; }
  const TimingCellArc& get_clock_to_q_arc() const { return _clock_to_q_arc; }
  const std::vector<SequentialClockPort>& get_clock_ports() const { return _clock_ports; }
  const std::vector<std::string>& get_output_pin_names() const { return _output_pin_names; }
  bool get_is_sequential() const { return _is_sequential; }
  bool get_is_clock_gating() const { return _is_clock_gating; }
  bool get_has_clear_arc() const { return _has_clear_arc; }
  bool get_has_preset_arc() const { return _has_preset_arc; }
  bool get_is_io_cell() const { return _is_io_cell; }
  // setter
  void set_instance_id(const uint64_t instance_id) { _instance_id = instance_id; }
  void set_instance_name(const std::string& instance_name) { _instance_name = instance_name; }
  void set_cell_name(const std::string& cell_name) { _cell_name = cell_name; }
  void set_pin_name_list(const std::vector<std::string>& pin_name_list) { _pin_name_list = pin_name_list; }
  void set_check_arc_list(const std::vector<TimingCheckArc>& check_arc_list) { _check_arc_list = check_arc_list; }
  void set_clock_pin_name(const std::string& clock_pin_name) { _clock_pin_name = clock_pin_name; }
  void set_output_pin_name(const std::string& output_pin_name) { _output_pin_name = output_pin_name; }
  void set_data_pin_name(const std::string& data_pin_name) { _data_pin_name = data_pin_name; }
  void set_clock_to_q_delay(const double clock_to_q_delay) { _clock_to_q_delay = clock_to_q_delay; }
  void set_clock_to_q_arc(const TimingCellArc& clock_to_q_arc) { _clock_to_q_arc = clock_to_q_arc; }
  void set_is_sequential(const bool is_sequential) { _is_sequential = is_sequential; }
  void set_is_clock_gating(const bool is_clock_gating) { _is_clock_gating = is_clock_gating; }
  void set_has_clear_arc(const bool has_clear_arc) { _has_clear_arc = has_clear_arc; }
  void set_has_preset_arc(const bool has_preset_arc) { _has_preset_arc = has_preset_arc; }
  void set_is_io_cell(const bool is_io_cell) { _is_io_cell = is_io_cell; }
  // function
  void clearSequentialPorts()
  {
    _clock_ports.clear();
    _output_pin_names.clear();
    _output_to_clock_pins.clear();
  }
  void addSequentialClockPort(SequentialClockPort port)
  {
    if (port.clock_pin.empty()) {
      return;
    }
    for (auto& existing : _clock_ports) {
      if (existing.clock_pin == port.clock_pin) {
        existing = std::move(port);
        return;
      }
    }
    _clock_ports.push_back(std::move(port));
  }
  void addSequentialOutputPin(const std::string& output_pin, const std::string& clock_pin)
  {
    if (output_pin.empty()) {
      return;
    }
    if (std::find(_output_pin_names.begin(), _output_pin_names.end(), output_pin) == _output_pin_names.end()) {
      _output_pin_names.push_back(output_pin);
    }
    if (!clock_pin.empty()) {
      for (const auto& [out, clk] : _output_to_clock_pins) {
        if (out == output_pin) {
          return;
        }
      }
      _output_to_clock_pins.emplace_back(output_pin, clock_pin);
    }
  }
  bool isClockPin(std::string_view pin_name) const
  {
    if (pin_name.empty()) {
      return false;
    }
    if (!_clock_pin_name.empty() && _clock_pin_name == pin_name) {
      return true;
    }
    for (const auto& port : _clock_ports) {
      if (port.clock_pin == pin_name) {
        return true;
      }
    }
    return false;
  }
  bool isOutputPin(std::string_view pin_name) const
  {
    if (pin_name.empty()) {
      return false;
    }
    if (!_output_pin_name.empty() && _output_pin_name == pin_name) {
      return true;
    }
    return std::find(_output_pin_names.begin(), _output_pin_names.end(), pin_name) != _output_pin_names.end();
  }
  std::vector<std::string> allClockPins() const
  {
    std::vector<std::string> result;
    if (!_clock_pin_name.empty()) {
      result.push_back(_clock_pin_name);
    }
    for (const auto& port : _clock_ports) {
      if (!port.clock_pin.empty() && std::find(result.begin(), result.end(), port.clock_pin) == result.end()) {
        result.push_back(port.clock_pin);
      }
    }
    return result;
  }
  std::vector<std::string> allOutputPins() const
  {
    std::vector<std::string> result;
    if (!_output_pin_name.empty()) {
      result.push_back(_output_pin_name);
    }
    for (const auto& out : _output_pin_names) {
      if (!out.empty() && std::find(result.begin(), result.end(), out) == result.end()) {
        result.push_back(out);
      }
    }
    return result;
  }
  const SequentialClockPort* findClockPort(std::string_view clock_pin) const
  {
    for (const auto& port : _clock_ports) {
      if (port.clock_pin == clock_pin) {
        return &port;
      }
    }
    return nullptr;
  }
  std::string outputPinForClockPin(std::string_view clock_pin) const
  {
    if (const auto* port = findClockPort(clock_pin); port != nullptr && !port->output_pin.empty()) {
      return port->output_pin;
    }
    if (!clock_pin.empty() && clock_pin == _clock_pin_name) {
      return _output_pin_name;
    }
    return {};
  }
  std::string clockPinForPin(std::string_view pin_name) const
  {
    if (isClockPin(pin_name)) {
      return std::string(pin_name);
    }
    for (const auto& [out, clk] : _output_to_clock_pins) {
      if (out == pin_name && !clk.empty()) {
        return clk;
      }
    }
    for (const auto& check : _check_arc_list) {
      if (check.get_data_port() == pin_name && !check.get_clock_port().empty()) {
        return check.get_clock_port();
      }
    }
    return _clock_pin_name;
  }
  const TimingCellArc& clockToQArcForPin(std::string_view pin_name) const
  {
    const std::string clk_pin = clockPinForPin(pin_name);
    if (const auto* port = findClockPort(clk_pin); port != nullptr && !port->clock_to_q_arc.get_timing_arc_list().empty()) {
      return port->clock_to_q_arc;
    }
    return _clock_to_q_arc;
  }
  TimingCellArc& clockToQArcForPinMutable(std::string_view pin_name)
  {
    const std::string clk_pin = clockPinForPin(pin_name);
    for (auto& port : _clock_ports) {
      if (port.clock_pin == clk_pin && !port.clock_to_q_arc.get_timing_arc_list().empty()) {
        return port.clock_to_q_arc;
      }
    }
    return _clock_to_q_arc;
  }
  TransType triggerTransForPin(std::string_view pin_name) const
  {
    const std::string clk_pin = clockPinForPin(pin_name);
    if (const auto* port = findClockPort(clk_pin); port != nullptr) {
      return port->trigger_trans;
    }
    const auto& arcs = _clock_to_q_arc.get_timing_arc_list();
    if (!arcs.empty() && arcs.front().get_trigger_trans_type() != TransType::kNone) {
      return arcs.front().get_trigger_trans_type();
    }
    return TransType::kRise;
  }

 private:
  uint64_t _instance_id = 0;
  std::string _instance_name;
  std::string _cell_name;
  std::vector<std::string> _pin_name_list;
  std::vector<TimingCheckArc> _check_arc_list;
  std::string _clock_pin_name;
  std::string _output_pin_name;
  std::string _data_pin_name;
  double _clock_to_q_delay = 0.0;
  TimingCellArc _clock_to_q_arc;
  std::vector<SequentialClockPort> _clock_ports;
  std::vector<std::string> _output_pin_names;
  std::vector<std::pair<std::string, std::string>> _output_to_clock_pins;
  bool _is_sequential = false;
  bool _is_clock_gating = false;
  bool _has_clear_arc = false;
  bool _has_preset_arc = false;
  bool _is_io_cell = false;
};

}  // namespace ista

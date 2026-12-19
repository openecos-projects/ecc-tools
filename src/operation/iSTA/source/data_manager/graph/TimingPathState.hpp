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

#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <vector>

#include "common/TransType.hpp"
#include "common/StringTable.hpp"

namespace ista {

class TimingPathState
{
 public:
  TimingPathState() = default;
  ~TimingPathState() = default;
  // Arrival dominance must retain the launch path when CPPR can differ.
  std::string_view crprPathTag() const { return _preserve_crpr_path ? std::string_view(get_crpr_clock_pin()) : std::string_view{}; }
  void set_preserve_crpr_path(bool value) { _preserve_crpr_path = value; }
  // Bound the correction by every common prefix, not just the leaf delta.
  double clockPathBound() const { return _clock_path_bound; }
  void setClockPathBound(double value) { _clock_path_bound = value; }
  std::size_t exceptionStartClass() const { return _exception_start_class; }
  void setExceptionStartClass(std::size_t value) { _exception_start_class = value; }
  using Group = std::tuple<std::string, TransType, bool, std::optional<std::size_t>>;
  Group group() const { return {get_clock_name(), _launch_clock_trans_type, _is_clock_source_path, _launch_clock_edge_index}; }
  // getter
  bool get_is_clock_source_path() const { return _is_clock_source_path; }
  void set_is_clock_source_path(bool value) { _is_clock_source_path = value; }
  double get_arrival() const { return _arrival; }
  double get_slew() const { return _slew; }
  std::optional<double> get_input_delay() const { return _input_delay; }
  double get_launch_source_latency() const { return _launch_source_latency; }
  double get_launch_time() const { return _launch_time; }
  const std::string& get_start_point() const { return _names.get(0); }
  const std::string& get_predecessor() const { return _names.get(1); }
  const std::string& get_clock_name() const { return _names.get(2); }
  StringId clockNameId() const { return _names.ids[2]; }
  const std::string& get_crpr_clock_pin() const { return _names.get(3); }
  const std::string& get_path_state_tag() const { return _names.get(4); }
  const std::string& get_predecessor_path_state_tag() const { return _names.get(5); }
  const std::vector<int32_t>& get_exception_state_list() const { return _exception_state_list; }
  std::size_t get_predecessor_arc_idx() const { return _predecessor_arc_idx; }
  double get_predecessor_arc_delay() const { return _predecessor_arc_delay; }
  TransType get_trans_type() const { return _trans_type; }
  TransType get_predecessor_trans_type() const { return _predecessor_trans_type; }
  TransType get_crpr_clock_trans_type() const { return _crpr_clock_trans_type; }
  TransType get_launch_clock_trans_type() const { return _launch_clock_trans_type; }
  std::optional<std::size_t> get_launch_clock_edge_index() const { return _launch_clock_edge_index; }
  void set_launch_clock_edge_index(std::size_t index) { _launch_clock_edge_index = index; }
  // setter
  void set_arrival(const double arrival) { _arrival = arrival; }
  void set_slew(const double slew) { _slew = slew; }
  void set_input_delay(std::optional<double> value) { _input_delay = value; }
  void set_launch_source_latency(double value) { _launch_source_latency = value; }
  void set_launch_time(const double launch_time) { _launch_time = launch_time; }
  void set_start_point(StringTable& strings, std::string_view start_point) { _names.set(strings, 0, start_point); }
  void set_predecessor(StringTable& strings, std::string_view predecessor) { _names.set(strings, 1, predecessor); }
  void set_clock_name(StringTable& strings, std::string_view clock_name) { _names.set(strings, 2, clock_name); }
  void set_crpr_clock_pin(StringTable& strings, std::string_view crpr_clock_pin) { _names.set(strings, 3, crpr_clock_pin); }
  void set_path_state_tag(StringTable& strings, std::string_view path_state_tag) { _names.set(strings, 4, path_state_tag); }
  void set_predecessor_path_state_tag(StringTable& strings, std::string_view path_state_tag) { _names.set(strings, 5, path_state_tag); }
  void set_exception_state_list(const std::vector<int32_t>& state_list) { _exception_state_list = state_list; }
  void set_predecessor_arc_idx(const std::size_t predecessor_arc_idx) { _predecessor_arc_idx = predecessor_arc_idx; }
  void set_predecessor_arc_delay(const double predecessor_arc_delay) { _predecessor_arc_delay = predecessor_arc_delay; }
  void set_trans_type(const TransType& trans_type) { _trans_type = trans_type; }
  void set_predecessor_trans_type(const TransType& predecessor_trans_type) { _predecessor_trans_type = predecessor_trans_type; }
  void set_crpr_clock_trans_type(const TransType& crpr_clock_trans_type) { _crpr_clock_trans_type = crpr_clock_trans_type; }
  void set_launch_clock_trans_type(const TransType value) { _launch_clock_trans_type = value; }
  StringId pathStateTagId() const { return _names.ids[4]; }
  void setPredecessorId(StringTable& strings, StringId id) { _names.setId(strings, 1, id); }
  void setPredecessorTagId(StringTable& strings, StringId id) { _names.setId(strings, 5, id); }
  // function

 private:
  std::optional<std::size_t> _launch_clock_edge_index;
  bool _is_clock_source_path = false;
  bool _preserve_crpr_path = false;
  double _clock_path_bound = std::numeric_limits<double>::infinity();
  std::size_t _exception_start_class = 0;  // Zero means no classification yet.
  double _arrival = -std::numeric_limits<double>::infinity();
  double _slew = 0.0;
  double _launch_time = 0.0;
  std::optional<double> _input_delay;
  double _launch_source_latency = 0.0;
  IndexedNames<6> _names;
  std::vector<int32_t> _exception_state_list;
  std::size_t _predecessor_arc_idx = std::numeric_limits<std::size_t>::max();
  double _predecessor_arc_delay = 0.0;
  TransType _trans_type = TransType::kNone;
  TransType _predecessor_trans_type = TransType::kNone;
  TransType _crpr_clock_trans_type = TransType::kNone;
  TransType _launch_clock_trans_type = TransType::kRise;
};

}  // namespace ista

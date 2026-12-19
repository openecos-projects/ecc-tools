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
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "common/AnalysisType.hpp"
#include "common/PathSourceType.hpp"
#include "common/TransType.hpp"
#include "graph/ArcType.hpp"
#include "liberty/TimingCheckType.hpp"
#include "path/TimingPathStorage.hpp"

namespace ista {

class TimingPath
{
 public:
  TimingPath() = default;
  ~TimingPath() = default;
  TimingPath(const TimingPath&) = default;
  TimingPath& operator=(const TimingPath&) = default;
  TimingPath(TimingPath&&) noexcept = default;
  TimingPath& operator=(TimingPath&&) noexcept = default;
  // getter
  double get_clock_uncertainty() const { return _clock_uncertainty; }
  std::optional<double> get_input_delay() const { return _input_delay; }
  std::optional<double> get_output_delay() const { return _output_delay; }
  TransType get_launch_clock_pin_transition() const { return _launch_clock_pin_transition; }
  TransType get_capture_clock_pin_transition() const { return _capture_clock_pin_transition; }
  void set_launch_clock_pin_transition(TransType value) { _launch_clock_pin_transition = value; }
  void set_capture_clock_pin_transition(TransType value) { _capture_clock_pin_transition = value; }
  TransType get_launch_clock_transition() const { return _launch_clock_transition; }
  std::string& get_start_point() { return _start_point; }
  std::string& get_end_point() { return _end_point; }
  double get_path_delay() const { return _path_delay; }
  double get_required_time() const { return _required_time; }
  double get_required_time_adjustment() const { return _required_time_adjustment; }
  double get_slack() const { return _slack; }
  double get_cell_delay() const { return _cell_delay; }
  double get_net_delay() const { return _net_delay; }
  double get_launch_time() const { return _launch_time; }
  double get_capture_time() const { return _capture_time; }
  double get_launch_clock_source_latency() const { return _launch_clock_source_latency; }
  double get_capture_clock_source_latency() const { return _capture_clock_source_latency; }
  double get_launch_clock_network_delay() const { return _launch_clock_network_delay; }
  double get_capture_clock_network_delay() const { return _capture_clock_network_delay; }
  double get_clock_reconvergence_pessimism() const { return _clock_reconvergence_pessimism; }
  double get_setup_time() const { return _setup_time; }
  double get_check_time() const { return _check_time; }
  int32_t get_level() const { return _level; }
  AnalysisType get_analysis_type() const { return _analysis_type; }
  PathSourceType get_source_type() const { return _source_type; }
  TimingCheckType get_check_type() const { return _check_type; }
  TransType get_trans_type() const { return _trans_type; }
  std::string& get_clock_name() { return _clock_name; }
  std::string& get_capture_clock_name() { return _capture_clock_name; }
  TransType get_capture_clock_transition() const { return _capture_clock_transition; }
  const std::string& get_launch_clock_pin() const { return _launch_clock_pin; }
  std::string& get_capture_clock_pin() { return _capture_clock_pin; }
  std::string& get_last_common_pin() { return _last_common_pin; }
  std::vector<TimingPathPoint>& get_point_list()
  {
    if (hasDeferredPoints()) {
      _point_list = _trace->expand(_trace_tail);
      _points_materialized = true;
    }
    return _point_list;
  }
  // Keep snapshots independent of the mutable propagation graph. Only selected
  // report paths expand names; callers may still edit a materialized point list.
  void setTrace(std::shared_ptr<TimingPathStorage> trace, std::uint32_t tail)
  {
    _trace = std::move(trace);
    _trace_tail = tail;
    std::vector<TimingPathPoint>{}.swap(_point_list);
    _points_materialized = false;
  }
  bool hasDeferredPoints() const { return _trace && _trace_tail && !_points_materialized; }
  void releasePointList()
  {
    if (_trace && _trace_tail) {
      std::vector<TimingPathPoint>{}.swap(_point_list);
      _points_materialized = false;
    }
  }
  std::size_t materializedPointCount() const { return _point_list.size(); }
  const auto& traceStorage() const { return _trace; }
  std::uint32_t traceTail() const { return _trace_tail; }
  std::optional<TransType> firstPointTransition() const {
    if (_points_materialized || !_point_list.empty())
      return _point_list.empty() ? std::nullopt : std::optional{_point_list.front().get_trans_type()};
    if (!_trace || !_trace_tail) return std::nullopt;
    auto id = _trace_tail;
    while (_trace->node(id).predecessor) id = _trace->node(id).predecessor;
    return _trace->node(id).transition;
  }
  // setter
  void set_clock_uncertainty(double value) { _clock_uncertainty = value; }
  void set_input_delay(std::optional<double> value) { _input_delay = value; }
  void set_output_delay(std::optional<double> value) { _output_delay = value; }
  void set_launch_clock_transition(TransType value) { _launch_clock_transition = value; }
  void set_start_point(const std::string& start_point) { _start_point = start_point; }
  void set_end_point(const std::string& end_point) { _end_point = end_point; }
  void set_path_delay(const double path_delay) { _path_delay = path_delay; }
  void set_required_time(const double required_time) { _required_time = required_time; }
  void set_required_time_adjustment(double adjustment) { _required_time_adjustment = adjustment; }
  void set_slack(const double slack) { _slack = slack; }
  void set_cell_delay(const double cell_delay) { _cell_delay = cell_delay; }
  void set_net_delay(const double net_delay) { _net_delay = net_delay; }
  void set_launch_time(const double launch_time) { _launch_time = launch_time; }
  void set_capture_time(const double capture_time) { _capture_time = capture_time; }
  void set_launch_clock_source_latency(double latency) { _launch_clock_source_latency = latency; }
  void set_capture_clock_source_latency(double latency) { _capture_clock_source_latency = latency; }
  void set_launch_clock_network_delay(const double launch_clock_network_delay) { _launch_clock_network_delay = launch_clock_network_delay; }
  void set_capture_clock_network_delay(const double capture_clock_network_delay) { _capture_clock_network_delay = capture_clock_network_delay; }
  void set_clock_reconvergence_pessimism(const double clock_reconvergence_pessimism) { _clock_reconvergence_pessimism = clock_reconvergence_pessimism; }
  void set_setup_time(const double setup_time) { _setup_time = setup_time; }
  void set_check_time(const double check_time) { _check_time = check_time; }
  void set_level(const int32_t level) { _level = level; }
  void set_analysis_type(const AnalysisType& analysis_type) { _analysis_type = analysis_type; }
  void set_source_type(const PathSourceType& source_type) { _source_type = source_type; }
  void set_check_type(const TimingCheckType& check_type) { _check_type = check_type; }
  void set_trans_type(const TransType& trans_type) { _trans_type = trans_type; }
  void set_clock_name(const std::string& clock_name) { _clock_name = clock_name; }
  void set_capture_clock_name(const std::string_view name) { _capture_clock_name = name; }
  void set_capture_clock_transition(TransType transition) { _capture_clock_transition = transition; }
  void set_launch_clock_pin(const std::string& pin) { _launch_clock_pin = pin; }
  void set_capture_clock_pin(const std::string& capture_clock_pin) { _capture_clock_pin = capture_clock_pin; }
  void set_last_common_pin(const std::string& last_common_pin) { _last_common_pin = last_common_pin; }
  void set_point_list(const std::vector<TimingPathPoint>& point_list)
  {
    _point_list = point_list;
    _trace.reset();
    _trace_tail = 0;
    _points_materialized = true;
  }
  // function

 private:
  double _clock_uncertainty = 0.0;
  std::optional<double> _input_delay;
  std::optional<double> _output_delay;
  TransType _launch_clock_pin_transition = TransType::kRise;
  TransType _capture_clock_pin_transition = TransType::kRise;
  TransType _launch_clock_transition = TransType::kNone;
  std::string _start_point;
  std::string _end_point;
  double _path_delay = 0.0;
  double _required_time = 0.0;
  double _required_time_adjustment = 0.0;
  double _slack = 0.0;
  double _cell_delay = 0.0;
  double _net_delay = 0.0;
  double _launch_time = 0.0;
  double _capture_time = 0.0;
  double _launch_clock_source_latency = 0.0;
  double _capture_clock_source_latency = 0.0;
  double _launch_clock_network_delay = 0.0;
  double _capture_clock_network_delay = 0.0;
  double _clock_reconvergence_pessimism = 0.0;
  double _setup_time = 0.0;
  double _check_time = 0.0;
  int32_t _level = 0;
  AnalysisType _analysis_type = AnalysisType::kNone;
  PathSourceType _source_type = PathSourceType::kNone;
  TimingCheckType _check_type = TimingCheckType::kNone;
  TransType _trans_type = TransType::kNone;
  std::string _clock_name;
  std::string _capture_clock_name;
  TransType _capture_clock_transition = TransType::kRise;
  std::string _launch_clock_pin;
  std::string _capture_clock_pin;
  std::string _last_common_pin;
  std::vector<TimingPathPoint> _point_list;
  std::shared_ptr<TimingPathStorage> _trace;
  std::uint32_t _trace_tail = 0;
  bool _points_materialized = false;
};

}  // namespace ista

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
/**
 * @file Config.hh
 * @author Dawn Li (dawnli619215645@gmail.com)
 * @date 2026-01-11
 * @brief Configuration for CTS
 */

#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace icts {

struct RcModelOptions;

inline constexpr std::array<std::string_view, 13> kRetiredConfigKeys = {
    "wirelength_unit_um",
    "char_buf_redundancy_pct",
    "force_branch_buffer",
    "htree_topology_tolerance",
    "enable_analytical_htree",
    "enable_sink_clustering",
    "wirelength_iterations",
    "slew_steps",
    "cap_steps",
    "htree_depth_explore_window",
    "max_length",
    "use_netlist",
    "net_list",
};

class Config
{
 public:
  Config() = default;
  ~Config() = default;

  Config(const Config& rhs) = default;
  Config(Config&& rhs) = default;
  auto operator=(const Config& rhs) -> Config& = default;
  auto operator=(Config&& rhs) -> Config& = default;

  // The fanout budget sizes a cluster, so a value outside this range describes
  // nothing iCTS can build. The bound is a configuration contract and is shared with
  // any other source of a fanout budget, which must stay inside the same range.
  static constexpr unsigned kMinFanout = 1U;
  static constexpr unsigned kMaxFanout = 1024U;

  // Initialize from config file
  auto init(const std::string& config_file) -> bool;

  // Reset to default values
  auto reset() -> void
  {
    _skew_bound = 0.04;
    _max_buf_tran = 1.5;
    _root_input_slew = 0.0;
    _max_sink_tran = 1.5;
    _max_cap = 1.5;
    _has_max_buf_tran = false;
    _has_max_cap = false;
    _has_max_fanout = false;
    _sdc_max_transition_ns = std::nullopt;
    _sdc_max_cap_pf = std::nullopt;
    _sdc_clock_transition_ns.clear();
    _max_fanout = 32;
    _routing_layers.clear();
    _buffer_types.clear();
    _clock_buffer_types.clear();
    _clock_inverter_types.clear();
    _clock_gate_types.clear();
    _vt_class_order.clear();
    _wire_width = 0.0;
    _enable_clock_gate_resize = true;
    _work_dir = "./result/cts";
    _log_file = "./result/cts/cts.log";
    _visualization_dir = "./result/cts/visualization";
    _statistics_dir = "./result/cts/statistics";
    _sink_latency_file.clear();
    _sink_latency_offsets_ns.clear();
    _max_sink_latency_offset_ns = 0.0;
    _last_error.clear();
    _warnings.clear();
    _captab_file.clear();
    _itf_file.clear();
    _layer_map_file.clear();
    _rc_corner = "typ";
    _rc_temperature_c.reset();
  }

  // algorithm
  auto get_skew_bound() const -> double { return _skew_bound; }
  auto get_max_buf_tran() const -> double { return _max_buf_tran; }
  auto get_root_input_slew() const -> double { return _root_input_slew; }
  auto get_max_sink_tran() const -> double { return _max_sink_tran; }
  auto get_max_cap() const -> double { return _max_cap; }
  auto has_max_buf_tran() const -> bool { return _has_max_buf_tran; }
  auto has_max_cap() const -> bool { return _has_max_cap; }
  auto has_max_fanout() const -> bool { return _has_max_fanout; }
  // An SDC-declared electrical limit is a design rule, not a tuning knob: the cell's own
  // Liberty rule can still be tighter, so consumers take the smaller of the two. The
  // flag keeps that provenance, which a bare number in `_max_buf_tran` or `_max_cap`
  // loses.
  auto has_sdc_max_transition() const -> bool { return _sdc_max_transition_ns.has_value(); }
  auto get_sdc_max_transition_ns() const -> double { return _sdc_max_transition_ns.value_or(0.0); }
  auto has_sdc_max_cap() const -> bool { return _sdc_max_cap_pf.has_value(); }
  auto get_sdc_max_cap_pf() const -> double { return _sdc_max_cap_pf.value_or(0.0); }
  auto has_sdc_clock_transition(std::string_view clock_name) const -> bool { return _sdc_clock_transition_ns.contains(std::string(clock_name)); }
  auto get_sdc_clock_transition_ns(std::string_view clock_name) const -> std::optional<double>
  {
    const auto iter = _sdc_clock_transition_ns.find(std::string(clock_name));
    return iter == _sdc_clock_transition_ns.end() ? std::nullopt : std::optional<double>{iter->second};
  }
  auto get_sdc_clock_transitions() const -> const std::map<std::string, double>& { return _sdc_clock_transition_ns; }
  auto get_clock_buf_tran(std::string_view clock_name) const -> double
  {
    const auto transition = get_sdc_clock_transition_ns(clock_name);
    return transition && std::isfinite(*transition) && *transition > 0.0 ? std::min(_max_buf_tran, *transition) : _max_buf_tran;
  }
  auto get_wire_width() const -> double { return _wire_width; }
  auto get_max_fanout() const -> unsigned { return _max_fanout; }
  auto get_routing_layers() const -> const std::vector<unsigned>& { return _routing_layers; }
  auto get_buffer_types() const -> const std::vector<std::string>& { return _buffer_types; }
  auto get_clock_buffer_types() const -> const std::vector<std::string>& { return _clock_buffer_types; }
  auto get_clock_inverter_types() const -> const std::vector<std::string>& { return _clock_inverter_types; }
  auto get_clock_gate_types() const -> const std::vector<std::string>& { return _clock_gate_types; }
  auto get_vt_class_order() const -> const std::vector<std::string>& { return _vt_class_order; }
  auto get_enable_clock_gate_resize() const -> bool { return _enable_clock_gate_resize; }
  auto get_sink_latency_file() const -> const std::string& { return _sink_latency_file; }
  auto has_sink_latency_offsets() const -> bool { return !_sink_latency_offsets_ns.empty(); }
  auto sinkLatencyOffsetNs(std::string_view pin_name) const -> double
  {
    if (_sink_latency_offsets_ns.empty()) {
      return 0.0;
    }
    const auto it = _sink_latency_offsets_ns.find(std::string(pin_name));
    return it == _sink_latency_offsets_ns.end() ? 0.0 : it->second;
  }
  auto virtualSinkDelayNs(std::string_view pin_name) const -> double
  {
    if (_sink_latency_offsets_ns.empty()) {
      return 0.0;
    }
    return std::max(0.0, _max_sink_latency_offset_ns - sinkLatencyOffsetNs(pin_name));
  }

  // file
  auto get_work_dir() const -> const std::string& { return _work_dir; }
  auto get_log_file() const -> const std::string& { return _log_file; }
  auto get_visualization_dir() const -> const std::string& { return _visualization_dir; }
  auto get_statistics_dir() const -> const std::string& { return _statistics_dir; }
  auto get_last_error() const -> const std::string& { return _last_error; }
  auto get_warnings() const -> const std::vector<std::string>& { return _warnings; }
  auto get_captab_file() const -> const std::string& { return _captab_file; }
  auto get_itf_file() const -> const std::string& { return _itf_file; }
  auto get_layer_map_file() const -> const std::string& { return _layer_map_file; }
  auto get_rc_corner() const -> const std::string& { return _rc_corner; }
  auto get_rc_temperature_c() const -> std::optional<double> { return _rc_temperature_c; }
  auto rcModelOptions() const -> RcModelOptions;
  auto set_last_error(const std::string& error) -> void { _last_error = error; }

  // algorithm
  auto set_skew_bound(double skew_bound) -> void { _skew_bound = skew_bound; }
  auto set_max_buf_tran(double max_buf_tran) -> void
  {
    _max_buf_tran = max_buf_tran;
    _has_max_buf_tran = true;
  }
  auto set_root_input_slew(double root_input_slew) -> void { _root_input_slew = root_input_slew; }
  auto set_max_sink_tran(double max_sink_tran) -> void { _max_sink_tran = max_sink_tran; }
  auto set_max_cap(double max_cap) -> void
  {
    _max_cap = max_cap;
    _has_max_cap = true;
  }
  auto set_sdc_max_transition_ns(double max_transition_ns) -> void { _sdc_max_transition_ns = max_transition_ns; }
  auto set_sdc_max_cap_pf(double max_cap_pf) -> void { _sdc_max_cap_pf = max_cap_pf; }
  auto set_sdc_clock_transition_ns(std::string clock_name, double transition_ns) -> void { _sdc_clock_transition_ns[std::move(clock_name)] = transition_ns; }
  auto set_wire_width(double wire_width) -> void { _wire_width = wire_width; }
  auto set_max_fanout(unsigned max_fanout) -> void
  {
    _max_fanout = max_fanout;
    _has_max_fanout = true;
  }
  auto set_routing_layers(const std::vector<unsigned>& routing_layers) -> void { _routing_layers = routing_layers; }
  auto set_buffer_types(const std::vector<std::string>& types) -> void { _buffer_types = types; }
  auto set_clock_buffer_types(const std::vector<std::string>& types) -> void { _clock_buffer_types = types; }
  auto set_clock_inverter_types(const std::vector<std::string>& types) -> void { _clock_inverter_types = types; }
  auto set_clock_gate_types(const std::vector<std::string>& types) -> void { _clock_gate_types = types; }
  auto set_vt_class_order(const std::vector<std::string>& order) -> void { _vt_class_order = order; }
  auto set_enable_clock_gate_resize(bool enable) -> void { _enable_clock_gate_resize = enable; }
  auto set_sink_latency_file(const std::string& file) -> void { _sink_latency_file = file; }
  auto set_sink_latency_offsets_ns(std::unordered_map<std::string, double> offsets) -> void
  {
    _sink_latency_offsets_ns = std::move(offsets);
    _max_sink_latency_offset_ns = 0.0;
    for (const auto& [pin, offset] : _sink_latency_offsets_ns) {
      if (std::isfinite(offset)) {
        _max_sink_latency_offset_ns = std::max(_max_sink_latency_offset_ns, offset);
      }
    }
  }

  // file
  auto set_work_dir(const std::string& work_dir) -> void { _work_dir = work_dir; }
  auto set_log_file(const std::string& file) -> void { _log_file = file; }
  auto set_visualization_dir(const std::string& dir) -> void { _visualization_dir = dir; }
  auto set_statistics_dir(const std::string& dir) -> void { _statistics_dir = dir; }
  auto set_captab_file(const std::string& path) -> void { _captab_file = path; }
  auto set_itf_file(const std::string& path) -> void { _itf_file = path; }
  auto set_layer_map_file(const std::string& path) -> void { _layer_map_file = path; }
  auto set_rc_corner(const std::string& corner) -> void { _rc_corner = corner; }
  auto set_rc_temperature_c(double temperature_c) -> void { _rc_temperature_c = temperature_c; }

  // parse from json file
  auto parse(const std::string& json_file) -> bool;

 private:
  // Check the externally configurable values against their feasible ranges, warn and
  // fall back for any that is outside. A configured value must reach here unchanged,
  // so setters store what they are given.
  auto SanitizeExposedValues() -> void;

  // algorithm
  double _skew_bound = 0.0;
  double _max_buf_tran = 0.0;
  double _root_input_slew = 0.0;
  double _max_sink_tran = 0.0;
  std::optional<double> _sdc_max_transition_ns = std::nullopt;
  std::optional<double> _sdc_max_cap_pf = std::nullopt;
  std::map<std::string, double> _sdc_clock_transition_ns;
  double _max_cap = 0.0;
  bool _has_max_buf_tran = false;
  bool _has_max_cap = false;
  // Set whenever a fanout budget was supplied, by the configuration or by SDC, so
  // the built-in default stays distinguishable from a deliberate 32.
  bool _has_max_fanout = false;
  double _wire_width = 0.0;
  unsigned _max_fanout = 32;
  std::vector<unsigned> _routing_layers;
  std::vector<std::string> _buffer_types;
  std::vector<std::string> _clock_buffer_types;
  std::vector<std::string> _clock_inverter_types;
  std::vector<std::string> _clock_gate_types;
  std::vector<std::string> _vt_class_order;
  bool _enable_clock_gate_resize = true;

  // file
  std::string _work_dir = "./result/cts";
  std::string _log_file = "./result/cts/cts.log";
  std::string _visualization_dir = "./result/cts/visualization";
  std::string _statistics_dir = "./result/cts/statistics";
  std::string _sink_latency_file;
  std::unordered_map<std::string, double> _sink_latency_offsets_ns;
  double _max_sink_latency_offset_ns = 0.0;

  std::string _last_error;
  std::vector<std::string> _warnings;
  std::string _captab_file;
  std::string _itf_file;
  std::string _layer_map_file;
  std::string _rc_corner = "typ";
  std::optional<double> _rc_temperature_c;
};

}  // namespace icts

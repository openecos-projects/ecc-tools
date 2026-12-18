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
#include <map>
#include <optional>
#include <set>
#include <string>
#include <tuple>
#include <utility>

#include "common/AnalysisType.hpp"
#include "common/TransType.hpp"
#include "graph/ArcType.hpp"
#include "liberty/LibertyArcId.hpp"

namespace ista {

class Arc
{
 public:
  Arc() = default;
  ~Arc() = default;
  // getter
  bool rcFailed(AnalysisType mode, TransType edge) const { return _rc_failures.contains({mode, edge}); }
  // A failed crossing cannot establish a reliable bound in either analysis.
  bool rcNonbounding() const { return !_rc_failures.empty(); }
  void setRcFailed(AnalysisType mode, TransType edge) { _rc_failures.insert({mode, edge}); }
  void clearRcFailures() { _rc_failures.clear(); }
  void clearRcObservations()
  {
    clearRcFailures();
    _rc_applied = _rc_fallback = 0;
  }
  void recordRcUse(AnalysisType mode, TransType edge, bool applied) { (applied ? _rc_applied : _rc_fallback) |= rcLane(mode, edge); }
  bool rcApplied(AnalysisType mode, TransType edge) const
  {
    const auto lane = rcLane(mode, edge);
    return (_rc_applied & lane) && !(_rc_fallback & lane) && !rcNonbounding();
  }
  int32_t get_source_vertex_idx() const { return _source_vertex_idx; }
  int32_t get_sink_vertex_idx() const { return _sink_vertex_idx; }
  std::string& get_arc_name() { return _arc_name; }
  std::string& get_source_pin() { return _source_pin; }
  const std::string& get_source_pin() const { return _source_pin; }
  std::string& get_sink_pin() { return _sink_pin; }
  const std::string& get_sink_pin() const { return _sink_pin; }
  std::string& get_owner_name() { return _owner_name; }
  std::string& get_library_source_port() { return _library_source_port; }
  std::string& get_library_sink_port() { return _library_sink_port; }
  ArcType get_type() const { return _type; }
  double get_delay() const { return _delay; }
  double get_delay_max() const { return _delay_max; }
  double get_delay_min() const { return _delay_min; }
  std::map<AnalysisType, std::map<TransType, double>>& get_trans_delay_map() { return _trans_delay_map; }
  std::map<AnalysisType, std::map<TransType, std::map<TransType, double>>>& get_input_output_delay_map() { return _input_output_delay_map; }
  std::map<AnalysisType, std::map<TransType, std::map<TransType, double>>>& get_graph_delay_map() { return _graph_delay_map; }
  std::map<int32_t, std::map<AnalysisType, std::map<TransType, std::map<TransType, double>>>>& get_timing_arc_delay_map() { return _timing_arc_delay_map; }
  std::map<TransType, TransType>& get_trans_type_map() { return _trans_type_map; }
  const std::optional<LibertyArcId>& libertyArcId() const { return _liberty_arc_id; }
  bool get_is_clock_arc() const { return _is_clock_arc; }
  bool get_is_disable_arc() const { return _is_disable_arc || _is_case_analysis_disable; }
  bool get_is_case_analysis_disable() const { return _is_case_analysis_disable; }
  bool get_is_loop_disable() const { return _is_loop_disable; }
  // setter
  void set_source_vertex_idx(int32_t idx) { _source_vertex_idx = idx; }
  void set_sink_vertex_idx(int32_t idx) { _sink_vertex_idx = idx; }
  void set_arc_name(const std::string& arc_name) { _arc_name = arc_name; }
  void set_source_pin(const std::string& source_pin) { _source_pin = source_pin; }
  void set_sink_pin(const std::string& sink_pin) { _sink_pin = sink_pin; }
  void set_owner_name(const std::string& owner_name) { _owner_name = owner_name; }
  void set_library_source_port(const std::string& library_source_port) { _library_source_port = library_source_port; }
  void set_library_sink_port(const std::string& library_sink_port) { _library_sink_port = library_sink_port; }
  void set_type(const ArcType& type) { _type = type; }
  void set_delay(const double delay) { _delay = delay; }
  void set_delay_max(const double delay_max) { _delay_max = delay_max; }
  void set_delay_min(const double delay_min) { _delay_min = delay_min; }
  void set_trans_delay_map(const std::map<AnalysisType, std::map<TransType, double>>& trans_delay_map) { _trans_delay_map = trans_delay_map; }
  void set_input_output_delay_map(const std::map<AnalysisType, std::map<TransType, std::map<TransType, double>>>& input_output_delay_map)
  {
    _input_output_delay_map = input_output_delay_map;
  }
  void set_graph_delay_map(const std::map<AnalysisType, std::map<TransType, std::map<TransType, double>>>& graph_delay_map)
  {
    _graph_delay_map = graph_delay_map;
  }
  void set_timing_arc_delay_map(const std::map<int32_t, std::map<AnalysisType, std::map<TransType, std::map<TransType, double>>>>& timing_arc_delay_map)
  {
    _timing_arc_delay_map = timing_arc_delay_map;
    _timing_arc_delay_fallback_key_set.clear();
  }
  void set_trans_type_map(const std::map<TransType, TransType>& trans_type_map) { _trans_type_map = trans_type_map; }
  void setLibertyArcId(std::optional<LibertyArcId> id) { _liberty_arc_id = std::move(id); }
  void set_is_clock_arc(const bool is_clock_arc) { _is_clock_arc = is_clock_arc; }
  void set_is_disable_arc(const bool is_disable_arc) { _is_disable_arc = is_disable_arc; }
  void set_is_case_analysis_disable(const bool value) { _is_case_analysis_disable = value; }
  void set_is_loop_disable(const bool is_loop_disable) { _is_loop_disable = is_loop_disable; }
  // function
  void update_timing_arc_delay(int32_t timing_arc_idx, AnalysisType analysis_type, TransType input_trans_type, TransType output_trans_type, double delay,
                               bool is_initialization, bool is_zero_slew_probe = false)
  {
    std::tuple<int32_t, AnalysisType, TransType, TransType> fallback_key = std::make_tuple(timing_arc_idx, analysis_type, input_trans_type, output_trans_type);
    auto& analysis_delay_map = _timing_arc_delay_map[timing_arc_idx];
    bool has_delay = analysis_delay_map.count(analysis_type) > 0 && analysis_delay_map[analysis_type].count(input_trans_type) > 0
                     && analysis_delay_map[analysis_type][input_trans_type].count(output_trans_type) > 0;

    if (!has_delay) {
      analysis_delay_map[analysis_type][input_trans_type][output_trans_type] = delay;
      if (is_initialization) {
        _timing_arc_delay_fallback_key_set.insert(fallback_key);
      }
      // A constant cone is resolved in a follow-up sweep, after the tied driver
      // has picked up its own slew. The main sweep evaluates the arc with
      // input_slew == 0, an optimistic probe that the min rule would then keep
      // forever. Record it so the first real-slew evaluation wins. The flag has
      // to be set on the first write only; afterwards has_delay is true and this
      // branch is never reached again.
      if (is_zero_slew_probe) {
        _timing_arc_delay_zero_slew_key_set.insert(fallback_key);
      }
      return;
    }

    bool is_fallback = _timing_arc_delay_fallback_key_set.count(fallback_key) > 0;
    // Replace a zero-slew probe as soon as a real input transition is known,
    // for both min and max, bypassing the monotonic rule either way.
    if (!is_initialization && !is_zero_slew_probe && _timing_arc_delay_zero_slew_key_set.erase(fallback_key) > 0) {
      analysis_delay_map[analysis_type][input_trans_type][output_trans_type] = delay;
      _timing_arc_delay_fallback_key_set.erase(fallback_key);
      return;
    }
    if (!is_initialization && is_fallback) {
      analysis_delay_map[analysis_type][input_trans_type][output_trans_type] = delay;
      _timing_arc_delay_fallback_key_set.erase(fallback_key);
      return;
    }
    if (is_initialization && !is_fallback) {
      return;
    }

    double& cached_delay = analysis_delay_map[analysis_type][input_trans_type][output_trans_type];
    if ((analysis_type == AnalysisType::kMin && delay < cached_delay) || (analysis_type == AnalysisType::kMax && delay > cached_delay)) {
      cached_delay = delay;
    }
  }

 private:
  std::set<std::tuple<int32_t, AnalysisType, TransType, TransType>> _timing_arc_delay_zero_slew_key_set;
  static uint8_t rcLane(AnalysisType mode, TransType edge) { return 1u << ((mode == AnalysisType::kMin ? 2 : 0) + (edge == TransType::kFall ? 1 : 0)); }
  std::set<std::pair<AnalysisType, TransType>> _rc_failures;
  uint8_t _rc_applied = 0;
  uint8_t _rc_fallback = 0;
  int32_t _source_vertex_idx = -1;
  int32_t _sink_vertex_idx = -1;
  std::string _arc_name;
  std::string _source_pin;
  std::string _sink_pin;
  std::string _owner_name;
  std::string _library_source_port;
  std::string _library_sink_port;
  ArcType _type = ArcType::kNone;
  double _delay = 1.0;
  double _delay_max = 1.0;
  double _delay_min = 1.0;
  std::map<AnalysisType, std::map<TransType, double>> _trans_delay_map;
  std::map<AnalysisType, std::map<TransType, std::map<TransType, double>>> _input_output_delay_map;
  std::map<AnalysisType, std::map<TransType, std::map<TransType, double>>> _graph_delay_map;
  std::map<int32_t, std::map<AnalysisType, std::map<TransType, std::map<TransType, double>>>> _timing_arc_delay_map;
  std::set<std::tuple<int32_t, AnalysisType, TransType, TransType>> _timing_arc_delay_fallback_key_set;
  std::map<TransType, TransType> _trans_type_map;
  std::optional<LibertyArcId> _liberty_arc_id;
  bool _is_clock_arc = false;
  bool _is_disable_arc = false;
  bool _is_case_analysis_disable = false;
  bool _is_loop_disable = false;
};

}  // namespace ista

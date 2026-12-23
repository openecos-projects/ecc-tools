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
#include <vector>

#include "common/AnalysisType.hpp"
#include "common/StringTable.hpp"
#include "common/TimingValues.hpp"
#include "common/TransType.hpp"
#include "graph/ArcType.hpp"
#include "liberty/LibertyArcId.hpp"

namespace ista {

class Arc
{
 public:
  Arc() = default;
  Arc(const Arc&) = default;
  Arc& operator=(const Arc&) = default;
  Arc(Arc&&) noexcept = default;
  Arc& operator=(Arc&&) noexcept = default;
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
  std::string get_arc_name(const StringTable& strings) const
  {
    return _derive_arc_name ? get_owner_name(strings) + ":" + get_source_pin(strings) + "->" + get_sink_pin(strings) : strings.get(_arc_name);
  }
  const std::string& get_source_pin(const StringTable& strings) const { return strings.get(_source_pin); }
  bool derivesArcName() const { return _derive_arc_name; }
  StringId explicitArcNameId() const { return _arc_name; }
  StringId get_source_pin_id() const { return _source_pin; }
  const std::string& get_sink_pin(const StringTable& strings) const { return strings.get(_sink_pin); }
  StringId get_sink_pin_id() const { return _sink_pin; }
  const std::string& get_owner_name(const StringTable& strings) const { return strings.get(_owner_name); }
  StringId get_owner_name_id() const { return _owner_name; }
  const std::string& get_library_source_port(const StringTable& strings) const { return strings.get(_library_source_port); }
  StringId get_library_source_port_id() const { return _library_source_port; }
  const std::string& get_library_sink_port(const StringTable& strings) const { return strings.get(_library_sink_port); }
  StringId get_library_sink_port_id() const { return _library_sink_port; }
  ArcType get_type() const { return _type; }
  double get_delay() const { return _delay; }
  double get_delay_max() const { return _delay_max; }
  double get_delay_min() const { return _delay_min; }
  AnalysisEdgeValues& get_trans_delay_map() { return _trans_delay_map; }
  ArcDelayValues& get_input_output_delay_map() { return _input_output_delay_map; }
  ArcDelayValues& get_graph_delay_map() { return _graph_delay_map; }
  std::map<int32_t, TimingArcValues>& get_timing_arc_delay_map() { return _timing_arc_delay_map; }
  TransitionValues& get_trans_type_map() { return _trans_type_map; }
  std::optional<LibertyArcView> libertyArcId(const StringTable& strings) const
  {
    if (!_liberty_arc_id)
      return std::nullopt;
    return LibertyArcView{strings.get(_liberty_arc_id->first), _liberty_arc_id->second};
  }
  bool get_is_clock_arc() const { return _is_clock_arc; }
  bool get_is_disable_arc() const { return _is_disable_arc || _is_case_analysis_disable; }
  bool get_is_case_analysis_disable() const { return _is_case_analysis_disable; }
  bool get_is_loop_disable() const { return _is_loop_disable; }
  // Legal transitions guide waveform propagation. Only a measured or explicitly
  // supplied delay may be used by arrival and required-time propagation.
  void supportLane(AnalysisType mode, TransType input, TransType output) { _supported |= TimingArcValues::bit(mode, input, output); }
  std::optional<double> laneDelay(AnalysisType mode, TransType input, TransType output) const
  {
    for (const auto* values : {&_graph_delay_map, &_input_output_delay_map})
      if (values->contains(mode) && values->at(mode).contains(input) && values->at(mode).at(input).contains(output))
        return values->at(mode).at(input).at(output);
    return std::nullopt;
  }
  std::optional<double> extremeDelay(AnalysisType mode) const
  {
    std::optional<double> result;
    for (auto input : {TransType::kRise, TransType::kFall})
      for (auto output : {TransType::kRise, TransType::kFall})
        if (auto delay = laneDelay(mode, input, output); delay && (!result || (mode == AnalysisType::kMax ? *delay > *result : *delay < *result)))
          result = delay;
    return result;
  }
  std::vector<TransType> outputTransitions(AnalysisType mode, TransType input) const
  {
    std::vector<TransType> result;
    const auto& values = _input_output_delay_map;
    for (auto output : {TransType::kRise, TransType::kFall})
      if ((_supported & TimingArcValues::bit(mode, input, output))
          || (values.contains(mode) && values.at(mode).contains(input) && values.at(mode).at(input).contains(output)))
        result.push_back(output);
    return result;
  }
  void resetDelays()
  {
    clearRcObservations();
    _supported = 0;
    _input_output_delay_map.clear();
    _graph_delay_map.clear();
    _timing_arc_delay_map.clear();
    _trans_delay_map.clear();
    _trans_type_map.clear();
    _delay = _delay_max = _delay_min = 1.;
  }
  // setter
  void set_source_vertex_idx(int32_t idx) { _source_vertex_idx = idx; }
  void set_sink_vertex_idx(int32_t idx) { _sink_vertex_idx = idx; }
  void set_arc_name(StringTable& strings, std::string_view arc_name)
  {
    _arc_name = strings.intern(arc_name);
    _derive_arc_name = false;
  }
  void deriveArcName()
  {
    _derive_arc_name = true;
    _arc_name = {};
  }
  void set_source_pin(StringTable& strings, std::string_view source_pin) { _source_pin = strings.intern(source_pin); }
  void set_sink_pin(StringTable& strings, std::string_view sink_pin) { _sink_pin = strings.intern(sink_pin); }
  void set_owner_name(StringTable& strings, std::string_view owner_name) { _owner_name = strings.intern(owner_name); }
  void set_library_source_port(StringTable& strings, std::string_view library_source_port) { _library_source_port = strings.intern(library_source_port); }
  void set_library_sink_port(StringTable& strings, std::string_view library_sink_port) { _library_sink_port = strings.intern(library_sink_port); }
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
    _timing_arc_delay_map.clear();
    for (const auto& [index, values] : timing_arc_delay_map)
      static_cast<ArcDelayValues&>(_timing_arc_delay_map[index]) = values;
  }
  void set_trans_type_map(const std::map<TransType, TransType>& trans_type_map) { _trans_type_map = trans_type_map; }
  void setLibertyArcId(StringTable& strings, std::optional<LibertyArcId> id)
  {
    if (id)
      _liberty_arc_id = {strings.intern(id->cell), id->index};
    else
      _liberty_arc_id.reset();
  }
  void set_is_clock_arc(const bool is_clock_arc) { _is_clock_arc = is_clock_arc; }
  void set_is_disable_arc(const bool is_disable_arc) { _is_disable_arc = is_disable_arc; }
  void set_is_case_analysis_disable(const bool value) { _is_case_analysis_disable = value; }
  void set_is_loop_disable(const bool is_loop_disable) { _is_loop_disable = is_loop_disable; }
  // function
  void update_timing_arc_delay(int32_t timing_arc_idx, AnalysisType analysis_type, TransType input_trans_type, TransType output_trans_type, double delay,
                               bool is_initialization)
  {
    const auto fallback_bit = TimingArcValues::bit(analysis_type, input_trans_type, output_trans_type);
    auto& analysis_delay_map = _timing_arc_delay_map[timing_arc_idx];
    bool has_delay = analysis_delay_map.count(analysis_type) > 0 && analysis_delay_map[analysis_type].count(input_trans_type) > 0
                     && analysis_delay_map[analysis_type][input_trans_type].count(output_trans_type) > 0;

    if (!has_delay) {
      analysis_delay_map[analysis_type][input_trans_type][output_trans_type] = delay;
      if (is_initialization) {
        analysis_delay_map.initialization |= fallback_bit;
      }
      return;
    }

    bool is_fallback = (analysis_delay_map.initialization & fallback_bit) != 0;
    if (!is_initialization && is_fallback) {
      analysis_delay_map[analysis_type][input_trans_type][output_trans_type] = delay;
      analysis_delay_map.initialization &= ~fallback_bit;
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
  static uint8_t rcLane(AnalysisType mode, TransType edge) { return 1u << ((mode == AnalysisType::kMin ? 2 : 0) + (edge == TransType::kFall ? 1 : 0)); }
  std::set<std::pair<AnalysisType, TransType>> _rc_failures;
  uint8_t _rc_applied = 0;
  uint8_t _rc_fallback = 0;
  int32_t _source_vertex_idx = -1;
  int32_t _sink_vertex_idx = -1;
  StringId _arc_name;
  StringId _source_pin;
  StringId _sink_pin;
  StringId _owner_name;
  StringId _library_source_port;
  StringId _library_sink_port;
  std::uint32_t _supported = 0;
  ArcType _type = ArcType::kNone;
  double _delay = 1.0;
  double _delay_max = 1.0;
  double _delay_min = 1.0;
  AnalysisEdgeValues _trans_delay_map;
  ArcDelayValues _input_output_delay_map;
  ArcDelayValues _graph_delay_map;
  std::map<int32_t, TimingArcValues> _timing_arc_delay_map;
  TransitionValues _trans_type_map;
  std::optional<std::pair<StringId, std::size_t>> _liberty_arc_id;
  bool _derive_arc_name = false;
  bool _is_clock_arc = false;
  bool _is_disable_arc = false;
  bool _is_case_analysis_disable = false;
  bool _is_loop_disable = false;
};

}  // namespace ista

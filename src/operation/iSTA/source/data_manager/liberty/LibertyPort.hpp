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
#include "common/TimingValues.hpp"

#include <map>
#include <optional>
#include <string>

#include "common/AnalysisType.hpp"
#include "common/TransType.hpp"
#include "liberty/LogicExpression.hpp"

namespace ista {

class LibertyPort
{
 public:
  LibertyPort() = default;
  ~LibertyPort() = default;
  // getter
  bool get_has_min_capacitance() const { return _has_min_capacitance; }
  std::string& get_port_name() { return _port_name; }
  int32_t get_declaration_index() const { return _declaration_index; }
  double get_capacitance() const { return _capacitance; }
  bool has_capacitance() const { return _has_capacitance; }
  double get_drive_resistance() const { return _drive_resistance; }
  AnalysisEdgeValues& get_trans_capacitance_map() { return _trans_capacitance_map; }
  LogicExpression& get_function_expression() { return _function_expression; }
  const LogicExpression& get_function_expression() const { return _function_expression; }
  LogicExpression& get_three_state_expression() { return _three_state_expression; }
  const LogicExpression& get_three_state_expression() const { return _three_state_expression; }
  bool get_is_input() const { return _is_input; }
  bool get_is_output() const { return _is_output; }
  bool get_is_clock() const { return _is_clock; }
  double get_fanout_load() const { return _fanout_load; }
  std::optional<double>& get_max_fanout() { return _max_fanout; }
  const std::optional<double>& get_max_fanout() const { return _max_fanout; }
  std::optional<double>& get_max_capacitance() { return _max_capacitance; }
  const std::optional<double>& get_max_capacitance() const { return _max_capacitance; }
  std::optional<double>& get_max_transition() { return _max_transition; }
  const std::optional<double>& get_max_transition() const { return _max_transition; }
  // setter
  void set_has_min_capacitance(bool v) { _has_min_capacitance = v; }
  void set_three_state_expression(const LogicExpression& expression) { _three_state_expression = expression; }
  void set_port_name(const std::string& port_name) { _port_name = port_name; }
  void set_declaration_index(int32_t index) { _declaration_index = index; }
  void set_capacitance(const double capacitance)
  {
    _capacitance = capacitance;
    _has_capacitance = true;
  }
  void set_drive_resistance(const double drive_resistance) { _drive_resistance = drive_resistance; }
  template <typename Values> void set_trans_capacitance_map(const Values& trans_capacitance_map)
  {
    _trans_capacitance_map = trans_capacitance_map;
  }
  void set_function_expression(const LogicExpression& function_expression) { _function_expression = function_expression; }
  void set_is_input(const bool is_input) { _is_input = is_input; }
  void set_is_output(const bool is_output) { _is_output = is_output; }
  void set_is_clock(const bool is_clock) { _is_clock = is_clock; }
  void set_fanout_load(double fanout_load) { _fanout_load = fanout_load; }
  void set_max_fanout(const std::optional<double>& max_fanout) { _max_fanout = max_fanout; }
  void set_max_capacitance(const std::optional<double>& value) { _max_capacitance = value; }
  void set_max_transition(const std::optional<double>& value) { _max_transition = value; }
  // function

 private:
  std::string _port_name;
  int32_t _declaration_index = 0;
  double _capacitance = 0.0;
  double _drive_resistance = 0.0;
  AnalysisEdgeValues _trans_capacitance_map;
  LogicExpression _function_expression;
  LogicExpression _three_state_expression;
  bool _is_input = false;
  bool _is_output = false;
  bool _is_clock = false;
  bool _has_capacitance = false;
  bool _has_min_capacitance = false;
  double _fanout_load = 1.0;
  std::optional<double> _max_fanout;
  std::optional<double> _max_capacitance;
  std::optional<double> _max_transition;
};

}  // namespace ista

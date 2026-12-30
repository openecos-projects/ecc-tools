// ***************************************************************************************
// Copyright (c) 2023-2025 Peng Cheng Laboratory
// Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of
// Sciences Copyright (c) 2023-2025 Beijing Institute of Open Source Chip
//
// iEDA is licensed under Mulan PSL v2.
// You can use this software according to the terms and conditions of the Mulan
// PSL v2. You may obtain a copy of Mulan PSL v2 at:
// http://license.coscl.org.cn/MulanPSL2
//
// THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY
// KIND, EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO
// NON-INFRINGEMENT, MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
//
// See the Mulan PSL v2 for more details.
// ***************************************************************************************
/**
 * @file LibParserCpp.cc
 * @author simin tao (taosm@pcl.ac.cn)
 * @brief The liberty parser C++ API.
 * @version 0.1
 * @date 2023-10-13
 *
 */
#include "LibParserCpp.hh"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <limits>
#include <memory>
#include <optional>
#include <regex>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "CppLibertyDriver.hh"
#include "Lib.hh"
#include "LibParserStateTable.hh"
#include "utility/logger/Logger.hpp"
namespace idb {
LibertyReader::LibertyReader(const char* file_name) : _file_name(file_name == nullptr ? "" : file_name)
{
}
LibertyReader::~LibertyReader()
{
  if (_lib_file != nullptr) {
    liberty_free_lib_group(_lib_file);
    _lib_file = nullptr;
  }
}
LibertyReader::LibertyReader(LibertyReader&& other) noexcept
    : _lib_file(std::exchange(other._lib_file, nullptr)),
      _build_cells(std::move(other._build_cells)),
      _file_name(std::move(other._file_name)),
      _library_builder(std::move(other._library_builder))
{
}
LibertyReader& LibertyReader::operator=(LibertyReader&& rhs) noexcept
{
  if (this == &rhs) {
    return *this;
  }
  if (_lib_file != nullptr) {
    liberty_free_lib_group(_lib_file);
  }
  _lib_file = std::exchange(rhs._lib_file, nullptr);
  _build_cells = std::move(rhs._build_cells);
  _file_name = std::move(rhs._file_name);
  _library_builder = std::move(rhs._library_builder);
  return *this;
}
void LibertyReader::set_library_builder(LibBuilder* library_builder)
{
  _library_builder.reset(library_builder);
}
std::unique_ptr<LibLibrary> LibertyReader::takeLib()
{
  if (_library_builder == nullptr) {
    return nullptr;
  }
  auto library = _library_builder->takeLib();
  _library_builder.reset();
  return library;
}
namespace {
double getRawFloatValue(const liberty_ast::LibValue* value)
{
  return value ? value->asFloat() : 0.0;
}
const char* getRawStringValue(const liberty_ast::LibValue* value)
{
  return value ? value->asString() : "";
}
bool isEqual(std::string_view lhs, std::string_view rhs)
{
  return lhs == rhs;
}
bool isNoCaseEqual(std::string_view lhs, std::string_view rhs)
{
  return lhs.size() == rhs.size() && std::equal(lhs.begin(), lhs.end(), rhs.begin(), [](char lhs_char, char rhs_char) {
           return std::tolower(static_cast<unsigned char>(lhs_char)) == std::tolower(static_cast<unsigned char>(rhs_char));
         });
}
bool startsWith(std::string_view str, std::string_view prefix)
{
  return str.starts_with(prefix);
}
std::vector<std::string> splitString(std::string_view str, char delimiter)
{
  std::vector<std::string> result;
  size_t start_idx = 0;
  while (start_idx < str.size()) {
    size_t end_idx = str.find(delimiter, start_idx);
    size_t length = end_idx == std::string_view::npos ? str.size() - start_idx : end_idx - start_idx;
    if (length > 0) {
      result.emplace_back(str.substr(start_idx, length));
    }
    if (end_idx == std::string_view::npos) {
      break;
    }
    start_idx = end_idx + 1;
  }
  return result;
}
std::vector<std::string> matchPattern(const char* str, const std::string& regex_pattern)
{
  std::vector<std::string> result;
  std::cmatch match;
  std::regex_match(str, match, std::regex(regex_pattern));
  for (const std::csub_match& sub_match : match) {
    result.push_back(sub_match.str());
  }
  return result;
}
std::string makeIndexedName(const std::string& name, std::int64_t index)
{
  return name + "[" + std::to_string(index) + "]";
}
void appendDelimitedFloatValues(const char* value, std::vector<double>& values)
{
  if (!value) {
    return;
  }
  const char* segment_begin = value;
  while (true) {
    const char* segment_end = segment_begin;
    while (*segment_end != '\0' && *segment_end != ',') {
      ++segment_end;
    }
    if (segment_end != segment_begin) {
      values.push_back(std::strtod(segment_begin, nullptr));
    }
    if (*segment_end == '\0') {
      return;
    }
    segment_begin = segment_end + 1;
  }
}
std::vector<double> convertRawAxisValues(liberty_ast::LibValueList* attri_values)
{
  std::vector<double> result_values;
  if (!attri_values) {
    return result_values;
  }
  result_values.reserve(attri_values->size());
  for (auto& attri_value : *attri_values) {
    if (!attri_value) {
      continue;
    }
    if (attri_value->isString()) {
      appendDelimitedFloatValues(attri_value->asString(), result_values);
    } else {
      result_values.push_back(attri_value->asFloat());
    }
  }
  return result_values;
}
}  // namespace
/**
 * @brief liberty expr builder.
 *
 */
void LibertyExprBuilder::execute()
{
  if (std::string::npos != _expr_str.find('\\')) {
    // LOG_INFO << "before remove backslash, expr is " << _expr_str;
    // contain backslash, remove backslash.
    std::erase(_expr_str, '\\');
    // LOG_INFO << "after remove backslash, expr is " << _expr_str;
  }
  auto* expr_result = liberty_parse_expr(_expr_str.c_str());
  _result_expr = liberty_convert_expr(expr_result);
}
/**
 * @brief Visit the liberty simple attribute statement.
 *
 * @param attri
 * @return unsigned return 1 if success, else 0
 */
unsigned LibertyReader::visitSimpleAttri(LibertySimpleAttrStmt* attri)
{
  LibBuilder* lib_builder = get_library_builder();
  LibLibrary* current_lib = lib_builder->get_lib();
  LibPort* lib_port = lib_builder->get_port();
  if (!lib_port) {
    lib_port = lib_builder->get_port_bus();
  }
  LibCell* lib_cell = lib_builder->get_cell();
  LibLeakagePower* leakage_power = lib_builder->get_leakage_power();
  LibArc* lib_arc = lib_builder->get_arc();
  LibPowerArc* lib_power_arc = lib_builder->get_power_arc();
  auto* lib_obj = lib_builder->get_obj();
  using Owner = LibBuilder::ArcAttributeOwner;
  const auto attribute_owner = lib_builder->get_arc_attribute_owner();
  double cap_unit_convert = 1.0;  // sta use pf internal
  if (CapacitiveUnit::kFF == current_lib->get_cap_unit()) {
    cap_unit_convert = 0.001;
  }
  double resistance_unit_convert = 1000.0;  // sta use ohm internal
  if (ResistanceUnit::kOHM == current_lib->get_resistance_unit()) {
    resistance_unit_convert = 1.0;
  }
  const char* attri_name = attri->attri_name;
  void* attri_value = const_cast<void*>(attri->attri_value);
  auto convert_string_to_bool = [](const std::string& str) -> bool {
    bool ret;
    std::istringstream(str) >> std::boolalpha >> ret;
    return ret;
  };
  auto is_attri = [attri_name](const char* candidate) { return isEqual(attri_name, candidate); };
  if (is_attri("related_power_pin") || is_attri("related_ground_pin")) {
    auto* value = liberty_convert_string_value(attri_value);
    if (lib_port != nullptr) {
      if (is_attri("related_power_pin")) {
        lib_port->set_related_power_pin(value->value);
      } else {
        lib_port->set_related_ground_pin(value->value);
      }
    }
    liberty_free_string_value(value);
  } else if (is_attri("slew_lower_threshold_pct_rise")) {
    auto* attri_value_handle = liberty_convert_float_value(attri_value);
    double slew_lower_threshold_pct_rise = attri_value_handle->value;
    current_lib->set_slew_lower_threshold_pct_rise(slew_lower_threshold_pct_rise);
    liberty_free_float_value(attri_value_handle);
  } else if (is_attri("slew_upper_threshold_pct_rise")) {
    auto* attri_value_handle = liberty_convert_float_value(attri_value);
    double slew_upper_threshold_pct_rise = attri_value_handle->value;
    current_lib->set_slew_upper_threshold_pct_rise(slew_upper_threshold_pct_rise);
    liberty_free_float_value(attri_value_handle);
  } else if (is_attri("slew_lower_threshold_pct_fall")) {
    auto* attri_value_handle = liberty_convert_float_value(attri_value);
    double slew_lower_threshold_pct_fall = attri_value_handle->value;
    current_lib->set_slew_lower_threshold_pct_fall(slew_lower_threshold_pct_fall);
    liberty_free_float_value(attri_value_handle);
  } else if (is_attri("slew_upper_threshold_pct_fall")) {
    auto* attri_value_handle = liberty_convert_float_value(attri_value);
    double slew_upper_threshold_pct_fall = attri_value_handle->value;
    current_lib->set_slew_upper_threshold_pct_fall(slew_upper_threshold_pct_fall);
    liberty_free_float_value(attri_value_handle);
  } else if (is_attri("input_threshold_pct_rise")) {
    auto* attri_value_handle = liberty_convert_float_value(attri_value);
    double input_threshold_pct_rise = attri_value_handle->value;
    current_lib->set_input_threshold_pct_rise(input_threshold_pct_rise);
    liberty_free_float_value(attri_value_handle);
  } else if (is_attri("output_threshold_pct_rise")) {
    auto* attri_value_handle = liberty_convert_float_value(attri_value);
    double output_threshold_pct_rise = attri_value_handle->value;
    current_lib->set_output_threshold_pct_rise(output_threshold_pct_rise);
    liberty_free_float_value(attri_value_handle);
  } else if (is_attri("input_threshold_pct_fall")) {
    auto* attri_value_handle = liberty_convert_float_value(attri_value);
    double input_threshold_pct_fall = attri_value_handle->value;
    current_lib->set_input_threshold_pct_fall(input_threshold_pct_fall);
    liberty_free_float_value(attri_value_handle);
  } else if (is_attri("output_threshold_pct_fall")) {
    auto* attri_value_handle = liberty_convert_float_value(attri_value);
    double output_threshold_pct_fall = attri_value_handle->value;
    current_lib->set_output_threshold_pct_fall(output_threshold_pct_fall);
    liberty_free_float_value(attri_value_handle);
  } else if (is_attri("slew_derate_from_library")) {
    auto* attri_value_handle = liberty_convert_float_value(attri_value);
    double slew_derate_from_library = attri_value_handle->value;
    current_lib->set_slew_derate_from_library(slew_derate_from_library);
    liberty_free_float_value(attri_value_handle);
  } else if (is_attri("pulling_resistance_unit")) {
    auto* attri_value_handle = liberty_convert_string_value(attri_value);
    const char* pulling_resistance_unit = attri_value_handle->value;
    if (isEqual(pulling_resistance_unit, "1kohm")) {
      current_lib->set_resistance_unit(ResistanceUnit::kkOHM);
    } else if (isEqual(pulling_resistance_unit, "1ohm")) {
      current_lib->set_resistance_unit(ResistanceUnit::kOHM);
    }
    liberty_free_string_value(attri_value_handle);
  } else if (is_attri("comment")) {
    auto* attri_value_handle = liberty_convert_string_value(attri_value);
    current_lib->set_comment(attri_value_handle->value);
    liberty_free_string_value(attri_value_handle);
  } else if (is_attri("simulation")) {
    auto* attri_value_handle = liberty_convert_string_value(attri_value);
    current_lib->set_simulation(convert_string_to_bool(attri_value_handle->value));
    liberty_free_string_value(attri_value_handle);
  } else if (is_attri("time_unit")) {
    auto* attri_value_handle = liberty_convert_string_value(attri_value);
    const char* time_unit = attri_value_handle->value;
    if (isEqual(time_unit, "1fs")) {
      current_lib->set_time_unit(TimeUnit::kFS);
    } else if (isEqual(time_unit, "1ps")) {
      current_lib->set_time_unit(TimeUnit::kPS);
    } else if (isEqual(time_unit, "1ns")) {
      current_lib->set_time_unit(TimeUnit::kNS);
    } else {
      const std::string unsupported = time_unit;
      liberty_free_string_value(attri_value_handle);
      throw std::invalid_argument("unsupported Liberty time_unit: " + unsupported + "; supported units are 1ns, 1ps and 1fs");
    }
    liberty_free_string_value(attri_value_handle);
  } else if (is_attri("current_unit")) {
    auto* attri_value_handle = liberty_convert_string_value(attri_value);
    current_lib->set_current_unit_name(attri_value_handle->value);
    liberty_free_string_value(attri_value_handle);
  } else if (is_attri("voltage_unit")) {
    auto* attri_value_handle = liberty_convert_string_value(attri_value);
    current_lib->set_voltage_unit_name(attri_value_handle->value);
    liberty_free_string_value(attri_value_handle);
  } else if (is_attri("leakage_power_unit")) {
    auto* attri_value_handle = liberty_convert_string_value(attri_value);
    const std::string leakage_power_unit = attri_value_handle->value ? attri_value_handle->value : "";
    liberty_free_string_value(attri_value_handle);

    std::istringstream input(leakage_power_unit);
    double multiplier = 0.0;
    std::string suffix;
    std::string extra;
    if (!(input >> multiplier >> suffix) || (input >> extra) || !std::isfinite(multiplier) || multiplier <= 0.0) {
      throw std::invalid_argument("unsupported Liberty leakage_power_unit: " + leakage_power_unit);
    }

    double unit_mw_scale = 0.0;
    if (isNoCaseEqual(suffix.c_str(), "fw")) {
      unit_mw_scale = 1e-12;
    } else if (isNoCaseEqual(suffix.c_str(), "pw")) {
      unit_mw_scale = 1e-9;
    } else if (isNoCaseEqual(suffix.c_str(), "nw")) {
      unit_mw_scale = 1e-6;
    } else if (isNoCaseEqual(suffix.c_str(), "uw")) {
      unit_mw_scale = 1e-3;
    } else if (isNoCaseEqual(suffix.c_str(), "mw")) {
      unit_mw_scale = 1.0;
    } else if (isNoCaseEqual(suffix.c_str(), "w")) {
      unit_mw_scale = 1e3;
    } else if (isNoCaseEqual(suffix.c_str(), "kw")) {
      unit_mw_scale = 1e6;
    } else {
      throw std::invalid_argument("unsupported Liberty leakage_power_unit: " + leakage_power_unit);
    }

    const double power_unit_mw_scale = multiplier * unit_mw_scale;
    if (!std::isfinite(power_unit_mw_scale) || power_unit_mw_scale <= 0.0) {
      throw std::invalid_argument("unsupported Liberty leakage_power_unit: " + leakage_power_unit);
    }
    current_lib->set_leakage_power_unit(leakage_power_unit);
    current_lib->set_power_unit_mw_scale(power_unit_mw_scale);
  } else if (is_attri("nom_voltage")) {
    auto* attri_value_handle = liberty_convert_float_value(attri_value);
    double nom_voltage = attri_value_handle->value;
    current_lib->set_nom_voltage(nom_voltage);
    liberty_free_float_value(attri_value_handle);
  } else if (is_attri("nom_process")) {
    auto* attri_value_handle = liberty_convert_float_value(attri_value);
    current_lib->set_nom_process(attri_value_handle->value);
    liberty_free_float_value(attri_value_handle);
  } else if (is_attri("nom_temperature")) {
    auto* attri_value_handle = liberty_convert_float_value(attri_value);
    current_lib->set_nom_temperature(attri_value_handle->value);
    liberty_free_float_value(attri_value_handle);
  } else if (is_attri("default_max_transition")) {
    auto* attri_value_handle = liberty_convert_float_value(attri_value);
    double default_max_transition = attri_value_handle->value;
    default_max_transition = current_lib->convert_time_unit_to_ns(default_max_transition);
    current_lib->set_default_max_transition(default_max_transition);
    liberty_free_float_value(attri_value_handle);
  } else if (is_attri("default_max_fanout")) {
    auto* attri_value_handle = liberty_convert_float_value(attri_value);
    double default_max_fanout = attri_value_handle->value;
    current_lib->set_default_max_fanout(default_max_fanout);
    liberty_free_float_value(attri_value_handle);
  } else if (is_attri("direction")) {
    auto* attri_value_handle = liberty_convert_string_value(attri_value);
    const char* port_type = attri_value_handle->value;
    lib_port->set_port_type(port_type);
    liberty_free_string_value(attri_value_handle);
  } else if (is_attri("clock")) {
    auto* attri_value_handle = liberty_convert_string_value(attri_value);
    const char* attri_str = attri_value_handle->value;
    bool is_clock_pin = convert_string_to_bool(attri_str);
    lib_port->set_is_clock_pin(is_clock_pin);
    liberty_free_string_value(attri_value_handle);
  } else if (is_attri("clock_gate_clock_pin")) {
    auto* attri_value_handle = liberty_convert_string_value(attri_value);
    const char* clock_gate_clock_pin = attri_value_handle->value;
    bool clock_gate_clock_pin1 = convert_string_to_bool(clock_gate_clock_pin);
    lib_port->set_clock_gate_clock_pin(clock_gate_clock_pin1);
    liberty_free_string_value(attri_value_handle);
  } else if (is_attri("clock_gate_enable_pin")) {
    auto* attri_value_handle = liberty_convert_string_value(attri_value);
    const char* clock_gate_enable_pin = attri_value_handle->value;
    bool clock_gate_enable_pin1 = convert_string_to_bool(clock_gate_enable_pin);
    lib_port->set_clock_gate_enable_pin(clock_gate_enable_pin1);
    liberty_free_string_value(attri_value_handle);
  } else if (is_attri("clock_gate_test_pin") || is_attri("clock_gate_out_pin")) {
    auto* attri_value_handle = liberty_convert_string_value(attri_value);
    const bool value = convert_string_to_bool(attri_value_handle->value);
    if (is_attri("clock_gate_test_pin")) {
      lib_port->set_clock_gate_test_pin(value);
    } else {
      lib_port->set_clock_gate_out_pin(value);
    }
    liberty_free_string_value(attri_value_handle);
  } else if (is_attri("default_fanout_load")) {
    auto* attri_value_handle = liberty_convert_float_value(attri_value);
    double default_fanout_load_val = attri_value_handle->value;
    current_lib->set_default_fanout_load(default_fanout_load_val);
    liberty_free_float_value(attri_value_handle);
  } else if (is_attri("default_operating_conditions")) {
    auto* attri_value_handle = liberty_convert_string_value(attri_value);
    current_lib->set_default_operating_conditions(attri_value_handle->value);
    liberty_free_string_value(attri_value_handle);
  } else if (is_attri("default_wire_load")) {
    auto* attri_value_handle = liberty_convert_string_value(attri_value);
    const char* default_wire_load = attri_value_handle->value;
    current_lib->set_default_wire_load(default_wire_load);
    liberty_free_string_value(attri_value_handle);
  } else if (is_attri("max_fanout")) {
    auto* attri_value_handle = liberty_convert_float_value(attri_value);
    lib_port->set_max_fanout(attri_value_handle->value);
    liberty_free_float_value(attri_value_handle);
  } else if (is_attri("fanout_load")) {
    auto* attri_value_handle = liberty_convert_float_value(attri_value);
    double fanout_load_val = attri_value_handle->value;
    lib_port->set_fanout_load(fanout_load_val);
    liberty_free_float_value(attri_value_handle);
  } else if (is_attri("capacitance")) {
    auto* attri_value_handle = liberty_convert_float_value(attri_value);
    double cap = attri_value_handle->value;
    cap *= cap_unit_convert;
    if (lib_port) {
      lib_port->set_port_cap(cap);
    } else {
      dynamic_cast<LibWireLoad*>(lib_obj)->set_cap_per_length_unit(cap);
    }
    liberty_free_float_value(attri_value_handle);
  } else if (is_attri("dont_use")) {
    if (lib_cell != nullptr) {
      auto* value = liberty_convert_string_value(attri_value);
      if (isNoCaseEqual(value->value, "true")) {
        lib_cell->set_is_dont_use();
      }
      liberty_free_string_value(value);
    }
  } else if (is_attri("cell_footprint") || is_attri("threshold_voltage_group")) {
    if (lib_cell != nullptr) {
      auto* value = liberty_convert_string_value(attri_value);
      if (is_attri("cell_footprint")) {
        lib_cell->set_cell_footprint(value->value);
      } else {
        lib_cell->set_threshold_voltage_group(value->value);
      }
      liberty_free_string_value(value);
    }
  } else if (is_attri("area")) {
    auto* attri_value_handle = liberty_convert_float_value(attri_value);
    double cell_area = attri_value_handle->value;
    if (lib_cell) {
      lib_cell->set_cell_area(cell_area);
    }
    liberty_free_float_value(attri_value_handle);
  } else if (is_attri("is_macro_cell")) {
    auto* attri_value_handle = liberty_convert_string_value(attri_value);
    const char* is_macro = attri_value_handle->value;
    if (isNoCaseEqual(is_macro, "TRUE")) {
      lib_cell->set_is_macro();
    }
    liberty_free_string_value(attri_value_handle);
  } else if (is_attri("cell_leakage_power")) {
    auto* attri_value_handle = liberty_convert_float_value(attri_value);
    double cell_leakage_power = attri_value_handle->value;
    cell_leakage_power = current_lib->convert_power_unit_to_mw(cell_leakage_power);
    lib_cell->set_cell_leakage_power(cell_leakage_power);
    liberty_free_float_value(attri_value_handle);
  } else if (is_attri("clock_gating_integrated_cell")) {
    auto* attri_value_handle = liberty_convert_string_value(attri_value);
    std::string clock_gating_integrated_cell = attri_value_handle->value;
    lib_cell->set_clock_gating_integrated_cell(clock_gating_integrated_cell);
    lib_cell->set_is_clock_gating_integrated_cell(true);
    liberty_free_string_value(attri_value_handle);
  } else if (is_attri("resistance")) {
    auto* attri_value_handle = liberty_convert_float_value(attri_value);
    double resistance = attri_value_handle->value;
    resistance *= resistance_unit_convert;
    dynamic_cast<LibWireLoad*>(lib_obj)->set_resistance_per_length_unit(resistance);
    liberty_free_float_value(attri_value_handle);
  } else if (is_attri("slope")) {
    auto* attri_value_handle = liberty_convert_float_value(attri_value);
    double slope = attri_value_handle->value;
    dynamic_cast<LibWireLoad*>(lib_obj)->set_slope(slope);
    liberty_free_float_value(attri_value_handle);
  } else if (is_attri("rise_capacitance")) {
    auto* attri_value_handle = liberty_convert_float_value(attri_value);
    double cap = attri_value_handle->value;
    cap *= cap_unit_convert;
    lib_port->set_port_cap(AnalysisMode::kMaxMin, TransType::kRise, cap);
    liberty_free_float_value(attri_value_handle);
  } else if (is_attri("fall_capacitance")) {
    auto* attri_value_handle = liberty_convert_float_value(attri_value);
    double cap = attri_value_handle->value;
    cap *= cap_unit_convert;
    lib_port->set_port_cap(AnalysisMode::kMaxMin, TransType::kFall, cap);
    liberty_free_float_value(attri_value_handle);
  } else if (is_attri("max_capacitance")) {
    auto* attri_value_handle = liberty_convert_float_value(attri_value);
    double max_cap_limit = attri_value_handle->value;
    max_cap_limit *= cap_unit_convert;
    lib_port->set_port_cap_limit(AnalysisMode::kMax, max_cap_limit);
    liberty_free_float_value(attri_value_handle);
  } else if (is_attri("min_capacitance")) {
    auto* attri_value_handle = liberty_convert_float_value(attri_value);
    double min_cap_limit = attri_value_handle->value;
    min_cap_limit *= cap_unit_convert;
    lib_port->set_port_cap_limit(AnalysisMode::kMin, min_cap_limit);
    liberty_free_float_value(attri_value_handle);
  } else if (is_attri("min_period") || is_attri("min_pulse_width_high") || is_attri("min_pulse_width_low")) {
    auto* attri_value_handle = liberty_convert_float_value(attri_value);
    const double value = current_lib->convert_time_unit_to_ns(attri_value_handle->value);
    if (is_attri("min_period")) {
      lib_port->set_min_period(value);
    } else {
      lib_port->set_min_pulse_width(is_attri("min_pulse_width_high") ? TransType::kRise : TransType::kFall, value);
    }
    liberty_free_float_value(attri_value_handle);
  } else if (is_attri("max_transition")) {
    auto* attri_value_handle = liberty_convert_float_value(attri_value);
    double max_slew_limit = attri_value_handle->value;
    max_slew_limit = current_lib->convert_time_unit_to_ns(max_slew_limit);
    lib_port->set_port_slew_limit(AnalysisMode::kMax, max_slew_limit);
    liberty_free_float_value(attri_value_handle);
  } else if (is_attri("min_transition")) {
    auto* attri_value_handle = liberty_convert_float_value(attri_value);
    double min_slew_limit = attri_value_handle->value;
    min_slew_limit = current_lib->convert_time_unit_to_ns(min_slew_limit);
    lib_port->set_port_slew_limit(AnalysisMode::kMin, min_slew_limit);
    liberty_free_float_value(attri_value_handle);
  } else if (applyInternalPortAttribute(lib_port, attri_name, attri_value)) {
  } else if (is_attri("function")) {
    auto* attri_value_handle = liberty_convert_string_value(attri_value);
    const char* expr_str = attri_value_handle->value;
    LibertyExprBuilder expr_builder(expr_str);
    expr_builder.execute();
    auto* func_expr = expr_builder.get_result_expr();
    lib_port->set_func_expr(func_expr);
    lib_port->set_func_expr_str(expr_str);
    liberty_free_string_value(attri_value_handle);
  } else if (is_attri("three_state")) {
    auto* attri_value_handle = liberty_convert_string_value(attri_value);
    lib_port->set_three_state_expr_str(attri_value_handle->value);
    liberty_free_string_value(attri_value_handle);
  } else if (is_attri("related_pin")) {
    auto* attri_value_handle = liberty_convert_string_value(attri_value);
    const char* pin_name = attri_value_handle->value;
    if (attribute_owner == Owner::kTiming) {
      lib_arc->set_src_port(pin_name);
    } else if (attribute_owner == Owner::kInternalPower) {
      lib_power_arc->set_src_port(pin_name);
    }
    liberty_free_string_value(attri_value_handle);
  } else if (is_attri("related_pg_pin")) {
    auto* attri_value_handle = liberty_convert_string_value(attri_value);
    const char* pg_pin_name = attri_value_handle->value;
    if (attribute_owner == Owner::kLeakagePower) {
      leakage_power->set_related_pg_port(pg_pin_name);
    } else if (attribute_owner == Owner::kInternalPower) {
      lib_power_arc->set_related_pg_port(pg_pin_name);
    }
    liberty_free_string_value(attri_value_handle);
  } else if (is_attri("when")) {
    auto* attri_value_handle = liberty_convert_string_value(attri_value);
    const char* when = attri_value_handle->value;
    if (attribute_owner == Owner::kTiming) {
      if (lib_arc) {
        lib_arc->set_when(when);
      }
    } else if (attribute_owner == Owner::kLeakagePower) {
      leakage_power->set_when(when);
    } else if (attribute_owner == Owner::kInternalPower) {
      if (lib_power_arc) {
        lib_power_arc->set_when(when);
      }
    }
    liberty_free_string_value(attri_value_handle);
  } else if (is_attri("sdf_cond")) {
    auto* attri_value_handle = liberty_convert_string_value(attri_value);
    const char* sdf_cond = attri_value_handle->value;
    if (attribute_owner == Owner::kTiming) {
      if (lib_arc) {
        lib_arc->set_sdf_cond(sdf_cond);
      }
    }
    liberty_free_string_value(attri_value_handle);
  } else if (is_attri("value")) {
    if (liberty_is_string_value(attri_value)) {
      auto* attri_value_handle = liberty_convert_string_value(attri_value);
      const char* value = attri_value_handle->value;  // ysxy
      leakage_power->set_value(current_lib->convert_power_unit_to_mw(atof(value)));
      liberty_free_string_value(attri_value_handle);
    } else {
      auto* attri_value_handle = liberty_convert_float_value(attri_value);
      double value = attri_value_handle->value;  // T28
      leakage_power->set_value(current_lib->convert_power_unit_to_mw(value));
      liberty_free_float_value(attri_value_handle);
    }
  } else if (is_attri("timing_sense")) {
    auto* attri_value_handle = liberty_convert_string_value(attri_value);
    const char* timing_sense = attri_value_handle->value;
    lib_arc->set_timing_sense(timing_sense);
    liberty_free_string_value(attri_value_handle);
  } else if (is_attri("timing_type")) {
    auto* attri_value_handle = liberty_convert_string_value(attri_value);
    const char* timing_type = attri_value_handle->value;
    lib_arc->set_timing_type(timing_type);
    liberty_free_string_value(attri_value_handle);
  } else if (is_attri("variable_1")) {
    auto* attri_value_handle = liberty_convert_string_value(attri_value);
    auto* lib_template = lib_obj;
    const char* variable_name = attri_value_handle->value;
    lib_template->set_template_variable1(variable_name);
    liberty_free_string_value(attri_value_handle);
  } else if (is_attri("variable_2")) {
    auto* attri_value_handle = liberty_convert_string_value(attri_value);
    auto* lib_template = lib_obj;
    const char* variable_name = attri_value_handle->value;
    lib_template->set_template_variable2(variable_name);
    liberty_free_string_value(attri_value_handle);
  } else if (is_attri("variable_3")) {
    auto* attri_value_handle = liberty_convert_string_value(attri_value);
    auto* lib_template = lib_obj;
    const char* variable_name = attri_value_handle->value;
    lib_template->set_template_variable3(variable_name);
    liberty_free_string_value(attri_value_handle);
  } else if (is_attri("reference_time")) {
    auto* attri_value_handle = liberty_convert_float_value(attri_value);
    auto* lib_table = dynamic_cast<LibVectorTable*>(lib_obj);
    double ref_time = attri_value_handle->value;
    lib_table->set_ref_time(ref_time);
    liberty_free_float_value(attri_value_handle);
  } else if (is_attri("base_type")) {
    auto* attri_value_handle = liberty_convert_string_value(attri_value);
    std::string base_type = attri_value_handle->value;
    dynamic_cast<LibType*>(lib_obj)->set_base_type(std::move(base_type));
    liberty_free_string_value(attri_value_handle);
  } else if (is_attri("data_type")) {
    auto* attri_value_handle = liberty_convert_string_value(attri_value);
    std::string data_type = attri_value_handle->value;
    dynamic_cast<LibType*>(lib_obj)->set_data_type(std::move(data_type));
    liberty_free_string_value(attri_value_handle);
  } else if (is_attri("bit_width")) {
    auto* value = liberty_convert_float_value(attri_value);
    const double bit_width = value->value;
    liberty_free_float_value(value);
    if (!std::isfinite(bit_width) || std::trunc(bit_width) != bit_width || bit_width < std::numeric_limits<unsigned>::min()
        || bit_width > std::numeric_limits<unsigned>::max()) {
      return 0U;
    }
    dynamic_cast<LibType*>(lib_obj)->set_bit_width(static_cast<unsigned>(bit_width));
  } else if (is_attri("bit_from")) {
    auto* value = liberty_convert_float_value(attri_value);
    const double bit_from = value->value;
    liberty_free_float_value(value);
    if (!std::isfinite(bit_from) || std::trunc(bit_from) != bit_from || bit_from < std::numeric_limits<int>::min()
        || bit_from > std::numeric_limits<int>::max()) {
      return 0U;
    }
    dynamic_cast<LibType*>(lib_obj)->set_bit_from(static_cast<int>(bit_from));
  } else if (is_attri("bit_to")) {
    auto* value = liberty_convert_float_value(attri_value);
    const double bit_to = value->value;
    liberty_free_float_value(value);
    if (!std::isfinite(bit_to) || std::trunc(bit_to) != bit_to || bit_to < std::numeric_limits<int>::min()
        || bit_to > std::numeric_limits<int>::max()) {
      return 0U;
    }
    dynamic_cast<LibType*>(lib_obj)->set_bit_to(static_cast<int>(bit_to));
  } else if (is_attri("bus_type")) {
    auto* attri_value_handle = liberty_convert_string_value(attri_value);
    auto* port_bus = lib_builder->get_port_bus();
    std::string bus_type = attri_value_handle->value;
    auto* lib_type = current_lib->getLibType(bus_type.c_str());
    port_bus->set_bus_type(lib_type);
    liberty_free_string_value(attri_value_handle);
  }
  return 1;
}
/**
 * @brief Visit table axis and values.
 *
 * @param attri
 * @return unsigned
 */
unsigned LibertyReader::visitAxisOrValues(LibertyComplexAttrStmt* attri)
{
  LibBuilder* lib_builder = get_library_builder();
  const char* attri_name = attri->attri_name;
  auto& attribute_values = attri->attri_values;
  /**
  @note the origial value may be quote by string.
   * So we need recover the double value.*/
  auto convert_attri_values = [](auto& attribute_values) -> std::vector<double> {
    auto split_str = [](std::string const& original, char separator) -> std::vector<std::string> {
      std::vector<std::string> results;
      std::string token;
      std::istringstream is(original);
      while (std::getline(is, token, separator)) {
        if (!token.empty()) {
          results.push_back(token);
        }
      }
      return results;
    };
    std::vector<double> result_values;
    void* attri_value;
    FOREACH_LIBERTY_VEC_ELEM(&attribute_values, void, attri_value)
    {
      if (liberty_is_string_value(attri_value)) {
        std::string val = liberty_convert_string_value(attri_value)->value;
        auto str_vec = split_str(val, ',');
        for (auto& str : str_vec) {
          result_values.push_back(std::atof(str.c_str()));
        }
      } else {
        result_values.push_back(liberty_convert_float_value(attri_value)->value);
      }
    }
    return result_values;
  };
  auto* lib_obj = lib_builder->get_obj();
  if (lib_obj) {
    auto result_values = convert_attri_values(attribute_values);
    if (isEqual(attri_name, "values")) {
      auto* lib_table = dynamic_cast<LibTable*>(lib_obj);
      if (!lib_table) {
        ECCLOG.error(ecc::Loc::current(), "Liberty table is null.");
      }
      lib_table->set_value_scale(LibValueScale::kLibrary);
      lib_table->set_table_values(std::move(result_values));
    } else {
      auto liberty_axis = std::make_unique<LibAxis>(attri_name);
      liberty_axis->set_value_scale(LibValueScale::kLibrary);
      liberty_axis->set_axis_values(std::move(result_values));
      lib_obj->addAxis(std::move(liberty_axis));
    }
  }
  return 1;
}
/**
 * @brief Visit the liberty complex attribute statement.
 *
 * @param attri
 * @return unsigned return 1 if success, else 0
 */
unsigned LibertyReader::visitComplexAttri(LibertyComplexAttrStmt* attri)
{
  if (attri != nullptr && isEqual(attri->attri_name, "mode")) {
    if (auto* cell = get_library_builder()->get_cell()) {
      cell->set_unmodeled_resize_semantics();
    }
  }
  const char* attri_name = attri->attri_name;
  LibBuilder* lib_builder = get_library_builder();
  auto* the_lib = lib_builder->get_lib();
  auto* lib_obj = lib_builder->get_obj();
  auto* lib_port = lib_builder->get_port();
  auto& attri_values = attri->attri_values;
  unsigned is_ok = 1;
  void* attri_0 = GetLibertyVecElem<void>(&attri_values, 0);
  void* attri_1 = GetLibertyVecElem<void>(&attri_values, 1);
  double cap_unit_convert = 1.0;  // sta use pf internal
  if (the_lib && CapacitiveUnit::kFF == the_lib->get_cap_unit()) {
    cap_unit_convert = 0.001;
  }
  if (isEqual(attri_name, "voltage_map")) {
    auto* name = liberty_convert_string_value(attri_0);
    auto* voltage = liberty_convert_float_value(attri_1);
    the_lib->get_voltage_map()[name->value] = voltage->value;
    liberty_free_string_value(name);
    liberty_free_float_value(voltage);
  } else if (isEqual(attri_name, "capacitive_load_unit")) {
    if ((liberty_convert_float_value(attri_0)->value == 1.0) && (isNoCaseEqual(liberty_convert_string_value(attri_1)->value, "pf"))) {
      the_lib->set_cap_unit(CapacitiveUnit::kPF);
    } else if (liberty_convert_float_value(attri_0)->value == 1.0 && isNoCaseEqual(liberty_convert_string_value(attri_1)->value, "ff")) {
      the_lib->set_cap_unit(CapacitiveUnit::kFF);
    } else {
      throw std::invalid_argument("unsupported Liberty capacitive_load_unit; supported units are (1,pf) and (1,ff)");
    }
  } else if (isEqual(attri_name, "rise_capacitance_range")) {
    double min_rise_cap = liberty_convert_float_value(attri_0)->value;
    double max_rise_cap = liberty_convert_float_value(attri_1)->value;
    min_rise_cap *= cap_unit_convert;
    max_rise_cap *= cap_unit_convert;
    lib_port->set_port_cap(AnalysisMode::kMin, TransType::kRise, min_rise_cap);
    lib_port->set_port_cap(AnalysisMode::kMax, TransType::kRise, max_rise_cap);
  } else if (isEqual(attri_name, "fall_capacitance_range")) {
    double min_fall_cap = liberty_convert_float_value(attri_0)->value;
    double max_fall_cap = liberty_convert_float_value(attri_1)->value;
    min_fall_cap *= cap_unit_convert;
    max_fall_cap *= cap_unit_convert;
    lib_port->set_port_cap(AnalysisMode::kMin, TransType::kFall, min_fall_cap);
    lib_port->set_port_cap(AnalysisMode::kMax, TransType::kFall, max_fall_cap);
  } else if (isEqual(attri_name, "fanout_length")) {
    if (attri_values.len == 2) {
      double fanout = liberty_convert_float_value(attri_0)->value;
      double length = liberty_convert_float_value(attri_1)->value;
      dynamic_cast<LibWireLoad*>(lib_obj)->add_length_to_map(static_cast<int>(fanout), length);
    } else if (attri_values.len == 1) {
      // this case is fix cx55 issue, such as:
      // fanout_length("1", \
      //  "0");
      char* fanout_length = liberty_convert_string_value(attri_0)->value;
      auto fanout_lenth_vec = splitString(fanout_length, ',');
      if (fanout_lenth_vec.size() != 2) {
        ECCLOG.error(ecc::Loc::current(), "Invalid liberty fanout_length attribute.");
      }
      double fanout = std::atof(fanout_lenth_vec[0].c_str());
      double length = std::atof(fanout_lenth_vec[1].c_str());
      dynamic_cast<LibWireLoad*>(lib_obj)->add_length_to_map(static_cast<int>(fanout), length);
    }
  } else if (isEqual(attri_name, "library_features")) {
    void* attri_value = nullptr;
    FOREACH_LIBERTY_VEC_ELEM(&attri_values, void, attri_value)
    {
      if (liberty_is_string_value(attri_value)) {
        auto* feature_value = liberty_convert_string_value(attri_value);
        the_lib->add_library_feature(feature_value->value);
        liberty_free_string_value(feature_value);
      } else if (liberty_is_float_value(attri_value)) {
        auto* feature_value = liberty_convert_float_value(attri_value);
        the_lib->add_library_feature(std::to_string(feature_value->value));
        liberty_free_float_value(feature_value);
      }
    }
  } else if (startsWith(attri_name, "index") || isEqual(attri_name, "values")) {
    is_ok = visitAxisOrValues(attri);
  } else if (!Lib::isSilentOutput()) {
    static std::atomic<int32_t> unknown_attribute_count = 0;
    if (unknown_attribute_count.fetch_add(1, std::memory_order_relaxed) % 10 == 0) {
      ECCLOG.info(ecc::Loc::current(), "unkown attri name: ", attri_name, " in ", attri->file_name, " line no ", attri->line_no);
    }
  }
  return is_ok;
}
/**
 * @brief Visit group attri for name.
 *
 * @param group
 * @return const char*
 */
const char* LibertyReader::getGroupAttriName(LibertyGroupStmt* group)
{
  auto& attri_values = group->attri_values;
  if (!liberty_is_string_value(attri_values.data)) {
    ECCLOG.error(ecc::Loc::current(), "Liberty group attribute is not a string.");
  }
  auto* lib_name_attri = liberty_convert_string_value(attri_values.data);
  return lib_name_attri->value;
}
/**
 * @brief Visit stmt of the group stmt.
 *
 * @param group
 * @return unsigned
 */
unsigned LibertyReader::visitStmtInGroup(LibertyGroupStmt* group)
{
  unsigned is_ok = 1;
  auto lib_stmts = group->stmts;
  void* lib_stmt;
  FOREACH_LIBERTY_VEC_ELEM(&lib_stmts, void, lib_stmt)
  {
    // simple attri stmt first, we need set attribute.
    if (liberty_is_simple_attri_stmt(lib_stmt)) {
      auto* simple_lib_stmt = liberty_convert_simple_attribute_stmt(lib_stmt);
      is_ok &= visitSimpleAttri(simple_lib_stmt);
      liberty_free_simple_attribute_stmt(simple_lib_stmt);
    }
  }
  // visit complex/group data finally.
  FOREACH_LIBERTY_VEC_ELEM(&lib_stmts, void, lib_stmt)
  {
    if (liberty_is_complex_attri_stmt(lib_stmt)) {
      auto* complex_lib_stmt = liberty_convert_complex_attribute_stmt(lib_stmt);
      is_ok &= visitComplexAttri(complex_lib_stmt);
      liberty_free_complex_attribute_stmt(complex_lib_stmt);
    } else if (liberty_is_group_stmt(lib_stmt)) {
      // group stmt.
      auto* group_lib_stmt = liberty_convert_group_stmt(lib_stmt);
      is_ok &= visitGroup(group_lib_stmt);
      liberty_free_group_stmt(group_lib_stmt);
    }
  }
  return is_ok;
}
unsigned LibertyReader::visitSimpleAttri(liberty_ast::LibSimpleAttribute* attri)
{
  if (!attri) {
    return 0;
  }
  void* value_slot = attri->getFirstValue();
  LibertySimpleAttrStmt simple_attri{};
  simple_attri.file_name = const_cast<char*>(attri->getSourceFile());
  simple_attri.line_no = static_cast<uintptr_t>(attri->getSourceLine());
  simple_attri.attri_name = const_cast<char*>(attri->getName());
  simple_attri.attri_value = &value_slot;
  return visitSimpleAttri(&simple_attri);
}
unsigned LibertyReader::visitVariable(liberty_ast::LibVarDecl* var_decl)
{
  if (!var_decl) {
    return 0;
  }
  liberty_ast::LibFloatValue var_value(var_decl->getValue());
  void* value_slot = &var_value;
  LibertySimpleAttrStmt simple_attri{};
  simple_attri.file_name = const_cast<char*>(var_decl->getSourceFile());
  simple_attri.line_no = static_cast<uintptr_t>(var_decl->getSourceLine());
  simple_attri.attri_name = const_cast<char*>(var_decl->getVarName());
  simple_attri.attri_value = &value_slot;
  return visitSimpleAttri(&simple_attri);
}
unsigned LibertyReader::visitAxisOrValues(liberty_ast::LibComplexAttribute* attri)
{
  LibBuilder* lib_builder = get_library_builder();

  const char* attri_name = attri->getName();
  auto* lib_obj = lib_builder->get_obj();
  if (lib_obj) {
    auto result_values = convertRawAxisValues(attri->getAllValues());

    if (isEqual(attri_name, "values")) {
      auto* lib_table = dynamic_cast<LibTable*>(lib_obj);
      if (!lib_table) {
        ECCLOG.error(ecc::Loc::current(), "Liberty table is null.");
      }
      lib_table->set_value_scale(LibValueScale::kLibrary);
      lib_table->set_table_values(std::move(result_values));
    } else {
      auto liberty_axis = std::make_unique<LibAxis>(attri_name);
      liberty_axis->set_value_scale(LibValueScale::kLibrary);
      liberty_axis->set_axis_values(std::move(result_values));
      lib_obj->addAxis(std::move(liberty_axis));
    }
  }

  return 1;
}

unsigned LibertyReader::visitComplexAttri(liberty_ast::LibComplexAttribute* attri)
{
  if (attri != nullptr && isEqual(attri->getName(), "mode")) {
    if (auto* cell = get_library_builder()->get_cell()) {
      cell->set_unmodeled_resize_semantics();
    }
  }
  const char* attri_name = attri->getName();
  LibBuilder* lib_builder = get_library_builder();
  auto* the_lib = lib_builder->get_lib();
  auto* lib_obj = lib_builder->get_obj();
  auto* lib_port = lib_builder->get_port();

  auto* attri_values = attri->getAllValues();
  liberty_ast::LibValue* attri_0 = attri_values && attri_values->size() > 0 ? (*attri_values)[0].get() : nullptr;
  liberty_ast::LibValue* attri_1 = attri_values && attri_values->size() > 1 ? (*attri_values)[1].get() : nullptr;

  unsigned is_ok = 1;

  double cap_unit_convert = 1.0;  // sta use pf internal
  if (the_lib && CapacitiveUnit::kFF == the_lib->get_cap_unit()) {
    cap_unit_convert = 0.001;
  }

  if (isEqual(attri_name, "voltage_map")) {
    if (!attri_0 || !attri_0->isString() || !attri_1 || !attri_1->isFloat()) {
      throw std::invalid_argument("voltage_map requires a name and a voltage");
    }
    the_lib->get_voltage_map()[getRawStringValue(attri_0)] = getRawFloatValue(attri_1);
  } else if (isEqual(attri_name, "capacitive_load_unit")) {
    if ((getRawFloatValue(attri_0) == 1.0) && (isNoCaseEqual(getRawStringValue(attri_1), "pf"))) {
      the_lib->set_cap_unit(CapacitiveUnit::kPF);
    } else if (getRawFloatValue(attri_0) == 1.0 && isNoCaseEqual(getRawStringValue(attri_1), "ff")) {
      the_lib->set_cap_unit(CapacitiveUnit::kFF);
    } else {
      throw std::invalid_argument("unsupported Liberty capacitive_load_unit; supported units are (1,pf) and (1,ff)");
    }
  } else if (isEqual(attri_name, "rise_capacitance_range")) {
    double min_rise_cap = getRawFloatValue(attri_0);
    double max_rise_cap = getRawFloatValue(attri_1);
    min_rise_cap *= cap_unit_convert;
    max_rise_cap *= cap_unit_convert;

    lib_port->set_port_cap(AnalysisMode::kMin, TransType::kRise, min_rise_cap);
    lib_port->set_port_cap(AnalysisMode::kMax, TransType::kRise, max_rise_cap);
  } else if (isEqual(attri_name, "fall_capacitance_range")) {
    double min_fall_cap = getRawFloatValue(attri_0);
    double max_fall_cap = getRawFloatValue(attri_1);
    min_fall_cap *= cap_unit_convert;
    max_fall_cap *= cap_unit_convert;

    lib_port->set_port_cap(AnalysisMode::kMin, TransType::kFall, min_fall_cap);
    lib_port->set_port_cap(AnalysisMode::kMax, TransType::kFall, max_fall_cap);
  } else if (isEqual(attri_name, "fanout_length")) {
    if (attri_values && attri_values->size() == 2) {
      double fanout = getRawFloatValue(attri_0);
      double length = getRawFloatValue(attri_1);
      dynamic_cast<LibWireLoad*>(lib_obj)->add_length_to_map(static_cast<int>(fanout), length);
    } else if (attri_values && attri_values->size() == 1) {
      auto fanout_lenth_vec = splitString(getRawStringValue(attri_0), ',');
      if (fanout_lenth_vec.size() != 2) {
        ECCLOG.error(ecc::Loc::current(), "Invalid liberty fanout_length attribute.");
      }

      double fanout = std::atof(fanout_lenth_vec[0].c_str());
      double length = std::atof(fanout_lenth_vec[1].c_str());

      dynamic_cast<LibWireLoad*>(lib_obj)->add_length_to_map(static_cast<int>(fanout), length);
    }
  } else if (isEqual(attri_name, "library_features")) {
    if (attri_values) {
      for (auto& attri_value : *attri_values) {
        if (attri_value->isString()) {
          the_lib->add_library_feature(attri_value->asString());
        } else if (attri_value->isFloat()) {
          the_lib->add_library_feature(std::to_string(attri_value->asFloat()));
        }
      }
    }
  } else if (startsWith(attri_name, "index") || isEqual(attri_name, "values")) {
    is_ok = visitAxisOrValues(attri);
  } else if (!Lib::isSilentOutput()) {
    static std::atomic<int32_t> unknown_attribute_count = 0;
    if (unknown_attribute_count.fetch_add(1, std::memory_order_relaxed) % 10 == 0) {
      ECCLOG.info(ecc::Loc::current(), "unkown attri name: ", attri_name, " in ", attri->getSourceFile(), " line no ",
                  attri->getSourceLine());
    }
  }
  return is_ok;
}

unsigned LibertyReader::visitStmtInGroup(liberty_ast::LibGroup* group)
{
  unsigned is_ok = 1;

  for (auto* lib_stmt : group->getStatements()) {
    if (lib_stmt->isSimpleAttr()) {
      is_ok &= visitSimpleAttri(static_cast<liberty_ast::LibSimpleAttribute*>(lib_stmt));
    } else if (lib_stmt->isVariable()) {
      is_ok &= visitVariable(static_cast<liberty_ast::LibVarDecl*>(lib_stmt));
    }
  }

  for (auto* lib_stmt : group->getStatements()) {
    if (lib_stmt->isComplexAttr()) {
      is_ok &= visitComplexAttri(static_cast<liberty_ast::LibComplexAttribute*>(lib_stmt));
    } else if (lib_stmt->isGroup()) {
      is_ok &= visitGroup(static_cast<liberty_ast::LibGroup*>(lib_stmt));
    }
  }

  return is_ok;
}

/**
 * @brief Visit library group stmt.
 *
 * @param group
 * @return unsigned
 */
unsigned LibertyReader::visitLibrary(LibertyGroupStmt* group)
{
  const char* lib_name = getGroupAttriName(group);

  auto* library_builder = new LibBuilder(lib_name);
  set_library_builder(library_builder);

  auto* curr_lib = library_builder->get_lib();
  curr_lib->set_file_name(group->file_name);

  unsigned is_ok = visitStmtInGroup(group);

  return 1;
}

/**
 * @brief Visit the wire load group stmt.
 *
 * @param group
 * @return unsigned
 */
unsigned LibertyReader::visitWireLoad(LibertyGroupStmt* group)
{
  LibBuilder* lib_builder = get_library_builder();
  LibLibrary* lib = lib_builder->get_lib();

  const char* wire_load_name = getGroupAttriName(group);
  auto wire_load = std::make_unique<LibWireLoad>(wire_load_name);
  lib_builder->set_obj(wire_load.get());

  unsigned is_ok = visitStmtInGroup(group);

  lib->addWireLoad(std::move(wire_load));
  lib_builder->set_obj(nullptr);
  return is_ok;
}

/**
 * @brief Visit the lut table template group.
 *
 * @param group
 * @return unsigned
 */
unsigned LibertyReader::visitLuTableTemplate(LibertyGroupStmt* group)
{
  LibBuilder* lib_builder = get_library_builder();
  LibLibrary* lib = lib_builder->get_lib();

  const char* template_name = getGroupAttriName(group);
  auto lut_table_template = std::make_unique<LibLutTableTemplate>(template_name);

  lib_builder->set_port(nullptr);
  lib_builder->set_obj(lut_table_template.get());

  unsigned is_ok = visitStmtInGroup(group);

  lib->addLutTemplate(std::move(lut_table_template));

  lib_builder->set_obj(nullptr);

  return is_ok;
}

/**
 * @brief Visit the type of lib.
 *
 * @param group
 * @return unsigned
 */
unsigned LibertyReader::visitType(LibertyGroupStmt* group)
{
  LibBuilder* lib_builder = get_library_builder();
  LibLibrary* lib = lib_builder->get_lib();

  const char* type_name = getGroupAttriName(group);
  auto lib_type = std::make_unique<LibType>(type_name);

  lib_builder->set_port(nullptr);
  lib_builder->set_obj(lib_type.get());

  unsigned is_ok = visitStmtInGroup(group);

  lib->addLibType(std::move(lib_type));

  lib_builder->set_obj(nullptr);

  return is_ok;
}

/**
 * @brief Visit output current template.
 *
 * @param group
 * @return unsigned
 */
unsigned LibertyReader::visitOutputCurrentTemplate(LibertyGroupStmt* group)
{
  LibBuilder* lib_builder = get_library_builder();
  LibLibrary* lib = lib_builder->get_lib();

  const char* template_name = getGroupAttriName(group);
  auto current_table_template = std::make_unique<LibCurrentTemplate>(template_name);

  lib_builder->set_obj(current_table_template.get());

  unsigned is_ok = visitStmtInGroup(group);

  lib->addLutTemplate(std::move(current_table_template));

  lib_builder->set_obj(nullptr);

  return is_ok;
}

/**
 * @brief Visit the cell group.
 *
 * @param group
 * @return unsigned return 1 if success, else 0
 */
unsigned LibertyReader::visitCell(LibertyGroupStmt* group)
{
  LibBuilder* lib_builder = get_library_builder();
  LibLibrary* lib = lib_builder->get_lib();

  const char* cell_name = getGroupAttriName(group);
  lib->registerCellName(cell_name);
  // if not need build, return to speed up.
  if (!isNeedBuild(cell_name)) {
    return 1;
  }

  auto lib_cell = std::make_unique<LibCell>(cell_name, lib);
  lib_builder->set_cell(lib_cell.get());

  unsigned is_ok = visitStmtInGroup(group);

  lib->addLibertyCell(std::move(lib_cell));

  lib_builder->set_obj(nullptr);

  return is_ok;
}

/**
 * @brief Preserve ff/latch state definitions without changing cell timing data.
 *
 * @param group
 * @return unsigned
 */
unsigned LibertyReader::visitSequential(LibertyGroupStmt* group)
{
  LibBuilder* lib_builder = get_library_builder();
  LibCell* lib_cell = lib_builder->get_cell();
  LibSequential sequential;
  const bool state_table = isEqual(group->group_name, "statetable");
  sequential.is_latch = isEqual(group->group_name, "latch");
  void* parameter;
  FOREACH_LIBERTY_VEC_ELEM(&group->attri_values, void, parameter)
  {
    // Ignore an unsupported definition as a whole; do not shift state names.
    if (!liberty_is_string_value(parameter)) {
      if (state_table) {
        lib_cell->set_unmodeled_resize_semantics();
      }
      return 1;
    }
    auto* value = liberty_convert_string_value(parameter);
    sequential.state_variables.emplace_back(value->value);
    liberty_free_string_value(value);
    if (sequential.state_variables.back().empty()) {
      if (state_table) {
        lib_cell->set_unmodeled_resize_semantics();
      }
      return 1;
    }
  }
  if (sequential.state_variables.empty()) {
    if (state_table) {
      lib_cell->set_unmodeled_resize_semantics();
    }
    return 1;
  }
  void* statement;
  FOREACH_LIBERTY_VEC_ELEM(&group->stmts, void, statement)
  {
    if (liberty_is_simple_attri_stmt(statement)) {
      auto* attr = liberty_convert_simple_attribute_stmt(statement);
      void* attri_value = const_cast<void*>(attr->attri_value);
      if (liberty_is_string_value(attri_value)) {
        auto* value = liberty_convert_string_value(attri_value);
        sequential.attributes[attr->attri_name] = value->value;
        liberty_free_string_value(value);
      }
      liberty_free_simple_attribute_stmt(attr);
    }
  }
  if (state_table) {
    return finishStateTable(*lib_cell, sequential);
  }
  lib_cell->addSequential(std::move(sequential));
  return 1;
}

/**
 * @brief Visit leakage power.
 *
 * @param group
 * @return unsigned
 */
unsigned LibertyReader::visitLeakagePower(LibertyGroupStmt* group)
{
  LibBuilder* lib_builder = get_library_builder();
  LibCell* lib_cell = lib_builder->get_cell();

  const auto owner = lib_builder->exchange_arc_attribute_owner(LibBuilder::ArcAttributeOwner::kLeakagePower);
  auto leakage_power = std::make_unique<LibLeakagePower>();
  lib_builder->set_leakage_power(leakage_power.get());
  leakage_power->set_owner_cell(lib_cell);

  unsigned is_ok = visitStmtInGroup(group);

  lib_cell->addLeakagePower(std::move(leakage_power));

  lib_builder->set_obj(nullptr);

  lib_builder->exchange_arc_attribute_owner(owner);
  return is_ok;
}

namespace {

template <typename VisitChildren>
unsigned expandImplicitBus(LibPortBus& bus, LibBuilder& builder, const std::string& file_name, const VisitChildren& visit_children)
{
  const auto* type = bus.get_bus_type();
  const std::int64_t first = type == nullptr ? 0 : type->get_bit_from();
  const std::int64_t last = type == nullptr ? 0 : type->get_bit_to();
  if (type == nullptr || type->get_bit_width() == 0U || std::abs(last - first) + 1 != type->get_bit_width()) {
    ECCLOG.warn(ecc::Loc::current(), "Invalid implicit Liberty bus range for ", bus.get_port_name(), " in ", file_name);
    return 0U;
  }

  const auto step = first <= last ? 1 : -1;
  unsigned result = 1U;
  for (auto index = first; index != last + step; index += step) {
    const auto name = makeIndexedName(bus.get_port_name(), index);
    auto port = std::make_unique<LibPort>(name.c_str());
    port->set_ower_cell(builder.get_cell());
    port->inheritBusAttributes(bus);
    builder.set_port(port.get());
    bus.addlibertyPort(std::move(port));
    result &= visit_children();
  }
  return result;
}

}  // namespace

/**
 * @brief Visit the bus pin.
 *
 * @param group
 * @return unsigned
 */
unsigned LibertyReader::visitBus(LibertyGroupStmt* group)
{
  LibBuilder* lib_builder = get_library_builder();
  LibCell* cell = lib_builder->get_cell();
  LibPort* previous_port = lib_builder->get_port();
  LibPortBus* previous_bus = lib_builder->get_port_bus();

  const char* bus_port_name = getGroupAttriName(group);
  auto lib_port_bus = std::make_unique<LibPortBus>(bus_port_name);
  lib_port_bus->set_ower_cell(cell);
  lib_builder->set_port_bus(lib_port_bus.get());
  lib_builder->set_port(lib_port_bus.get());
  auto* bus = lib_port_bus.get();
  cell->addLibertyPortBus(std::move(lib_port_bus));

  auto statements = group->stmts;
  void* stmt;
  bool explicit_pins = false;
  FOREACH_LIBERTY_VEC_ELEM(&statements, void, stmt)
  {
    if (liberty_is_group_stmt(stmt)) {
      auto* child = liberty_convert_group_stmt(stmt);
      explicit_pins |= isEqual(child->group_name, "pin");
      liberty_free_group_stmt(child);
    }
  }

  unsigned is_ok = 1U;
  if (explicit_pins) {
    is_ok = visitStmtInGroup(group);
  } else {
    FOREACH_LIBERTY_VEC_ELEM(&statements, void, stmt)
    {
      if (liberty_is_simple_attri_stmt(stmt)) {
        auto* attribute = liberty_convert_simple_attribute_stmt(stmt);
        is_ok &= visitSimpleAttri(attribute);
        liberty_free_simple_attribute_stmt(attribute);
      }
    }
    FOREACH_LIBERTY_VEC_ELEM(&statements, void, stmt)
    {
      if (liberty_is_complex_attri_stmt(stmt)) {
        auto* attribute = liberty_convert_complex_attribute_stmt(stmt);
        is_ok &= visitComplexAttri(attribute);
        liberty_free_complex_attribute_stmt(attribute);
      }
    }
    is_ok &= expandImplicitBus(*bus, *lib_builder, _file_name, [&] {
      unsigned result = 1U;
      FOREACH_LIBERTY_VEC_ELEM(&statements, void, stmt)
      {
        if (liberty_is_group_stmt(stmt)) {
          auto* child = liberty_convert_group_stmt(stmt);
          result &= visitGroup(child);
          liberty_free_group_stmt(child);
        }
      }
      return result;
    });
  }

  // reset the port bus pointer.
  lib_builder->set_port(previous_port);
  lib_builder->set_port_bus(previous_bus);

  return is_ok;
}

/**
 * @brief Visit the pin group.
 *
 * @param group
 * @return unsigned return 1 if success, else 0
 */
unsigned LibertyReader::visitPin(LibertyGroupStmt* group)
{
  return visitPinGroup(group);
}

template <typename Group>
unsigned LibertyReader::visitPinGroup(Group* group)
{
  LibBuilder* lib_builder = get_library_builder();
  LibCell* cell = lib_builder->get_cell();
  LibPortBus* port_bus = lib_builder->get_port_bus();
  LibPort* previous_port = lib_builder->get_port();
  const char* port_name = getGroupAttriName(group);
  unsigned is_ok = 1;

  auto create_port = [&](const char* name) {
    std::unique_ptr<LibPort> lib_port = std::make_unique<LibPort>(name);
    lib_port->set_ower_cell(cell);
    if (port_bus) {
      lib_port->inheritBusAttributes(*port_bus);
    }
    lib_builder->set_port(lib_port.get());
    if (port_bus) {
      port_bus->addlibertyPort(std::move(lib_port));
    } else {
      cell->addLibertyPort(std::move(lib_port));
    }
    // Every bit owns its attributes and tables, including conditional arcs.
    is_ok &= visitStmtInGroup(group);
  };

  std::vector<std::string> range;
  if (std::string_view(port_name).find('[') != std::string_view::npos) {
    range = matchPattern(port_name, "(.+)\\[(-?\\d+):(-?\\d+)\\]");
  }
  if (range.empty()) {
    create_port(port_name);
  } else {
    int left = std::stoi(range[2]);
    int right = std::stoi(range[3]);
    int step = left <= right ? 1 : -1;
    for (int index = left;; index += step) {
      std::string name = makeIndexedName(range[1], index);
      create_port(name.c_str());
      if (index == right) {
        break;
      }
    }
  }

  lib_builder->set_port(previous_port);
  return is_ok;
}

/**
 * @brief Visit the timing group.
 *
 * @param group
 * @return unsigned return 1 if success, else 0
 */
unsigned LibertyReader::visitTiming(LibertyGroupStmt* group)
{
  LibBuilder* lib_builder = get_library_builder();
  LibPort* lib_port = lib_builder->get_port();
  LibPortBus* lib_port_bus;
  if (!lib_port) {
    lib_port_bus = lib_builder->get_port_bus();
  }
  LibCell* lib_cell = lib_builder->get_cell();
  const auto owner = lib_builder->exchange_arc_attribute_owner(LibBuilder::ArcAttributeOwner::kTiming);
  auto lib_arc = std::make_unique<LibArc>();
  lib_builder->set_arc(lib_arc.get());
  lib_builder->set_table_model(nullptr);  // reset table model.
  lib_port ? lib_arc->set_snk_port(lib_port->get_port_name()) : lib_arc->set_snk_port(lib_port_bus->get_port_name());
  lib_arc->set_owner_cell(lib_cell);

  unsigned is_ok = visitStmtInGroup(group);

  lib_cell->addLibertyArc(std::move(lib_arc));

  lib_builder->exchange_arc_attribute_owner(owner);
  return is_ok;
}

/**
 * @brief Visit the internal power.
 *
 * @param group
 * @return unsigned
 */
unsigned LibertyReader::visitInternalPower(LibertyGroupStmt* group)
{
  LibBuilder* lib_builder = get_library_builder();
  LibPort* lib_port = lib_builder->get_port();
  LibPortBus* lib_port_bus;
  if (!lib_port) {
    lib_port_bus = lib_builder->get_port_bus();
  }
  LibCell* lib_cell = lib_builder->get_cell();
  const auto owner = lib_builder->exchange_arc_attribute_owner(LibBuilder::ArcAttributeOwner::kInternalPower);
  auto lib_power_arc = std::make_unique<LibPowerArc>();
  lib_builder->set_power_arc(lib_power_arc.get());
  lib_builder->set_table_model(nullptr);  // reset table model.
  if (lib_port) {
    lib_power_arc->set_snk_port(lib_port->get_port_name());
  } else if (lib_port_bus) {
    lib_power_arc->set_snk_port(lib_port_bus->get_port_name());
  }

  lib_power_arc->set_owner_cell(lib_cell);

  auto internal_power_info = std::make_unique<LibInternalPowerInfo>();
  internal_power_info->set_file_name(group->file_name);
  internal_power_info->set_line_no(group->line_no);
  lib_power_arc->set_internal_power_info(std::move(internal_power_info));

  unsigned is_ok = 1;
  auto lib_stmts = group->stmts;
  void* lib_stmt;

  // for simple stmt, need first visit set powr arc attribute.
  FOREACH_LIBERTY_VEC_ELEM(&lib_stmts, void, lib_stmt)
  {
    if (liberty_is_simple_attri_stmt(lib_stmt)) {
      // for the power arc attribute.
      auto* simple_lib_stmt = liberty_convert_simple_attribute_stmt(lib_stmt);
      is_ok &= visitSimpleAttri(simple_lib_stmt);
      liberty_free_simple_attribute_stmt(simple_lib_stmt);
    }
  }

  // visit group data finally.
  FOREACH_LIBERTY_VEC_ELEM(&lib_stmts, void, lib_stmt)
  {
    if (liberty_is_group_stmt(lib_stmt)) {
      // for the power data.
      // group stmt.
      auto* group_lib_stmt = liberty_convert_group_stmt(lib_stmt);
      is_ok &= visitGroup(group_lib_stmt);
      liberty_free_group_stmt(group_lib_stmt);
    }
  }

  if (!lib_power_arc->isSrcPortEmpty()) {
    lib_cell->addLibertyPowerArc(std::move(lib_power_arc));
  } else if (lib_power_arc->isSrcPortEmpty() && lib_power_arc->isSnkPortEmpty()) {
    lib_cell->addLibertyPowerArc(std::move(lib_power_arc));  // TODO(to taosimin), for s180, the internal power
                                                             // calculation may be power arc src and snk is empty.
  } else {
    auto& internal_power_info = lib_power_arc->get_internal_power_info();
    lib_port ? lib_port->addInternalPower(std::move(internal_power_info)) : lib_port_bus->addInternalPower(std::move(internal_power_info));
    lib_builder->set_power_arc(nullptr);
  }

  lib_builder->exchange_arc_attribute_owner(owner);
  return is_ok;
}

/**
 * @brief Visit the output current table.
 *
 * @param group
 * @return unsigned
 */
unsigned LibertyReader::visitCurrentTable(LibertyGroupStmt* group)
{
  LibBuilder* lib_builder = get_library_builder();
  auto* lib_model = lib_builder->get_table_model();
  auto* lib_delay_model = dynamic_cast<LibDelayTableModel*>(lib_model);

  const auto* const table_name = group->group_name;
  auto table_type = STR_TO_TABLE_TYPE(table_name);

  auto lib_table = std::make_unique<LibCCSTable>(table_type);
  lib_builder->set_current_table(lib_table.get());

  unsigned is_ok = visitStmtInGroup(group);

  lib_delay_model->addCurrentTable(std::move(lib_table));

  return is_ok;
}

/**
 * @brief Visit the current vector.
 *
 * @param group
 * @return unsigned
 */
unsigned LibertyReader::visitVector(LibertyGroupStmt* group)
{
  LibBuilder* lib_builder = get_library_builder();

  const char* table_template_name = getGroupAttriName(group);
  auto* the_lib = lib_builder->get_lib();
  auto* lut_template = the_lib->getLutTemplate(table_template_name);
  if (!lut_template) {
    ECCLOG.error(ecc::Loc::current(), "not found template ", table_template_name);
  }

  auto* current_table = dynamic_cast<LibCCSTable*>(lib_builder->get_current_table());
  auto table_type = current_table->get_table_type();

  auto lib_table = std::make_unique<LibVectorTable>(table_type, lut_template);
  lib_table->set_file_name(group->file_name);
  lib_table->set_line_no(group->line_no);

  lib_builder->set_obj(lib_table.get());

  current_table->addTable(std::move(lib_table));

  unsigned is_ok = visitStmtInGroup(group);

  lib_builder->set_obj(nullptr);

  return is_ok;
}

/**
 * @brief Visit the timing table group.
 *
 * @param group
 * @return unsigned
 */
unsigned LibertyReader::visitTable(LibertyGroupStmt* group)
{
  LibBuilder* lib_builder = get_library_builder();

  const auto* const table_name = group->group_name;
  auto table_type = STR_TO_TABLE_TYPE(table_name);
  auto* lib_arc = lib_builder->get_arc();
  auto* lib_model = lib_builder->get_table_model();
  std::unique_ptr<LibTableModel> table_model;

  if (!lib_model) {
    if (lib_arc->isCheckTableArc()) {
      table_model = std::make_unique<LibCheckTableModel>();
    } else {
      table_model = std::make_unique<LibDelayTableModel>();
    }

    table_model->set_file_name(group->file_name);
    table_model->set_line_no(group->line_no);

    lib_builder->set_table_model(table_model.get());
    lib_model = lib_builder->get_table_model();
    lib_arc->set_table_model(std::move(table_model));
  }

  const char* table_template_name = getGroupAttriName(group);
  auto* the_lib = lib_builder->get_lib();
  auto* lut_template = the_lib->getLutTemplate(table_template_name);
  // LOG_FATAL_IF(!lut_template) << "not found template " <<
  // table_template_name;

  auto lib_table = std::make_unique<LibTable>(table_type, lut_template);
  lib_table->set_file_name(group->file_name);
  lib_table->set_line_no(group->line_no);

  lib_builder->set_table(lib_table.get());

  lib_model->addTable(std::move(lib_table));

  unsigned is_ok = visitStmtInGroup(group);
  return is_ok;
}

/**
 * @brief Visit the power table group.
 *
 * @param group
 * @return unsigned
 */
unsigned LibertyReader::visitPowerTable(LibertyGroupStmt* group)
{
  LibBuilder* lib_builder = get_library_builder();

  const auto* const table_name = group->group_name;
  auto table_type = STR_TO_TABLE_TYPE(table_name);
  auto* lib_power_arc = lib_builder->get_power_arc();
  auto* lib_port = lib_builder->get_port();

  auto* lib_model = lib_builder->get_table_model();
  std::unique_ptr<LibTableModel> table_model;

  if (!lib_model) {
    table_model = std::make_unique<LibPowerTableModel>();

    lib_builder->set_table_model(table_model.get());
    lib_model = lib_builder->get_table_model();
    lib_power_arc->set_power_table_model(std::move(table_model));
  }

  const char* table_template_name = getGroupAttriName(group);
  auto* the_lib = lib_builder->get_lib();
  auto* lut_template = the_lib->getLutTemplate(table_template_name);
  // LOG_FATAL_IF(!lut_template) << "not found template " <<
  // table_template_name;

  auto lib_table = std::make_unique<LibTable>(table_type, lut_template);
  lib_table->set_file_name(group->file_name);
  lib_table->set_line_no(group->line_no);

  lib_builder->set_table(lib_table.get());

  // power_lib_model->addTable
  lib_model->addTable(std::move(lib_table));

  unsigned is_ok = visitStmtInGroup(group);

  return is_ok;
}

/**
 * @brief Visit the liberty group stmt to build liberty data.
 *
 * @param group
 * @return unsigned
 */
unsigned LibertyReader::visitGroup(LibertyGroupStmt* group)
{
  unsigned is_ok = 1;
  const char* group_name = group->group_name;

  static const std::set<std::string> table_names
      = {"cell_rise",       "cell_fall",      "rise_transition", "fall_transition",  "rise_constraint",
         "fall_constraint", "retaining_rise", "retaining_fall",  "retain_rise_slew", "retain_fall_slew"};
  static const std::set<std::string> power_table_names = {"rise_power", "fall_power"};

  if (isEqual(group_name, "library")) {
    is_ok = visitLibrary(group);
  } else if (isEqual(group_name, "wire_load")) {
    is_ok = visitWireLoad(group);
  } else if (isEqual(group_name, "lu_table_template") || isEqual(group_name, "power_lut_template")) {
    is_ok = visitLuTableTemplate(group);
  } else if (isEqual(group_name, "type")) {
    is_ok = visitType(group);
  } else if (isEqual(group_name, "output_current_template")) {
    is_ok = visitOutputCurrentTemplate(group);
  } else if (isEqual(group_name, "cell")) {
    is_ok = visitCell(group);
  } else if (isEqual(group_name, "ff") || isEqual(group_name, "latch") || isEqual(group_name, "statetable")) {
    is_ok = visitSequential(group);
  } else if (isEqual(group_name, "leakage_power")) {
    is_ok = visitLeakagePower(group);
  } else if (isEqual(group_name, "bus") || isEqual(group_name, "bundle")) {
    is_ok = visitBus(group);
  } else if (isEqual(group_name, "pin")) {
    is_ok = visitPin(group);
  } else if (isEqual(group_name, "pg_pin")) {
    is_ok = visitSupplyPin(group);
  } else if (isEqual(group_name, "ff_bank") || isEqual(group_name, "latch_bank")) {
    if (auto* cell = get_library_builder()->get_cell()) {
      cell->set_unmodeled_resize_semantics();
    }
  } else if (isEqual(group_name, "timing")) {
    is_ok = visitTiming(group);
  } else if (isEqual(group_name, "internal_power")) {
    is_ok = visitInternalPower(group);
  } else if (isEqual(group_name, "output_current_rise") || isEqual(group_name, "output_current_fall")) {
    is_ok = visitCurrentTable(group);
  } else if (isEqual(group_name, "vector")) {
    is_ok = visitVector(group);
  } else if (table_names.contains(group_name)) {
    is_ok = visitTable(group);
  } else if (power_table_names.contains(group_name)) {
    is_ok = visitPowerTable(group);
  } else if (!Lib::isSilentOutput()) {
    static std::atomic<int32_t> unsupported_group_count = 0;
    if (unsupported_group_count.fetch_add(1, std::memory_order_relaxed) % 100000 == 0) {
      ECCLOG.info(ecc::Loc::current(), "group ", group_name, " is not supported.");
    }
  }

  return 1;
}

const char* LibertyReader::getGroupAttriName(liberty_ast::LibGroup* group)
{
  auto* attri_values = group->getParams();
  if (!attri_values || attri_values->empty() || !(*attri_values)[0]->isString()) {
    ECCLOG.error(ecc::Loc::current(), "Liberty group attribute is not a string.");
  }

  return (*attri_values)[0]->asString();
}

unsigned LibertyReader::visitLibrary(liberty_ast::LibGroup* group)
{
  const char* lib_name = getGroupAttriName(group);

  auto* library_builder = new LibBuilder(lib_name);
  set_library_builder(library_builder);

  auto* curr_lib = library_builder->get_lib();
  curr_lib->set_file_name(group->getSourceFile());

  unsigned is_ok = visitStmtInGroup(group);

  return is_ok;
}

unsigned LibertyReader::visitWireLoad(liberty_ast::LibGroup* group)
{
  LibBuilder* lib_builder = get_library_builder();
  LibLibrary* lib = lib_builder->get_lib();

  const char* wire_load_name = getGroupAttriName(group);
  auto wire_load = std::make_unique<LibWireLoad>(wire_load_name);

  lib_builder->set_obj(wire_load.get());

  unsigned is_ok = visitStmtInGroup(group);

  lib->addWireLoad(std::move(wire_load));
  lib_builder->set_obj(nullptr);

  return is_ok;
}

unsigned LibertyReader::visitLuTableTemplate(liberty_ast::LibGroup* group)
{
  LibBuilder* lib_builder = get_library_builder();
  LibLibrary* lib = lib_builder->get_lib();

  const char* template_name = getGroupAttriName(group);
  auto lut_table_template = std::make_unique<LibLutTableTemplate>(template_name);

  lib_builder->set_port(nullptr);
  lib_builder->set_obj(lut_table_template.get());

  unsigned is_ok = visitStmtInGroup(group);

  lib->addLutTemplate(std::move(lut_table_template));

  lib_builder->set_obj(nullptr);

  return is_ok;
}

unsigned LibertyReader::visitType(liberty_ast::LibGroup* group)
{
  LibBuilder* lib_builder = get_library_builder();
  LibLibrary* lib = lib_builder->get_lib();

  const char* type_name = getGroupAttriName(group);
  auto bus_type = std::make_unique<LibType>(type_name);

  lib_builder->set_port(nullptr);
  lib_builder->set_obj(bus_type.get());

  unsigned is_ok = visitStmtInGroup(group);

  lib->addLibType(std::move(bus_type));

  lib_builder->set_obj(nullptr);

  return is_ok;
}

unsigned LibertyReader::visitOutputCurrentTemplate(liberty_ast::LibGroup* group)
{
  LibBuilder* lib_builder = get_library_builder();
  LibLibrary* lib = lib_builder->get_lib();

  const char* template_name = getGroupAttriName(group);
  auto current_table_template = std::make_unique<LibCurrentTemplate>(template_name);

  lib_builder->set_obj(current_table_template.get());

  unsigned is_ok = visitStmtInGroup(group);

  lib->addLutTemplate(std::move(current_table_template));

  lib_builder->set_obj(nullptr);

  return is_ok;
}

unsigned LibertyReader::visitCell(liberty_ast::LibGroup* group)
{
  LibBuilder* lib_builder = get_library_builder();
  LibLibrary* lib = lib_builder->get_lib();

  const char* cell_name = getGroupAttriName(group);
  lib->registerCellName(cell_name);

  if (!isNeedBuild(cell_name)) {
    // Record the cell-level compatibility attributes even when the timing
    // tables are omitted from this Liberty generation.
    LibLibrary::CellHeader header;
    for (const auto& attr : group->getAttributes()) {
      const std::string_view name = attr->getName();
      if (name != "cell_footprint" && name != "threshold_voltage_group" && name != "dont_use") {
        continue;
      }
      const auto* value = attr->getFirstValue();
      if (!attr->isSimple() || value == nullptr || !value->isString()) {
        continue;
      }
      if (name == "cell_footprint") {
        header.footprint = getRawStringValue(value);
      } else if (name == "threshold_voltage_group") {
        header.threshold_voltage_group = getRawStringValue(value);
      } else {
        header.dont_use |= isNoCaseEqual(getRawStringValue(value), "true");
      }
    }
    lib->registerCellHeader(cell_name, std::move(header));
    return 1;
  }

  auto lib_cell = std::make_unique<LibCell>(cell_name, lib);
  lib_builder->set_cell(lib_cell.get());

  unsigned is_ok = visitStmtInGroup(group);

  lib->addLibertyCell(std::move(lib_cell));

  lib_builder->set_obj(nullptr);

  return is_ok;
}

unsigned LibertyReader::visitSequential(liberty_ast::LibGroup* group)
{
  LibBuilder* lib_builder = get_library_builder();
  LibCell* lib_cell = lib_builder->get_cell();
  LibSequential sequential;
  const bool state_table = isEqual(group->getGroupType(), "statetable");
  sequential.is_latch = isEqual(group->getGroupType(), "latch");
  if (auto* parameters = group->getParams()) {
    for (auto& parameter : *parameters) {
      // Ignore an unsupported definition as a whole; do not shift state names.
      if (!parameter || !parameter->isString() || getRawStringValue(parameter.get())[0] == '\0') {
        if (state_table) {
          lib_cell->set_unmodeled_resize_semantics();
        }
        return 1;
      }
      sequential.state_variables.emplace_back(getRawStringValue(parameter.get()));
    }
  }
  if (sequential.state_variables.empty()) {
    if (state_table) {
      lib_cell->set_unmodeled_resize_semantics();
    }
    return 1;
  }
  for (auto* statement : group->getStatements()) {
    if (statement->isSimpleAttr()) {
      auto* attr = static_cast<liberty_ast::LibSimpleAttribute*>(statement);
      auto* value = attr->getFirstValue();
      if (value && value->isString()) {
        sequential.attributes[attr->getName()] = getRawStringValue(value);
      }
    }
  }
  if (state_table) {
    return finishStateTable(*lib_cell, sequential);
  }
  lib_cell->addSequential(std::move(sequential));
  return 1;
}

unsigned LibertyReader::visitLeakagePower(liberty_ast::LibGroup* group)
{
  LibBuilder* lib_builder = get_library_builder();
  LibCell* lib_cell = lib_builder->get_cell();

  const auto owner = lib_builder->exchange_arc_attribute_owner(LibBuilder::ArcAttributeOwner::kLeakagePower);
  auto leakage_power = std::make_unique<LibLeakagePower>();
  lib_builder->set_leakage_power(leakage_power.get());
  leakage_power->set_owner_cell(lib_cell);

  unsigned is_ok = visitStmtInGroup(group);

  lib_cell->addLeakagePower(std::move(leakage_power));

  lib_builder->set_obj(nullptr);

  lib_builder->exchange_arc_attribute_owner(owner);
  return is_ok;
}

unsigned LibertyReader::visitBus(liberty_ast::LibGroup* group)
{
  LibBuilder* lib_builder = get_library_builder();
  LibCell* cell = lib_builder->get_cell();
  LibPort* previous_port = lib_builder->get_port();
  LibPortBus* previous_bus = lib_builder->get_port_bus();

  const char* port_bus_name = getGroupAttriName(group);

  auto port_bus = std::make_unique<LibPortBus>(port_bus_name);
  port_bus->set_ower_cell(cell);
  lib_builder->set_port_bus(port_bus.get());
  lib_builder->set_port(port_bus.get());

  auto* bus = port_bus.get();
  cell->addLibertyPortBus(std::move(port_bus));

  const auto& subgroups = group->getChildGroups();
  const bool explicit_pins = std::ranges::any_of(subgroups, [](const auto& child) { return isEqual(child->getGroupType(), "pin"); });
  unsigned is_ok = 1U;
  if (explicit_pins) {
    is_ok = visitStmtInGroup(group);
  } else {
    for (auto* statement : group->getStatements()) {
      if (statement->isSimpleAttr()) {
        is_ok &= visitSimpleAttri(static_cast<liberty_ast::LibSimpleAttribute*>(statement));
      } else if (statement->isVariable()) {
        is_ok &= visitVariable(static_cast<liberty_ast::LibVarDecl*>(statement));
      }
    }
    for (auto* statement : group->getStatements()) {
      if (statement->isComplexAttr()) {
        is_ok &= visitComplexAttri(static_cast<liberty_ast::LibComplexAttribute*>(statement));
      }
    }
    is_ok &= expandImplicitBus(*bus, *lib_builder, _file_name, [&] {
      unsigned result = 1U;
      for (const auto& child : subgroups) {
        result &= visitGroup(child.get());
      }
      return result;
    });
  }
  // reset the port bus pointer.
  lib_builder->set_port(previous_port);
  lib_builder->set_port_bus(previous_bus);

  return is_ok;
}

unsigned LibertyReader::visitPin(liberty_ast::LibGroup* group)
{
  return visitPinGroup(group);
}

unsigned LibertyReader::visitTiming(liberty_ast::LibGroup* group)
{
  LibBuilder* lib_builder = get_library_builder();
  LibPort* lib_port = lib_builder->get_port();
  LibPortBus* lib_port_bus;
  if (!lib_port) {
    lib_port_bus = lib_builder->get_port_bus();
  }
  LibCell* lib_cell = lib_builder->get_cell();
  const auto owner = lib_builder->exchange_arc_attribute_owner(LibBuilder::ArcAttributeOwner::kTiming);
  auto lib_arc = std::make_unique<LibArc>();
  lib_builder->set_arc(lib_arc.get());
  lib_builder->set_table_model(nullptr);  // reset table model.
  lib_port ? lib_arc->set_snk_port(lib_port->get_port_name()) : lib_arc->set_snk_port(lib_port_bus->get_port_name());
  lib_arc->set_owner_cell(lib_cell);

  unsigned is_ok = visitStmtInGroup(group);

  lib_cell->addLibertyArc(std::move(lib_arc));

  lib_builder->exchange_arc_attribute_owner(owner);
  return is_ok;
}

unsigned LibertyReader::visitInternalPower(liberty_ast::LibGroup* group)
{
  LibBuilder* lib_builder = get_library_builder();
  LibPort* lib_port = lib_builder->get_port();
  LibPortBus* lib_port_bus;
  if (!lib_port) {
    lib_port_bus = lib_builder->get_port_bus();
  }
  LibCell* lib_cell = lib_builder->get_cell();
  const auto owner = lib_builder->exchange_arc_attribute_owner(LibBuilder::ArcAttributeOwner::kInternalPower);
  auto lib_power_arc = std::make_unique<LibPowerArc>();
  lib_builder->set_power_arc(lib_power_arc.get());
  lib_builder->set_table_model(nullptr);  // reset table model.
  if (lib_port) {
    lib_power_arc->set_snk_port(lib_port->get_port_name());
  } else if (lib_port_bus) {
    lib_power_arc->set_snk_port(lib_port_bus->get_port_name());
  }

  lib_power_arc->set_owner_cell(lib_cell);

  auto internal_power_info = std::make_unique<LibInternalPowerInfo>();
  internal_power_info->set_file_name(group->getSourceFile());
  internal_power_info->set_line_no(group->getSourceLine());
  lib_power_arc->set_internal_power_info(std::move(internal_power_info));

  unsigned is_ok = 1;

  for (auto* lib_stmt : group->getStatements()) {
    if (lib_stmt->isSimpleAttr()) {
      is_ok &= visitSimpleAttri(static_cast<liberty_ast::LibSimpleAttribute*>(lib_stmt));
    } else if (lib_stmt->isVariable()) {
      is_ok &= visitVariable(static_cast<liberty_ast::LibVarDecl*>(lib_stmt));
    }
  }

  for (auto* lib_stmt : group->getStatements()) {
    if (lib_stmt->isGroup()) {
      is_ok &= visitGroup(static_cast<liberty_ast::LibGroup*>(lib_stmt));
    }
  }

  if (!lib_power_arc->isSrcPortEmpty()) {
    lib_cell->addLibertyPowerArc(std::move(lib_power_arc));
  } else if (lib_power_arc->isSrcPortEmpty() && lib_power_arc->isSnkPortEmpty()) {
    lib_cell->addLibertyPowerArc(std::move(lib_power_arc));  // TODO(to taosimin), for s180, the internal power
                                                             // calculation may be power arc src and snk is empty.
  } else {
    auto& internal_power_info = lib_power_arc->get_internal_power_info();
    lib_port ? lib_port->addInternalPower(std::move(internal_power_info)) : lib_port_bus->addInternalPower(std::move(internal_power_info));
    lib_builder->set_power_arc(nullptr);
  }

  lib_builder->exchange_arc_attribute_owner(owner);
  return is_ok;
}

unsigned LibertyReader::visitCurrentTable(liberty_ast::LibGroup* group)
{
  LibBuilder* lib_builder = get_library_builder();
  auto* lib_model = lib_builder->get_table_model();
  auto* lib_delay_model = dynamic_cast<LibDelayTableModel*>(lib_model);

  const auto* const table_name = group->getGroupType();
  auto table_type = STR_TO_TABLE_TYPE(table_name);

  auto lib_table = std::make_unique<LibCCSTable>(table_type);
  lib_builder->set_current_table(lib_table.get());

  unsigned is_ok = visitStmtInGroup(group);

  lib_delay_model->addCurrentTable(std::move(lib_table));

  return is_ok;
}

unsigned LibertyReader::visitVector(liberty_ast::LibGroup* group)
{
  LibBuilder* lib_builder = get_library_builder();

  const char* table_template_name = getGroupAttriName(group);
  auto* the_lib = lib_builder->get_lib();
  auto* lut_template = the_lib->getLutTemplate(table_template_name);
  if (!lut_template) {
    ECCLOG.error(ecc::Loc::current(), "not found template ", table_template_name);
  }

  auto* current_table = dynamic_cast<LibCCSTable*>(lib_builder->get_current_table());
  auto table_type = current_table->get_table_type();

  auto lib_table = std::make_unique<LibVectorTable>(table_type, lut_template);
  lib_table->set_file_name(group->getSourceFile());
  lib_table->set_line_no(group->getSourceLine());

  lib_builder->set_obj(lib_table.get());

  current_table->addTable(std::move(lib_table));

  unsigned is_ok = visitStmtInGroup(group);

  lib_builder->set_obj(nullptr);

  return is_ok;
}

unsigned LibertyReader::visitTable(liberty_ast::LibGroup* group)
{
  LibBuilder* lib_builder = get_library_builder();

  const auto* const table_name = group->getGroupType();
  auto table_type = STR_TO_TABLE_TYPE(table_name);
  auto* lib_arc = lib_builder->get_arc();
  auto* lib_model = lib_builder->get_table_model();
  std::unique_ptr<LibTableModel> table_model;

  if (!lib_model) {
    if (lib_arc->isCheckTableArc()) {
      table_model = std::make_unique<LibCheckTableModel>();
    } else {
      table_model = std::make_unique<LibDelayTableModel>();
    }

    table_model->set_file_name(group->getSourceFile());
    table_model->set_line_no(group->getSourceLine());

    lib_builder->set_table_model(table_model.get());
    lib_model = lib_builder->get_table_model();
    lib_arc->set_table_model(std::move(table_model));
  }

  const char* table_template_name = getGroupAttriName(group);
  auto* the_lib = lib_builder->get_lib();
  auto* lut_template = the_lib->getLutTemplate(table_template_name);

  auto lib_table = std::make_unique<LibTable>(table_type, lut_template);
  lib_table->set_file_name(group->getSourceFile());
  lib_table->set_line_no(group->getSourceLine());

  lib_builder->set_table(lib_table.get());

  lib_model->addTable(std::move(lib_table));

  unsigned is_ok = visitStmtInGroup(group);
  return is_ok;
}

unsigned LibertyReader::visitPowerTable(liberty_ast::LibGroup* group)
{
  LibBuilder* lib_builder = get_library_builder();

  const auto* const table_name = group->getGroupType();
  auto table_type = STR_TO_TABLE_TYPE(table_name);
  auto* lib_power_arc = lib_builder->get_power_arc();

  auto* lib_model = lib_builder->get_table_model();
  std::unique_ptr<LibTableModel> table_model;

  if (!lib_model) {
    table_model = std::make_unique<LibPowerTableModel>();

    lib_builder->set_table_model(table_model.get());
    lib_model = lib_builder->get_table_model();
    lib_power_arc->set_power_table_model(std::move(table_model));
  }

  const char* table_template_name = getGroupAttriName(group);
  auto* the_lib = lib_builder->get_lib();
  auto* lut_template = the_lib->getLutTemplate(table_template_name);

  auto lib_table = std::make_unique<LibTable>(table_type, lut_template);
  lib_table->set_file_name(group->getSourceFile());
  lib_table->set_line_no(group->getSourceLine());

  lib_builder->set_table(lib_table.get());

  lib_model->addTable(std::move(lib_table));

  unsigned is_ok = visitStmtInGroup(group);

  return is_ok;
}

unsigned LibertyReader::visitGroup(liberty_ast::LibGroup* group)
{
  unsigned is_ok = 1;
  const char* group_name = group->getGroupType();

  static const std::set<std::string> table_names
      = {"cell_rise",       "cell_fall",      "rise_transition", "fall_transition",  "rise_constraint",
         "fall_constraint", "retaining_rise", "retaining_fall",  "retain_rise_slew", "retain_fall_slew"};
  static const std::set<std::string> power_table_names = {"rise_power", "fall_power"};

  if (isEqual(group_name, "library")) {
    is_ok = visitLibrary(group);
  } else if (isEqual(group_name, "wire_load")) {
    is_ok = visitWireLoad(group);
  } else if (isEqual(group_name, "lu_table_template") || isEqual(group_name, "power_lut_template")) {
    is_ok = visitLuTableTemplate(group);
  } else if (isEqual(group_name, "type")) {
    is_ok = visitType(group);
  } else if (isEqual(group_name, "output_current_template")) {
    is_ok = visitOutputCurrentTemplate(group);
  } else if (isEqual(group_name, "cell")) {
    is_ok = visitCell(group);
  } else if (isEqual(group_name, "ff") || isEqual(group_name, "latch") || isEqual(group_name, "statetable")) {
    is_ok = visitSequential(group);
    // A latch group additionally carries the clock-gate data/enable
    // expressions used by the CTS cell model; keep that extraction on the
    // "latch" group only, alongside the generic sequential record above.
    if (isEqual(group_name, "latch")) {
      auto* cell = get_library_builder()->get_cell();
      if (cell == nullptr) {
        return 0;
      }
      const auto attribute = [&](const char* name) -> std::string {
        auto* attr = group->findAttribute(name);
        auto* value = attr == nullptr ? nullptr : attr->getFirstValue();
        return value != nullptr && value->isString() ? value->asString() : "";
      };
      cell->addLatch(LibLatch{group->getFirstParamName() == nullptr ? "" : group->getFirstParamName(),
                              group->getSecondParamName() == nullptr ? "" : group->getSecondParamName(), attribute("data_in"),
                              attribute("enable")});
    }
  } else if (isEqual(group_name, "leakage_power")) {
    is_ok = visitLeakagePower(group);
  } else if (isEqual(group_name, "bus") || isEqual(group_name, "bundle")) {
    is_ok = visitBus(group);
  } else if (isEqual(group_name, "pin")) {
    is_ok = visitPin(group);
  } else if (isEqual(group_name, "pg_pin")) {
    is_ok = visitSupplyPin(group);
  } else if (isEqual(group_name, "ff_bank") || isEqual(group_name, "latch_bank")) {
    if (auto* cell = get_library_builder()->get_cell()) {
      cell->set_unmodeled_resize_semantics();
    }
  } else if (isEqual(group_name, "timing")) {
    is_ok = visitTiming(group);
  } else if (isEqual(group_name, "internal_power")) {
    is_ok = visitInternalPower(group);
  } else if (isEqual(group_name, "output_current_rise") || isEqual(group_name, "output_current_fall")) {
    is_ok = visitCurrentTable(group);
  } else if (isEqual(group_name, "vector")) {
    is_ok = visitVector(group);
  } else if (table_names.contains(group_name)) {
    is_ok = visitTable(group);
  } else if (power_table_names.contains(group_name)) {
    is_ok = visitPowerTable(group);
  } else if (!Lib::isSilentOutput()) {
    static std::atomic<int32_t> unsupported_group_count = 0;
    if (unsupported_group_count.fetch_add(1, std::memory_order_relaxed) % 100000 == 0) {
      ECCLOG.info(ecc::Loc::current(), "group ", group_name, " is not supported.");
    }
  }

  return is_ok;
}

unsigned LibertyReader::readLib()
{
  if (!Lib::isSilentOutput()) {
    ECCLOG.info(ecc::Loc::current(), "load liberty file ", _file_name);
  }

  if (_lib_file != nullptr) {
    liberty_free_lib_group(_lib_file);
    _lib_file = nullptr;
  }
  _library_builder.reset();

  auto driver = std::make_unique<liberty_ast::LibertyDriver>();
  if (!driver->parse(_file_name.c_str())) {
    if (!Lib::isSilentOutput()) {
      ECCLOG.info(ecc::Loc::current(), "load liberty file ", _file_name, " failed.");
    }
    return 0;
  }

  _lib_file = driver.release();

  if (!_lib_file) {
    if (!Lib::isSilentOutput()) {
      ECCLOG.info(ecc::Loc::current(), "load liberty file ", _file_name, " failed.");
    }
    return 0;
  }

  if (!Lib::isSilentOutput()) {
    ECCLOG.info(ecc::Loc::current(), "load liberty file ", _file_name, " success.");
  }
  return 1;
}

unsigned LibertyReader::readAndLinkLib(bool selected_cells_only)
{
  liberty_ast::LibertyDriver driver;
  if (selected_cells_only) {
    driver.setRootGroupFilter([&](const liberty_ast::LibGroup& root, liberty_ast::LibGroup& cell) {
      return isEqual(root.getGroupType(), "library") && isEqual(cell.getGroupType(), "cell") && !isNeedBuild(getGroupAttriName(&cell));
    });
  }
  std::optional<std::size_t> header_size;
  unsigned linked = 1U;
  driver.setRootGroupVisitor([&](liberty_ast::LibGroup& root, liberty_ast::LibGroup& child) {
    if (!header_size) {
      if (!isEqual(root.getGroupType(), "library") || !isEqual(child.getGroupType(), "cell")) {
        return false;
      }
      header_size = root.getStatements().size();
      linked &= visitLibrary(&root);
    }
    linked &= visitGroup(&child);
    return true;
  });
  if (!driver.parse(_file_name.c_str())) {
    _library_builder.reset();
    return 0U;
  }
  auto* root = driver.getParseResult();
  if (root == nullptr) {
    return 0U;
  }
  if (!header_size) {
    return visitGroup(root);
  }
  if (root->getStatements().size() == *header_size) {
    return linked;
  }
  // A root attribute after the first cell needs the original two-pass
  // visitation order: simple attributes before groups and complex attributes.
  return readLib() && linkLib();
}

/**
 * @brief link the lib to construct the data.
 *
 * @return unsigned
 */
unsigned LibertyReader::linkLib()
{
  if (!Lib::isSilentOutput()) {
    ECCLOG.info(ecc::Loc::current(), "link liberty file ", _file_name, " start.");
  }
  if (_lib_file) {
    auto* driver = reinterpret_cast<liberty_ast::LibertyDriver*>(_lib_file);
    auto* lib_group = driver ? driver->getParseResult() : nullptr;
    if (!lib_group) {
      liberty_free_lib_group(_lib_file);
      _lib_file = nullptr;
      if (!Lib::isSilentOutput()) {
        ECCLOG.warn(ecc::Loc::current(), "parsed liberty root group is null: ", _file_name);
      }
      return 0;
    }
    unsigned result = visitGroup(lib_group);
    liberty_free_lib_group(_lib_file);
    _lib_file = nullptr;

    if (!Lib::isSilentOutput()) {
      ECCLOG.info(ecc::Loc::current(), "link liberty file ", _file_name, " success.");
    }
    return result;
  }

  if (!Lib::isSilentOutput()) {
    ECCLOG.info(ecc::Loc::current(), "link liberty file ", _file_name, " failed.");
  }
  return 0;
}

}  // namespace idb

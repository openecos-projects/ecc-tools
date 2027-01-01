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
 * @file Lib.cc
 * @author simin tao (taosm@pcl.ac.cn)
 * @brief This is the implemention of liberty module.
 * @version 0.1
 * @date 2020-11-28
 */

#include "Lib.hh"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <functional>
#include <map>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string_view>
#include <utility>

#include "Interpolation.hh"
#include "json/json.hpp"

namespace idb {

std::atomic_bool Lib::_silent_output = false;

namespace {

bool isEqual(std::string_view lhs, std::string_view rhs)
{
  return lhs == rhs;
}

std::pair<std::string, std::optional<int>> splitPortName(const char* port_name)
{
  std::string_view name(port_name);
  if (!name.ends_with("]")) {
    return {std::string(name), std::nullopt};
  }

  size_t left_bracket_idx = name.find('[');
  size_t right_bracket_idx = name.find(']', left_bracket_idx);
  if (left_bracket_idx == std::string_view::npos || right_bracket_idx == std::string_view::npos) {
    return {std::string(name), std::nullopt};
  }

  int index = std::atoi(std::string(name.substr(left_bracket_idx + 1, right_bracket_idx - left_bracket_idx - 1)).c_str());
  return {std::string(name.substr(0, left_bracket_idx)), index};
}

bool shouldTraceLibCheckLookup()
{
  static const bool kEnabled = []() {
    if (const char* env = std::getenv("ECC_LIB_CHECK_TRACE"); env && *env) {
      return std::strcmp(env, "0") != 0;
    }
    return false;
  }();
  return kEnabled;
}

bool libCheckTraceMatchesFilter(const char* cell_name, const char* src_port, const char* snk_port)
{
  const char* filter_env = std::getenv("ECC_LIB_CHECK_TRACE_FILTER");
  if (!filter_env || !*filter_env) {
    return true;
  }

  const std::string cell = cell_name ? cell_name : "";
  const std::string src = src_port ? src_port : "";
  const std::string snk = snk_port ? snk_port : "";

  std::stringstream ss(filter_env);
  std::string item;
  while (std::getline(ss, item, ',')) {
    item.erase(std::remove_if(item.begin(), item.end(), ::isspace), item.end());
    if (item.empty()) {
      continue;
    }
    if (cell.find(item) != std::string::npos || src.find(item) != std::string::npos || snk.find(item) != std::string::npos) {
      return true;
    }
  }

  return false;
}

bool isSameTimingSenseBundle(const std::vector<LibArc*>& candidate_arcs)
{
  if (candidate_arcs.size() <= 1) {
    return false;
  }

  auto* first_arc = candidate_arcs.front();
  return first_arc && std::ranges::all_of(candidate_arcs, [&](LibArc* lib_arc) {
           return lib_arc && lib_arc->get_timing_type() == first_arc->get_timing_type()
                  && lib_arc->isPositiveArc() == first_arc->isPositiveArc() && lib_arc->isNegativeArc() == first_arc->isNegativeArc()
                  && lib_arc->isNonUnateArc() == first_arc->isNonUnateArc();
         });
}

LibArc* findDeclaredFallbackArc(const std::vector<LibArc*>& candidate_arcs)
{
  if (candidate_arcs.size() <= 1) {
    return nullptr;
  }

  LibArc* fallback_arc = nullptr;
  for (auto* lib_arc : candidate_arcs) {
    if (!lib_arc) {
      return nullptr;
    }

    if (lib_arc->get_when().empty()) {
      if (fallback_arc) {
        return nullptr;
      }
      fallback_arc = lib_arc;
    }
  }

  if (!fallback_arc) {
    return nullptr;
  }

  return std::ranges::all_of(
             candidate_arcs,
             [fallback_arc](LibArc* lib_arc) { return lib_arc && (lib_arc == fallback_arc || !lib_arc->get_when().empty()); })
             ? fallback_arc
             : nullptr;
}

}  // namespace

LibAxis::LibAxis(const char* axis_name) : _axis_name(axis_name)
{
}

LibAxis::LibAxis(LibAxis&& other) noexcept
    : _axis_name(other._axis_name), _axis_values(std::move(other._axis_values)), _value_scale(other._value_scale)
{
  other._axis_name = nullptr;
}

LibAxis& LibAxis::operator=(LibAxis&& rhs) noexcept
{
  if (this != &rhs) {
    _axis_name = rhs._axis_name;
    rhs._axis_name = nullptr;

    _axis_values = std::move(rhs._axis_values);
    _value_scale = rhs._value_scale;
  }

  return *this;
}

double LibAxis::operator[](std::size_t index)
{
  return _axis_values[index];
}

const std::map<std::string, LibTable::TableType> LibTable::_str2TableType = {
    {"cell_rise", TableType::kCellRise},
    {"cell_fall", TableType::kCellFall},
    {"rise_transition", TableType::kRiseTransition},
    {"fall_transition", TableType::kFallTransition},
    {"retaining_rise", TableType::kRetainingRise},
    {"retaining_fall", TableType::kRetainingFall},
    {"retain_rise_slew", TableType::kRetainRiseSlew},
    {"retain_fall_slew", TableType::kRetainFallSlew},
    {"rise_constraint", TableType::kRiseConstrain},
    {"fall_constraint", TableType::kFallConstrain},
    {"output_current_rise", TableType::kRiseCurrent},
    {"output_current_fall", TableType::kFallCurrent},
    {"rise_power", TableType::kRisePower},
    {"fall_power", TableType::kFallPower},
    {"ocv_sigma_cell_rise", TableType::kCellRiseSigma},
    {"ocv_sigma_cell_fall", TableType::kCellFallSigma},
    {"ocv_sigma_rise_transition", TableType::kRiseTransitionSigma},
    {"ocv_sigma_fall_transition", TableType::kFallTransitionSigma},
};

LibTable::LibTable(TableType table_type, LibLutTableTemplate* table_template) : _table_type(table_type), _table_template(table_template)
{
}

LibTable::LibTable(LibTable&& other) noexcept
    : _axes(std::move(other._axes)),
      _table_values(std::move(other._table_values)),
      _table_type(other._table_type),
      _corner_type(other._corner_type),
      _table_template(other._table_template),
      _value_scale(other._value_scale)
{
}

LibTable& LibTable::operator=(LibTable&& rhs) noexcept
{
  if (this != &rhs) {
    _axes = std::move(rhs._axes);
    _table_values = std::move(rhs._table_values);
    _table_type = rhs._table_type;
    _corner_type = rhs._corner_type;
    _table_template = rhs._table_template;
    _value_scale = rhs._value_scale;
  }

  return *this;
}

/**
 * @Brief : get axes or template axes.
 * @return auto&
 */
std::vector<std::unique_ptr<LibAxis>>& LibTable::get_axes()
{
  if (_axes.empty()) {
    LibLutTableTemplate* table_template = get_table_template();
    if (table_template != nullptr) {
      return table_template->get_axes();
    }
  }
  return _axes;
}

/**
 * @Brief : get axes according index.
 * @param  index
 * @return LibAxis&
 */
LibAxis& LibTable::getAxis(unsigned int index)
{
  return *(get_axes()[index]);
}

/**
 * @brief Lookup the table to find the delay or slew value.
 *
 * @param slew
 * @param constrain_slew_or_load
 * @return double The delay or slew value.
 */
double LibTable::findValue(double slew, double constrain_slew_or_load)
{
  auto* table_template = get_table_template();
  if (!table_template) {
    // fix scalar template is null.
    return get_table_values()[0];
  }

  double val1;
  double val2;
  switch (*(table_template->get_template_variable1())) {
    case LibLutTableTemplate::Variable::INPUT_NET_TRANSITION:
    case LibLutTableTemplate::Variable::RELATED_PIN_TRANSITION:
    // power
    case LibLutTableTemplate::Variable::INPUT_TRANSITION_TIME:
      if (auto variable2 = table_template->get_template_variable2(); variable2) {
        if (*variable2 != LibLutTableTemplate::Variable::TOTAL_OUTPUT_NET_CAPACITANCE
            && *variable2 != LibLutTableTemplate::Variable::CONSTRAINED_PIN_TRANSITION) {
          ECCLOG.error(ecc::Loc::current(), "Invalid liberty delay table variable.");
        }
      }

      val1 = slew;
      val2 = constrain_slew_or_load;
      break;

    case LibLutTableTemplate::Variable::TOTAL_OUTPUT_NET_CAPACITANCE:
    case LibLutTableTemplate::Variable::CONSTRAINED_PIN_TRANSITION:
      if (auto variable2 = table_template->get_template_variable2(); variable2) {
        if (*variable2 != LibLutTableTemplate::Variable::INPUT_NET_TRANSITION
            && *variable2 != LibLutTableTemplate::Variable::RELATED_PIN_TRANSITION
            && *variable2 != LibLutTableTemplate::Variable::INPUT_TRANSITION_TIME) {
          ECCLOG.error(ecc::Loc::current(), "Invalid liberty delay table variable.");
        }
      }

      val1 = constrain_slew_or_load;
      val2 = slew;
      break;

    default:
      ECCLOG.error(ecc::Loc::current(), "lut table ", get_file_name(), " ", get_line_no(), " invalid delay lut template variable");
      break;
  }

  // first check that slew and constrain_slew_or_load are within the table
  // ranges
  auto check_val = [this](auto axis_index, auto val) {
    auto num_val = getAxis(axis_index).get_axis_size();
    auto min_val = getAxis(axis_index)[0];
    auto max_val = getAxis(axis_index)[num_val - 1];

    if (!Lib::isSilentOutput() && ((val < min_val) || (val > max_val))) {
      static std::atomic<int32_t> warning_count = 0;
      if (warning_count.fetch_add(1, std::memory_order_relaxed) < 10) {
        ECCLOG.warn(ecc::Loc::current(), "Warning: val outside table ranges: val = ", val, "; min_val = ", min_val,
                    "; max_val = ", max_val);
      }
    }
    return num_val;
  };

  // Find the interpolation interval on the axis,
  // and return the two endpoint values required for interpolation and the left index value.
  auto get_axis_region = [this](auto axis_index, auto num_val, auto val) {
    auto x2 = 0.0;
    unsigned int val_index = 0;
    for (; val_index < num_val; val_index++) {
      x2 = getAxis(axis_index)[val_index];
      if (x2 > val) {
        break;
      }
    }

    if (val_index == num_val) {
      val_index = num_val - 2;
    } else if (val_index) {
      --val_index;
    } else {
      x2 = getAxis(axis_index)[1];
    }
    auto x1 = getAxis(axis_index)[val_index];

    return std::make_tuple(x1, x2, val_index);
  };

  auto get_table_value = [this](auto index) -> double {
    auto& table_values = get_table_values();
    if (index >= table_values.size()) {
      ECCLOG.error(ecc::Loc::current(), "index ", index, " beyond table value size ", table_values.size());
    }
    return table_values[index];
  };

  if (1 == get_axes().size()) {
    // Use linear interpolation (LinearInterpolate) in the case of a single variable
    auto num_val1 = check_val(0, val1);
    auto [x1, x2, val1_index] = get_axis_region(0, num_val1, val1);
    double x1_table_val = get_table_value(val1_index);
    double x2_table_val = get_table_value(val1_index + 1);

    auto result = LinearInterpolate(x1, x2, x1_table_val, x2_table_val, val1);
    return result;

  } else {
    // Use bilinear interpolation in the case of two variables (BilinearInterpolation)
    auto num_val1 = check_val(0, val1);
    auto num_val2 = check_val(1, val2);

    auto [x1, x2, val1_index] = get_axis_region(0, num_val1, val1);
    auto [y1, y2, val2_index] = get_axis_region(1, num_val2, val2);

    // now do the table lookup
    unsigned int index = num_val2 * val1_index + val2_index;
    const auto q11 = get_table_value(index);

    index = num_val2 * (val1_index + 1) + val2_index;
    const auto q21 = get_table_value(index);

    index = num_val2 * val1_index + (val2_index + 1);
    const auto q12 = get_table_value(index);

    index = num_val2 * (val1_index + 1) + (val2_index + 1);
    const auto q22 = get_table_value(index);

    auto result = BilinearInterpolation(q11, q12, q21, q22, x1, x2, y1, y2, val1, val2);

    // LOG_ERROR_IF_EVERY_N(result < 0.0, 100) << "table " << get_file_name() <<
    // " " << get_line_no() << " "
    //                                         << "delay value less zero.";
    return result;
  }
}

/**
 * @brief Use slew/Cload for the highest Cload, which approximates output
 * admittance as the "drive".
 *
 * @return double
 */
double LibTable::driveResistance()
{
  double out_cap = 1.0;
  double out_slew = 0.0;

  auto* table_template = get_table_template();
  if (table_template) {
    auto var1 = table_template->get_template_variable1();
    auto var2 = table_template->get_template_variable2();
    if (var1 && *var1 == LibLutTableTemplate::Variable::TOTAL_OUTPUT_NET_CAPACITANCE) {
      auto num_val1 = getAxis(0).get_axis_size();
      out_cap = getAxis(0)[num_val1 - 1];
      out_slew = findValue(0.0, out_cap);
    } else if (var2 && *var2 == LibLutTableTemplate::Variable::TOTAL_OUTPUT_NET_CAPACITANCE) {
      auto num_val2 = getAxis(1).get_axis_size();
      out_cap = getAxis(1)[num_val2 - 1];
      out_slew = findValue(0.0, out_cap);
    }
    // Clip negative slews to zero.
    if (out_slew < 0.0) {
      out_slew = 0.0;
    }
  }

  return out_slew / out_cap;
}

LibVectorTable::LibVectorTable(TableType table_type, LibLutTableTemplate* table_template) : LibTable(table_type, table_template)
{
}

LibVectorTable::LibVectorTable(LibVectorTable&& other) noexcept : LibTable(std::move(other)), _ref_time(other._ref_time)
{
}

LibVectorTable& LibVectorTable::operator=(LibVectorTable&& rhs) noexcept
{
  if (this != &rhs) {
    LibTable::operator=(std::move(rhs));
    _ref_time = rhs._ref_time;
  }
  return *this;
}

/**
 * @brief Get the current vector simulation total time.
 *
 * @return double
 */
std::tuple<double, int> LibVectorTable::getSimulationTotalTimeAndNumPoints()
{
  LibAxis& time_axis = getAxis(_time_index);
  auto num_points = time_axis.get_axis_size();
  double last_simultaion_time_point = time_axis[num_points - 1];
  return {last_simultaion_time_point - _ref_time, num_points};
}

/**
 * @brief Get the output current from ref time, interval time each time until
 * the end simulation time.
 *
 * @param interval
 * @return std::vector<double>
 */
std::vector<double> LibVectorTable::getOutputCurrent(std::optional<LibCurrentSimuInfo>& simu_info)
{
  LibAxis& time_axis = getAxis(_time_index);
  auto& time_axis_value = time_axis.get_axis_values();
  auto& table_values = get_table_values();

  double ref_time = _ref_time;
  if (!simu_info) {
    simu_info = LibCurrentSimuInfo{0, time_axis[time_axis.get_axis_size() - 1] - ref_time, static_cast<int>(time_axis.get_axis_size())};
  }

  auto get_time_index = [&time_axis_value](double current_time, int start_index) -> int {
    int axis_size = time_axis_value.size();
    while (start_index < axis_size) {
      double time_value = time_axis_value[start_index];
      if ((time_value > current_time) || IsDoubleEqual(time_value, current_time, 0.000000001)) {
        break;
      }
      ++start_index;
    }
    if (start_index >= axis_size) {
      ECCLOG.error(ecc::Loc::current(), "start index beyond axis size.");
    }
    return start_index;
  };

  auto get_time_and_current
      = [&time_axis_value, &table_values](int index) { return std::make_tuple(time_axis_value[index], std::abs(table_values[index])); };

  std::vector<double> output_currents;
  double start_time = ref_time + simu_info->_start_time;
  double end_time = ref_time + simu_info->_end_time;
  double interval = (simu_info->_end_time - simu_info->_start_time) / (simu_info->_num_sim_point - 1);

  int start_index = 0;
  for (double current_time = start_time; (current_time < end_time) || IsDoubleEqual(current_time, end_time, 0.000000001);
       current_time += interval) {
    start_index = get_time_index(current_time, start_index);
    int time_index = start_index == 0 ? 1 : start_index;
    auto [upper_time, upper_current] = get_time_and_current(time_index--);
    auto [lower_time, lower_current] = get_time_and_current(time_index);
    double output_current = LinearInterpolate(lower_time, upper_time, lower_current, upper_current, current_time);
    output_currents.push_back(output_current);
  }

  if (simu_info->_num_sim_point != output_currents.size()) {
    ECCLOG.error(ecc::Loc::current(), "output currents size is not equal sim point num.");
  }

  return output_currents;
}

LibCurrentData::LibCurrentData(LibVectorTable* low_low, LibVectorTable* low_high, LibVectorTable* high_low, LibVectorTable* high_high,
                               double slew, double load)
    : _low_low(low_low), _low_high(low_high), _high_low(high_low), _high_high(high_high), _slew(slew), _load(load)
{
}

/**
 * @brief Get the current of simulation total time.
 *
 * @return std::tuple<double, int> total time and point
 */
std::tuple<double, int> LibCurrentData::getSimulationTotalTimeAndNumPoints()
{
  std::map<double, int> total_simulation_times;

  for (auto* table : {_low_low, _low_high, _high_low, _high_high}) {
    auto [total_time, num_point] = table->getSimulationTotalTimeAndNumPoints();
    total_simulation_times[total_time] = num_point;
  }

  auto it = std::min_element(std::begin(total_simulation_times), std::end(total_simulation_times));

  return {it->first, it->second};
}

/**
 * @brief Get the output current use interpolation method.
 *
 */
std::vector<double> LibCurrentData::getOutputCurrent(std::optional<LibCurrentSimuInfo>& simu_info)
{
  auto get_output_currents = [&, this]() {
    return std::make_tuple(_low_low->getOutputCurrent(simu_info), _low_high->getOutputCurrent(simu_info),
                           _high_low->getOutputCurrent(simu_info), _high_high->getOutputCurrent(simu_info));
  };

  auto get_slew_cap = [](LibVectorTable* current_table) {
    // assume the first dimension is slew, the second dimension is load,fixme
    double slew = current_table->getAxis(0)[0];
    double load = current_table->getAxis(1)[0];

    return std::make_tuple(slew, load);
  };

  auto [low_low_current, low_high_current, high_low_current, high_high_current] = get_output_currents();

  auto min_size = std::min({low_low_current.size(), low_high_current.size(), high_low_current.size(), high_high_current.size()});
  auto [low_slew, low_load] = get_slew_cap(_low_low);
  auto [high_slew, high_load] = get_slew_cap(_high_high);

  std::vector<double> output_currents;
  for (size_t index = 0; index < min_size; ++index) {
    if (IsDoubleEqual(low_slew, high_slew)) {
      output_currents.push_back(LinearInterpolate(low_load, high_load, low_low_current[index], low_high_current[index], _load));
    } else if (IsDoubleEqual(low_load, high_load)) {
      output_currents.push_back(LinearInterpolate(low_slew, high_slew, low_low_current[index], high_low_current[index], _slew));
    } else {
      auto output_current = BilinearInterpolation(low_low_current[index], low_high_current[index], high_low_current[index],
                                                  high_high_current[index], low_slew, high_slew, low_load, high_load, _slew, _load);
      output_currents.push_back(output_current);
    }
  }

  return output_currents;
}

LibCCSTable::LibCCSTable(LibTable::TableType table_type) : _table_type(table_type)
{
}

LibDelayTableModel::LibDelayTableModel(LibDelayTableModel&& other) noexcept
    : _tables(std::move(other._tables)),
      _retaining_tables(std::move(other._retaining_tables)),
      _current_tables(std::move(other._current_tables))
{
}

LibDelayTableModel& LibDelayTableModel::operator=(LibDelayTableModel&& rhs) noexcept
{
  if (this != &rhs) {
    _tables = std::move(rhs._tables);
    _retaining_tables = std::move(rhs._retaining_tables);
    _current_tables = std::move(rhs._current_tables);
  }

  return *this;
}

/**
 * @brief Get the gate delay of the cell arc.
 *
 * @param trans_type Rise/Fall.
 * @param slew The slew.
 * @param load The constrain_slew_or_load.
 * @return double The delay.
 */
std::optional<double> LibDelayTableModel::gateDelay(TransType trans_type, double slew, double load)
{
  LibTable* table = nullptr;
  if (trans_type == TransType::kRise) {
    table = getTable(CAST_TYPE_TO_INDEX(LibTable::TableType::kCellRise));
  } else {
    table = getTable(CAST_TYPE_TO_INDEX(LibTable::TableType::kCellFall));
  }

  if (!table) {
    return std::nullopt;
  }

  return table->findValue(slew, load);
}

/**
 * @brief Get the gate delay sigma of the cell arc.
 *
 * @param mode The early or late.
 * @param trans_type Rise/Fall.
 * @param slew The slew.
 * @param load The constrain_slew_or_load.
 * @return double The delay.
 */
std::optional<double> LibDelayTableModel::gateDelaySigma(AnalysisMode mode, TransType trans_type, double slew, double load)
{
  int index = CAST_TYPE_TO_INDEX(trans_type);
  int shift_index = calcShiftIndex(LibTable::CornerType::kEarly);
  if (mode == AnalysisMode::kMax) {
    shift_index = calcShiftIndex(LibTable::CornerType::kLate);
  }
  LibTable* table = getTable(index + shift_index);

  if (nullptr == table) {
    return std::nullopt;
  }

  return table->findValue(slew, load);
}

/**
 * @brief Get the gate slew of the cell arc.
 *
 * @param trans_type Rise/Fall.
 * @param slew The slew.
 * @param load The constrain_slew_or_load.
 * @return std::optional<double> The slew.
 */
std::optional<double> LibDelayTableModel::gateSlew(TransType trans_type, double slew, double load)
{
  LibTable* table = nullptr;
  if (trans_type == TransType::kRise) {
    table = getTable(CAST_TYPE_TO_INDEX(LibTable::TableType::kRiseTransition));
  } else {
    table = getTable(CAST_TYPE_TO_INDEX(LibTable::TableType::kFallTransition));
  }

  if (!table) {
    return std::nullopt;
  }

  return table->findValue(slew, load);
}

/**
 * @brief Get the gate slew sigma of the cell arc.
 *
 * @param mode The early or late.
 * @param trans_type Rise/Fall.
 * @param slew The slew.
 * @param load The constrain_slew_or_load.
 * @return std::optional<double> The slew.
 */
std::optional<double> LibDelayTableModel::gateSlewSigma(AnalysisMode mode, TransType trans_type, double slew, double load)
{
  int index = CAST_TYPE_TO_INDEX(trans_type);
  int shift_index = calcShiftIndex(LibTable::CornerType::kEarly);
  if (mode == AnalysisMode::kMax) {
    shift_index = calcShiftIndex(LibTable::CornerType::kLate);
  }
  LibTable* table = getTable(index + shift_index);

  if (nullptr == table) {
    return std::nullopt;
  }

  return table->findValue(slew, load);
}

/**
 * @brief Get the gate output current of the cell output.
 *
 * @param trans_type
 * @param slew
 * @param load
 * @return double
 */
std::unique_ptr<LibCurrentData> LibDelayTableModel::gateOutputCurrent(TransType trans_type, double slew, double load)
{
  int table_index;
  if (trans_type == TransType::kRise) {
    table_index = CAST_CURRENT_TYPE_TO_INDEX(LibTable::TableType::kRiseCurrent);
  } else {
    table_index = CAST_CURRENT_TYPE_TO_INDEX(LibTable::TableType::kFallCurrent);
  }

  auto* current_table = _current_tables.at(table_index).get();

  if (!current_table) {
    return nullptr;
  }

  using axis_info = std::pair<double, double>;

  std::map<axis_info, int> axis_info_to_index;
  std::set<double> slew_axis;
  std::set<double> load_axis;

  auto& vector_tables = current_table->get_vector_tables();
  for (int i = 0; auto& vector_table : vector_tables) {
    auto& axes = vector_table->get_axes();

    double axis_slew = axes[0]->get_axis_values().front();
    double axis_load = axes[1]->get_axis_values().front();

    axis_info_to_index.emplace(std::piecewise_construct, std::forward_as_tuple(axis_slew, axis_load), std::forward_as_tuple(i));
    slew_axis.insert(axis_slew);
    load_axis.insert(axis_load);

    i++;
  }

  auto find_bound = [](std::set<double>& axis_data, double the_data) {
    auto p = axis_data.begin();
    auto q = axis_data.begin();
    for (; p != axis_data.end(); q = p++) {
      if (*p > the_data) {
        break;
      }
    }

    if (p == q) {
      if (p == axis_data.begin()) {
        ++p;
      }
    }
    return std::make_tuple(*q, *p);
  };

  auto [slew_low, slew_high] = find_bound(slew_axis, slew);
  auto [load_low, load_high] = find_bound(load_axis, load);

  auto get_vector_table = [&axis_info_to_index, &vector_tables](double slew, double load) {
    int index = axis_info_to_index[{slew, load}];
    return vector_tables[index].get();
  };

  auto* low_low = get_vector_table(slew_low, load_low);
  auto* low_high = get_vector_table(slew_low, load_high);
  auto* high_low = get_vector_table(slew_high, load_low);
  auto* high_high = get_vector_table(slew_high, load_high);

  auto current_data = std::make_unique<LibCurrentData>(low_low, low_high, high_low, high_high, slew, load);

  return current_data;
}

/**
 * @brief The output driver resistance estimate.
 *
 * @return double
 */
double LibDelayTableModel::driveResistance()
{
  double rise_resistance = 0.0;
  double fall_resistance = 0.0;

  LibTable* rise_table = getTable(CAST_TYPE_TO_INDEX(LibTable::TableType::kRiseTransition));
  if (rise_table) {
    rise_resistance = rise_table->driveResistance();
  }

  LibTable* fall_table = getTable(CAST_TYPE_TO_INDEX(LibTable::TableType::kFallTransition));
  if (fall_table) {
    fall_resistance = fall_table->driveResistance();
  }

  return (rise_resistance > fall_resistance) ? rise_resistance : fall_resistance;
}

/**
 * @brief Get the gate check constrain of the cell arc.
 *
 * @param trans_type Rise/Fall.
 * @param slew The slew.
 * @param constrain_slew The constrain_slew.
 * @return double The slew.
 */
std::optional<double> LibCheckTableModel::gateCheckConstrain(TransType trans_type, double slew, double constrain_slew)
{
  LibTable* table = nullptr;
  if (trans_type == TransType::kRise) {
    table = getTable(CAST_TYPE_TO_INDEX(LibTable::TableType::kRiseConstrain));
  } else {
    table = getTable(CAST_TYPE_TO_INDEX(LibTable::TableType::kFallConstrain));
  }

  if (!table) {
    return std::nullopt;
  }

  return table->findValue(slew, constrain_slew);
}

LibCheckTableModel::LibCheckTableModel(LibCheckTableModel&& other) noexcept : _tables(std::move(other._tables))
{
}

LibCheckTableModel& LibCheckTableModel::operator=(LibCheckTableModel&& rhs) noexcept
{
  if (this != &rhs) {
    _tables = std::move(rhs._tables);
  }

  return *this;
}

LibPowerTableModel::LibPowerTableModel(LibPowerTableModel&& other) noexcept : _tables(std::move(other._tables))
{
}

LibPowerTableModel& LibPowerTableModel::operator=(LibPowerTableModel&& rhs) noexcept
{
  if (this != &rhs) {
    _tables = std::move(rhs._tables);
  }

  return *this;
}

/**
 * @brief Get the gate power of the cell arc.
 *
 * @param trans_type Rise/Fall.
 * @param slew The slew.
 * @param load The constrain_slew_or_load.
 * @return double The power.
 */
double LibPowerTableModel::gatePower(TransType trans_type, double slew, std::optional<double> load)
{
  LibTable* table = nullptr;
  if (trans_type == TransType::kRise) {
    table = getTable(CAST_POWER_TYPE_TO_INDEX(LibTable::TableType::kRisePower));
  } else {
    table = getTable(CAST_POWER_TYPE_TO_INDEX(LibTable::TableType::kFallPower));
  }

  return table->findValue(slew, load.value_or(0.0));
}

LibPort::LibPort(const char* port_name) : _port_name(port_name)
{
}

LibPort::LibPort(LibPort&& other) noexcept
    : _port_name(std::move(other._port_name)),
      _related_power_pin(std::move(other._related_power_pin)),
      _related_ground_pin(std::move(other._related_ground_pin)),
      _ower_cell(other._ower_cell),
      _port_type(other._port_type),
      _is_clock_pin(other._is_clock_pin),
      _clock_gate_clock_pin(other._clock_gate_clock_pin),
      _clock_gate_enable_pin(other._clock_gate_enable_pin),
      _clock_gate_test_pin(other._clock_gate_test_pin),
      _clock_gate_out_pin(other._clock_gate_out_pin),
      _is_clock(other._is_clock)
{
  _func_expr = other._func_expr;
  _func_expr_str = std::move(other._func_expr_str);
  _three_state_expr_str = std::move(other._three_state_expr_str);
  _port_cap = other._port_cap;
  _has_port_cap = other._has_port_cap;
  _port_caps = std::move(other._port_caps);
  _min_period = other._min_period;
  _min_pulse_width = other._min_pulse_width;
}

LibPort& LibPort::operator=(LibPort&& rhs) noexcept
{
  if (this != &rhs) {
    _port_name = std::move(rhs._port_name);
    _related_power_pin = std::move(rhs._related_power_pin);
    _related_ground_pin = std::move(rhs._related_ground_pin);
    _ower_cell = rhs._ower_cell;
    _port_type = rhs._port_type;
    _is_clock_pin = rhs._is_clock_pin;
    _clock_gate_clock_pin = rhs._clock_gate_clock_pin;
    _clock_gate_enable_pin = rhs._clock_gate_enable_pin;
    _clock_gate_test_pin = rhs._clock_gate_test_pin;
    _clock_gate_out_pin = rhs._clock_gate_out_pin;
    _is_clock = rhs._is_clock;
    _func_expr = rhs._func_expr;
    _func_expr_str = std::move(rhs._func_expr_str);
    _three_state_expr_str = std::move(rhs._three_state_expr_str);
    _port_cap = rhs._port_cap;
    _has_port_cap = rhs._has_port_cap;
    _port_caps = std::move(rhs._port_caps);
    _min_period = rhs._min_period;
    _min_pulse_width = rhs._min_pulse_width;
  }

  return *this;
}

void LibPort::inheritBusAttributes(const LibPort& bus)
{
  _related_power_pin = bus._related_power_pin;
  _related_ground_pin = bus._related_ground_pin;
  _port_type = bus._port_type;
  _is_clock_pin = bus._is_clock_pin;
  _clock_gate_clock_pin = bus._clock_gate_clock_pin;
  _clock_gate_enable_pin = bus._clock_gate_enable_pin;
  _is_clock = bus._is_clock;
  _func_expr = bus._func_expr;
  _func_expr_str = bus._func_expr_str;
  _three_state_expr_str = bus._three_state_expr_str;
  _port_cap = bus._port_cap;
  // A bus that declares a single `capacitance` records the value here and raises this
  // flag. Bits inherit the value, so they must inherit the flag as well; without it a
  // bit reports no capacitance at all, and every reader that falls back from the split
  // caps to the scalar one skips the value it just received.
  _has_port_cap = bus._has_port_cap;
  _port_caps = bus._port_caps;
  _cap_limits = bus._cap_limits;
  _slew_limits = bus._slew_limits;
  _min_period = bus._min_period;
  _min_pulse_width = bus._min_pulse_width;
  _fanout_load = bus._fanout_load;
  _max_fanout = bus._max_fanout;
}

/**
 * @brief Set cap of max/min, rise/fall.
 *
 * @param mode
 * @param trans_type
 * @param cap
 */
void LibPort::set_port_cap(AnalysisMode mode, TransType trans_type, double cap)
{
  if (IS_MAX(mode)) {
    if (IS_RISE(trans_type)) {
      _port_caps[static_cast<int>(LibertyCapIndex::kMaxRise)] = cap;
    } else {
      _port_caps[static_cast<int>(LibertyCapIndex::kMaxFall)] = cap;
    }
  }

  if (IS_MIN(mode)) {
    if (IS_RISE(trans_type)) {
      _port_caps[static_cast<int>(LibertyCapIndex::kMinRise)] = cap;
    } else {
      _port_caps[static_cast<int>(LibertyCapIndex::kMinFall)] = cap;
    }
  }
}

/**
 * @brief Get port cap accord max/min, rise/fall.
 *
 * @param mode
 * @param trans_type
 * @return double
 */
std::optional<double> LibPort::get_port_cap(AnalysisMode mode, TransType trans_type)
{
  if (IS_MAX(mode)) {
    if (IS_RISE(trans_type)) {
      return _port_caps[static_cast<int>(LibertyCapIndex::kMaxRise)];
    } else {
      return _port_caps[static_cast<int>(LibertyCapIndex::kMaxFall)];
    }
  } else {
    if (IS_RISE(trans_type)) {
      return _port_caps[static_cast<int>(LibertyCapIndex::kMinRise)];
    } else {
      return _port_caps[static_cast<int>(LibertyCapIndex::kMinFall)];
    }
  }
}

/**
 * @brief Set cap limit of max/min.
 *
 * @param mode
 * @param cap
 */
void LibPort::set_port_cap_limit(AnalysisMode mode, double cap_limit)
{
  if (IS_MAX(mode)) {
    _cap_limits[static_cast<int>(LibertyMaxMinLimitIndex::kMax)] = cap_limit;
  }

  if (IS_MIN(mode)) {
    _cap_limits[static_cast<int>(LibertyMaxMinLimitIndex::kMin)] = cap_limit;
  }
}

/**
 * @brief Get port cap limit accord max/min.
 *
 * @param mode
 * @return std::optional<double>
 */
std::optional<double> LibPort::get_port_cap_limit(AnalysisMode mode)
{
  if (IS_MAX(mode)) {
    return _cap_limits[static_cast<int>(LibertyMaxMinLimitIndex::kMax)];
  } else {
    return _cap_limits[static_cast<int>(LibertyMaxMinLimitIndex::kMin)];
  }
}

/**
 * @brief Set cap limit of max/min.
 *
 * @param mode
 * @param cap
 */
void LibPort::set_port_slew_limit(AnalysisMode mode, double slew_limit)
{
  if (IS_MAX(mode)) {
    _slew_limits[static_cast<int>(LibertyMaxMinLimitIndex::kMax)] = slew_limit;
  }

  if (IS_MIN(mode)) {
    _slew_limits[static_cast<int>(LibertyMaxMinLimitIndex::kMin)] = slew_limit;
  }
}

/**
 * @brief Get port cap limit accord max/min.
 *
 * @param mode
 * @return std::optional<double>
 */
std::optional<double> LibPort::get_port_slew_limit(AnalysisMode mode)
{
  if (IS_MAX(mode)) {
    return _slew_limits[static_cast<int>(LibertyMaxMinLimitIndex::kMax)];
  } else {
    return _slew_limits[static_cast<int>(LibertyMaxMinLimitIndex::kMin)];
  }
}

/**
 * @brief Calc port drive resistance use slew/cap.
 *
 * @return double
 */
double LibPort::driveResistance()
{
  auto to_arc_sets = _ower_cell->findLibertyArcSet(get_port_name());
  double max_resistance = 0.0;
  for (auto* to_arc_set : to_arc_sets) {
    auto& to_arcs = to_arc_set->get_arcs();
    for (auto& to_arc : to_arcs) {
      double resistance = to_arc->getDriveResistance();
      if (max_resistance < resistance) {
        max_resistance = resistance;
      }
    }
  }
  return max_resistance;
}

/**
 * @brief judge whether liberty port is clock.
 *
 * @return true
 * @return false
 */

bool LibPort::isClock()
{
  return _is_clock_pin;
}

/**
 * @brief judge wherther liberty port is data in according whether has
 * clear/preset arc.
 *
 * @return true
 * @return false
 */
bool LibPort::isSeqDataIn()
{
  auto* liberty_cell = get_ower_cell();
  for (auto& liberty_arc_set : liberty_cell->get_cell_arcs()) {
    auto& lib_arc = liberty_arc_set->get_arcs().front();
    if (lib_arc->isClearPresetArc()) {
      if (isEqual(lib_arc->get_src_port(), get_port_name())) {
        return false;
      }
    }
  }
  return true;
}

LibPortBus::LibPortBus(const char* port_bus_name) : LibPort(port_bus_name)
{
}

LibPort* LibPortBus::operator[](int index)
{
  std::string port_name = std::string(get_port_name()) + "[" + std::to_string(index) + "]";
  for (std::unique_ptr<LibPort>& port : _ports) {
    if (port_name == port->get_port_name()) {
      return port.get();
    }
  }
  return nullptr;
}

LibLeakagePower::LibLeakagePower() : _owner_cell(nullptr)
{
}
LibLeakagePower::LibLeakagePower(LibLeakagePower&& other) noexcept
    : _related_pg_port(std::move(other._related_pg_port)),
      _when(std::move(other._when)),
      _value(std::move(other._value)),
      _owner_cell(other._owner_cell)
{
}

LibLeakagePower& LibLeakagePower::operator=(LibLeakagePower&& rhs) noexcept
{
  if (this != &rhs) {
    _related_pg_port = std::move(rhs._related_pg_port);
    _when = std::move(rhs._when);
    _value = std::move(rhs._value);
    _owner_cell = rhs._owner_cell;

    rhs._related_pg_port = nullptr;
    rhs._when = nullptr;
    rhs._value = 0;
  }

  return *this;
}

std::map<std::string, LibArc::TimingType> LibArc::_str_to_type = {{"setup_rising", TimingType::kSetupRising},
                                                                  {"hold_rising", TimingType::kHoldRising},
                                                                  {"recovery_rising", TimingType::kRecoveryRising},
                                                                  {"removal_rising", TimingType::kRemovalRising},
                                                                  {"rising_edge", TimingType::kRisingEdge},
                                                                  {"preset", TimingType::kPreset},
                                                                  {"clear", TimingType::kClear},
                                                                  {"three_state_enable", TimingType::kThreeStateEnable},
                                                                  {"three_state_enable_rise", TimingType::kThreeStateEnableRise},
                                                                  {"three_state_enable_fall", TimingType::kThreeStateEnableFall},
                                                                  {"three_state_disable", TimingType::kThreeStateDisable},
                                                                  {"three_state_disable_rise", TimingType::kThreeStateDisableRise},
                                                                  {"three_state_disable_fall", TimingType::kThreeStateDisableFall},
                                                                  {"setup_falling", TimingType::kSetupFalling},
                                                                  {"hold_falling", TimingType::kHoldFalling},
                                                                  {"recovery_falling", TimingType::kRecoveryFalling},
                                                                  {"removal_falling", TimingType::kRemovalFalling},
                                                                  {"falling_edge", TimingType::kFallingEdge},
                                                                  {"min_pulse_width", TimingType::kMinPulseWidth},
                                                                  {"combinational", TimingType::kComb},
                                                                  {"combinational_rise", TimingType::kCombRise},
                                                                  {"combinational_fall", TimingType::kCombFall},
                                                                  {"non_seq_setup_rising", TimingType::kNonSeqSetupRising},
                                                                  {"non_seq_setup_falling", TimingType::kNonSeqSetupFalling},
                                                                  {"non_seq_hold_falling", TimingType::kNonSeqHoldFalling},
                                                                  {"non_seq_hold_rising", TimingType::kNonSeqHoldRising},
                                                                  {"non_seq_hold_falling", TimingType::kNonSeqHoldFalling},
                                                                  {"skew_rising", TimingType::kSkewRising},
                                                                  {"skew_falling", TimingType::kSkewFalling},
                                                                  {"minimum_period", TimingType::kMinimunPeriod},
                                                                  {"max_clock_tree_path", TimingType::kMaxClockTree},
                                                                  {"min_clock_tree_path", TimingType::kMinClockTree},
                                                                  {"nochange_high_high", TimingType::kNoChangeHighHigh},
                                                                  {"nochange_high_low", TimingType::kNoChangeHighLow},
                                                                  {"nochange_low_high", TimingType::kNoChangeLowHigh},
                                                                  {"nochange_low_low", TimingType::kNoChangeLowLow}};

LibArc::LibArc() : _owner_cell(nullptr), _timing_sense(TimingSense::kDefault), _timing_type(TimingType::kDefault)
{
}

LibArc::LibArc(LibArc&& other) noexcept
    : _src_port(std::move(other._src_port)),
      _snk_port(std::move(other._snk_port)),
      _owner_cell(other._owner_cell),
      _timing_sense(other._timing_sense),
      _timing_type(other._timing_type),
      _when(std::move(other._when)),
      _sdf_cond(std::move(other._sdf_cond)),
      _table_model(std::move(other._table_model))
{
  other._table_model = nullptr;
}

LibArc& LibArc::operator=(LibArc&& rhs) noexcept
{
  if (this != &rhs) {
    _src_port = std::move(rhs._src_port);
    _snk_port = std::move(rhs._snk_port);
    _owner_cell = rhs._owner_cell;
    _timing_sense = rhs._timing_sense;
    _timing_type = rhs._timing_type;
    _when = std::move(rhs._when);
    _sdf_cond = std::move(rhs._sdf_cond);
    _table_model = std::move(rhs._table_model);

    rhs._src_port = nullptr;
    rhs._snk_port = nullptr;
    rhs._when.clear();
    rhs._sdf_cond.clear();
    rhs._table_model = nullptr;
  }

  return *this;
}

/**
 * @brief Set arc timing sense.
 *
 * @param timing_sense
 */
void LibArc::set_timing_sense(const char* timing_sense)
{
  if (isEqual(timing_sense, "positive_unate")) {
    _timing_sense = TimingSense::kPositiveUnate;
  } else if (isEqual(timing_sense, "negative_unate")) {
    _timing_sense = TimingSense::kNegativeUnate;
  } else {
    _timing_sense = TimingSense::kNonUnate;
  }
}

/**
 * @brief Set arc timing type.
 *
 * @param timing_type
 */
void LibArc::set_timing_type(const char* timing_type)
{
  std::string timing_type_str = timing_type;
  if (_str_to_type.contains(timing_type)) {
    _timing_type = _str_to_type[timing_type_str];
  }
}

/**
 * @brief check the trans type match the arc type.
 *
 * @param trans_type
 * @return true
 * @return false
 */
bool LibArc::isMatchTimingType(TransType trans_type)
{
  bool is_match = true;
  auto timing_type = get_timing_type();
  if ((timing_type == TimingType::kCombFall) && (trans_type == TransType::kRise)) {
    is_match = false;
  } else if ((timing_type == TimingType::kCombRise) && (trans_type == TransType::kFall)) {
    is_match = false;
  } else {
    // TODO, need add more timing type.
  }

  return is_match;
}

/**
 * @brief Judge arc type whether is check arc.
 *
 * @return unsigned 1 if true, else 0.
 */
unsigned LibArc::isCheckArc()
{
  static std::set<TimingType> check_types{TimingType::kSetupRising,     TimingType::kHoldRising,    TimingType::kRecoveryRising,
                                          TimingType::kRemovalRising,   TimingType::kSetupFalling,  TimingType::kHoldFalling,
                                          TimingType::kRecoveryFalling, TimingType::kRemovalFalling};
  auto search = check_types.find(_timing_type);
  return search != check_types.end();
}

/**
 * @brief Judge arc type whether is delay arc.
 *
 * @return unsigned 1 if true, else 0.
 */
unsigned LibArc::isDelayArc()
{
  static std::set<TimingType> delay_types{TimingType::kRisingEdge, TimingType::kFallingEdge, TimingType::kCombRise,
                                          TimingType::kCombFall,   TimingType::kComb,        TimingType::kDefault};
  auto search = delay_types.find(_timing_type);
  return search != delay_types.end();
}

/**
 * @brief Judge arc type whether is min pulse width arc.
 *
 * @return unsigned 1 if true, else 0.
 */
unsigned LibArc::isMpwArc()
{
  return _timing_type == TimingType::kMinPulseWidth;
}

unsigned LibArc::isCheckTableArc()
{
  return isCheckArc() || isMpwArc() || _timing_type == TimingType::kMinimunPeriod;
}

/**
 * @brief judge the liberty arc is clock gate arc.
 *
 * @return unsigned
 */
unsigned LibArc::isClockGateCheckArc()
{
  if (this->get_timing_type() == TimingType::kMaxClockTree || this->get_timing_type() == TimingType::kMinClockTree) {
    return 0;  // clock tree arc is not clock gate arc.
  }
  const char* src_port_name = this->get_src_port();
  const char* snk_port_name = this->get_snk_port();
  auto* src_port = _owner_cell->get_cell_port_or_port_bus(src_port_name);
  if (!src_port) {
    ECCLOG.error(ecc::Loc::current(), "src port ", src_port_name, " is not found.");
  }
  auto* snk_port = _owner_cell->get_cell_port_or_port_bus(snk_port_name);
  if (!snk_port) {
    ECCLOG.error(ecc::Loc::current(), "snk port ", snk_port_name, " is not found.");
  }

  return (_owner_cell->get_is_clock_gating_integrated_cell() && src_port->get_clock_gate_clock_pin()
          && snk_port->get_clock_gate_enable_pin());
}
/**
 * @brief Get the arc delay or constrain value.
 *
 * @param trans_type The transtion type, rise/fall.
 * @param slew Delay arc时传入ns单位slew；check arc时保留历史约定，
 * 第一个参数表示related-pin slew，使用ns单位。
 * @param index2 Delay arc时传入load；check arc时保留历史约定，
 * 第二个参数表示constrained-pin slew，调用方需按liberty table axis
 * 的时间单位传入，而不是统一传ns。
 * @return double The delay or constrain value in ns.
 */
double LibArc::getDelayOrConstrainCheckNs(TransType trans_type, double slew, double load_or_constrain_slew)
{
  if (!_table_model) {
    return 0.0;
  }

  // get/set time unit of liberty and derate
  TimeUnit input_time_unit = TimeUnit::kNS;
  TimeUnit liberty_time_unit = get_owner_cell()->get_owner_lib()->get_time_unit();
  double input_to_liberty_convert = 1.0;
  double liberty_to_output_convert = 1.0;

  // set convert derate of units
  if (TimeUnit::kPS == liberty_time_unit) {
    input_to_liberty_convert = 1e3;
    liberty_to_output_convert = 1e-3;
  } else if (TimeUnit::kFS == liberty_time_unit) {
    input_to_liberty_convert = 1e6;
    liberty_to_output_convert = 1e-6;
  }

  // pass converted slew into `gateDelay()` and return conveted Delay
  std::optional<double> found_delay;
  if (isDelayArc()) {
    found_delay = _table_model->gateDelay(trans_type, slew * input_to_liberty_convert, load_or_constrain_slew);
  } else {
    const double arg1 = slew * input_to_liberty_convert;
    const double arg2 = load_or_constrain_slew;
    if (shouldTraceLibCheckLookup()) {
      const char* cell_name = get_owner_cell()->get_cell_name();
      const char* src_port = get_src_port();
      const char* snk_port = get_snk_port();
      if (libCheckTraceMatchesFilter(cell_name, src_port, snk_port)) {
        static std::atomic<int32_t> trace_count = 0;
        if (trace_count.fetch_add(1, std::memory_order_relaxed) < 40) {
          ECCLOG.info(ecc::Loc::current(), "[lib_check_lookup] cell=", cell_name, " arc=", src_port, "->", snk_port,
                      " trans=", (trans_type == TransType::kRise ? "rise" : "fall"), " raw_arg1=", slew,
                      " raw_arg2=", load_or_constrain_slew, " converted_arg1=", arg1, " converted_arg2=", arg2, " liberty_time_unit=",
                      (liberty_time_unit == TimeUnit::kPS ? "ps" : (liberty_time_unit == TimeUnit::kFS ? "fs" : "ns")));
        }
      }
    }
    found_delay = _table_model->gateCheckConstrain(trans_type, arg1, arg2);
  }

  if (found_delay) {
    double ret_value = (*found_delay) * liberty_to_output_convert;
    return ret_value;
  }

  return 0.0;
}

/**
 * @brief Get the arc delay sigma or constrain value.
 *
 * @param mode The late or early.
 * @param trans_type The transtion type, rise/fall.
 * @param slew The first axis value.
 * @param index2 The second axis value.
 * @return double The delay or constrain value in ns.
 */
double LibArc::getDelaySigma(AnalysisMode mode, TransType trans_type, double slew, double load_or_constrain_slew)
{
  if (!_table_model) {
    return 0.0;
  }

  // get/set time unit of liberty and derate
  TimeUnit input_time_unit = TimeUnit::kNS;
  TimeUnit liberty_time_unit = get_owner_cell()->get_owner_lib()->get_time_unit();
  double input_to_liberty_convert = 1.0;
  double liberty_to_output_convert = 1.0;

  // set convert derate of units
  if (TimeUnit::kPS == liberty_time_unit) {
    input_to_liberty_convert = 1e3;
    liberty_to_output_convert = 1e-3;
  } else if (TimeUnit::kFS == liberty_time_unit) {
    input_to_liberty_convert = 1e6;
    liberty_to_output_convert = 1e-6;
  }

  // pass converted slew into `gateDelay()` and return conveted Delay
  /*
  std::optional<double> found_delay;
  if (isDelayArc()) {
    found_delay = _table_model->gateDelay(trans_type, slew *
  input_to_liberty_convert, load_or_constrain_slew); } else { found_delay =
  _table_model->gateCheckConstrain(trans_type, slew * input_to_liberty_convert,
  load_or_constrain_slew);
  }
  */
  auto found_delay = _table_model->gateDelaySigma(mode, trans_type, slew * input_to_liberty_convert, load_or_constrain_slew);

  if (found_delay) {
    double ret_value = (*found_delay) * liberty_to_output_convert;
    return ret_value;
  }

  return 0.0;
}

/**
 *
 * @param trans_type The transtion type, rise/fall.
 * @param slew The first axis value.
 * @param load The second axis value.
 * @return double The slew value in ns.
 */
double LibArc::getSlewNs(TransType trans_type, double slew, double load)
{
  if (!_table_model) {
    return 0.0;
  }

  if (!isDelayArc()) {
    ECCLOG.error(ecc::Loc::current(), "check arc has not output slew.");
  }

  // set/get time units in liberty
  TimeUnit input_time_unit = TimeUnit::kNS;
  TimeUnit liberty_time_unit = get_owner_cell()->get_owner_lib()->get_time_unit();
  double input_to_liberty_convert = 1.0;
  double liberty_to_output_convert = 1.0;

  double slew_derate_from_library = get_owner_cell()->get_owner_lib()->get_slew_derate_from_library();

  // set convert derate
  if (TimeUnit::kPS == liberty_time_unit) {
    input_to_liberty_convert = 1e3;
    liberty_to_output_convert = 1e-3;
  } else if (TimeUnit::kFS == liberty_time_unit) {
    input_to_liberty_convert = 1e6;
    liberty_to_output_convert = 1e-6;
  }

  // pass converted slew into `gateSlew()` and return in ns
  auto found_slew = _table_model->gateSlew(trans_type, slew * input_to_liberty_convert, load);

  if (found_slew) {
    double ret_value = (*found_slew) * liberty_to_output_convert * slew_derate_from_library;
    return ret_value;
  }

  return 0.0;
}
/**
 *
 * @param mode The early or late.
 * @param trans_type The transtion type, rise/fall.
 * @param slew The first axis value.
 * @param load The second axis value.
 * @return double The slew value in ns.
 */
double LibArc::getSlewSigma(AnalysisMode mode, TransType trans_type, double slew, double load)
{
  if (!_table_model) {
    return 0.0;
  }

  if (!isDelayArc()) {
    ECCLOG.error(ecc::Loc::current(), "check arc has not output slew.");
  }

  // set/get time units in liberty
  TimeUnit input_time_unit = TimeUnit::kNS;
  TimeUnit liberty_time_unit = get_owner_cell()->get_owner_lib()->get_time_unit();
  double input_to_liberty_convert = 1.0;
  double liberty_to_output_convert = 1.0;

  double slew_derate_from_library = get_owner_cell()->get_owner_lib()->get_slew_derate_from_library();

  // set convert derate
  if (TimeUnit::kPS == liberty_time_unit) {
    input_to_liberty_convert = 1e3;
    liberty_to_output_convert = 1e-3;
  } else if (TimeUnit::kFS == liberty_time_unit) {
    input_to_liberty_convert = 1e6;
    liberty_to_output_convert = 1e-6;
  }

  // pass converted slew into `gateSlew()` and return in ns
  auto found_slew = _table_model->gateSlewSigma(mode, trans_type, slew * input_to_liberty_convert, load);

  if (found_slew) {
    double ret_value = (*found_slew) * liberty_to_output_convert * slew_derate_from_library;
    return ret_value;
  }

  return 0.0;
}

/**
 * @brief Get the arc output current.
 *
 * @param trans_type The transtion type, rise/fall.
 * @param slew The first axis value.
 * @param load The second axis value.
 * @return std::unique_ptr<LibCurrentData> The current values.
 */
std::unique_ptr<LibCurrentData> LibArc::getOutputCurrent(TransType trans_type, double slew, double load)
{
  if (!_table_model) {
    return nullptr;
  }

  if (!isDelayArc()) {
    ECCLOG.error(ecc::Loc::current(), "check arc has not output current.");
  }
  auto current_data = _table_model->gateOutputCurrent(trans_type, slew, load);
  return current_data;
}

LibArcSet::LibArcSet(LibArcSet&& other) noexcept : _arcs(std::move(other._arcs))
{
}

LibArcSet& LibArcSet::operator=(LibArcSet&& rhs) noexcept
{
  if (this != &rhs) {
    _arcs = std::move(rhs._arcs);
  }
  return *this;
}

/**
 * @brief get delay or constrain arc set value, should contain value vec.
 *
 * @param trans_type
 * @param slew
 * @param load_or_constrain_slew
 * @return std::vector<double>
 */
std::vector<double> LibArcSet::getDelayOrConstrainCheckNs(TransType input_trans_type, TransType output_trans_type, double slew,
                                                          double load_or_constrain_slew)
{
  std::vector<double> values;
  bool is_flip = (input_trans_type == output_trans_type) ? false : true;
  std::vector<LibArc*> candidate_arcs;

  for (auto& lib_arc : _arcs) {
    if (lib_arc->isDisableArc()) {
      continue;
    }

    if (!lib_arc->isCheckArc()) {
      // skip timing sense not consistent
      if (is_flip && lib_arc->isPositiveArc()) {
        continue;
      }

      if (!is_flip && lib_arc->isNegativeArc()) {
        continue;
      }
    }

    candidate_arcs.push_back(lib_arc.get());
  }

  // Same-sense bundles should only collapse when they contain one real
  // unconditional fallback arc for otherwise-conditional declarations.
  auto* declared_default_arc = isSameTimingSenseBundle(candidate_arcs) ? findDeclaredFallbackArc(candidate_arcs) : nullptr;

  if (declared_default_arc) {
    candidate_arcs = {declared_default_arc};
  }

  for (auto* lib_arc : candidate_arcs) {
    double find_value = lib_arc->getDelayOrConstrainCheckNs(output_trans_type, slew, load_or_constrain_slew);
    values.push_back(find_value);
  }

  // sort by descending.
  std::ranges::sort(values, std::greater<double>());

  if (values.empty()) {
    ECCLOG.error(ecc::Loc::current(), "No arc found for find table value.");
  }

  return values;
}

/**
 * @brief get slew arc set value, should contain value vec.
 *
 * @param trans_type
 * @param slew
 * @param load
 * @return std::vector<double>
 */
std::vector<double> LibArcSet::getSlewNs(TransType input_trans_type, TransType output_trans_type, double slew, double load)
{
  std::vector<double> values;
  bool is_flip = (input_trans_type == output_trans_type) ? false : true;
  std::vector<LibArc*> candidate_arcs;

  for (auto& lib_arc : _arcs) {
    if (lib_arc->isDisableArc()) {
      continue;
    }

    if (is_flip && lib_arc->isPositiveArc()) {
      continue;
    }

    if (!is_flip && lib_arc->isNegativeArc()) {
      continue;
    }

    candidate_arcs.push_back(lib_arc.get());
  }

  // Same-sense bundles should only collapse when they contain one real
  // unconditional fallback arc for otherwise-conditional declarations.
  auto* declared_default_arc = isSameTimingSenseBundle(candidate_arcs) ? findDeclaredFallbackArc(candidate_arcs) : nullptr;

  if (declared_default_arc) {
    candidate_arcs = {declared_default_arc};
  }

  for (auto* lib_arc : candidate_arcs) {
    double find_value = lib_arc->getSlewNs(output_trans_type, slew, load);
    values.push_back(find_value);
  }

  // sort by descending.
  std::ranges::sort(values, std::greater<double>());

  if (values.empty()) {
    ECCLOG.error(ecc::Loc::current(), "No arc found for find table value.");
  }

  return values;
}

/**
 * @brief
 *
 * @param trans_type
 * @return true
 * @return false
 */
bool LibArcSet::isMatchTimingType(TransType trans_type)
{
  for (auto& lib_arc : _arcs) {
    if (lib_arc->isMatchTimingType(trans_type)) {
      return true;
    }
  }
  return false;
}

/**
 * @brief judge arc set whether positive.
 *
 * @return unsigned
 */
unsigned LibArcSet::isPositiveArc()
{
  for (auto& lib_arc : _arcs) {
    if (!lib_arc->isPositiveArc()) {
      return false;
    }
  }

  return true;
}

/**
 * @brief judge arc set whether negative.
 *
 * @return unsigned
 */
unsigned LibArcSet::isNegativeArc()
{
  for (auto& lib_arc : _arcs) {
    if (!lib_arc->isNegativeArc()) {
      return false;
    }
  }

  return true;
}

/**
 * @brief judge arc set whether unate.
 *
 * @return unsigned
 */
unsigned LibArcSet::isUnateArc()
{
  for (auto& lib_arc : _arcs) {
    if (!lib_arc->isUnateArc()) {
      return false;
    }
  }
  return true;
}

/**
 * @brief judge arc set whether two type sense arc set.
 *
 * @return unsigned
 */
unsigned LibArcSet::isTwoTypeSenseArcSet()
{
  bool is_has_positive = false;
  bool is_has_negative = false;

  for (auto& lib_arc : _arcs) {
    if (lib_arc->isPositiveArc()) {
      is_has_positive = true;
    } else if (lib_arc->isNegativeArc()) {
      is_has_negative = true;
    }
  }

  return (is_has_positive && is_has_negative);
}

LibPowerArc::LibPowerArc() : _owner_cell(nullptr)
{
}

LibPowerArc::LibPowerArc(LibPowerArc&& other) noexcept
    : _src_port(std::move(other._src_port)),
      _snk_port(std::move(other._snk_port)),
      _owner_cell(other._owner_cell),
      _internal_power_info(std::move(other._internal_power_info))
{
}

LibPowerArc& LibPowerArc::operator=(LibPowerArc&& rhs) noexcept
{
  if (this != &rhs) {
    _src_port = std::move(rhs._src_port);
    _snk_port = std::move(rhs._snk_port);
    _owner_cell = rhs._owner_cell;
    _internal_power_info = std::move(rhs._internal_power_info);

    rhs._src_port = nullptr;
    rhs._snk_port = nullptr;
  }

  return *this;
}

LibPowerArcSet::LibPowerArcSet(LibPowerArcSet&& other) noexcept : _power_arcs(std::move(other._power_arcs))
{
}

LibPowerArcSet& LibPowerArcSet::operator=(LibPowerArcSet&& rhs) noexcept
{
  if (this != &rhs) {
    _power_arcs = std::move(rhs._power_arcs);
  }
  return *this;
}

LibCell::LibCell(const char* cell_name, LibLibrary* owner_lib)
    : _cell_name(cell_name), _owner_lib(owner_lib), _is_dont_use(0), _is_macro_cell(0)
{
}

LibCell::~LibCell()
{
}

LibCell::LibCell(LibCell&& other) noexcept
    : _cell_name(std::move(other._cell_name)),
      _cell_footprint(std::move(other._cell_footprint)),
      _threshold_voltage_group(std::move(other._threshold_voltage_group)),
      _unmodeled_resize_semantics(other._unmodeled_resize_semantics),
      _supply_pins(std::move(other._supply_pins)),
      _cell_leakage_power(other._cell_leakage_power),
      _has_cell_leakage_power(other._has_cell_leakage_power),
      _clock_gating_integrated_cell(std::move(other._clock_gating_integrated_cell)),
      _is_clock_gating_integrated_cell(other._is_clock_gating_integrated_cell),
      _latches(std::move(other._latches)),
      _cell_ports(std::move(other._cell_ports)),
      _cell_arcs(std::move(other._cell_arcs)),
      _cell_power_arcs(std::move(other._cell_power_arcs)),
      _sequentials(std::move(other._sequentials)),
      _is_dont_use(other._is_dont_use)
{
}

LibCell& LibCell::operator=(LibCell&& rhs) noexcept
{
  if (this != &rhs) {
    _cell_name = std::move(rhs._cell_name);
    _cell_footprint = std::move(rhs._cell_footprint);
    _threshold_voltage_group = std::move(rhs._threshold_voltage_group);
    _unmodeled_resize_semantics = rhs._unmodeled_resize_semantics;
    _supply_pins = std::move(rhs._supply_pins);
    _cell_leakage_power = rhs._cell_leakage_power;
    _has_cell_leakage_power = rhs._has_cell_leakage_power;
    _clock_gating_integrated_cell = std::move(rhs._clock_gating_integrated_cell);
    _is_clock_gating_integrated_cell = rhs._is_clock_gating_integrated_cell;
    _latches = std::move(rhs._latches);
    _cell_ports = std::move(rhs._cell_ports);
    _cell_arcs = std::move(rhs._cell_arcs);
    _cell_power_arcs = std::move(rhs._cell_power_arcs);
    _sequentials = std::move(rhs._sequentials);
    _is_dont_use = rhs._is_dont_use;
  }

  return *this;
}

std::vector<LibLeakagePower*> LibCell::getLeakagePowerList()
{
  std::vector<LibLeakagePower*> leakage_power_list;
  for (auto& leakage_power : _leakage_power_list) {
    leakage_power_list.push_back(leakage_power.get());
  }
  return leakage_power_list;
}

void LibCell::addLibertyArc(std::unique_ptr<LibArc>&& cell_arc)
{
  auto arc_set = findLibertyArcSet(cell_arc->get_src_port(), cell_arc->get_snk_port(), cell_arc->get_timing_type());

  if (arc_set) {
    (*arc_set)->addLibertyArc(std::move(cell_arc));
  } else {
    auto* new_arc_set = new LibArcSet();
    _cell_arcs.emplace_back(new_arc_set);
    new_arc_set->addLibertyArc(std::move(cell_arc));
  }
}

void LibCell::addLibertyPowerArc(std::unique_ptr<LibPowerArc>&& cell_power_arc)
{
  auto power_arc_set = findLibertyPowerArcSet(cell_power_arc->get_src_port(), cell_power_arc->get_snk_port());

  if (power_arc_set) {
    (*power_arc_set)->addLibertyPowerArc(std::move(cell_power_arc));
  } else {
    auto* new_power_arc_set = new LibPowerArcSet();
    _cell_power_arcs.emplace_back(new_power_arc_set);
    new_power_arc_set->addLibertyPowerArc(std::move(cell_power_arc));
  }
}

/**
 * @brief Get cell port or port bus.
 *
 * @param port_name
 * @return LibObject* The port or the port bus.
 */
LibPort* LibCell::get_cell_port_or_port_bus(const char* port_name)
{
  // find the port.
  if (auto p = _str2ports.find(port_name); p != _str2ports.end()) {
    return p->second;
  }

  // find the port bus.
  auto [bus_name, index] = splitPortName(port_name);

  if (auto p = _str2portbuses.find(bus_name.c_str()); p != _str2portbuses.end()) {
    if (!index) {
      return p->second;
    } else {
      return (*(dynamic_cast<LibPortBus*>(p->second)))[index.value()];
    }
  }

  return nullptr;
}

/**
 * @brief Find the liberty arc match from port name and to port name.
 *
 * @param from_port_name
 * @param to_port_name
 * @param timing_type
 * @return unsigned 1 if success, 0 else fail.
 */
std::optional<LibArcSet*> LibCell::findLibertyArcSet(const char* from_port_name, const char* to_port_name, LibArc::TimingType timing_type)
{
  for (auto& cell_arc_set : _cell_arcs) {
    auto* cell_arc = cell_arc_set->front();

    if (isEqual(from_port_name, cell_arc->get_src_port()) && isEqual(to_port_name, cell_arc->get_snk_port())
        && (timing_type == cell_arc->get_timing_type())) {
      return cell_arc_set.get();
    }
  }

  return std::nullopt;
}

/**
 * @brief Find the liberty arc match from port name and to port name.
 *
 * @param from_port_name
 * @param to_port_name
 * @return unsigned 1 if success, 0 else fail.
 */
std::optional<LibArcSet*> LibCell::findLibertyArcSet(const char* from_port_name, const char* to_port_name)
{
  for (auto& cell_arc_set : _cell_arcs) {
    auto* cell_arc = cell_arc_set->front();

    if (isEqual(from_port_name, cell_arc->get_src_port()) && isEqual(to_port_name, cell_arc->get_snk_port())) {
      return cell_arc_set.get();
    }
  }

  return std::nullopt;
}

/**
 * @brief Find the liberty arc set of to port name.
 *
 * @param to_port_name
 * @return std::vector<LibArcSet*>
 */
std::vector<LibArcSet*> LibCell::findLibertyArcSet(const char* to_port_name)
{
  std::vector<LibArcSet*> ret_value;
  for (auto& cell_arc_set : _cell_arcs) {
    auto* cell_arc = cell_arc_set->front();

    if (isEqual(to_port_name, cell_arc->get_snk_port())) {
      ret_value.emplace_back(cell_arc_set.get());
    }
  }

  return ret_value;
}

/**
 * @brief Find the liberty arc match from port name and to port name.
 *
 * @param from_port_name
 * @param to_port_name
 * @return unsigned 1 if success, 0 else fail.
 */
std::optional<LibPowerArcSet*> LibCell::findLibertyPowerArcSet(const char* from_port_name, const char* to_port_name)
{
  for (auto& cell_power_arc_set : _cell_power_arcs) {
    auto* cell_power_arc = cell_power_arc_set->front();

    if (isEqual(from_port_name, cell_power_arc->get_src_port()) && isEqual(to_port_name, cell_power_arc->get_snk_port())) {
      return cell_power_arc_set.get();
    }
  }

  return std::nullopt;
}

/**
 * @brief Get the buffer port input port and output port.
 *
 * @param input
 * @param output
 */
void LibCell::bufferPorts(LibPort*& input, LibPort*& output)
{
  input = nullptr;
  output = nullptr;
  for (auto& port : _cell_ports) {
    if (port->isInput()) {
      if (input) {
        // More than one input.
        input = nullptr;
        output = nullptr;
        break;
      }
      input = port.get();
    } else if (port->isOutput()) {
      if (output) {
        // More than one output.
        input = nullptr;
        output = nullptr;
        break;
      }
      output = port.get();
    }
  }
}

/**
 * @brief Judge cell is buffer.
 *
 * @param input
 * @param output
 * @return true
 * @return false
 */
bool LibCell::hasBufferFunc(LibPort* input, LibPort* output)
{
  auto* func_expr = output->get_func_expr();
  return func_expr && func_expr->op == LibertyExprOp::kBuffer;
}

/**
 * @brief Judge cell is inverter.
 *
 * @param input
 * @param output
 * @return true
 * @return false
 */
bool LibCell::hasInverterFunc(LibPort* input, LibPort* output)
{
  auto* func_expr = output->get_func_expr();
  return func_expr && func_expr->op == LibertyExprOp::kNot;
}

/**
 * @brief Judge the buffer is cell.
 *
 * @return true
 * @return false
 */
bool LibCell::isBuffer()
{
  LibPort* input;
  LibPort* output;
  bufferPorts(input, output);
  return input && output && hasBufferFunc(input, output);
}

/**
 * @brief Judge the buffer is inverter.
 *
 * @return true
 * @return false
 */
bool LibCell::isInverter()
{
  LibPort* input;
  LibPort* output;
  bufferPorts(input, output);
  return input && output && hasInverterFunc(input, output);
}

/**
 * @brief judge whether cell is seq cell.
 * @return true
 * @return false
 */
bool LibCell::isSequentialCell()
{
  for (auto& liberty_arc_set : _cell_arcs) {
    auto& lib_arc = liberty_arc_set->get_arcs().front();
    if (lib_arc->isCheckArc()) {
      return true;
    }
  }
  return false;
}

/**
 * @brief judge whether the cell is ICG(Intergrated Clock Gating Cell).
 * @return true
 * @return false
 */
bool LibCell::isICG()
{
  if (_is_clock_gating_integrated_cell) {
    return true;
  }
  bool has_check_arc = false;
  bool has_combinational_clock_to_output_arc = false;
  for (auto& liberty_arc_set : _cell_arcs) {
    if (liberty_arc_set->get_arcs().empty()) {
      continue;
    }
    auto& lib_arc = liberty_arc_set->get_arcs().front();
    if (lib_arc->isClockGateCheckArc()) {
      return true;
    }

    has_check_arc = has_check_arc || lib_arc->isCheckArc();
    LibArc::TimingType timing_type = lib_arc->get_timing_type();
    bool is_combinational_arc = timing_type == LibArc::TimingType::kCombRise || timing_type == LibArc::TimingType::kCombFall
                                || timing_type == LibArc::TimingType::kComb;
    if (!is_combinational_arc) {
      continue;
    }
    LibPort* source_port = get_cell_port_or_port_bus(lib_arc->get_src_port());
    LibPort* sink_port = get_cell_port_or_port_bus(lib_arc->get_snk_port());
    has_combinational_clock_to_output_arc
        = has_combinational_clock_to_output_arc
          || (source_port != nullptr && sink_port != nullptr && source_port->isClock() && sink_port->isOutput());
  }

  // Some libraries omit the clock_gating_integrated_cell and clock_gate_* attributes.
  // Their ICG cells are still identifiable by a sequential check arc and a combinational
  // clock-input-to-output arc (for example, CK -> ECK).
  return has_check_arc && has_combinational_clock_to_output_arc;
}

/**
 * @brief convert table power to mw unit.
 *
 * @param query_table_power
 * @return double
 */
double LibCell::convertTablePowerToMw(double query_table_power)
{
  auto* the_lib = get_owner_lib();

  double power_mw = query_table_power;
  if (the_lib->get_cap_unit() == CapacitiveUnit::kFF) {
    power_mw = query_table_power / 1000.0;  // convert to mW.
  }

  return power_mw;
}

/**
 * @brief Convert an internal_power table entry to energy per transition in mW*ns (pJ).
 *
 * CTS and iPW callers multiply this value by transitions/ns to get averaged
 * power in mW.
 *
 * @param query_table_power
 * @return double
 */
double LibCell::convertInternalPowerTableToMwNs(double query_table_power)
{
  return query_table_power * get_owner_lib()->get_internal_energy_pj_scale();
}

/**
 * @brief Volts per library voltage unit. A library without voltage_unit uses 1V.
 */
double LibLibrary::get_voltage_unit_v_scale() const
{
  if (!_voltage_unit_name) {
    return 1.0;
  }
  const std::string& unit = *_voltage_unit_name;
  std::istringstream input(unit);
  double scale = 0.0;
  std::string suffix;
  std::string extra;
  if (!(input >> scale >> suffix) || (input >> extra) || !std::isfinite(scale) || scale <= 0.0) {
    throw std::runtime_error("invalid voltage_unit " + unit + " in library " + _lib_name);
  }
  if (suffix == "mV" || suffix == "mv") {
    scale *= 1E-3;
  } else if (suffix == "uV" || suffix == "uv") {
    scale *= 1E-6;
  } else if (suffix != "V" && suffix != "v") {
    throw std::runtime_error("unsupported voltage_unit " + unit + " in library " + _lib_name);
  }
  return scale;
}

/**
 * @brief pJ per internal_power table unit, which is voltage_unit^2 * capacitive_load_unit.
 */
double LibLibrary::get_internal_energy_pj_scale() const
{
  const double voltage_scale = get_voltage_unit_v_scale();
  const double cap_pf_scale = _cap_unit == CapacitiveUnit::kFF ? 1E-3 : 1.0;
  return voltage_scale * voltage_scale * cap_pf_scale;
}

LibWireLoad::LibWireLoad(const char* wire_load_name) : _wire_load_name(wire_load_name)
{
}

std::string LibArc::timingTypeToString(TimingType timing_type)
{
  switch (timing_type) {
    case TimingType::kSetupRising:
      return "setup_rising";
    case TimingType::kHoldRising:
      return "hold_rising";
    case TimingType::kRecoveryRising:
      return "recovery_rising";
    case TimingType::kRemovalRising:
      return "removal_rising";
    case TimingType::kRisingEdge:
      return "rising_edge";
    case TimingType::kPreset:
      return "preset";
    case TimingType::kClear:
      return "clear";
    case TimingType::kThreeStateEnable:
      return "three_state_enable";
    case TimingType::kThreeStateEnableRise:
      return "three_state_enable_rise";
    case TimingType::kThreeStateEnableFall:
      return "three_state_enable_fall";
    case TimingType::kThreeStateDisable:
      return "three_state_disable";
    case TimingType::kThreeStateDisableRise:
      return "three_state_disable_rise";
    case TimingType::kThreeStateDisableFall:
      return "three_state_disable_fall";
    case TimingType::kSetupFalling:
      return "setup_falling";
    case TimingType::kHoldFalling:
      return "hold_falling";
    case TimingType::kRecoveryFalling:
      return "recovery_falling";
    case TimingType::kRemovalFalling:
      return "removal_falling";
    case TimingType::kFallingEdge:
      return "falling_edge";
    case TimingType::kMinPulseWidth:
      return "min_pulse_width";
    case TimingType::kCombRise:
      return "comb_rise";
    case TimingType::kCombFall:
      return "comb_fall";
    case TimingType::kComb:
      return "comb";
    case TimingType::kNonSeqSetupRising:
      return "non_seq_setup_rising";
    case TimingType::kNonSeqSetupFalling:
      return "non_seq_setup_falling";
    case TimingType::kNonSeqHoldRising:
      return "non_seq_hold_rising";
    case TimingType::kNonSeqHoldFalling:
      return "non_seq_hold_falling";
    case TimingType::kSkewRising:
      return "skew_rising";
    case TimingType::kSkewFalling:
      return "skew_falling";
    case TimingType::kMinimunPeriod:
      return "minimun_period";
    case TimingType::kMaxClockTree:
      return "max_clock_tree";
    case TimingType::kMinClockTree:
      return "min_clock_tree";
    case TimingType::kNoChangeHighHigh:
      return "no_change_high_high";
    case TimingType::kNoChangeHighLow:
      return "no_change_high_low";
  }
  return "default";
}

LibLutTableTemplate::LibLutTableTemplate(const char* template_name) : _template_name(template_name)
{
}

const std::map<std::string_view, LibLutTableTemplate::Variable> LibLutTableTemplate::_str2var
    = {{"total_output_net_capacitance", LibLutTableTemplate::Variable::TOTAL_OUTPUT_NET_CAPACITANCE},
       {"input_net_transition", LibLutTableTemplate::Variable::INPUT_NET_TRANSITION},
       {"related_pin_transition", LibLutTableTemplate::Variable::RELATED_PIN_TRANSITION},
       {"constrained_pin_transition", LibLutTableTemplate::Variable::CONSTRAINED_PIN_TRANSITION},
       {"input_transition_time", LibLutTableTemplate::Variable::INPUT_TRANSITION_TIME},
       {"time", LibLutTableTemplate::Variable::TIME},
       {"input_voltage", LibLutTableTemplate::Variable::INPUT_VOLTAGE},
       {"output_voltage", LibLutTableTemplate::Variable::OUTPUT_VOLTAGE},
       {"input_noise_height", LibLutTableTemplate::Variable::INPUT_NOISE_HEIGHT},
       {"input_noise_width", LibLutTableTemplate::Variable::INPUT_NOISE_WIDTH},
       {"normalized_voltage", LibLutTableTemplate::Variable::NORMALIZED_VOLTAGE},
       {"equal_or_opposite_output_net_capacitance", LibLutTableTemplate::Variable::EQUAL_OR_OPPOSITE_OUTPUT_NET_CAPACITANCE}};

LibCurrentTemplate::LibCurrentTemplate(const char* template_name) : LibLutTableTemplate(template_name)
{
}

/**
 * @brief Load liberty with C++ parse API.
 *
 * @param file_name
 * @return std::unique_ptr<LibLibrary>
 */
LibertyReader Lib::loadLibertyWithCppParser(const char* file_name)
{
  // LOG_INFO << "Load lib " << file_name << " start.";

  LibertyReader liberty_reader(file_name);
  unsigned is_success = liberty_reader.readLib();
  if (!is_success) {
    ECCLOG.error(ecc::Loc::current(), "read lib ", file_name, " failed.");
  }

  // LOG_INFO << "Load lib " << file_name << " finish.";
  return liberty_reader;
}

}  // namespace idb

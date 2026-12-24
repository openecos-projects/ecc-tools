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
#include <cmath>

#include "STAInterface.hpp"
#include "tcl_sta.h"
#include "tcl_util.h"

namespace tcl {

// public

TclInitSTA::TclInitSTA(const char* cmd_name) : TclCmd(cmd_name)
{
  _config_list.push_back(std::make_pair("-hierarchy_verilog", ValueType::kString));
  // std::string temp_directory_path;  // required
  _config_list.push_back(std::make_pair("-temp_directory_path", ValueType::kString));
  // int32_t thread_number;            // optional
  _config_list.push_back(std::make_pair("-thread_number", ValueType::kInt));
  _config_list.push_back(std::make_pair("-output_sdf", ValueType::kString));
  _config_list.push_back(std::make_pair("-input_pins", ValueType::kString));
  // int32_t output_timing_reports;     // optional
  _config_list.push_back(std::make_pair("-output_timing_reports", ValueType::kInt));
  // int32_t output_timing_features;    // optional
  _config_list.push_back(std::make_pair("-output_timing_features", ValueType::kInt));
  // int32_t timing_path_limit;         // optional
  _config_list.push_back(std::make_pair("-timing_path_limit", ValueType::kInt));
  // int32_t min_slew_degradation;     // optional
  _config_list.push_back(std::make_pair("-min_slew_degradation", ValueType::kString));
  _config_list.push_back(std::make_pair("-adjust_driver_resistance", ValueType::kString));
  _config_list.push_back(std::make_pair("-small_net_limit_ps", ValueType::kDouble));
  _config_list.push_back(std::make_pair("-check_constant_capacitance", ValueType::kString));
  // std::string timing_corner;         // optional
  _config_list.push_back(std::make_pair("-timing_corner", ValueType::kString));
  // int32_t max_paths;                 // optional
  _config_list.push_back(std::make_pair("-max_paths", ValueType::kInt));
  // int32_t nworst;                    // optional
  _config_list.push_back(std::make_pair("-nworst", ValueType::kInt));
  // double slack_lesser_than;          // optional
  _config_list.push_back(std::make_pair("-slack_lesser_than", ValueType::kDouble));
  // double slack_greater_than;         // optional
  _config_list.push_back(std::make_pair("-slack_greater_than", ValueType::kDouble));
  // compatibility aliases
  _config_list.push_back(std::make_pair("-max_path", ValueType::kInt));
  _config_list.push_back(std::make_pair("-path_report_number", ValueType::kInt));
  TclUtil::addOption(this, _config_list);
}

unsigned TclInitSTA::exec()
{
  if (!check()) {
    return 0;
  }
  std::map<std::string, std::any> config_map = TclUtil::getConfigMap(this, _config_list);
  if (config_map.contains("-small_net_limit_ps")) {
    const double value = std::any_cast<double>(config_map.at("-small_net_limit_ps"));
    if (!std::isfinite(value) || value < 0.) {
      Tcl_SetObjResult(ecc::ScriptEngine::getOrCreateInstance()->get_interp(),
                       Tcl_NewStringObj("-small_net_limit_ps must be finite and nonnegative", -1));
      return 0;
    }
  }
  for (const std::string key : {"-output_sdf", "-input_pins", "-min_slew_degradation", "-adjust_driver_resistance", "-check_constant_capacitance"}) {
    if (!config_map.contains(key))
      continue;
    std::string value = std::any_cast<std::string>(config_map.at(key));
    if ((key == "-output_sdf" || key == "-input_pins") && (value == "true" || value == "false"))
      value = value == "true" ? "1" : "0";
    if (value != "0" && value != "1") {
      const std::string message = key + " must be 0 or 1";
      Tcl_SetObjResult(ecc::ScriptEngine::getOrCreateInstance()->get_interp(), Tcl_NewStringObj(message.c_str(), -1));
      return 0;
    }
    config_map[key] = int32_t(value == "1");
  }
  config_map.try_emplace("-input_pins", true);
  try {
    if (!STAI.initSTA(config_map)) {
      Tcl_SetObjResult(ecc::ScriptEngine::getOrCreateInstance()->get_interp(),
                       Tcl_NewStringObj("native STA initialization rejected SDC constraints", -1));
      STAI.destroySTA();
      return 0;
    }
  } catch (const std::exception& error) {
    const std::string diagnostic = error.what();
    STAI.destroySTA();
    Tcl_SetObjResult(ecc::ScriptEngine::getOrCreateInstance()->get_interp(), Tcl_NewStringObj(diagnostic.c_str(), -1));
    return 0;
  }
  return 1;
}

// private

}  // namespace tcl

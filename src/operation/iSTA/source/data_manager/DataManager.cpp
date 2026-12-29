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
// WHETHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT,
// MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
//
// See the Mulan PSL v2 for more details.
// ***************************************************************************************
#include "DataManager.hpp"

#include <omp.h>

#include <algorithm>
#include <any>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <map>
#include <stdexcept>
#include <string>
#include <utility>

#include "Logger.hpp"
#include "Monitor.hpp"
#include "Utility.hpp"
#include "network/LinkNetwork.hpp"

namespace ista {

StringTable& Pin::sessionStrings()
{
  if (!DataManager::isInitialized())
    throw std::logic_error("Pin name access without a table requires an active iSTA session");
  return STADM.getStringTable();
}

// public

void DataManager::initInst()
{
  if (_dm_instance == nullptr) {
    _dm_instance = new DataManager();
  }
}

DataManager& DataManager::getInst()
{
  if (_dm_instance == nullptr) {
    STALOG.error(Loc::current(), "The instance not initialized!");
  }
  return *_dm_instance;
}

void DataManager::destroyInst()
{
  if (_dm_instance != nullptr) {
    delete _dm_instance;
    _dm_instance = nullptr;
  }
}

// function

DataManager::ReportSwitches DataManager::readReportSwitches(const std::map<std::string, std::any>& config_map)
{
  const auto read_switch = [&](const std::string& key, bool fallback) {
    const auto it = config_map.find(key);
    if (it == config_map.end())
      return fallback;
    if (const auto* flag = std::any_cast<bool>(&it->second))
      return *flag;
    // The ECCDB command layer forwards string-valued JSON options verbatim.
    if (const auto* text = std::any_cast<std::string>(&it->second)) {
      if (*text == "1" || *text == "true")
        return true;
      if (*text == "0" || *text == "false")
        return false;
    }
    const auto* value = std::any_cast<int32_t>(&it->second);
    if (!value || (*value != 0 && *value != 1))
      throw std::invalid_argument(key + " must be 0 or 1");
    return *value != 0;
  };
  const bool include = read_switch("-include_input_pins", false);
  const bool input_pins = read_switch("-input_pins", include);
  if (config_map.contains("-include_input_pins") && input_pins != include)
    throw std::invalid_argument("conflicting -input_pins and -include_input_pins values");
  return {.output_sdf = read_switch("-output_sdf", true), .input_pins = input_pins};
}

void DataManager::readConfig(std::map<std::string, std::any>& config_map)
{
  const double small_net_limit = STAUTIL.getConfigValue<double>(config_map, "-small_net_limit_ps", Config{}.small_net_limit_ps);
  if (!std::isfinite(small_net_limit) || small_net_limit < 0.)
    throw std::invalid_argument("-small_net_limit_ps must be finite and nonnegative");
  const auto switches = readReportSwitches(config_map);
  Config& config = _config;
  /////////////////////////////////////////////
  config.temp_directory_path = STAUTIL.getConfigValue<std::string>(config_map, "-temp_directory_path", "./sta_temp_directory");
  // Query available CPUs on each init. omp_get_max_threads() can still
  // reflect an explicit thread count from the previous STA session.
  const int available_threads = std::max(1, std::min(omp_get_num_procs(), omp_get_thread_limit()));
  config.thread_number = STAUTIL.getConfigValue<int32_t>(config_map, "-thread_number", available_threads);
  config.output_sdf = switches.output_sdf;
  config.input_pins = switches.input_pins;
  config.output_timing_reports = STAUTIL.getConfigValue<int32_t>(config_map, "-output_timing_reports", 1);
  config.output_timing_features = STAUTIL.getConfigValue<int32_t>(config_map, "-output_timing_features", 1);
  config.output_parasitic_usage
      = config_map.contains("-output_parasitic_usage") && STAUTIL.getConfigValue<int32_t>(config_map, "-output_parasitic_usage", 0) != 0;
  config.timing_path_limit = STAUTIL.getConfigValue<int32_t>(config_map, "-timing_path_limit", 20);
  config.min_slew_degradation = STAUTIL.getConfigValue<int32_t>(config_map, "-min_slew_degradation", 0);
  config.adjust_driver_resistance = STAUTIL.getConfigValue<int32_t>(config_map, "-adjust_driver_resistance", 0);
  config.small_net_limit_ps = small_net_limit;
  config.check_constant_capacitance = STAUTIL.getConfigValue<int32_t>(config_map, "-check_constant_capacitance", 0);
  config.timing_corner = STAUTIL.getConfigValue<std::string>(config_map, "-timing_corner", "");
  config.min_lib_paths = STAUTIL.getConfigValue<std::vector<std::string>>(config_map, "-min_lib_paths", {});
  config.is_path_report_number_specified = STAUTIL.exist(config_map, std::string("-max_paths")) || STAUTIL.exist(config_map, std::string("-max_path"))
                                           || STAUTIL.exist(config_map, std::string("-path_report_number"));
  config.path_report_number = STAUTIL.getConfigValue<int32_t>(config_map, "-max_paths", 1);
  if (STAUTIL.exist(config_map, std::string("-max_path"))) {
    config.path_report_number = std::any_cast<int32_t>(config_map["-max_path"]);
  }
  if (STAUTIL.exist(config_map, std::string("-path_report_number"))) {
    config.path_report_number = std::any_cast<int32_t>(config_map["-path_report_number"]);
  }
  config.endpoint_path_report_number = STAUTIL.getConfigValue<int32_t>(config_map, "-nworst", 1);
  if (!config.is_path_report_number_specified && config.endpoint_path_report_number > 1) {
    config.path_report_number = config.endpoint_path_report_number;
  }
  config.has_timing_report_slack_lesser_than = STAUTIL.exist(config_map, std::string("-slack_lesser_than"));
  if (config.has_timing_report_slack_lesser_than) {
    config.timing_report_slack_lesser_than = std::any_cast<double>(config_map["-slack_lesser_than"]);
  }
  config.has_timing_report_slack_greater_than = STAUTIL.exist(config_map, std::string("-slack_greater_than"));
  if (config.has_timing_report_slack_greater_than) {
    config.timing_report_slack_greater_than = std::any_cast<double>(config_map["-slack_greater_than"]);
  }
  omp_set_num_threads(std::max(config.thread_number, 1));
  /////////////////////////////////////////////
}

// private

DataManager* DataManager::_dm_instance = nullptr;

#if 1  // build

void DataManager::buildDesign(bool copy_instance_timing_tables)
{
  buildConfig();
  LinkNetwork(_database.network(), _database.liberty(), copy_instance_timing_tables).link();
  printConfig();
  printDatabase();
}

void DataManager::ensureSdcNetwork(std::string_view command)
{
  ++_sdc_network_requests;
  if (_load_sdc_network) {
    if (_first_sdc_network_promotion_command.empty())
      _first_sdc_network_promotion_command = command;
    _load_sdc_network();
    _load_sdc_network = {};
  }
}

void DataManager::buildConfig()
{
  /////////////////////////////////////////////
  // **********        STA        ********** //
  _config.temp_directory_path = std::filesystem::absolute(_config.temp_directory_path);
  _config.temp_directory_path += "/";
  _config.log_file_path = _config.temp_directory_path + "sta.log";
  _config.path_report_number = std::max(_config.path_report_number, 1);
  _config.endpoint_path_report_number = std::max(_config.endpoint_path_report_number, 1);
  _config.timing_path_limit = std::max(_config.timing_path_limit, 0);
  // **********    DataManager    ********** //
  _config.dm_temp_directory_path = _config.temp_directory_path + "data_manager/";
  // **********   GraphBuilder    ********** //
  _config.gb_temp_directory_path = _config.temp_directory_path + "graph_builder/";
  // ********* DelayCalculator   ********* //
  _config.dc_temp_directory_path = _config.temp_directory_path + "delay_calculator/";
  // ******** ClockPropagator    ********* //
  _config.cp_temp_directory_path = _config.temp_directory_path + "clock_propagator/";
  // ********* DataPropagator   ********* //
  _config.tp_temp_directory_path = _config.temp_directory_path + "timing_propagator/";
  // ********** TimingAnalyzer   ********* //
  _config.ta_temp_directory_path = _config.temp_directory_path + "timing_analyzer/";
  // ******* TimingCharacterizer ******* //
  _config.tc_temp_directory_path = _config.temp_directory_path + "timing_characterizer/";
  // **********  TimingReporter   ********** //
  _config.tr_temp_directory_path = _config.temp_directory_path + "timing_reporter/";
  // ************  SdfWriter  ************* //
  _config.sw_temp_directory_path = _config.temp_directory_path + "sdf_writer/";
  /////////////////////////////////////////////
  // **********        STA        ********** //
  // The caller owns the parent directory. Refresh only the fixed STA output
  // subdirectories; inputs and other files in the parent must survive init.
  // Do not append '/' here: remove_all must unlink a child symlink rather than
  // traversing its target.
  for (const char* name : {"data_manager", "graph_builder", "delay_calculator", "clock_propagator", "timing_propagator", "timing_analyzer",
                           "timing_characterizer", "timing_reporter", "sdf_writer"}) {
    STAUTIL.removeDir((std::filesystem::path(_config.temp_directory_path) / name).string());
  }
  STAUTIL.createDir(_config.temp_directory_path);
  STAUTIL.createDirByFile(_config.log_file_path);
  // **********    DataManager    ********** //
  STAUTIL.createDir(_config.dm_temp_directory_path);
  // **********   GraphBuilder    ********** //
  STAUTIL.createDir(_config.gb_temp_directory_path);
  // ********* DelayCalculator   ********* //
  STAUTIL.createDir(_config.dc_temp_directory_path);
  // ******** ClockPropagator    ********* //
  STAUTIL.createDir(_config.cp_temp_directory_path);
  // ********* DataPropagator   ********* //
  STAUTIL.createDir(_config.tp_temp_directory_path);
  // ********** TimingAnalyzer   ********* //
  STAUTIL.createDir(_config.ta_temp_directory_path);
  // ******* TimingCharacterizer ******* //
  STAUTIL.createDir(_config.tc_temp_directory_path);
  // **********  TimingReporter   ********** //
  STAUTIL.createDir(_config.tr_temp_directory_path);
  // ************  SdfWriter  ************* //
  STAUTIL.createDir(_config.sw_temp_directory_path);
  /////////////////////////////////////////////
  STALOG.openLogFileStream(_config.log_file_path);
}

void DataManager::printConfig()
{
  /////////////////////////////////////////////
  // **********        STA        ********** //
  STALOG.info(Loc::current(), STAUTIL.getSpaceByTabNum(0), "STA_CONFIG_INPUT");
  STALOG.info(Loc::current(), STAUTIL.getSpaceByTabNum(1), "temp_directory_path");
  STALOG.info(Loc::current(), STAUTIL.getSpaceByTabNum(2), _config.temp_directory_path);
  STALOG.info(Loc::current(), STAUTIL.getSpaceByTabNum(1), "thread_number");
  STALOG.info(Loc::current(), STAUTIL.getSpaceByTabNum(2), _config.thread_number);
  STALOG.info(Loc::current(), STAUTIL.getSpaceByTabNum(1), "path_report_number");
  STALOG.info(Loc::current(), STAUTIL.getSpaceByTabNum(2), _config.path_report_number);
  STALOG.info(Loc::current(), STAUTIL.getSpaceByTabNum(1), "endpoint_path_report_number");
  STALOG.info(Loc::current(), STAUTIL.getSpaceByTabNum(2), _config.endpoint_path_report_number);
  STALOG.info(Loc::current(), STAUTIL.getSpaceByTabNum(1), "has_timing_report_slack_lesser_than");
  STALOG.info(Loc::current(), STAUTIL.getSpaceByTabNum(2), _config.has_timing_report_slack_lesser_than);
  STALOG.info(Loc::current(), STAUTIL.getSpaceByTabNum(1), "timing_report_slack_lesser_than");
  STALOG.info(Loc::current(), STAUTIL.getSpaceByTabNum(2), _config.timing_report_slack_lesser_than);
  STALOG.info(Loc::current(), STAUTIL.getSpaceByTabNum(1), "has_timing_report_slack_greater_than");
  STALOG.info(Loc::current(), STAUTIL.getSpaceByTabNum(2), _config.has_timing_report_slack_greater_than);
  STALOG.info(Loc::current(), STAUTIL.getSpaceByTabNum(1), "timing_report_slack_greater_than");
  STALOG.info(Loc::current(), STAUTIL.getSpaceByTabNum(2), _config.timing_report_slack_greater_than);
  STALOG.info(Loc::current(), STAUTIL.getSpaceByTabNum(1), "output_sdf");
  STALOG.info(Loc::current(), STAUTIL.getSpaceByTabNum(2), _config.output_sdf);
  STALOG.info(Loc::current(), STAUTIL.getSpaceByTabNum(1), "output_timing_reports");
  STALOG.info(Loc::current(), STAUTIL.getSpaceByTabNum(2), _config.output_timing_reports);
  STALOG.info(Loc::current(), STAUTIL.getSpaceByTabNum(1), "output_timing_features");
  STALOG.info(Loc::current(), STAUTIL.getSpaceByTabNum(2), _config.output_timing_features);
  STALOG.info(Loc::current(), STAUTIL.getSpaceByTabNum(1), "min_slew_degradation");
  STALOG.info(Loc::current(), STAUTIL.getSpaceByTabNum(2), _config.min_slew_degradation);
  STALOG.info(Loc::current(), STAUTIL.getSpaceByTabNum(1), "adjust_driver_resistance");
  STALOG.info(Loc::current(), STAUTIL.getSpaceByTabNum(2), _config.adjust_driver_resistance);
  STALOG.info(Loc::current(), "  small_net_limit_ps: ", _config.small_net_limit_ps);
  STALOG.info(Loc::current(), "  check_constant_capacitance: ", _config.check_constant_capacitance);
  STALOG.info(Loc::current(), STAUTIL.getSpaceByTabNum(1), "timing_path_limit");
  STALOG.info(Loc::current(), STAUTIL.getSpaceByTabNum(2), _config.timing_path_limit);
  // **********        STA        ********** //
  STALOG.info(Loc::current(), STAUTIL.getSpaceByTabNum(0), "STA_CONFIG_BUILD");
  STALOG.info(Loc::current(), STAUTIL.getSpaceByTabNum(1), "log_file_path");
  STALOG.info(Loc::current(), STAUTIL.getSpaceByTabNum(2), _config.log_file_path);
  // **********    DataManager    ********** //
  STALOG.info(Loc::current(), STAUTIL.getSpaceByTabNum(1), "DataManager");
  STALOG.info(Loc::current(), STAUTIL.getSpaceByTabNum(2), "dm_temp_directory_path");
  STALOG.info(Loc::current(), STAUTIL.getSpaceByTabNum(3), _config.dm_temp_directory_path);
  // **********   GraphBuilder    ********** //
  STALOG.info(Loc::current(), STAUTIL.getSpaceByTabNum(1), "GraphBuilder");
  STALOG.info(Loc::current(), STAUTIL.getSpaceByTabNum(2), "gb_temp_directory_path");
  STALOG.info(Loc::current(), STAUTIL.getSpaceByTabNum(3), _config.gb_temp_directory_path);
  // ********* DelayCalculator   ********* //
  STALOG.info(Loc::current(), STAUTIL.getSpaceByTabNum(1), "ArcDelayCalculator");
  STALOG.info(Loc::current(), STAUTIL.getSpaceByTabNum(2), "dc_temp_directory_path");
  STALOG.info(Loc::current(), STAUTIL.getSpaceByTabNum(3), _config.dc_temp_directory_path);
  // ******** ClockPropagator    ********* //
  STALOG.info(Loc::current(), STAUTIL.getSpaceByTabNum(1), "ClockPropagator");
  STALOG.info(Loc::current(), STAUTIL.getSpaceByTabNum(2), "cp_temp_directory_path");
  STALOG.info(Loc::current(), STAUTIL.getSpaceByTabNum(3), _config.cp_temp_directory_path);
  // ********* DataPropagator   ********* //
  STALOG.info(Loc::current(), STAUTIL.getSpaceByTabNum(1), "DataPropagator");
  STALOG.info(Loc::current(), STAUTIL.getSpaceByTabNum(2), "tp_temp_directory_path");
  STALOG.info(Loc::current(), STAUTIL.getSpaceByTabNum(3), _config.tp_temp_directory_path);
  // ********** TimingAnalyzer   ********* //
  STALOG.info(Loc::current(), STAUTIL.getSpaceByTabNum(1), "TimingAnalyzer");
  STALOG.info(Loc::current(), STAUTIL.getSpaceByTabNum(2), "ta_temp_directory_path");
  STALOG.info(Loc::current(), STAUTIL.getSpaceByTabNum(3), _config.ta_temp_directory_path);
  // ******* TimingCharacterizer ******* //
  STALOG.info(Loc::current(), STAUTIL.getSpaceByTabNum(1), "TimingCharacterizer");
  STALOG.info(Loc::current(), STAUTIL.getSpaceByTabNum(2), "tc_temp_directory_path");
  STALOG.info(Loc::current(), STAUTIL.getSpaceByTabNum(3), _config.tc_temp_directory_path);
  // **********  TimingReporter   ********** //
  STALOG.info(Loc::current(), STAUTIL.getSpaceByTabNum(1), "TimingReporter");
  STALOG.info(Loc::current(), STAUTIL.getSpaceByTabNum(2), "tr_temp_directory_path");
  STALOG.info(Loc::current(), STAUTIL.getSpaceByTabNum(3), _config.tr_temp_directory_path);
  // ************  SdfWriter  ************* //
  STALOG.info(Loc::current(), STAUTIL.getSpaceByTabNum(1), "SdfWriter");
  STALOG.info(Loc::current(), STAUTIL.getSpaceByTabNum(2), "sw_temp_directory_path");
  STALOG.info(Loc::current(), STAUTIL.getSpaceByTabNum(3), _config.sw_temp_directory_path);
  /////////////////////////////////////////////
}

void DataManager::printDatabase()
{
  std::size_t port_num = 0;
  for (std::pair<const std::string, Pin>& pin_pair : _database.network().pins()) {
    if (pin_pair.second.get_is_port()) {
      port_num++;
    }
  }
  /////////////////////////////////////////////
  // **********        STA        ********** //
  STALOG.info(Loc::current(), STAUTIL.getSpaceByTabNum(0), "STA_DATABASE");
  STALOG.info(Loc::current(), STAUTIL.getSpaceByTabNum(1), "design_name");
  STALOG.info(Loc::current(), STAUTIL.getSpaceByTabNum(2), _database.network().name());
  STALOG.info(Loc::current(), STAUTIL.getSpaceByTabNum(1), "instance_num");
  STALOG.info(Loc::current(), STAUTIL.getSpaceByTabNum(2), _database.network().instances().size());
  STALOG.info(Loc::current(), STAUTIL.getSpaceByTabNum(1), "port_num");
  STALOG.info(Loc::current(), STAUTIL.getSpaceByTabNum(2), port_num);
  STALOG.info(Loc::current(), STAUTIL.getSpaceByTabNum(1), "pin_num");
  STALOG.info(Loc::current(), STAUTIL.getSpaceByTabNum(2), _database.network().pins().size());
  STALOG.info(Loc::current(), STAUTIL.getSpaceByTabNum(1), "net_num");
  STALOG.info(Loc::current(), STAUTIL.getSpaceByTabNum(2), _database.network().nets().size());
  /////////////////////////////////////////////
}

#endif

}  // namespace ista

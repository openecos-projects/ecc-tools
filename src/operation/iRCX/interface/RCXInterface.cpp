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
#include "RCXInterface.hpp"

#include "CapExtractor.hpp"
#include "CompareSpefTool.hh"
#include "Corner.hpp"
#include "CornerData.hpp"
#include "DataManager.hpp"
#include "DumpNetShapeTool.hh"
#include "EnvBuilder.hpp"
#include "LayerShape.hpp"
#include "Logger.hpp"
#include "Monitor.hpp"
#include "PlotSpefTool.hh"
#include "RCXHeader.hpp"
#include "RCXReplay.hpp"
#include "ResExtractor.hpp"
#include "RunRCXFromTopologyTool.hh"
#include "SPEFSanitizer.hpp"
#include "SPEFWriter.hpp"
#include "TopoBuilder.hpp"
#include "Utility.hpp"
#include "VarProcessor.hpp"
#include "config/CompareSpefConfig.hh"
#include "config/PlotSpefConfig.hh"
#include "config/RunRCXFromTopologyConfig.hh"

namespace ircx {

int32_t RCXInterface::normalizeThreadNumber(const nlohmann::json& config_json)
{
  // 使用当前运行环境的线程上限做保护。
  int32_t safe_thread_limit = std::max(1, omp_get_num_procs());
  const int32_t omp_thread_limit = omp_get_thread_limit();
  if (omp_thread_limit > 0) {
    safe_thread_limit = std::min(safe_thread_limit, omp_thread_limit);
  }

  if (!config_json.contains("thread_num")) {
    RCXLOG.warn(Loc::current(), "RCX config 'thread_num' is missing. Using 1 thread.");
    return 1;
  }

  const nlohmann::json& thread_json = config_json["thread_num"];
  if (!(thread_json.is_number_integer() || thread_json.is_number_unsigned())) {
    RCXLOG.warn(Loc::current(), "RCX config 'thread_num' must be a positive integer. Using 1 thread.");
    return 1;
  }

  if (thread_json.is_number_unsigned()) {
    const std::uint64_t requested_thread_num = thread_json.get<std::uint64_t>();
    if (requested_thread_num == 0) {
      RCXLOG.warn(Loc::current(), "RCX config 'thread_num' is 0, but it must be positive. Using 1 thread.");
      return 1;
    }
    if (requested_thread_num > static_cast<std::uint64_t>(safe_thread_limit)) {
      RCXLOG.warn(Loc::current(), "RCX config 'thread_num' is ", requested_thread_num, ", but this machine/OpenMP runtime allows ", safe_thread_limit,
                  " safe threads. Using ", safe_thread_limit, " threads to avoid CPU oversubscription and resource exhaustion.");
      return safe_thread_limit;
    }
    return static_cast<int32_t>(requested_thread_num);
  }

  const std::int64_t requested_thread_num = thread_json.get<std::int64_t>();
  if (requested_thread_num < 1) {
    RCXLOG.warn(Loc::current(), "RCX config 'thread_num' is ", requested_thread_num, ", but it must be positive. Using 1 thread.");
    return 1;
  }
  if (requested_thread_num > safe_thread_limit) {
    RCXLOG.warn(Loc::current(), "RCX config 'thread_num' is ", requested_thread_num, ", but this machine/OpenMP runtime allows ", safe_thread_limit,
                " safe threads. Using ", safe_thread_limit, " threads to avoid CPU oversubscription and resource exhaustion.");
    return safe_thread_limit;
  }
  return static_cast<int32_t>(requested_thread_num);
}

// public

RCXInterface& RCXInterface::getInst()
{
  if (_rcx_interface_instance == nullptr) {
    _rcx_interface_instance = new RCXInterface();
  }
  return *_rcx_interface_instance;
}

void RCXInterface::destroyInst()
{
  if (_rcx_interface_instance != nullptr) {
    delete _rcx_interface_instance;
    _rcx_interface_instance = nullptr;
  }
}



void RCXInterface::initRCX(std::map<std::string, std::any> config_map)
{
  Logger::initInst();
  // clang-format off
  RCXLOG.info(Loc::current(), ">>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>");
  RCXLOG.info(Loc::current(), "_________________________  __    _____________________________________  ");
  RCXLOG.info(Loc::current(), "___(_)__  __ \\_  ____/_  |/ /    __  ___/__  __/__    |__  __ \\__  __/");
  RCXLOG.info(Loc::current(), "__  /__  /_/ /  /    __    /     _____ \\__  /  __  /| |_  /_/ /_  /    ");
  RCXLOG.info(Loc::current(), "_  / _  _, _// /___  _    |      ____/ /_  /   _  ___ |  _, _/_  /      ");
  RCXLOG.info(Loc::current(), "/_/  /_/ |_| \\____/  /_/|_|      /____/ /_/    /_/  |_/_/ |_| /_/      ");
  RCXLOG.info(Loc::current(), ">>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>");
  // clang-format on
  RCXLOG.printLogFilePath();
  //////////////////////////////////////////////////////
  //////////////////////////////////////////////////////
  //////////////////////////////////////////////////////
  Monitor monitor;
  RCXLOG.info(Loc::current(), "Starting...");

  DataManager::initInst();
  RCXDM.input(config_map);

  RCXLOG.info(Loc::current(), "Completed", monitor.getStatsInfo());
}

void RCXInterface::runRCX()
{
  replay::phase("rc_extraction_started");
  Monitor monitor;
  RCXLOG.info(Loc::current(), "Starting...");

  TopoBuilder::initInst();
  RCXTB.build();
  replay::phase("rc_topology_complete");
  TopoBuilder::destroyInst();

  EnvBuilder::initInst();
  RCXEB.build();
  replay::phase("rc_environment_complete");
  EnvBuilder::destroyInst();

  VarProcessor::initInst();
  RCXVP.process();
  replay::phase("rc_variation_complete");
  VarProcessor::destroyInst();

  ResExtractor::initInst();
  RCXRE.extract();
  replay::phase("resistance_extraction_complete");
  ResExtractor::destroyInst();

  CapExtractor::initInst();
  RCXCE.extract();
  replay::phase("capacitance_extraction_complete");
  CapExtractor::destroyInst();

  SPEFWriter::initInst();
  RCXSW.write();
  replay::phase("spef_export_complete");
  SPEFWriter::destroyInst();

  RCXLOG.info(Loc::current(), "Completed", monitor.getStatsInfo());
}

void RCXInterface::destroyRCX()
{
  Monitor monitor;
  RCXLOG.info(Loc::current(), "Starting...");

  RCXDM.output();
  DataManager::destroyInst();

  RCXLOG.info(Loc::current(), "Completed", monitor.getStatsInfo());

  RCXLOG.printLogFilePath();
  // clang-format off
  RCXLOG.info(Loc::current(), ">>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>");
  RCXLOG.info(Loc::current(), "_________________________  __    _____________________   _____________________  __ ");
  RCXLOG.info(Loc::current(), "___(_)__  __ \\_  ____/_  |/ /    ___  ____/___  _/__  | / /___  _/_  ___/__  / / /");
  RCXLOG.info(Loc::current(), "__  /__  /_/ /  /    __    /     __  /_    __  / __   |/ / __  / _____ \\__  /_/ / ");
  RCXLOG.info(Loc::current(), "_  / _  _, _// /___  _    |      _  __/   __/ /  _  /|  / __/ /  ____/ /_  __  /   ");
  RCXLOG.info(Loc::current(), "/_/  /_/ |_| \\____/  /_/|_|      /_/      /___/  /_/ |_/  /___/  /____/ /_/ /_/   ");
  RCXLOG.info(Loc::current(), ">>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>");
  // clang-format on
  Logger::destroyInst();
}

void RCXInterface::abortRCX() noexcept
{
  TopoBuilder::destroyInst();
  EnvBuilder::destroyInst();
  VarProcessor::destroyInst();
  ResExtractor::destroyInst();
  CapExtractor::destroyInst();
  SPEFWriter::destroyInst();
  DataManager::destroyInst();
  Logger::destroyInst();
}

void RCXInterface::compareSpef(std::map<std::string, std::any> config_map)
{
  Monitor monitor;
  RCXLOG.info(Loc::current(), "Starting...");

  compare_spef::Config config;
  config.test_file = RCXUTIL.getConfigValue<std::string>(config_map, "-test_file", "");
  config.reference_file = RCXUTIL.getConfigValue<std::string>(config_map, "-reference_file", "");
  config.output_dir = RCXUTIL.getConfigValue<std::string>(config_map, "-output_dir", ".");
  config.cores = RCXUTIL.getConfigValue<int32_t>(config_map, "-cores", 1);
  config.tcap_threshold = RCXUTIL.getConfigValue<double>(config_map, "-tcap", 3.0);
  std::string ccap_threshold = RCXUTIL.getConfigValue<std::string>(config_map, "-ccap", "");
  if (!ccap_threshold.empty()) {
    config.ccap_abs_threshold = std::stod(ccap_threshold);
  }
  std::string ccap_rel_threshold = RCXUTIL.getConfigValue<std::string>(config_map, "-ccap_rel", "");
  if (!ccap_rel_threshold.empty()) {
    config.ccap_rel_threshold = std::stod(ccap_rel_threshold);
  }
  config.res_threshold = RCXUTIL.getConfigValue<double>(config_map, "-res", 50.0);
  config.corner = RCXUTIL.getConfigValue<std::string>(config_map, "-corner", "");
  config.match_mode = RCXUTIL.getConfigValue<std::string>(config_map, "-match", "name");
  config.net_name = RCXUTIL.getConfigValue<std::string>(config_map, "-net", "");
  config.from_pin = RCXUTIL.getConfigValue<std::string>(config_map, "-from_pin", "");
  config.to_pin = RCXUTIL.getConfigValue<std::string>(config_map, "-to_pin", "");
  config.net_config_file = RCXUTIL.getConfigValue<std::string>(config_map, "-net_config", "");
  config.timeout_seconds = RCXUTIL.getConfigValue<int32_t>(config_map, "-timeout", 5400);
  config.delay_threshold = RCXUTIL.getConfigValue<double>(config_map, "-delay", 1.0);
  config.compare_resistance = RCXUTIL.getConfigValue<int32_t>(config_map, "-compare_resistance", 0) != 0;
  config.compare_capacitance = RCXUTIL.getConfigValue<int32_t>(config_map, "-compare_capacitance", 0) != 0;
  config.compare_delay = RCXUTIL.getConfigValue<int32_t>(config_map, "-compare_delay", 0) != 0;
  config.delay_pin_load = RCXUTIL.getConfigValue<int32_t>(config_map, "-delay_pin_load", 0) != 0;
  CompareSpefTool::run(config);

  RCXLOG.info(Loc::current(), "Completed", monitor.getStatsInfo());
}

void RCXInterface::dumpNetShape()
{
  Monitor monitor;
  RCXLOG.info(Loc::current(), "Starting...");

  DumpNetShapeTool::run();

  RCXLOG.info(Loc::current(), "Completed", monitor.getStatsInfo());
}

void RCXInterface::runRCXFromTopo(std::map<std::string, std::any> config_map)
{
  Monitor monitor;
  RCXLOG.info(Loc::current(), "Starting...");

  run_rcx_from_topology::Config config;
  config.spef_file = RCXUTIL.getConfigValue<std::string>(config_map, "-spef_file", "");
  config.strict = RCXUTIL.getConfigValue<int32_t>(config_map, "-strict", 1) != 0;
  if (!RunRCXFromTopologyTool::run(config)) {
    return;
  }

  replay::phase("rc_topology_loaded");
  EnvBuilder::initInst();
  RCXEB.build();
  replay::phase("rc_environment_complete");
  EnvBuilder::destroyInst();

  VarProcessor::initInst();
  RCXVP.process();
  replay::phase("rc_variation_complete");
  VarProcessor::destroyInst();

  ResExtractor::initInst();
  RCXRE.extract();
  replay::phase("resistance_extraction_complete");
  ResExtractor::destroyInst();

  CapExtractor::initInst();
  RCXCE.extract();
  replay::phase("capacitance_extraction_complete");
  CapExtractor::destroyInst();

  SPEFWriter::initInst();
  RCXSW.write();
  replay::phase("spef_export_complete");
  SPEFWriter::destroyInst();

  RCXLOG.info(Loc::current(), "Completed", monitor.getStatsInfo());
}

void RCXInterface::plotSpef(std::map<std::string, std::any> config_map)
{
  Monitor monitor;
  RCXLOG.info(Loc::current(), "Starting...");

  Database& database = RCXDM.getDatabase();
  plot_spef::Config config;
  config.spef_file = RCXUTIL.getConfigValue<std::string>(config_map, "-spef_file", "");
  if (config.spef_file.empty() && !database.get_corner_data_list().empty()) {
    CornerData& corner_data = database.get_corner_data_list().front();
    config.spef_file = (std::filesystem::path(RCXDM.getConfig().sw_temp_directory_path)
                        / RCXUTIL.getString(database.get_design_name(), "_", corner_data.get_corner_name(), ".spef"))
                           .string();
  }
  config.output_dir = RCXUTIL.getConfigValue<std::string>(config_map, "-output_dir",
                                                          (std::filesystem::path(RCXDM.getConfig().sw_temp_directory_path) / "plot_spef").string());
  config.net_name = RCXUTIL.getConfigValue<std::string>(config_map, "-net", "");
  config.dbu = RCXUTIL.getConfigValue<int32_t>(config_map, "-dbu", database.get_layout_data().get_dbu_per_micron());
  config.cores = RCXUTIL.getConfigValue<int32_t>(config_map, "-cores", RCXDM.getConfig().thread_number);
  config.output_edge_gds = RCXUTIL.getConfigValue<int32_t>(config_map, "-output_edge_gds", 0) != 0;
  config.output_resistance = RCXUTIL.getConfigValue<int32_t>(config_map, "-output_resistance", 0) != 0;
  config.output_coupling_cap = RCXUTIL.getConfigValue<int32_t>(config_map, "-output_coupling_cap", 0) != 0;
  config.output_ground_cap = RCXUTIL.getConfigValue<int32_t>(config_map, "-output_ground_cap", 0) != 0;
  PlotSpefTool::run(config);

  RCXLOG.info(Loc::current(), "Completed", monitor.getStatsInfo());
}






void RCXInterface::input(std::map<std::string, std::any>& config_map)
{
  wrapConfig(config_map);
  wrapDatabase();
}

void RCXInterface::wrapConfig(std::map<std::string, std::any>& config_map)
{
  Config& config = RCXDM.getConfig();

  config.temp_directory_path = "./rcx_temp_directory";
  config.output_directory_path = ".";
  config.report_geometry = false;

  // 配置文件
  std::error_code path_error;
  std::filesystem::path config_file_path = std::filesystem::absolute(RCXUTIL.getConfigValue<std::string>(config_map, "-config", ""), path_error);
  if (path_error)
    RCXLOG.error(Loc::current(), "Failed to resolve config path: ", path_error.message());
  config.config_file_path = config_file_path.string();

  std::ifstream config_file_stream(config_file_path);
  if (!config_file_stream.is_open()) {
    RCXLOG.error(Loc::current(), "Failed to open config file '", config.config_file_path, "'!");
  }

  auto config_json = nlohmann::json::parse(config_file_stream, nullptr, false);
  if (config_file_stream.bad())
    RCXLOG.error(Loc::current(), "Failed to read config file: ", config.config_file_path);
  if (config_json.is_discarded())
    RCXLOG.error(Loc::current(), "Invalid JSON in config file: ", config.config_file_path);
  if (!config_json.is_object())
    RCXLOG.error(Loc::current(), "RCX config must be an object");
  const auto string_field = [](const nlohmann::json& object, const char* key) -> std::string {
    if (!object.contains(key) || !object.at(key).is_string())
      RCXLOG.error(Loc::current(), key, " must be a string");
    return object.at(key).get<std::string>();
  };

  std::filesystem::path config_directory_path = config_file_path.parent_path();

  // 通用配置
  if (config_map.contains("-thread_number")) {
    const auto requested = RCXUTIL.getConfigValue<int32_t>(config_map, "-thread_number", config.thread_number);
    config.thread_number = normalizeThreadNumber(nlohmann::json{{"thread_num", requested}});
  } else {
    config.thread_number = normalizeThreadNumber(config_json);
  }
  if (config_json.contains("output")) {
    std::string output_directory_path = string_field(config_json, "output");
    if (!output_directory_path.empty()) {
      config.output_directory_path = RCXUTIL.getAbsolutePath(config_directory_path, output_directory_path);
      config.temp_directory_path = config.output_directory_path;
    }
  }
  if (config_json.contains("report_geometry")) {
    if (!config_json.at("report_geometry").is_boolean())
      RCXLOG.error(Loc::current(), "report_geometry must be a boolean");
    config.report_geometry = config_json["report_geometry"].get<bool>();
  }
  config.mapping_file_path = RCXUTIL.getAbsolutePath(config_directory_path, string_field(config_json, "mapping_file"));

  // Build corner configuration before replacing the previous list.
  std::vector<Corner> corners;
  if (!config_json.contains("corners") || !config_json.at("corners").is_array() || config_json.at("corners").empty())
    RCXLOG.error(Loc::current(), "corners must be a nonempty array");
  for (nlohmann::json& corner_json : config_json["corners"]) {
    if (!corner_json.is_object())
      RCXLOG.error(Loc::current(), "corner must be an object");
    Corner corner;
    corner.set_tmpr_list(std::vector<double>{25.0});
    corner.set_corner_name(string_field(corner_json, "name"));
    if (corner_json.contains("temperature")) {
      if (!corner_json.at("temperature").is_array())
        RCXLOG.error(Loc::current(), "temperature must be an array");
      std::vector<double> tmpr_list;
      for (nlohmann::json& tmpr_json : corner_json["temperature"]) {
        if (!tmpr_json.is_number())
          RCXLOG.error(Loc::current(), "corner temperature must be numeric");
        tmpr_list.push_back(tmpr_json.get<double>());
      }
      corner.set_tmpr_list(tmpr_list);
    }
    const bool has_process = corner_json.contains("process_file");
    const bool has_legacy = corner_json.contains("itf_file");
    if (!has_process && !has_legacy)
      RCXLOG.error(Loc::current(), "corner requires process_file");
    const auto resolve = [&](const char* key) {
      const auto path = string_field(corner_json, key);
      if (path.empty())
        RCXLOG.error(Loc::current(), std::string(key) + " must not be empty");
      return std::filesystem::path(RCXUTIL.getAbsolutePath(config_directory_path, path)).lexically_normal().string();
    };
    const auto process_path = resolve(has_process ? "process_file" : "itf_file");
    if (has_process && has_legacy && process_path != resolve("itf_file"))
      RCXLOG.error(Loc::current(), "process_file and legacy itf_file refer to different files");
    corner.set_process_file_path(process_path);
    if (corner_json.contains("process_options")) {
      ProcessParseOptions options;
      const auto& settings = corner_json.at("process_options");
      if (!settings.is_object())
        RCXLOG.error(Loc::current(), "process_options must be an object");
      for (auto it = settings.begin(); it != settings.end(); ++it)
        if (it.key() != "extensions")
          RCXLOG.error(Loc::current(), "unknown process option: " + it.key());
      if (settings.contains("extensions")) {
        if (!settings.at("extensions").is_array())
          RCXLOG.error(Loc::current(), "process extensions must be an array");
        for (const auto& extension : settings.at("extensions")) {
          if (!extension.is_string())
            RCXLOG.error(Loc::current(), "process extension must be a string");
          if (extension.get<std::string>() != "dielectric_surface_fields")
            RCXLOG.error(Loc::current(), "unknown process extension: " + extension.get<std::string>());
          // Accepted for compatibility; surface fields are ordinary input now.
        }
      }
      corner.set_process_options(options);
    }
    corner.set_captab_file_path(RCXUTIL.getAbsolutePath(config_directory_path, string_field(corner_json, "captab_file")));
    if (corner.get_tmpr_list().empty())
      RCXLOG.error(Loc::current(), "corner temperature list must not be empty");
    for (double temperature : corner.get_tmpr_list())
      if (!std::isfinite(temperature))
        RCXLOG.error(Loc::current(), "corner temperature must be finite");
    corners.push_back(std::move(corner));
  }

  config.corner_list = std::move(corners);
  omp_set_num_threads(config.thread_number);
}


void RCXInterface::wrapDatabase()
{
  if (!_design_source) {
    throw std::logic_error("iRCX requires an EccDB design source");
  }
  _design_source->wrapDatabase(RCXDM.getDatabase());
}

void RCXInterface::output()
{
}




// private

RCXInterface* RCXInterface::_rcx_interface_instance = nullptr;

}  // namespace ircx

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

#include <type_traits>
#include <unordered_set>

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
#include "builder.h"
#include "config/CompareSpefConfig.hh"
#include "config/PlotSpefConfig.hh"
#include "config/RunRCXFromTopologyConfig.hh"
#include "idm.h"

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

#if 1  // 外部调用RCX的API

#if 1  // iRCX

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
                        / RCXUTIL.getString(database.get_design_name(), "_", corner_data.get_corner_name(),
                                            RCXDM.getConfig().compress_spef ? ".spef.gz" : ".spef"))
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

#endif

#endif

#if 1  // RCX调用外部的API

#if 1  // TopData

#if 1  // input

void RCXInterface::input(std::map<std::string, std::any>& config_map)
{
  if (dmInst == nullptr || dmInst->get_idb_lef_service() == nullptr || dmInst->get_idb_def_service() == nullptr) {
    RCXLOG.error(Loc::current(), "iRCX requires an initialized LEF layout and DEF design. Load LEF and DEF before initializing iRCX.");
  }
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
  config.thread_number = normalizeThreadNumber(config_json);
  if (config_json.contains("output")) {
    std::string output_directory_path = string_field(config_json, "output");
    if (!output_directory_path.empty()) {
      config.output_directory_path = RCXUTIL.getAbsolutePath(config_directory_path, output_directory_path);
      config.temp_directory_path = config.output_directory_path;
    }
  }
  if (config_json.contains("compress_spef") && !config_json.at("compress_spef").is_boolean())
    RCXLOG.error(Loc::current(), "compress_spef must be a boolean");
  config.compress_spef = config_json.value("compress_spef", false);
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

#if 1  // database

void RCXInterface::wrapDatabase()
{
  if (dmInst == nullptr) {
    return;
  }

  wrapDBInfo();
  wrapLayerList();
  wrapSPEFNameData();
  wrapNetList();
  wrapSpecialNet();
  wrapDensityMetal();
}

void RCXInterface::wrapDBInfo()
{
  idb::IdbDesign* idb_design = dmInst->get_idb_def_service()->get_design();
  idb::IdbLayout* idb_layout = dmInst->get_idb_lef_service()->get_layout();
  if (idb_design == nullptr || idb_layout == nullptr) {
    return;
  }

  LayoutData& layout_data = RCXDM.getDatabase().get_layout_data();
  layout_data.set_design_name(idb_design->get_design_name());

  idb::IdbDie* idb_die = idb_layout->get_die();
  if (idb_die != nullptr) {
    idb::IdbRect* idb_die_shape = idb_die->get_bounding_box();
    layout_data.set_die_shape(GTLRectInt(idb_die_shape->get_low_x(), idb_die_shape->get_low_y(), idb_die_shape->get_high_x(), idb_die_shape->get_high_y()));
  }

  idb::IdbUnits* idb_units = idb_design->get_units();
  if (idb_units != nullptr) {
    layout_data.set_dbu_per_micron(idb_units->get_micron_dbu());
  }
}

void RCXInterface::wrapLayerList()
{
  idb::IdbLayers* idb_layers = dmInst->get_idb_lef_service()->get_layout()->get_layers();
  if (idb_layers == nullptr) {
    return;
  }

  LayerTable& layer_table = RCXDM.getDatabase().get_layer_table();
  layer_table.register_design_layer(0, "SUBSTRATE");

  int32_t layer_idx = 1;
  for (idb::IdbLayer* idb_layer : idb_layers->get_routing_layers()) {
    layer_table.register_design_layer(layer_idx, idb_layer->get_name());
    layer_idx++;
  }
  for (idb::IdbLayer* idb_layer : idb_layers->get_cut_layers()) {
    layer_table.register_design_layer(layer_idx, idb_layer->get_name());
    layer_idx++;
  }

  for (idb::IdbLayer* idb_layer : idb_layers->get_routing_layers()) {
    idb::IdbLayerRouting* idb_routing_layer = dynamic_cast<idb::IdbLayerRouting*>(idb_layer);
    if (idb_routing_layer == nullptr) {
      continue;
    }
    wrapRoutingLayer(idb_routing_layer);
  }
}

void RCXInterface::wrapRoutingLayer(idb::IdbLayerRouting* idb_routing_layer)
{
  RoutingLayer routing_layer;
  routing_layer.set_layer_idx(RCXDM.getDatabase().get_layer_table().get_design_idx(idb_routing_layer->get_name()));
  routing_layer.set_layer_name(idb_routing_layer->get_name());
  routing_layer.set_layer_width(idb_routing_layer->get_width());
  if (idb_routing_layer->is_horizontal()) {
    routing_layer.set_is_prefer_horizontal(true);
  }

  TrackInfo track_info;
  for (idb::IdbTrackGrid* idb_track_grid : idb_routing_layer->get_track_grid_list()) {
    idb::IdbTrack* idb_track = idb_track_grid->get_track();
    if (idb_track->get_direction() == idb::IdbTrackDirection::kDirectionX) {
      track_info.set_x_origin(idb_track->get_start());
      track_info.set_x_step(idb_track->get_pitch());
      track_info.set_x_count(idb_track_grid->get_track_num());
    } else if (idb_track->get_direction() == idb::IdbTrackDirection::kDirectionY) {
      track_info.set_y_origin(idb_track->get_start());
      track_info.set_y_step(idb_track->get_pitch());
      track_info.set_y_count(idb_track_grid->get_track_num());
    }
  }
  routing_layer.set_track_info(track_info);
  RCXDM.getDatabase().get_layout_data().get_routing_layer_map()[routing_layer.get_layer_idx()] = std::move(routing_layer);
}

namespace {
// Either DEF section can declare the supply. Resolve the physical rails once
// per pass instead of searching the special-net list for every signal.
auto supplyNetFilter(idb::IdbDesign* design)
{
  std::unordered_set<idb::IdbNet*> supplies;
  if (auto* rails = design->get_special_net_list()) {
    for (auto* rail : rails->get_net_list()) {
      if (rail->is_vdd() || rail->is_vss()) {
        if (auto* net = design->get_net_list()->find_net(rail->get_net_name()); net && !net->has_explicit_non_pg_special_use()) {
          supplies.insert(net);
        }
      }
    }
  }
  return [supplies = std::move(supplies)](idb::IdbNet* net) { return net->is_pdn() || supplies.contains(net); };
}
}  // namespace

void RCXInterface::wrapSPEFNameData()
{
  idb::IdbDesign* idb_design = dmInst->get_idb_def_service()->get_design();
  if (idb_design == nullptr) {
    return;
  }

  SPEFNameData& spef_name_data = RCXDM.getDatabase().get_spef_name_data();
  const auto is_supply = supplyNetFilter(idb_design);
  for (idb::IdbNet* idb_net : idb_design->get_net_list()->get_net_list()) {
    if (is_supply(idb_net)) {
      continue;
    }
    spef_name_data.get_net_name_list().push_back(getSPEFName(idb_net->get_net_name()));
  }

  for (idb::IdbPin* idb_pin : idb_design->get_io_pin_list()->get_pin_list()) {
    if (idb_pin->is_special_net_pin() || idb_pin->get_net() == nullptr || is_supply(idb_pin->get_net())) {
      continue;
    }

    spef_name_data.get_port_name_list().push_back(getSPEFName(idb_pin->get_pin_name()));
    if (idb_pin->is_primary_input()) {
      spef_name_data.get_port_direction_list().push_back(Direction::kInput);
    } else if (idb_pin->is_primary_output()) {
      spef_name_data.get_port_direction_list().push_back(Direction::kOutput);
    } else {
      spef_name_data.get_port_direction_list().push_back(Direction::kInOut);
    }
  }

  for (idb::IdbInstance* idb_instance : idb_design->get_instance_list()->get_instance_list()) {
    std::string instance_name = getSPEFName(idb_instance->get_name());
    spef_name_data.get_instance_name_list().push_back(instance_name);
    spef_name_data.get_instance_name_to_cell_name_map()[instance_name] = getSPEFName(idb_instance->get_cell_master()->get_name());
  }
}

void RCXInterface::wrapNetList()
{
  auto* design = dmInst->get_idb_def_service()->get_design();
  idb::IdbNetList* idb_net_list = design->get_net_list();
  if (idb_net_list == nullptr) {
    return;
  }

  const auto is_supply = supplyNetFilter(design);
  auto& layout = RCXDM.getDatabase().get_layout_data();
  auto& net_list = layout.get_net_list();
  net_list.reserve(idb_net_list->get_num());
  for (auto* idb_net : idb_net_list->get_net_list()) {
    if (is_supply(idb_net)) {
      // Keep the conductor for grounded coupling without emitting a signal D_NET.
      wrapSegmentList(layout.get_special_net(), idb_net);
      continue;
    }
    const auto net_idx = static_cast<int32_t>(net_list.size());
    wrapNet(net_list.emplace_back(), idb_net, net_idx);
  }
}

void RCXInterface::wrapNet(Net& net, idb::IdbNet* idb_net, int32_t net_idx)
{
  net.set_net_idx(net_idx);
  net.set_net_name(getSPEFName(idb_net->get_net_name()));
  wrapPinList(net, idb_net);
  wrapSegmentList(net, idb_net);
}

void RCXInterface::wrapPinList(Net& net, idb::IdbNet* idb_net)
{
  if (idb_net->get_pin_number() == 0) {
    return;
  }
  idb::IdbPin* idb_driver_pin = idb_net->get_driving_pin();
  if (idb_driver_pin != nullptr) {
    wrapPin(net, idb_driver_pin, true);
  }

  for (idb::IdbPin* idb_load_pin : idb_net->get_load_pins()) {
    if (idb_load_pin == nullptr) {
      continue;
    }
    wrapPin(net, idb_load_pin, false);
  }
}

void RCXInterface::wrapPin(Net& net, idb::IdbPin* idb_pin, bool is_driver)
{
  Pin pin;
  if (idb_pin->is_io_pin()) {
    pin.set_pin_name(getSPEFName(idb_pin->get_pin_name()));
  } else {
    pin.set_pin_name(RCXUTIL.getString(getSPEFName(idb_pin->get_instance()->get_name()), ":", getSPEFName(idb_pin->get_pin_name())));
  }
  pin.set_is_driver(is_driver);

  idb::IdbTerm* idb_term = idb_pin->get_term();
  if (idb_term != nullptr) {
    idb::IdbConnectDirection direction = idb_term->get_direction();
    if (direction == idb::IdbConnectDirection::kInput) {
      pin.set_direction(Direction::kInput);
    } else if (direction == idb::IdbConnectDirection::kOutput || direction == idb::IdbConnectDirection::kOutputTriState) {
      pin.set_direction(Direction::kOutput);
    } else if (direction == idb::IdbConnectDirection::kInOut || direction == idb::IdbConnectDirection::kFeedThru) {
      pin.set_direction(Direction::kInOut);
    }
  }

  for (idb::IdbLayerShape* idb_layer_shape : idb_pin->get_port_box_list()) {
    if (idb_layer_shape == nullptr || idb_layer_shape->get_layer() == nullptr) {
      continue;
    }

    int32_t layer_idx = RCXDM.getDatabase().get_layer_table().get_design_idx(idb_layer_shape->get_layer()->get_name());
    for (idb::IdbRect* idb_rect : idb_layer_shape->get_rect_list()) {
      if (idb_rect == nullptr) {
        continue;
      }
      pin.get_layer_shape_list().emplace_back(layer_idx,
                                              GTLRectInt(idb_rect->get_low_x(), idb_rect->get_low_y(), idb_rect->get_high_x(), idb_rect->get_high_y()));
    }
  }
  net.get_pin_list().push_back(std::move(pin));
}

std::string RCXInterface::getSPEFName(std::string name)
{
  return escapeSPEFName(name);
}

void RCXInterface::wrapSegmentList(Net& net, idb::IdbNet* idb_net)
{
  net.set_has_special_routing(net.has_special_routing() || idb_net->has_special_wires());
  idb_net->for_each_segment([&](auto* segment) {
    if constexpr (std::is_same_v<decltype(segment), idb::IdbSpecialWireSegment*>) {
      wrapSpecialSegment(net, segment);
    } else {
      if (segment->get_effective_layer_rule()) {
        net.mark_ndr_routing();
      }
      if (segment->is_wire()) {
        wrapSegment(net, segment);
      }
      if (segment->is_rect()) {
        wrapPatch(net, segment);
      }
      wrapViaList(net, segment);
    }
  });
}

void RCXInterface::wrapSpecialSegment(Net& net, idb::IdbSpecialWireSegment* segment)
{
  // A path can carry both metal and a via. The via has its own layer stack.
  for (auto* via : segment->get_via_list()) {
    wrapVia(net, via);
  }
  auto* layer = segment->get_layer();
  if (!layer || !layer->is_routing()) {
    return;
  }
  const auto layer_idx = RCXDM.getDatabase().get_layer_table().get_design_idx(layer->get_name());
  const auto rects = segment->get_metal_rects();
  const auto& points = segment->get_point_list();
  size_t next = 0;
  for (size_t i = 1; i < points.size(); ++i) {
    auto* a = points[i - 1];
    auto* b = points[i];
    if (a->get_x() != b->get_x() && a->get_y() != b->get_y()) {
      RCXLOG.error(Loc::current(), "Nonorthogonal special route on ", net.get_net_name());
      continue;  // get_metal_rects() skips this leg.
    }
    const auto& rect = rects.at(next++);
    if (a->get_x() == b->get_x() && a->get_y() == b->get_y()) {
      continue;
    }
    auto& leg = net.get_segment_list().emplace_back();
    leg.set_layer_idx(layer_idx);
    leg.set_start_point(GTLPointInt(a->get_x(), a->get_y()));
    leg.set_end_point(GTLPointInt(b->get_x(), b->get_y()));
    leg.set_shape(GTLRectInt(rect.get_low_x(), rect.get_low_y(), rect.get_high_x(), rect.get_high_y()));
  }
  // Remaining rectangles are the absolute patch or disjoint polygon tiles.
  for (; next < rects.size(); ++next) {
    const auto& rect = rects[next];
    auto& patch = net.get_patch_list().emplace_back();
    patch.set_layer_idx(layer_idx);
    patch.set_shape(GTLRectInt(rect.get_low_x(), rect.get_low_y(), rect.get_high_x(), rect.get_high_y()));
  }
}

void RCXInterface::wrapSegment(Net& net, idb::IdbRegularWireSegment* idb_segment)
{
  auto* layer = idb_segment->get_layer();
  if (!layer) {
    return;
  }
  const auto layer_idx = RCXDM.getDatabase().get_layer_table().get_design_idx(layer->get_name());
  idb_segment->for_each_wire_rect([&](size_t edge, const idb::IdbRect& shape) {
    auto* start = idb_segment->get_point(edge);
    auto* end = idb_segment->get_point(edge + 1);
    auto& segment = net.get_segment_list().emplace_back();
    segment.set_layer_idx(layer_idx);
    segment.set_start_point(GTLPointInt(start->get_x(), start->get_y()));
    segment.set_end_point(GTLPointInt(end->get_x(), end->get_y()));
    segment.set_shape(GTLRectInt(shape.get_low_x(), shape.get_low_y(), shape.get_high_x(), shape.get_high_y()));
  });
}

void RCXInterface::wrapPatch(Net& net, idb::IdbRegularWireSegment* idb_segment)
{
  idb::IdbRect* idb_delta_shape = idb_segment->get_delta_rect();
  idb::IdbCoordinate<int32_t>* idb_anchor_point = idb_segment->get_point(0);
  idb::IdbLayer* idb_layer = idb_segment->get_layer();
  if (idb_delta_shape == nullptr || idb_anchor_point == nullptr || idb_layer == nullptr) {
    return;
  }

  Patch patch;
  patch.set_layer_idx(RCXDM.getDatabase().get_layer_table().get_design_idx(idb_layer->get_name()));
  patch.set_shape(GTLRectInt(idb_anchor_point->get_x() + idb_delta_shape->get_low_x(), idb_anchor_point->get_y() + idb_delta_shape->get_low_y(),
                             idb_anchor_point->get_x() + idb_delta_shape->get_high_x(), idb_anchor_point->get_y() + idb_delta_shape->get_high_y()));
  net.get_patch_list().push_back(std::move(patch));
}

void RCXInterface::wrapViaList(Net& net, idb::IdbRegularWireSegment* idb_segment)
{
  for (idb::IdbVia* idb_via : idb_segment->get_via_list()) {
    wrapVia(net, idb_via);
  }
}

void RCXInterface::wrapVia(Net& net, idb::IdbVia* idb_via)
{
  if (idb_via == nullptr || idb_via->get_coordinate() == nullptr) {
    return;
  }

  auto top = idb_via->get_top_layer_shape();
  auto bottom = idb_via->get_bottom_layer_shape();
  auto cuts = idb_via->get_cut_layer_shape();
  for (auto* face : {&top, &bottom, &cuts}) {
    if (!face->get_layer() || face->get_rect_list().empty()) return;
  }

  auto wrap = [](idb::IdbLayerShape& face, const idb::IdbRect& rect) {
    const auto layer = RCXDM.getDatabase().get_layer_table().get_design_idx(face.get_layer()->get_name());
    return LayerShape(layer, GTLRectInt(rect.get_low_x(), rect.get_low_y(), rect.get_high_x(), rect.get_high_y()));
  };
  // One placement has one pair of electrical nodes. Keep individual cuts for
  // parallel resistances and disjoint metal rectangles for contact queries.
  auto& via = net.get_via_list().emplace_back();
  via.set_via_name(getSPEFName(idb_via->get_name()));
  const auto* point = idb_via->get_coordinate();
  via.set_point(GTLPointInt(point->get_x(), point->get_y()));
  via.set_top_layer_shape(wrap(top, *top.get_rect_list().front()));
  via.set_bottom_layer_shape(wrap(bottom, *bottom.get_rect_list().front()));
  for (auto* face : {&bottom, &top}) {
    for (size_t i = 1; i < face->get_rect_list().size(); ++i) {
      via.get_additional_enclosures().push_back(wrap(*face, *face->get_rect_list()[i]));
    }
  }
  via.set_cut_layer_shape(wrap(cuts, cuts.get_bounding_box()));
  if (cuts.get_rect_list().size() > 1) {
    auto& rects = via.get_cut_rects();
    rects.reserve(cuts.get_rect_list().size());
    for (const auto* cut : cuts.get_rect_list()) {
      rects.emplace_back(cut->get_low_x(), cut->get_low_y(), cut->get_high_x(), cut->get_high_y());
    }
  }
}

void RCXInterface::wrapSpecialNet()
{
  idb::IdbSpecialNetList* idb_special_net_list = dmInst->get_idb_def_service()->get_design()->get_special_net_list();
  if (idb_special_net_list == nullptr) {
    return;
  }

  Net& special_net = RCXDM.getDatabase().get_layout_data().get_special_net();
  for (idb::IdbSpecialNet* idb_special_net : idb_special_net_list->get_net_list()) {
    for (idb::IdbSpecialWire* idb_special_wire : idb_special_net->get_wire_list()->get_wire_list()) {
      for (idb::IdbSpecialWireSegment* idb_special_segment : idb_special_wire->get_segment_list()) {
        special_net.set_has_special_routing(true);
        wrapSpecialSegment(special_net, idb_special_segment);
      }
    }
  }
}

#endif

#endif

#if 1  // output

void RCXInterface::output()
{
}

#endif

#endif

#endif

// private

RCXInterface* RCXInterface::_rcx_interface_instance = nullptr;

}  // namespace ircx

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
#include "CaptabGenerator.hpp"
#include "CompareSpefTool.hh"
#include "Corner.hpp"
#include "CornerData.hpp"
#include "DataManager.hpp"
#include "DumpNetShapeTool.hh"
#include "EnvBuilder.hpp"
#include "FRWCapExtractor.hpp"
#include "FieldStackAdapter.hpp"
#include "LayerShape.hpp"
#include "Logger.hpp"
#include "Monitor.hpp"
#include "PlotSpefTool.hh"
#include "ProcessReader.hpp"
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

namespace {

std::string stripLeadingDashes(std::string_view raw_key)
{
  while (!raw_key.empty() && raw_key.front() == '-') {
    raw_key.remove_prefix(1);
  }
  return std::string(raw_key);
}

const std::any* findOptionValue(const std::map<std::string, std::any>& config_map, std::string_view bare_key)
{
  const std::string k1 = "-" + std::string(bare_key);
  if (auto it = config_map.find(k1); it != config_map.end() && it->second.has_value()) {
    return &it->second;
  }
  const std::string k2 = "--" + std::string(bare_key);
  if (auto it = config_map.find(k2); it != config_map.end() && it->second.has_value()) {
    return &it->second;
  }
  const std::string k3(bare_key);
  if (auto it = config_map.find(k3); it != config_map.end() && it->second.has_value()) {
    return &it->second;
  }
  return nullptr;
}

bool parseAnyBool(const std::any& val, bool& out)
{
  if (val.type() == typeid(bool)) {
    out = std::any_cast<bool>(val);
    return true;
  }
  if (val.type() == typeid(int)) {
    const int v = std::any_cast<int>(val);
    if (v == 0 || v == 1) {
      out = (v != 0);
      return true;
    }
    return false;
  }
  if (val.type() == typeid(std::string)) {
    std::string s = std::any_cast<std::string>(val);
    for (char& ch : s) {
      ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    }
    if (s == "1" || s == "true" || s == "on" || s == "yes") {
      out = true;
      return true;
    }
    if (s == "0" || s == "false" || s == "off" || s == "no") {
      out = false;
      return true;
    }
  }
  return false;
}

bool parseAnyInt(const std::any& val, int& out)
{
  if (val.type() == typeid(int)) {
    out = std::any_cast<int>(val);
    return true;
  }
  if (val.type() == typeid(std::int64_t)) {
    const auto v = std::any_cast<std::int64_t>(val);
    if (v >= std::numeric_limits<int>::min() && v <= std::numeric_limits<int>::max()) {
      out = static_cast<int>(v);
      return true;
    }
    return false;
  }
  if (val.type() == typeid(std::string)) {
    const std::string& s = std::any_cast<std::string>(val);
    try {
      std::size_t idx = 0;
      const long long v = std::stoll(s, &idx);
      if (idx == s.size() && v >= std::numeric_limits<int>::min() && v <= std::numeric_limits<int>::max()) {
        out = static_cast<int>(v);
        return true;
      }
    } catch (...) {
      return false;
    }
  }
  return false;
}

bool parseAnyUInt64(const std::any& val, std::uint64_t& out)
{
  if (val.type() == typeid(std::uint64_t)) {
    out = std::any_cast<std::uint64_t>(val);
    return true;
  }
  if (val.type() == typeid(std::size_t)) {
    out = static_cast<std::uint64_t>(std::any_cast<std::size_t>(val));
    return true;
  }
  if (val.type() == typeid(int)) {
    const int v = std::any_cast<int>(val);
    if (v >= 0) {
      out = static_cast<std::uint64_t>(v);
      return true;
    }
    return false;
  }
  if (val.type() == typeid(std::int64_t)) {
    const auto v = std::any_cast<std::int64_t>(val);
    if (v >= 0) {
      out = static_cast<std::uint64_t>(v);
      return true;
    }
    return false;
  }
  if (val.type() == typeid(std::string)) {
    const std::string& s = std::any_cast<std::string>(val);
    if (s.empty() || s.find('-') != std::string::npos) {
      return false;
    }
    try {
      std::size_t idx = 0;
      const unsigned long long v = std::stoull(s, &idx);
      if (idx == s.size()) {
        out = static_cast<std::uint64_t>(v);
        return true;
      }
    } catch (...) {
      return false;
    }
  }
  return false;
}

bool parseAnyDouble(const std::any& val, double& out)
{
  if (val.type() == typeid(double)) {
    out = std::any_cast<double>(val);
    return std::isfinite(out);
  }
  if (val.type() == typeid(int)) {
    out = static_cast<double>(std::any_cast<int>(val));
    return true;
  }
  if (val.type() == typeid(std::int64_t)) {
    out = static_cast<double>(std::any_cast<std::int64_t>(val));
    return true;
  }
  if (val.type() == typeid(std::uint64_t)) {
    out = static_cast<double>(std::any_cast<std::uint64_t>(val));
    return true;
  }
  if (val.type() == typeid(std::string)) {
    const std::string& s = std::any_cast<std::string>(val);
    try {
      std::size_t idx = 0;
      const double v = std::stod(s, &idx);
      if (idx == s.size() && std::isfinite(v)) {
        out = v;
        return true;
      }
    } catch (...) {
      return false;
    }
  }
  return false;
}

bool parseAnyString(const std::any& val, std::string& out)
{
  if (val.type() == typeid(std::string)) {
    out = std::any_cast<std::string>(val);
    return true;
  }
  return false;
}

}  // namespace

field_solver::FieldSolverConfig& RCXInterface::activeFieldSolverConfig()
{
  if (DataManager::hasInst()) {
    return RCXDM.getConfig().field_solver;
  }
  return _standalone_fs_config;
}

int32_t RCXInterface::normalizeThreadNumber(const nlohmann::json& config_json)
{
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

void RCXInterface::useFS(std::map<std::string, std::any> config_map)
{
  Logger::initInst();
  std::string preset;
  if (const std::any* v = findOptionValue(config_map, "preset")) {
    if (!parseAnyString(*v, preset)) {
      RCXLOG.error(Loc::current(), "use_fs: -preset expects a string (default | balanced | fast | signoff)");
    }
  } else {
    RCXLOG.error(Loc::current(), "use_fs requires -preset <default|balanced|fast|signoff>");
  }

  field_solver::FieldSolverConfig& fs_cfg = activeFieldSolverConfig();
  if (sfs::Status st = fs_cfg.applyPreset(preset); !st.ok()) {
    RCXLOG.error(Loc::current(), "use_fs failed: ", st.message);
  }
  RCXLOG.info(Loc::current(), "Field solver preset set to '", sfs::accuracy_preset_name(fs_cfg.preset), "'.");
}

void RCXInterface::setFS(std::map<std::string, std::any> config_map)
{
  Logger::initInst();
  if (config_map.empty()) {
    RCXLOG.warn(Loc::current(), "set_fs called with no attributes; configuration unchanged.");
    return;
  }

  field_solver::FieldSolverConfig staged = activeFieldSolverConfig();
  sfs::ParamTable fdm_table;
  sfs::ParamTable compile_table;
  sfs::ParamTable solve_table;
  bool touched_threads = false;
  int requested_threads = 1;

  for (const auto& [raw_key, raw_val] : config_map) {
    if (!raw_val.has_value()) {
      continue;
    }
    const std::string key = stripLeadingDashes(raw_key);

    if (key == "use_uniform_grid") {
      bool b = false;
      if (!parseAnyBool(raw_val, b)) {
        RCXLOG.error(Loc::current(), "set_fs: -", key, " expects boolean (0/1 or false/true)");
      }
      fdm_table.emplace_back(key, b);
    } else if (key == "h_min" || key == "stretch_ratio" || key == "h_max" || key == "open_padding_xy"
               || key == "padding_xy" || key == "open_padding_z" || key == "padding_z_top" || key == "coord_eps") {
      double d = 0.0;
      if (!parseAnyDouble(raw_val, d)) {
        RCXLOG.error(Loc::current(), "set_fs: -", key, " expects a finite floating-point value");
      }
      fdm_table.emplace_back(key, d);
    } else if (key == "enable_layered_diel") {
      bool b = false;
      if (!parseAnyBool(raw_val, b)) {
        RCXLOG.error(Loc::current(), "set_fs: -", key, " expects boolean (0/1 or false/true)");
      }
      compile_table.emplace_back(key, b);
    } else if (key == "unit_cube_panels" || key == "diel_z_slots" || key == "octree_max_depth"
               || key == "octree_leaf_max_cands") {
      int iv = 0;
      if (!parseAnyInt(raw_val, iv)) {
        RCXLOG.error(Loc::current(), "set_fs: -", key, " expects an integer value");
      }
      compile_table.emplace_back(key, iv);
    } else if (key == "open_kill_radius_factor" || key == "kill_radius_factor") {
      double d = 0.0;
      if (!parseAnyDouble(raw_val, d)) {
        RCXLOG.error(Loc::current(), "set_fs: -", key, " expects a finite floating-point value");
      }
      compile_table.emplace_back(key, d);
      solve_table.emplace_back(key, d);
    } else if (key == "target_rel_error" || key == "target_coupling_rel_error" || key == "coupling_min_ratio"
               || key == "absorb_eps" || key == "default_inflate" || key == "halo_margin") {
      double d = 0.0;
      if (!parseAnyDouble(raw_val, d)) {
        RCXLOG.error(Loc::current(), "set_fs: -", key, " expects a finite floating-point value");
      }
      solve_table.emplace_back(key, d);
    } else if (key == "min_walks" || key == "max_walks" || key == "batch_size" || key == "seed") {
      std::uint64_t uv = 0;
      if (!parseAnyUInt64(raw_val, uv)) {
        RCXLOG.error(Loc::current(), "set_fs: -", key, " expects a non-negative integer value");
      }
      solve_table.emplace_back(key, uv);
    } else if (key == "use_antithetic" || key == "report_subnode_couplings" || key == "enable_tag_attribution") {
      bool b = false;
      if (!parseAnyBool(raw_val, b)) {
        RCXLOG.error(Loc::current(), "set_fs: -", key, " expects boolean (0/1 or false/true)");
      }
      solve_table.emplace_back(key, b);
    } else if (key == "max_hops_per_walk") {
      int iv = 0;
      if (!parseAnyInt(raw_val, iv)) {
        RCXLOG.error(Loc::current(), "set_fs: -", key, " expects an integer value");
      }
      solve_table.emplace_back(key, iv);
    } else if (key == "num_threads") {
      int iv = 0;
      if (!parseAnyInt(raw_val, iv)) {
        RCXLOG.error(Loc::current(), "set_fs: -num_threads expects a non-negative integer");
      }
      fdm_table.emplace_back(key, iv);
      compile_table.emplace_back(key, iv);
      solve_table.emplace_back(key, iv);
      touched_threads = true;
      requested_threads = iv;
    } else if (key == "coup_cap_thresh" || key == "coupling_cap_threshold_ff") {
      double d = 0.0;
      if (!parseAnyDouble(raw_val, d) || d < 0.0) {
        RCXLOG.error(Loc::current(), "set_fs: -", key, " expects a non-negative floating-point value (fF)");
      }
      staged.coupling_cap_threshold_ff = d;
    } else {
      RCXLOG.error(Loc::current(), "set_fs: unknown field solver attribute '-", key, "'");
    }
  }

  if (!fdm_table.empty()) {
    if (sfs::Status st = staged.fdm2d.apply(fdm_table); !st.ok()) {
      RCXLOG.error(Loc::current(), "set_fs (FDM2D) failed: ", st.message);
    }
  }
  if (!compile_table.empty()) {
    if (sfs::Status st = staged.frw_compile.apply(compile_table); !st.ok()) {
      RCXLOG.error(Loc::current(), "set_fs (FRWCompile) failed: ", st.message);
    }
  }
  if (!solve_table.empty()) {
    if (sfs::Status st = staged.frw_solve.apply(solve_table); !st.ok()) {
      RCXLOG.error(Loc::current(), "set_fs (FRWSolve) failed: ", st.message);
    }
  }
  if (touched_threads) {
    staged.has_thread_override = true;
    staged.thread_override = requested_threads;
  }

  activeFieldSolverConfig() = std::move(staged);
  RCXLOG.info(Loc::current(), "Field solver configuration updated (", config_map.size(), " attribute(s)).");
}

void RCXInterface::captabGen(std::map<std::string, std::any> config_map)
{
  Logger::initInst();
  Monitor monitor;
  RCXLOG.info(Loc::current(), "Starting captab_gen...");

  const bool has_dm = DataManager::hasInst();
  field_solver::FieldSolverConfig fs_cfg = activeFieldSolverConfig();

  if (const std::any* preset_val = findOptionValue(config_map, "preset")) {
    std::string preset_str;
    if (!parseAnyString(*preset_val, preset_str)) {
      RCXLOG.error(Loc::current(), "captab_gen: -preset expects a string");
    }
    if (sfs::Status st = fs_cfg.applyPreset(preset_str); !st.ok()) {
      RCXLOG.error(Loc::current(), "captab_gen: ", st.message);
    }
  }

  std::string itf_path;
  if (const std::any* v = findOptionValue(config_map, "itf")) {
    parseAnyString(*v, itf_path);
  } else if (has_dm && !RCXDM.getConfig().corner_list.empty()) {
    itf_path = RCXDM.getConfig().corner_list.front().get_process_file_path();
  }
  if (itf_path.empty()) {
    RCXLOG.error(Loc::current(), "captab_gen requires -itf <process_file> (or an initialized RCX corner)");
  }

  std::string map_path;
  if (const std::any* v = findOptionValue(config_map, "map")) {
    parseAnyString(*v, map_path);
  } else if (has_dm && !RCXDM.getConfig().mapping_file_path.empty()) {
    map_path = RCXDM.getConfig().mapping_file_path;
  }

  std::string width_map_path;
  if (const std::any* v = findOptionValue(config_map, "width_map")) {
    parseAnyString(*v, width_map_path);
  }

  std::string out_path;
  if (const std::any* v = findOptionValue(config_map, "out")) {
    parseAnyString(*v, out_path);
  } else if (has_dm && !RCXDM.getConfig().corner_list.empty()) {
    out_path = RCXDM.getConfig().corner_list.front().get_captab_file_path();
  }
  if (out_path.empty()) {
    RCXLOG.error(Loc::current(), "captab_gen requires -out <captab_file>");
  }

  field_solver::CaptabOptions opts;
  opts.fdm_config = fs_cfg.fdm2d;

  if (const std::any* v = findOptionValue(config_map, "plane")) {
    if (!parseAnyDouble(*v, opts.plane_width_um) || opts.plane_width_um <= 0.0) {
      RCXLOG.error(Loc::current(), "captab_gen: -plane must be > 0 (um)");
    }
  }

  if (const std::any* v = findOptionValue(config_map, "ratios")) {
    std::string ratios_csv;
    if (!parseAnyString(*v, ratios_csv)) {
      RCXLOG.error(Loc::current(), "captab_gen: -ratios expects a comma-separated string");
    }
    opts.spacing_ratios = field_solver::CaptabGenerator::parseSpacingRatios(ratios_csv);
  }

  if (const std::any* v = findOptionValue(config_map, "threads")) {
    if (!parseAnyInt(*v, opts.num_threads) || opts.num_threads <= 0) {
      RCXLOG.error(Loc::current(), "captab_gen: -threads must be a positive integer");
    }
  } else if (has_dm) {
    opts.num_threads = fs_cfg.resolveThreads(RCXDM.getConfig().thread_number);
  } else if (fs_cfg.has_thread_override) {
    opts.num_threads = fs_cfg.resolveThreads(1);
  } else {
    opts.num_threads = std::max(1, omp_get_max_threads());
  }

  if (const std::any* v = findOptionValue(config_map, "apply_scale")) {
    if (!parseAnyBool(*v, opts.apply_half_node_scale)) {
      RCXLOG.error(Loc::current(), "captab_gen: -apply_scale expects 0/1 or false/true");
    }
  }

  auto parsed = readProcessFile(itf_path);
  std::ostringstream errors;
  for (const auto& diagnostic : parsed.diagnostics) {
    const auto message = diagnostic.source_name + ":" + std::to_string(diagnostic.begin.line) + ":"
        + std::to_string(diagnostic.begin.column) + " [" + diagnostic.code + "] " + diagnostic.field_path + ": " + diagnostic.message;
    if (diagnostic.severity == ProcessSeverity::kError) {
      errors << message << '\n';
    } else {
      RCXLOG.warn(Loc::current(), message);
    }
  }
  if (!parsed) {
    RCXLOG.error(Loc::current(), "captab_gen failed to parse process file '", itf_path, "':\n", errors.str());
  }

  field_solver::FieldStack stack;
  if (!map_path.empty()) {
    const field_solver::StandaloneLayerMap layer_map = field_solver::FieldStackAdapter::readLayerMapFile(map_path);
    stack = field_solver::FieldStackAdapter::build(*parsed.technology, &layer_map);
  } else if (has_dm && !RCXDM.getDatabase().get_layer_table().get_design_name_to_process_name_map().empty()) {
    stack = field_solver::FieldStackAdapter::buildFromLayerTable(*parsed.technology, RCXDM.getDatabase().get_layer_table());
  } else {
    stack = field_solver::FieldStackAdapter::build(*parsed.technology, nullptr);
  }

  if (!width_map_path.empty()) {
    field_solver::FieldStackAdapter::applyWidthMapFile(width_map_path, stack);
  }

  const field_solver::CaptabGenStats stats = field_solver::CaptabGenerator::generateToFile(stack, opts, out_path);
  RCXLOG.info(Loc::current(),
              "Completed captab_gen -> '",
              out_path,
              "' (rows=",
              stats.total_rows,
              ", solved_2d_fdm=",
              stats.solved_patterns,
              ", threads=",
              opts.num_threads,
              ", elapsed_s=",
              stats.elapsed_sec,
              ")",
              monitor.getStatsInfo());
}

void RCXInterface::runFSFRW()
{
  if (!DataManager::hasInst()) {
    Logger::initInst();
    RCXLOG.error(Loc::current(), "fs_frw requires init_rcx to be called first.");
  }

  Monitor monitor;
  RCXLOG.info(Loc::current(), "Starting fs_frw...");

  TopoBuilder::initInst();
  RCXTB.build();
  TopoBuilder::destroyInst();

  EnvBuilder::initInst();
  RCXEB.build();
  EnvBuilder::destroyInst();

  VarProcessor::initInst();
  RCXVP.process();
  VarProcessor::destroyInst();

  ResExtractor::initInst();
  RCXRE.extract();
  ResExtractor::destroyInst();

  field_solver::FRWCapExtractor::extract();

  SPEFWriter::initInst();
  RCXSW.write();
  SPEFWriter::destroyInst();

  RCXLOG.info(Loc::current(), "Completed fs_frw", monitor.getStatsInfo());
}

void RCXInterface::destroyRCX()
{
  Monitor monitor;
  RCXLOG.info(Loc::current(), "Starting...");

  RCXDM.output();
  DataManager::destroyInst();
  _standalone_fs_config = field_solver::FieldSolverConfig{};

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
  if (config_json.contains("compress_spef") && !config_json.at("compress_spef").is_boolean())
    RCXLOG.error(Loc::current(), "compress_spef must be a boolean");
  config.compress_spef = config_json.value("compress_spef", false);
  if (config_json.contains("report_geometry")) {
    if (!config_json.at("report_geometry").is_boolean())
      RCXLOG.error(Loc::current(), "report_geometry must be a boolean");
    config.report_geometry = config_json["report_geometry"].get<bool>();
  }
  const auto raw_mapping_path = string_field(config_json, "mapping_file");
  if (raw_mapping_path.empty())
    RCXLOG.error(Loc::current(), "mapping_file must not be empty");
  config.mapping_file_path = RCXUTIL.getAbsolutePath(config_directory_path, raw_mapping_path);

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
    const auto raw_process_path = string_field(corner_json, "process_file");
    if (raw_process_path.empty())
      RCXLOG.error(Loc::current(), "process_file must not be empty");
    const auto process_path = std::filesystem::path(RCXUTIL.getAbsolutePath(config_directory_path, raw_process_path)).lexically_normal().string();
    corner.set_process_file_path(process_path);

    auto optional_path_field = [&](const nlohmann::json& obj, const char* key) -> std::string {
      if (!obj.contains(key)) {
        return {};
      }
      if (!obj.at(key).is_string()) {
        RCXLOG.error(Loc::current(), std::string(key) + " must be a string");
      }
      const auto raw = obj.at(key).get<std::string>();
      if (raw.empty()) {
        return {};
      }
      return std::filesystem::path(RCXUTIL.getAbsolutePath(config_directory_path, raw)).lexically_normal().string();
    };

    PatternCapConfig pattern_cap;
    pattern_cap.pattern_library_dir = optional_path_field(corner_json, "pattern_library_dir");
    pattern_cap.pattern_table_path = optional_path_field(corner_json, "pattern_table_file");
    pattern_cap.finite_table_path = optional_path_field(corner_json, "finite_table_file");
    pattern_cap.fallback_grid_path = optional_path_field(corner_json, "fallback_grid_file");
    pattern_cap.xlayer_table_path = optional_path_field(corner_json, "xlayer_table_file");
    pattern_cap.retention_file_path = optional_path_field(corner_json, "retention_file");

    if (corner_json.contains("pattern_cap")) {
      const auto& pc = corner_json.at("pattern_cap");
      if (!pc.is_object()) {
        RCXLOG.error(Loc::current(), "pattern_cap must be an object");
      }
      auto opt_bool = [&](const char* key, bool& dst) {
        if (!pc.contains(key)) return;
        if (!pc.at(key).is_boolean()) RCXLOG.error(Loc::current(), std::string("pattern_cap.") + key + " must be a boolean");
        dst = pc.at(key).get<bool>();
      };
      auto opt_int = [&](const char* key, int32_t& dst) {
        if (!pc.contains(key)) return;
        if (!pc.at(key).is_number_integer()) RCXLOG.error(Loc::current(), std::string("pattern_cap.") + key + " must be an integer");
        dst = pc.at(key).get<int32_t>();
      };
      auto opt_double = [&](const char* key, double& dst) {
        if (!pc.contains(key)) return;
        if (!pc.at(key).is_number()) RCXLOG.error(Loc::current(), std::string("pattern_cap.") + key + " must be numeric");
        const double v = pc.at(key).get<double>();
        if (!std::isfinite(v)) RCXLOG.error(Loc::current(), std::string("pattern_cap.") + key + " must be finite");
        dst = v;
      };
      auto opt_str = [&](const char* key, std::string& dst) {
        if (!pc.contains(key)) return;
        if (!pc.at(key).is_string()) RCXLOG.error(Loc::current(), std::string("pattern_cap.") + key + " must be a string");
        dst = pc.at(key).get<std::string>();
      };
      if (const auto d = optional_path_field(pc, "pattern_library_dir"); !d.empty()) pattern_cap.pattern_library_dir = d;
      if (const auto p = optional_path_field(pc, "pattern_table_file"); !p.empty()) pattern_cap.pattern_table_path = p;
      if (const auto p = optional_path_field(pc, "finite_table_file"); !p.empty()) pattern_cap.finite_table_path = p;
      if (const auto p = optional_path_field(pc, "fallback_grid_file"); !p.empty()) pattern_cap.fallback_grid_path = p;
      if (const auto p = optional_path_field(pc, "xlayer_table_file"); !p.empty()) pattern_cap.xlayer_table_path = p;
      if (const auto p = optional_path_field(pc, "retention_file"); !p.empty()) pattern_cap.retention_file_path = p;
      opt_int("multi_rank", pattern_cap.multi_rank);
      opt_bool("green_coords", pattern_cap.green_coords);
      opt_str("finite_interpolation", pattern_cap.finite_interpolation);
      opt_bool("half_node_scale", pattern_cap.half_node_scale);
      opt_bool("patch_coverage", pattern_cap.patch_coverage);
      opt_bool("via_pad_union", pattern_cap.via_pad_union);
      opt_bool("via_pad_skip_pin", pattern_cap.via_pad_skip_pin);
      opt_bool("pin_metal_union", pattern_cap.pin_metal_union);
      opt_str("stdcell_obs_context", pattern_cap.stdcell_obs_context);
      opt_bool("power_via_context", pattern_cap.power_via_context);
      opt_bool("stdcell_pg_pin_context", pattern_cap.stdcell_pg_pin_context);
      opt_str("cross_extension", pattern_cap.cross_extension);
      opt_double("cross_fringe_factor", pattern_cap.cross_fringe_factor);
      opt_str("cross_same_orient", pattern_cap.cross_same_orient);
      opt_bool("etched_cross", pattern_cap.etched_cross);
      opt_str("pin_cross_context", pattern_cap.pin_cross_context);
      opt_bool("xlayer_shielded", pattern_cap.xlayer_shielded);
      opt_str("xlayer_shield_mode", pattern_cap.xlayer_shield_mode);
      opt_bool("xlayer_special_full", pattern_cap.xlayer_special_full);
      opt_bool("corridor_signed", pattern_cap.corridor_signed);
      opt_int("xlayer_min_span", pattern_cap.xlayer_min_span);
      opt_int("xlayer_max_span", pattern_cap.xlayer_max_span);
      opt_double("xlayer_max_gap", pattern_cap.xlayer_max_gap);
      opt_double("xlayer_max_gap_smin_ratio", pattern_cap.xlayer_max_gap_smin_ratio);
      opt_double("xlayer_gnd_sub", pattern_cap.xlayer_gnd_sub);
      opt_bool("via_3d_cap", pattern_cap.via_3d_cap);
      opt_bool("via_3d_skip_pin_via", pattern_cap.via_3d_skip_pin_via);
      opt_double("via_3d_scale", pattern_cap.via_3d_scale);
      opt_double("eol_3d_scale", pattern_cap.eol_3d_scale);
      opt_bool("crossing_transmission", pattern_cap.crossing_transmission);
      opt_bool("retention_upper", pattern_cap.retention_upper);
      opt_bool("retention_exact_layer", pattern_cap.retention_exact_layer);
      opt_int("search_tracks", pattern_cap.search_tracks);
    }

    pattern_cap.resolveLibraryPaths();
    if (!pattern_cap.enabled() && corner_json.contains("captab_file")) {
      const auto captab_path = RCXUTIL.getAbsolutePath(config_directory_path, string_field(corner_json, "captab_file"));
      corner.set_captab_file_path(captab_path);
      if (PatternCapConfig::isUnifiedCaptabFile(captab_path)) {
        pattern_cap.pattern_table_path = captab_path;
      }
    }
    if (pattern_cap.enabled()) {
      if (corner_json.contains("captab_file") && corner.get_captab_file_path().empty()) {
        corner.set_captab_file_path(RCXUTIL.getAbsolutePath(config_directory_path, string_field(corner_json, "captab_file")));
      }
      if (pattern_cap.multi_rank < 1 || pattern_cap.multi_rank > 3) {
        RCXLOG.error(Loc::current(), "pattern_cap.multi_rank must be in [1, 3]");
      }
      corner.set_pattern_cap_config(pattern_cap);
    } else if (corner.get_captab_file_path().empty()) {
      corner.set_captab_file_path(RCXUTIL.getAbsolutePath(config_directory_path, string_field(corner_json, "captab_file")));
    }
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

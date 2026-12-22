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
#include "builder.h"
#include "config/CompareSpefConfig.hh"
#include "config/PlotSpefConfig.hh"
#include "config/RunRCXFromTopologyConfig.hh"
#include "idm.h"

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

#if 1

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

#if 1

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
  wrapEnvGroundShapes();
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
      for (idb::IdbSpecialWireSegment* idb_special_segment : idb_special_wire->segments()) {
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

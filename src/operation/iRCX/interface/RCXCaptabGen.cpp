// ***************************************************************************************
// Copyright (c) 2023-2025 Peng Cheng Laboratory
// Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip
//
// iEDA is licensed under Mulan PSL v2.
// You can use this software according to the terms and conditions of the Mulan PSL v2.
// You may obtain a copy of the License at:
// http://license.coscl.org.cn/MulanPSL2
//
// THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
// EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT,
// MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
// See the Mulan PSL v2 for more details.
// ***************************************************************************************
#include "RCXInterface.hpp"

#include <omp.h>

#include <algorithm>
#include <sstream>
#include <string>
#include <vector>

#include "CaptabCommon.hpp"
#include "CaptabGenerator.hpp"
#include "DataManager.hpp"
#include "FieldStackAdapter.hpp"
#include "Logger.hpp"
#include "Monitor.hpp"
#include "PreRouteCaptabGenerator.hpp"
#include "ProcessReader.hpp"
#include "RCXOptionParse.hpp"
#include "v2/CapLibraryBuilder.hpp"
#include "v2/CapLibraryIO.hpp"

namespace ircx {

namespace {

using detail::findOptionValue;
using detail::parseAnyBool;
using detail::parseAnyDouble;
using detail::parseAnyInt;
using detail::parseAnyString;

struct CommonCaptabArgs
{
  std::string mode = "v2";
  std::string itf_path;
  std::string map_path;
  std::string width_map_path;
  std::string out_path;
  bool has_plane = false;
  double plane_width_um = 100.0;
  bool has_ratios = false;
  std::vector<double> custom_ratios;
  int num_threads = 16;
  bool apply_scale = true;
  sfs::fdm::FDM2DConfig fdm_cfg;
};

CommonCaptabArgs parseCommonCaptabArgs(const std::map<std::string, std::any>& config_map,
                                       bool has_dm,
                                       field_solver::FieldSolverConfig fs_cfg)
{
  CommonCaptabArgs args;

  if (const std::any* v = findOptionValue(config_map, "mode")) {
    if (!parseAnyString(*v, args.mode) ||
        (args.mode != "v2" && args.mode != "signoff" && args.mode != "grid" && args.mode != "preroute")) {
      RCXLOG.error(Loc::current(), "captab_gen: -mode must be 'v2' (default), 'grid'/'signoff', or 'preroute'");
    }
  }

  if (const std::any* v = findOptionValue(config_map, "preset")) {
    std::string preset_str;
    if (!parseAnyString(*v, preset_str)) {
      RCXLOG.error(Loc::current(), "captab_gen: -preset expects a string");
    }
    const std::string fdm_preset =
        (args.mode == "v2" && preset_str == "compact") ? std::string("balanced") : preset_str;
    if (sfs::Status st = fs_cfg.applyPreset(fdm_preset); !st.ok()) {
      RCXLOG.error(Loc::current(), "captab_gen: ", st.message);
    }
  }

  if (const std::any* v = findOptionValue(config_map, "itf")) {
    if (!parseAnyString(*v, args.itf_path)) {
      RCXLOG.error(Loc::current(), "captab_gen: -itf expects a string");
    }
  } else if (has_dm && !RCXDM.getConfig().corner_list.empty()) {
    args.itf_path = RCXDM.getConfig().corner_list.front().get_process_file_path();
  }
  if (args.itf_path.empty()) {
    RCXLOG.error(Loc::current(), "captab_gen requires -itf <process_file> (or an initialized RCX corner)");
  }

  if (const std::any* v = findOptionValue(config_map, "map")) {
    if (!parseAnyString(*v, args.map_path)) {
      RCXLOG.error(Loc::current(), "captab_gen: -map expects a string");
    }
  } else if (has_dm && !RCXDM.getConfig().mapping_file_path.empty()) {
    args.map_path = RCXDM.getConfig().mapping_file_path;
  }

  if (const std::any* v = findOptionValue(config_map, "width_map")) {
    if (!parseAnyString(*v, args.width_map_path)) {
      RCXLOG.error(Loc::current(), "captab_gen: -width_map expects a string");
    }
  }

  if (const std::any* v = findOptionValue(config_map, "out")) {
    if (!parseAnyString(*v, args.out_path)) {
      RCXLOG.error(Loc::current(), "captab_gen: -out expects a string");
    }
  } else if (args.mode != "preroute" && has_dm && !RCXDM.getConfig().corner_list.empty()) {
    args.out_path = RCXDM.getConfig().corner_list.front().get_captab_file_path();
  }
  if (args.out_path.empty()) {
    RCXLOG.error(Loc::current(), "captab_gen requires explicit -out <captab_file>");
  }

  if (const std::any* v = findOptionValue(config_map, "plane")) {
    if (!parseAnyDouble(*v, args.plane_width_um) || args.plane_width_um <= 0.0) {
      RCXLOG.error(Loc::current(), "captab_gen: -plane must be > 0 (um)");
    }
    args.has_plane = true;
  }

  if (const std::any* v = findOptionValue(config_map, "ratios")) {
    std::string ratios_csv;
    if (!parseAnyString(*v, ratios_csv)) {
      RCXLOG.error(Loc::current(), "captab_gen: -ratios expects a comma-separated string");
    }
    args.custom_ratios = field_solver::captab_common::parseSpacingRatios(ratios_csv);
    args.has_ratios = true;
  }

  if (const std::any* v = findOptionValue(config_map, "threads")) {
    if (!parseAnyInt(*v, args.num_threads) || args.num_threads <= 0) {
      RCXLOG.error(Loc::current(), "captab_gen: -threads must be a positive integer");
    }
  } else if (has_dm) {
    args.num_threads = fs_cfg.resolveThreads(RCXDM.getConfig().thread_number);
  } else if (fs_cfg.has_thread_override) {
    args.num_threads = fs_cfg.resolveThreads(1);
  } else {
    args.num_threads = std::max(1, omp_get_max_threads());
  }

  if (const std::any* v = findOptionValue(config_map, "apply_scale")) {
    if (!parseAnyBool(*v, args.apply_scale)) {
      RCXLOG.error(Loc::current(), "captab_gen: -apply_scale expects 0/1 or false/true");
    }
  }

  if (const std::any* v = findOptionValue(config_map, "min_step")) {
    double min_step = 0.0;
    if (!parseAnyDouble(*v, min_step) || min_step <= 0.0) {
      RCXLOG.error(Loc::current(), "captab_gen: -min_step must be > 0 (um)");
    }
    fs_cfg.fdm2d.grid.h_min = min_step;
  }
  if (const std::any* v = findOptionValue(config_map, "growth")) {
    double growth = 0.0;
    if (!parseAnyDouble(*v, growth) || growth <= 1.0) {
      RCXLOG.error(Loc::current(), "captab_gen: -growth must be > 1.0");
    }
    fs_cfg.fdm2d.grid.stretch_ratio = growth;
  }

  args.fdm_cfg = fs_cfg.fdm2d;
  return args;
}

ProcessTechnology parseProcessItf(const std::string& itf_path, const char* context_label)
{
  auto parsed = readProcessFile(itf_path);
  std::ostringstream errors;
  for (const auto& diagnostic : parsed.diagnostics) {
    const auto message = diagnostic.source_name + ":" + std::to_string(diagnostic.begin.line) + ":" +
                         std::to_string(diagnostic.begin.column) + " [" + diagnostic.code + "] " +
                         diagnostic.field_path + ": " + diagnostic.message;
    if (diagnostic.severity == ProcessSeverity::kError) {
      errors << message << '\n';
    } else {
      RCXLOG.warn(Loc::current(), message);
    }
  }
  if (!parsed) {
    RCXLOG.error(Loc::current(), context_label, " failed to parse process file '", itf_path, "':\n", errors.str());
  }
  return *parsed.technology;
}

field_solver::FieldStack loadFieldStack(const CommonCaptabArgs& args, bool has_dm)
{
  const ProcessTechnology tech = parseProcessItf(args.itf_path, "captab_gen");
  if (!args.map_path.empty()) {
    const field_solver::StandaloneLayerMap layer_map = field_solver::FieldStackAdapter::readLayerMapFile(args.map_path);
    return field_solver::FieldStackAdapter::build(tech, &layer_map);
  }
  if (has_dm && !RCXDM.getDatabase().get_layer_table().get_design_name_to_process_name_map().empty()) {
    return field_solver::FieldStackAdapter::buildFromLayerTable(tech, RCXDM.getDatabase().get_layer_table());
  }
  return field_solver::FieldStackAdapter::build(tech, nullptr);
}

void runV2CaptabGen(const CommonCaptabArgs& args,
                    const std::map<std::string, std::any>& config_map,
                    Monitor& monitor)
{
  // Pure process-only stack (independent of design DB, mapping files, or design width overrides).
  if (!args.width_map_path.empty()) {
    RCXLOG.error(Loc::current(), "captab_gen (mode=v2): -width_map is not allowed; V2 libraries are pure ITF-only");
  }
  const ProcessTechnology tech = parseProcessItf(args.itf_path, "captab_gen (mode=v2)");
  const field_solver::FieldStack stack = field_solver::FieldStackAdapter::build(tech, /*layer_map=*/nullptr);

  field_solver::v2::CapLibraryBuildOptions opts;
  opts.fdm_config = args.fdm_cfg;
  opts.num_threads = args.num_threads;
  opts.preset = field_solver::v2::SamplingPreset::kCompact;

  if (const std::any* v = findOptionValue(config_map, "preset")) {
    std::string p;
    if (!parseAnyString(*v, p)) {
      RCXLOG.error(Loc::current(), "captab_gen (mode=v2): -preset expects a string");
    }
    if (p == "accurate" || p == "fine") {
      opts.preset = field_solver::v2::SamplingPreset::kAccurate;
    } else if (p == "compact" || p == "balanced") {
      opts.preset = field_solver::v2::SamplingPreset::kCompact;
    } else if (p == "fast") {
      opts.preset = field_solver::v2::SamplingPreset::kFast;
    } else {
      RCXLOG.error(Loc::current(), "captab_gen (mode=v2): -preset must be 'compact', 'accurate', or 'fast'");
    }
  }
  if (const std::any* v = findOptionValue(config_map, "domain")) {
    if (!parseAnyDouble(*v, opts.lateral_window_um) || opts.lateral_window_um <= 0.0) {
      RCXLOG.error(Loc::current(), "captab_gen (mode=v2): -domain must be > 0 (um)");
    }
  }
  if (const std::any* v = findOptionValue(config_map, "side_tangent")) {
    if (!parseAnyBool(*v, opts.apply_side_tangent)) {
      RCXLOG.error(Loc::current(), "captab_gen (mode=v2): -side_tangent expects 0/1 or false/true");
    }
  }

  bool compress = args.out_path.size() >= 3 && args.out_path.compare(args.out_path.size() - 3, 3, ".gz") == 0;
  if (const std::any* v = findOptionValue(config_map, "compress")) {
    if (!parseAnyBool(*v, compress)) {
      RCXLOG.error(Loc::current(), "captab_gen (mode=v2): -compress expects 0/1 or false/true");
    }
  }

  field_solver::v2::CharacterizationReport rep;
  const cap_v2::CapLibrary lib = field_solver::v2::CapLibraryBuilder::buildFromStack(stack, opts, &rep);
  cap_v2::writeCapLibraryFile(args.out_path, lib, compress);

  RCXLOG.info(Loc::current(),
              "Completed captab_gen (mode=v2) -> '",
              args.out_path,
              "' (base_ctx=",
              rep.base_contexts,
              ", pair_ctx=",
              rep.pair_contexts,
              ", ret_ctx=",
              rep.retention_contexts,
              ", tra_ctx=",
              rep.transmission_contexts,
              ", solves=",
              rep.totalSolves(),
              ", compress=",
              (compress ? 1 : 0),
              ", threads=",
              opts.num_threads,
              ", elapsed_s=",
              rep.wall_seconds,
              ", max_res=",
              rep.max_residual,
              ", max_closure=",
              rep.max_charge_closure,
              ")",
              monitor.getStatsInfo());
}

void runPreRouteCaptabGen(const field_solver::FieldStack& stack,
                          const CommonCaptabArgs& args,
                          const std::map<std::string, std::any>& config_map,
                          Monitor& monitor)
{
  field_solver::PreRouteCaptabOptions opts;
  opts.fdm_config = args.fdm_cfg;
  opts.num_threads = args.num_threads;
  opts.apply_half_node_scale = args.apply_scale;
  if (args.has_plane) opts.plane_width_um = args.plane_width_um;
  if (args.has_ratios) opts.spacing_ratios = args.custom_ratios;

  if (const std::any* v = findOptionValue(config_map, "process")) {
    if (!parseAnyString(*v, opts.process_name)) {
      RCXLOG.error(Loc::current(), "captab_gen: -process expects a string");
    }
  }
  if (const std::any* v = findOptionValue(config_map, "etch_mode")) {
    std::string em;
    if (!parseAnyString(*v, em) || (em != "baked" && em != "nominal")) {
      RCXLOG.error(Loc::current(), "captab_gen: -etch_mode must be 'baked' or 'nominal'");
    }
    opts.bake_etch = (em == "baked");
  }
  if (const std::any* v = findOptionValue(config_map, "widths_mode")) {
    std::string wm;
    if (!parseAnyString(*v, wm) || (wm != "full" && wm != "compact")) {
      RCXLOG.error(Loc::current(), "captab_gen: -widths_mode must be 'full' or 'compact'");
    }
    opts.full_widths = (wm == "full");
  }
  if (const std::any* v = findOptionValue(config_map, "side_tangent")) {
    if (!parseAnyBool(*v, opts.apply_side_tangent)) {
      RCXLOG.error(Loc::current(), "captab_gen: -side_tangent expects 0/1 or false/true");
    }
  }
  if (const std::any* v = findOptionValue(config_map, "via_cap_ff")) {
    double vc = 0.0;
    if (!parseAnyDouble(*v, vc) || vc < 0.0) {
      RCXLOG.error(Loc::current(), "captab_gen: -via_cap_ff must be >= 0");
    }
    opts.override_via_cap_ff = vc;
  }
  if (const std::any* v = findOptionValue(config_map, "domain")) {
    if (!parseAnyDouble(*v, opts.domain_half_width_um) || opts.domain_half_width_um <= 0.0) {
      RCXLOG.error(Loc::current(), "captab_gen: -domain must be > 0 (um)");
    }
  }
  if (const std::any* v = findOptionValue(config_map, "allow_missing_rc")) {
    bool allow_missing = false;
    if (!parseAnyBool(*v, allow_missing)) {
      RCXLOG.error(Loc::current(), "captab_gen: -allow_missing_rc expects 0/1 or false/true");
    }
    opts.require_resistance = !allow_missing;
  }

  const field_solver::PreRouteCaptabStats stats =
      field_solver::PreRouteCaptabGenerator::generateToFile(stack, opts, args.out_path);
  RCXLOG.info(Loc::current(),
              "Completed captab_gen (mode=preroute) -> '",
              args.out_path,
              "' (rows=",
              stats.total_rows,
              ", solved_2d_fdm=",
              stats.solved_patterns,
              ", threads=",
              opts.num_threads,
              ", elapsed_s=",
              stats.elapsed_sec,
              ", max_res=",
              stats.max_residual,
              ", max_closure=",
              stats.max_charge_closure,
              ")",
              monitor.getStatsInfo());
}

void runGridCaptabGen(field_solver::FieldStack& stack,
                      const CommonCaptabArgs& args,
                      const std::map<std::string, std::any>& config_map,
                      Monitor& monitor)
{
  field_solver::CaptabOptions opts;
  opts.fdm_config = args.fdm_cfg;
  opts.num_threads = args.num_threads;
  opts.apply_half_node_scale = args.apply_scale;
  if (args.has_plane) opts.plane_width_um = args.plane_width_um;
  if (args.has_ratios) opts.spacing_ratios = args.custom_ratios;

  if (const std::any* v = findOptionValue(config_map, "directional")) {
    if (!parseAnyBool(*v, opts.directional_ground)) {
      RCXLOG.error(Loc::current(), "captab_gen: -directional expects 0/1 or false/true");
    }
  }
  if (const std::any* v = findOptionValue(config_map, "width_map_units")) {
    std::string units;
    if (!parseAnyString(*v, units) || (units != "silicon" && units != "drawn")) {
      RCXLOG.error(Loc::current(), "captab_gen: -width_map_units must be 'silicon' or 'drawn'");
    }
    opts.nominal_width_is_drawn = (units == "drawn");
  }

  if (!args.width_map_path.empty()) {
    field_solver::FieldStackAdapter::applyWidthMapFile(args.width_map_path, stack);
  }

  const field_solver::CaptabGenStats stats = field_solver::CaptabGenerator::generateToFile(stack, opts, args.out_path);
  RCXLOG.info(Loc::current(),
              "Completed captab_gen (mode=grid) -> '",
              args.out_path,
              "' (rows=",
              stats.total_rows,
              ", solved_2d_fdm=",
              stats.solved_patterns,
              ", directional=",
              (opts.directional_ground ? 1 : 0),
              ", threads=",
              opts.num_threads,
              ", elapsed_s=",
              stats.elapsed_sec,
              ")",
              monitor.getStatsInfo());
}

}  // namespace

void RCXInterface::captabGen(std::map<std::string, std::any> config_map)
{
  Logger::initInst();
  Monitor monitor;
  RCXLOG.info(Loc::current(), "Starting captab_gen...");

  const bool has_dm = DataManager::hasInst();
  const CommonCaptabArgs args = parseCommonCaptabArgs(config_map, has_dm, activeFieldSolverConfig());

  if (args.mode == "v2") {
    runV2CaptabGen(args, config_map, monitor);
    return;
  }

  field_solver::FieldStack stack = loadFieldStack(args, has_dm);

  if (args.mode == "preroute") {
    runPreRouteCaptabGen(stack, args, config_map, monitor);
  } else {
    runGridCaptabGen(stack, args, config_map, monitor);
  }
}

}  // namespace ircx

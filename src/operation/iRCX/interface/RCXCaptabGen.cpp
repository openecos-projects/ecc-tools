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

namespace ircx {

namespace {

using detail::findOptionValue;
using detail::parseAnyBool;
using detail::parseAnyDouble;
using detail::parseAnyInt;
using detail::parseAnyString;

struct CommonCaptabArgs
{
  std::string mode = "signoff";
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

  if (const std::any* v = findOptionValue(config_map, "preset")) {
    std::string preset_str;
    if (!parseAnyString(*v, preset_str)) {
      RCXLOG.error(Loc::current(), "captab_gen: -preset expects a string");
    }
    if (sfs::Status st = fs_cfg.applyPreset(preset_str); !st.ok()) {
      RCXLOG.error(Loc::current(), "captab_gen: ", st.message);
    }
  }

  if (const std::any* v = findOptionValue(config_map, "mode")) {
    if (!parseAnyString(*v, args.mode) || (args.mode != "signoff" && args.mode != "preroute")) {
      RCXLOG.error(Loc::current(), "captab_gen: -mode must be 'signoff' or 'preroute'");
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
  } else if (args.mode == "signoff" && has_dm && !RCXDM.getConfig().corner_list.empty()) {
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

field_solver::FieldStack loadFieldStack(const CommonCaptabArgs& args, bool has_dm)
{
  auto parsed = readProcessFile(args.itf_path);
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
    RCXLOG.error(Loc::current(), "captab_gen failed to parse process file '", args.itf_path, "':\n", errors.str());
  }

  if (!args.map_path.empty()) {
    const field_solver::StandaloneLayerMap layer_map = field_solver::FieldStackAdapter::readLayerMapFile(args.map_path);
    return field_solver::FieldStackAdapter::build(*parsed.technology, &layer_map);
  }
  if (has_dm && !RCXDM.getDatabase().get_layer_table().get_design_name_to_process_name_map().empty()) {
    return field_solver::FieldStackAdapter::buildFromLayerTable(*parsed.technology, RCXDM.getDatabase().get_layer_table());
  }
  return field_solver::FieldStackAdapter::build(*parsed.technology, nullptr);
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

void runSignoffCaptabGen(field_solver::FieldStack& stack,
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
              "Completed captab_gen -> '",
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
  field_solver::FieldStack stack = loadFieldStack(args, has_dm);

  if (args.mode == "preroute") {
    runPreRouteCaptabGen(stack, args, config_map, monitor);
  } else {
    runSignoffCaptabGen(stack, args, config_map, monitor);
  }
}

}  // namespace ircx

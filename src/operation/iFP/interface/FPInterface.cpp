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

#include "FPInterface.hpp"

#include <omp.h>

#include <cmath>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <limits>
#include <set>
#include <sstream>
#include <stdexcept>

#include "DataManager.hpp"
#include "DieBuilder.hpp"
#include "IOPlacer.hpp"
#include "IdbEnum.h"
#include "Logger.hpp"
#include "MacroPlacer.hpp"
#include "Monitor.hpp"
#include "PDNGenerator.hpp"
#include "PhyPlacer.hpp"
#include "ReplayCapture.hpp"
#include "Utility.hpp"
#include "idm.h"
#include "json.hpp"

namespace ifp {

FPInterface* FPInterface::_fp_interface_instance = nullptr;

// public

FPInterface& FPInterface::getInst()
{
  if (_fp_interface_instance == nullptr) {
    _fp_interface_instance = new FPInterface();
  }
  return *_fp_interface_instance;
}

void FPInterface::destroyInst()
{
  if (_fp_interface_instance != nullptr) {
    delete _fp_interface_instance;
    _fp_interface_instance = nullptr;
  }
}

void FPInterface::initFP(std::map<std::string, std::any> config_map)
{
  _run_state = RunCommitState::kFailed;
  if (_previous_max_threads == 0) {
    _previous_max_threads = omp_get_max_threads();
  } else {
    Logger::destroyInst();
  }
  ReplayCaptureGuard replay_capture;
  beginReplayCapture();
  _pg_via_min_size_cache.clear();
  _pg_via_stack_cache.clear();
  _pg_via_shapes_cache.clear();
  _core_obs_max_via_height_cache.clear();
  _adjusted_via_count = 0;
  Logger::initInst();
  // clang-format off
  FPLOG.info(Loc::current(), ">>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>");
  FPLOG.info(Loc::current(), "______________________     _____________________________________  ");
  FPLOG.info(Loc::current(), "___(_)__  ____/__  __ \\    __  ___/__  __/__    |__  __ \\__  __/");
  FPLOG.info(Loc::current(), "__  /__  /_   __  /_/ /    _____ \\__  /  __  /| |_  /_/ /_  /    ");
  FPLOG.info(Loc::current(), "_  / _  __/   _  ____/     ____/ /_  /   _  ___ |  _, _/_  /      ");
  FPLOG.info(Loc::current(), "/_/  /_/      /_/          /____/ /_/    /_/  |_/_/ |_| /_/       ");
  FPLOG.info(Loc::current(), ">>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>");
  // clang-format on
  Monitor monitor;
  FPLOG.info(Loc::current(), "Starting...");

  DataManager::initInst();
  input(config_map);
  FPDM.finalizeInput();

  FPLOG.info(Loc::current(), "Completed", monitor.getStatsInfo());
  _run_state = RunCommitState::kReady;
  replay_capture.release();
}

void FPInterface::runFP()
{
  ReplayCaptureGuard replay_capture;
  _run_state = RunCommitState::kFailed;
  Monitor monitor;
  FPLOG.info(Loc::current(), "Starting...");

  DieBuilder::initInst();
  FPDB.build();
  DieBuilder::destroyInst();

  IOPlacer::initInst();
  if (FPDM.getConfig().io_placer_mode == IOPlacerMode::kIOCell && !FPIP.planDieForIO()) {
    FPLOG.error(Loc::current(), "IO cell capacity check failed; stopping floorplan.");
    IOPlacer::destroyInst();
    return;
  }
  FPIP.place();
  captureReplay("io_placement", "place io pins");
  IOPlacer::destroyInst();

  MacroPlacer::initInst();
  FPMP.place();
  MacroPlacer::destroyInst();

  PhyPlacer::initInst();
  FPPP.place();
  PhyPlacer::destroyInst();

  PDNGenerator::initInst();
  FPPG.generate();
  captureReplay("pdn_complete", "PDN");
  PDNGenerator::destroyInst();

  FPLOG.info(Loc::current(), "Completed", monitor.getStatsInfo());
  _run_state = RunCommitState::kPendingFullOutput;
  replay_capture.release();
}

void FPInterface::runMacroPlacement()
{
  _run_state = RunCommitState::kFailed;
  MacroPlacer::initInst();
  FPMP.placeMacros();
  MacroPlacer::destroyInst();
  outputMacroPlacement();
  _run_state = RunCommitState::kCommitted;
}

void FPInterface::runSimpleFP()
{
  _run_state = RunCommitState::kFailed;
  ReplayCaptureGuard replay_capture;
  Monitor monitor;
  FPLOG.info(Loc::current(), "Starting...");

  DieBuilder::initInst();
  FPDB.build();
  DieBuilder::destroyInst();

  IOPlacer::initInst();
  if (FPDM.getConfig().io_placer_mode == IOPlacerMode::kIOCell && !FPIP.planDieForIO()) {
    FPLOG.error(Loc::current(), "IO cell capacity check failed; stopping simple floorplan.");
    IOPlacer::destroyInst();
    return;
  }
  FPIP.placeAuto();
  captureReplay("io_placement", "init floorplan");
  IOPlacer::destroyInst();

  if (!_design_source) {
    outputFloorplan();
    outputIOPinList();
  }

  FPLOG.info(Loc::current(), "Completed", monitor.getStatsInfo());
  _run_state = RunCommitState::kCommitted;
  replay_capture.release();
}

void FPInterface::destroyFP()
{
  ReplayCaptureGuard replay_capture;
  // Teardown must run even when an IDB write fails in an embedded host.
  struct Cleanup
  {
    int previous_max_threads;
    ~Cleanup()
    {
      DieBuilder::destroyInst();
      IOPlacer::destroyInst();
      MacroPlacer::destroyInst();
      PhyPlacer::destroyInst();
      PDNGenerator::destroyInst();
      DataManager::destroyInst();
      Logger::destroyInst();
      if (previous_max_threads > 0) {
        omp_set_num_threads(previous_max_threads);
      }
    }
  } cleanup{std::exchange(_previous_max_threads, 0)};

  if (_run_state == RunCommitState::kPendingFullOutput) {
    _run_state = RunCommitState::kFailed;
    Monitor monitor;
    FPLOG.info(Loc::current(), "Starting...");

    output();
    _run_state = RunCommitState::kCommitted;

    FPLOG.info(Loc::current(), "Completed", monitor.getStatsInfo());
  }
}

void FPInterface::abortFP()
{
  DataManager::destroyInst();
  Logger::destroyInst();
}

#endif

#if 1  // debug iFP

void FPInterface::debugInputMacro(std::map<std::string, std::any> config_map)
{
  const auto path = FPUTIL.getConfigValue<std::string>(config_map, "-path", "");
  if (path.empty()) {
    FPLOG.error(Loc::current(), "The macro placement file path is empty!");
  }
  const auto placements = parseMacroPlacements(path, checkedMicronDBU(), true);
  auto* design = dmInst->get_idb_design();
  for (const auto& placement : placements) {
    if (!design->placeInstance(placement.name, placement.x, placement.y, unwrapPlacementOrientation(placement.orient), idb::IdbPlacementStatus::kFixed)) {
      FPLOG.error(Loc::current(), "Failed to place macro '", placement.name, "' from '", path, "'.");
    }
  }
  FPLOG.info(Loc::current(), "Loaded ", placements.size(), " macro placement(s) from '", path, "'.");
}

namespace {

std::string resolveTempDirectory(const std::filesystem::path& config_file, const std::string& setting)
{
  namespace fs = std::filesystem;
  const auto directory = config_file.parent_path();
  const auto resolved = fs::weakly_canonical(directory / setting);
  auto is_ancestor = [](const fs::path& candidate, fs::path child) {
    for (; !child.empty(); child = child.parent_path()) {
      if (child == candidate) {
        return true;
      }
      if (child == child.root_path()) {
        break;
      }
    }
    return false;
  };
  auto contains_config = [&](const fs::path& candidate) {
    return is_ancestor(candidate, fs::weakly_canonical(directory)) || is_ancestor(candidate, fs::weakly_canonical(config_file).parent_path());
  };
  if (setting.empty() || setting == "." || contains_config(resolved)) {
    const auto fallback = directory / "fp_temp_directory";
    if (contains_config(fs::weakly_canonical(fallback))) {
      FPLOG.error(Loc::current(), "The default iFP temporary directory resolves to a config ancestor.");
    }
    return fallback.string();
  }
  return resolved.string();
}

int32_t positiveInteger(const nlohmann::json& value, const char* path)
{
  if (!value.is_number_integer() || value < 1 || value > std::numeric_limits<int32_t>::max()) {
    FPLOG.error(Loc::current(), path, " must be a positive 32-bit integer.");
  }
  return value.get<int32_t>();
}

double number(const nlohmann::json& value, const char* path, double minimum, bool inclusive = true, double maximum = std::numeric_limits<double>::max())
{
  if (!value.is_number()) {
    FPLOG.error(Loc::current(), path, " must be a number.");
  }

  // A native source has already projected the nets. Refresh the coordinates
  // of connected macro terminals using the newly applied placement.
  if (_design_source) {
    for (Net& net : database.get_net_list()) {
      for (NetPin& pin : net.get_net_pin_list()) {
        if (!pin.get_io() && placed_macro_names.contains(pin.get_instance_name())) {
          Instance& instance = *instance_map.at(pin.get_instance_name());
          idb::IdbCoordinate<int32_t> origin(instance.get_x(), instance.get_y());
          idb::IdbCoordinate<int32_t> coord(origin.get_x() + pin.get_offset_x(), origin.get_y() + pin.get_offset_y());
          idb::IdbOrientTransform transform(unwrapPlacementOrientation(instance.get_orient()), &origin, instance.get_width(), instance.get_height());
          transform.transformCoordinate(&coord);
          pin.set_coord(coord.get_x(), coord.get_y());
          pin.set_placed(true);
        }
      }
    }
  }

  FPLOG.info(Loc::current(), "Loaded ", placement_list.size(), " fixed macro placement(s) from '", macro_place_file_path,
             "' directly into the iFP database.");
}

const nlohmann::json& optionalArray(const nlohmann::json& object, const char* key, const char* path)
{
  static const auto empty = nlohmann::json::array();
  const auto entry = object.find(key);
  if (entry == object.end()) {
    return empty;
  }
  if (!entry->is_array()) {
    FPLOG.error(Loc::current(), path, ".", key, " must be an array.");
  }
  return *entry;
}

bool fitsCoordinate(double dbu)
{
  return std::isfinite(dbu) && dbu >= std::numeric_limits<int32_t>::min() && dbu <= std::numeric_limits<int32_t>::max();
}

void FPInterface::setDesignSource(std::shared_ptr<FPDesignSource> source)
{
  _design_source = std::move(source);
}

void FPInterface::input(std::map<std::string, std::any>& config_map)
{
  wrapConfig(config_map);
  const Config& config = FPDM.getConfig();
  if (!_design_source && config.io_placer_mode == IOPlacerMode::kIOCell) {
    idb::IdbDesign* design = dmInst->get_idb_design();
    for (const PGGlobalConnect& rule : config.pg_connect_list) {
      const std::string& name = rule.get_net_name();
      if (design->get_net_list()->find_net(name) != nullptr || design->get_special_net_list()->find_net(name) != nullptr) {
        continue;
      }
      const auto type = rule.get_net_type() == PGNetType::kPower ? idb::IdbConnectType::kPower : idb::IdbConnectType::kGround;
      if (design->createOrFindNet(name, type) == nullptr) {
        FPLOG.error(Loc::current(), "Cannot create IO supply net '", name, "'.");
      }
    }
    if (!known) {
      FPLOG.error(Loc::current(), "Unknown config key '", path, ".", item.key(), "'.");
    }
  }
}

}  // namespace

void FPInterface::wrapConfig(std::map<std::string, std::any>& config_map)
{
  Config config{};
  config.die_aspect_ratio = -1.0;
  config.die_utilization = -1.0;
  config.die_width_micron = -1.0;
  config.die_height_micron = -1.0;

  const auto config_path = FPUTIL.getConfigValue<std::string>(config_map, "-config", "");
  if (config_path.empty()) {
    FPLOG.error(Loc::current(), "The iFP config file path is empty.");
  }
  const auto config_file_path = std::filesystem::absolute(config_path);
  std::ifstream config_file_stream(config_file_path);
  if (!config_file_stream.is_open()) {
    FPLOG.error(Loc::current(), "Failed to open config file '", config_file_path.string(), "'!");
  }

  nlohmann::json config_json;
  try {
    config_file_stream >> config_json;
    if (!config_json.is_object()) {
      FPLOG.error(Loc::current(), "The iFP config must be a JSON object.");
    }
    checkKeys(config_json, {"ifp", "macro_placer", "die_builder", "io_placer", "phy_placer", "pdn_generator"}, "config");

    std::filesystem::path config_directory_path = config_file_path.parent_path();
    nlohmann::json& ifp_json = config_json["ifp"];
    checkKeys(ifp_json, {"temp_directory_path", "thread_number"}, "ifp");
    config.temp_directory_path = resolveTempDirectory(config_file_path, ifp_json.at("temp_directory_path").get<std::string>());
    config.thread_number = positiveInteger(ifp_json.at("thread_number"), "ifp.thread_number");

    nlohmann::json& macro_placer_json = config_json["macro_placer"];
    checkKeys(macro_placer_json,
              {"mode", "file_path", "macro_placement_halo", "macro_routing_halo", "adaptive_halo_spacing", "dynamic_halo", "sole_layer_blockage",
               "macro_placement_halo_explicit", "spacing_micron", "route_bottom_layer", "route_top_layer"},
              "macro_placer");
    config.macro_adaptive_halo_spacing = macro_placer_json.value("adaptive_halo_spacing", false);
    config.macro_dynamic_halo = macro_placer_json.value("dynamic_halo", false);
    config.macro_sole_layer_blockage = macro_placer_json.value("sole_layer_blockage", false);
    config.macro_placement_halo_explicit = macro_placer_json.value("macro_placement_halo_explicit", false);
    config.macro_spacing_micron
        = macro_placer_json.contains("spacing_micron") ? number(macro_placer_json.at("spacing_micron"), "macro_placer.spacing_micron", -1.0) : -1.0;
    config.macro_route_bottom_layer = macro_placer_json.value("route_bottom_layer", "");
    config.macro_route_top_layer = macro_placer_json.value("route_top_layer", "");
    // Older ECC configurations write mode; placement is now selected by file_path.
    if (macro_placer_json.contains("mode")) {
      std::string mode = macro_placer_json["mode"].get<std::string>();
      if (mode != "auto" && mode != "file") {
        FPLOG.error(Loc::current(), "Unknown macro_placer.mode '", mode, "'. Expected auto or file.");
      }
    }
    std::string macro_file_path = macro_placer_json.value("file_path", "");
    config.input_macro_path = macro_file_path.empty() ? "" : FPUTIL.getAbsolutePath(config_directory_path, macro_file_path);
    config.macro_placement_halo = number(macro_placer_json.at("macro_placement_halo"), "macro_placer.macro_placement_halo", 0.0);
    config.macro_routing_halo = number(macro_placer_json.at("macro_routing_halo"), "macro_placer.macro_routing_halo", 0.0);

    nlohmann::json& die_builder_json = config_json["die_builder"];
    checkKeys(die_builder_json, {"mode", "site_name", "margin", "die_util", "die_size"}, "die_builder");
    config.die_mode = GetDieModeByName()(die_builder_json["mode"].get<std::string>());
    config.die_site_name = die_builder_json["site_name"].get<std::string>();
    nlohmann::json& die_margin_json = die_builder_json["margin"];
    checkKeys(die_margin_json, {"left_micron", "right_micron", "top_micron", "bottom_micron"}, "die_builder.margin");
    config.die_margin_left_micron = number(die_margin_json.at("left_micron"), "die_builder.margin.left_micron", 0.0);
    config.die_margin_right_micron = number(die_margin_json.at("right_micron"), "die_builder.margin.right_micron", 0.0);
    config.die_margin_top_micron = number(die_margin_json.at("top_micron"), "die_builder.margin.top_micron", 0.0);
    config.die_margin_bottom_micron = number(die_margin_json.at("bottom_micron"), "die_builder.margin.bottom_micron", 0.0);
    if (config.die_mode == DieMode::kDieUtil || die_builder_json.contains("die_util")) {
      nlohmann::json& die_util_json = die_builder_json["die_util"];
      checkKeys(die_util_json, {"aspect_ratio", "utilization"}, "die_builder.die_util");
      if (config.die_mode == DieMode::kDieUtil) {
        config.die_aspect_ratio = number(die_util_json.at("aspect_ratio"), "die_builder.die_util.aspect_ratio", 0.0, false);
        config.die_utilization = number(die_util_json.at("utilization"), "die_builder.die_util.utilization", 0.0, false, 1.0);
      }
    }
    if (config.die_mode == DieMode::kDieSize || die_builder_json.contains("die_size")) {
      nlohmann::json& die_size_json = die_builder_json["die_size"];
      checkKeys(die_size_json, {"width_micron", "height_micron"}, "die_builder.die_size");
      if (config.die_mode == DieMode::kDieSize) {
        config.die_width_micron = number(die_size_json.at("width_micron"), "die_builder.die_size.width_micron", 0.0, false);
        config.die_height_micron = number(die_size_json.at("height_micron"), "die_builder.die_size.height_micron", 0.0, false);
      }
    }

    nlohmann::json& io_placer_json = config_json["io_placer"];
    checkKeys(io_placer_json, {"mode", "file_path", "io_layer_list", "io_pin", "io_cell"}, "io_placer");
    if (io_placer_json.contains("io_pin")) {
      checkKeys(io_placer_json["io_pin"], {"mode", "file_path", "io_layer_list"}, "io_placer.io_pin");
    }
    const std::string io_mode = io_placer_json.value("mode", "io_pin");
    const bool legacy_io_pin_schema = io_mode == "auto" || io_mode == "file";
    config.io_placer_mode = legacy_io_pin_schema ? IOPlacerMode::kIOPin : GetIOPlacerModeByName()(io_mode);

    // Keep the old flat schema working while accepting the independent io_pin/io_cell schema.
    nlohmann::json io_pin_json
        = io_placer_json.contains("io_pin") ? io_placer_json["io_pin"] : (legacy_io_pin_schema ? io_placer_json : nlohmann::json::object());
    config.io_pin_placement_mode = GetPlacementModeByName()(io_pin_json.value("mode", "auto"));
    std::string io_pin_file_path = io_pin_json.value("file_path", "");
    config.input_io_pin_path = io_pin_file_path.empty() ? "" : FPUTIL.getAbsolutePath(config_directory_path, io_pin_file_path);
    if (io_pin_json.contains("io_layer_list")) {
      for (const nlohmann::json& layer_name_json : optionalArray(io_pin_json, "io_layer_list", "io_placer.io_pin")) {
        config.io_pin_layer_name_list.push_back(layer_name_json.get<std::string>());
      }
    }

    if (io_placer_json.contains("io_cell")) {
      nlohmann::json& io_cell_json = io_placer_json["io_cell"];
      checkKeys(io_cell_json, {"mode", "file_path", "definition_file_path", "power", "auto_resize"}, "io_placer.io_cell");
      if (io_cell_json.contains("power")) {
        checkKeys(io_cell_json["power"], {"target_group_spacing"}, "io_placer.io_cell.power");
      }
      if (io_cell_json.contains("auto_resize")) {
        checkKeys(io_cell_json["auto_resize"], {"enable"}, "io_placer.io_cell.auto_resize");
      }
      config.io_cell_mode = GetPlacementModeByName()(io_cell_json.value("mode", "auto"));
      std::string io_cell_file_path = io_cell_json.value("file_path", "");
      std::string definition_file_path = io_cell_json.value("definition_file_path", "");
      config.io_cell_file = io_cell_file_path.empty() ? "" : FPUTIL.getAbsolutePath(config_directory_path, io_cell_file_path);
      config.io_cell_definition_file = definition_file_path.empty() ? "" : FPUTIL.getAbsolutePath(config_directory_path, definition_file_path);
      nlohmann::json power_json = io_cell_json.value("power", nlohmann::json::object());
      config.io_cell_power_spacing_micron
          = number(power_json.value("target_group_spacing", nlohmann::json(1000.0)), "io_placer.io_cell.power.target_group_spacing", 0.0, false);
      nlohmann::json auto_resize_json = io_cell_json.value("auto_resize", nlohmann::json::object());
      config.io_cell_auto_resize = auto_resize_json.value("enable", true);
    }

    nlohmann::json& phy_placer_json = config_json["phy_placer"];
    checkKeys(phy_placer_json, {"orientations", "corner_cells", "well_tap", "side_endcap", "edge_endcap", "boundary_tap"}, "phy_placer");
    const auto orientations = phy_placer_json.value("orientations", nlohmann::json::object());
    if (!orientations.is_object()) {
      FPLOG.error(Loc::current(), "phy_placer.orientations must be an object.");
    }
    for (const auto& [role, mappings] : orientations.items()) {
      if (!mappings.is_object()) {
        FPLOG.error(Loc::current(), "Physical-cell orientation mapping for '", role, "' must be an object.");
      }
      for (const auto& [row, orient] : mappings.items()) {
        const auto row_orient = GetPlacementOrientationByName()(row);
        const auto cell_orient = GetPlacementOrientationByName()(orient.get<std::string>());
        if (row_orient == PlacementOrientation::kNone || cell_orient == PlacementOrientation::kNone) {
          FPLOG.error(Loc::current(), "Invalid physical-cell orientation for role '", role, "'.");
        }
        config.phy_orientations[role][row_orient] = cell_orient;
      }
    }
    if (phy_placer_json.contains("corner_cells") && !phy_placer_json["corner_cells"].is_object()) {
      FPLOG.error(Loc::current(), "phy_placer.corner_cells must be an object.");
    }
    config.corner_cell_names = phy_placer_json.value("corner_cells", std::map<std::string, std::string>{});
    nlohmann::json& well_tap_json = phy_placer_json["well_tap"];
    checkKeys(well_tap_json, {"cell_name", "distance_micron"}, "phy_placer.well_tap");
    config.tapcell_name = well_tap_json["cell_name"].get<std::string>();
    config.tap_distance_micron = number(well_tap_json.at("distance_micron"), "phy_placer.well_tap.distance_micron", -std::numeric_limits<double>::max());
    nlohmann::json& side_endcap_json = phy_placer_json["side_endcap"];
    checkKeys(side_endcap_json, {"left_cell_name", "right_cell_name"}, "phy_placer.side_endcap");
    config.left_endcap_name = side_endcap_json["left_cell_name"].get<std::string>();
    config.right_endcap_name = side_endcap_json["right_cell_name"].get<std::string>();
    nlohmann::json& edge_endcap_json = phy_placer_json["edge_endcap"];
    checkKeys(edge_endcap_json, {"top_cell_name_list", "bottom_cell_name_list"}, "phy_placer.edge_endcap");
    for (const nlohmann::json& cell_name_json : optionalArray(edge_endcap_json, "top_cell_name_list", "phy_placer.edge_endcap")) {
      config.top_endcap_name_list.push_back(cell_name_json.get<std::string>());
    }
    for (const nlohmann::json& cell_name_json : optionalArray(edge_endcap_json, "bottom_cell_name_list", "phy_placer.edge_endcap")) {
      config.bottom_endcap_name_list.push_back(cell_name_json.get<std::string>());
    }
    nlohmann::json& boundary_tap_json = phy_placer_json["boundary_tap"];
    checkKeys(boundary_tap_json, {"top_cell_name_list", "bottom_cell_name_list", "rule_micron"}, "phy_placer.boundary_tap");
    for (const nlohmann::json& cell_name_json : optionalArray(boundary_tap_json, "top_cell_name_list", "phy_placer.boundary_tap")) {
      config.top_boundary_tap_name_list.push_back(cell_name_json.get<std::string>());
    }
    for (const nlohmann::json& cell_name_json : optionalArray(boundary_tap_json, "bottom_cell_name_list", "phy_placer.boundary_tap")) {
      config.bottom_boundary_tap_name_list.push_back(cell_name_json.get<std::string>());
    }
    config.boundary_tap_rule_micron = number(boundary_tap_json.at("rule_micron"), "phy_placer.boundary_tap.rule_micron", -std::numeric_limits<double>::max());

    nlohmann::json& pdn_generator_json = config_json["pdn_generator"];
    checkKeys(pdn_generator_json,
              {"global_connect", "rail", "stripe", "connect_layers", "core_power_net", "core_ground_net", "io_core_connect", "required_nets", "connect_pads",
               "require_connected_pins", "access_layers"},
              "pdn_generator");
    config.core_power_net = pdn_generator_json.value("core_power_net", "");
    config.core_ground_net = pdn_generator_json.value("core_ground_net", "");
    config.pg_required_net_list = optionalArray(pdn_generator_json, "required_nets", "pdn_generator").get<std::vector<std::string>>();
    config.pg_connect_pads = pdn_generator_json.value("connect_pads", false);
    config.pg_require_connected_pins = pdn_generator_json.value("require_connected_pins", true);
    config.pg_access_layer_list = optionalArray(pdn_generator_json, "access_layers", "pdn_generator").get<std::vector<std::string>>();
    if (pdn_generator_json.contains("io_core_connect")) {
      const auto& io_core = pdn_generator_json["io_core_connect"];
      checkKeys(io_core, {"enable", "nets", "pin_layers", "min_contacts_per_port", "bridge_min_spacing_micron", "fail_on_unresolved"},
                "pdn_generator.io_core_connect");
      config.pg_io_core_connect.enabled = io_core.value("enable", true);
      config.pg_io_core_connect.nets = optionalArray(io_core, "nets", "pdn_generator.io_core_connect").get<std::vector<std::string>>();
      config.pg_io_core_connect.pin_layers = optionalArray(io_core, "pin_layers", "pdn_generator.io_core_connect").get<std::vector<std::string>>();
      config.pg_io_core_connect.fail_on_unresolved = io_core.value("fail_on_unresolved", false);
      config.pg_io_core_connect.min_contacts_per_port
          = positiveInteger(io_core.value("min_contacts_per_port", nlohmann::json(1)), "pdn_generator.io_core_connect.min_contacts_per_port");
      config.pg_io_core_connect.bridge_min_spacing_micron
          = number(io_core.value("bridge_min_spacing_micron", nlohmann::json(0.0)), "pdn_generator.io_core_connect.bridge_min_spacing_micron", 0.0);
    }
    if (config.pg_io_core_connect.enabled) {
      std::set<std::string> unique_nets(config.pg_io_core_connect.nets.begin(), config.pg_io_core_connect.nets.end());
      if (!config.pg_io_core_connect.nets.empty() && unique_nets.size() != config.pg_io_core_connect.nets.size()) {
        FPLOG.error(Loc::current(), "io_core_connect.nets contains duplicate networks.");
      }
    }
    for (const nlohmann::json& pg_connect_json : optionalArray(pdn_generator_json, "global_connect", "pdn_generator")) {
      checkKeys(pg_connect_json, {"net_name", "instance_pin_name", "is_power", "instance_pattern", "master_pattern"}, "pdn_generator.global_connect[]");
      PGGlobalConnect pg_connect;
      pg_connect.set_net_name(pg_connect_json["net_name"].get<std::string>());
      pg_connect.set_pin_name(pg_connect_json["instance_pin_name"].get<std::string>());
      pg_connect.set_net_type(pg_connect_json["is_power"].get<bool>() ? PGNetType::kPower : PGNetType::kGround);
      pg_connect.set_instance_pattern(pg_connect_json.value("instance_pattern", "*"));
      pg_connect.set_master_pattern(pg_connect_json.value("master_pattern", "*"));
      config.pg_connect_list.push_back(pg_connect);
    }
    for (const nlohmann::json& pg_rail_json : optionalArray(pdn_generator_json, "rail", "pdn_generator")) {
      checkKeys(pg_rail_json, {"routing_layer_name", "width_micron"}, "pdn_generator.rail[]");
      PGRail pg_rail;
      pg_rail.set_layer_name(pg_rail_json["routing_layer_name"].get<std::string>());
      pg_rail.set_width_micron(number(pg_rail_json.at("width_micron"), "pdn_generator.rail[].width_micron", 0.0, false));
      config.pg_rail_list.push_back(pg_rail);
    }
    for (const nlohmann::json& pg_stripe_json : optionalArray(pdn_generator_json, "stripe", "pdn_generator")) {
      checkKeys(pg_stripe_json, {"routing_layer_name", "width_micron", "pitch_micron", "offset_micron"}, "pdn_generator.stripe[]");
      PGStripe pg_stripe;
      pg_stripe.set_layer_name(pg_stripe_json["routing_layer_name"].get<std::string>());
      pg_stripe.set_width_micron(number(pg_stripe_json.at("width_micron"), "pdn_generator.stripe[].width_micron", 0.0, false));
      pg_stripe.set_pitch_micron(number(pg_stripe_json.at("pitch_micron"), "pdn_generator.stripe[].pitch_micron", 0.0, false));
      pg_stripe.set_offset_micron(number(pg_stripe_json.at("offset_micron"), "pdn_generator.stripe[].offset_micron", 0.0));
      config.pg_stripe_list.push_back(pg_stripe);
    }
    for (const nlohmann::json& layer_connect_json : optionalArray(pdn_generator_json, "connect_layers", "pdn_generator")) {
      checkKeys(layer_connect_json, {"bottom_routing_layer_name", "top_routing_layer_name"}, "pdn_generator.connect_layers[]");
      PGLayerPair pg_layer_pair;
      pg_layer_pair.set_first_layer_name(layer_connect_json["bottom_routing_layer_name"].get<std::string>());
      pg_layer_pair.set_second_layer_name(layer_connect_json["top_routing_layer_name"].get<std::string>());
      config.pg_layer_pair_list.push_back(pg_layer_pair);
    }

  } catch (const nlohmann::json::exception& error) {
    FPLOG.error(Loc::current(), "Invalid iFP config '", config_file_path.string(), "'. ", error.what());
  }
  FPDM.getConfig() = std::move(config);
  omp_set_num_threads(FPDM.getConfig().thread_number);
}

std::vector<FPInterface::MacroPlacement> FPInterface::parseMacroPlacements(const std::string& path, int32_t dbu, bool debug_format)
{
  auto* instances = dmInst->get_idb_design()->get_instance_list();
  const auto instance_label = [&](int line) { return FPUTIL.getString(" at line ", line, " in '", path, "'."); };
  std::ifstream input(path);
  if (!input.is_open()) {
    FPLOG.error(Loc::current(), "Failed to open macro placement file '", path, "'.");
  }

  std::set<std::string> names;
  std::vector<MacroPlacement> placements;
  int line_number = 0;
  for (std::string line; std::getline(input, line);) {
    ++line_number;
    const auto first = line.find_first_not_of(" \t\r");
    if (first == std::string::npos || line[first] == '#') {
      continue;
    }
    std::istringstream stream(line);
    std::string command, name, orientation, trailing;
    stream >> command;
    if (command == "setInstancePlacementStatus") {
      std::string status, value, name_option;
      if (!(stream >> status >> value >> name_option >> name) || status != "-status" || value != "fixed" || name_option != "-name" || !names.contains(name)
          || (stream >> trailing && trailing[0] != '#')) {
        FPLOG.error(Loc::current(), "Invalid fixed placement status", instance_label(line_number));
      }
      continue;
    }
    if (command == "placeInstance") {
      stream >> name;
    } else if (debug_format) {
      name = command;
    } else {
      FPLOG.error(Loc::current(), "Expected placeInstance", instance_label(line_number));
    }
    double x_micron, y_micron;
    if (!(stream >> x_micron >> y_micron >> orientation) || (stream >> trailing && trailing[0] != '#')) {
      FPLOG.error(Loc::current(), "Malformed macro placement", instance_label(line_number));
    }

    auto* instance = instances->find_instance(name);
    auto* master = instance != nullptr ? instance->get_cell_master() : nullptr;
    if (master == nullptr || !master->is_block()) {
      FPLOG.error(Loc::current(), "Unknown or non-block macro '", name, "'", instance_label(line_number));
    }
    if (!names.insert(name).second) {
      FPLOG.error(Loc::current(), "Duplicate macro '", name, "'", instance_label(line_number));
    }
  }
  for (nlohmann::json& pg_connect_json : pdn_generator_json["global_connect"]) {
    checkKeys(pg_connect_json, {"net_name", "instance_pin_name", "is_power", "instance_pattern", "master_pattern"},
              "pdn_generator.global_connect[]");
    PGGlobalConnect pg_connect;
    pg_connect.set_net_name(pg_connect_json["net_name"].get<std::string>());
    pg_connect.set_pin_name(pg_connect_json["instance_pin_name"].get<std::string>());
    pg_connect.set_net_type(pg_connect_json["is_power"].get<bool>() ? PGNetType::kPower : PGNetType::kGround);
    pg_connect.set_instance_pattern(pg_connect_json.value("instance_pattern", "*"));
    pg_connect.set_master_pattern(pg_connect_json.value("master_pattern", "*"));
    config.pg_connect_list.push_back(pg_connect);
  }
  for (nlohmann::json& pg_rail_json : pdn_generator_json["rail"]) {
    checkKeys(pg_rail_json, {"routing_layer_name", "width_micron"}, "pdn_generator.rail[]");
    PGRail pg_rail;
    pg_rail.set_layer_name(pg_rail_json["routing_layer_name"].get<std::string>());
    pg_rail.set_width_micron(pg_rail_json["width_micron"].get<double>());
    config.pg_rail_list.push_back(pg_rail);
  }
  for (nlohmann::json& pg_stripe_json : pdn_generator_json["stripe"]) {
    checkKeys(pg_stripe_json, {"routing_layer_name", "width_micron", "pitch_micron", "offset_micron"}, "pdn_generator.stripe[]");
    PGStripe pg_stripe;
    pg_stripe.set_layer_name(pg_stripe_json["routing_layer_name"].get<std::string>());
    pg_stripe.set_width_micron(pg_stripe_json["width_micron"].get<double>());
    pg_stripe.set_pitch_micron(pg_stripe_json["pitch_micron"].get<double>());
    pg_stripe.set_offset_micron(pg_stripe_json["offset_micron"].get<double>());
    config.pg_stripe_list.push_back(pg_stripe);
  }
  for (nlohmann::json& layer_connect_json : pdn_generator_json["connect_layers"]) {
    checkKeys(layer_connect_json, {"bottom_routing_layer_name", "top_routing_layer_name"}, "pdn_generator.connect_layers[]");
    PGLayerPair pg_layer_pair;
    pg_layer_pair.set_first_layer_name(layer_connect_json["bottom_routing_layer_name"].get<std::string>());
    pg_layer_pair.set_second_layer_name(layer_connect_json["top_routing_layer_name"].get<std::string>());
    config.pg_layer_pair_list.push_back(pg_layer_pair);
  }

  omp_set_num_threads(config.thread_number);
}

void FPInterface::wrapDatabase()
{
  FPDM.getDatabase().get_instance_rename_map().clear();
  if (_design_source) {
    const auto& macro_path = FPDM.getConfig().input_macro_path;
    _design_source->wrapDatabase(FPDM.getDatabase(), !macro_path.empty());
    inputMacroPlacement(macro_path);
    return;
  }
  wrapDBInfo();
  wrapMicronDBU();
  wrapManufactureGrid();
  wrapCellArea();
  wrapSiteMap();
  wrapCellMasterMap();
  wrapRoutingLayerList();
  wrapInstanceList();
  inputMacroPlacement(FPDM.getConfig().input_macro_path);
  wrapNetList();
  wrapIOPinList();
}

void FPInterface::wrapDBInfo()
{
  FPDM.getDatabase().set_design_name(dmInst->get_idb_design()->get_design_name());
}

void FPInterface::wrapMicronDBU()
{
  FPDM.getDatabase().set_micron_dbu(dmInst->get_idb_design()->get_units()->get_micron_dbu());
}

void FPInterface::wrapManufactureGrid()
{
  FPDM.getDatabase().set_manufacture_grid(dmInst->get_idb_layout()->get_munufacture_grid());
}

void FPInterface::wrapCellArea()
{
  double cell_area = 0.0;
  int32_t micron_dbu = FPDM.getDatabase().get_micron_dbu();
  for (idb::IdbInstance* idb_instance : dmInst->get_idb_design()->get_instance_list()->get_instance_list()) {
    idb::IdbCellMaster* idb_cell_master = idb_instance->get_cell_master();
    // The die utilization target describes core logic, not the IO ring.  IO
    // pads, fillers and corners are placed around the die edge and would
    // otherwise inflate the area used by die_util, especially across repeated
    // runs where the generated ring cells are already present in the IDB.
    const bool corner_master = idb_cell_master->get_site() != nullptr && idb_cell_master->get_site()->is_corner_site();
    if (idb_cell_master->is_pad() || idb_cell_master->is_pad_filler() || idb_cell_master->is_spacer() || corner_master) {
      continue;
    }
    const auto x = std::round(x_micron * dbu);
    const auto y = std::round(y_micron * dbu);
    const auto width = master->get_width(), height = master->get_height();
    const bool rotated = orient == PlacementOrientation::kW || orient == PlacementOrientation::kE || orient == PlacementOrientation::kFW
                         || orient == PlacementOrientation::kFE;
    const double ur_x = x + (rotated ? height : width);
    const double ur_y = y + (rotated ? width : height);
    if (!fitsCoordinate(x) || !fitsCoordinate(y) || !fitsCoordinate(width) || !fitsCoordinate(height) || !fitsCoordinate(ur_x) || !fitsCoordinate(ur_y)
        || !fitsCoordinate(x + width) || !fitsCoordinate(y + height) || width == 0 || height == 0) {
      FPLOG.error(Loc::current(), "Invalid macro bounds in DBU", instance_label(line_number));
    }
    MacroPlacement place{name, static_cast<int32_t>(x), static_cast<int32_t>(y), static_cast<int32_t>(ur_x), static_cast<int32_t>(ur_y), orient};
    for (const auto& other : placements) {
      if (place.x < other.ur_x && other.x < place.ur_x && place.y < other.ur_y && other.y < place.ur_y) {
        FPLOG.error(Loc::current(), "Macros '", name, "' and '", other.name, "' overlap", instance_label(line_number));
      }
    }
    placements.push_back(std::move(place));
  }
  if (input.bad()) {
    FPLOG.error(Loc::current(), "Error reading macro placement file '", path, "'.");
  }
  if (!debug_format) {
    for (auto* inst : instances->get_instance_list()) {
      if (inst->get_cell_master()->is_block() && !names.contains(inst->get_name())) {
        FPLOG.error(Loc::current(), "Macro '", inst->get_name(), "' is missing from '", path, "'.");
      }
    }
  }
  return placements;
}

void FPInterface::inputMacroPlacement(const std::string& path)
{
  if (path.empty()) {
    return;
  }
  auto& database = FPDM.getDatabase();
  const auto placements = parseMacroPlacements(path, database.get_micron_dbu(), false);
  std::map<std::string, Instance*> instances;
  for (auto& instance : database.get_instance_list()) {
    instances.emplace(instance.get_name(), &instance);
  }
  for (const auto& place : placements) {
    auto& instance = *instances.at(place.name);
    instance.set_coord(place.x, place.y);
    instance.set_orient(place.orient);
    instance.set_placed(true);
    instance.set_fixed(true);
    instance.set_cover(false);
    instance.set_placement_updated(true);
    instance.set_bounding_rect(place.x, place.y, place.ur_x, place.ur_y);
    instance.set_pin_shape_list(getPlacedShapes(instance, instance.get_pin_shape_list()));
  }
  FPLOG.info(Loc::current(), "Loaded ", placements.size(), " fixed macro placement(s) from '", path, "'.");
}

void FPInterface::validateMicronRanges(int32_t dbu)
{
  const auto& cfg = FPDM.getConfig();
  auto check = [&](double value, const char* key) {
    if (!fitsCoordinate(std::round(value * dbu))) {
      FPLOG.error(Loc::current(), key, " is outside the supported DBU range.");
    }
  };
  check(cfg.macro_placement_halo, "macro_placer.macro_placement_halo");
  check(cfg.macro_routing_halo, "macro_placer.macro_routing_halo");
  for (const auto margin : {cfg.die_margin_left_micron, cfg.die_margin_right_micron, cfg.die_margin_top_micron, cfg.die_margin_bottom_micron}) {
    check(margin, "die_builder.margin");
  }
  if (cfg.die_mode == DieMode::kDieSize) {
    check(cfg.die_width_micron, "die_builder.die_size.width_micron");
    check(cfg.die_height_micron, "die_builder.die_size.height_micron");
  }
  if (cfg.io_placer_mode == IOPlacerMode::kIOCell) {
    check(cfg.io_cell_power_spacing_micron, "io_placer.io_cell.power.target_group_spacing");
  }

  std::vector<Net>& net_list = FPDM.getDatabase().get_net_list();
  net_list.clear();
  for (idb::IdbNet* idb_net : dmInst->get_idb_design()->get_net_list()->get_net_list()) {
    Net net;
    net.set_name(idb_net->get_net_name());
    net.set_pin_num(idb_net->get_pin_number());
    net.set_clock(idb_net->is_clock());
    net.set_pdn(idb_net->is_pdn());
    net.set_power(idb_net->is_power());
    net.set_ground(idb_net->is_ground());

    for (idb::IdbPin* idb_pin : idb_net->get_instance_pin_list()->get_pin_list()) {
      NetPin net_pin;
      idb::IdbInstance* idb_instance = idb_pin->get_instance();
      net_pin.set_instance_name(idb_instance->get_name());
      net_pin.set_pin_name(idb_pin->get_pin_name());
      net_pin.set_offset_x(idb_pin->get_term()->get_average_position().get_x());
      net_pin.set_offset_y(idb_pin->get_term()->get_average_position().get_y());
      Instance& instance = *instance_map.at(idb_instance->get_name());
      if (instance.get_macro()) {
        idb::IdbCoordinate<int32_t> origin(instance.get_x(), instance.get_y());
        idb::IdbCoordinate<int32_t> pin_coord(instance.get_x() + net_pin.get_offset_x(), instance.get_y() + net_pin.get_offset_y());
        idb::IdbOrientTransform transform(unwrapPlacementOrientation(instance.get_orient()), &origin, instance.get_width(), instance.get_height());
        transform.transformCoordinate(&pin_coord);
        net_pin.set_coord(pin_coord.get_x(), pin_coord.get_y());
        net_pin.set_placed(instance.get_placed());
      } else {
        net_pin.set_coord(idb_pin->get_average_coordinate()->get_x(), idb_pin->get_average_coordinate()->get_y());
        net_pin.set_placed(idb_instance->has_placed());
      }
      net.get_net_pin_list().push_back(net_pin);
    }
    for (idb::IdbPin* idb_pin : idb_net->get_io_pins()->get_pin_list()) {
      NetPin net_pin;
      net_pin.set_pin_name(idb_pin->get_pin_name());
      net_pin.set_coord(idb_pin->get_average_coordinate()->get_x(), idb_pin->get_average_coordinate()->get_y());
      net_pin.set_placed(idb_pin->get_term()->is_placed());
      net_pin.set_io(true);
      net.get_net_pin_list().push_back(net_pin);
    }
    net_list.push_back(net);
  }
}

void FPInterface::wrapIOPinList()
{
  std::vector<IOPin>& io_pin_list = FPDM.getDatabase().get_io_pin_list();
  io_pin_list.clear();
  for (idb::IdbPin* idb_pin : dmInst->get_idb_design()->get_io_pin_list()->get_pin_list()) {
    idb::IdbTerm* idb_term = idb_pin->get_term();
    IOPin io_pin;
    io_pin.set_name(idb_pin->get_pin_name());
    io_pin.set_orient(wrapPlacementOrientation(idb_pin->get_orient()));
    io_pin.set_coord(idb_pin->get_average_coordinate()->get_x(), idb_pin->get_average_coordinate()->get_y());
    io_pin.set_offset(idb_term->get_average_position().get_x(), idb_term->get_average_position().get_y());
    io_pin.set_port_exist(idb_term->is_port_exist());
    io_pin.set_special_net(idb_pin->is_special_net_pin());
    io_pin.set_placed(idb_term->is_placed());
    io_pin.set_fixed(idb_term->get_placement_status() == idb::IdbPlacementStatus::kFixed);
    idb_pin->set_bounding_box();
    for (idb::IdbLayerShape* idb_layer_shape : idb_pin->get_port_box_list()) {
      for (idb::IdbRect* idb_rect : idb_layer_shape->get_rect_list()) {
        IOPort io_port;
        io_port.set_layer_name(idb_layer_shape->get_layer()->get_name());
        io_port.set_rect(idb_rect->get_low_x(), idb_rect->get_low_y(), idb_rect->get_high_x(), idb_rect->get_high_y());
        io_pin.get_port_list().push_back(io_port);
      }
    }

    // IOCellPlacer resolves full (instance, terminal) bindings from the net.
    // The legacy helper can return a PLL/SRAM on a shared supply net.
    if (FPDM.getConfig().io_placer_mode != IOPlacerMode::kIOCell && idb_pin->get_net() != nullptr) {
      idb::IdbInstance* idb_instance = dmInst->getIoCellByIoPin(idb_pin);
      if (idb_instance != nullptr) {
        io_pin.set_instance_name(idb_instance->get_name());
      }
    }
    io_pin_list.push_back(io_pin);
  }
}

#endif

#if 1  // output

void FPInterface::output()
{
  if (_design_source) {
    _design_source->output(FPDM.getDatabase());
    return;
  }
  outputInstanceNameChanges();
  outputFloorplan();
  outputIOPinList();
  outputIOInstancePlacement();
  outputMacroPlacement();
  outputMacroHalo();
  outputMacroRouteHalo();
  outputNewInstanceList();
  outputPGNetList();
  outputPGSegmentList();
}

void FPInterface::outputInstanceNameChanges()
{
  const auto& rename_map = FPDM.getDatabase().get_instance_rename_map();
  if (rename_map.empty()) {
    return;
  }
  idb::IdbInstanceList* instance_list = dmInst->get_idb_design()->get_instance_list();
  std::vector<std::pair<std::string, std::string>> renames(rename_map.begin(), rename_map.end());
  std::vector<std::string> temporary_names;
  temporary_names.reserve(renames.size());
  for (size_t index = 0; index < renames.size(); ++index) {
    std::string temporary = "__IFP_IO_POWER_RENAME_TMP_" + std::to_string(index);
    while (instance_list->contains(temporary)) {
      temporary += "_";
    }
    temporary_names.push_back(temporary);
    if (!instance_list->rename_instance(renames[index].first, temporary)) {
      FPLOG.error(Loc::current(), "Failed to rename IDB instance '", renames[index].first, "'.");
      return;
    }
  }
  for (size_t index = 0; index < renames.size(); ++index) {
    if (!instance_list->rename_instance(temporary_names[index], renames[index].second)) {
      FPLOG.error(Loc::current(), "Failed to rename IDB instance '", renames[index].first, "' to '", renames[index].second, "'.");
      return;
    }
  }
  FPDM.getDatabase().get_instance_rename_map().clear();
}

void FPInterface::outputFloorplan()
{
  Database& database = FPDM.getDatabase();
  if (database.is_die_updated()) {
    outputDie();
    database.set_die_updated(false);
  }
  if (database.is_core_updated()) {
    outputCore();
    outputRowList();
    database.set_core_updated(false);
  }
  if (database.is_track_updated()) {
    outputTrackList();
    database.set_track_updated(false);
  }
}

void FPInterface::outputDie()
{
  Die& die = FPDM.getDatabase().get_die();
  idb::IdbDie* idb_die = dmInst->get_idb_layout()->get_die();
  idb_die->reset();
  idb_die->add_point(die.get_ll_x(), die.get_ll_y());
  idb_die->add_point(die.get_ur_x(), die.get_ur_y());
}

void FPInterface::outputCore()
{
  Core& core = FPDM.getDatabase().get_core();
  idb::IdbLayout* idb_layout = dmInst->get_idb_layout();
  idb::IdbSites* idb_site_list = idb_layout->get_sites();
  idb::IdbSite* core_site = idb_site_list->find_site(core.get_core_site_name());
  idb::IdbSite* io_site = idb_site_list->find_site(core.get_io_site_name());
  idb::IdbSite* corner_site = idb_site_list->find_site(core.get_corner_site_name());

  idb_site_list->set_core_site(core_site);
  idb_site_list->set_io_site(io_site);
  idb_site_list->set_corener_site(corner_site);

  idb_layout->get_core()->set_bounding_box(core.get_ll_x(), core.get_ll_y(), core.get_ur_x(), core.get_ur_y());
}

void FPInterface::outputRowList()
{
  Database& database = FPDM.getDatabase();
  idb::IdbLayout* idb_layout = dmInst->get_idb_layout();
  idb_layout->get_rows()->reset();
  for (Row& row : database.get_new_row_list()) {
    Site& site = database.get_site_map()[row.get_site_name()];
    int32_t site_width = site.get_width();
    int32_t row_width = std::abs(row.get_width());
    if (site_width <= 0) {
      FPLOG.error(Loc::current(), "The site '", row.get_site_name(), "' has invalid width ", site_width, "!");
    }
    if (row_width % site_width != 0) {
      int32_t aligned_row_width = FPUTIL.alignDown(row_width, site_width);
      FPLOG.warn(Loc::current(), "The row '", row.get_name(), "' width ", row_width, " is aligned down to ", aligned_row_width, " by site '",
                 row.get_site_name(), "' width ", site_width, "!");
      row.set_rect(row.get_ll_x(), row.get_ll_y(), row.get_ll_x() + aligned_row_width, row.get_ur_y());
      row_width = aligned_row_width;
    }
    int32_t site_num = row_width / site_width;
    idb::IdbOrient orient = unwrapPlacementOrientation(row.get_orient());
    dmInst->createRow(row.get_name(), row.get_site_name(), row.get_ll_x(), row.get_y(), orient, site_num, 1, site.get_width(), 0);
  }
}

idb::IdbOrient FPInterface::unwrapPlacementOrientation(PlacementOrientation orient)
{
  switch (orient) {
    case PlacementOrientation::kN:
      return idb::IdbOrient::kN_R0;
    case PlacementOrientation::kW:
      return idb::IdbOrient::kW_R90;
    case PlacementOrientation::kS:
      return idb::IdbOrient::kS_R180;
    case PlacementOrientation::kE:
      return idb::IdbOrient::kE_R270;
    case PlacementOrientation::kFN:
      return idb::IdbOrient::kFN_MY;
    case PlacementOrientation::kFE:
      return idb::IdbOrient::kFE_MY90;
    case PlacementOrientation::kFS:
      return idb::IdbOrient::kFS_MX;
    case PlacementOrientation::kFW:
      return idb::IdbOrient::kFW_MX90;
    default:
      return idb::IdbOrient::kNone;
  }
}

void FPInterface::outputTrackList()
{
  idb::IdbLayout* idb_layout = dmInst->get_idb_layout();
  // new_track_list is a complete reconstructed grid, not an append delta.
  for (auto* layer : idb_layout->get_layers()->get_routing_layers()) {
    static_cast<idb::IdbLayerRouting*>(layer)->get_track_grid_list().clear();
  }
  idb_layout->get_track_grid_list()->reset();
  auto* die = idb_layout->get_die();
  for (Track& track : FPDM.getDatabase().get_new_track_list()) {
    idb::IdbLayerRouting* routing_layer = dynamic_cast<idb::IdbLayerRouting*>(idb_layout->get_layers()->find_layer(track.get_layer_name()));
    const auto append = [&](idb::IdbTrackDirection direction, int32_t lower, int32_t upper, int32_t phase, int32_t pitch) {
      if (pitch <= 0) {
        return;
      }
      const auto grid = boundedTrackGrid(lower, upper, phase, pitch);
      if (grid.count == 0) {
        return;
      }
      auto* stored = idb_layout->get_track_grid_list()->add_track_grid();
      stored->add_layer_list(routing_layer);
      routing_layer->add_track_grid(stored);
      stored->get_track()->set_direction(direction);
      stored->get_track()->set_pitch(pitch);
      stored->get_track()->set_start(grid.start);
      stored->set_track_number(grid.count);
    };
    append(idb::IdbTrackDirection::kDirectionX, die->get_llx(), die->get_urx(), track.get_x_offset(), track.get_x_pitch());
    append(idb::IdbTrackDirection::kDirectionY, die->get_lly(), die->get_ury(), track.get_y_offset(), track.get_y_pitch());
  }
}

void FPInterface::outputPGNetList()
{
  idb::IdbDesign* idb_design = dmInst->get_idb_design();
  for (PGNet& pg_net : FPDM.getDatabase().get_pg_net_list()) {
    idb::IdbNet* shadow_net = idb_design->get_net_list()->find_net(pg_net.get_name());
    bool remove_shadow_net = false;
    if (shadow_net != nullptr) {
      // A NETS entry can be dropped only when it carries no routing and all of
      // its terminals are already owned by the PG net.  Verilog often connects
      // PAD/PLL supply pins as ordinary wires; leaving both NETS and SPECIALNETS
      // would export the same connectivity twice.
      const std::set<std::pair<std::string, std::string>> pg_terminals(pg_net.get_instance_pins().begin(),
                                                                      pg_net.get_instance_pins().end());
      bool covered = shadow_net->get_segment_num() == 0;
      if (covered && shadow_net->get_instance_pin_list() != nullptr) {
        for (idb::IdbPin* pin : shadow_net->get_instance_pin_list()->get_pin_list()) {
          idb::IdbInstance* instance = pin == nullptr ? nullptr : pin->get_instance();
          if (instance == nullptr || !pg_terminals.contains({instance->get_name(), pin->get_pin_name()})) {
            covered = false;
            break;
          }
        }
      }
      if (covered && shadow_net->get_io_pins() != nullptr && !shadow_net->get_io_pins()->get_pin_list().empty()) {
        // Top-level PG PINS are removed by outputIOPinList; any that survived
        // would lose their only connectivity if the NETS entry were dropped.
        covered = false;
      }
      if (!covered) {
        FPLOG.error(Loc::current(), "NETS entry '", pg_net.get_name(),
                    "' duplicates SPECIALNETS and is not empty; refusing to export ambiguous DEF.");
        _run_failed = true;
        continue;
      }
      remove_shadow_net = true;
    }
    idb::IdbConnectType connect_type = idb::IdbConnectType::kNone;
    if (pg_net.get_type() == PGNetType::kPower) {
      connect_type = idb::IdbConnectType::kPower;
    } else if (pg_net.get_type() == PGNetType::kGround) {
      connect_type = idb::IdbConnectType::kGround;
    }
    idb::IdbSpecialNet* idb_special_net = idb_design->createOrFindSpecialNet(pg_net.get_name(), connect_type);
    if (idb_special_net == nullptr) {
      FPLOG.error(Loc::current(), "Cannot create PG net '", pg_net.get_name(), "'.");
    }
    // Only rules proven to apply to every instance may be exported as wildcards.
    idb_special_net->get_pin_string_list().clear();
    for (std::string& instance_pin_name : pg_net.get_instance_pin_name_list()) {
      if (std::find(idb_special_net->get_pin_string_list().begin(), idb_special_net->get_pin_string_list().end(), instance_pin_name)
          == idb_special_net->get_pin_string_list().end()) {
        idb_special_net->add_pin_string(instance_pin_name);
      }
    }
    std::vector<idb::IdbPin*> instance_pins;
    instance_pins.reserve(pg_net.get_instance_pins().size());
    for (const auto& [instance_name, pin_name] : pg_net.get_instance_pins()) {
      idb::IdbInstance* instance = idb_design->get_instance_list()->find_instance(instance_name);
      idb::IdbPin* pin = instance == nullptr ? nullptr : instance->get_pin_by_term(pin_name);
      if (pin == nullptr) {
        FPLOG.error(Loc::current(), "Missing PG terminal '", instance_name, "/", pin_name, "' while exporting '", pg_net.get_name(), "'.");
      }
      if (pin->get_net() != nullptr && pin->get_net()->get_net_name() != pg_net.get_name()) {
        FPLOG.error(Loc::current(), "PG terminal '", instance_name, "/", pin_name, "' already belongs to '", pin->get_net()->get_net_name(), "'.");
      }
      instance_pins.push_back(pin);
    }
    if (!idb_design->connectPinsToSpecialNet(instance_pins, idb_special_net)) {
      FPLOG.error(Loc::current(), "Cannot bind instance pins to PG net '", pg_net.get_name(), "'.");
    }
    if (remove_shadow_net) {
      // Bind SPECIALNETS first so removing the NETS entry cannot erase the only
      // remaining connectivity.  removeNetSafe() clears regular-net refs only.
      if (!idb_design->removeNetSafe(pg_net.get_name())) {
        FPLOG.error(Loc::current(), "Failed to remove shadow NETS entry '", pg_net.get_name(), "'.");
        _run_failed = true;
        continue;
      }
      FPLOG.info(Loc::current(), "Removed shadow NETS entry '", pg_net.get_name(), "'.");
    }
    // Power/ground is exported through SPECIALNETS and IO-cell terminals only;
    // do not recreate top-level PINS for it.
  }
  for (idb::IdbSpecialNet* idb_special_net : idb_design->get_special_net_list()->get_net_list()) {
    if (idb_special_net != nullptr && idb_design->get_net_list()->find_net(idb_special_net->get_net_name()) != nullptr) {
      FPLOG.error(Loc::current(), "SPECIALNETS/NETS name conflict: '", idb_special_net->get_net_name(), "'.");
      _run_failed = true;
    }
  }
}

}  // namespace ifp

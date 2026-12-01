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
#include "PlacementTransform.hpp"
#include "ReplayCapture.hpp"
#include "DieBuilder.hpp"
#include "IOPlacer.hpp"
#include "Logger.hpp"
#include "MacroPlacer.hpp"
#include "Monitor.hpp"
#include "PDNGenerator.hpp"
#include "PhyPlacer.hpp"
#include "ReplayCapture.hpp"
#include "Utility.hpp"

namespace ifp {

namespace {

struct MacroPlacement
{
  Instance* instance = nullptr;
  int32_t x = 0;
  int32_t y = 0;
  PlacementOrientation orient = PlacementOrientation::kNone;
};

void checkKeys(const nlohmann::json& json, std::initializer_list<const char*> allowed, const std::string& path)
{
  if (!json.is_object()) {
    return;
  }
  for (const auto& item : json.items()) {
    bool known = false;
    for (const char* key : allowed) {
      if (item.key() == key) {
        known = true;
        break;
      }
    }
    if (!known) {
      FPLOG.error(Loc::current(), "Unknown config key '", path, ".", item.key(), "'.");
    }
  }
}

}  // namespace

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
  _run_failed = false;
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

  if (_run_failed) {
    FPLOG.warn(Loc::current(), "Skipping floorplan output because the run failed.");
    DieBuilder::destroyInst();
    IOPlacer::destroyInst();
    MacroPlacer::destroyInst();
    PhyPlacer::destroyInst();
    PDNGenerator::destroyInst();
  } else {
    FPDM.output();
  }
  DataManager::destroyInst();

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

  for (const MacroPlacement& placement : placement_list) {
    Instance& instance = *placement.instance;
    instance.set_coord(placement.x, placement.y);
    instance.set_orient(placement.orient);
    instance.set_placed(true);
    instance.set_fixed(true);
    instance.set_cover(false);
    instance.set_placement_updated(true);

    const auto bounds = placeRect(instance, {0, 0, instance.get_width(), instance.get_height()});
    instance.set_bounding_rect(bounds.get_ll_x(), bounds.get_ll_y(), bounds.get_ur_x(), bounds.get_ur_y());
    instance.set_pin_shape_list(getPlacedShapes(instance, instance.get_pin_shape_list()));
  }

  // A native source has already projected the nets. Refresh the coordinates
  // of connected macro terminals using the newly applied placement.
  if (_design_source) {
    for (Net& net : database.get_net_list()) {
      for (NetPin& pin : net.get_net_pin_list()) {
        if (!pin.get_io() && placed_macro_names.contains(pin.get_instance_name())) {
          Instance& instance = *instance_map.at(pin.get_instance_name());
          const auto coord = placePoint(instance, pin.get_offset_x(), pin.get_offset_y());
          pin.set_coord(coord.get_x(), coord.get_y());
          pin.set_placed(true);
        }
      }
    }
  }

  FPLOG.info(Loc::current(), "Loaded ", placement_list.size(), " fixed macro placement(s) from '", macro_place_file_path,
             "' directly into the iFP database.");
}




void FPInterface::setDesignSource(std::shared_ptr<FPDesignSource> source)
{
  _design_source = std::move(source);
}

void FPInterface::input(std::map<std::string, std::any>& config_map)
{
  wrapConfig(config_map);
  wrapDatabase();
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
  if (!_design_source) {
    throw std::logic_error("iFP requires an EccDB design source");
  }
  FPDM.getDatabase().get_instance_rename_map().clear();
  const auto& macro_path = FPDM.getConfig().input_macro_path;
  _design_source->wrapDatabase(FPDM.getDatabase(), !macro_path.empty());
  inputMacroPlacement(macro_path);
}

std::vector<InstancePinShape> FPInterface::getPlacedShapes(const Instance& instance, const std::vector<InstancePinShape>& shapes)
{
  auto placed = shapes;
  for (auto& shape : placed) {
    const auto rect = placeRect(instance, {shape.get_ll_x(), shape.get_ll_y(), shape.get_ur_x(), shape.get_ur_y()});
    shape.set_rect(rect.get_ll_x(), rect.get_ll_y(), rect.get_ur_x(), rect.get_ur_y());
  }
  return placed;
}


void FPInterface::output()
{
  _design_source->output(FPDM.getDatabase());
}

std::vector<InstancePinShape> FPInterface::getPGViaShapes(PGSegment& pg_segment)
{
  return _design_source ? _design_source->pgViaShapes(pg_segment) : std::vector<InstancePinShape>{};
}

void FPInterface::resetPGViaAdjustment()
{
  _adjusted_via_count = 0;
}

void FPInterface::adjustPGLineSegmentListByViaEnclosure()
{
  std::vector<PGSegment>& pg_segment_list = FPDM.getDatabase().get_pg_segment_list();
  size_t via_count = 0;
  for (const PGSegment& pg_segment : pg_segment_list) {
    if (pg_segment.get_type() == PGSegmentType::kVia) {
      ++via_count;
    }
  }
  if (via_count <= _adjusted_via_count) {
    return;
  }

  struct LayerStripeIndex
  {
    std::map<int32_t, std::vector<PGSegment*>> vertical_by_x;
    std::map<int32_t, std::vector<PGSegment*>> horizontal_by_y;
    int32_t max_vertical_half_width = 0;
    int32_t max_horizontal_half_width = 0;
  };
  std::map<std::string, LayerStripeIndex> stripe_index_by_net_layer;
  for (PGSegment& pg_segment : pg_segment_list) {
    if (!pg_segment.is_line() || pg_segment.get_type() == PGSegmentType::kFollowPin) {
      continue;
    }
    const std::string pg_net_layer_key = FPUTIL.getString(pg_segment.get_net_name(), "|", pg_segment.get_layer_name());
    auto& index = stripe_index_by_net_layer[pg_net_layer_key];
    const int32_t half_width = pg_segment.get_width() / 2;
    if (pg_segment.is_vertical()) {
      index.vertical_by_x[pg_segment.get_start_x()].push_back(&pg_segment);
      index.max_vertical_half_width = std::max(index.max_vertical_half_width, half_width);
    } else if (pg_segment.is_horizontal()) {
      index.horizontal_by_y[pg_segment.get_start_y()].push_back(&pg_segment);
      index.max_horizontal_half_width = std::max(index.max_horizontal_half_width, half_width);
    }
  }

  size_t via_ordinal = 0;
  for (PGSegment& pg_segment : pg_segment_list) {
    if (pg_segment.get_type() != PGSegmentType::kVia) {
      continue;
    }
    if (via_ordinal++ < _adjusted_via_count) {
      continue;
    }

    // Match every stripe whose transverse span covers the via enclosure,
    // including off-center vias near macro pin edges.
    for (const auto& shape : getPGViaShapes(pg_segment)) {
      const std::string pg_net_layer_key = FPUTIL.getString(pg_segment.get_net_name(), "|", shape.get_layer_name());
      auto layer_iter = stripe_index_by_net_layer.find(pg_net_layer_key);
      if (layer_iter == stripe_index_by_net_layer.end()) {
        continue;
      }
      auto& index = layer_iter->second;
      if (!index.vertical_by_x.empty()) {
        const int32_t min_center = shape.get_ur_x() - index.max_vertical_half_width;
        const int32_t max_center = shape.get_ll_x() + index.max_vertical_half_width;
        for (auto it = index.vertical_by_x.lower_bound(min_center); it != index.vertical_by_x.end() && it->first <= max_center; ++it) {
          adjustLineSegmentByViaEnclosure(it->second, shape.get_ll_x(), shape.get_ll_y(), shape.get_ur_x(), shape.get_ur_y());
        }
      }
      if (!index.horizontal_by_y.empty()) {
        const int32_t min_center = shape.get_ur_y() - index.max_horizontal_half_width;
        const int32_t max_center = shape.get_ll_y() + index.max_horizontal_half_width;
        for (auto it = index.horizontal_by_y.lower_bound(min_center); it != index.horizontal_by_y.end() && it->first <= max_center; ++it) {
          adjustLineSegmentByViaEnclosure(it->second, shape.get_ll_x(), shape.get_ll_y(), shape.get_ur_x(), shape.get_ur_y());
        }
      }
    }
  }
  _adjusted_via_count = via_count;
}

std::pair<int32_t, int32_t> FPInterface::getPGViaMinSize(const std::string& bottom, const std::string& top)
{
  return _design_source ? _design_source->pgViaMinSize(bottom, top) : std::pair<int32_t, int32_t>{};
}

int32_t FPInterface::getPGViaMinSpan(const std::string& bottom_layer_name, const std::string& top_layer_name)
{
  const auto [width, height] = getPGViaMinSize(bottom_layer_name, top_layer_name);
  return std::max(width, height);
}

bool FPInterface::adjustLineSegmentByViaEnclosure(std::vector<PGSegment*>& line_segment_list, int32_t enclosure_ll_x, int32_t enclosure_ll_y,
                                                  int32_t enclosure_ur_x, int32_t enclosure_ur_y)
{
  bool covered = false;
  for (PGSegment* line_segment : line_segment_list) {
    if (line_segment->is_vertical()) {
      if (enclosure_ll_x < line_segment->get_ll_x() || line_segment->get_ur_x() < enclosure_ur_x || line_segment->get_ur_y() < enclosure_ll_y
          || enclosure_ur_y < line_segment->get_ll_y()) {
        continue;
      }
      if (line_segment->get_start_y() <= line_segment->get_end_y()) {
        if (enclosure_ll_y < line_segment->get_ll_y()) {
          line_segment->set_start_y(enclosure_ll_y);
        }
        if (line_segment->get_ur_y() < enclosure_ur_y) {
          line_segment->set_end_y(enclosure_ur_y);
        }
      } else {
        if (enclosure_ll_y < line_segment->get_ll_y()) {
          line_segment->set_end_y(enclosure_ll_y);
        }
        if (line_segment->get_ur_y() < enclosure_ur_y) {
          line_segment->set_start_y(enclosure_ur_y);
        }
      }
      covered = (enclosure_ll_y >= line_segment->get_ll_y() && line_segment->get_ur_y() >= enclosure_ur_y) || covered;
    } else if (line_segment->is_horizontal()) {
      if (enclosure_ll_y < line_segment->get_ll_y() || line_segment->get_ur_y() < enclosure_ur_y || line_segment->get_ur_x() < enclosure_ll_x
          || enclosure_ur_x < line_segment->get_ll_x()) {
        continue;
      }
      if (line_segment->get_start_x() <= line_segment->get_end_x()) {
        if (enclosure_ll_x < line_segment->get_ll_x()) {
          line_segment->set_start_x(enclosure_ll_x);
        }
        if (line_segment->get_ur_x() < enclosure_ur_x) {
          line_segment->set_end_x(enclosure_ur_x);
        }
      } else {
        if (enclosure_ll_x < line_segment->get_ll_x()) {
          line_segment->set_end_x(enclosure_ll_x);
        }
        if (line_segment->get_ur_x() < enclosure_ur_x) {
          line_segment->set_start_x(enclosure_ur_x);
        }
      }
      covered = (enclosure_ll_x >= line_segment->get_ll_x() && line_segment->get_ur_x() >= enclosure_ur_x) || covered;
    }
  }
  return covered;
}



}  // namespace ifp

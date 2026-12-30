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

#include <algorithm>
#include <fstream>
#include <cmath>
#include <set>
#include <sstream>
#include <stdexcept>

#include "CellMaster.hpp"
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
  ReplayCaptureGuard replay_capture;
  beginReplayCapture();
  if (_design_source) _design_source->clearCaches();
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
  FPLOG.printLogFilePath();
  //////////////////////////////////////////////////////
  //////////////////////////////////////////////////////
  //////////////////////////////////////////////////////
  Monitor monitor;
  FPLOG.info(Loc::current(), "Starting...");

  DataManager::initInst();
  FPDM.input(config_map);

  FPLOG.info(Loc::current(), "Completed", monitor.getStatsInfo());
  replay_capture.release();
}

void FPInterface::runFP()
{
  ReplayCaptureGuard replay_capture;
  _run_failed = true;
  Monitor monitor;
  FPLOG.info(Loc::current(), "Starting...");

  DieBuilder::initInst();
  FPDB.build();
  DieBuilder::destroyInst();

  IOPlacer::initInst();
  if (FPDM.getConfig().io_placer_mode == IOPlacerMode::kIOCell && !FPIP.planDieForIO()) {
    FPLOG.error(Loc::current(), "IO cell capacity check failed; stopping floorplan.");
    _run_failed = true;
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

  _run_failed = false;
  FPLOG.info(Loc::current(), "Completed", monitor.getStatsInfo());
  replay_capture.release();
}

void FPInterface::runMacroPlacement()
{
  _run_failed = true;
  MacroPlacer::initInst();
  FPMP.placeMacros();
  MacroPlacer::destroyInst();
  _run_failed = false;
}

void FPInterface::runSimpleFP()
{
  ReplayCaptureGuard replay_capture;
  Monitor monitor;
  FPLOG.info(Loc::current(), "Starting...");

  DieBuilder::initInst();
  FPDB.build();
  DieBuilder::destroyInst();

  IOPlacer::initInst();
  if (FPDM.getConfig().io_placer_mode == IOPlacerMode::kIOCell && !FPIP.planDieForIO()) {
    FPLOG.error(Loc::current(), "IO cell capacity check failed; stopping simple floorplan.");
    _run_failed = true;
    IOPlacer::destroyInst();
    return;
  }
  FPIP.placeAuto();
  captureReplay("io_placement", "init floorplan");
  IOPlacer::destroyInst();

  FPLOG.info(Loc::current(), "Completed", monitor.getStatsInfo());
  replay_capture.release();
}

void FPInterface::destroyFP()
{
  ReplayCaptureGuard replay_capture;
  Monitor monitor;
  FPLOG.info(Loc::current(), "Starting...");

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

  FPLOG.info(Loc::current(), "Completed", monitor.getStatsInfo());
  FPLOG.printLogFilePath();
  // clang-format off
  FPLOG.info(Loc::current(), ">>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>");
  FPLOG.info(Loc::current(), "______________________     _____________________   _____________________  __ ");
  FPLOG.info(Loc::current(), "___(_)__  ____/__  __ \\    ___  ____/___  _/__  | / /___  _/_  ___/__  / / /");
  FPLOG.info(Loc::current(), "__  /__  /_   __  /_/ /    __  /_    __  / __   |/ / __  / _____ \\__  /_/ / ");
  FPLOG.info(Loc::current(), "_  / _  __/   _  ____/     _  __/   __/ /  _  /|  / __/ /  ____/ /_  __  /   ");
  FPLOG.info(Loc::current(), "/_/  /_/      /_/          /_/      /___/  /_/ |_/  /___/  /____/ /_/ /_/    ");
  FPLOG.info(Loc::current(), ">>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>");
  // clang-format on
  Logger::destroyInst();
}

void FPInterface::abortFP()
{
  DataManager::destroyInst();
  Logger::destroyInst();
}



void FPInterface::inputMacroPlacement(const std::string& macro_place_file_path)
{
  if (macro_place_file_path.empty()) {
    return;
  }

  Database& database = FPDM.getDatabase();
  std::map<std::string, Instance*> instance_map;
  int32_t macro_num = 0;
  for (Instance& instance : database.get_instance_list()) {
    instance_map[instance.get_name()] = &instance;
    macro_num += instance.get_macro() ? 1 : 0;
  }
  int32_t micron_dbu = database.get_micron_dbu();
  if (micron_dbu <= 0) {
    FPLOG.error(Loc::current(), "Cannot load macro placement with an invalid micron DBU value: ", micron_dbu, ".");
  }

  std::ifstream macro_place_file(macro_place_file_path);
  if (!macro_place_file.is_open()) {
    FPLOG.error(Loc::current(), "Failed to open macro placement file '", macro_place_file_path, "'!");
  }

  std::set<std::string> placed_macro_names;
  std::vector<MacroPlacement> placement_list;
  int32_t line_num = 0;
  std::string line;
  while (std::getline(macro_place_file, line)) {
    ++line_num;
    size_t first_character = line.find_first_not_of(" \t\r");
    if (first_character == std::string::npos || line[first_character] == '#') {
      continue;
    }

    std::istringstream line_stream(line);
    std::string command;
    line_stream >> command;
    if (command == "setInstancePlacementStatus") {
      std::string status, status_value, name_option, status_name, trailing_token;
      if (!(line_stream >> status >> status_value >> name_option >> status_name)
          || status != "-status" || status_value != "fixed" || name_option != "-name"
          || (line_stream >> trailing_token && trailing_token[0] != '#')) {
        FPLOG.error(Loc::current(), "Malformed placement status at line ", line_num, " in '", macro_place_file_path, "'.");
      }
      if (!placed_macro_names.contains(status_name)) {
        FPLOG.error(Loc::current(), "Placement status refers to macro before placeInstance at line ", line_num, " in '",
                    macro_place_file_path, "'.");
      }
      continue;
    }
    if (command != "placeInstance") {
      FPLOG.error(Loc::current(), "Unsupported command '", command, "' at line ", line_num, " in '", macro_place_file_path, "'.");
    }
    std::string instance_name;
    std::string orient_name;
    std::string trailing_token;
    double x_micron = 0.0;
    double y_micron = 0.0;
    if (!(line_stream >> instance_name >> x_micron >> y_micron >> orient_name)
        || (line_stream >> trailing_token && trailing_token[0] != '#')) {
      FPLOG.error(Loc::current(), "Malformed macro placement at line ", line_num, " in '", macro_place_file_path,
                  "'. Expected: instance_name x_micron y_micron orientation.");
    }
    if (!std::isfinite(x_micron) || !std::isfinite(y_micron)) {
      FPLOG.error(Loc::current(), "Non-finite macro coordinate at line ", line_num, " in '", macro_place_file_path, "'!");
    }

    auto instance_iter = instance_map.find(instance_name);
    if (instance_iter == instance_map.end()) {
      FPLOG.error(Loc::current(), "Unknown macro '", instance_name, "' at line ", line_num, " in '", macro_place_file_path, "'!");
    }
    Instance& instance = *instance_iter->second;
    if (!instance.get_macro()) {
      FPLOG.error(Loc::current(), "Instance '", instance_name, "' at line ", line_num, " in '", macro_place_file_path,
                  "' is not a block macro!");
    }
    if (!placed_macro_names.insert(instance_name).second) {
      FPLOG.error(Loc::current(), "Duplicate macro '", instance_name, "' at line ", line_num, " in '", macro_place_file_path, "'!");
    }

    static const std::map<std::string, std::string> orient_map = {
        {"R0", "N"}, {"R90", "W"}, {"R180", "S"}, {"R270", "E"},
        {"MX", "FS"}, {"MY", "FN"}, {"MX90", "FW"}, {"MY90", "FE"}};
    auto orient_iter = orient_map.find(orient_name);
    if (orient_iter == orient_map.end()) {
      FPLOG.error(Loc::current(), "Unsupported macro orientation '", orient_name, "' at line ", line_num, " in '", macro_place_file_path,
                  "'!");
    }
    PlacementOrientation orient = GetPlacementOrientationByName()(orient_iter->second);
    if (orient == PlacementOrientation::kNone) {
      FPLOG.error(Loc::current(), "Unsupported macro orientation '", orient_name, "' at line ", line_num, " in '", macro_place_file_path,
                  "'!");
    }

    double x_dbu = std::round(x_micron * micron_dbu);
    double y_dbu = std::round(y_micron * micron_dbu);
    constexpr double kMinCoordinate = static_cast<double>(std::numeric_limits<int32_t>::min());
    constexpr double kMaxCoordinate = static_cast<double>(std::numeric_limits<int32_t>::max());
    double max_dimension = static_cast<double>(std::max(instance.get_width(), instance.get_height()));
    if (x_dbu < kMinCoordinate || x_dbu > kMaxCoordinate || y_dbu < kMinCoordinate || y_dbu > kMaxCoordinate
        || x_dbu + max_dimension > kMaxCoordinate || y_dbu + max_dimension > kMaxCoordinate) {
      FPLOG.error(Loc::current(), "Macro coordinate is outside the supported DBU range at line ", line_num, " in '", macro_place_file_path,
                  "'!");
    }

    placement_list.push_back({&instance, static_cast<int32_t>(x_dbu), static_cast<int32_t>(y_dbu), orient});
  }

  if (static_cast<int32_t>(placement_list.size()) != macro_num) {
    std::string missing_macro_names;
    for (const auto& [instance_name, instance] : instance_map) {
      if (!instance->get_macro() || placed_macro_names.contains(instance_name)) {
        continue;
      }
      missing_macro_names += (missing_macro_names.empty() ? "" : ", ") + instance_name;
    }
    FPLOG.error(Loc::current(), "Macro placement file '", macro_place_file_path, "' contains ", placement_list.size(),
                " unique macro(s), but the design has ", macro_num, ". Missing: ", missing_macro_names, ".");
  }

  for (const MacroPlacement& placement : placement_list) {
    Instance& instance = *placement.instance;
    instance.set_has_imported_placement_halo(false);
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

void FPInterface::wrapConfig(std::map<std::string, std::any>& config_map)
{
  Config& config = FPDM.getConfig();
  config.temp_directory_path = "./fp_temp_directory";
  config.thread_number = 128;
  config.macro_placement_halo = -1.0;
  config.macro_routing_halo = -1.0;
  config.input_macro_path.clear();
  config.die_mode = DieMode::kNone;
  config.die_site_name = "";
  config.die_aspect_ratio = -1.0;
  config.die_utilization = -1.0;
  config.die_width_micron = -1.0;
  config.die_height_micron = -1.0;
  config.die_margin_left_micron = -1.0;
  config.die_margin_right_micron = -1.0;
  config.die_margin_top_micron = -1.0;
  config.die_margin_bottom_micron = -1.0;
  config.io_placer_mode = IOPlacerMode::kIOPin;
  config.io_pin_placement_mode = PlacementMode::kAuto;
  config.io_pin_layer_name_list.clear();
  config.input_io_pin_path.clear();
  config.pg_connect_list.clear();
  config.core_power_net.clear();
  config.core_ground_net.clear();
  config.pg_io_core_connect = {};
  config.pg_required_net_list.clear();
  config.pg_connect_pads = false;
  config.pg_require_connected_pins = true;
  config.pg_access_layer_list.clear();
  config.pg_rail_list.clear();
  config.pg_stripe_list.clear();
  config.pg_layer_pair_list.clear();
  config.tapcell_name = "";
  config.tap_distance_micron = -1.0;
  config.left_endcap_name = "";
  config.right_endcap_name = "";
  config.top_endcap_name_list.clear();
  config.bottom_endcap_name_list.clear();
  config.top_boundary_tap_name_list.clear();
  config.bottom_boundary_tap_name_list.clear();
  config.boundary_tap_rule_micron = -1.0;
  config.phy_orientations.clear();
  config.corner_cell_names.clear();

  std::filesystem::path config_file_path = std::filesystem::absolute(FPUTIL.getConfigValue<std::string>(config_map, "-config", ""));
  std::ifstream config_file_stream(config_file_path);
  if (!config_file_stream.is_open()) {
    FPLOG.error(Loc::current(), "Failed to open config file '", config_file_path.string(), "'!");
  }

  nlohmann::json config_json;
  config_file_stream >> config_json;
  std::filesystem::path config_directory_path = config_file_path.parent_path();

  nlohmann::json& ifp_json = config_json["ifp"];
  checkKeys(ifp_json, {"temp_directory_path", "thread_number"}, "ifp");
  config.temp_directory_path = FPUTIL.getAbsolutePath(config_directory_path, ifp_json["temp_directory_path"].get<std::string>());
  if (config_map.contains("-thread_number")) {
    config.thread_number = std::max(FPUTIL.getConfigValue<int32_t>(config_map, "-thread_number", config.thread_number), 1);
  } else {
    config.thread_number = std::max(ifp_json["thread_number"].get<int32_t>(), 1);
  }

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
      = macro_placer_json.contains("spacing_micron") ? macro_placer_json.at("spacing_micron").get<double>() : -1.0;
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
  config.macro_placement_halo = macro_placer_json["macro_placement_halo"].get<double>();
  config.macro_routing_halo = macro_placer_json["macro_routing_halo"].get<double>();
  if (config.macro_placement_halo < 0.0) {
    FPLOG.error(Loc::current(), "The macro placement halo must not be negative!");
  }

  nlohmann::json& die_builder_json = config_json["die_builder"];
  checkKeys(die_builder_json, {"mode", "site_name", "margin", "die_util", "die_size"}, "die_builder");
  config.die_mode = GetDieModeByName()(die_builder_json["mode"].get<std::string>());
  config.die_site_name = die_builder_json["site_name"].get<std::string>();
  nlohmann::json& die_margin_json = die_builder_json["margin"];
  checkKeys(die_margin_json, {"left_micron", "right_micron", "top_micron", "bottom_micron"}, "die_builder.margin");
  config.die_margin_left_micron = die_margin_json["left_micron"].get<double>();
  config.die_margin_right_micron = die_margin_json["right_micron"].get<double>();
  config.die_margin_top_micron = die_margin_json["top_micron"].get<double>();
  config.die_margin_bottom_micron = die_margin_json["bottom_micron"].get<double>();
  if (config.die_mode == DieMode::kDieUtil) {
    nlohmann::json& die_util_json = die_builder_json["die_util"];
    checkKeys(die_util_json, {"aspect_ratio", "utilization"}, "die_builder.die_util");
    config.die_aspect_ratio = die_util_json["aspect_ratio"].get<double>();
    config.die_utilization = die_util_json["utilization"].get<double>();
  } else if (config.die_mode == DieMode::kDieSize) {
    nlohmann::json& die_size_json = die_builder_json["die_size"];
    checkKeys(die_size_json, {"width_micron", "height_micron"}, "die_builder.die_size");
    config.die_width_micron = die_size_json["width_micron"].get<double>();
    config.die_height_micron = die_size_json["height_micron"].get<double>();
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
  nlohmann::json io_pin_json = io_placer_json.contains("io_pin")
                                   ? io_placer_json["io_pin"]
                                   : (legacy_io_pin_schema ? io_placer_json : nlohmann::json::object());
  config.io_pin_placement_mode = GetPlacementModeByName()(io_pin_json.value("mode", "auto"));
  std::string io_pin_file_path = io_pin_json.value("file_path", "");
  config.input_io_pin_path = io_pin_file_path.empty() ? "" : FPUTIL.getAbsolutePath(config_directory_path, io_pin_file_path);
  if (io_pin_json.contains("io_layer_list")) {
    for (const nlohmann::json& layer_name_json : io_pin_json["io_layer_list"]) {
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
    config.io_cell_power_spacing_micron = power_json.value("target_group_spacing", 1000.0);
    nlohmann::json auto_resize_json = io_cell_json.value("auto_resize", nlohmann::json::object());
    config.io_cell_auto_resize = auto_resize_json.value("enable", true);
  }

  nlohmann::json& phy_placer_json = config_json["phy_placer"];
  checkKeys(phy_placer_json, {"orientations", "corner_cells", "well_tap", "side_endcap", "edge_endcap", "boundary_tap"}, "phy_placer");
  const auto orientations = phy_placer_json.value("orientations", nlohmann::json::object());
  for (const auto& [role, mappings] : orientations.items()) {
    for (const auto& [row, orient] : mappings.items()) {
      const auto row_orient = GetPlacementOrientationByName()(row);
      const auto cell_orient = GetPlacementOrientationByName()(orient.get<std::string>());
      if (row_orient == PlacementOrientation::kNone || cell_orient == PlacementOrientation::kNone) {
        FPLOG.error(Loc::current(), "Invalid physical-cell orientation for role '", role, "'.");
      }
      config.phy_orientations[role][row_orient] = cell_orient;
    }
  }
  config.corner_cell_names = phy_placer_json.value("corner_cells", std::map<std::string, std::string>{});
  nlohmann::json& well_tap_json = phy_placer_json["well_tap"];
  checkKeys(well_tap_json, {"cell_name", "distance_micron"}, "phy_placer.well_tap");
  config.tapcell_name = well_tap_json["cell_name"].get<std::string>();
  config.tap_distance_micron = well_tap_json["distance_micron"].get<double>();
  nlohmann::json& side_endcap_json = phy_placer_json["side_endcap"];
  checkKeys(side_endcap_json, {"left_cell_name", "right_cell_name"}, "phy_placer.side_endcap");
  config.left_endcap_name = side_endcap_json["left_cell_name"].get<std::string>();
  config.right_endcap_name = side_endcap_json["right_cell_name"].get<std::string>();
  nlohmann::json& edge_endcap_json = phy_placer_json["edge_endcap"];
  checkKeys(edge_endcap_json, {"top_cell_name_list", "bottom_cell_name_list"}, "phy_placer.edge_endcap");
  for (nlohmann::json& cell_name_json : edge_endcap_json["top_cell_name_list"]) {
    config.top_endcap_name_list.push_back(cell_name_json.get<std::string>());
  }
  for (nlohmann::json& cell_name_json : edge_endcap_json["bottom_cell_name_list"]) {
    config.bottom_endcap_name_list.push_back(cell_name_json.get<std::string>());
  }
  nlohmann::json& boundary_tap_json = phy_placer_json["boundary_tap"];
  checkKeys(boundary_tap_json, {"top_cell_name_list", "bottom_cell_name_list", "rule_micron"}, "phy_placer.boundary_tap");
  for (nlohmann::json& cell_name_json : boundary_tap_json["top_cell_name_list"]) {
    config.top_boundary_tap_name_list.push_back(cell_name_json.get<std::string>());
  }
  for (nlohmann::json& cell_name_json : boundary_tap_json["bottom_cell_name_list"]) {
    config.bottom_boundary_tap_name_list.push_back(cell_name_json.get<std::string>());
  }
  config.boundary_tap_rule_micron = boundary_tap_json["rule_micron"].get<double>();

  nlohmann::json& pdn_generator_json = config_json["pdn_generator"];
  checkKeys(pdn_generator_json,
            {"global_connect", "rail", "stripe", "connect_layers", "core_power_net", "core_ground_net", "io_core_connect",
             "required_nets", "connect_pads", "require_connected_pins", "access_layers"},
            "pdn_generator");
  config.core_power_net = pdn_generator_json.value("core_power_net", "");
  config.core_ground_net = pdn_generator_json.value("core_ground_net", "");
  config.pg_required_net_list = pdn_generator_json.value("required_nets", std::vector<std::string>{});
  config.pg_connect_pads = pdn_generator_json.value("connect_pads", false);
  config.pg_require_connected_pins = pdn_generator_json.value("require_connected_pins", true);
  config.pg_access_layer_list = pdn_generator_json.value("access_layers", std::vector<std::string>{});
  if (pdn_generator_json.contains("io_core_connect")) {
    const auto& io_core = pdn_generator_json["io_core_connect"];
    checkKeys(io_core, {"enable", "nets", "pin_layers", "min_contacts_per_port", "bridge_min_spacing_micron", "fail_on_unresolved"},
              "pdn_generator.io_core_connect");
    config.pg_io_core_connect.enabled = io_core.value("enable", true);
    config.pg_io_core_connect.nets = io_core.value("nets", std::vector<std::string>{});
    config.pg_io_core_connect.pin_layers = io_core.value("pin_layers", std::vector<std::string>{});
    config.pg_io_core_connect.fail_on_unresolved = io_core.value("fail_on_unresolved", false);
    config.pg_io_core_connect.min_contacts_per_port = io_core.value("min_contacts_per_port", 1);
    config.pg_io_core_connect.bridge_min_spacing_micron = io_core.value("bridge_min_spacing_micron", 0.0);
  }
  if (config.pg_io_core_connect.enabled) {
    if (config.pg_io_core_connect.min_contacts_per_port < 1) {
      FPLOG.error(Loc::current(), "io_core_connect.min_contacts_per_port must be at least 1.");
    }
    if (!std::isfinite(config.pg_io_core_connect.bridge_min_spacing_micron)
        || config.pg_io_core_connect.bridge_min_spacing_micron < 0.0) {
      FPLOG.error(Loc::current(), "io_core_connect.bridge_min_spacing_micron must be finite and non-negative.");
    }
    std::set<std::string> unique_nets(config.pg_io_core_connect.nets.begin(), config.pg_io_core_connect.nets.end());
    if (!config.pg_io_core_connect.nets.empty() && unique_nets.size() != config.pg_io_core_connect.nets.size()) {
      FPLOG.error(Loc::current(), "io_core_connect.nets contains duplicate networks.");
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
  _design_source->clearCaches();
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

std::vector<InstancePinShape> FPInterface::getPlacedPinCutShapes(const Instance& instance, const CellMaster& master)
{
  auto placed = getPlacedShapes(instance, master.get_pin_cut_shapes());
  placed.reserve(placed.size() + master.get_pin_via_cuts().size());
  for (const auto& via : master.get_pin_via_cuts()) {
    const auto center = placePoint(instance, via.center_x, via.center_y);
    const auto& cut = via.relative_cut;
    placed.emplace_back(cut).set_rect(center.get_x() + cut.get_ll_x(), center.get_y() + cut.get_ll_y(), center.get_x() + cut.get_ur_x(),
                                      center.get_y() + cut.get_ur_y());
  }
  return placed;
}

std::vector<PGDesignCutObstacle> FPInterface::getDesignCutObstacles(const std::set<std::string>& replaced_special_nets)
{
  return _design_source ? _design_source->designCutObstacles(replaced_special_nets) : std::vector<PGDesignCutObstacle>{};
}

PGCutSpacingRule FPInterface::getCutLayerSpacingRule(const std::string& name)
{
  return _design_source ? _design_source->cutLayerSpacingRule(name) : PGCutSpacingRule{};
}

int32_t FPInterface::getCutLayerSpacing(const std::string& cut_layer_name, bool same_net)
{
  const auto rule = getCutLayerSpacingRule(cut_layer_name);
  return same_net ? rule.same_net : rule.diff_net;
}

std::vector<std::string> FPInterface::getPGViaCutLayerNames(const std::string& bottom, const std::string& top)
{
  return _design_source ? _design_source->pgViaCutLayerNames(bottom, top) : std::vector<std::string>{};
}

std::vector<InstancePinShape> FPInterface::getPGViaCutShapes(PGSegment& segment)
{
  return _design_source ? _design_source->pgViaCutShapes(segment) : std::vector<InstancePinShape>{};
}

size_t FPInterface::getPGViaCutCount(PGSegment& pg_segment)
{
  return _design_source ? _design_source->pgViaCutCount(pg_segment) : 0;
}

void FPInterface::output()
{
  _design_source->output(FPDM.getDatabase());
}

int32_t FPInterface::getRoutingLayerSpacing(const std::string& layer_name, int32_t width, int32_t parallel_length)
{
  auto& database = FPDM.getDatabase();
  const auto& indices = database.get_routing_layer_name_to_idx_map();
  const auto layer = indices.find(layer_name);
  const int32_t base = layer == indices.end() ? 0 : std::max(0, database.get_routing_layer_list()[layer->second].get_spacing());
  return _design_source ? std::max(base, _design_source->routingLayerSpacing(layer_name, std::max(0, width), std::max(0, parallel_length))) : base;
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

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
  _run_failed = true;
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
  _run_failed = false;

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

  if (FPDM.getConfig().io_placer_mode == IOPlacerMode::kIOCell) {
    IOPlacer::initInst();
    if (!FPIP.planDieForIO()) {
      FPLOG.errorWithCode(Logger::kInfeasible, Loc::current(), "IO cell capacity check failed; stopping floorplan.");
      IOPlacer::destroyInst();
      return;
    }
    FPIP.place();
    captureReplay("io_placement", "place io pins");
    IOPlacer::destroyInst();

    MacroPlacer::initInst();
    FPMP.place();
    MacroPlacer::destroyInst();
  } else {
    // Place macros and generate macro routing blockages before auto IO pin
    // placement so IOPlacer can avoid trapping pins behind edge-adjacent macros.
    MacroPlacer::initInst();
    FPMP.place();
    MacroPlacer::destroyInst();

    IOPlacer::initInst();
    FPIP.place();
    captureReplay("io_placement", "place io pins");
    IOPlacer::destroyInst();
  }

  PhyPlacer::initInst();
  FPPP.place();
  PhyPlacer::destroyInst();

  PDNGenerator::initInst();
  FPPG.generate();
  captureReplay("pdn_complete", "PDN");
  PDNGenerator::destroyInst();

  FPLOG.info(Loc::current(), "Completed", monitor.getStatsInfo());
  _run_failed = false;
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
  _run_failed = true;
  ReplayCaptureGuard replay_capture;
  Monitor monitor;
  FPLOG.info(Loc::current(), "Starting...");

  DieBuilder::initInst();
  FPDB.build();
  DieBuilder::destroyInst();

  IOPlacer::initInst();
  if (FPDM.getConfig().io_placer_mode == IOPlacerMode::kIOCell && !FPIP.planDieForIO()) {
    FPLOG.errorWithCode(Logger::kInfeasible, Loc::current(), "IO cell capacity check failed; stopping simple floorplan.");
    _run_failed = true;
    IOPlacer::destroyInst();
    return;
  }
  FPIP.placeAuto();
  _run_failed = false;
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
    try {
      FPDM.output();
    } catch (...) {
      abortFP();
      throw;
    }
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
  DieBuilder::destroyInst();
  IOPlacer::destroyInst();
  MacroPlacer::destroyInst();
  PhyPlacer::destroyInst();
  PDNGenerator::destroyInst();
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
    FPLOG.errorWithCode("artifact.missing", Loc::current(), "Failed to open macro placement file '", macro_place_file_path, "'!");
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
  validateMicronRanges(FPDM.getDatabase().get_micron_dbu());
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
  const double result = value.get<double>();
  if (!std::isfinite(result) || result < minimum || (!inclusive && result == minimum) || result > maximum) {
    FPLOG.error(Loc::current(), path, " is outside the supported numeric range.");
  }
  return result;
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

void checkKeys(const nlohmann::json& json, std::initializer_list<const char*> allowed, const std::string& path)
{
  if (!json.is_object()) {
    FPLOG.error(Loc::current(), path, " must be an object.");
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

void FPInterface::wrapConfig(std::map<std::string, std::any>& config_map)
{
  Config config{};
  config.die_aspect_ratio = -1.0;
  config.die_utilization = -1.0;
  config.die_width_micron = -1.0;
  config.die_height_micron = -1.0;

  const auto config_path = FPUTIL.getConfigValue<std::string>(config_map, "-config", "");
  if (config_path.empty()) {
    FPLOG.errorWithCode("artifact.missing", Loc::current(), "The iFP config file path is empty.");
  }
  const auto config_file_path = std::filesystem::absolute(config_path);
  std::ifstream config_file_stream(config_file_path);
  if (!config_file_stream.is_open()) {
    FPLOG.errorWithCode("artifact.missing", Loc::current(), "Failed to open config file '", config_file_path.string(), "'!");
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
    config.thread_number = config_map.contains("-thread_number")
                               ? std::max(FPUTIL.getConfigValue<int32_t>(config_map, "-thread_number", 1), 1)
                               : positiveInteger(ifp_json.at("thread_number"), "ifp.thread_number");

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
      checkKeys(io_cell_json, {"mode", "file_path", "definition_file_path", "definition", "power", "vss_filler", "auto_resize", "bond_pad"},
                "io_placer.io_cell");
      if (io_cell_json.contains("definition") && !io_cell_json["definition"].is_null()) {
        if (!io_cell_json["definition"].is_object()) {
          FPLOG.error(Loc::current(), "io_placer.io_cell.definition must be an object.");
        }
        config.io_cell_definition = io_cell_json["definition"];
      }
      if (io_cell_json.contains("power")) {
        if (!io_cell_json["power"].is_object()) {
          FPLOG.error(Loc::current(), "io_placer.io_cell.power must be an object.");
        }
        checkKeys(io_cell_json["power"], {"target_group_spacing", "max_signals_per_group", "min_groups_per_side", "groups_per_side"},
                  "io_placer.io_cell.power");
      }
      if (io_cell_json.contains("vss_filler")) {
        const nlohmann::json& vf_json = io_cell_json["vss_filler"];
        checkKeys(vf_json, {"enable", "master", "connect_to_core"}, "io_placer.io_cell.vss_filler");
        if (vf_json.contains("enable")) {
          if (!vf_json["enable"].is_boolean()) {
            FPLOG.error(Loc::current(), "io_placer.io_cell.vss_filler.enable must be a boolean.");
          }
          config.io_cell_vss_filler.enable = vf_json["enable"].get<bool>();
        }
        if (vf_json.contains("master")) {
          if (!vf_json["master"].is_string()) {
            FPLOG.error(Loc::current(), "io_placer.io_cell.vss_filler.master must be a string.");
          }
          config.io_cell_vss_filler.master = vf_json["master"].get<std::string>();
        }
        if (vf_json.contains("connect_to_core")) {
          if (!vf_json["connect_to_core"].is_boolean()) {
            FPLOG.error(Loc::current(), "io_placer.io_cell.vss_filler.connect_to_core must be a boolean.");
          }
          config.io_cell_vss_filler.connect_to_core = vf_json["connect_to_core"].get<bool>();
        }
      }
      if (io_cell_json.contains("auto_resize")) {
        checkKeys(io_cell_json["auto_resize"], {"enable"}, "io_placer.io_cell.auto_resize");
      }
      if (io_cell_json.contains("bond_pad")) {
        const nlohmann::json& bond_pad_json = io_cell_json["bond_pad"];
        checkKeys(bond_pad_json, {"enable", "spread_for_single_row", "exclude_instances"}, "io_placer.io_cell.bond_pad");
        if (bond_pad_json.contains("enable")) {
          if (!bond_pad_json["enable"].is_boolean()) {
            FPLOG.error(Loc::current(), "io_placer.io_cell.bond_pad.enable must be a boolean.");
          }
          config.io_cell_bond_pad.enable = bond_pad_json["enable"].get<bool>();
        }
        if (bond_pad_json.contains("spread_for_single_row")) {
          if (!bond_pad_json["spread_for_single_row"].is_boolean()) {
            FPLOG.error(Loc::current(), "io_placer.io_cell.bond_pad.spread_for_single_row must be a boolean.");
          }
          config.io_cell_bond_pad.spread_for_single_row = bond_pad_json["spread_for_single_row"].get<bool>();
        }
        if (bond_pad_json.contains("exclude_instances")) {
          if (!bond_pad_json["exclude_instances"].is_array()) {
            FPLOG.error(Loc::current(), "io_placer.io_cell.bond_pad.exclude_instances must be an array.");
          }
          auto unescape_def_name = [](const std::string& raw) -> std::string {
            std::string out;
            out.reserve(raw.size());
            for (size_t i = 0; i < raw.size(); ++i) {
              if (raw[i] == '\\' && i + 1 < raw.size()) {
                ++i;
              }
              out.push_back(raw[i]);
            }
            return out;
          };
          for (const nlohmann::json& entry : bond_pad_json["exclude_instances"]) {
            if (!entry.is_string() || entry.get<std::string>().empty()) {
              FPLOG.error(Loc::current(), "io_placer.io_cell.bond_pad.exclude_instances entries must be non-empty strings.");
            }
            const std::string raw = entry.get<std::string>();
            config.io_cell_bond_pad.exclude_instances.insert(raw);
            const std::string unescaped = unescape_def_name(raw);
            if (!unescaped.empty()) {
              config.io_cell_bond_pad.exclude_instances.insert(unescaped);
            }
          }
        }
      }
      config.io_cell_mode = GetPlacementModeByName()(io_cell_json.value("mode", "auto"));
      std::string io_cell_file_path = io_cell_json.value("file_path", "");
      std::string definition_file_path = io_cell_json.value("definition_file_path", "");
      config.io_cell_file = io_cell_file_path.empty() ? "" : FPUTIL.getAbsolutePath(config_directory_path, io_cell_file_path);
      config.io_cell_definition_file = definition_file_path.empty() ? "" : FPUTIL.getAbsolutePath(config_directory_path, definition_file_path);
      nlohmann::json power_json = io_cell_json.value("power", nlohmann::json::object());
      auto parse_power_int = [](const nlohmann::json& value, const std::string& key, int32_t min_val) -> int32_t {
        if (!value.is_number_integer() || value.is_boolean()) {
          FPLOG.error(Loc::current(), key, " must be an integer.");
        }
        const int64_t parsed = value.get<int64_t>();
        if (parsed < min_val || parsed > INT32_MAX) {
          FPLOG.error(Loc::current(), key, " must be >= ", min_val, ".");
        }
        return static_cast<int32_t>(parsed);
      };
      if (power_json.contains("target_group_spacing")) {
        config.io_cell_power_spacing_micron
            = number(power_json["target_group_spacing"], "io_placer.io_cell.power.target_group_spacing", 0.0, false);
        config.io_cell_power_spacing_explicit = true;
      }
      if (power_json.contains("max_signals_per_group")) {
        config.io_cell_power_max_signals_per_group
            = parse_power_int(power_json["max_signals_per_group"], "io_placer.io_cell.power.max_signals_per_group", 0);
      }
      if (power_json.contains("min_groups_per_side")) {
        config.io_cell_power_min_groups_per_side
            = parse_power_int(power_json["min_groups_per_side"], "io_placer.io_cell.power.min_groups_per_side", 1);
        config.io_cell_power_min_groups_explicit = true;
      }
      if (power_json.contains("groups_per_side") && !power_json["groups_per_side"].is_null()) {
        const auto& gps = power_json["groups_per_side"];
        if (gps.is_number_integer() && !gps.is_boolean()) {
          const int32_t count = parse_power_int(gps, "io_placer.io_cell.power.groups_per_side", 1);
          config.io_cell_power_groups_per_side.fill(count);
        } else if (gps.is_object()) {
          checkKeys(gps, {"all", "bottom", "right", "top", "left"}, "io_placer.io_cell.power.groups_per_side");
          if (gps.contains("all") && !gps["all"].is_null()) {
            const int32_t count = parse_power_int(gps["all"], "io_placer.io_cell.power.groups_per_side.all", 1);
            config.io_cell_power_groups_per_side.fill(count);
          }
          static constexpr std::array<const char*, 4> kEdgeNames{"bottom", "right", "top", "left"};
          for (size_t e = 0; e < kEdgeNames.size(); ++e) {
            if (gps.contains(kEdgeNames[e]) && !gps[kEdgeNames[e]].is_null()) {
              config.io_cell_power_groups_per_side[e]
                  = parse_power_int(gps[kEdgeNames[e]], std::string("io_placer.io_cell.power.groups_per_side.") + kEdgeNames[e], 1);
            }
          }
        } else {
          FPLOG.error(Loc::current(), "io_placer.io_cell.power.groups_per_side must be a positive integer or an edge object.");
        }
      }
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
              {"global_connect", "rail", "stripe", "ring", "connect_layers", "core_power_net", "core_ground_net", "io_core_connect", "source_mode",
               "required_nets", "connect_pads", "require_connected_pins", "access_layers"},
              "pdn_generator");
    config.core_power_net = pdn_generator_json.value("core_power_net", "");
    config.core_ground_net = pdn_generator_json.value("core_ground_net", "");
    if (pdn_generator_json.contains("source_mode")) {
      if (!pdn_generator_json["source_mode"].is_string()) {
        FPLOG.error(Loc::current(), "pdn_generator.source_mode must be a string ('mesh', 'io_pads', or 'external').");
      }
      const std::string mode = pdn_generator_json["source_mode"].get<std::string>();
      if (mode == "mesh") {
        config.pg_source_mode = PGSourceMode::kMesh;
      } else if (mode == "io_pads") {
        config.pg_source_mode = PGSourceMode::kIOPads;
      } else if (mode == "external") {
        config.pg_source_mode = PGSourceMode::kExternal;
      } else {
        FPLOG.error(Loc::current(), "Invalid pdn_generator.source_mode '", mode, "'; expected 'mesh', 'io_pads', or 'external'.");
      }
    }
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
      pg_connect.set_net_name(pg_connect_json.at("net_name").get<std::string>());
      pg_connect.set_pin_name(pg_connect_json.at("instance_pin_name").get<std::string>());
      pg_connect.set_net_type(pg_connect_json.at("is_power").get<bool>() ? PGNetType::kPower : PGNetType::kGround);
      pg_connect.set_instance_pattern(pg_connect_json.value("instance_pattern", "*"));
      pg_connect.set_master_pattern(pg_connect_json.value("master_pattern", "*"));
      config.pg_connect_list.push_back(pg_connect);
    }
    auto parse_extend_to_ring = [&](const nlohmann::json& item, const char* path, bool& enabled, std::string& target_name) {
      if (!item.contains("extend_to_ring")) {
        return;
      }
      const auto& val = item.at("extend_to_ring");
      if (val.is_boolean()) {
        enabled = val.get<bool>();
        target_name.clear();
      } else if (val.is_string()) {
        target_name = val.get<std::string>();
        if (target_name.empty()) {
          FPLOG.error(Loc::current(), path, ".extend_to_ring must not be an empty string.");
        }
        enabled = true;
      } else {
        FPLOG.error(Loc::current(), path, ".extend_to_ring must be a boolean or a non-empty ring name string.");
      }
    };
    auto parse_ring_offsets = [&](const nlohmann::json& val, const char* path) -> std::array<double, 4> {
      if (val.is_number()) {
        const double v = number(val, path, 0.0);
        return {v, v, v, v};
      }
      if (val.is_array() && val.size() == 4) {
        return {number(val[0], path, 0.0), number(val[1], path, 0.0), number(val[2], path, 0.0), number(val[3], path, 0.0)};
      }
      FPLOG.error(Loc::current(), path, " must be a non-negative number or a 4-element [left, bottom, right, top] array.");
      return {0.0, 0.0, 0.0, 0.0};
    };
    for (const nlohmann::json& pg_rail_json : optionalArray(pdn_generator_json, "rail", "pdn_generator")) {
      checkKeys(pg_rail_json, {"routing_layer_name", "width_micron", "extend_to_ring"}, "pdn_generator.rail[]");
      PGRail pg_rail;
      pg_rail.set_layer_name(pg_rail_json.at("routing_layer_name").get<std::string>());
      pg_rail.set_width_micron(number(pg_rail_json.at("width_micron"), "pdn_generator.rail[].width_micron", 0.0, false));
      bool extend = false;
      std::string extend_target;
      parse_extend_to_ring(pg_rail_json, "pdn_generator.rail[]", extend, extend_target);
      if (extend) {
        if (extend_target.empty()) {
          pg_rail.set_extend_to_ring(true);
        } else {
          pg_rail.set_extend_to_ring_name(std::move(extend_target));
        }
      }
      config.pg_rail_list.push_back(pg_rail);
    }
    for (const nlohmann::json& pg_stripe_json : optionalArray(pdn_generator_json, "stripe", "pdn_generator")) {
      checkKeys(pg_stripe_json, {"routing_layer_name", "width_micron", "pitch_micron", "offset_micron", "extend_to_ring"}, "pdn_generator.stripe[]");
      PGStripe pg_stripe;
      pg_stripe.set_layer_name(pg_stripe_json.at("routing_layer_name").get<std::string>());
      pg_stripe.set_width_micron(number(pg_stripe_json.at("width_micron"), "pdn_generator.stripe[].width_micron", 0.0, false));
      pg_stripe.set_pitch_micron(number(pg_stripe_json.at("pitch_micron"), "pdn_generator.stripe[].pitch_micron", 0.0, false));
      pg_stripe.set_offset_micron(number(pg_stripe_json.at("offset_micron"), "pdn_generator.stripe[].offset_micron", 0.0));
      bool extend = false;
      std::string extend_target;
      parse_extend_to_ring(pg_stripe_json, "pdn_generator.stripe[]", extend, extend_target);
      if (extend) {
        if (extend_target.empty()) {
          pg_stripe.set_extend_to_ring(true);
        } else {
          pg_stripe.set_extend_to_ring_name(std::move(extend_target));
        }
      }
      config.pg_stripe_list.push_back(pg_stripe);
    }
    std::set<std::string> explicit_ring_names;
    const auto& ring_array = optionalArray(pdn_generator_json, "ring", "pdn_generator");
    for (size_t ring_idx = 0; ring_idx < ring_array.size(); ++ring_idx) {
      const nlohmann::json& ring_json = ring_array[ring_idx];
      checkKeys(ring_json, {"name", "layers", "core_offset_micron", "pad_offset_micron", "nets", "extend_to_boundary"}, "pdn_generator.ring[]");
      PGRing pg_ring;
      if (ring_json.contains("name")) {
        if (!ring_json["name"].is_string() || ring_json["name"].get<std::string>().empty()) {
          FPLOG.error(Loc::current(), "pdn_generator.ring[].name must be a non-empty string.");
        }
        const std::string name = ring_json["name"].get<std::string>();
        if (!explicit_ring_names.insert(name).second) {
          FPLOG.error(Loc::current(), "Duplicate pdn_generator.ring[].name '", name, "'.");
        }
        pg_ring.set_name(name, true);
      } else {
        pg_ring.set_name(FPUTIL.getString("ring_", ring_idx), false);
      }
      if (!ring_json.contains("layers") || !ring_json["layers"].is_array() || ring_json["layers"].empty() || ring_json["layers"].size() > 2) {
        FPLOG.error(Loc::current(), "pdn_generator.ring[].layers must be an array of 1 or 2 layer objects.");
      }
      std::vector<PGRingLayer> ring_layers;
      std::set<std::string> ring_layer_names;
      for (const nlohmann::json& layer_json : ring_json["layers"]) {
        checkKeys(layer_json, {"routing_layer_name", "width_micron", "spacing_micron"}, "pdn_generator.ring[].layers[]");
        if (!layer_json.contains("routing_layer_name") || !layer_json["routing_layer_name"].is_string()
            || layer_json["routing_layer_name"].get<std::string>().empty()) {
          FPLOG.error(Loc::current(), "pdn_generator.ring[].layers[].routing_layer_name must be a non-empty string.");
        }
        PGRingLayer ring_layer;
        ring_layer.routing_layer_name = layer_json["routing_layer_name"].get<std::string>();
        if (!ring_layer_names.insert(ring_layer.routing_layer_name).second) {
          FPLOG.error(Loc::current(), "Duplicate routing_layer_name '", ring_layer.routing_layer_name, "' inside pdn_generator.ring '", pg_ring.get_name(), "'.");
        }
        ring_layer.width_micron = number(layer_json.at("width_micron"), "pdn_generator.ring[].layers[].width_micron", 0.0, false);
        if (layer_json.contains("spacing_micron")) {
          ring_layer.spacing_micron = number(layer_json.at("spacing_micron"), "pdn_generator.ring[].layers[].spacing_micron", 0.0, false);
          ring_layer.has_spacing = true;
        }
        ring_layers.push_back(std::move(ring_layer));
      }
      pg_ring.set_layers(std::move(ring_layers));

      const bool has_core_offset = ring_json.contains("core_offset_micron");
      const bool has_pad_offset = ring_json.contains("pad_offset_micron");
      if (has_core_offset == has_pad_offset) {
        FPLOG.error(Loc::current(), "pdn_generator.ring '", pg_ring.get_name(), "' must specify exactly one of core_offset_micron or pad_offset_micron.");
      }
      if (has_core_offset) {
        pg_ring.set_offset_mode(PGRingOffsetMode::kCore);
        pg_ring.set_offsets_micron(parse_ring_offsets(ring_json.at("core_offset_micron"), "pdn_generator.ring[].core_offset_micron"));
      } else {
        pg_ring.set_offset_mode(PGRingOffsetMode::kPad);
        pg_ring.set_offsets_micron(parse_ring_offsets(ring_json.at("pad_offset_micron"), "pdn_generator.ring[].pad_offset_micron"));
      }

      if (ring_json.contains("nets")) {
        if (!ring_json["nets"].is_array() || ring_json["nets"].empty()) {
          FPLOG.error(Loc::current(), "pdn_generator.ring[].nets must be a non-empty array of net names.");
        }
        std::vector<std::string> nets;
        std::set<std::string> seen_nets;
        for (const auto& net_val : ring_json["nets"]) {
          if (!net_val.is_string() || net_val.get<std::string>().empty()) {
            FPLOG.error(Loc::current(), "pdn_generator.ring[].nets entries must be non-empty strings.");
          }
          const std::string net_name = net_val.get<std::string>();
          if (!seen_nets.insert(net_name).second) {
            FPLOG.error(Loc::current(), "Duplicate net '", net_name, "' in pdn_generator.ring '", pg_ring.get_name(), "'.");
          }
          nets.push_back(net_name);
        }
        pg_ring.set_nets(std::move(nets));
      }

      if (ring_json.contains("extend_to_boundary")) {
        if (!ring_json["extend_to_boundary"].is_boolean()) {
          FPLOG.error(Loc::current(), "pdn_generator.ring[].extend_to_boundary must be a boolean.");
        }
        pg_ring.set_extend_to_boundary(ring_json["extend_to_boundary"].get<bool>());
      }
      if (pg_ring.get_extend_to_boundary()) {
        if (pg_ring.get_layers().size() == 1) {
          FPLOG.error(Loc::current(), "pdn_generator.ring '", pg_ring.get_name(), "' cannot enable extend_to_boundary on a single-layer ring.");
        }
        if (pg_ring.get_offset_mode() == PGRingOffsetMode::kPad) {
          FPLOG.error(Loc::current(), "pdn_generator.ring '", pg_ring.get_name(), "' cannot combine extend_to_boundary with pad_offset_micron.");
        }
      }

      const bool multi_net = pg_ring.get_nets().empty() || pg_ring.get_nets().size() > 1;
      if (multi_net) {
        for (const auto& layer : pg_ring.get_layers()) {
          if (!layer.has_spacing) {
            FPLOG.error(Loc::current(), "pdn_generator.ring '", pg_ring.get_name(), "' layer '", layer.routing_layer_name,
                        "' requires spacing_micron when the ring carries multiple nets.");
          }
        }
      }
      config.pg_ring_list.push_back(std::move(pg_ring));
    }
    if (config.pg_ring_list.size() > 1) {
      for (const auto& ring : config.pg_ring_list) {
        if (!ring.has_explicit_name()) {
          FPLOG.error(Loc::current(), "Multiple pdn_generator.ring entries require an explicit unique 'name' on each ring.");
        }
      }
    }
    auto validate_extend_ref = [&](bool enabled, const std::string& target, const char* path) {
      if (!enabled) {
        return;
      }
      if (config.pg_ring_list.empty()) {
        FPLOG.error(Loc::current(), path, ".extend_to_ring requires at least one pdn_generator.ring entry.");
      }
      if (target.empty()) {
        if (config.pg_ring_list.size() != 1) {
          FPLOG.error(Loc::current(), path, ".extend_to_ring=true is only valid with a single ring; specify the target ring name.");
        }
      } else if (!explicit_ring_names.contains(target)) {
        FPLOG.error(Loc::current(), path, ".extend_to_ring references unknown ring '", target, "'.");
      }
    };
    for (const auto& rail : config.pg_rail_list) {
      validate_extend_ref(rail.has_extend_to_ring(), rail.get_extend_to_ring_name(), "pdn_generator.rail[]");
    }
    for (const auto& stripe : config.pg_stripe_list) {
      validate_extend_ref(stripe.has_extend_to_ring(), stripe.get_extend_to_ring_name(), "pdn_generator.stripe[]");
    }
    for (const nlohmann::json& layer_connect_json : optionalArray(pdn_generator_json, "connect_layers", "pdn_generator")) {
      checkKeys(layer_connect_json, {"bottom_routing_layer_name", "top_routing_layer_name"}, "pdn_generator.connect_layers[]");
      PGLayerPair pg_layer_pair;
      pg_layer_pair.set_first_layer_name(layer_connect_json.at("bottom_routing_layer_name").get<std::string>());
      pg_layer_pair.set_second_layer_name(layer_connect_json.at("top_routing_layer_name").get<std::string>());
      config.pg_layer_pair_list.push_back(pg_layer_pair);
    }

  } catch (const nlohmann::json::exception& error) {
    FPLOG.errorWithCode("artifact.corrupt_or_stale", Loc::current(), "Invalid iFP config '", config_file_path.string(), "'. ", error.what());
  }
  FPDM.getConfig() = std::move(config);
  omp_set_num_threads(FPDM.getConfig().thread_number);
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
  check(cfg.tap_distance_micron, "phy_placer.well_tap.distance_micron");
  check(cfg.boundary_tap_rule_micron, "phy_placer.boundary_tap.rule_micron");
  check(cfg.pg_io_core_connect.bridge_min_spacing_micron, "pdn_generator.io_core_connect.bridge_min_spacing_micron");
  for (const auto& rail : cfg.pg_rail_list) {
    check(rail.get_width_micron(), "pdn_generator.rail[].width_micron");
  }
  for (const auto& stripe : cfg.pg_stripe_list) {
    check(stripe.get_width_micron(), "pdn_generator.stripe[].width_micron");
    check(stripe.get_pitch_micron(), "pdn_generator.stripe[].pitch_micron");
    check(stripe.get_offset_micron(), "pdn_generator.stripe[].offset_micron");
  }
  for (const auto& ring : cfg.pg_ring_list) {
    for (const auto& layer : ring.get_layers()) {
      check(layer.width_micron, "pdn_generator.ring[].layers[].width_micron");
      if (layer.has_spacing) {
        check(layer.spacing_micron, "pdn_generator.ring[].layers[].spacing_micron");
      }
    }
    for (double off : ring.get_offsets_micron()) {
      check(off, ring.get_offset_mode() == PGRingOffsetMode::kCore ? "pdn_generator.ring[].core_offset_micron" : "pdn_generator.ring[].pad_offset_micron");
    }
  }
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

void FPInterface::refreshPlacedMacroPinShapes(Instance& instance, bool was_placed)
{
  if ((_design_source && _design_source->loadMacroPinShapes(instance)) || !was_placed) {
    instance.set_pin_shape_list(getPlacedShapes(instance, instance.get_pin_shape_list()));
  }
}

PlanarCoord FPInterface::transformMasterPoint(const Instance& instance, const CellMaster& master, int32_t local_x, int32_t local_y)
{
  if (instance.get_orient() == PlacementOrientation::kNone) {
    FPLOG.error(Loc::current(), "Unsupported placement orientation for instance '", instance.get_name(), "'.");
  }
  return placePoint(instance, local_x, local_y, master.get_width(), master.get_height());
}

bool FPInterface::hasExistingPGRouting(const std::string& name)
{
  return _design_source && !name.empty() && _design_source->hasExistingPGRouting(name);
}

std::vector<RetainedObstacle> FPInterface::getRetainedRoutingObstacles(const std::set<std::string>& replaced_special_nets)
{
  return _design_source ? _design_source->retainedRoutingObstacles(replaced_special_nets) : std::vector<RetainedObstacle>{};
}

std::pair<int32_t, int32_t> FPInterface::getPGViaCutPitch(const std::string& name)
{
  return _design_source ? _design_source->pgViaCutPitch(name) : std::pair<int32_t, int32_t>{};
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
  extendStripesForVias(FPDM.getDatabase().get_pg_segment_list(), _adjusted_via_count);
}

void FPInterface::applyViaEnclosureAdjustment(std::vector<PGSegment>& segments)
{
  if (_design_source) {
    size_t adjusted = 0;
    extendStripesForVias(segments, adjusted);
  }
}

void FPInterface::extendStripesForVias(std::vector<PGSegment>& pg_segment_list, size_t& adjusted)
{
  size_t via_count = 0;
  for (const PGSegment& pg_segment : pg_segment_list) {
    if (pg_segment.get_type() == PGSegmentType::kVia) {
      ++via_count;
    }
  }
  if (via_count <= adjusted) {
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
    if (!pg_segment.is_line() || pg_segment.get_type() == PGSegmentType::kFollowPin || pg_segment.get_type() == PGSegmentType::kRing) {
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
    if (via_ordinal++ < adjusted) {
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
  adjusted = via_count;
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
    if (!line_segment || line_segment->get_type() == PGSegmentType::kRing) {
      continue;
    }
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

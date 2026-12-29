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
// MERCHANTABILITY OR FITNESS FOR A PARTICULAR PURPOSE.
// See the Mulan PSL v2 for more details.
// ***************************************************************************************
#pragma once

#include <cmath>
#include <fstream>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include "Config.hpp"
#include "Database.hpp"
#include "FPHeader.hpp"
#include "Logger.hpp"
#include "PlanarCoord.hpp"

namespace ifp {

inline bool hasIOCellDefinition(const Config& config)
{
  return !config.io_cell_definition_file.empty() || (config.io_cell_definition.is_object() && !config.io_cell_definition.empty());
}

inline nlohmann::json resolveIOCellDefinitionJson(const Config& config, std::string* source_label = nullptr)
{
  if (!config.io_cell_definition_file.empty()) {
    nlohmann::json resolved;
    std::ifstream stream(config.io_cell_definition_file);
    if (!stream.is_open()) {
      FPLOG.error(Loc::current(), "Failed to open IO Cell definition file '", config.io_cell_definition_file, "'.");
    }
    try {
      stream >> resolved;
    } catch (const nlohmann::json::exception& error) {
      FPLOG.error(Loc::current(), "Invalid IO cell definition '", config.io_cell_definition_file, "': ", error.what());
    }
    if (!resolved.is_object()) {
      FPLOG.error(Loc::current(), "IO Cell definition '", config.io_cell_definition_file, "' root must be a JSON object.");
    }
    if (source_label != nullptr) {
      *source_label = config.io_cell_definition_file;
    }
    return resolved;
  }
  if (!config.io_cell_definition.is_object()) {
    FPLOG.error(Loc::current(), "IO Cell definition 'io_placer.io_cell.definition' must be a JSON object.");
  }
  if (source_label != nullptr) {
    *source_label = "io_placer.io_cell.definition";
  }
  return config.io_cell_definition;
}

struct IOPadSourceSpec
{
  std::string layer;
  double anchor_x_um = 0.0;
  double anchor_y_um = 0.0;
};

struct IOPadSourceDeclaration
{
  std::string master_name;
  std::string pin_name;
  std::vector<std::string> net_patterns;
  IOPadSourceSpec source;
  bool required = false;
};

inline bool matchIOPadNetPattern(const std::string& value, const std::string& pattern)
{
  size_t value_idx = 0;
  size_t pattern_idx = 0;
  size_t star_idx = std::string::npos;
  size_t retry_idx = 0;
  while (value_idx < value.size()) {
    if (pattern_idx < pattern.size() && (pattern[pattern_idx] == '?' || pattern[pattern_idx] == value[value_idx])) {
      ++value_idx;
      ++pattern_idx;
    } else if (pattern_idx < pattern.size() && pattern[pattern_idx] == '*') {
      star_idx = pattern_idx++;
      retry_idx = value_idx;
    } else if (star_idx != std::string::npos) {
      pattern_idx = star_idx + 1;
      value_idx = ++retry_idx;
    } else {
      return false;
    }
  }
  while (pattern_idx < pattern.size() && pattern[pattern_idx] == '*') {
    ++pattern_idx;
  }
  return pattern_idx == pattern.size();
}

inline bool matchesAnyIOPadNetPattern(const std::string& value, const std::vector<std::string>& patterns)
{
  for (const std::string& pattern : patterns) {
    if (matchIOPadNetPattern(value, pattern)) {
      return true;
    }
  }
  return false;
}

inline std::vector<std::string> parseIOPadNetPatterns(const nlohmann::json& pattern_json, const std::string& context)
{
  std::vector<std::string> patterns;
  if (pattern_json.is_string()) {
    const std::string pattern = pattern_json.get<std::string>();
    if (pattern.empty()) {
      FPLOG.error(Loc::current(), context, ": 'net_pattern' must not contain empty strings.");
    }
    patterns.push_back(pattern);
  } else if (pattern_json.is_array()) {
    for (const nlohmann::json& entry : pattern_json) {
      if (!entry.is_string()) {
        FPLOG.error(Loc::current(), context, ": 'net_pattern' array elements must be strings.");
      }
      const std::string pattern = entry.get<std::string>();
      if (pattern.empty()) {
        FPLOG.error(Loc::current(), context, ": 'net_pattern' must not contain empty strings.");
      }
      patterns.push_back(pattern);
    }
  } else {
    FPLOG.error(Loc::current(), context, ": 'net_pattern' must be a string or an array of strings.");
  }
  return patterns;
}

inline IOPadSourceSpec parseIOPadSourceSpec(const nlohmann::json& source_json, const std::string& context)
{
  if (!source_json.is_object()) {
    FPLOG.error(Loc::current(), context, ": 'source' must be an object with 'layer' and 'anchor_um'.");
  }
  for (const auto& [key, unused] : source_json.items()) {
    if (key != "layer" && key != "anchor_um") {
      FPLOG.error(Loc::current(), context, ": unknown 'source' key '", key, "'.");
    }
  }
  if (!source_json.contains("layer") || !source_json["layer"].is_string()) {
    FPLOG.error(Loc::current(), context, ": 'source.layer' must be a non-empty string.");
  }
  const std::string layer = source_json["layer"].get<std::string>();
  if (layer.empty()) {
    FPLOG.error(Loc::current(), context, ": 'source.layer' must not be empty.");
  }
  if (!source_json.contains("anchor_um") || !source_json["anchor_um"].is_array() || source_json["anchor_um"].size() != 2) {
    FPLOG.error(Loc::current(), context, ": 'source.anchor_um' must be a 2-element array [x_um, y_um].");
  }
  const auto& x_json = source_json["anchor_um"][0];
  const auto& y_json = source_json["anchor_um"][1];
  if (!x_json.is_number() || !y_json.is_number()) {
    FPLOG.error(Loc::current(), context, ": 'source.anchor_um' coordinates must be numbers.");
  }
  const double x_um = x_json.get<double>();
  const double y_um = y_json.get<double>();
  if (!std::isfinite(x_um) || !std::isfinite(y_um)) {
    FPLOG.error(Loc::current(), context, ": 'source.anchor_um' coordinates must be finite.");
  }
  return IOPadSourceSpec{layer, x_um, y_um};
}

inline std::vector<IOPadSourceDeclaration> parseIOPadSourceList(const nlohmann::json& root, const std::string& definition_file_path)
{
  std::vector<IOPadSourceDeclaration> sources;
  if (!root.contains("pad_sources") || root["pad_sources"].is_null()) {
    return sources;
  }
  if (!root["pad_sources"].is_array()) {
    FPLOG.error(Loc::current(), "IO Cell definition 'pad_sources' in '", definition_file_path, "' must be an array.");
  }
  for (const nlohmann::json& entry : root["pad_sources"]) {
    if (!entry.is_object()) {
      FPLOG.error(Loc::current(), "IO Cell 'pad_sources' entry in '", definition_file_path, "' must be an object.");
    }
    for (const auto& [key, unused] : entry.items()) {
      if (key != "master" && key != "pin" && key != "source" && key != "net_pattern" && key != "required") {
        FPLOG.error(Loc::current(), "IO Cell 'pad_sources' entry in '", definition_file_path, "' has unknown key '", key, "'.");
      }
    }
    if (!entry.contains("master") || !entry["master"].is_string() || entry["master"].get<std::string>().empty()) {
      FPLOG.error(Loc::current(), "IO Cell 'pad_sources' entry in '", definition_file_path, "' must specify non-empty string 'master'.");
    }
    IOPadSourceDeclaration decl;
    decl.master_name = entry["master"].get<std::string>();
    const std::string context = "IO Cell pad_sources entry '" + decl.master_name + "'";
    if (entry.contains("pin") && !entry["pin"].is_null()) {
      if (!entry["pin"].is_string()) {
        FPLOG.error(Loc::current(), context, ": 'pin' must be a string.");
      }
      decl.pin_name = entry["pin"].get<std::string>();
    }
    if (!entry.contains("source") || entry["source"].is_null()) {
      FPLOG.error(Loc::current(), context, ": missing required 'source' object.");
    }
    decl.source = parseIOPadSourceSpec(entry["source"], context);
    if (entry.contains("net_pattern") && !entry["net_pattern"].is_null()) {
      decl.net_patterns = parseIOPadNetPatterns(entry["net_pattern"], context);
    }
    if (entry.contains("required") && !entry["required"].is_null()) {
      if (!entry["required"].is_boolean()) {
        FPLOG.error(Loc::current(), context, ": 'required' must be a boolean.");
      }
      decl.required = entry["required"].get<bool>();
    }
    sources.push_back(std::move(decl));
  }
  return sources;
}

inline void validateIOPadSourceDuplicates(const std::vector<IOPadSourceDeclaration>& declarations, const std::string& definition_file_path)
{
  std::map<std::string, std::set<std::string>> seen_pins_by_master;
  for (const IOPadSourceDeclaration& decl : declarations) {
    auto& seen_pins = seen_pins_by_master[decl.master_name];
    if (!seen_pins.empty() && (decl.pin_name.empty() || seen_pins.contains(""))) {
      FPLOG.error(Loc::current(), "Conflicting pin-less and pin-specific IO pad source declarations for master '", decl.master_name, "' in '",
                  definition_file_path, "'.");
    }
    if (!seen_pins.insert(decl.pin_name).second) {
      FPLOG.error(Loc::current(), "Duplicate IO pad source declaration for master '", decl.master_name, "' pin '", decl.pin_name, "' in '",
                  definition_file_path, "'.");
    }
  }
}

inline std::vector<IOPadSourceDeclaration> parseIOPadSourceDeclarations(const nlohmann::json& root, const std::string& source_label)
{
  if (!root.is_object()) {
    FPLOG.error(Loc::current(), "IO Cell definition '", source_label, "' root must be a JSON object.");
  }

  std::vector<IOPadSourceDeclaration> declarations;
  std::set<std::string> seen_power_masters;
  auto parse_member = [&](const nlohmann::json& member_json) {
    if (!member_json.is_object()) {
      FPLOG.error(Loc::current(), "IO Cell power member in '", source_label, "' must be an object.");
    }
    if (!member_json.contains("master") || !member_json["master"].is_string() || member_json["master"].get<std::string>().empty()) {
      FPLOG.error(Loc::current(), "IO Cell power member in '", source_label, "' must specify non-empty string 'master'.");
    }
    const std::string master_name = member_json["master"].get<std::string>();
    const std::string context = "IO Cell power member '" + master_name + "'";
    if (!seen_power_masters.insert(master_name).second) {
      FPLOG.error(Loc::current(), "Duplicate IO power member master '", master_name, "' in '", source_label, "'.");
    }
    std::string pin_name;
    if (member_json.contains("pin") && !member_json["pin"].is_null()) {
      if (!member_json["pin"].is_string()) {
        FPLOG.error(Loc::current(), context, ": 'pin' must be a string.");
      }
      pin_name = member_json["pin"].get<std::string>();
    }
    std::vector<std::string> net_patterns;
    if (member_json.contains("net_pattern") && !member_json["net_pattern"].is_null()) {
      net_patterns = parseIOPadNetPatterns(member_json["net_pattern"], context);
    }
    if (member_json.contains("source") && !member_json["source"].is_null()) {
      IOPadSourceDeclaration decl;
      decl.master_name = master_name;
      decl.pin_name = pin_name;
      decl.net_patterns = std::move(net_patterns);
      decl.source = parseIOPadSourceSpec(member_json["source"], context);
      decl.required = true;
      declarations.push_back(std::move(decl));
    }
  };

  if (root.contains("power_members")) {
    if (!root["power_members"].is_array()) {
      FPLOG.error(Loc::current(), "IO Cell definition 'power_members' in '", source_label, "' must be an array.");
    }
    for (const nlohmann::json& member_json : root["power_members"]) {
      parse_member(member_json);
    }
  } else if (root.contains("power_groups")) {
    if (!root["power_groups"].is_array()) {
      FPLOG.error(Loc::current(), "IO Cell definition 'power_groups' in '", source_label, "' must be an array.");
    }
    for (const nlohmann::json& group_json : root["power_groups"]) {
      if (!group_json.is_object()) {
        FPLOG.error(Loc::current(), "IO Cell 'power_groups' entry in '", source_label, "' must be an object.");
      }
      if (!group_json.contains("members")) {
        continue;
      }
      if (!group_json["members"].is_array()) {
        FPLOG.error(Loc::current(), "IO Cell 'power_groups.members' in '", source_label, "' must be an array.");
      }
      for (const nlohmann::json& member_json : group_json["members"]) {
        parse_member(member_json);
      }
    }
  }

  for (IOPadSourceDeclaration& extra : parseIOPadSourceList(root, source_label)) {
    declarations.push_back(std::move(extra));
  }
  // A co-origin bondpad is a physical overlay. Only its host supplies a source.
  if (root.contains("bond_pads") && root["bond_pads"].is_object()) {
    const auto& bond_pads = root["bond_pads"];
    if (bond_pads.contains("masters") && bond_pads["masters"].is_object()) {
      std::erase_if(declarations, [&](const auto& decl) { return bond_pads["masters"].contains(decl.master_name); });
    }
  }
  validateIOPadSourceDuplicates(declarations, source_label);
  return declarations;
}

inline std::vector<IOPadSourceDeclaration> loadIOPadSourceDeclarations(const std::string& definition_file_path)
{
  if (definition_file_path.empty()) {
    FPLOG.error(Loc::current(), "io_cell.definition_file_path must not be empty for source_mode 'io_pads'.");
  }
  std::ifstream stream(definition_file_path);
  if (!stream.is_open()) {
    FPLOG.error(Loc::current(), "Failed to open IO Cell definition file '", definition_file_path, "'.");
  }
  nlohmann::json root;
  try {
    stream >> root;
  } catch (const nlohmann::json::exception& error) {
    FPLOG.error(Loc::current(), "Invalid IO cell definition '", definition_file_path, "': ", error.what());
  }
  return parseIOPadSourceDeclarations(root, definition_file_path);
}

inline std::vector<IOPadSourceDeclaration> loadIOPadSourceDeclarations(const Config& config, std::string* source_label_out = nullptr)
{
  if (!hasIOCellDefinition(config)) {
    FPLOG.error(Loc::current(), "io_placer.io_cell requires 'definition' or 'definition_file_path' for source_mode 'io_pads'.");
  }
  std::string label;
  const nlohmann::json root = resolveIOCellDefinitionJson(config, &label);
  if (source_label_out != nullptr) {
    *source_label_out = label;
  }
  return parseIOPadSourceDeclarations(root, label);
}

// Validates source layer existence, cell-local DBU bounds, and (when LEF pin shapes
// are present on master) pin-layer existence and containment within a pin rectangle.
// Returns the validated cell-local anchor in DBU.
inline PlanarCoord validateIOPadSourceSpec(const Database& database, const CellMaster& master, const std::string& pin_name,
                                           const IOPadSourceSpec& source, bool require_routing_layer = true)
{
  const std::string context = "IO Cell supply pad '" + master.get_name() + "'";
  const int32_t dbu = database.get_micron_dbu();
  if (dbu <= 0) {
    FPLOG.error(Loc::current(), context, ": invalid micron DBU.");
  }
  if (master.get_width() <= 0 || master.get_height() <= 0) {
    FPLOG.error(Loc::current(), context, ": master has invalid dimensions.");
  }

  const auto& layer_map = database.get_routing_layer_name_to_idx_map();
  const auto& layer_list = database.get_routing_layer_list();
  const bool has_routing_layers = !layer_map.empty() || !layer_list.empty();
  if (has_routing_layers || require_routing_layer) {
    bool has_layer = layer_map.contains(source.layer);
    if (!has_layer) {
      for (const RoutingLayer& layer : layer_list) {
        if (layer.get_name() == source.layer) {
          has_layer = true;
          break;
        }
      }
    }
    if (!has_layer) {
      FPLOG.error(Loc::current(), context, ": source.layer '", source.layer, "' is not a known routing layer.");
    }
  }

  const double raw_x = std::round(source.anchor_x_um * dbu);
  const double raw_y = std::round(source.anchor_y_um * dbu);
  if (!std::isfinite(raw_x) || !std::isfinite(raw_y) || raw_x < 0.0 || raw_y < 0.0
      || raw_x > static_cast<double>(master.get_width()) || raw_y > static_cast<double>(master.get_height())) {
    FPLOG.error(Loc::current(), context, ": source.anchor_um [", source.anchor_x_um, ", ", source.anchor_y_um,
                "] is outside master bounds [0, ", static_cast<double>(master.get_width()) / dbu, "] x [0, ",
                static_cast<double>(master.get_height()) / dbu, "] um.");
  }
  const int32_t lx = static_cast<int32_t>(raw_x);
  const int32_t ly = static_cast<int32_t>(raw_y);

  // When LEF pin shapes are present on the master, verify that pin_name exists on
  // source.layer and the anchor lands inside or on one of its rectangles.
  const bool has_pin_geometry = !master.get_pg_pin_shapes().empty() || !master.get_signal_pin_shapes().empty();
  if (!pin_name.empty() && has_pin_geometry) {
    bool found_pin_any_layer = false;
    bool found_pin_on_layer = false;
    bool contained = false;
    auto inspect_shapes = [&](const std::vector<InstancePinShape>& shapes) {
      for (const InstancePinShape& shape : shapes) {
        if (shape.get_pin_name() != pin_name) {
          continue;
        }
        found_pin_any_layer = true;
        if (shape.get_layer_name() != source.layer) {
          continue;
        }
        found_pin_on_layer = true;
        if (lx >= shape.get_ll_x() && lx <= shape.get_ur_x() && ly >= shape.get_ll_y() && ly <= shape.get_ur_y()) {
          contained = true;
        }
      }
    };
    inspect_shapes(master.get_pg_pin_shapes());
    inspect_shapes(master.get_signal_pin_shapes());
    if (!found_pin_any_layer) {
      FPLOG.error(Loc::current(), context, ": pin '", pin_name, "' has no LEF geometry on master '", master.get_name(), "'.");
    }
    if (!found_pin_on_layer) {
      FPLOG.error(Loc::current(), context, ": pin '", pin_name, "' has no LEF geometry on source.layer '", source.layer, "'.");
    }
    if (!contained) {
      FPLOG.error(Loc::current(), context, ": source.anchor_um [", source.anchor_x_um, ", ", source.anchor_y_um,
                  "] does not land on pin '", pin_name, "' geometry on layer '", source.layer, "'.");
    }
  }
  return PlanarCoord(lx, ly);
}

}  // namespace ifp

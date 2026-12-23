// SPDX-License-Identifier: MulanPSL-2.0
#pragma once

#include <cmath>
#include <fstream>
#include <optional>
#include <string>
#include <vector>

#include "Database.hpp"
#include "FPHeader.hpp"
#include "Logger.hpp"
#include "PlacementOrientation.hpp"
#include "PlanarCoord.hpp"

namespace ifp {

struct IOPadSourceSpec
{
  std::string layer;
  double anchor_x_um = 0.0;
  double anchor_y_um = 0.0;
};

struct IOPadPowerMemberSpec
{
  std::string master_name;
  std::string pin_name;
  std::vector<std::string> net_patterns;
  std::optional<IOPadSourceSpec> source;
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

inline std::vector<IOPadPowerMemberSpec> loadIOPadPowerMembers(const std::string& definition_file_path)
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

  std::vector<IOPadPowerMemberSpec> members;
  auto parse_member = [&](const nlohmann::json& member_json) {
    if (!member_json.is_object()) {
      FPLOG.error(Loc::current(), "IO Cell power member in '", definition_file_path, "' must be an object.");
    }
    IOPadPowerMemberSpec member;
    member.master_name = member_json.value("master", "");
    member.pin_name = member_json.value("pin", "");
    if (member.master_name.empty()) {
      FPLOG.error(Loc::current(), "IO Cell power member in '", definition_file_path, "' is missing 'master'.");
    }
    if (member_json.contains("net_pattern")) {
      if (member_json["net_pattern"].is_array()) {
        for (const nlohmann::json& pattern : member_json["net_pattern"]) {
          member.net_patterns.push_back(pattern.get<std::string>());
        }
      } else {
        member.net_patterns.push_back(member_json["net_pattern"].get<std::string>());
      }
    }
    if (member_json.contains("source") && !member_json["source"].is_null()) {
      member.source = parseIOPadSourceSpec(member_json["source"], "IO Cell power member '" + member.master_name + "'");
    }
    members.push_back(std::move(member));
  };

  if (root.contains("power_members")) {
    for (const nlohmann::json& member_json : root["power_members"]) {
      parse_member(member_json);
    }
  } else {
    for (const nlohmann::json& group_json : root.value("power_groups", nlohmann::json::array())) {
      for (const nlohmann::json& member_json : group_json.value("members", nlohmann::json::array())) {
        parse_member(member_json);
      }
    }
  }
  return members;
}

// Validates source layer existence, cell-local DBU bounds, and (when LEF pin shapes
// exist for pin_name on source.layer) containment within a pin shape.
// Returns the validated cell-local anchor in DBU.
inline PlanarCoord validateIOPadSourceSpec(const Database& database, const CellMaster& master, const std::string& pin_name,
                                           const IOPadSourceSpec& source)
{
  const std::string context = "IO Cell power member '" + master.get_name() + "'";
  const int32_t dbu = database.get_micron_dbu();
  if (dbu <= 0) {
    FPLOG.error(Loc::current(), context, ": invalid micron DBU.");
  }
  const auto& layer_map = database.get_routing_layer_name_to_idx_map();
  bool has_layer = layer_map.contains(source.layer);
  if (!has_layer) {
    for (const RoutingLayer& layer : database.get_routing_layer_list()) {
      if (layer.get_name() == source.layer) {
        has_layer = true;
        break;
      }
    }
  }
  if (!has_layer) {
    FPLOG.error(Loc::current(), context, ": source.layer '", source.layer, "' is not a known routing layer.");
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

  // When LEF PG pin shapes are present for (pin_name, source.layer), confirm the
  // configured anchor actually lands inside or on one of those pin rectangles.
  if (!pin_name.empty()) {
    bool found_layer_shape = false;
    bool contained = false;
    for (const InstancePinShape& shape : master.get_pg_pin_shapes()) {
      if (shape.get_pin_name() != pin_name || shape.get_layer_name() != source.layer) {
        continue;
      }
      found_layer_shape = true;
      if (lx >= shape.get_ll_x() && lx <= shape.get_ur_x() && ly >= shape.get_ll_y() && ly <= shape.get_ur_y()) {
        contained = true;
        break;
      }
    }
    if (found_layer_shape && !contained) {
      FPLOG.error(Loc::current(), context, ": source.anchor_um [", source.anchor_x_um, ", ", source.anchor_y_um,
                  "] does not land on pin '", pin_name, "' geometry on layer '", source.layer, "'.");
    }
  }
  return PlanarCoord(lx, ly);
}

// Transforms a cell-local coordinate (lx, ly) inside a master of (width, height) placed
// at (ox, oy) with orientation into die coordinates, matching IdbOrientTransform.
inline PlanarCoord transformLocalPoint(PlacementOrientation orient, int32_t ox, int32_t oy, int32_t width, int32_t height, int32_t lx, int32_t ly)
{
  switch (orient) {
    case PlacementOrientation::kN:
      return PlanarCoord(ox + lx, oy + ly);
    case PlacementOrientation::kS:
      return PlanarCoord(ox + width - lx, oy + height - ly);
    case PlacementOrientation::kW:
      return PlanarCoord(ox + height - ly, oy + lx);
    case PlacementOrientation::kE:
      return PlanarCoord(ox + ly, oy + width - lx);
    case PlacementOrientation::kFN:
      return PlanarCoord(ox + width - lx, oy + ly);
    case PlacementOrientation::kFS:
      return PlanarCoord(ox + lx, oy + height - ly);
    case PlacementOrientation::kFW:
      return PlanarCoord(ox + ly, oy + lx);
    case PlacementOrientation::kFE:
      return PlanarCoord(ox + height - ly, oy + width - lx);
    default:
      FPLOG.error(Loc::current(), "Unsupported IO pad placement orientation when exporting power.ploc.");
      return PlanarCoord(ox, oy);
  }
}

}  // namespace ifp

// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences;
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

#pragma once

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <entt/container/dense_map.hpp>
#include <exception>
#include <limits>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "antenna/AntennaService.h"
#include "def/DefDesignImporter.h"
#include "defrReader.hpp"
#include "design/floorplan/model/FloorplanComponents.h"
#include "tech/routing_layer/model/RoutingLayerComponents.h"

namespace eccdb::def_detail {

using LefDefParser::defiPoints;

struct GroupContext
{
  std::string name;
  std::string region;
  std::vector<std::string> member_patterns;
};

// Direct DEF import context.  It contains only references to objects that
// have already been created in the EnTT database plus unresolved references
// whose DEF section may legally appear later in the file.  Parsed DEF records
// are never retained here.
struct DirectContext
{
  explicit DirectContext(DesignStore& database) : design(database), antenna(database) {}

  DesignStore& design;
  AntennaService antenna;
  std::string design_name;
  int32_t database_units_per_micron = 0;
  std::string divider_character = "/";
  std::string bus_bit_characters = "[]";
  entt::dense_map<std::string, TechLayerId> layers;
  entt::dense_map<std::string, TechViaMasterId> tech_vias;
  entt::dense_map<std::string, TechViaRuleGenerateId> via_rules;
  entt::dense_map<std::string, TechNonDefaultRuleId> tech_ndrs;
  entt::dense_map<std::string, LibrarySiteId> sites;
  entt::dense_map<std::string, LibraryCellMasterId> masters;

  struct PendingConnection
  {
    DesignNetId net;
    bool special = false;
    std::string instance;
    std::string pin;
  };
  struct PendingPinNet
  {
    DesignIoPinId pin;
    std::string net;
  };
  struct PendingRegion
  {
    DesignInstanceId instance;
    std::string name;
  };
  struct PendingGroupRegion
  {
    DesignGroupId group;
    std::string name;
  };
  std::vector<PendingConnection> pending_connections;
  std::vector<PendingPinNet> pending_pin_nets;
  std::vector<PendingRegion> pending_regions;
  std::vector<PendingGroupRegion> pending_group_regions;
  std::optional<GroupContext> current_group;
  entt::dense_map<std::string, DefDesignImportDiagnostic> diagnostics;
  std::exception_ptr callback_failure;
  std::size_t must_join_index = 0;
};

template <typename Value>
const Value& requiredMapped(const entt::dense_map<std::string, Value>& index, const std::string& name)
{
  const auto found = index.find(name);
  if (found == index.end()) {
    throw std::out_of_range("missing DEF reference: " + name);
  }
  return found->second;
}

inline std::string upper(std::string value)
{
  std::transform(value.begin(), value.end(), value.begin(),
                 [](unsigned char character) { return static_cast<char>(std::toupper(character)); });
  return value;
}

inline std::string requiredText(const char* value, std::string_view field)
{
  if (value == nullptr || *value == '\0') {
    throw std::runtime_error(std::string(field) + " is required");
  }
  return value;
}

inline int32_t exactInt32(double value, const char* field)
{
  if (!std::isfinite(value) || std::floor(value) != value || value < static_cast<double>(std::numeric_limits<int32_t>::min())
      || value > static_cast<double>(std::numeric_limits<int32_t>::max())) {
    throw std::runtime_error(std::string(field) + " must be an int32 value");
  }
  return static_cast<int32_t>(value);
}

inline uint32_t exactUint32(double value, const char* field)
{
  if (!std::isfinite(value) || std::floor(value) != value || value < 0.0
      || value > static_cast<double>(std::numeric_limits<uint32_t>::max())) {
    throw std::runtime_error(std::string(field) + " must be a uint32 value");
  }
  return static_cast<uint32_t>(value);
}

inline DesignPropertyType propertyType(char parser_type, std::string_view value)
{
  if (parser_type == 'I') {
    return DesignPropertyType::kInteger;
  }
  if (parser_type == 'R') {
    return DesignPropertyType::kReal;
  }
  if (parser_type == 'S' || parser_type == 'Q') {
    return DesignPropertyType::kString;
  }
  if (value.empty())
    return DesignPropertyType::kString;
  if (value.front() == '+')
    value.remove_prefix(1);
  double number = 0;
  const auto parsed = std::from_chars(value.data(), value.data() + value.size(), number);
  if (parsed.ec != std::errc{} || parsed.ptr != value.data() + value.size())
    return DesignPropertyType::kString;
  return value.find_first_of(".eE") == std::string_view::npos ? DesignPropertyType::kInteger : DesignPropertyType::kReal;
}

template <typename Source>
std::vector<DesignProperty> readProperties(const Source& source)
{
  std::vector<DesignProperty> properties;
  properties.reserve(source.numProps());
  for (int i = 0; i < source.numProps(); ++i) {
    std::string value = source.propValue(i);
    auto type = propertyType(source.propType(i), value);
    if (source.propIsNumber(i)) {
      char buffer[64];
      const auto formatted = std::to_chars(buffer, buffer + sizeof(buffer), source.propNumber(i), std::chars_format::general);
      if (formatted.ec != std::errc{})
        throw std::runtime_error("invalid DEF property number");
      value.assign(buffer, formatted.ptr);
    }
    properties.push_back({requiredText(source.propName(i), "PROPERTY name"), std::move(value), type});
  }
  return properties;
}

template <typename Source>
void storeProperties(DirectContext& context, DesignEntity entity, const Source& source)
{
  if (source.numProps() != 0) {
    context.design.designRegistry().registry().emplace_or_replace<DesignObjectProperties>(entity,
                                                                                          DesignObjectProperties{readProperties(source)});
  }
}

inline DesignOrientation orientation(const char* value)
{
  const auto name = upper(requiredText(value, "DEF orientation"));
  if (name == "N") {
    return DesignOrientation::kN;
  }
  if (name == "S") {
    return DesignOrientation::kS;
  }
  if (name == "E") {
    return DesignOrientation::kE;
  }
  if (name == "W") {
    return DesignOrientation::kW;
  }
  if (name == "FN") {
    return DesignOrientation::kFN;
  }
  if (name == "FS") {
    return DesignOrientation::kFS;
  }
  if (name == "FE") {
    return DesignOrientation::kFE;
  }
  if (name == "FW") {
    return DesignOrientation::kFW;
  }
  throw std::runtime_error("unsupported DEF orientation: " + name);
}

inline DesignSignalUse signalUse(const char* value)
{
  const auto name = upper(requiredText(value, "DEF USE"));
  if (name == "SIGNAL" || name == "DATA") {
    return DesignSignalUse::kSignal;
  }
  if (name == "ANALOG") {
    return DesignSignalUse::kAnalog;
  }
  if (name == "POWER") {
    return DesignSignalUse::kPower;
  }
  if (name == "GROUND") {
    return DesignSignalUse::kGround;
  }
  if (name == "CLOCK") {
    return DesignSignalUse::kClock;
  }
  if (name == "TIEOFF") {
    return DesignSignalUse::kTieOff;
  }
  if (name == "SCAN") {
    return DesignSignalUse::kScan;
  }
  if (name == "RESET") {
    return DesignSignalUse::kReset;
  }
  throw std::runtime_error("unsupported DEF USE: " + name);
}

inline std::vector<Point> points(const defiPoints& source, std::string_view field, int minimum_count = 3)
{
  if (source.numPoints < minimum_count || source.x == nullptr || source.y == nullptr) {
    throw std::runtime_error(std::string(field) + " has too few points");
  }
  std::vector<Point> result;
  result.reserve(static_cast<std::size_t>(source.numPoints));
  for (int index = 0; index < source.numPoints; ++index) {
    result.push_back(Point{source.x[index], source.y[index]});
  }
  return result;
}

inline void directDiagnostic(DirectContext& context, std::string_view statement, std::size_t count = 1,
                             bool stored_in_def_extensions = false)
{
  if (count == 0)
    return;
  auto& diagnostic = context.diagnostics[std::string(statement)];
  diagnostic.occurrence_count += count;
  diagnostic.stored_in_def_extensions = stored_in_def_extensions;
}

template <typename Function>
int directGuardedCallback(defiUserData user_data, Function&& function) noexcept
{
  auto* context = static_cast<DirectContext*>(user_data);
  if (context == nullptr) {
    return 1;
  }
  try {
    function(*context);
    return 0;
  } catch (...) {
    try {
      throw;
    } catch (const std::exception& error) {
      std::fprintf(stderr, "[DEF import] direct callback failed: %s\n", error.what());
    } catch (...) {
      std::fprintf(stderr, "[DEF import] direct callback failed: unknown exception\n");
    }
    context->callback_failure = std::current_exception();
    return 1;
  }
}

inline TechRoutingLayerId directRoutingLayer(const DirectContext& context, std::string_view name, std::string_view field)
{
  const auto found = context.layers.find(std::string{name});
  if (found == context.layers.end() || !context.design.techRegistry().registry().all_of<TechRoutingLayer>(found->second.entity())) {
    throw std::runtime_error(std::string(field) + " references an unknown routing layer: " + std::string{name});
  }
  return TechRoutingLayerId{found->second.entity()};
}

int directViaCallback(LefDefParser::defrCallbackType_e type, LefDefParser::defiVia* source, defiUserData user_data) noexcept;
int directNdrCallback(LefDefParser::defrCallbackType_e type, LefDefParser::defiNonDefault* source, defiUserData user_data) noexcept;
int directComponentCallback(LefDefParser::defrCallbackType_e type, LefDefParser::defiComponent* source, defiUserData user_data) noexcept;
int directPinCallback(LefDefParser::defrCallbackType_e type, LefDefParser::defiPin* source, defiUserData user_data) noexcept;
int directNetCallback(LefDefParser::defrCallbackType_e type, LefDefParser::defiNet* source, defiUserData user_data) noexcept;
void directResolvePending(DirectContext& context);

}  // namespace eccdb::def_detail

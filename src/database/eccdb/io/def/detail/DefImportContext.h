#pragma once

// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences; Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

#include "def/DefDesignImporter.h"
#include "def/detail/DefPropertyNumber.h"
#include "def/detail/GzipDef.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <deque>
#include <exception>
#include <limits>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include <entt/container/dense_map.hpp>
#include <entt/container/dense_set.hpp>

#include "defiBlockage.hpp"
#include "defiComponent.hpp"
#include "defiFill.hpp"
#include "defiPinProp.hpp"
#include "defiProp.hpp"
#include "defiSlot.hpp"
#include "defiGroup.hpp"
#include "defiNet.hpp"
#include "defiNonDefault.hpp"
#include "defiPath.hpp"
#include "defiPinCap.hpp"
#include "defiRegion.hpp"
#include "defiRowTrack.hpp"
#include "defiVia.hpp"
#include "defrReader.hpp"
#include "antenna/AntennaService.h"
#include "tech/antenna/AntennaRuleTypes.h"
#include "design/constraint/model/ConstraintComponents.h"
#include "design/fill/model/FillComponents.h"
#include "design/floorplan/model/FloorplanComponents.h"
#include "design/global/model/DesignGlobalComponents.h"
#include "design/netlist/model/NetlistComponents.h"
#include "design/non_default_rule/component/NonDefaultRuleComponents.h"
#include "design/routing/component/RoutingComponents.h"
#include "design/routing/via/ViaComponents.h"
#include "def/detail/DefParserMutex.h"
#include "library/cell_master/model/CellMasterComponents.h"
#include "library/master_term/model/MasterTermComponents.h"
#include "library/site/model/SiteComponents.h"
#include "tech/layer/TechLayerTypes.h"
#include "tech/cut_layer/model/CutLayerComponents.h"
#include "tech/non_default_rule/model/NonDefaultRuleComponents.h"
#include "tech/routing_layer/model/RoutingLayerComponents.h"
#include "tech/via_master/model/ViaMasterComponents.h"
#include "tech/via_rule_generate/model/ViaRuleGenerateComponents.h"


namespace eccdb::def_detail {
using namespace LefDefParser;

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
  std::string def_version;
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
    DesignBlockTermId pin;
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

inline bool isPinConnection(std::string_view value)
{
  return value.size() == 3u && std::toupper(static_cast<unsigned char>(value[0])) == 'P'
         && std::toupper(static_cast<unsigned char>(value[1])) == 'I'
         && std::toupper(static_cast<unsigned char>(value[2])) == 'N';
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

inline uint32_t exactSizeUint32(std::size_t value, const char* field)
{
  if (value > std::numeric_limits<uint32_t>::max()) {
    throw std::runtime_error(std::string(field) + " exceeds uint32_t");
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
  if (value.empty()) return DesignPropertyType::kString;
  if (value.front() == '+') value.remove_prefix(1);
  double number = 0;
  if (!parsePropertyNumber(value, number)) return DesignPropertyType::kString;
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
    if (source.propIsNumber(i)) value = formatPropertyNumber(source.propNumber(i));
    properties.push_back({requiredText(source.propName(i), "PROPERTY name"), std::move(value), type});
  }
  return properties;
}

template <typename Source>
void storeProperties(DirectContext& context, DesignEntity entity, const Source& source)
{
  if (source.numProps() != 0) {
    context.design.designRegistry().registry().emplace_or_replace<DesignObjectProperties>(
        entity, DesignObjectProperties{readProperties(source)});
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

inline DesignAxis axis(const char* value)
{
  const auto name = upper(requiredText(value, "DEF axis"));
  if (name == "X") {
    return DesignAxis::kX;
  }
  if (name == "Y") {
    return DesignAxis::kY;
  }
  throw std::runtime_error("unsupported DEF axis: " + name);
}

inline DesignPlacementStatus componentPlacement(const defiComponent& source)
{
  if (source.isPlaced()) {
    return DesignPlacementStatus::kPlaced;
  }
  if (source.isFixed()) {
    return DesignPlacementStatus::kFixed;
  }
  if (source.isCover()) {
    return DesignPlacementStatus::kCover;
  }
  return DesignPlacementStatus::kUnplaced;
}

inline DesignPlacementStatus pinPlacement(const defiPin& source)
{
  if (source.isPlaced()) {
    return DesignPlacementStatus::kPlaced;
  }
  if (source.isFixed()) {
    return DesignPlacementStatus::kFixed;
  }
  if (source.isCover()) {
    return DesignPlacementStatus::kCover;
  }
  return DesignPlacementStatus::kUnplaced;
}

inline DesignPlacementStatus portPlacement(const defiPinPort& source)
{
  if (source.isPlaced()) {
    return DesignPlacementStatus::kPlaced;
  }
  if (source.isFixed()) {
    return DesignPlacementStatus::kFixed;
  }
  if (source.isCover()) {
    return DesignPlacementStatus::kCover;
  }
  return DesignPlacementStatus::kUnplaced;
}

inline DesignInstanceSource instanceSource(const char* value)
{
  const auto name = upper(requiredText(value, "COMPONENT SOURCE"));
  if (name == "NETLIST") {
    return DesignInstanceSource::kNetlist;
  }
  if (name == "DIST") {
    return DesignInstanceSource::kDist;
  }
  if (name == "USER") {
    return DesignInstanceSource::kUser;
  }
  if (name == "TIMING") {
    return DesignInstanceSource::kTiming;
  }
  throw std::runtime_error("unsupported COMPONENT SOURCE: " + name);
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

inline DesignBlockTermDirection pinDirection(const char* value)
{
  const auto name = upper(requiredText(value, "PIN DIRECTION"));
  if (name == "INPUT") {
    return DesignBlockTermDirection::kInput;
  }
  if (name == "OUTPUT") {
    return DesignBlockTermDirection::kOutput;
  }
  if (name == "INOUT") {
    return DesignBlockTermDirection::kInOut;
  }
  if (name == "FEEDTHRU") {
    return DesignBlockTermDirection::kFeedThru;
  }
  throw std::runtime_error("unsupported PIN DIRECTION: " + name);
}

inline DesignNetSource netSource(const char* value)
{
  const auto name = upper(requiredText(value, "NET SOURCE"));
  if (name == "NETLIST") {
    return DesignNetSource::kNetlist;
  }
  if (name == "DIST") {
    return DesignNetSource::kDist;
  }
  if (name == "USER") {
    return DesignNetSource::kUser;
  }
  if (name == "TIMING") {
    return DesignNetSource::kTiming;
  }
  if (name == "TEST") {
    return DesignNetSource::kTest;
  }
  throw std::runtime_error("unsupported NET SOURCE: " + name);
}

inline DesignNetPattern netPattern(const char* value)
{
  const auto name = upper(requiredText(value, "NET PATTERN"));
  if (name == "BALANCED") {
    return DesignNetPattern::kBalanced;
  }
  if (name == "STEINER") {
    return DesignNetPattern::kSteiner;
  }
  if (name == "TRUNK") {
    return DesignNetPattern::kTrunk;
  }
  if (name == "WIREDLOGIC") {
    return DesignNetPattern::kWiredLogic;
  }
  throw std::runtime_error("unsupported NET PATTERN: " + name);
}

inline DesignWireStatus wireStatus(const char* value)
{
  const auto name = upper(requiredText(value, "wire status"));
  if (name == "ROUTED") {
    return DesignWireStatus::kRouted;
  }
  if (name == "FIXED") {
    return DesignWireStatus::kFixed;
  }
  if (name == "COVER") {
    return DesignWireStatus::kCover;
  }
  if (name == "SHIELD") {
    return DesignWireStatus::kShield;
  }
  if (name == "NOSHIELD") {
    return DesignWireStatus::kNoShield;
  }
  throw std::runtime_error("unsupported wire status: " + name);
}

inline DesignRegionType regionType(const char* value)
{
  const auto name = upper(requiredText(value, "REGION TYPE"));
  if (name == "FENCE") {
    return DesignRegionType::kFence;
  }
  if (name == "GUIDE") {
    return DesignRegionType::kGuide;
  }
  throw std::runtime_error("unsupported REGION TYPE: " + name);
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

inline TechRoutingLayerId directRoutingLayer(const DirectContext& context, std::string_view name, std::string_view field);

inline void directDiagnostic(DirectContext& context, std::string_view statement, std::size_t count = 1,
                      bool stored_in_def_extensions = false)
{
  if (count == 0) return;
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

inline void setDirectInfo(DirectContext& context)
{
  if (!context.design_name.empty() && context.database_units_per_micron > 0) {
    context.design.globalStorage().setInfo(DesignInfo{.name = context.design_name,
                                                       .database_units_per_micron = context.database_units_per_micron,
                                                       .divider_character = context.divider_character,
                                                       .bus_bit_characters = context.bus_bit_characters});
  }
}

inline TechRoutingLayerId directRoutingLayer(const DirectContext& context, std::string_view name, std::string_view field)
{
  const auto found = context.layers.find(std::string{name});
  if (found == context.layers.end()
      || !context.design.techRegistry().registry().all_of<TechRoutingLayer>(found->second.entity())) {
    throw std::runtime_error(std::string(field) + " references an unknown routing layer: " + std::string{name});
  }
  return TechRoutingLayerId{found->second.entity()};
}

int directDesignCallback(LefDefParser::defrCallbackType_e type, const char* value, defiUserData user_data) noexcept;
int directVersionCallback(LefDefParser::defrCallbackType_e type, const char* value, defiUserData user_data) noexcept;
int directDividerCallback(LefDefParser::defrCallbackType_e type, const char* value, defiUserData user_data) noexcept;
int directBusBitCallback(LefDefParser::defrCallbackType_e type, const char* value, defiUserData user_data) noexcept;
int directUnitsCallback(LefDefParser::defrCallbackType_e type, double value, defiUserData user_data) noexcept;
int directDieAreaCallback(LefDefParser::defrCallbackType_e type, LefDefParser::defiBox* source, defiUserData user_data) noexcept;
int directRowCallback(LefDefParser::defrCallbackType_e type, LefDefParser::defiRow* source, defiUserData user_data) noexcept;
int directTrackCallback(LefDefParser::defrCallbackType_e type, LefDefParser::defiTrack* source, defiUserData user_data) noexcept;
int directGcellCallback(LefDefParser::defrCallbackType_e type, LefDefParser::defiGcellGrid* source, defiUserData user_data) noexcept;
int directViaCallback(LefDefParser::defrCallbackType_e type, LefDefParser::defiVia* source, defiUserData user_data) noexcept;
int directNdrCallback(LefDefParser::defrCallbackType_e type, LefDefParser::defiNonDefault* source, defiUserData user_data) noexcept;
int directComponentCallback(LefDefParser::defrCallbackType_e type, LefDefParser::defiComponent* source, defiUserData user_data) noexcept;
int directPinCallback(LefDefParser::defrCallbackType_e type, LefDefParser::defiPin* source, defiUserData user_data) noexcept;
int directNetCallback(LefDefParser::defrCallbackType_e type, LefDefParser::defiNet* source, defiUserData user_data) noexcept;
int directRegionCallback(LefDefParser::defrCallbackType_e type, LefDefParser::defiRegion* source, defiUserData user_data) noexcept;
int directGroupNameCallback(LefDefParser::defrCallbackType_e type, const char* value, defiUserData user_data) noexcept;
int directGroupMemberCallback(LefDefParser::defrCallbackType_e type, const char* value, defiUserData user_data) noexcept;
int directGroupCallback(LefDefParser::defrCallbackType_e type, LefDefParser::defiGroup* source, defiUserData user_data) noexcept;
int directBlockageCallback(LefDefParser::defrCallbackType_e type, LefDefParser::defiBlockage* source, defiUserData user_data) noexcept;
int directSlotCallback(LefDefParser::defrCallbackType_e type, LefDefParser::defiSlot* source, defiUserData user_data) noexcept;
int directFillCallback(LefDefParser::defrCallbackType_e type, LefDefParser::defiFill* source, defiUserData user_data) noexcept;
int directPropertyDefinitionCallback(LefDefParser::defrCallbackType_e type, LefDefParser::defiProp* source, defiUserData user_data) noexcept;
int directPinPropertyCallback(LefDefParser::defrCallbackType_e type, LefDefParser::defiPinProp* source, defiUserData user_data) noexcept;
void directResolvePending(DirectContext& context);

}  // namespace eccdb::def_detail

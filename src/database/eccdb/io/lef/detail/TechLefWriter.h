// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences;
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

#pragma once

#include <algorithm>
#include <cctype>
#include <ostream>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include "common/PlanarGeometry.h"
#include "lef/LefExportFormat.h"
#include "tech/TechStore.h"
#include "tech/antenna/AntennaRuleTypes.h"

namespace eccdb::lef_export_detail {

template <typename Integer>
[[nodiscard]] bool hasFlag(Integer flags, Integer flag) noexcept
{
  return (flags & flag) != 0;
}

[[nodiscard]] inline std::string upper(std::string_view value)
{
  std::string result(value);
  std::transform(result.begin(), result.end(), result.begin(),
                 [](unsigned char character) { return static_cast<char>(std::toupper(character)); });
  return result;
}

[[nodiscard]] inline bool hasProperty(const std::vector<TechProperty>& properties, std::string_view name)
{
  const auto expected = upper(name);
  return std::any_of(properties.begin(), properties.end(), [&](const TechProperty& property) { return upper(property.name) == expected; });
}

[[nodiscard]] inline const char* routingDirectionName(TechRoutingDirection direction)
{
  switch (direction) {
    case TechRoutingDirection::kHorizontal:
      return "HORIZONTAL";
    case TechRoutingDirection::kVertical:
      return "VERTICAL";
    case TechRoutingDirection::kDiag45:
      return "DIAG45";
    case TechRoutingDirection::kDiag135:
      return "DIAG135";
    case TechRoutingDirection::kUnknown:
      break;
  }
  throw std::invalid_argument("cannot export an unknown ROUTING direction");
}

[[nodiscard]] inline const char* cutSideName(CutLayerSide side)
{
  switch (side) {
    case CutLayerSide::kAbove:
      return "ABOVE";
    case CutLayerSide::kBelow:
      return "BELOW";
    case CutLayerSide::kUnknown:
      break;
  }
  throw std::invalid_argument("cannot export an unknown CUT enclosure side");
}

class TechLefWriter
{
 public:
  TechLefWriter(std::ostream& output, const TechStore& database, int32_t database_units_per_micron)
      : _output(output), _database(database), _database_units_per_micron(database_units_per_micron)
  {
  }
  void write();

 private:
  [[nodiscard]] std::string distance(int64_t value) const { return lef_export_detail::distance(value, _database_units_per_micron); }
  [[nodiscard]] std::string area(int64_t value) const { return lef_export_detail::area(value, _database_units_per_micron); }
  void writeUnits();
  void writeManufacturingGrid();
  void writeUseMinSpacing();
  void writeMaxViaStack();
  void writeLayers();
  void writeLayer(TechLayerId id);
  void writeViaRuleGenerates();
  void writeViaRuleGenerate(TechViaRuleGenerateId id);
  void writeViaGenerateRoutingClause(const TechViaRuleGenerateBottomLayer& layer);
  void writeViaGenerateRoutingClause(const TechViaRuleGenerateTopLayer& layer);
  void writeViaGenerateRoutingFields(uint32_t flags, TechRoutingDirection direction, int32_t enclosure_overhang1,
                                     int32_t enclosure_overhang2, int32_t min_width, int32_t max_width, int32_t overhang,
                                     int32_t metal_overhang);
  void writeViaMasters();
  void writeViaMaster(TechViaMasterId id);
  void writeViaDefinition(const TechViaMaster& master, const TechViaGeometry& geometry, const TechGeneratedViaMaster* generated);
  void writeGeneratedViaFormula(const TechViaGeometry& geometry, const TechGeneratedViaMaster& generated);
  void writeFixedViaGeometry(const TechViaGeometry& geometry);
  void writeViaGeometryLayer(std::string_view layer, const PlanarGeometry& geometry);
  void writeRect(Rect rect);
  void writePolygon(std::span<const Point> points);
  void writeViaRules();
  void writeOrdinaryViaRuleLayer(const TechViaRuleLowerLayer& layer);
  void writeOrdinaryViaRuleLayer(const TechViaRuleUpperLayer& layer);
  void writeNonDefaultRules();
  void writeNonDefaultRule(TechNonDefaultRuleId id);
  void writeNdrRoutingRule(const TechNdrRoutingRule& rule);
  void writeNdrViaDefinition(TechViaMasterId id);
  void writeLayerPrefix(const TechLayerInfo& info, std::string_view type);
  static const char* antennaValueName(AntennaMetric metric);
  static const char* antennaPwlName(AntennaMetric metric);
  void writeLayerAntenna(TechLayerId id);
  void writeRoutingLayer(TechRoutingLayerId id, const TechLayerInfo& info);
  void writeRoutingAxes(const TechRoutingLayer& layer);
  void writeRoutingScalars(const TechRoutingLayer& layer);
  void writeRoutingNativeRules(TechRoutingLayerId owner, const std::vector<TechProperty>& properties);
  void writeRoutingCurrentDensity(const TechRoutingCurrentDensityRule& rule);
  static bool isLef58Prl(const TechRoutingPrlSpacingTableRule& rule);
  void writeLef58PrlSpacingTable(const TechRoutingPrlSpacingTableRule& rule);
  void writePrlSpacingTable(const TechRoutingPrlSpacingTableRule& rule);
  void writeInfluenceSpacingTable(const TechRoutingInfluenceSpacingTableRule& rule);
  void writeTwoWidthsSpacingTable(const TechRoutingTwoWidthsSpacingTableRule& rule);
  void writeSynthesizedRoutingLef58Properties(TechRoutingLayerId owner, const std::vector<TechProperty>& properties);
  void writeEolSpacing(std::ostringstream& value, const TechRoutingLef58SpacingEolRule& rule) const;
  void writeCutLayer(TechCutLayerId id, const TechLayerInfo& info);
  void writeCutNativeRules(TechCutLayerId owner);
  void writeCutCurrentDensity(const TechCutCurrentDensityRule& rule);
  void writeAdditionalCutLef58Properties(TechCutLayerId owner, const std::vector<TechProperty>& properties);
  void writeSynthesizedCutLef58Properties(TechCutLayerId owner, const std::vector<TechProperty>& properties);
  void writeImplantLayer(TechImplantLayerId id, const TechLayerInfo& info);
  void writeMastersliceLayer(TechMastersliceLayerId id, const TechLayerInfo& info);
  void writeOverlapLayer(const TechLayerInfo& info);
  void writeLayerProperties(const TechLayerInfo& info, const std::vector<TechProperty>& properties);
  void writeStoredProperties(const std::vector<TechProperty>& properties);
  void writeProperty(std::string_view name, std::string_view value)
  {
    _output << "  PROPERTY " << name << ' ';
    lef_export_detail::writeQuoted(_output, value);
    _output << " ;\n";
  }
  [[nodiscard]] const std::string& layerName(TechLayerId id) const { return _database.layerInfo(id).name; }
  [[nodiscard]] const std::string& conductorLayerName(TechConductorLayerRef layer) const;
  void rejectUnimplementedNonDefaultRules() const;

  std::ostream& _output;
  const TechStore& _database;
  int32_t _database_units_per_micron;
};

}  // namespace eccdb::lef_export_detail

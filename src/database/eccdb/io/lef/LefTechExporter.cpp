// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences;
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

#include "lef/LefTechExporter.h"

#include <fstream>
#include <ostream>
#include <stdexcept>

#include "lef/detail/TechLefWriter.h"

namespace eccdb::lef_export_detail {

[[nodiscard]] static const char* routingDirectionName(RoutingDirection direction)
{
  switch (direction) {
    case RoutingDirection::kHorizontal:
      return "HORIZONTAL";
    case RoutingDirection::kVertical:
      return "VERTICAL";
    case RoutingDirection::kUnknown:
      break;
  }
  throw std::invalid_argument("cannot export an unknown VIARULE direction");
}

void TechLefWriter::write()
{
  rejectUnimplementedNonDefaultRules();

  _output << "VERSION 5.8 ;\n\n";
  writeUnits();
  writeUseMinSpacing();
  writeManufacturingGrid();
  writeLayers();
  writeViaRuleGenerates();
  writeViaMasters();
  writeViaRules();
  writeNonDefaultRules();
  writeMaxViaStack();
  _output << "END LIBRARY\n";
}

void TechLefWriter::writeUnits()
{
  const auto& units = _database.globalStorage().getUnits();
  _output << "UNITS\n";
  if (hasFlag(units.flags, TechGlobalUnitsFlag::kHasNanoseconds)) {
    _output << "  TIME NANOSECONDS " << units.nanoseconds << " ;\n";
  }
  if (hasFlag(units.flags, TechGlobalUnitsFlag::kHasPicofarads)) {
    _output << "  CAPACITANCE PICOFARADS " << units.picofarads << " ;\n";
  }
  if (hasFlag(units.flags, TechGlobalUnitsFlag::kHasOhms)) {
    _output << "  RESISTANCE OHMS " << units.ohms << " ;\n";
  }
  if (hasFlag(units.flags, TechGlobalUnitsFlag::kHasMilliwatts)) {
    _output << "  POWER MILLIWATTS " << units.milliwatts << " ;\n";
  }
  if (hasFlag(units.flags, TechGlobalUnitsFlag::kHasMilliamps)) {
    _output << "  CURRENT MILLIAMPS " << units.milliamps << " ;\n";
  }
  if (hasFlag(units.flags, TechGlobalUnitsFlag::kHasVolts)) {
    _output << "  VOLTAGE VOLTS " << units.volts << " ;\n";
  }
  _output << "  DATABASE MICRONS " << units.database_units_per_micron << " ;\n";
  if (hasFlag(units.flags, TechGlobalUnitsFlag::kHasMegahertz)) {
    _output << "  FREQUENCY MEGAHERTZ " << units.megahertz << " ;\n";
  }
  _output << "END UNITS\n\n";
}

void TechLefWriter::writeManufacturingGrid()
{
  if (!_database.globalStorage().hasManufacturingGrid()) {
    return;
  }
  _output << "MANUFACTURINGGRID " << distance(_database.globalStorage().getManufacturingGrid().value) << " ;\n\n";
}

void TechLefWriter::writeUseMinSpacing()
{
  const auto& globals = _database.globalStorage();
  if (globals.hasUseMinSpacingObs()) {
    _output << "USEMINSPACING OBS " << (globals.getUseMinSpacingObs() ? "ON" : "OFF") << " ;\n\n";
  }
}

void TechLefWriter::writeMaxViaStack()
{
  if (!_database.globalStorage().hasMaxViaStack()) {
    return;
  }
  const auto& stack = _database.globalStorage().getMaxViaStack();
  if (hasFlag(stack.flags, TechMaxViaStackFlag::kNoSingle)) {
    throw std::logic_error("TechMaxViaStack::kNoSingle has no direct LEF representation");
  }
  _output << "MAXVIASTACK " << stack.max_stack_count;
  if (hasFlag(stack.flags, TechMaxViaStackFlag::kHasRange)) {
    _output << " RANGE " << layerName(TechLayerId{stack.bottom_layer.entity()}) << ' ' << layerName(TechLayerId{stack.top_layer.entity()});
  }
  _output << " ;\n\n";
}

void TechLefWriter::writeViaRuleGenerates()
{
  auto rules = _database.viaRuleGenerateStorage().viaRuleGenerates();
  std::sort(rules.begin(), rules.end(), [&](TechViaRuleGenerateId lhs, TechViaRuleGenerateId rhs) {
    return _database.viaRuleGenerateStorage().viaRuleGenerate(lhs).name < _database.viaRuleGenerateStorage().viaRuleGenerate(rhs).name;
  });
  for (const auto id : rules) {
    writeViaRuleGenerate(id);
  }
}

void TechLefWriter::writeViaRuleGenerate(TechViaRuleGenerateId id)
{
  const auto& storage = _database.viaRuleGenerateStorage();
  const auto& rule = storage.viaRuleGenerate(id);
  const auto& bottom = storage.bottomLayer(id);
  const auto& cut = storage.cutLayer(id);
  const auto& top = storage.topLayer(id);
  _output << "VIARULE " << rule.name << " GENERATE";
  if (rule.isDefault()) {
    _output << " DEFAULT";
  }
  _output << "\n";
  writeViaGenerateRoutingClause(bottom);
  writeViaGenerateRoutingClause(top);
  _output << "  LAYER " << layerName(TechLayerId{cut.layer.entity()}) << " ;\n";
  if (hasFlag(cut.flags, TechViaRuleGenerateCutLayerFlag::kHasRect)) {
    writeRect(cut.cut_rect);
  }
  if (hasFlag(cut.flags, TechViaRuleGenerateCutLayerFlag::kHasSpacing)) {
    _output << "  SPACING " << distance(cut.spacing_x) << " BY " << distance(cut.spacing_y) << " ;\n";
  }
  if (hasFlag(cut.flags, TechViaRuleGenerateCutLayerFlag::kHasResistance)) {
    _output << "  RESISTANCE " << lef_export_detail::number(cut.resistance_per_cut) << " ;\n";
  }
  writeStoredProperties(rule.properties);
  _output << "END " << rule.name << "\n\n";
}

void TechLefWriter::writeViaGenerateRoutingClause(const TechViaRuleGenerateBottomLayer& layer)
{
  _output << "  LAYER " << conductorLayerName(layer.layer) << " ;\n";
  writeViaGenerateRoutingFields(layer.flags, layer.direction, layer.enclosure_overhang1, layer.enclosure_overhang2, layer.min_width,
                                layer.max_width, layer.overhang, layer.metal_overhang);
}

void TechLefWriter::writeViaGenerateRoutingClause(const TechViaRuleGenerateTopLayer& layer)
{
  _output << "  LAYER " << conductorLayerName(layer.layer) << " ;\n";
  writeViaGenerateRoutingFields(layer.flags, layer.direction, layer.enclosure_overhang1, layer.enclosure_overhang2, layer.min_width,
                                layer.max_width, layer.overhang, layer.metal_overhang);
}

void TechLefWriter::writeViaGenerateRoutingFields(uint32_t flags, TechRoutingDirection direction, int32_t enclosure_overhang1,
                                                  int32_t enclosure_overhang2, int32_t min_width, int32_t max_width, int32_t overhang,
                                                  int32_t metal_overhang)
{
  if (hasFlag(flags, TechViaRuleGenerateRoutingLayerFlag::kHasDirection)) {
    _output << "  DIRECTION " << routingDirectionName(direction) << " ;\n";
  }
  if (hasFlag(flags, TechViaRuleGenerateRoutingLayerFlag::kHasEnclosure)) {
    _output << "  ENCLOSURE " << distance(enclosure_overhang1) << ' ' << distance(enclosure_overhang2) << " ;\n";
  }
  if (hasFlag(flags, TechViaRuleGenerateRoutingLayerFlag::kHasWidth)) {
    _output << "  WIDTH " << distance(min_width) << " TO " << distance(max_width) << " ;\n";
  }
  if (hasFlag(flags, TechViaRuleGenerateRoutingLayerFlag::kHasOverhang)) {
    _output << "  OVERHANG " << distance(overhang) << " ;\n";
  }
  if (hasFlag(flags, TechViaRuleGenerateRoutingLayerFlag::kHasMetalOverhang)) {
    _output << "  METALOVERHANG " << distance(metal_overhang) << " ;\n";
  }
}

void TechLefWriter::writeViaMasters()
{
  const auto& storage = _database.viaMasterStorage();
  auto fixed = storage.fixedViaMasters();
  auto generated = storage.generatedViaMasters();
  const auto compare = [&](TechViaMasterId lhs, TechViaMasterId rhs) { return storage.viaMaster(lhs).name < storage.viaMaster(rhs).name; };
  std::sort(fixed.begin(), fixed.end(), compare);
  std::sort(generated.begin(), generated.end(), compare);
  for (const auto id : fixed) {
    writeViaMaster(id);
  }
  for (const auto id : generated) {
    writeViaMaster(id);
  }
}

void TechLefWriter::writeViaMaster(TechViaMasterId id)
{
  const auto& storage = _database.viaMasterStorage();
  const auto& master = storage.viaMaster(id);
  _output << "VIA " << master.name;
  if (hasFlag(master.flags, TechViaMasterFlag::kDefault)) {
    _output << " DEFAULT";
  }
  _output << "\n";
  writeViaDefinition(master, storage.geometry(id), storage.hasGeneratedViaMaster(id) ? &storage.generatedViaMaster(id) : nullptr);
}

void TechLefWriter::writeViaDefinition(const TechViaMaster& master, const TechViaGeometry& geometry,
                                       const TechGeneratedViaMaster* generated)
{
  if (hasFlag(master.flags, TechViaMasterFlag::kTopOfStackOnly)) {
    _output << "  TOPOFSTACKONLY ;\n";
  }
  if (hasFlag(master.flags, TechViaMasterFlag::kHasResistance)) {
    _output << "  RESISTANCE " << lef_export_detail::number(master.resistance) << " ;\n";
  }
  if (generated != nullptr) {
    writeGeneratedViaFormula(geometry, *generated);
  } else {
    writeFixedViaGeometry(geometry);
  }
  writeStoredProperties(master.properties);
  _output << "END " << master.name << "\n\n";
}

void TechLefWriter::writeGeneratedViaFormula(const TechViaGeometry& geometry, const TechGeneratedViaMaster& generated)
{
  if (!generated.via_rule_generate) {
    throw std::logic_error("generated VIA has no VIARULE GENERATE reference");
  }
  const auto& rule = _database.viaRuleGenerateStorage().viaRuleGenerate(generated.via_rule_generate);
  _output << "  VIARULE " << rule.name << " ;\n";
  _output << "  CUTSIZE " << distance(generated.cut_size_x) << ' ' << distance(generated.cut_size_y) << " ;\n";
  _output << "  LAYERS " << conductorLayerName(geometry.bottom_layer) << ' ' << layerName(TechLayerId{geometry.cut_layer.entity()}) << ' '
          << conductorLayerName(geometry.top_layer) << " ;\n";
  _output << "  CUTSPACING " << distance(generated.cut_spacing_x) << ' ' << distance(generated.cut_spacing_y) << " ;\n";
  _output << "  ENCLOSURE " << distance(generated.bottom_enclosure_x) << ' ' << distance(generated.bottom_enclosure_y) << ' '
          << distance(generated.top_enclosure_x) << ' ' << distance(generated.top_enclosure_y) << " ;\n";
  if (hasFlag(generated.flags, TechGeneratedViaMasterFlag::kHasRowCol)) {
    _output << "  ROWCOL " << generated.row_count << ' ' << generated.column_count << " ;\n";
  }
  if (hasFlag(generated.flags, TechGeneratedViaMasterFlag::kHasOrigin)) {
    _output << "  ORIGIN " << distance(generated.origin_x) << ' ' << distance(generated.origin_y) << " ;\n";
  }
  if (hasFlag(generated.flags, TechGeneratedViaMasterFlag::kHasOffset)) {
    _output << "  OFFSET " << distance(generated.bottom_offset_x) << ' ' << distance(generated.bottom_offset_y) << ' '
            << distance(generated.top_offset_x) << ' ' << distance(generated.top_offset_y) << " ;\n";
  }
  if (hasFlag(generated.flags, TechGeneratedViaMasterFlag::kHasPattern)) {
    if (generated.pattern.empty()) {
      throw std::logic_error("generated VIA PATTERN flag has no pattern");
    }
    _output << "  PATTERN " << generated.pattern << " ;\n";
  }
}

void TechLefWriter::writeFixedViaGeometry(const TechViaGeometry& geometry)
{
  writeViaGeometryLayer(conductorLayerName(geometry.bottom_layer), geometry.bottom_geometry);
  writeViaGeometryLayer(layerName(TechLayerId{geometry.cut_layer.entity()}), geometry.cut_geometry);
  writeViaGeometryLayer(conductorLayerName(geometry.top_layer), geometry.top_geometry);
}

void TechLefWriter::writeViaGeometryLayer(std::string_view layer, std::span<const GeometryShapeId> geometry)
{
  _output << "  LAYER " << layer << " ;\n";
  const auto& storage = _database.geometryStorage();
  for (const auto shape : geometry) {
    const auto kind = storage.geometryRegistry().shape(shape).kind;
    if (kind == GeometryShapeKind::kRectangle) {
      writeRect(storage.rectangle(shape).rectangle);
    } else if (kind == GeometryShapeKind::kPolygon) {
      writePolygon(storage.polygonPoints(shape));
    }
  }
}

void TechLefWriter::writeRect(Rect rect)
{
  _output << "  RECT " << distance(rect.ll_x) << ' ' << distance(rect.ll_y) << ' ' << distance(rect.ur_x) << ' ' << distance(rect.ur_y)
          << " ;\n";
}

void TechLefWriter::writePolygon(std::span<const Point> points)
{
  if (points.size() < 3u) {
    throw std::logic_error("VIA polygon has fewer than three points");
  }
  _output << "  POLYGON";
  for (const auto point : points) {
    _output << ' ' << distance(point.x) << ' ' << distance(point.y);
  }
  _output << " ;\n";
}

void TechLefWriter::writeViaRules()
{
  auto rules = _database.viaRuleStorage().viaRules();
  std::sort(rules.begin(), rules.end(), [&](TechViaRuleId lhs, TechViaRuleId rhs) {
    return _database.viaRuleStorage().viaRule(lhs).name < _database.viaRuleStorage().viaRule(rhs).name;
  });
  for (const auto id : rules) {
    const auto& storage = _database.viaRuleStorage();
    const auto& rule = storage.viaRule(id);
    _output << "VIARULE " << rule.name << "\n";
    writeOrdinaryViaRuleLayer(storage.lowerLayer(id));
    writeOrdinaryViaRuleLayer(storage.upperLayer(id));
    for (const auto via : storage.candidates(id)) {
      _output << "  VIA " << _database.viaMasterStorage().viaMaster(via).name << " ;\n";
    }
    for (const auto& property : storage.properties(id)) {
      writeProperty(property.name, property.value);
    }
    _output << "END " << rule.name << "\n\n";
  }
}

void TechLefWriter::writeOrdinaryViaRuleLayer(const TechViaRuleLowerLayer& layer)
{
  _output << "  LAYER " << layerName(TechLayerId{layer.layer.entity()}) << " ;\n";
  _output << "  DIRECTION " << routingDirectionName(layer.direction) << " ;\n";
  if (hasFlag(layer.flags, TechViaRuleLayerFlag::kHasWidth)) {
    _output << "  WIDTH " << distance(layer.min_width) << " TO " << distance(layer.max_width) << " ;\n";
  }
}

void TechLefWriter::writeOrdinaryViaRuleLayer(const TechViaRuleUpperLayer& layer)
{
  _output << "  LAYER " << layerName(TechLayerId{layer.layer.entity()}) << " ;\n";
  _output << "  DIRECTION " << routingDirectionName(layer.direction) << " ;\n";
  if (hasFlag(layer.flags, TechViaRuleLayerFlag::kHasWidth)) {
    _output << "  WIDTH " << distance(layer.min_width) << " TO " << distance(layer.max_width) << " ;\n";
  }
}

void TechLefWriter::writeNonDefaultRules()
{
  const auto& storage = _database.nonDefaultRuleStorage();
  auto rules = storage.nonDefaultRules();
  std::sort(rules.begin(), rules.end(), [&](TechNonDefaultRuleId lhs, TechNonDefaultRuleId rhs) {
    return storage.nonDefaultRule(lhs).name < storage.nonDefaultRule(rhs).name;
  });
  for (const auto id : rules) {
    writeNonDefaultRule(id);
  }
}

void TechLefWriter::writeNonDefaultRule(TechNonDefaultRuleId id)
{
  const auto& storage = _database.nonDefaultRuleStorage();
  const auto& rule = storage.nonDefaultRule(id);
  _output << "NONDEFAULTRULE " << rule.name << "\n";
  if (rule.isHardSpacing()) {
    _output << "  HARDSPACING ;\n";
  }

  for (const auto& routing_rule : storage.routingRules(id)) {
    writeNdrRoutingRule(routing_rule);
  }
  for (const auto via : storage.viaDefinitions(id)) {
    writeNdrViaDefinition(via);
  }
  for (const auto use_via : storage.useVias(id)) {
    _output << "  USEVIA " << _database.viaMasterStorage().viaMaster(use_via).name << " ;\n";
  }
  for (const auto use_via_rule : storage.useViaRules(id)) {
    _output << "  USEVIARULE " << _database.viaRuleGenerateStorage().viaRuleGenerate(use_via_rule).name << " ;\n";
  }
  for (const auto& cut_rule : storage.minCutsRules(id)) {
    _output << "  MINCUTS " << layerName(TechLayerId{cut_rule.layer.entity()}) << ' ' << cut_rule.cut_count << " ;\n";
  }
  for (const auto& property : storage.properties(id)) {
    writeProperty(property.name, property.value);
  }
  _output << "END " << rule.name << "\n\n";
}

void TechLefWriter::writeNdrRoutingRule(const TechNdrRoutingRule& rule)
{
  const auto layer = layerName(TechLayerId{rule.layer.entity()});
  _output << "  LAYER " << layer << "\n";
  _output << "    WIDTH " << distance(rule.width) << " ;\n";
  if (hasFlag(rule.flags, TechNdrRoutingRuleFlag::kHasDiagWidth)) {
    _output << "    DIAGWIDTH " << distance(rule.diag_width) << " ;\n";
  }
  if (hasFlag(rule.flags, TechNdrRoutingRuleFlag::kHasSpacing)) {
    _output << "    SPACING " << distance(rule.spacing) << " ;\n";
  }
  if (hasFlag(rule.flags, TechNdrRoutingRuleFlag::kHasWireExtension)) {
    _output << "    WIREEXTENSION " << distance(rule.wire_extension) << " ;\n";
  }
  if (hasFlag(rule.flags, TechNdrRoutingRuleFlag::kHasResistance)) {
    _output << "    RESISTANCE RPERSQ " << lef_export_detail::number(rule.resistance) << " ;\n";
  }
  if (hasFlag(rule.flags, TechNdrRoutingRuleFlag::kHasCapacitance)) {
    _output << "    CAPACITANCE CPERSQDIST " << lef_export_detail::number(rule.capacitance) << " ;\n";
  }
  if (hasFlag(rule.flags, TechNdrRoutingRuleFlag::kHasEdgeCapacitance)) {
    _output << "    EDGECAPACITANCE " << lef_export_detail::number(rule.edge_capacitance) << " ;\n";
  }
  _output << "  END " << layer << "\n";
}

void TechLefWriter::writeNdrViaDefinition(TechViaMasterId id)
{
  const auto& storage = _database.nonDefaultRuleStorage();
  const auto& master = storage.viaDefinition(id);
  _output << "  VIA " << master.name;
  if (hasFlag(master.flags, TechViaMasterFlag::kDefault)) {
    _output << " DEFAULT";
  }
  _output << "\n";
  writeViaDefinition(master, storage.viaDefinitionGeometry(id), storage.generatedViaDefinition(id));
}

[[nodiscard]] const std::string& TechLefWriter::conductorLayerName(TechConductorLayerRef layer) const
{
  if (!layer) {
    throw std::logic_error("VIA geometry has no conductor layer");
  }
  const auto& registry = _database.techRegistry().registry();
  switch (layer.kind) {
    case TechConductorLayerKind::kRouting:
      if (!registry.all_of<TechRoutingLayer>(layer.entity)) {
        throw std::logic_error("VIA routing conductor reference has the wrong layer type");
      }
      break;
    case TechConductorLayerKind::kMasterslice:
      if (!registry.all_of<TechMastersliceLayer>(layer.entity)) {
        throw std::logic_error("VIA masterslice conductor reference has the wrong layer type");
      }
      break;
    case TechConductorLayerKind::kNone:
      throw std::logic_error("VIA geometry has no conductor layer type");
  }
  return layerName(layer.layer());
}

void TechLefWriter::rejectUnimplementedNonDefaultRules() const
{
  const auto& storage = _database.nonDefaultRuleStorage();
  for (const auto id : storage.nonDefaultRules()) {
    if (!storage.sameNetSpacingRules(id).empty()) {
      throw std::logic_error("LEF 5.8 canonical export cannot preserve obsolete NONDEFAULTRULE SAMENET spacing");
    }
    for (const auto& routing_rule : storage.routingRules(id)) {
      const auto flags = routing_rule.flags;
      if (hasFlag(flags, TechNdrRoutingRuleFlag::kHasResistance) || hasFlag(flags, TechNdrRoutingRuleFlag::kHasCapacitance)
          || hasFlag(flags, TechNdrRoutingRuleFlag::kHasEdgeCapacitance)) {
        throw std::logic_error("LEF 5.8 canonical export cannot preserve obsolete NONDEFAULTRULE electrical fields");
      }
    }
  }
}

[[nodiscard]] int32_t requireDatabaseUnits(const TechStore& database)
{
  if (!database.globalStorage().hasUnits()) {
    throw std::logic_error("LEF export requires UNITS DATABASE MICRONS");
  }
  const auto& units = database.globalStorage().getUnits();
  if (!hasFlag(units.flags, TechGlobalUnitsFlag::kHasDatabaseUnitsPerMicron) || units.database_units_per_micron <= 0) {
    throw std::logic_error("LEF export requires UNITS DATABASE MICRONS");
  }
  return units.database_units_per_micron;
}

}  // namespace eccdb::lef_export_detail

namespace eccdb {

void LefTechExporter::write(std::ostream& output, const TechStore& database)
{
  lef_export_detail::TechLefWriter{output, database, lef_export_detail::requireDatabaseUnits(database)}.write();
  if (!output) {
    throw std::runtime_error("failed to write canonical technology LEF");
  }
}

void LefTechExporter::write(const std::filesystem::path& path, const TechStore& database)
{
  std::ofstream output(path);
  if (!output) {
    throw std::runtime_error("cannot open LEF export file: " + path.string());
  }
  write(output, database);
}

}  // namespace eccdb

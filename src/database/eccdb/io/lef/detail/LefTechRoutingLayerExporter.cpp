// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences;
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

#include <ostream>
#include <sstream>
#include <stdexcept>

#include "lef/detail/TechLefWriter.h"

namespace eccdb::lef_export_detail {

namespace {

[[nodiscard]] const char* routingMinStepTypeName(TechRoutingMinStepType type)
{
  switch (type) {
    case TechRoutingMinStepType::kInsideCorner:
      return "INSIDECORNER";
    case TechRoutingMinStepType::kOutsideCorner:
      return "OUTSIDECORNER";
    case TechRoutingMinStepType::kStep:
      return "STEP";
    case TechRoutingMinStepType::kNone:
      break;
  }
  throw std::invalid_argument("MINSTEP has no type");
}

[[nodiscard]] const char* routingMinimumCutOrientName(TechRoutingMinimumCutOrient orient)
{
  switch (orient) {
    case TechRoutingMinimumCutOrient::kFromAbove:
      return "FROMABOVE";
    case TechRoutingMinimumCutOrient::kFromBelow:
      return "FROMBELOW";
    case TechRoutingMinimumCutOrient::kNone:
      break;
  }
  throw std::invalid_argument("MINIMUMCUT has no orientation");
}

[[nodiscard]] const char* routingCurrentDensityTypeName(TechRoutingCurrentDensityType type)
{
  switch (type) {
    case TechRoutingCurrentDensityType::kPeak:
      return "PEAK";
    case TechRoutingCurrentDensityType::kAverage:
      return "AVERAGE";
    case TechRoutingCurrentDensityType::kRms:
      return "RMS";
    case TechRoutingCurrentDensityType::kUnknown:
      break;
  }
  throw std::invalid_argument("current-density rule has no type");
}

}  // namespace

void TechLefWriter::writeRoutingLayer(TechRoutingLayerId id, const TechLayerInfo& info)
{
  const auto& storage = _database.routingLayerStorage();
  const auto& layer = storage.routingLayer(id);
  const auto& properties = _database.layerProperties(TechLayerId{id.entity()});
  writeLayerPrefix(info, "ROUTING");

  if (layer.direction != TechRoutingDirection::kUnknown) {
    _output << "  DIRECTION " << routingDirectionName(layer.direction) << " ;\n";
  }
  writeRoutingAxes(layer);
  writeRoutingScalars(layer);
  writeRoutingNativeRules(id, properties);
  writeLayerAntenna(TechLayerId{id.entity()});
  writeSynthesizedRoutingLef58Properties(id, properties);
  writeLayerProperties(info, properties);
}

void TechLefWriter::writeRoutingAxes(const TechRoutingLayer& layer)
{
  if (layer.pitch_form == TechRoutingAxisValueForm::kBothXY) {
    _output << "  PITCH " << distance(layer.pitch_x) << " ;\n";
  } else if (layer.pitch_form == TechRoutingAxisValueForm::kSeparateXY) {
    _output << "  PITCH " << distance(layer.pitch_x) << ' ' << distance(layer.pitch_y) << " ;\n";
  }

  if (layer.offset_form == TechRoutingAxisValueForm::kBothXY) {
    _output << "  OFFSET " << distance(layer.offset_x) << " ;\n";
  } else if (layer.offset_form == TechRoutingAxisValueForm::kSeparateXY) {
    _output << "  OFFSET " << distance(layer.offset_x) << ' ' << distance(layer.offset_y) << " ;\n";
  }
}

void TechLefWriter::writeRoutingScalars(const TechRoutingLayer& layer)
{
  if (hasFlag(layer.flags, TechRoutingLayerFlag::kHasWidth)) {
    _output << "  WIDTH " << distance(layer.width) << " ;\n";
  }
  if (hasFlag(layer.flags, TechRoutingLayerFlag::kHasMinWidth)) {
    _output << "  MINWIDTH " << distance(layer.min_width) << " ;\n";
  }
  if (hasFlag(layer.flags, TechRoutingLayerFlag::kHasMaxWidth)) {
    _output << "  MAXWIDTH " << distance(layer.max_width) << " ;\n";
  }
  if (hasFlag(layer.flags, TechRoutingLayerFlag::kHasDiagWidth)) {
    _output << "  DIAGWIDTH " << distance(layer.diag_width) << " ;\n";
  }
  if (hasFlag(layer.flags, TechRoutingLayerFlag::kHasDiagSpacing)) {
    _output << "  DIAGSPACING " << distance(layer.diag_spacing) << " ;\n";
  }
  if (hasFlag(layer.flags, TechRoutingLayerFlag::kHasWireExtension)) {
    _output << "  WIREEXTENSION " << distance(layer.wire_extension) << " ;\n";
  }
  if (hasFlag(layer.flags, TechRoutingLayerFlag::kHasThickness)) {
    _output << "  THICKNESS " << distance(layer.thickness) << " ;\n";
  }
  if (hasFlag(layer.flags, TechRoutingLayerFlag::kHasHeight)) {
    _output << "  HEIGHT " << distance(layer.height) << " ;\n";
  }
  if (hasFlag(layer.flags, TechRoutingLayerFlag::kHasShrinkage)) {
    _output << "  SHRINKAGE " << distance(layer.shrinkage) << " ;\n";
  }
  if (hasFlag(layer.flags, TechRoutingLayerFlag::kHasCapMultiplier)) {
    _output << "  CAPMULTIPLIER " << lef_export_detail::number(layer.cap_multiplier) << " ;\n";
  }
  if (hasFlag(layer.flags, TechRoutingLayerFlag::kHasFillActiveSpacing)) {
    _output << "  FILLACTIVESPACING " << distance(layer.fill_active_spacing) << " ;\n";
  }
  if (hasFlag(layer.flags, TechRoutingLayerFlag::kHasArea)) {
    _output << "  AREA " << area(layer.area) << " ;\n";
  }
  if (hasFlag(layer.flags, TechRoutingLayerFlag::kHasResistance)) {
    _output << "  RESISTANCE RPERSQ " << lef_export_detail::number(layer.resistance) << " ;\n";
  }
  if (hasFlag(layer.flags, TechRoutingLayerFlag::kHasCapacitance)) {
    _output << "  CAPACITANCE CPERSQDIST " << lef_export_detail::number(layer.capacitance) << " ;\n";
  }
  if (hasFlag(layer.flags, TechRoutingLayerFlag::kHasEdgeCapacitance)) {
    _output << "  EDGECAPACITANCE " << lef_export_detail::number(layer.edge_capacitance) << " ;\n";
  }
  if (hasFlag(layer.flags, TechRoutingLayerFlag::kHasMinDensity)) {
    _output << "  MINIMUMDENSITY " << lef_export_detail::number(layer.min_density) << " ;\n";
  }
  if (hasFlag(layer.flags, TechRoutingLayerFlag::kHasMaxDensity)) {
    _output << "  MAXIMUMDENSITY " << lef_export_detail::number(layer.max_density) << " ;\n";
  }
  if (hasFlag(layer.flags, TechRoutingLayerFlag::kHasDensityCheckWindow)) {
    _output << "  DENSITYCHECKWINDOW " << distance(layer.density_check_length) << ' ' << distance(layer.density_check_width) << " ;\n";
  }
  if (hasFlag(layer.flags, TechRoutingLayerFlag::kHasDensityCheckStep)) {
    _output << "  DENSITYCHECKSTEP " << distance(layer.density_check_step) << " ;\n";
  }
  if (hasFlag(layer.flags, TechRoutingLayerFlag::kHasProtrusion)) {
    _output << "  PROTRUSIONWIDTH " << distance(layer.protrusion_width1) << " LENGTH " << distance(layer.protrusion_length)
            << " WIDTH " << distance(layer.protrusion_width2) << " ;\n";
  }

  constexpr uint64_t unsupported
      = TechRoutingLayerFlag::kHasDensity | TechRoutingLayerFlag::kHasMinCut | TechRoutingLayerFlag::kHasPowerSegmentWidth;
  if (hasFlag(layer.flags, unsupported)) {
    throw std::logic_error("ROUTING scalar field is not representable by the canonical LEF exporter yet");
  }
}

void TechLefWriter::writeRoutingNativeRules(TechRoutingLayerId owner, const std::vector<TechProperty>& properties)
{
  const auto& storage = _database.routingLayerStorage();
  const auto notch_ids = storage.spacingNotchLengthRules(owner);
  for (const auto id : storage.spacingRules(owner)) {
    const auto& rule = storage.rule(id);
    _output << "  SPACING " << distance(rule.min_spacing);
    if (rule.type == TechRoutingSpacingType::kRange) {
      _output << " RANGE " << distance(rule.min_width) << ' ' << distance(rule.max_width);
    }
    _output << " ;\n";
  }
  for (const auto id : storage.endOfLineSpacingRules(owner)) {
    const auto& rule = storage.rule(id);
    _output << "  SPACING " << distance(rule.min_spacing) << " ENDOFLINE " << distance(rule.eol_width) << " WITHIN "
            << distance(rule.eol_within);
    if (hasFlag(rule.flags, TechRoutingEndOfLineSpacingRuleFlag::kHasParallelEdge)) {
      _output << " PARALLELEDGE " << distance(rule.parallel_space) << " WITHIN " << distance(rule.parallel_within);
      if (hasFlag(rule.flags, TechRoutingEndOfLineSpacingRuleFlag::kTwoEdges)) {
        _output << " TWOEDGES";
      }
    }
    _output << " ;\n";
  }
  for (const auto id : notch_ids) {
    const auto& rule = storage.rule(id);
    _output << "  SPACING " << distance(rule.min_spacing) << " NOTCHLENGTH " << distance(rule.notch_length) << " ;\n";
  }
  for (const auto id : storage.minEncloseAreaRules(owner)) {
    const auto& rule = storage.rule(id);
    _output << "  MINENCLOSEDAREA " << area(rule.area);
    if (rule.width >= 0) {
      _output << " WIDTH " << distance(rule.width);
    }
    _output << " ;\n";
  }
  for (const auto id : storage.minStepRules(owner)) {
    const auto& rule = storage.rule(id);
    _output << "  MINSTEP " << distance(rule.min_step_length);
    if (rule.type != TechRoutingMinStepType::kNone) {
      _output << ' ' << routingMinStepTypeName(rule.type);
    }
    if (hasFlag(rule.flags, TechRoutingMinStepRuleFlag::kHasMaxLengthSum)) {
      _output << " LENGTHSUM " << distance(rule.max_length_sum);
    }
    if (hasFlag(rule.flags, TechRoutingMinStepRuleFlag::kHasMaxEdges)) {
      _output << " MAXEDGES " << rule.max_edges;
    }
    _output << " ;\n";
  }
  for (const auto id : storage.minimumCutRules(owner)) {
    const auto& rule = storage.rule(id);
    _output << "  MINIMUMCUT " << rule.num_cuts << " WIDTH " << distance(rule.width);
    if (hasFlag(rule.flags, TechRoutingMinimumCutRuleFlag::kHasWithinCutDistance)) {
      _output << " WITHIN " << distance(rule.within_cut_distance);
    }
    if (rule.orient != TechRoutingMinimumCutOrient::kNone) {
      _output << ' ' << routingMinimumCutOrientName(rule.orient);
    }
    if (hasFlag(rule.flags, TechRoutingMinimumCutRuleFlag::kHasLength)) {
      _output << " LENGTH " << distance(rule.length) << " WITHIN " << distance(rule.length_distance);
    }
    _output << " ;\n";
  }
  const auto prl = storage.prlSpacingTableRules(owner);
  const auto preserved_prl = std::ranges::count_if(properties, [](const TechProperty& property) {
    return property.name == "LEF58_SPACINGTABLE" && property.value.find("PARALLELRUNLENGTH") != std::string::npos;
  });
  const auto extended_prl = std::ranges::count_if(prl, [&](auto id) { return isLef58Prl(storage.rule(id)); });
  if (preserved_prl != 0 && std::cmp_not_equal(preserved_prl, prl.size()) && preserved_prl != extended_prl && !prl.empty()) {
    throw std::logic_error("cannot distinguish native and LEF58 SPACINGTABLE rows on one ROUTING layer");
  }
  if (std::cmp_not_equal(preserved_prl, prl.size())) {
    for (const auto id : prl) {
      const auto& rule = storage.rule(id);
      if (!isLef58Prl(rule)) {
        writePrlSpacingTable(rule);
      }
    }
  }
  for (const auto id : storage.influenceSpacingTableRules(owner)) {
    writeInfluenceSpacingTable(storage.rule(id));
  }
  for (const auto id : storage.twoWidthsSpacingTableRules(owner)) {
    writeTwoWidthsSpacingTable(storage.rule(id));
  }
  for (const auto id : storage.currentDensityRules(owner)) {
    writeRoutingCurrentDensity(storage.rule(id));
  }
  if (preserved_prl == 0) {
    for (const auto id : prl) {
      const auto& rule = storage.rule(id);
      if (isLef58Prl(rule)) {
        writeLef58PrlSpacingTable(rule);
      }
    }
  }
}

void TechLefWriter::writeRoutingCurrentDensity(const TechRoutingCurrentDensityRule& rule)
{
  _output << "  " << (rule.signal == TechRoutingCurrentDensitySignal::kAc ? "ACCURRENTDENSITY" : "DCCURRENTDENSITY") << ' '
          << routingCurrentDensityTypeName(rule.type);
  if (rule.signal == TechRoutingCurrentDensitySignal::kDc && rule.type != TechRoutingCurrentDensityType::kAverage) {
    throw std::logic_error("DCCURRENTDENSITY requires AVERAGE type");
  }
  if (hasFlag(rule.flags, TechRoutingCurrentDensityRuleFlag::kHasScalar)) {
    _output << ' ' << lef_export_detail::number(rule.scalar) << " ;\n";
    return;
  }
  _output << "\n";
  if (!rule.frequencies.empty()) {
    _output << "    FREQUENCY";
    for (const auto frequency : rule.frequencies) {
      _output << ' ' << lef_export_detail::number(frequency);
    }
    _output << " ;\n";
  }
  if (!rule.widths.empty()) {
    _output << "    WIDTH";
    for (const auto width : rule.widths) {
      _output << ' ' << distance(width);
    }
    _output << " ;\n";
  }
  if (rule.table_entries.empty()) {
    throw std::logic_error("ROUTING CURRENTDENSITY table has no entries");
  }
  _output << "    TABLEENTRIES";
  for (const auto entry : rule.table_entries) {
    _output << ' ' << lef_export_detail::number(entry);
  }
  _output << " ;\n";
}

bool TechLefWriter::isLef58Prl(const TechRoutingPrlSpacingTableRule& rule)
{
  return (rule.flags & ~TechRoutingPrlSpacingTableRuleFlag::kNonIncreasingWidths) != 0u || !rule.except_withins.empty()
         || !rule.influences.empty();
}

void TechLefWriter::writeLef58PrlSpacingTable(const TechRoutingPrlSpacingTableRule& rule)
{
  using namespace TechRoutingPrlSpacingTableRuleFlag;
  std::ostringstream value;
  value << "SPACINGTABLE PARALLELRUNLENGTH";
  if (hasFlag(rule.flags, kWrongDirection))
    value << " WRONGDIRECTION";
  if (hasFlag(rule.flags, kSameMask))
    value << " SAMEMASK";
  if (hasFlag(rule.flags, kExceptEol) || hasFlag(rule.flags, kHasEolWidth))
    value << " EXCEPTEOL " << distance(rule.eol_width);
  for (const auto length : rule.parallel_run_lengths)
    value << ' ' << distance(length);
  const auto columns = rule.parallel_run_lengths.size();
  for (size_t row = 0; row < rule.widths.size(); ++row) {
    value << " WIDTH " << distance(rule.widths[row]);
    const auto exception = std::ranges::find(rule.except_withins, row, &TechRoutingPrlSpacingTableExceptWithin::width_index);
    if (exception != rule.except_withins.end()) {
      value << " EXCEPTWITHIN " << distance(exception->low) << ' ' << distance(exception->high);
    }
    for (size_t column = 0; column < columns; ++column) {
      value << ' ' << distance(rule.cells[row * columns + column]);
    }
  }
  if (!rule.influences.empty()) {
    value << " SPACINGTABLE INFLUENCE";
    for (const auto& entry : rule.influences) {
      value << " WIDTH " << distance(entry.width) << " WITHIN " << distance(entry.within) << " SPACING " << distance(entry.spacing);
    }
    value << " ;";
  }
  writeProperty("LEF58_SPACINGTABLE", value.str() + " ;");
}

void TechLefWriter::writePrlSpacingTable(const TechRoutingPrlSpacingTableRule& rule)
{
  _output << "  SPACINGTABLE\n    PARALLELRUNLENGTH";
  for (const auto length : rule.parallel_run_lengths) {
    _output << ' ' << distance(length);
  }
  _output << "\n";
  const auto length_count = rule.parallel_run_lengths.size();
  for (size_t row = 0; row < rule.widths.size(); ++row) {
    _output << "      WIDTH " << distance(rule.widths[row]);
    for (size_t column = 0; column < length_count; ++column) {
      _output << ' ' << distance(rule.cells[row * length_count + column]);
    }
    _output << "\n";
  }
  _output << "    ;\n";
}

void TechLefWriter::writeInfluenceSpacingTable(const TechRoutingInfluenceSpacingTableRule& rule)
{
  _output << "  SPACINGTABLE\n    INFLUENCE\n";
  for (const auto& entry : rule.entries) {
    _output << "      WIDTH " << distance(entry.width) << " WITHIN " << distance(entry.within) << " SPACING " << distance(entry.spacing)
            << "\n";
  }
  _output << "    ;\n";
}

void TechLefWriter::writeTwoWidthsSpacingTable(const TechRoutingTwoWidthsSpacingTableRule& rule)
{
  _output << "  SPACINGTABLE\n    TWOWIDTHS\n";
  const auto width_count = rule.widths.size();
  for (size_t row = 0; row < width_count; ++row) {
    const auto& axis = rule.widths[row];
    _output << "      WIDTH " << distance(axis.width);
    if (axis.has_prl) {
      _output << " PRL " << distance(axis.prl);
    }
    for (size_t column = 0; column < width_count; ++column) {
      _output << ' ' << distance(rule.cells[row * width_count + column]);
    }
    _output << "\n";
  }
  _output << "    ;\n";
}

void TechLefWriter::writeSynthesizedRoutingLef58Properties(TechRoutingLayerId owner, const std::vector<TechProperty>& properties)
{
  const auto& storage = _database.routingLayerStorage();
  const auto flags = storage.routingLayer(owner).flags;
  if (hasFlag(flags, TechRoutingLayerFlag::kLef58RectOnly) && !hasProperty(properties, "LEF58_RECTONLY")) {
    writeProperty("LEF58_RECTONLY",
                  hasFlag(flags, TechRoutingLayerFlag::kLef58RectOnlyExceptNonCorePins) ? "RECTONLY EXCEPTNONCOREPINS ;" : "RECTONLY ;");
  }
  if (hasFlag(flags, TechRoutingLayerFlag::kLef58RightWayOnGridOnly) && !hasProperty(properties, "LEF58_RIGHTWAYONGRIDONLY")) {
    writeProperty("LEF58_RIGHTWAYONGRIDONLY", hasFlag(flags, TechRoutingLayerFlag::kLef58RightWayOnGridOnlyCheckMask)
                                                  ? "RIGHTWAYONGRIDONLY CHECKMASK ;"
                                                  : "RIGHTWAYONGRIDONLY ;");
  }
  if (!hasProperty(properties, "LEF58_AREA")) {
    for (const auto id : storage.lef58AreaRules(owner)) {
      const auto& rule = storage.rule(id);
      std::ostringstream value;
      using namespace TechRoutingLef58AreaRuleFlag;
      value << "AREA " << area(rule.min_area);
      if (hasFlag(rule.flags, kHasMask))
        value << " MASK " << rule.mask;
      if (hasFlag(rule.flags, kHasExceptMinWidth))
        value << " EXCEPTMINWIDTH " << distance(rule.except_min_width);
      if (hasFlag(rule.flags, kHasExceptEdgeLength)) {
        value << " EXCEPTEDGELENGTH";
        if (hasFlag(rule.flags, kHasExceptMinEdgeLength))
          value << ' ' << distance(rule.except_min_edge_length);
        value << ' ' << distance(rule.except_max_edge_length);
      }
      if (!rule.except_min_sizes.empty()) {
        value << " EXCEPTMINSIZE";
        for (const auto& size : rule.except_min_sizes)
          value << ' ' << distance(size.min_width) << ' ' << distance(size.min_length);
      }
      if (hasFlag(rule.flags, kHasExceptStep))
        value << " EXCEPTSTEP " << distance(rule.except_step_x) << ' ' << distance(rule.except_step_y);
      if (hasFlag(rule.flags, kHasRectWidth))
        value << " RECTWIDTH " << distance(rule.rect_width);
      if (hasFlag(rule.flags, kExceptRectangle))
        value << " EXCEPTRECTANGLE";
      if (hasFlag(rule.flags, kHasTrimLayer))
        value << " LAYER " << rule.trim_layer_name;
      if (hasFlag(rule.flags, kHasOverlap))
        value << " OVERLAP " << rule.overlap;
      writeProperty("LEF58_AREA", value.str() + " ;");
    }
  }
  if (!hasProperty(properties, "LEF58_CORNERFILLSPACING")) {
    for (const auto id : storage.lef58CornerFillSpacingRules(owner)) {
      const auto& rule = storage.rule(id);
      std::ostringstream value;
      value << "CORNERFILLSPACING " << distance(rule.spacing) << " EDGELENGTH " << distance(rule.edge_length1) << ' '
            << distance(rule.edge_length2) << " ADJACENTEOL " << distance(rule.eol_width);
      writeProperty("LEF58_CORNERFILLSPACING", value.str() + " ;");
    }
  }
  if (!hasProperty(properties, "LEF58_CORNERSPACING")) {
    for (const auto id : storage.lef58CornerSpacingRules(owner)) {
      const auto& rule = storage.rule(id);
      std::ostringstream value;
      using namespace TechRoutingLef58CornerSpacingRuleFlag;
      value << "CORNERSPACING " << (rule.type == TechRoutingLef58CornerType::kConvex ? "CONVEXCORNER" : "CONCAVECORNER");
      if (hasFlag(rule.flags, kCornerToCorner))
        value << " CORNERTOCORNER";
      if (hasFlag(rule.flags, kHasExceptEol))
        value << " EXCEPTEOL " << distance(rule.except_eol);
      for (const auto& pair : rule.width_spacings)
        value << " WIDTH " << distance(pair.width) << " SPACING " << distance(pair.spacing);
      writeProperty("LEF58_CORNERSPACING", value.str() + " ;");
    }
  }
  if (!hasProperty(properties, "LEF58_MINIMUMCUT")) {
    for (const auto id : storage.lef58MinimumCutRules(owner)) {
      const auto& rule = storage.rule(id);
      std::ostringstream value;
      using namespace TechRoutingLef58MinimumCutRuleFlag;
      value << "MINIMUMCUT";
      if (hasFlag(rule.flags, kHasNumCuts))
        value << ' ' << rule.num_cuts;
      for (const auto& cut : rule.cutclasses)
        value << " CUTCLASS " << cut.cutclass_name << ' ' << cut.num_cuts;
      value << " WIDTH " << distance(rule.width);
      if (hasFlag(rule.flags, kHasWithinCutDistance))
        value << " WITHIN " << distance(rule.within_cut_distance);
      if (rule.orient != TechRoutingMinimumCutOrient::kNone)
        value << ' ' << routingMinimumCutOrientName(rule.orient);
      if (hasFlag(rule.flags, kHasLength))
        value << " LENGTH " << distance(rule.length) << " WITHIN " << distance(rule.length_distance);
      if (hasFlag(rule.flags, kHasArea))
        value << " AREA " << area(rule.area);
      if (hasFlag(rule.flags, kHasAreaWithinDistance))
        value << " WITHIN " << distance(rule.area_within_distance);
      if (hasFlag(rule.flags, kSameMetalOverlap))
        value << " SAMEMETALOVERLAP";
      if (hasFlag(rule.flags, kFullyEnclosed))
        value << " FULLYENCLOSED";
      writeProperty("LEF58_MINIMUMCUT", value.str() + " ;");
    }
  }
  if (!hasProperty(properties, "LEF58_MINSTEP")) {
    for (const auto id : storage.lef58MinStepRules(owner)) {
      const auto& rule = storage.rule(id);
      std::ostringstream value;
      using namespace TechRoutingLef58MinStepRuleFlag;
      value << "MINSTEP " << distance(rule.min_step_length);
      if (hasFlag(rule.flags, kHasType))
        value << ' ' << routingMinStepTypeName(rule.type);
      if (hasFlag(rule.flags, kHasMaxLengthSum))
        value << " LENGTHSUM " << distance(rule.max_length_sum);
      if (hasFlag(rule.flags, kHasMaxEdges))
        value << " MAXEDGES " << rule.max_edges;
      if (hasFlag(rule.flags, kExceptRectangle))
        value << " EXCEPTRECTANGLE";
      if (hasFlag(rule.flags, kHasMinAdjacentLength))
        value << " MINADJACENTLENGTH " << distance(rule.min_adjacent_length);
      if (hasFlag(rule.flags, kHasSecondMinAdjacentLength))
        value << ' ' << distance(rule.min_adjacent_length2);
      if (hasFlag(rule.flags, kConvexCorner))
        value << " CONVEXCORNER";
      if (hasFlag(rule.flags, kHasExceptWithin))
        value << " EXCEPTWITHIN " << distance(rule.except_within);
      if (hasFlag(rule.flags, kConcaveCorner))
        value << " CONCAVECORNER";
      if (hasFlag(rule.flags, kThreeConcaveCorners))
        value << " THREECONCAVECORNERS";
      if (hasFlag(rule.flags, kHasCenterWidth))
        value << " CENTERWIDTH " << distance(rule.center_width);
      if (hasFlag(rule.flags, kHasMinBetweenLength))
        value << " MINBETWEENLENGTH " << distance(rule.min_between_length);
      if (hasFlag(rule.flags, kExceptSameCorners))
        value << " EXCEPTSAMECORNERS";
      if (hasFlag(rule.flags, kHasNoAdjacentEol))
        value << " NOADJACENTEOL " << distance(rule.no_adjacent_eol_width);
      if (hasFlag(rule.flags, kHasExceptAdjacentLength))
        value << " EXCEPTADJACENTLENGTH " << distance(rule.except_adjacent_length);
      if (hasFlag(rule.flags, kHasFollowupMinAdjacentLength))
        value << " MINADJACENTLENGTH " << distance(rule.followup_min_adjacent_length);
      if (hasFlag(rule.flags, kConcaveCorners))
        value << " CONCAVECORNERS";
      if (hasFlag(rule.flags, kHasNoBetweenEol))
        value << " NOBETWEENEOL " << distance(rule.no_between_eol_width);
      writeProperty("LEF58_MINSTEP", value.str() + " ;");
    }
  }
  if (!hasProperty(properties, "LEF58_WIDTHTABLE")) {
    for (const auto id : storage.lef58WidthTableRules(owner)) {
      const auto& rule = storage.rule(id);
      std::ostringstream value;
      using namespace TechRoutingLef58WidthTableRuleFlag;
      value << "WIDTHTABLE";
      for (const auto width : rule.widths)
        value << ' ' << distance(width);
      if (hasFlag(rule.flags, kWrongDirection))
        value << " WRONGDIRECTION";
      if (hasFlag(rule.flags, kOrthogonal))
        value << " ORTHOGONAL";
      writeProperty("LEF58_WIDTHTABLE", value.str() + " ;");
    }
  }
  if (!hasProperty(properties, "LEF58_SPACING")) {
    for (const auto id : storage.lef58SpacingEolRules(owner)) {
      const auto& rule = storage.rule(id);
      std::ostringstream value;
      writeEolSpacing(value, rule);
      writeProperty("LEF58_SPACING", value.str() + " ;");
    }
  }
  if (!hasProperty(properties, "LEF58_SPACING")) {
    for (const auto id : storage.lef58SpacingNotchLengthRules(owner)) {
      const auto& rule = storage.rule(id);
      std::ostringstream value;
      using namespace TechRoutingLef58SpacingNotchLengthRuleFlag;
      value << "SPACING " << distance(rule.min_spacing) << " NOTCHLENGTH " << distance(rule.min_notch_length);
      if (hasFlag(rule.flags, kHasConcaveEndsSideOfNotchWidth)) {
        value << " CONCAVEENDS " << distance(rule.concave_ends_side_of_notch_width);
      }
      writeProperty("LEF58_SPACING", value.str() + " ;");
    }
  }
  if (std::ranges::none_of(properties, [](const TechProperty& property) {
        return property.name == "LEF58_SPACINGTABLE" && property.value.find("JOGTOJOGSPACING") != std::string::npos;
      })) {
    for (const auto id : storage.lef58SpacingTableJogToJogRules(owner)) {
      const auto& rule = storage.rule(id);
      std::ostringstream value;
      value << "SPACINGTABLE JOGTOJOGSPACING " << distance(rule.jog_to_jog_spacing) << " JOGWIDTH " << distance(rule.jog_width)
            << " SHORTJOGSPACING " << distance(rule.short_jog_spacing);
      for (const auto& width : rule.widths) {
        value << " WIDTH " << distance(width.width) << " PARALLEL " << distance(width.parallel_length) << " WITHIN "
              << distance(width.parallel_within) << " LONGJOGSPACING " << distance(width.long_jog_spacing);
      }
      writeProperty("LEF58_SPACINGTABLE", value.str() + " ;");
    }
  }
}

void TechLefWriter::writeEolSpacing(std::ostringstream& value, const TechRoutingLef58SpacingEolRule& rule) const
{
  using namespace TechRoutingLef58SpacingEolRuleFlag;
  const auto flag = [&](uint64_t bit) { return (rule.flags & bit) != 0; };
  const auto optional = [&](uint64_t bit, std::string_view keyword, int32_t dbu) {
    if (flag(bit))
      value << keyword << distance(dbu);
  };
  value << "SPACING " << distance(rule.eol_space) << " ENDOFLINE " << distance(rule.eol_width);
  if (flag(kExactWidth))
    value << " EXACTWIDTH";
  optional(kHasWrongDirSpace, " WRONGDIRSPACING ", rule.wrong_dir_space);
  optional(kHasOppositeWidth, " OPPOSITEWIDTH ", rule.opposite_width);
  optional(kHasEolWithin, " WITHIN ", rule.eol_within);
  optional(kHasWrongDirWithin, " ", rule.wrong_dir_within);
  if (flag(kSameMask))
    value << " SAMEMASK";
  if (flag(kHasExceptExactWidth)) {
    value << " EXCEPTEXACTWIDTH " << distance(rule.except_exact_width1) << ' ' << distance(rule.except_exact_width2);
  }
  optional(kHasFillConcaveCorner, " FILLCONCAVECORNER ", rule.fill_concave_corner_width);
  if (flag(kHasWithCut)) {
    value << " WITHCUT";
    if (flag(kHasWithCutClass))
      value << " CUTCLASS " << rule.with_cut_class_name;
    if (flag(kWithCutAbove))
      value << " ABOVE";
    value << ' ' << distance(rule.with_cut_space);
    optional(kHasEnclosureEndWidth, " ENCLOSUREEND ", rule.enclosure_end_width);
    optional(kHasEnclosureEndWithin, " WITHIN ", rule.enclosure_end_within);
  }
  if (flag(kHasEndPrlSpacing))
    value << " ENDPRLSPACING " << distance(rule.end_prl_space) << " PRL " << distance(rule.end_prl);
  if (flag(kHasEndToEnd)) {
    value << " ENDTOEND " << distance(rule.end_to_end_space);
    optional(kHasOneCutSpace, " ", rule.one_cut_space);
    optional(kHasTwoCutSpace, " ", rule.two_cut_space);
    optional(kHasExtension, " EXTENSION ", rule.extension);
    optional(kHasWrongDirExtension, " ", rule.wrong_dir_extension);
    optional(kHasOtherEndWidth, " OTHERENDWIDTH ", rule.other_end_width);
  }
  optional(kHasAdjacentMaxLength, " MAXLENGTH ", rule.adjacent_max_length);
  optional(kHasAdjacentMinLength, " MINLENGTH ", rule.adjacent_min_length);
  if (flag(kTwoSides))
    value << " TWOSIDES";
  if (flag(kEqualRectWidth))
    value << " EQUALRECTWIDTH";
  if (flag(kHasParallelEdge)) {
    value << " PARALLELEDGE";
    if (flag(kSubtractEolWidth))
      value << " SUBTRACTEOLWIDTH";
    value << ' ' << distance(rule.parallel_space) << " WITHIN " << distance(rule.parallel_within);
    optional(kHasParallelRunLength, " PRL ", rule.parallel_run_length);
    optional(kHasParallelMinLength, " MINLENGTH ", rule.parallel_min_length);
    if (flag(kTwoEdges))
      value << " TWOEDGES";
    if (flag(kSameMetal))
      value << " SAMEMETAL";
    if (flag(kNonEolCornerOnly))
      value << " NONEOLCORNERONLY";
    if (flag(kParallelSameMask))
      value << " PARALLELSAMEMASK";
  }
  if (flag(kHasEncloseCut)) {
    value << " ENCLOSECUT";
    if (rule.enclose_cut_side != CutLayerSide::kUnknown)
      value << ' ' << cutSideName(rule.enclose_cut_side);
    value << ' ' << distance(rule.enclose_distance) << " CUTSPACING " << distance(rule.cut_to_metal_spacing);
    if (flag(kAllCuts))
      value << " ALLCUTS";
  }
  if (flag(kHasToConcaveCorner)) {
    value << " TOCONCAVECORNER";
    optional(kHasToConcaveCornerMinLength, " MINLENGTH ", rule.to_concave_corner_min_length);
    optional(kHasToConcaveCornerMinAdjacentLength, " MINADJACENTLENGTH ", rule.to_concave_corner_min_adjacent_length1);
    optional(kHasToConcaveCornerTwoMinAdjacentLengths, " ", rule.to_concave_corner_min_adjacent_length2);
  }
  optional(kHasToNotchLength, " TONOTCHLENGTH ", rule.notch_length);
}

}  // namespace eccdb::lef_export_detail

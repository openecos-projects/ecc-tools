// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences;
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

#include <ostream>
#include <sstream>
#include <stdexcept>

#include "lef/detail/TechLefWriter.h"

namespace eccdb::lef_export_detail {

namespace {

[[nodiscard]] const char* cutDirectionName(CutDirection direction)
{
  switch (direction) {
    case CutDirection::kHorizontal:
      return "HORIZONTAL";
    case CutDirection::kVertical:
      return "VERTICAL";
    case CutDirection::kUnknown:
      return "";
  }
  return "";
}

[[nodiscard]] const char* cutClassEdgeName(CutClassEdge edge)
{
  switch (edge) {
    case CutClassEdge::kSide:
      return "SIDE";
    case CutClassEdge::kEnd:
      return "END";
    case CutClassEdge::kUnspecified:
      return "";
  }
  return "";
}

[[nodiscard]] const char* cutCurrentDensityTypeName(TechCutCurrentDensityType type)
{
  switch (type) {
    case TechCutCurrentDensityType::kPeak:
      return "PEAK";
    case TechCutCurrentDensityType::kAverage:
      return "AVERAGE";
    case TechCutCurrentDensityType::kRms:
      return "RMS";
    case TechCutCurrentDensityType::kUnknown:
      break;
  }
  throw std::invalid_argument("current-density rule has no type");
}

}  // namespace

void TechLefWriter::writeCutLayer(TechCutLayerId id, const TechLayerInfo& info)
{
  const auto& storage = _database.cutLayerStorage();
  const auto& layer = storage.cutLayer(id);
  const auto& properties = _database.layerProperties(TechLayerId{id.entity()});
  writeLayerPrefix(info, "CUT");
  if (hasFlag(layer.flags, TechCutLayerFlag::kHasWidth)) {
    _output << "  WIDTH " << distance(layer.width) << " ;\n";
  }
  if (hasFlag(layer.flags, TechCutLayerFlag::kHasResistance)) {
    _output << "  RESISTANCE " << lef_export_detail::number(layer.resistance_per_cut) << " ;\n";
  }
  writeCutNativeRules(id);
  writeLayerAntenna(TechLayerId{id.entity()});
  writeAdditionalCutLef58Properties(id, properties);
  writeSynthesizedCutLef58Properties(id, properties);
  writeLayerProperties(info, properties);
}

void TechLefWriter::writeCutNativeRules(TechCutLayerId owner)
{
  const auto& storage = _database.cutLayerStorage();
  for (const auto id : storage.spacingRules(owner)) {
    const auto& rule = storage.spacingRule(id);
    _output << "  SPACING " << distance(rule.spacing);
    if (hasFlag(rule.flags, TechCutSpacingRuleFlag::kCenterToCenter)) {
      _output << " CENTERTOCENTER";
    }
    if (hasFlag(rule.flags, TechCutSpacingRuleFlag::kSameNet)) {
      _output << " SAMENET";
      if (hasFlag(rule.flags, TechCutSpacingRuleFlag::kSameNetPgOnly)) {
        _output << " PGONLY";
      }
    }
    if (hasFlag(rule.flags, TechCutSpacingRuleFlag::kHasSecondLayer)) {
      if (rule.second_layer_name.empty()) {
        throw std::logic_error("CUT SPACING LAYER has an empty layer name");
      }
      _output << " LAYER " << rule.second_layer_name;
      if (hasFlag(rule.flags, TechCutSpacingRuleFlag::kStack)) {
        _output << " STACK";
      }
    }
    if (hasFlag(rule.flags, TechCutSpacingRuleFlag::kHasAdjacentCuts)) {
      _output << " ADJACENTCUTS " << rule.adjacent_cut_count << " WITHIN " << distance(rule.adjacent_cut_within);
      if (hasFlag(rule.flags, TechCutSpacingRuleFlag::kExceptSamePgNet)) {
        _output << " EXCEPTSAMEPGNET";
      }
    }
    if (hasFlag(rule.flags, TechCutSpacingRuleFlag::kParallelOverlap)) {
      _output << " PARALLELOVERLAP";
    }
    if (hasFlag(rule.flags, TechCutSpacingRuleFlag::kHasCutArea)) {
      _output << " AREA " << area(rule.cut_area);
    }
    _output << " ;\n";
  }
  for (const auto id : storage.enclosureRules(owner)) {
    const auto& rule = storage.enclosureRule(id);
    _output << "  ENCLOSURE";
    if (rule.side != CutLayerSide::kUnknown) {
      _output << ' ' << cutSideName(rule.side);
    }
    _output << ' ' << distance(rule.overhang1) << ' ' << distance(rule.overhang2);
    if (hasFlag(rule.flags, TechCutEnclosureRuleFlag::kHasMinWidth)) {
      _output << " WIDTH " << distance(rule.min_width);
      if (hasFlag(rule.flags, TechCutEnclosureRuleFlag::kExceptExtraCut)) {
        if (!hasFlag(rule.flags, TechCutEnclosureRuleFlag::kHasCutWithin)) {
          throw std::logic_error("CUT ENCLOSURE EXCEPTEXTRACUT has no cut-within distance");
        }
        _output << " EXCEPTEXTRACUT " << distance(rule.cut_within);
      }
    } else if (hasFlag(rule.flags, TechCutEnclosureRuleFlag::kHasMinLength)) {
      _output << " LENGTH " << distance(rule.min_length);
    }
    _output << " ;\n";
  }
  if (const auto id = storage.arraySpacingRule(owner); id) {
    const auto& rule = storage.arraySpacingRule(id);
    _output << "  ARRAYSPACING";
    if (hasFlag(rule.flags, TechCutArraySpacingRuleFlag::kLongArray)) {
      _output << " LONGARRAY";
    }
    if (hasFlag(rule.flags, TechCutArraySpacingRuleFlag::kHasViaWidth)) {
      _output << " WIDTH " << distance(rule.via_width);
    }
    _output << "\n    CUTSPACING " << distance(rule.cut_spacing) << "\n";
    for (const auto& item : rule.items) {
      _output << "    ARRAYCUTS " << item.array_cut_count << " SPACING " << distance(item.spacing) << "\n";
    }
    _output << "  ;\n";
  }
  for (const auto id : storage.orthogonalSpacingTableRules(owner)) {
    const auto& rule = storage.orthogonalSpacingTableRule(id);
    if (hasFlag(rule.flags, TechCutOrthogonalSpacingTableRuleFlag::kLef58Property)) {
      continue;
    }
    _output << "  SPACINGTABLE ORTHOGONAL\n";
    for (const auto& item : rule.items) {
      _output << "    WITHIN " << distance(item.within) << " SPACING " << distance(item.spacing) << "\n";
    }
    _output << "  ;\n";
  }
  for (const auto id : storage.currentDensityRules(owner)) {
    writeCutCurrentDensity(storage.currentDensityRule(id));
  }
}

void TechLefWriter::writeCutCurrentDensity(const TechCutCurrentDensityRule& rule)
{
  _output << "  " << (rule.signal == TechCutCurrentDensitySignal::kAc ? "ACCURRENTDENSITY" : "DCCURRENTDENSITY") << ' '
          << cutCurrentDensityTypeName(rule.type);
  if (rule.signal == TechCutCurrentDensitySignal::kDc && rule.type != TechCutCurrentDensityType::kAverage) {
    throw std::logic_error("DCCURRENTDENSITY requires AVERAGE type");
  }
  if (hasFlag(rule.flags, TechCutCurrentDensityRuleFlag::kHasScalar)) {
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
  if (!rule.cut_areas.empty()) {
    _output << "    CUTAREA";
    for (const auto cut_area : rule.cut_areas) {
      _output << ' ' << area(cut_area);
    }
    _output << " ;\n";
  }
  if (rule.table_entries.empty()) {
    throw std::logic_error("CUT CURRENTDENSITY table has no entries");
  }
  _output << "    TABLEENTRIES";
  for (const auto entry : rule.table_entries) {
    _output << ' ' << lef_export_detail::number(entry);
  }
  _output << " ;\n";
}

void TechLefWriter::writeAdditionalCutLef58Properties(TechCutLayerId owner, const std::vector<TechProperty>& properties)
{
  const auto& storage = _database.cutLayerStorage();
  if (!hasProperty(properties, "LEF58_CUTCLASS")) {
    using namespace TechCutLef58CutClassRuleFlag;
    for (const auto id : storage.lef58CutClassRules(owner)) {
      const auto& rule = storage.lef58CutClassRule(id);
      std::ostringstream value;
      value << "CUTCLASS " << rule.name << " WIDTH " << distance(rule.via_width);
      if (hasFlag(rule.flags, kHasViaLength))
        value << " LENGTH " << distance(rule.via_length);
      if (hasFlag(rule.flags, kHasNumCut))
        value << " CUTS " << rule.num_cut;
      if (rule.orient != CutDirection::kUnknown)
        value << " ORIENT " << cutDirectionName(rule.orient);
      writeProperty("LEF58_CUTCLASS", value.str() + " ;");
    }
  }
  if (!hasProperty(properties, "LEF58_ENCLOSUREEDGE")) {
    using namespace TechCutLef58EnclosureEdgeRuleFlag;
    for (const auto id : storage.lef58EnclosureEdgeRules(owner)) {
      const auto& rule = storage.lef58EnclosureEdgeRule(id);
      std::ostringstream value;
      value << "ENCLOSUREEDGE";
      if (!rule.cutclass_name.empty())
        value << " CUTCLASS " << rule.cutclass_name;
      if (rule.side != CutLayerSide::kUnknown)
        value << ' ' << cutSideName(rule.side);
      value << ' ' << distance(rule.overhang);
      if (hasFlag(rule.flags, kHasConvexCorners)) {
        value << " CONVEXCORNERS " << distance(rule.convex_length) << ' ' << distance(rule.adjacent_length) << " PARALLEL "
              << distance(rule.convex_par_within) << " LENGTH " << distance(rule.convex_corner_length);
      } else {
        value << " WIDTH " << distance(rule.min_width) << " PARALLEL " << distance(rule.par_length) << " WITHIN "
              << distance(rule.par_within);
        if (hasFlag(rule.flags, kExceptExtraCut))
          value << " EXCEPTEXTRACUT";
        if (hasFlag(rule.flags, kHasCutWithin))
          value << ' ' << distance(rule.cut_within);
        if (hasFlag(rule.flags, kExceptTwoEdges))
          value << " EXCEPTTWOEDGES";
        if (hasFlag(rule.flags, kHasExceptWithin))
          value << ' ' << distance(rule.except_within);
      }
      writeProperty("LEF58_ENCLOSUREEDGE", value.str() + " ;");
    }
  }
  if (const auto id = storage.lef58EolEnclosureRule(owner); id && !hasProperty(properties, "LEF58_EOLENCLOSURE")) {
    using namespace TechCutLef58EolEnclosureRuleFlag;
    const auto& rule = storage.lef58EolEnclosureRule(id);
    std::ostringstream value;
    value << "EOLENCLOSURE " << distance(rule.eol_width);
    if (hasFlag(rule.flags, kHasMinEolWidth))
      value << " MINEOLWIDTH " << distance(rule.min_eol_width);
    if (rule.edge_direction != CutDirection::kUnknown)
      value << ' ' << cutDirectionName(rule.edge_direction);
    if (hasFlag(rule.flags, kEqualRectWidth))
      value << " EQUALRECTWIDTH";
    if (!rule.cutclass_name.empty())
      value << " CUTCLASS " << rule.cutclass_name;
    if (rule.side != CutLayerSide::kUnknown)
      value << ' ' << cutSideName(rule.side);
    if (rule.application == Lef58EolEnclosureApplication::kLongEdgeOnly)
      value << " LONGEDGEONLY";
    if (rule.application == Lef58EolEnclosureApplication::kShortEdgeOnly)
      value << " SHORTEDGEONLY";
    value << ' ' << distance(rule.overhang);
    if (hasFlag(rule.flags, kHasExtractOverhang))
      value << ' ' << distance(rule.extract_overhang);
    if (hasFlag(rule.flags, kHasParallelSpace))
      value << " PARALLELEDGE " << distance(rule.parallel_space);
    if (hasFlag(rule.flags, kHasExtension))
      value << " EXTENSION " << distance(rule.backward_ext) << ' ' << distance(rule.forward_ext);
    if (hasFlag(rule.flags, kHasMinLength))
      value << " MINLENGTH " << distance(rule.min_length);
    if (hasFlag(rule.flags, kAllSides))
      value << " ALLSIDES";
    writeProperty("LEF58_EOLENCLOSURE", value.str() + " ;");
  }
  if (const auto id = storage.lef58EolSpacingRule(owner); id && !hasProperty(properties, "LEF58_EOLSPACING")) {
    const auto& rule = storage.lef58EolSpacingRule(id);
    std::ostringstream value;
    value << "EOLSPACING " << distance(rule.cut_spacing1) << ' ' << distance(rule.cut_spacing2);
    if (!rule.cutclass_name.empty())
      value << " CUTCLASS " << rule.cutclass_name;
    for (const auto& to : rule.to_classes) {
      value << " TO " << to.cutclass_name << ' ' << distance(to.cut_spacing1) << ' ' << distance(to.cut_spacing2);
    }
    value << " ENDWIDTH " << distance(rule.eol_width) << " PRL " << distance(rule.prl) << " ENCLOSURE " << distance(rule.smaller_overhang)
          << ' ' << distance(rule.equal_overhang) << " EXTENSION " << distance(rule.side_ext) << ' ' << distance(rule.backward_ext)
          << " SPANLENGTH " << distance(rule.span_length);
    writeProperty("LEF58_EOLSPACING", value.str() + " ;");
  }
}

void TechLefWriter::writeSynthesizedCutLef58Properties(TechCutLayerId owner, const std::vector<TechProperty>& properties)
{
  const auto& storage = _database.cutLayerStorage();
  if (!hasProperty(properties, "LEF58_ENCLOSURE")) {
    for (const auto id : storage.lef58EnclosureRules(owner)) {
      const auto& rule = storage.lef58EnclosureRule(id);
      std::ostringstream value;
      value << "ENCLOSURE";
      if (!rule.cutclass_name.empty()) {
        value << " CUTCLASS " << rule.cutclass_name;
      }
      if (rule.side != CutLayerSide::kUnknown) {
        value << ' ' << cutSideName(rule.side);
      }
      if (hasFlag(rule.flags, TechCutLef58EnclosureRuleFlag::kHasOverhang1)) {
        value << ' ' << distance(rule.overhang1);
      }
      if (hasFlag(rule.flags, TechCutLef58EnclosureRuleFlag::kHasOverhang2)) {
        if (!hasFlag(rule.flags, TechCutLef58EnclosureRuleFlag::kHasOverhang1)) {
          throw std::logic_error("LEF58 ENCLOSURE overhang2 has no overhang1");
        }
        value << ' ' << distance(rule.overhang2);
      }
      if (hasFlag(rule.flags, TechCutLef58EnclosureRuleFlag::kHasEndOverhang1)) {
        value << " END " << distance(rule.end_overhang1);
      }
      if (hasFlag(rule.flags, TechCutLef58EnclosureRuleFlag::kHasSideOverhang2)) {
        value << " SIDE " << distance(rule.side_overhang2);
      }
      if (hasFlag(rule.flags, TechCutLef58EnclosureRuleFlag::kHasMinWidth)) {
        value << " WIDTH " << distance(rule.min_width);
      }
      if (hasFlag(rule.flags, TechCutLef58EnclosureRuleFlag::kIncludeAbutted)) {
        value << " INCLUDEABUTTED";
      }
      if (hasFlag(rule.flags, TechCutLef58EnclosureRuleFlag::kExceptExtraCut)) {
        if (!hasFlag(rule.flags, TechCutLef58EnclosureRuleFlag::kHasCutWithin)) {
          throw std::logic_error("LEF58 ENCLOSURE EXCEPTEXTRACUT has no cut-within distance");
        }
        value << " EXCEPTEXTRACUT " << distance(rule.cut_within);
        const bool prl = hasFlag(rule.flags, TechCutLef58EnclosureRuleFlag::kPrl);
        const bool no_shared_edge = hasFlag(rule.flags, TechCutLef58EnclosureRuleFlag::kNoSharedEdge);
        if (prl && no_shared_edge) {
          throw std::logic_error("LEF58 ENCLOSURE cannot be both PRL and NOSHAREDEDGE");
        }
        if (prl) {
          value << " PRL";
        } else if (no_shared_edge) {
          value << " NOSHAREDEDGE";
        }
      }
      if (hasFlag(rule.flags, TechCutLef58EnclosureRuleFlag::kHasMinLength)) {
        value << " LENGTH " << distance(rule.min_length);
      }
      if (hasFlag(rule.flags, TechCutLef58EnclosureRuleFlag::kHasRedundantCut)) {
        value << " REDUNDANTCUT " << distance(rule.redundant_cut_within);
      }
      value << " ;";
      writeProperty("LEF58_ENCLOSURE", value.str());
    }
  }

  if (!hasProperty(properties, "LEF58_SPACINGTABLE")) {
    for (const auto id : storage.orthogonalSpacingTableRules(owner)) {
      const auto& rule = storage.orthogonalSpacingTableRule(id);
      if (!hasFlag(rule.flags, TechCutOrthogonalSpacingTableRuleFlag::kLef58Property)) {
        continue;
      }
      std::ostringstream value;
      value << "SPACINGTABLE ORTHOGONAL";
      for (const auto& item : rule.items) {
        value << " WITHIN " << distance(item.within) << " SPACING " << distance(item.spacing);
      }
      value << " ;";
      writeProperty("LEF58_SPACINGTABLE", value.str());
    }
    for (const auto id : storage.lef58SpacingTableRules(owner)) {
      const auto& rule = storage.lef58SpacingTableRule(id);
      std::ostringstream value;
      value << "SPACINGTABLE";
      if (hasFlag(rule.flags, TechCutLef58SpacingTableRuleFlag::kHasDefault))
        value << " DEFAULT " << distance(rule.default_spacing);
      if (hasFlag(rule.flags, TechCutLef58SpacingTableRuleFlag::kSameMask))
        value << " SAMEMASK";
      if (hasFlag(rule.flags, TechCutLef58SpacingTableRuleFlag::kSameNet))
        value << " SAMENET";
      if (hasFlag(rule.flags, TechCutLef58SpacingTableRuleFlag::kSameMetal))
        value << " SAMEMETAL";
      if (hasFlag(rule.flags, TechCutLef58SpacingTableRuleFlag::kSameVia))
        value << " SAMEVIA";
      if (hasFlag(rule.flags, TechCutLef58SpacingTableRuleFlag::kHasSecondLayer)) {
        value << " LAYER " << rule.second_layer_name;
        if (hasFlag(rule.flags, TechCutLef58SpacingTableRuleFlag::kNoStack))
          value << " NOSTACK";
        if (hasFlag(rule.flags, TechCutLef58SpacingTableRuleFlag::kPrlForAlignedCut)) {
          value << " PRLFORALIGNEDCUT";
          for (const auto& pair : rule.prl_for_aligned_cut)
            value << ' ' << pair.from << " TO " << pair.to;
        }
      }
      if (hasFlag(rule.flags, TechCutLef58SpacingTableRuleFlag::kHasPrl)) {
        value << " PRL " << distance(rule.prl);
        if (rule.prl_direction != CutDirection::kUnknown)
          value << ' ' << cutDirectionName(rule.prl_direction);
        if (hasFlag(rule.flags, TechCutLef58SpacingTableRuleFlag::kMaxXY))
          value << " MAXXY";
        for (const auto& entry : rule.prl_entries)
          value << ' ' << entry.from << " TO " << entry.to << ' ' << distance(entry.prl);
      }
      value << " CUTCLASS";
      for (std::size_t column = 0; column < rule.cutclass1_names.size(); ++column) {
        value << ' ' << rule.cutclass1_names[column];
        if (!rule.cutclass1_edges.empty() && rule.cutclass1_edges[column] != CutClassEdge::kUnspecified)
          value << ' ' << cutClassEdgeName(rule.cutclass1_edges[column]);
      }
      for (std::size_t row = 0; row < rule.cutclass2_names.size(); ++row) {
        value << '\n' << rule.cutclass2_names[row];
        if (!rule.cutclass2_edges.empty() && rule.cutclass2_edges[row] != CutClassEdge::kUnspecified)
          value << ' ' << cutClassEdgeName(rule.cutclass2_edges[row]);
        for (std::size_t column = 0; column < rule.cutclass1_names.size(); ++column) {
          const auto& cell = rule.cells[row * rule.cutclass1_names.size() + column];
          if (cell.has_cut_spacing1)
            value << ' ' << distance(cell.cut_spacing1);
          else
            value << " -";
          if (cell.has_cut_spacing2)
            value << ' ' << distance(cell.cut_spacing2);
          else
            value << " -";
        }
      }
      value << " ;";
      writeProperty("LEF58_SPACINGTABLE", value.str());
    }
  }
}

}  // namespace eccdb::lef_export_detail

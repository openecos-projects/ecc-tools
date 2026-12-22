// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences;
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

#include <boost/variant/get.hpp>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

#include "lef/detail/LefTechLayerProperties.h"
#include "lef/detail/LefTechPropertyParsing.h"
#include "lef/detail/parser/CutPropertyParser.h"
#include "tech/cut_layer/storage/CutLayerStorage.h"

namespace eccdb::lef_detail {

namespace cutlayer_property = grammar::cut;

using property_parsing::cutSide;
using property_parsing::requireParsed;
using property_parsing::toDatabaseUnits;
using property_parsing::toSignedDatabaseUnits;
using property_parsing::upper;

namespace {

CutDirection cutDirection(std::string_view value) noexcept
{
  if (value == "HORIZONTAL") {
    return CutDirection::kHorizontal;
  }
  if (value == "VERTICAL") {
    return CutDirection::kVertical;
  }
  return CutDirection::kUnknown;
}

CutClassEdge cutClassEdge(std::string_view value) noexcept
{
  if (value == "SIDE")
    return CutClassEdge::kSide;
  if (value == "END")
    return CutClassEdge::kEnd;
  return CutClassEdge::kUnspecified;
}

void prepareCutClass(const TechProperty& property, int32_t units, PreparedCutLef58Properties& result)
{
  std::vector<cutlayer_property::lef58_cutclass> parsed;
  requireParsed(property, cutlayer_property::parse_lef58_cutclass<std::string::const_iterator>, parsed);
  for (const auto& source : parsed) {
    TechCutLef58CutClassRule rule{.name = source._classname,
                                  .via_width = toDatabaseUnits(source._via_width, units, "LEF58 CUTCLASS WIDTH"),
                                  .orient = cutDirection(source._orient)};
    if (source._via_length) {
      rule.flags |= TechCutLef58CutClassRuleFlag::kHasViaLength;
      rule.via_length = toDatabaseUnits(*source._via_length, units, "LEF58 CUTCLASS LENGTH");
    }
    if (source._num_cut) {
      if (*source._num_cut <= 0)
        throw std::runtime_error("LEF58 CUTCLASS CUTS must be positive");
      rule.flags |= TechCutLef58CutClassRuleFlag::kHasNumCut;
      rule.num_cut = static_cast<uint32_t>(*source._num_cut);
    }
    result.cut_class_rules.push_back(std::move(rule));
  }
}

void prepareCutEnclosure(const TechProperty& property, int32_t units, PreparedCutLef58Properties& result)
{
  std::vector<cutlayer_property::lef58_enclosure> parsed;
  requireParsed(property, cutlayer_property::parse_lef58_enclosure<std::string::const_iterator>, parsed);
  for (const auto& source : parsed) {
    TechCutLef58EnclosureRule rule{.cutclass_name = source._classname, .side = cutSide(source._direction)};
    if (source._overhang1) {
      rule.flags |= TechCutLef58EnclosureRuleFlag::kHasOverhang1;
      rule.overhang1 = toDatabaseUnits(*source._overhang1, units, "LEF58 ENCLOSURE overhang1");
    }
    if (source._overhang2) {
      rule.flags |= TechCutLef58EnclosureRuleFlag::kHasOverhang2;
      rule.overhang2 = toDatabaseUnits(*source._overhang2, units, "LEF58 ENCLOSURE overhang2");
    }
    if (source._end_overhang1) {
      rule.flags |= TechCutLef58EnclosureRuleFlag::kHasEndOverhang1;
      rule.end_overhang1 = toDatabaseUnits(*source._end_overhang1, units, "LEF58 ENCLOSURE END");
    }
    if (source._side_overhang2) {
      rule.flags |= TechCutLef58EnclosureRuleFlag::kHasSideOverhang2;
      rule.side_overhang2 = toDatabaseUnits(*source._side_overhang2, units, "LEF58 ENCLOSURE SIDE");
    }
    if (source._min_width) {
      rule.flags |= TechCutLef58EnclosureRuleFlag::kHasMinWidth;
      rule.min_width = toDatabaseUnits(*source._min_width, units, "LEF58 ENCLOSURE WIDTH");
    }
    if (!source._include_abutted.empty()) {
      rule.flags |= TechCutLef58EnclosureRuleFlag::kIncludeAbutted;
    }
    if (source._cut_winthin) {
      rule.flags |= TechCutLef58EnclosureRuleFlag::kExceptExtraCut | TechCutLef58EnclosureRuleFlag::kHasCutWithin;
      rule.cut_within = toDatabaseUnits(*source._cut_winthin, units, "LEF58 ENCLOSURE EXCEPTEXTRACUT");
      if (source._except_extracut_type == "PRL") {
        rule.flags |= TechCutLef58EnclosureRuleFlag::kPrl;
      } else if (source._except_extracut_type == "NOSHAREDEDGE") {
        rule.flags |= TechCutLef58EnclosureRuleFlag::kNoSharedEdge;
      }
    } else if (!source._except_extracut_type.empty()) {
      throw std::runtime_error("LEF58 ENCLOSURE PRL/NOSHAREDEDGE requires EXCEPTEXTRACUT");
    }
    if (source._min_length) {
      rule.flags |= TechCutLef58EnclosureRuleFlag::kHasMinLength;
      rule.min_length = toDatabaseUnits(*source._min_length, units, "LEF58 ENCLOSURE LENGTH");
    }
    if (source._cut_within) {
      rule.flags |= TechCutLef58EnclosureRuleFlag::kHasRedundantCut;
      rule.redundant_cut_within = toDatabaseUnits(*source._cut_within, units, "LEF58 ENCLOSURE REDUNDANTCUT");
    }
    result.enclosure_rules.push_back(std::move(rule));
  }
}

void prepareCutEnclosureEdge(const TechProperty& property, int32_t units, PreparedCutLef58Properties& result)
{
  std::vector<cutlayer_property::lef58_enclosureedge> parsed;
  requireParsed(property, cutlayer_property::parse_lef58_enclosureedge<std::string::const_iterator>, parsed);
  for (const auto& source : parsed) {
    TechCutLef58EnclosureEdgeRule rule{.cutclass_name = source._classname,
                                       .side = cutSide(source._direction),
                                       .overhang = toDatabaseUnits(source._overhang, units, "LEF58 ENCLOSUREEDGE overhang")};
    if (source._width_convex.which() == 0) {
      const auto& width = boost::get<cutlayer_property::lef58_enclosureedge_width>(source._width_convex);
      rule.flags |= TechCutLef58EnclosureEdgeRuleFlag::kHasMinWidth | TechCutLef58EnclosureEdgeRuleFlag::kHasParLength
                    | TechCutLef58EnclosureEdgeRuleFlag::kHasParWithin;
      rule.min_width = toDatabaseUnits(width._min_width, units, "LEF58 ENCLOSUREEDGE WIDTH");
      rule.par_length = toDatabaseUnits(width._par_length, units, "LEF58 ENCLOSUREEDGE PARALLEL");
      rule.par_within = toDatabaseUnits(width._par_within, units, "LEF58 ENCLOSUREEDGE WITHIN");
      if (!width._except_extracut.empty())
        rule.flags |= TechCutLef58EnclosureEdgeRuleFlag::kExceptExtraCut;
      if (width._cut_within) {
        rule.flags |= TechCutLef58EnclosureEdgeRuleFlag::kHasCutWithin;
        rule.cut_within = toDatabaseUnits(*width._cut_within, units, "LEF58 ENCLOSUREEDGE EXCEPTEXTRACUT");
      }
      if (!width._except_two_edges.empty())
        rule.flags |= TechCutLef58EnclosureEdgeRuleFlag::kExceptTwoEdges;
      if (width._except_within) {
        rule.flags |= TechCutLef58EnclosureEdgeRuleFlag::kHasExceptWithin;
        rule.except_within = toDatabaseUnits(*width._except_within, units, "LEF58 ENCLOSUREEDGE EXCEPTWITHIN");
      }
    } else {
      const auto& convex = boost::get<cutlayer_property::lef58_enclosureedge_convexcorners>(source._width_convex);
      rule.flags |= TechCutLef58EnclosureEdgeRuleFlag::kHasConvexCorners;
      rule.convex_length = toDatabaseUnits(convex._convex_length, units, "LEF58 ENCLOSUREEDGE CONVEXCORNERS");
      rule.adjacent_length = toDatabaseUnits(convex._adjacent_length, units, "LEF58 ENCLOSUREEDGE adjacent length");
      rule.convex_par_within = toDatabaseUnits(convex._par_within, units, "LEF58 ENCLOSUREEDGE PARALLEL");
      rule.convex_corner_length = toDatabaseUnits(convex._length, units, "LEF58 ENCLOSUREEDGE LENGTH");
    }
    result.enclosure_edge_rules.push_back(std::move(rule));
  }
}

TechCutLef58EolEnclosureRule prepareCutEolEnclosure(const TechProperty& property, int32_t units)
{
  cutlayer_property::lef58_eolenclosure source;
  requireParsed(property, cutlayer_property::parse_lef58_eolenclosure<std::string::const_iterator>, source);
  TechCutLef58EolEnclosureRule rule{.eol_width = toDatabaseUnits(source._eol_width, units, "LEF58 EOLENCLOSURE width"),
                                    .edge_direction = cutDirection(source._edge_direction),
                                    .cutclass_name = source._classname,
                                    .side = cutSide(source._direction)};
  if (source._min_eol_width) {
    rule.flags |= TechCutLef58EolEnclosureRuleFlag::kHasMinEolWidth;
    rule.min_eol_width = toDatabaseUnits(*source._min_eol_width, units, "LEF58 EOLENCLOSURE MINEOLWIDTH");
  }
  if (!source._equalrectwidth.empty())
    rule.flags |= TechCutLef58EolEnclosureRuleFlag::kEqualRectWidth;
  if (source._overhang.which() == 0) {
    const auto& overhang = boost::get<cutlayer_property::lef58_eolenclosure_edgeoverhang>(source._overhang);
    rule.application = overhang._applied_to == "LONGEDGEONLY" ? Lef58EolEnclosureApplication::kLongEdgeOnly
                                                              : Lef58EolEnclosureApplication::kShortEdgeOnly;
    rule.overhang = toDatabaseUnits(overhang._overhang, units, "LEF58 EOLENCLOSURE edge overhang");
  } else {
    const auto& overhang = boost::get<cutlayer_property::lef58_eolenclosure_overhang>(source._overhang);
    rule.overhang = toDatabaseUnits(overhang._overhang, units, "LEF58 EOLENCLOSURE overhang");
    if (overhang._extract_overhang) {
      rule.flags |= TechCutLef58EolEnclosureRuleFlag::kHasExtractOverhang;
      rule.extract_overhang = toDatabaseUnits(*overhang._extract_overhang, units, "LEF58 EOLENCLOSURE extract overhang");
    }
    if (overhang._par_space) {
      rule.flags |= TechCutLef58EolEnclosureRuleFlag::kHasParallelSpace;
      rule.parallel_space = toDatabaseUnits(*overhang._par_space, units, "LEF58 EOLENCLOSURE PARALLELEDGE");
    }
    if (overhang._backward_ext || overhang._forward_ext) {
      if (!overhang._backward_ext || !overhang._forward_ext) {
        throw std::runtime_error("LEF58 EOLENCLOSURE EXTENSION requires two values");
      }
      rule.flags |= TechCutLef58EolEnclosureRuleFlag::kHasExtension;
      rule.backward_ext = toDatabaseUnits(*overhang._backward_ext, units, "LEF58 EOLENCLOSURE backward EXTENSION");
      rule.forward_ext = toDatabaseUnits(*overhang._forward_ext, units, "LEF58 EOLENCLOSURE forward EXTENSION");
    }
    if (overhang._min_length) {
      rule.flags |= TechCutLef58EolEnclosureRuleFlag::kHasMinLength;
      rule.min_length = toDatabaseUnits(*overhang._min_length, units, "LEF58 EOLENCLOSURE MINLENGTH");
    }
    if (!overhang._allsides.empty())
      rule.flags |= TechCutLef58EolEnclosureRuleFlag::kAllSides;
  }
  return rule;
}

TechCutLef58EolSpacingRule prepareCutEolSpacing(const TechProperty& property, int32_t units)
{
  cutlayer_property::lef58_eolspacing source;
  requireParsed(property, cutlayer_property::parse_lef58_eolspacing<std::string::const_iterator>, source);
  TechCutLef58EolSpacingRule rule{
      .cutclass_name = source._classname1,
      .cut_spacing1 = toDatabaseUnits(source._cut_spacing1, units, "LEF58 EOLSPACING spacing1"),
      .cut_spacing2 = toDatabaseUnits(source._cut_spacing2, units, "LEF58 EOLSPACING spacing2"),
      .eol_width = toDatabaseUnits(source._eol_width, units, "LEF58 EOLSPACING ENDWIDTH"),
      .prl = toDatabaseUnits(source._prl, units, "LEF58 EOLSPACING PRL"),
      .smaller_overhang = toDatabaseUnits(source._smaller_overhang, units, "LEF58 EOLSPACING smaller ENCLOSURE"),
      .equal_overhang = toDatabaseUnits(source._equal_overhang, units, "LEF58 EOLSPACING equal ENCLOSURE"),
      .side_ext = toDatabaseUnits(source._side_ext, units, "LEF58 EOLSPACING side EXTENSION"),
      .backward_ext = toDatabaseUnits(source._backward_ext, units, "LEF58 EOLSPACING backward EXTENSION"),
      .span_length = toDatabaseUnits(source._span_length, units, "LEF58 EOLSPACING SPANLENGTH")};
  for (const auto& to_class : source._to_classes) {
    rule.to_classes.push_back(
        TechCutLef58EolSpacingToClass{.cutclass_name = to_class._classname,
                                      .cut_spacing1 = toDatabaseUnits(to_class._cut_spacing1, units, "LEF58 EOLSPACING TO spacing1"),
                                      .cut_spacing2 = toDatabaseUnits(to_class._cut_spacing2, units, "LEF58 EOLSPACING TO spacing2")});
  }
  return rule;
}

TechCutLef58SpacingTableRule prepareCutSpacingTable(const TechProperty& property, int32_t units)
{
  cutlayer_property::lef58_spacingtable source;
  requireParsed(property, cutlayer_property::parse_lef58_spacingtable<std::string::const_iterator>, source);
  TechCutLef58SpacingTableRule rule;
  if (source._default_spacing) {
    rule.flags |= TechCutLef58SpacingTableRuleFlag::kHasDefault;
    rule.default_spacing = toDatabaseUnits(*source._default_spacing, units, "LEF58 CUT SPACINGTABLE DEFAULT");
  }
  if (!source._same_mask.empty())
    rule.flags |= TechCutLef58SpacingTableRuleFlag::kSameMask;
  if (source._same_kind == "SAMENET")
    rule.flags |= TechCutLef58SpacingTableRuleFlag::kSameNet;
  if (source._same_kind == "SAMEMETAL")
    rule.flags |= TechCutLef58SpacingTableRuleFlag::kSameMetal;
  if (source._same_kind == "SAMEVIA")
    rule.flags |= TechCutLef58SpacingTableRuleFlag::kSameVia;
  if (source._layer) {
    rule.flags |= TechCutLef58SpacingTableRuleFlag::kHasSecondLayer;
    rule.second_layer_name = source._layer->_second_layername;
    if (!source._layer->_nostack.empty())
      rule.flags |= TechCutLef58SpacingTableRuleFlag::kNoStack;
    if (!source._layer->_prl_for_aligned_cut.empty())
      rule.flags |= TechCutLef58SpacingTableRuleFlag::kPrlForAlignedCut;
    for (const auto& pair : source._layer->_prl_for_aligned_cut)
      rule.prl_for_aligned_cut.push_back({.from = pair._from, .to = pair._to});
  }
  if (source._prl) {
    rule.flags |= TechCutLef58SpacingTableRuleFlag::kHasPrl;
    rule.prl = toSignedDatabaseUnits(source._prl->_prl, units, "LEF58 CUT SPACINGTABLE PRL");
    rule.prl_direction = cutDirection(source._prl->_direction);
    if (!source._prl->_maxxy.empty())
      rule.flags |= TechCutLef58SpacingTableRuleFlag::kMaxXY;
    for (const auto& entry : source._prl->_entries) {
      rule.prl_entries.push_back(
          {.from = entry._from, .to = entry._to, .prl = toSignedDatabaseUnits(entry._prl, units, "LEF58 CUT SPACINGTABLE PRL entry")});
    }
  }
  for (const auto& name : source._cutclass._classname1) {
    rule.cutclass1_names.push_back(name._classname);
    rule.cutclass1_edges.push_back(cutClassEdge(name._edge));
  }
  for (const auto& row : source._cutclass._cuts) {
    rule.cutclass2_names.push_back(row._classname2._classname);
    rule.cutclass2_edges.push_back(cutClassEdge(row._classname2._edge));
    for (const auto& source_cell : row._cutspacings) {
      TechCutLef58SpacingTableCell cell;
      if (source_cell._cut1) {
        cell.has_cut_spacing1 = true;
        cell.cut_spacing1 = toDatabaseUnits(*source_cell._cut1, units, "LEF58 CUT SPACINGTABLE spacing1");
      }
      if (source_cell._cut2) {
        cell.has_cut_spacing2 = true;
        cell.cut_spacing2 = toDatabaseUnits(*source_cell._cut2, units, "LEF58 CUT SPACINGTABLE spacing2");
      }
      rule.cells.push_back(cell);
    }
  }
  return rule;
}

TechCutOrthogonalSpacingTableRule prepareCutOrthogonalSpacingTable(const TechProperty& property, int32_t units)
{
  std::vector<cutlayer_property::lef58_spacingtable_orthogonal_item> parsed;
  requireParsed(property, cutlayer_property::parse_lef58_spacingtable_orthogonal<std::string::const_iterator>, parsed);
  TechCutOrthogonalSpacingTableRule rule{.flags = TechCutOrthogonalSpacingTableRuleFlag::kLef58Property};
  rule.items.reserve(parsed.size());
  for (const auto& item : parsed) {
    rule.items.push_back(
        TechCutOrthogonalSpacingTableItem{.within = toDatabaseUnits(item._within, units, "LEF58 SPACINGTABLE ORTHOGONAL WITHIN"),
                                          .spacing = toDatabaseUnits(item._spacing, units, "LEF58 SPACINGTABLE ORTHOGONAL SPACING")});
  }
  return rule;
}

std::vector<TechProperty> splitPropertyRules(const TechProperty& property)
{
  std::vector<TechProperty> rules;
  size_t begin = 0;
  while (begin < property.value.size()) {
    const auto end = property.value.find(';', begin);
    if (end == std::string::npos) {
      if (property.value.find_first_not_of(" \t\r\n", begin) != std::string::npos) {
        throw std::runtime_error("unterminated " + property.name + " rule");
      }
      break;
    }
    if (property.value.find_first_not_of(" \t\r\n", begin) < end) {
      rules.push_back(TechProperty{.name = property.name, .value = property.value.substr(begin, end - begin + 1)});
    }
    begin = end + 1;
  }
  return rules;
}

}  // namespace

PreparedCutLef58Properties prepareCutLef58Properties(const std::vector<TechProperty>& properties, int32_t units)
{
  PreparedCutLef58Properties result;
  for (const auto& property : properties) {
    const auto name = upper(property.name);
    if (name == "LEF58_CUTCLASS") {
      prepareCutClass(property, units, result);
    } else if (name == "LEF58_ENCLOSURE") {
      prepareCutEnclosure(property, units, result);
    } else if (name == "LEF58_ENCLOSUREEDGE") {
      prepareCutEnclosureEdge(property, units, result);
    } else if (name == "LEF58_EOLENCLOSURE") {
      if (result.eol_enclosure_rule)
        throw std::runtime_error("duplicate LEF58_EOLENCLOSURE property");
      result.eol_enclosure_rule = prepareCutEolEnclosure(property, units);
    } else if (name == "LEF58_EOLSPACING") {
      if (result.eol_spacing_rule)
        throw std::runtime_error("duplicate LEF58_EOLSPACING property");
      result.eol_spacing_rule = prepareCutEolSpacing(property, units);
    } else if (name == "LEF58_SPACINGTABLE") {
      for (const auto& rule_property : splitPropertyRules(property)) {
        if (upper(rule_property.value).find("SPACINGTABLE ORTHOGONAL") != std::string::npos) {
          result.orthogonal_spacing_table_rules.push_back(prepareCutOrthogonalSpacingTable(rule_property, units));
        } else {
          result.spacing_table_rules.push_back(prepareCutSpacingTable(rule_property, units));
        }
      }
    }
  }
  return result;
}

void commitCutLef58Properties(TechCutLayerStorage& storage, TechCutLayerId owner, const PreparedCutLef58Properties& properties)
{
  for (const auto& rule : properties.cut_class_rules)
    static_cast<void>(storage.addLef58CutClassRule(owner, rule));
  for (const auto& rule : properties.enclosure_rules)
    static_cast<void>(storage.addLef58EnclosureRule(owner, rule));
  for (const auto& rule : properties.enclosure_edge_rules)
    static_cast<void>(storage.addLef58EnclosureEdgeRule(owner, rule));
  if (properties.eol_enclosure_rule)
    static_cast<void>(storage.setLef58EolEnclosureRule(owner, *properties.eol_enclosure_rule));
  if (properties.eol_spacing_rule)
    static_cast<void>(storage.setLef58EolSpacingRule(owner, *properties.eol_spacing_rule));
  for (const auto& rule : properties.spacing_table_rules)
    static_cast<void>(storage.addLef58SpacingTableRule(owner, rule));
  for (const auto& rule : properties.orthogonal_spacing_table_rules)
    static_cast<void>(storage.addOrthogonalSpacingTableRule(owner, rule));
}

}  // namespace eccdb::lef_detail

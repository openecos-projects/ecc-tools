// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences;
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

#include "lef/detail/LefTechLayerProperties.h"

#include <boost/spirit/include/qi.hpp>
#include <charconv>
#include <cmath>
#include <limits>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

#include "lef/detail/LefTechPropertyParsing.h"
#include "lef/detail/parser/LayerPropertyParser.h"
#include "lef/detail/parser/RoutingPropertyParser.h"
#include "tech/TechStore.h"
#include "tech/routing_layer/storage/RoutingLayerStorage.h"

namespace eccdb::lef_detail {

namespace layer_property = grammar::layer;
namespace routinglayer_property = grammar::routing;

using property_parsing::cutSide;
using property_parsing::requireParsed;
using property_parsing::toDatabaseUnits;
using property_parsing::upper;

namespace {

int32_t toSignedDatabaseUnits(double value, int32_t units, const char* field)
{
  if (units <= 0) {
    throw std::invalid_argument("database units per micron must be positive");
  }
  const auto scaled = value * static_cast<double>(units);
  if (!std::isfinite(scaled) || scaled < static_cast<double>(std::numeric_limits<int32_t>::min())
      || scaled > static_cast<double>(std::numeric_limits<int32_t>::max())) {
    throw std::runtime_error(std::string(field) + " is outside int32 DBU range");
  }
  return static_cast<int32_t>(std::llround(scaled));
}

int64_t toDatabaseArea(double value, int32_t units, const char* field)
{
  if (units <= 0) {
    throw std::invalid_argument("database units per micron must be positive");
  }
  if (!std::isfinite(value) || value < 0.0) {
    throw std::runtime_error(std::string(field) + " must be non-negative");
  }
  const auto scaled = value * static_cast<double>(units) * static_cast<double>(units);
  if (!std::isfinite(scaled) || scaled > static_cast<double>(std::numeric_limits<int64_t>::max())) {
    throw std::runtime_error(std::string(field) + " is outside int64 DBU area range");
  }
  return static_cast<int64_t>(std::llround(scaled));
}

TechRoutingMinStepType minStepType(std::string_view value) noexcept
{
  if (value == "INSIDECORNER") {
    return TechRoutingMinStepType::kInsideCorner;
  }
  if (value == "OUTSIDECORNER") {
    return TechRoutingMinStepType::kOutsideCorner;
  }
  if (value == "STEP") {
    return TechRoutingMinStepType::kStep;
  }
  return TechRoutingMinStepType::kNone;
}

TechRoutingMinimumCutOrient minimumCutOrient(std::string_view value) noexcept
{
  if (value == "FROMABOVE") {
    return TechRoutingMinimumCutOrient::kFromAbove;
  }
  if (value == "FROMBELOW") {
    return TechRoutingMinimumCutOrient::kFromBelow;
  }
  return TechRoutingMinimumCutOrient::kNone;
}

void prepareRoutingArea(const TechProperty& property, int32_t units, PreparedRoutingLef58Properties& result)
{
  std::vector<routinglayer_property::lef58_area> parsed;
  requireParsed(property, routinglayer_property::parse_lef58_area<std::string::const_iterator>, parsed);
  for (const auto& source : parsed) {
    TechRoutingLef58AreaRule rule{.min_area = toDatabaseArea(source._min_area, units, "LEF58 AREA")};
    if (source._mask_num) {
      if (*source._mask_num <= 0) {
        throw std::runtime_error("LEF58 AREA MASK must be positive");
      }
      rule.flags |= TechRoutingLef58AreaRuleFlag::kHasMask;
      rule.mask = static_cast<uint32_t>(*source._mask_num);
    }
    if (source._except_min_width) {
      rule.flags |= TechRoutingLef58AreaRuleFlag::kHasExceptMinWidth;
      rule.except_min_width = toDatabaseUnits(*source._except_min_width, units, "LEF58 AREA EXCEPTMINWIDTH");
    }
    if (source._exceptedgelength) {
      rule.flags |= TechRoutingLef58AreaRuleFlag::kHasExceptEdgeLength;
      if (source._exceptedgelength->_max_edge_length) {
        rule.flags |= TechRoutingLef58AreaRuleFlag::kHasExceptMinEdgeLength;
        rule.except_min_edge_length
            = toDatabaseUnits(source._exceptedgelength->_min_edge_length, units, "LEF58 AREA EXCEPTEDGELENGTH minimum");
        rule.except_max_edge_length
            = toDatabaseUnits(*source._exceptedgelength->_max_edge_length, units, "LEF58 AREA EXCEPTEDGELENGTH maximum");
      } else {
        rule.except_max_edge_length
            = toDatabaseUnits(source._exceptedgelength->_min_edge_length, units, "LEF58 AREA EXCEPTEDGELENGTH maximum");
      }
    }
    for (const auto& size : source._except_min_size) {
      rule.except_min_sizes.push_back(
          TechRoutingLef58AreaExceptMinSize{.min_width = toDatabaseUnits(size.first, units, "LEF58 AREA EXCEPTMINSIZE width"),
                                            .min_length = toDatabaseUnits(size.second, units, "LEF58 AREA EXCEPTMINSIZE length")});
    }
    if (source._except_step) {
      rule.flags |= TechRoutingLef58AreaRuleFlag::kHasExceptStep;
      rule.except_step_x = toDatabaseUnits(source._except_step->first, units, "LEF58 AREA EXCEPTSTEP X");
      rule.except_step_y = toDatabaseUnits(source._except_step->second, units, "LEF58 AREA EXCEPTSTEP Y");
    }
    if (source._rect_width) {
      rule.flags |= TechRoutingLef58AreaRuleFlag::kHasRectWidth;
      rule.rect_width = toDatabaseUnits(*source._rect_width, units, "LEF58 AREA RECTWIDTH");
    }
    if (!source._exceptrectangle.empty()) {
      rule.flags |= TechRoutingLef58AreaRuleFlag::kExceptRectangle;
    }
    if (!source._trim_layer.empty()) {
      rule.flags |= TechRoutingLef58AreaRuleFlag::kHasTrimLayer;
      rule.trim_layer_name = source._trim_layer;
    }
    if (source._overlap) {
      if (*source._overlap < 0) {
        throw std::runtime_error("LEF58 AREA OVERLAP must be non-negative");
      }
      rule.flags |= TechRoutingLef58AreaRuleFlag::kHasOverlap;
      rule.overlap = static_cast<uint32_t>(*source._overlap);
    }
    result.area_rules.push_back(std::move(rule));
  }
}

void prepareRoutingMinimumCut(const TechProperty& property, int32_t units, PreparedRoutingLef58Properties& result)
{
  std::vector<routinglayer_property::lef58_minimumcut> parsed;
  requireParsed(property, routinglayer_property::parse_lef58_minimumcut<std::string::const_iterator>, parsed);
  for (const auto& source : parsed) {
    TechRoutingLef58MinimumCutRule rule{.width = toDatabaseUnits(source._width, units, "LEF58 MINIMUMCUT WIDTH"),
                                        .orient = minimumCutOrient(source._direction)};
    if (source._num_cuts) {
      if (*source._num_cuts <= 0) {
        throw std::runtime_error("LEF58 MINIMUMCUT count must be positive");
      }
      rule.flags |= TechRoutingLef58MinimumCutRuleFlag::kHasNumCuts;
      rule.num_cuts = *source._num_cuts;
    } else {
      rule.flags |= TechRoutingLef58MinimumCutRuleFlag::kHasCutClasses;
      for (const auto& cut : source._cuts) {
        if (cut._num_cuts <= 0) {
          throw std::runtime_error("LEF58 MINIMUMCUT CUTCLASS count must be positive");
        }
        rule.cutclasses.push_back(TechRoutingLef58MinimumCutClass{cut._class_name, cut._num_cuts});
      }
    }
    if (source._cut_distance) {
      rule.flags |= TechRoutingLef58MinimumCutRuleFlag::kHasWithinCutDistance;
      rule.within_cut_distance = toDatabaseUnits(*source._cut_distance, units, "LEF58 MINIMUMCUT WITHIN");
    }
    if (source._length) {
      rule.flags |= TechRoutingLef58MinimumCutRuleFlag::kHasLength;
      rule.length = toDatabaseUnits(*source._length, units, "LEF58 MINIMUMCUT LENGTH");
      rule.length_distance = toDatabaseUnits(*source._length_within, units, "LEF58 MINIMUMCUT LENGTH WITHIN");
    }
    if (source._area) {
      rule.flags |= TechRoutingLef58MinimumCutRuleFlag::kHasArea;
      rule.area = toDatabaseArea(*source._area, units, "LEF58 MINIMUMCUT AREA");
    }
    if (source._area_within) {
      rule.flags |= TechRoutingLef58MinimumCutRuleFlag::kHasAreaWithinDistance;
      rule.area_within_distance = toDatabaseUnits(*source._area_within, units, "LEF58 MINIMUMCUT AREA WITHIN");
    }
    if (!source._samemetal_overlap.empty()) {
      rule.flags |= TechRoutingLef58MinimumCutRuleFlag::kSameMetalOverlap;
    }
    if (!source._fully_enclosed.empty()) {
      rule.flags |= TechRoutingLef58MinimumCutRuleFlag::kFullyEnclosed;
    }
    result.minimum_cut_rules.push_back(std::move(rule));
  }
}

void prepareRoutingMinStep(const TechProperty& property, int32_t units, PreparedRoutingLef58Properties& result)
{
  std::vector<routinglayer_property::lef58_minstep> parsed;
  requireParsed(property, routinglayer_property::parse_lef58_minstep<std::string::const_iterator>, parsed);
  for (const auto& source : parsed) {
    TechRoutingLef58MinStepRule rule{.type = minStepType(source._type),
                                     .min_step_length = toDatabaseUnits(source._min_step_length, units, "LEF58 MINSTEP")};
    if (!source._type.empty()) {
      rule.flags |= TechRoutingLef58MinStepRuleFlag::kHasType;
    }
    if (source._max_length) {
      rule.flags |= TechRoutingLef58MinStepRuleFlag::kHasMaxLengthSum;
      rule.max_length_sum = toDatabaseUnits(*source._max_length, units, "LEF58 MINSTEP LENGTHSUM");
    }
    if (source._max_edges) {
      if (*source._max_edges < 0) {
        throw std::runtime_error("LEF58 MINSTEP MAXEDGES must be non-negative");
      }
      rule.flags |= TechRoutingLef58MinStepRuleFlag::kHasMaxEdges;
      rule.max_edges = static_cast<uint32_t>(*source._max_edges);
    }
    if (!source._except_rectangle.empty()) {
      rule.flags |= TechRoutingLef58MinStepRuleFlag::kExceptRectangle;
    }
    if (source._min_adj_length) {
      rule.flags |= TechRoutingLef58MinStepRuleFlag::kHasMinAdjacentLength;
      rule.min_adjacent_length = toDatabaseUnits(*source._min_adj_length, units, "LEF58 MINSTEP MINADJACENTLENGTH");
    }
    if (source._min_adj_length2) {
      rule.flags |= TechRoutingLef58MinStepRuleFlag::kHasSecondMinAdjacentLength;
      rule.min_adjacent_length2 = toDatabaseUnits(*source._min_adj_length2, units, "LEF58 MINSTEP second MINADJACENTLENGTH");
    }
    if (!source._convex_corner.empty()) {
      rule.flags |= TechRoutingLef58MinStepRuleFlag::kConvexCorner;
    }
    if (source._except_within) {
      rule.flags |= TechRoutingLef58MinStepRuleFlag::kHasExceptWithin;
      rule.except_within = toDatabaseUnits(*source._except_within, units, "LEF58 MINSTEP EXCEPTWITHIN");
    }
    if (!source._concave_corner.empty()) {
      rule.flags |= TechRoutingLef58MinStepRuleFlag::kConcaveCorner;
    }
    if (!source._three_concave_corners.empty()) {
      rule.flags |= TechRoutingLef58MinStepRuleFlag::kThreeConcaveCorners;
    }
    if (source._center_width) {
      rule.flags |= TechRoutingLef58MinStepRuleFlag::kHasCenterWidth;
      rule.center_width = toDatabaseUnits(*source._center_width, units, "LEF58 MINSTEP CENTERWIDTH");
    }
    if (source._min_between_length) {
      rule.flags |= TechRoutingLef58MinStepRuleFlag::kHasMinBetweenLength;
      rule.min_between_length = toDatabaseUnits(*source._min_between_length, units, "LEF58 MINSTEP MINBETWEENLENGTH");
    }
    if (!source._except_same_corners.empty()) {
      rule.flags |= TechRoutingLef58MinStepRuleFlag::kExceptSameCorners;
    }
    if (source._no_adjacent_eol) {
      rule.flags |= TechRoutingLef58MinStepRuleFlag::kHasNoAdjacentEol;
      rule.no_adjacent_eol_width = toDatabaseUnits(*source._no_adjacent_eol, units, "LEF58 MINSTEP NOADJACENTEOL");
    }
    if (source._except_adjacent_length) {
      rule.flags |= TechRoutingLef58MinStepRuleFlag::kHasExceptAdjacentLength;
      rule.except_adjacent_length = toDatabaseUnits(*source._except_adjacent_length, units, "LEF58 MINSTEP EXCEPTADJACENTLENGTH");
    }
    if (source._min_adjacent_length) {
      rule.flags |= TechRoutingLef58MinStepRuleFlag::kHasFollowupMinAdjacentLength;
      rule.followup_min_adjacent_length = toDatabaseUnits(*source._min_adjacent_length, units, "LEF58 MINSTEP followup MINADJACENTLENGTH");
    }
    if (!source._concavecorners.empty()) {
      rule.flags |= TechRoutingLef58MinStepRuleFlag::kConcaveCorners;
    }
    if (source._no_between_eol) {
      rule.flags |= TechRoutingLef58MinStepRuleFlag::kHasNoBetweenEol;
      rule.no_between_eol_width = toDatabaseUnits(*source._no_between_eol, units, "LEF58 MINSTEP NOBETWEENEOL");
    }
    result.min_step_rules.push_back(std::move(rule));
  }
}

void prepareRoutingSpacingEol(const TechProperty& property, int32_t units, PreparedRoutingLef58Properties& result)
{
  std::vector<routinglayer_property::lef58_spacing_eol> parsed;
  requireParsed(property, routinglayer_property::parse_lef58_spacing_eol<std::string::const_iterator>, parsed);
  for (const auto& source : parsed) {
    TechRoutingLef58SpacingEolRule rule{.eol_space = toDatabaseUnits(source._eol_space, units, "LEF58 SPACING ENDOFLINE spacing"),
                                        .eol_width = toDatabaseUnits(source._eol_width, units, "LEF58 SPACING ENDOFLINE width")};
    if (!source._exact_width.empty())
      rule.flags |= TechRoutingLef58SpacingEolRuleFlag::kExactWidth;
    if (source._wrong_dir_space) {
      rule.flags |= TechRoutingLef58SpacingEolRuleFlag::kHasWrongDirSpace;
      rule.wrong_dir_space = toDatabaseUnits(*source._wrong_dir_space, units, "LEF58 SPACING WRONGDIRSPACING");
    }
    if (source._opposite_width) {
      rule.flags |= TechRoutingLef58SpacingEolRuleFlag::kHasOppositeWidth;
      rule.opposite_width = toDatabaseUnits(*source._opposite_width, units, "LEF58 SPACING OPPOSITEWIDTH");
    }
    if (source._eol_within) {
      rule.flags |= TechRoutingLef58SpacingEolRuleFlag::kHasEolWithin;
      rule.eol_within = toDatabaseUnits(*source._eol_within, units, "LEF58 SPACING WITHIN");
    }
    if (source._wrong_dir_within) {
      rule.flags |= TechRoutingLef58SpacingEolRuleFlag::kHasWrongDirWithin;
      rule.wrong_dir_within = toDatabaseUnits(*source._wrong_dir_within, units, "LEF58 SPACING wrong-direction WITHIN");
    }
    if (!source._same_mask.empty())
      rule.flags |= TechRoutingLef58SpacingEolRuleFlag::kSameMask;
    if (source._except_exact_width) {
      rule.flags |= TechRoutingLef58SpacingEolRuleFlag::kHasExceptExactWidth;
      rule.except_exact_width1 = toDatabaseUnits(source._except_exact_width->first, units, "LEF58 SPACING EXCEPTEXACTWIDTH");
      rule.except_exact_width2 = toDatabaseUnits(source._except_exact_width->second, units, "LEF58 SPACING EXCEPTEXACTWIDTH");
    }
    if (source._fill_triangle) {
      rule.flags |= TechRoutingLef58SpacingEolRuleFlag::kHasFillConcaveCorner;
      rule.fill_concave_corner_width = toDatabaseUnits(*source._fill_triangle, units, "LEF58 SPACING FILLCONCAVECORNER");
    }
    if (source._withcut) {
      rule.flags |= TechRoutingLef58SpacingEolRuleFlag::kHasWithCut;
      if (!source._withcut->_cutclass.empty()) {
        rule.flags |= TechRoutingLef58SpacingEolRuleFlag::kHasWithCutClass;
        rule.with_cut_class_name = source._withcut->_cutclass;
      }
      if (!source._withcut->_above.empty())
        rule.flags |= TechRoutingLef58SpacingEolRuleFlag::kWithCutAbove;
      rule.with_cut_space = toDatabaseUnits(source._withcut->_with_cut_space, units, "LEF58 SPACING WITHCUT");
      if (source._withcut->_enclosure_end_width) {
        rule.flags |= TechRoutingLef58SpacingEolRuleFlag::kHasEnclosureEndWidth;
        rule.enclosure_end_width = toDatabaseUnits(*source._withcut->_enclosure_end_width, units, "LEF58 SPACING ENCLOSUREEND");
      }
      if (source._withcut->_enclosure_end_within) {
        rule.flags |= TechRoutingLef58SpacingEolRuleFlag::kHasEnclosureEndWithin;
        rule.enclosure_end_within = toDatabaseUnits(*source._withcut->_enclosure_end_within, units, "LEF58 SPACING ENCLOSUREEND WITHIN");
      }
    }
    if (source._end_prl_spacing) {
      rule.flags |= TechRoutingLef58SpacingEolRuleFlag::kHasEndPrlSpacing;
      rule.end_prl_space = toDatabaseUnits(source._end_prl_spacing->_end_prl_space, units, "LEF58 SPACING ENDPRLSPACING");
      rule.end_prl = toDatabaseUnits(source._end_prl_spacing->_end_prl, units, "LEF58 SPACING ENDPRLSPACING PRL");
    }
    if (source._end_to_end) {
      rule.flags |= TechRoutingLef58SpacingEolRuleFlag::kHasEndToEnd;
      rule.end_to_end_space = toDatabaseUnits(source._end_to_end->_end_to_end_space, units, "LEF58 SPACING ENDTOEND");
      if (source._end_to_end->_one_cut_space) {
        rule.flags |= TechRoutingLef58SpacingEolRuleFlag::kHasOneCutSpace;
        rule.one_cut_space = toDatabaseUnits(*source._end_to_end->_one_cut_space, units, "LEF58 SPACING ENDTOEND one-cut");
      }
      if (source._end_to_end->_two_cut_space) {
        rule.flags |= TechRoutingLef58SpacingEolRuleFlag::kHasTwoCutSpace;
        rule.two_cut_space = toDatabaseUnits(*source._end_to_end->_two_cut_space, units, "LEF58 SPACING ENDTOEND two-cut");
      }
      if (source._end_to_end->_extension) {
        rule.flags |= TechRoutingLef58SpacingEolRuleFlag::kHasExtension;
        rule.extension = toDatabaseUnits(*source._end_to_end->_extension, units, "LEF58 SPACING ENDTOEND EXTENSION");
      }
      if (source._end_to_end->_wrong_dir_extension) {
        rule.flags |= TechRoutingLef58SpacingEolRuleFlag::kHasWrongDirExtension;
        rule.wrong_dir_extension
            = toDatabaseUnits(*source._end_to_end->_wrong_dir_extension, units, "LEF58 SPACING ENDTOEND wrong-dir extension");
      }
      if (source._end_to_end->_other_end_width) {
        rule.flags |= TechRoutingLef58SpacingEolRuleFlag::kHasOtherEndWidth;
        rule.other_end_width = toDatabaseUnits(*source._end_to_end->_other_end_width, units, "LEF58 SPACING OTHERENDWIDTH");
      }
    }
    if (source._max_length || source._min_length) {
      rule.flags |= TechRoutingLef58SpacingEolRuleFlag::kHasAdjacentEdgeLength;
      if (source._max_length) {
        rule.flags |= TechRoutingLef58SpacingEolRuleFlag::kHasAdjacentMaxLength;
        rule.adjacent_max_length = toDatabaseUnits(*source._max_length, units, "LEF58 SPACING MAXLENGTH");
      }
      if (source._min_length) {
        rule.flags |= TechRoutingLef58SpacingEolRuleFlag::kHasAdjacentMinLength;
        rule.adjacent_min_length = toSignedDatabaseUnits(*source._min_length, units, "LEF58 SPACING MINLENGTH");
      }
    }
    if (!source._two_sides.empty())
      rule.flags |= TechRoutingLef58SpacingEolRuleFlag::kTwoSides;
    if (!source._equal_rect_width.empty())
      rule.flags |= TechRoutingLef58SpacingEolRuleFlag::kEqualRectWidth;
    if (source._parallel_edge) {
      rule.flags |= TechRoutingLef58SpacingEolRuleFlag::kHasParallelEdge;
      if (!source._parallel_edge->_subtract_eol_width.empty())
        rule.flags |= TechRoutingLef58SpacingEolRuleFlag::kSubtractEolWidth;
      rule.parallel_space = toDatabaseUnits(source._parallel_edge->_par_space, units, "LEF58 SPACING PARALLELEDGE");
      rule.parallel_within = toDatabaseUnits(source._parallel_edge->_par_within, units, "LEF58 SPACING PARALLELEDGE WITHIN");
      if (source._parallel_edge->_prl) {
        rule.flags |= TechRoutingLef58SpacingEolRuleFlag::kHasParallelRunLength;
        rule.parallel_run_length = toSignedDatabaseUnits(*source._parallel_edge->_prl, units, "LEF58 SPACING PARALLELEDGE PRL");
      }
      if (source._parallel_edge->_min_length) {
        rule.flags |= TechRoutingLef58SpacingEolRuleFlag::kHasParallelMinLength;
        rule.parallel_min_length
            = toSignedDatabaseUnits(*source._parallel_edge->_min_length, units, "LEF58 SPACING PARALLELEDGE MINLENGTH");
      }
      if (!source._parallel_edge->_two_edgs.empty())
        rule.flags |= TechRoutingLef58SpacingEolRuleFlag::kTwoEdges;
      if (!source._parallel_edge->_same_metal.empty())
        rule.flags |= TechRoutingLef58SpacingEolRuleFlag::kSameMetal;
      if (!source._parallel_edge->_non_eol_corner_only.empty())
        rule.flags |= TechRoutingLef58SpacingEolRuleFlag::kNonEolCornerOnly;
      if (!source._parallel_edge->_parallel_same_mask.empty())
        rule.flags |= TechRoutingLef58SpacingEolRuleFlag::kParallelSameMask;
    }
    if (source._enclose_cut) {
      rule.flags |= TechRoutingLef58SpacingEolRuleFlag::kHasEncloseCut;
      rule.enclose_cut_side = cutSide(source._enclose_cut->_direction);
      rule.enclose_distance = toDatabaseUnits(source._enclose_cut->_enclose_dist, units, "LEF58 SPACING ENCLOSECUT");
      rule.cut_to_metal_spacing = toDatabaseUnits(source._enclose_cut->_cut_to_metal_space, units, "LEF58 SPACING ENCLOSECUT CUTSPACING");
      if (!source._enclose_cut->_all_cuts.empty())
        rule.flags |= TechRoutingLef58SpacingEolRuleFlag::kAllCuts;
    }
    if (source._toconcavecorner) {
      rule.flags |= TechRoutingLef58SpacingEolRuleFlag::kHasToConcaveCorner;
      if (source._toconcavecorner->_min_length) {
        rule.flags |= TechRoutingLef58SpacingEolRuleFlag::kHasToConcaveCornerMinLength;
        rule.to_concave_corner_min_length
            = toDatabaseUnits(*source._toconcavecorner->_min_length, units, "LEF58 SPACING TOCONCAVECORNER MINLENGTH");
      }
      if (source._toconcavecorner->_min_adj_length1) {
        rule.flags |= TechRoutingLef58SpacingEolRuleFlag::kHasToConcaveCornerMinAdjacentLength;
        rule.to_concave_corner_min_adjacent_length1
            = toDatabaseUnits(*source._toconcavecorner->_min_adj_length1, units, "LEF58 SPACING TOCONCAVECORNER MINADJACENTLENGTH");
      }
      if (source._toconcavecorner->_min_adj_length2) {
        rule.flags |= TechRoutingLef58SpacingEolRuleFlag::kHasToConcaveCornerTwoMinAdjacentLengths;
        rule.to_concave_corner_min_adjacent_length2
            = toDatabaseUnits(*source._toconcavecorner->_min_adj_length2, units, "LEF58 SPACING TOCONCAVECORNER second MINADJACENTLENGTH");
      }
    }
    if (source._notch_length) {
      rule.flags |= TechRoutingLef58SpacingEolRuleFlag::kHasToNotchLength;
      rule.notch_length = toDatabaseUnits(*source._notch_length, units, "LEF58 SPACING TONOTCHLENGTH");
    }
    result.spacing_eol_rules.push_back(std::move(rule));
  }
}

void prepareRoutingSpacingTable(const TechProperty& property, int32_t units, PreparedRoutingLef58Properties& result)
{
  const auto value = upper(property.value);
  if (value.find("JOGTOJOGSPACING") != std::string::npos) {
    routinglayer_property::lef58_spacingtable_jogtojog source;
    requireParsed(property, routinglayer_property::parse_lef58_spacingtable_jogtojog<std::string::const_iterator>, source);
    TechRoutingLef58SpacingTableJogToJogRule rule{
        .jog_to_jog_spacing = toDatabaseUnits(source._jog2jog_spacing, units, "LEF58 JOGTOJOGSPACING"),
        .jog_width = toDatabaseUnits(source._jog_width, units, "LEF58 JOGWIDTH"),
        .short_jog_spacing = toDatabaseUnits(source._short_jog_spacing, units, "LEF58 SHORTJOGSPACING")};
    for (const auto& width : source._width) {
      rule.widths.push_back(
          TechRoutingLef58JogToJogWidth{.width = toDatabaseUnits(width._width, units, "LEF58 JOGTOJOG WIDTH"),
                                        .parallel_length = toDatabaseUnits(width._par_length, units, "LEF58 JOGTOJOG PARALLEL"),
                                        .parallel_within = toDatabaseUnits(width._par_within, units, "LEF58 JOGTOJOG WITHIN"),
                                        .long_jog_spacing = toDatabaseUnits(width._long_jog_spacing, units, "LEF58 LONGJOGSPACING")});
    }
    result.jog_to_jog_rules.push_back(std::move(rule));
    return;
  }
  if (value.find("PARALLELRUNLENGTH") != std::string::npos) {
    routinglayer_property::lef58_spacingtable_prl source;
    requireParsed(property, routinglayer_property::parse_lef58_spacingtable_prl<std::string::const_iterator>, source);
    TechRoutingPrlSpacingTableRule rule;
    if (!source._wrong_direction.empty())
      rule.flags |= TechRoutingPrlSpacingTableRuleFlag::kWrongDirection;
    if (!source._same_mask.empty())
      rule.flags |= TechRoutingPrlSpacingTableRuleFlag::kSameMask;
    if (source._except_eol_width) {
      rule.flags |= TechRoutingPrlSpacingTableRuleFlag::kExceptEol | TechRoutingPrlSpacingTableRuleFlag::kHasEolWidth;
      rule.eol_width = toDatabaseUnits(*source._except_eol_width, units, "LEF58 SPACINGTABLE EXCEPTEOL");
    }
    for (double length : source._parallel_run_lengths) {
      rule.parallel_run_lengths.push_back(toDatabaseUnits(length, units, "LEF58 SPACINGTABLE PARALLELRUNLENGTH"));
    }
    for (uint32_t index = 0; index < source._widths.size(); ++index) {
      const auto& width = source._widths[index];
      rule.widths.push_back(toDatabaseUnits(width._width, units, "LEF58 SPACINGTABLE WIDTH"));
      if (width._except_within) {
        rule.except_withins.push_back(TechRoutingPrlSpacingTableExceptWithin{
            .width_index = index,
            .low = toDatabaseUnits(width._except_within->first, units, "LEF58 SPACINGTABLE EXCEPTWITHIN low"),
            .high = toDatabaseUnits(width._except_within->second, units, "LEF58 SPACINGTABLE EXCEPTWITHIN high")});
      }
      for (double spacing : width._spacings) {
        rule.cells.push_back(toDatabaseUnits(spacing, units, "LEF58 SPACINGTABLE spacing"));
      }
    }
    if (source._influences) {
      for (const auto& influence : *source._influences) {
        rule.influences.push_back(TechRoutingPrlSpacingTableInfluence{
            .width = toDatabaseUnits(influence._width, units, "LEF58 SPACINGTABLE INFLUENCE WIDTH"),
            .within = toDatabaseUnits(influence._within, units, "LEF58 SPACINGTABLE INFLUENCE WITHIN"),
            .spacing = toDatabaseUnits(influence._spacing, units, "LEF58 SPACINGTABLE INFLUENCE SPACING")});
      }
    }
    result.prl_spacing_tables.push_back(std::move(rule));
    return;
  }
  throw std::runtime_error("unsupported LEF58_SPACINGTABLE value");
}

}  // namespace

PreparedRoutingLef58Properties prepareRoutingLef58Properties(const std::vector<TechProperty>& properties, int32_t units)
{
  PreparedRoutingLef58Properties result;
  for (const auto& property : properties) {
    const auto name = upper(property.name);
    if (name == "LEF58_RECTONLY") {
      bool except_non_core_pins = false;
      if (!layer_property::parse_lef58_rectonly(property.value.begin(), property.value.end(), except_non_core_pins)) {
        throw std::runtime_error("failed to parse LEF58_RECTONLY property");
      }
      result.layer_flags |= TechRoutingLayerFlag::kLef58RectOnly;
      if (except_non_core_pins)
        result.layer_flags |= TechRoutingLayerFlag::kLef58RectOnlyExceptNonCorePins;
    } else if (name == "LEF58_RIGHTWAYONGRIDONLY") {
      bool check_mask = false;
      if (!layer_property::parse_lef58_rightwayongridonly(property.value.begin(), property.value.end(), check_mask)) {
        throw std::runtime_error("failed to parse LEF58_RIGHTWAYONGRIDONLY property");
      }
      result.layer_flags |= TechRoutingLayerFlag::kLef58RightWayOnGridOnly;
      if (check_mask)
        result.layer_flags |= TechRoutingLayerFlag::kLef58RightWayOnGridOnlyCheckMask;
    } else if (name == "LEF58_AREA") {
      prepareRoutingArea(property, units, result);
    } else if (name == "LEF58_CORNERFILLSPACING") {
      routinglayer_property::lef58_cornerfillspacing source;
      requireParsed(property, routinglayer_property::parse_lef58_conerfillspacing<std::string::const_iterator>, source);
      result.corner_fill_spacing_rules.push_back(TechRoutingLef58CornerFillSpacingRule{
          .spacing = toDatabaseUnits(source._spacing, units, "LEF58 CORNERFILLSPACING"),
          .edge_length1 = toDatabaseUnits(source._length1, units, "LEF58 CORNERFILLSPACING EDGELENGTH"),
          .edge_length2 = toDatabaseUnits(source._length2, units, "LEF58 CORNERFILLSPACING EDGELENGTH"),
          .eol_width = toDatabaseUnits(source._eol_width, units, "LEF58 CORNERFILLSPACING ADJACENTEOL")});
    } else if (name == "LEF58_CORNERSPACING") {
      std::vector<routinglayer_property::lef58_cornerspacing> parsed;
      requireParsed(property, routinglayer_property::parse_lef58_cornerspacing<std::string::const_iterator>, parsed);
      for (const auto& source : parsed) {
        TechRoutingLef58CornerSpacingRule rule;
        rule.type = source._corner_type == "CONCAVECORNER" ? TechRoutingLef58CornerType::kConcave : TechRoutingLef58CornerType::kConvex;
        if (source._except_eol) {
          rule.flags |= TechRoutingLef58CornerSpacingRuleFlag::kHasExceptEol;
          rule.except_eol = toDatabaseUnits(*source._except_eol, units, "LEF58 CORNERSPACING EXCEPTEOL");
        }
        if (!source._corner_to_corner.empty()) {
          rule.flags |= TechRoutingLef58CornerSpacingRuleFlag::kCornerToCorner;
        }
        rule.width_spacings.reserve(source._width_spacings.size());
        for (const auto& item : source._width_spacings) {
          rule.width_spacings.push_back({.width = toDatabaseUnits(item._width, units, "LEF58 CORNERSPACING WIDTH"),
                                         .spacing = toDatabaseUnits(item._spacing, units, "LEF58 CORNERSPACING SPACING")});
        }
        result.corner_spacing_rules.push_back(std::move(rule));
      }
    } else if (name == "LEF58_MINIMUMCUT") {
      prepareRoutingMinimumCut(property, units, result);
    } else if (name == "LEF58_MINSTEP") {
      prepareRoutingMinStep(property, units, result);
    } else if (name == "LEF58_WIDTHTABLE") {
      std::vector<routinglayer_property::lef58_widthtable> parsed;
      requireParsed(property, routinglayer_property::parse_lef58_widthtable<std::string::const_iterator>, parsed);
      for (const auto& source : parsed) {
        TechRoutingLef58WidthTableRule rule;
        if (!source._wrong_direction.empty())
          rule.flags |= TechRoutingLef58WidthTableRuleFlag::kWrongDirection;
        if (!source._orthogonal.empty())
          rule.flags |= TechRoutingLef58WidthTableRuleFlag::kOrthogonal;
        for (double width : source._widths)
          rule.widths.push_back(toDatabaseUnits(width, units, "LEF58 WIDTHTABLE WIDTH"));
        result.width_table_rules.push_back(std::move(rule));
      }
    } else if (name == "LEF58_SPACING") {
      const auto value = upper(property.value);
      if (value.find("ENDOFLINE") != std::string::npos) {
        prepareRoutingSpacingEol(property, units, result);
      } else if (value.find("NOTCHLENGTH") != std::string::npos) {
        routinglayer_property::lef58_spacing_notchlength source;
        requireParsed(property, routinglayer_property::parse_lef58_spacing_notchlength<std::string::const_iterator>, source);
        TechRoutingLef58SpacingNotchLengthRule rule{
            .min_spacing = toDatabaseUnits(source._min_spacing, units, "LEF58 SPACING NOTCHLENGTH spacing"),
            .min_notch_length = toDatabaseUnits(source._min_notch_length, units, "LEF58 SPACING NOTCHLENGTH")};
        if (source._side_type == "CONCAVEENDS" && source._side_of_notch_width) {
          rule.flags |= TechRoutingLef58SpacingNotchLengthRuleFlag::kHasConcaveEndsSideOfNotchWidth;
          rule.concave_ends_side_of_notch_width = toDatabaseUnits(*source._side_of_notch_width, units, "LEF58 SPACING CONCAVEENDS");
        }
        result.spacing_notch_length_rules.push_back(rule);
      }
    } else if (name == "LEF58_SPACINGTABLE") {
      prepareRoutingSpacingTable(property, units, result);
    }
  }
  return result;
}

std::optional<PreparedTrimmedMetalRule> prepareMastersliceLef58Properties(const std::vector<TechProperty>& properties)
{
  namespace qi = boost::spirit::qi;
  namespace ascii = boost::spirit::ascii;
  std::optional<PreparedTrimmedMetalRule> result;
  for (const auto& property : properties) {
    if (upper(property.name) != "LEF58_TRIMMEDMETAL")
      continue;
    if (result)
      throw std::runtime_error("duplicate LEF58_TRIMMEDMETAL property");
    PreparedTrimmedMetalRule rule;
    auto first = property.value.begin();
    const auto last = property.value.end();
    using Iterator = std::string::const_iterator;
    qi::rule<Iterator, std::string(), ascii::space_type> token = qi::lexeme[+(qi::char_ - qi::char_(" ;\n\t"))];
    std::vector<std::string> tokens;
    const bool parsed = qi::phrase_parse(first, last, +token >> qi::lit(';'), ascii::space, tokens);
    if (!parsed || first != last || (tokens.size() != 2u && tokens.size() != 4u) || tokens[0] != "TRIMMEDMETAL") {
      throw std::runtime_error("failed to parse LEF58_TRIMMEDMETAL property");
    }
    rule.routing_layer = std::move(tokens[1]);
    if (tokens.size() == 4u) {
      uint32_t mask = 0;
      const auto [end, error] = std::from_chars(tokens[3].data(), tokens[3].data() + tokens[3].size(), mask);
      if (tokens[2] != "MASK" || error != std::errc{} || end != tokens[3].data() + tokens[3].size() || mask == 0u) {
        throw std::runtime_error("failed to parse LEF58_TRIMMEDMETAL MASK");
      }
      rule.flags |= TechTrimmedMetalRuleFlag::kHasMask;
      rule.mask = mask;
    }
    result = std::move(rule);
  }
  return result;
}

void commitRoutingLef58Properties(TechRoutingLayerStorage& storage, TechRoutingLayerId owner,
                                  const PreparedRoutingLef58Properties& properties)
{
  storage.routingLayer(owner).flags |= properties.layer_flags;
  for (const auto& rule : properties.area_rules)
    static_cast<void>(storage.addLef58AreaRule(owner, rule));
  for (const auto& rule : properties.corner_fill_spacing_rules)
    static_cast<void>(storage.addLef58CornerFillSpacingRule(owner, rule));
  for (const auto& rule : properties.corner_spacing_rules)
    static_cast<void>(storage.addLef58CornerSpacingRule(owner, rule));
  for (const auto& rule : properties.minimum_cut_rules)
    static_cast<void>(storage.addLef58MinimumCutRule(owner, rule));
  for (const auto& rule : properties.min_step_rules)
    static_cast<void>(storage.addLef58MinStepRule(owner, rule));
  for (const auto& rule : properties.width_table_rules)
    static_cast<void>(storage.addLef58WidthTableRule(owner, rule));
  for (const auto& rule : properties.spacing_eol_rules)
    static_cast<void>(storage.addLef58SpacingEolRule(owner, rule));
  for (const auto& rule : properties.spacing_notch_length_rules)
    static_cast<void>(storage.addLef58SpacingNotchLengthRule(owner, rule));
  for (const auto& rule : properties.jog_to_jog_rules)
    static_cast<void>(storage.addLef58SpacingTableJogToJogRule(owner, rule));
  for (const auto& rule : properties.prl_spacing_tables)
    static_cast<void>(storage.addPrlSpacingTableRule(owner, rule));
}

void commitTrimmedMetalRule(TechStore& database, TechMastersliceLayerId owner, const PreparedTrimmedMetalRule& source)
{
  const auto layer = database.findLayer(source.routing_layer);
  if (!layer || !database.techRegistry().registry().all_of<TechRoutingLayer>(layer.entity())) {
    throw std::runtime_error("LEF58_TRIMMEDMETAL references a missing or non-ROUTING layer: " + source.routing_layer);
  }
  database.mastersliceLayerStorage().setTrimmedMetalRule(
      owner, TechTrimmedMetalRule{.flags = source.flags, .metal_layer = TechRoutingLayerId{layer.entity()}, .mask = source.mask});
}

}  // namespace eccdb::lef_detail

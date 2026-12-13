// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences; Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

#include "DRCInterface.hpp"
#include "DRCInterfaceEccdbDetail.h"
#include <algorithm>
#include <cstdint>
#include <limits>
#include <set>
#include <utility>
#include <vector>
#include "CutLayer.hpp"
#include "DataManager.hpp"
#include "Direction.hpp"
#include "EndOfLineSpacingRule.hpp"
#include "RoutingLayer.hpp"
#include "ViolationType.hpp"
#include "design/DesignStore.h"

namespace idrc::eccdb_detail {
namespace {
Direction directionFromTech(eccdb::TechRoutingDirection direction)
{
  switch (direction) {
    case eccdb::TechRoutingDirection::kHorizontal:
      return Direction::kHorizontal;
    case eccdb::TechRoutingDirection::kVertical:
      return Direction::kVertical;
    default:
      return Direction::kOblique;
  }
}

int32_t effectiveMinWidth(const eccdb::TechRoutingLayer& tech_layer)
{
  // iDB lef_read defaults omitted MINWIDTH to WIDTH.
  return (tech_layer.flags & eccdb::TechRoutingLayerFlag::kHasMinWidth) != 0 ? tech_layer.min_width : tech_layer.width;
}

void fillPrlTable(ParallelRunLengthSpacingRule& rule, const std::vector<int32_t>& widths, const std::vector<int32_t>& parallels,
                  const std::vector<int32_t>& cells)
{
  rule.width_list = widths;
  rule.parallel_length_list = parallels;
  rule.width_parallel_length_map.init(static_cast<int32_t>(widths.size()), static_cast<int32_t>(parallels.size()));
  for (int32_t x = 0; x < rule.width_parallel_length_map.get_x_size(); ++x) {
    for (int32_t y = 0; y < rule.width_parallel_length_map.get_y_size(); ++y) {
      const auto offset = static_cast<size_t>(x) * parallels.size() + static_cast<size_t>(y);
      rule.width_parallel_length_map[x][y] = offset < cells.size() ? cells[offset] : 0;
    }
  }
}

void wrapTrackAxisFromEccdb(RoutingLayer& routing_layer, const eccdb::TechRoutingLayer& tech_layer,
                           eccdb::TechRoutingLayerId layer_id, const eccdb::DesignStore& design)
{
  const bool prefer_horizontal = tech_layer.direction == eccdb::TechRoutingDirection::kHorizontal;
  const auto wanted = prefer_horizontal ? eccdb::DesignAxis::kY : eccdb::DesignAxis::kX;
  for (const auto grid_id : design.floorplanStorage().trackGridsForLayer(layer_id)) {
    const auto& grid = design.floorplanStorage().trackGrid(grid_id);
    if (grid.axis == wanted && grid.step > 0) {
      routing_layer.set_pitch(grid.step);
      return;
    }
  }
  // LEF provides the routing pitch before DEF tracks are materialized.
  const auto pitch = prefer_horizontal && tech_layer.pitch_y > 0 ? tech_layer.pitch_y : tech_layer.pitch_x;
  if (pitch > 0) routing_layer.set_pitch(pitch);
}

void wrapRoutingDesignRuleFromEccdb(RoutingLayer& routing_layer, eccdb::TechRoutingLayerId layer_id,
                                   const eccdb::TechStore& tech)
{
  std::set<ViolationType>& exist_rule_set = DRCDM.getDatabase().get_exist_rule_set();
  const auto& storage = tech.routingLayerStorage();
  const auto& tech_layer = storage.routingLayer(layer_id);

  exist_rule_set.insert(ViolationType::kMetalShort);

  {
    const auto rules = storage.lef58CornerFillSpacingRules(layer_id);
    if (!rules.empty()) {
      const auto& rule = storage.rule(rules.front());
      auto& corner = routing_layer.get_corner_fill_spacing_rule();
      corner.has_corner_fill = true;
      corner.corner_fill_spacing = rule.spacing;
      corner.edge_length_1 = rule.edge_length1;
      corner.edge_length_2 = rule.edge_length2;
      corner.adjacent_eol = rule.eol_width;
      exist_rule_set.insert(ViolationType::kCornerFillSpacing);
    }
  }

  {
    const auto rules = storage.lef58CornerSpacingRules(layer_id);
    if (!rules.empty()) {
      auto& corner_list = routing_layer.get_corner_spacing_rule_list();
      for (const auto rule_id : rules) {
        const auto& src = storage.rule(rule_id);
        CornerSpacingRule corner;
        corner.has_convex_corner = src.type == eccdb::TechRoutingLef58CornerType::kConvex;
        corner.has_concave_corner = src.type == eccdb::TechRoutingLef58CornerType::kConcave;
        corner.has_except_eol = (src.flags & eccdb::TechRoutingLef58CornerSpacingRuleFlag::kHasExceptEol) != 0;
        if (corner.has_except_eol) {
          corner.except_eol = src.except_eol;
        }
        for (const auto& item : src.width_spacings) {
          corner.width_spacing_list.emplace_back(item.width, item.spacing);
        }
        corner_list.push_back(std::move(corner));
      }
      exist_rule_set.insert(ViolationType::kCornerSpacing);
    }
  }

  {
    const auto eol_ids = storage.lef58SpacingEolRules(layer_id);
    if (!eol_ids.empty()) {
      auto& eol_list = routing_layer.get_end_of_line_spacing_rule_list();
      for (const auto eol_id : eol_ids) {
        const auto& src = storage.rule(eol_id);
        EndOfLineSpacingRule eol;
        eol.eol_spacing = src.eol_space;
        eol.eol_width = src.eol_width;
        eol.eol_within = src.eol_within;
        eol.has_ete = (src.flags & eccdb::TechRoutingLef58SpacingEolRuleFlag::kHasEndToEnd) != 0;
        if (eol.has_ete) {
          eol.ete_spacing = src.end_to_end_space;
        }
        eol.has_par = (src.flags & eccdb::TechRoutingLef58SpacingEolRuleFlag::kHasParallelEdge) != 0;
        if (eol.has_par) {
          eol.has_subtrace_eol_width = (src.flags & eccdb::TechRoutingLef58SpacingEolRuleFlag::kSubtractEolWidth) != 0;
          eol.par_spacing = src.parallel_space;
          eol.par_within = src.parallel_within;
          eol.has_two_edges = (src.flags & eccdb::TechRoutingLef58SpacingEolRuleFlag::kTwoEdges) != 0;
          eol.has_min_length = (src.flags & eccdb::TechRoutingLef58SpacingEolRuleFlag::kHasParallelMinLength) != 0;
          if (eol.has_min_length) {
            eol.min_length = src.parallel_min_length;
          }
          eol.has_same_metal = (src.flags & eccdb::TechRoutingLef58SpacingEolRuleFlag::kSameMetal) != 0;
        }
        eol.has_enclose_cut = (src.flags & eccdb::TechRoutingLef58SpacingEolRuleFlag::kHasEncloseCut) != 0;
        if (eol.has_enclose_cut) {
          eol.has_below = src.enclose_cut_side == eccdb::CutLayerSide::kBelow;
          eol.has_above = src.enclose_cut_side == eccdb::CutLayerSide::kAbove;
          eol.enclosed_dist = src.enclose_distance;
          eol.cut_to_metal_spacing = src.cut_to_metal_spacing;
          eol.has_all_cuts = (src.flags & eccdb::TechRoutingLef58SpacingEolRuleFlag::kAllCuts) != 0;
        }
        eol_list.push_back(eol);
      }
      exist_rule_set.insert(ViolationType::kEndOfLineSpacing);
    }

    const auto native_eol_ids = storage.endOfLineSpacingRules(layer_id);
    if (!native_eol_ids.empty()) {
      auto& eol_list = routing_layer.get_end_of_line_spacing_rule_list();
      for (const auto eol_id : native_eol_ids) {
        const auto& src = storage.rule(eol_id);
        EndOfLineSpacingRule eol;
        eol.eol_spacing = src.min_spacing;
        eol.eol_width = src.eol_width;
        eol.eol_within = src.eol_within;
        eol.has_par = (src.flags & eccdb::TechRoutingEndOfLineSpacingRuleFlag::kHasParallelEdge) != 0;
        if (eol.has_par) {
          eol.par_spacing = src.parallel_space;
          eol.par_within = src.parallel_within;
          eol.has_two_edges = (src.flags & eccdb::TechRoutingEndOfLineSpacingRuleFlag::kTwoEdges) != 0;
        }
        eol_list.push_back(eol);
      }
      exist_rule_set.insert(ViolationType::kEndOfLineSpacing);
    }
  }

  {
    auto& maximum_width = routing_layer.get_maximum_width_rule();
    maximum_width.max_width = (tech_layer.flags & eccdb::TechRoutingLayerFlag::kHasMaxWidth) != 0 ? tech_layer.max_width
                                                                                                         : std::numeric_limits<int32_t>::max();
    exist_rule_set.insert(ViolationType::kMaximumWidth);
  }

  {
    const auto enclose_ids = storage.minEncloseAreaRules(layer_id);
    if (!enclose_ids.empty()) {
      routing_layer.get_min_hole_rule().min_hole_area = storage.rule(enclose_ids.front()).area;
      exist_rule_set.insert(ViolationType::kMinHole);
    }
  }

  {
    routing_layer.get_minimum_area_rule().min_area = static_cast<int32_t>(tech_layer.area);
    exist_rule_set.insert(ViolationType::kMinimumArea);
  }

  {
    const auto mincut_ids = storage.lef58MinimumCutRules(layer_id);
    if (!mincut_ids.empty()) {
      auto& mincut_list = routing_layer.get_minimum_cut_rule_list();
      for (const auto mincut_id : mincut_ids) {
        const auto& src = storage.rule(mincut_id);
        MinimumCutRule rule;
        if ((src.flags & eccdb::TechRoutingLef58MinimumCutRuleFlag::kHasNumCuts) != 0) {
          rule.num_cuts = src.num_cuts;
        } else {
          for (const auto& cut_class : src.cutclasses) {
            if (cut_class.cutclass_name == "VSINGLECUT") {
              rule.num_cuts = cut_class.num_cuts;
              break;
            }
          }
        }
        rule.width = src.width;
        rule.has_within_cut_distance = (src.flags & eccdb::TechRoutingLef58MinimumCutRuleFlag::kHasWithinCutDistance) != 0;
        if (rule.has_within_cut_distance) {
          rule.within_cut_distance = src.within_cut_distance;
        }
        rule.has_from_above = src.orient == eccdb::TechRoutingMinimumCutOrient::kFromAbove;
        rule.has_from_below = src.orient == eccdb::TechRoutingMinimumCutOrient::kFromBelow;
        rule.has_length = (src.flags & eccdb::TechRoutingLef58MinimumCutRuleFlag::kHasLength) != 0;
        if (rule.has_length) {
          rule.length = src.length;
          rule.distance = src.length_distance;
        }
        mincut_list.push_back(rule);
      }
      exist_rule_set.insert(ViolationType::kMinimumCut);
    }
  }

  {
    routing_layer.get_minimum_width_rule().min_width = effectiveMinWidth(tech_layer);
    exist_rule_set.insert(ViolationType::kMinimumWidth);
  }

  {
    const auto native_ids = storage.minStepRules(layer_id);
    const auto lef58_ids = storage.lef58MinStepRules(layer_id);
    if (!native_ids.empty() && !lef58_ids.empty()) {
      const auto& native = storage.rule(native_ids.front());
      const auto& lef58 = storage.rule(lef58_ids.front());
      auto& min_step = routing_layer.get_min_step_rule();
      min_step.min_step = native.min_step_length;
      min_step.max_edges = native.max_edges;
      min_step.lef58_min_step = lef58.min_step_length;
      min_step.lef58_min_adjacent_length = lef58.min_adjacent_length;
      exist_rule_set.insert(ViolationType::kMinStep);
    }
  }

  {
    routing_layer.get_nonsufficient_metal_overlap_rule().min_width = effectiveMinWidth(tech_layer);
    exist_rule_set.insert(ViolationType::kNonsufficientMetalOverlap);
  }

  {
    const auto notch_ids = storage.spacingNotchLengthRules(layer_id);
    const auto lef58_notch_ids = storage.lef58SpacingNotchLengthRules(layer_id);
    auto& notch = routing_layer.get_notch_spacing_rule();
    if (!notch_ids.empty()) {
      const auto& src = storage.rule(notch_ids.front());
      notch.notch_spacing = src.min_spacing;
      notch.notch_length = src.notch_length;
      exist_rule_set.insert(ViolationType::kNotchSpacing);
    } else if (!lef58_notch_ids.empty()) {
      const auto& src = storage.rule(lef58_notch_ids.front());
      notch.notch_spacing = src.min_spacing;
      notch.notch_length = src.min_notch_length;
      notch.concave_ends = src.concave_ends_side_of_notch_width;
      exist_rule_set.insert(ViolationType::kNotchSpacing);
    }
  }

  {
    auto& spacing_rule = routing_layer.get_parallel_run_length_spacing_rule();
    const auto prl_ids = storage.prlSpacingTableRules(layer_id);
    if (!prl_ids.empty()) {
      const auto prl_id = prl_ids.front();
      const auto& src = storage.rule(prl_id);
      fillPrlTable(spacing_rule, {src.widths.begin(), src.widths.end()}, {src.parallel_run_lengths.begin(), src.parallel_run_lengths.end()},
                   {src.cells.begin(), src.cells.end()});
      spacing_rule.has_spacing_table = true;
      exist_rule_set.insert(ViolationType::kParallelRunLengthSpacing);
    }

    const auto spacing_ids = storage.spacingRules(layer_id);
    for (const auto spacing_id : spacing_ids) {
      const auto& src = storage.rule(spacing_id);
      const auto type = src.type == eccdb::TechRoutingSpacingType::kRange ? LayerSpacingType::kSpacingRange
                                                                                  : LayerSpacingType::kSpacingDefault;
      spacing_rule.spacing_list.push_back({type, src.min_spacing, src.min_width, src.max_width});
    }
    // The legacy iDB owns an allocated spacing-list object even when the LEF
    // layer has no ordinary SPACING clauses, and iDRC treats that as present.
    spacing_rule.has_spacing_list = true;
    exist_rule_set.insert(ViolationType::kParallelRunLengthSpacing);
  }
}

void wrapCutDesignRuleFromEccdb(CutLayer& cut_layer, eccdb::TechCutLayerId layer_id, const eccdb::TechStore& tech)
{
  std::set<ViolationType>& exist_rule_set = DRCDM.getDatabase().get_exist_rule_set();
  const auto& storage = tech.cutLayerStorage();

  exist_rule_set.insert(ViolationType::kCutShort);

  {
    const auto eol_id = storage.lef58EolSpacingRule(layer_id);
    if (eol_id) {
      const auto& src = storage.lef58EolSpacingRule(eol_id);
      auto& rule = cut_layer.get_cut_eol_spacing_rule();
      rule.eol_spacing = src.cut_spacing1;
      rule.eol_prl = src.prl;
      rule.eol_prl_spacing = src.cut_spacing2;
      rule.eol_width = src.eol_width;
      rule.smaller_overhang = src.smaller_overhang;
      rule.equal_overhang = src.equal_overhang;
      rule.side_ext = src.side_ext;
      rule.backward_ext = src.backward_ext;
      rule.span_length = src.span_length;
      exist_rule_set.insert(ViolationType::kCutEOLSpacing);
    }
  }

  {
    const auto table_ids = storage.lef58SpacingTableRules(layer_id);
    const eccdb::TechCutLef58SpacingTableRule* second_layer_table = nullptr;
    for (const auto table_id : table_ids) {
      const auto& table = storage.lef58SpacingTableRule(table_id);
      if ((table.flags & eccdb::TechCutLef58SpacingTableRuleFlag::kHasSecondLayer) != 0) {
        second_layer_table = &table;
      }
    }
    if (second_layer_table != nullptr && !second_layer_table->cells.empty()) {
      const auto& cell = second_layer_table->cells.front();
      auto& different = cut_layer.get_different_layer_cut_spacing_rule();
      different.below_spacing = cell.cut_spacing1;
      different.below_prl = second_layer_table->prl;
      different.below_prl_spacing = cell.cut_spacing2;
      exist_rule_set.insert(ViolationType::kDifferentLayerCutSpacing);
    }
  }

  {
    const auto edge_ids = storage.lef58EnclosureEdgeRules(layer_id);
    if (!edge_ids.empty()) {
      auto& edge_list = cut_layer.get_enclosure_edge_rule_list();
      for (const auto edge_id : edge_ids) {
        const auto& src = storage.lef58EnclosureEdgeRule(edge_id);
        EnclosureEdgeRule rule;
        if ((src.flags & eccdb::TechCutLef58EnclosureEdgeRuleFlag::kHasConvexCorners) != 0) {
          rule.has_convexcorners = true;
          rule.convex_length = src.convex_length;
          rule.adjacent_length = src.adjacent_length;
          rule.convex_par_within = src.convex_par_within;
          rule.length = src.convex_corner_length;
          rule.has_above = src.side == eccdb::CutLayerSide::kAbove;
          rule.has_below = src.side == eccdb::CutLayerSide::kBelow;
          rule.overhang = src.overhang;
          edge_list.push_back(rule);
          continue;
        }
        rule.has_above = src.side == eccdb::CutLayerSide::kAbove;
        rule.has_below = src.side == eccdb::CutLayerSide::kBelow;
        rule.overhang = src.overhang;
        rule.min_width = src.min_width;
        rule.par_length = src.par_length;
        rule.par_within = src.par_within;
        rule.has_except_two_edges = (src.flags & eccdb::TechCutLef58EnclosureEdgeRuleFlag::kExceptTwoEdges) != 0;
        edge_list.push_back(rule);
      }
      exist_rule_set.insert(ViolationType::kEnclosureEdge);
    }
  }

  {
    const auto eol_id = storage.lef58EolEnclosureRule(layer_id);
    if (eol_id) {
      const auto& src = storage.lef58EolEnclosureRule(eol_id);
      auto& rule = cut_layer.get_enclosure_parallel_rule();
      rule.eol_width = src.eol_width;
      rule.has_above = src.side == eccdb::CutLayerSide::kAbove;
      rule.has_below = src.side == eccdb::CutLayerSide::kBelow;
      rule.overhang = src.overhang;
      if ((src.flags & eccdb::TechCutLef58EolEnclosureRuleFlag::kHasParallelSpace) != 0) {
        rule.par_spacing = src.parallel_space;
      }
      if ((src.flags & eccdb::TechCutLef58EolEnclosureRuleFlag::kHasExtension) != 0) {
        rule.backward_ext = src.backward_ext;
        rule.forward_ext = src.forward_ext;
      }
      rule.has_min_length = (src.flags & eccdb::TechCutLef58EolEnclosureRuleFlag::kHasMinLength) != 0;
      if (rule.has_min_length) {
        rule.min_length = src.min_length;
      }
      exist_rule_set.insert(ViolationType::kEnclosureParallel);
    }
  }

  {
    auto& adjacent = cut_layer.get_adjacent_cut_rule();
    for (const auto spacing_id : storage.spacingRules(layer_id)) {
      const auto& src = storage.spacingRule(spacing_id);
      if ((src.flags & eccdb::TechCutSpacingRuleFlag::kHasAdjacentCuts) == 0) {
        continue;
      }
      adjacent.cut_spacing = src.spacing;
      adjacent.adjacnet_cuts = static_cast<int32_t>(src.adjacent_cut_count);
      adjacent.cut_within = src.adjacent_cut_within;
      exist_rule_set.insert(ViolationType::kAdjacentCutSpacing);
    }
  }

  {
    auto& same = cut_layer.get_same_layer_cut_spacing_rule();
    const auto spacing_ids = storage.spacingRules(layer_id);
    if (!spacing_ids.empty()) {
      for (const auto spacing_id : spacing_ids) {
        const auto& spacing_rule = storage.spacingRule(spacing_id);
        if ((spacing_rule.flags & eccdb::TechCutSpacingRuleFlag::kHasAdjacentCuts) != 0) {
          continue;
        }
        same.spacings.push_back({spacing_rule.spacing,
                                 -1,
                                 -1,
                                 (spacing_rule.flags & eccdb::TechCutSpacingRuleFlag::kSameNet) != 0});
      }
      if (!same.spacings.empty()) {
        exist_rule_set.insert(ViolationType::kSameLayerCutSpacing);
      }
    } else {
      const auto table_ids = storage.lef58SpacingTableRules(layer_id);
      const eccdb::TechCutLef58SpacingTableRule* same_table = nullptr;
      for (const auto table_id : table_ids) {
        const auto& table = storage.lef58SpacingTableRule(table_id);
        if ((table.flags & eccdb::TechCutLef58SpacingTableRuleFlag::kHasSecondLayer) == 0) {
          same_table = &table;
        }
      }
      if (same_table != nullptr && !same_table->cells.empty()) {
        const auto& cell = same_table->cells.front();
        same.spacings.push_back({cell.cut_spacing1, same_table->prl, cell.cut_spacing2, false});
        exist_rule_set.insert(ViolationType::kSameLayerCutSpacing);
      }
    }
  }
}

}  // namespace

void wrapTechnology(const eccdb::DesignStore& design, const eccdb::TechStore& tech, const EccdbLayerTable& layers)
{
  if (design.globalStorage().hasInfo()) {
    DRCDM.getDatabase().set_design_name(design.globalStorage().info().name);
    DRCDM.getDatabase().set_micron_dbu(design.globalStorage().info().database_units_per_micron);
  }
  if (tech.globalStorage().hasManufacturingGrid()) {
    DRCDM.getDatabase().set_manufacture_grid(tech.globalStorage().getManufacturingGrid().value);
  }
  if (design.globalStorage().hasDieArea()) {
    const auto die_bounds = design.globalStorage().dieBounds();
    auto& die = DRCDM.getDatabase().get_die();
    die.set_ll(die_bounds.ll_x, die_bounds.ll_y);
    die.set_ur(die_bounds.ur_x, die_bounds.ur_y);
  }

  {
    auto& exist_rule_set = DRCDM.getDatabase().get_exist_rule_set();
    exist_rule_set.insert(ViolationType::kOutOfDie);
    if (const auto* max_via_stack = tech.globalStorage().tryGetMaxViaStack(); max_via_stack != nullptr) {
      auto& rule = DRCDM.getDatabase().get_max_via_stack_rule();
      rule.max_via_stack_num = static_cast<int32_t>(max_via_stack->max_stack_count);
      rule.bottom_routing_layer_idx = layers.routingWrapIdx(max_via_stack->bottom_layer);
      rule.top_routing_layer_idx = layers.routingWrapIdx(max_via_stack->top_layer);
      exist_rule_set.insert(ViolationType::kMaxViaStack);
    }
    auto& off_grid = DRCDM.getDatabase().get_off_grid_or_wrong_way_rule();
    off_grid.manufacture_grid = tech.globalStorage().hasManufacturingGrid() ? tech.globalStorage().getManufacturingGrid().value : 0;
    exist_rule_set.insert(ViolationType::kOffGridOrWrongWay);
  }

  auto& routing_layer_list = DRCDM.getDatabase().get_routing_layer_list();
  auto& cut_layer_list = DRCDM.getDatabase().get_cut_layer_list();
  for (const auto layer : tech.layerSequence()) {
    const auto* index = layers.find(layer);
    if (index == nullptr) {
      continue;
    }
    if (index->routing) {
      const auto routing_id = eccdb::TechRoutingLayerId{layer.entity()};
      const auto& tech_layer = tech.routingLayerStorage().routingLayer(routing_id);
      RoutingLayer routing_layer;
      routing_layer.set_layer_idx(index->wrap_idx);
      routing_layer.set_layer_order(index->order);
      routing_layer.set_layer_name(tech.layerInfo(layer).name);
      routing_layer.set_prefer_direction(directionFromTech(tech_layer.direction));
      wrapTrackAxisFromEccdb(routing_layer, tech_layer, routing_id, design);
      wrapRoutingDesignRuleFromEccdb(routing_layer, routing_id, tech);
      routing_layer_list.push_back(std::move(routing_layer));
    } else if (index->cut) {
      const auto cut_id = eccdb::TechCutLayerId{layer.entity()};
      CutLayer cut_layer;
      cut_layer.set_layer_idx(index->wrap_idx);
      cut_layer.set_layer_order(index->order);
      cut_layer.set_layer_name(tech.layerInfo(layer).name);
      wrapCutDesignRuleFromEccdb(cut_layer, cut_id, tech);
      cut_layer_list.push_back(std::move(cut_layer));
    }
  }

  DRCI.wrapLayerInfo();
}
}  // namespace idrc::eccdb_detail

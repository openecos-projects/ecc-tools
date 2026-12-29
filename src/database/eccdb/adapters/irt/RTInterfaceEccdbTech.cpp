// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences;
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

#include <algorithm>
#include <optional>
#include <limits>
#include <span>
#include <stdexcept>
#include <utility>
#include <vector>

#include "CutLayer.hpp"
#include "DataManager.hpp"
#include "Direction.hpp"
#include "LayerRect.hpp"
#include "Logger.hpp"
#include "PlanarRect.hpp"
#include "RTInterface.hpp"
#include "RTInterfaceEccdbTechDetail.h"
#include "RoutingLayer.hpp"
#include "ScaleAxis.hpp"
#include "SpacingTable.hpp"
#include "ViaMaster.hpp"
#include "design/DesignStore.h"
#include "adapters/common/PolygonRectDecomposer.h"
#include "library/LibraryStore.h"

namespace irt::eccdb_detail {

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

eccdb::Rect boundingBox(const std::vector<eccdb::Rect>& rects)
{
  eccdb::Rect box;
  bool first = true;
  for (const auto& rect : rects) {
    box = first ? rect : box.united(rect);
    first = false;
  }
  return box;
}

void fillPrlTable(SpacingTable& table, const std::vector<int32_t>& widths, const std::vector<int32_t>& parallels,
                  const std::vector<int32_t>& cells)
{
  table.get_width_list() = widths;
  table.get_parallel_length_list() = parallels;
  auto& map = table.get_width_parallel_length_map();
  map.init(static_cast<int32_t>(widths.size()), static_cast<int32_t>(parallels.size()));
  for (int32_t x = 0; x < map.get_x_size(); ++x) {
    for (int32_t y = 0; y < map.get_y_size(); ++y) {
      const auto offset = static_cast<size_t>(x) * parallels.size() + static_cast<size_t>(y);
      map[x][y] = offset < cells.size() ? cells[offset] : 0;
    }
  }
}

int32_t effectiveMinWidth(const eccdb::TechRoutingLayer& tech_layer)
{
  // iDB lef_read defaults omitted MINWIDTH to WIDTH.
  return (tech_layer.flags & eccdb::TechRoutingLayerFlag::kHasMinWidth) != 0 ? tech_layer.min_width : tech_layer.width;
}

void wrapTrackAxisFromEccdb(RoutingLayer& routing_layer, const eccdb::TechRoutingLayer& tech_layer,
                            eccdb::TechRoutingLayerId layer_id, const eccdb::DesignStore& design)
{
  // Defer expansion of finite DEF runs until DataManager clips them to the die.
  for (bool x : {true, false}) {
    const auto axis = x ? eccdb::DesignAxis::kX : eccdb::DesignAxis::kY;
    const int32_t pitch = x ? tech_layer.pitch_x : tech_layer.pitch_y;
    std::vector<ScaleGrid> runs;
    design.floorplanStorage().forEachTrackGrid(layer_id, [&](auto, const eccdb::DesignTrackGrid& grid) {
      if (grid.axis != axis || grid.track_count == 0 || (grid.track_count > 1 && grid.step <= 0))
        return;
      const int32_t step = grid.step > 0 ? grid.step : std::max(1, pitch);
      const int64_t intervals = grid.track_count - 1;
      const int64_t end = grid.start + intervals * step;
      if (intervals > INT32_MAX || end > INT32_MAX)
        throw std::overflow_error("Track grid exceeds coordinate range");
      auto& run = runs.emplace_back();
      run.set_start_line(grid.start);
      run.set_step_length(step);
      run.set_step_num(static_cast<int32_t>(intervals));
      run.set_end_line(static_cast<int32_t>(end));
    });
    const bool finite = !runs.empty();
    if (!finite) {
      const int32_t offset = x ? tech_layer.offset_x : tech_layer.offset_y;
      auto& pattern = runs.emplace_back();
      pattern.set_start_line(tech_layer.offset_form == eccdb::TechRoutingAxisValueForm::kNone ? pitch / 2 : offset);
      pattern.set_step_length(pitch);
    }
    routing_layer.get_track_axis().setTrackSource(x, std::move(runs), finite);
  }
}

void wrapRoutingDesignRuleFromEccdb(RoutingLayer& routing_layer, eccdb::TechRoutingLayerId layer_id, const eccdb::TechStore& tech)
{
  const auto& storage = tech.routingLayerStorage();
  const auto& tech_layer = storage.routingLayer(layer_id);
  const auto& name = tech.layerInfo(eccdb::TechLayerId{layer_id.entity()}).name;

  routing_layer.set_min_width(effectiveMinWidth(tech_layer));
  // iDB uses -1 to represent an omitted ROUTING AREA clause.  The EccDB
  // component keeps the value at zero in that case, so consult the presence
  // flag instead of translating the default as a real zero-area rule.
  routing_layer.set_min_area((tech_layer.flags & eccdb::TechRoutingLayerFlag::kHasArea) != 0u ? static_cast<int32_t>(tech_layer.area) : -1);

  const auto notch_ids = storage.spacingNotchLengthRules(layer_id);
  const auto lef58_notch_ids = storage.lef58SpacingNotchLengthRules(layer_id);
  if (!notch_ids.empty()) {
    routing_layer.set_notch_spacing(storage.rule(notch_ids.front()).min_spacing);
  } else if (!lef58_notch_ids.empty()) {
    routing_layer.set_notch_spacing(storage.rule(lef58_notch_ids.front()).min_spacing);
  } else {
    RTLOG.warn(Loc::current(), "Technology layer ", name, " notch spacing is unavailable.");
    routing_layer.set_notch_spacing(0);
  }

  const auto prl_ids = storage.prlSpacingTableRules(layer_id);
  if (!prl_ids.empty()) {
    const auto& src = storage.rule(prl_ids.front());
    fillPrlTable(routing_layer.get_prl_spacing_table(), {src.widths.begin(), src.widths.end()},
                 {src.parallel_run_lengths.begin(), src.parallel_run_lengths.end()}, {src.cells.begin(), src.cells.end()});
  } else {
    const auto spacing_ids = storage.spacingRules(layer_id);
    if (!spacing_ids.empty()) {
      struct SpacingRow
      {
        bool is_default = false;
        int32_t min_width = 0;
        int32_t min_spacing = 0;
      };
      std::vector<SpacingRow> rows;
      for (const auto spacing_id : spacing_ids) {
        const auto& src = storage.rule(spacing_id);
        rows.push_back(SpacingRow{
            .is_default = src.type == eccdb::TechRoutingSpacingType::kDefault, .min_width = src.min_width, .min_spacing = src.min_spacing});
      }
      std::sort(rows.begin(), rows.end(), [](const SpacingRow& lhs, const SpacingRow& rhs) {
        if (lhs.is_default != rhs.is_default) {
          return lhs.is_default;
        }
        return lhs.min_width < rhs.min_width;
      });
      std::vector<int32_t> widths;
      std::vector<int32_t> cells;
      for (const auto& row : rows) {
        widths.push_back(row.is_default ? 0 : row.min_width);
        cells.push_back(row.min_spacing);
      }
      fillPrlTable(routing_layer.get_prl_spacing_table(), widths, {0}, cells);
    } else {
      RTLOG.warn(Loc::current(), "Technology layer ", name, " spacing table is unavailable.");
      fillPrlTable(routing_layer.get_prl_spacing_table(), {0}, {0}, {0});
    }
  }

  const auto eol_ids = storage.lef58SpacingEolRules(layer_id);
  if (!eol_ids.empty()) {
    const auto& src = storage.rule(eol_ids.front());
    routing_layer.set_eol_spacing(src.eol_space);
    routing_layer.set_eol_ete((src.flags & eccdb::TechRoutingLef58SpacingEolRuleFlag::kHasEndToEnd) != 0 ? src.end_to_end_space : 0);
    routing_layer.set_eol_within(src.eol_within);
  } else {
    RTLOG.warn(Loc::current(), "Technology layer ", name, " eol_spacing is unavailable.");
    routing_layer.set_eol_spacing(0);
    routing_layer.set_eol_ete(0);
    routing_layer.set_eol_within(0);
  }
}

void wrapCutDesignRuleFromEccdb(CutLayer& cut_layer, eccdb::TechCutLayerId layer_id, const eccdb::TechStore& tech)
{
  const auto& storage = tech.cutLayerStorage();
  const auto& name = tech.layerInfo(eccdb::TechLayerId{layer_id.entity()}).name;
  const auto spacing_ids = storage.spacingRules(layer_id);
  const auto table_ids = storage.lef58SpacingTableRules(layer_id);
  cut_layer.set_has_enclosure_edge(!storage.lef58EnclosureEdgeRules(layer_id).empty());
  cut_layer.set_has_enclosure_parallel(static_cast<bool>(storage.lef58EolEnclosureRule(layer_id)));

  // Conditional rules do not replace the default cut spacing. Use the
  // last unconditional rule, falling back to the LEF58 table as in iRT.
  std::optional<int32_t> spacing;
  for (const auto spacing_id : spacing_ids) {
    const auto& rule = storage.spacingRule(spacing_id);
    if ((rule.flags & (eccdb::TechCutSpacingRuleFlag::kHasAdjacentCuts | eccdb::TechCutSpacingRuleFlag::kSameNet)) == 0)
      spacing = rule.spacing;
  }
  if (spacing.has_value()) {
    cut_layer.set_curr_spacing(*spacing);
    cut_layer.set_curr_prl(0);
    cut_layer.set_curr_prl_spacing(*spacing);
  } else {
    const eccdb::TechCutLef58SpacingTableRule* same_table = nullptr;
    for (const auto table_id : table_ids) {
      const auto& table = storage.lef58SpacingTableRule(table_id);
      if ((table.flags & eccdb::TechCutLef58SpacingTableRuleFlag::kHasSecondLayer) == 0) {
        same_table = &table;
      }
    }
    if (same_table != nullptr && !same_table->cells.empty()) {
      const auto& cell = same_table->cells.front();
      cut_layer.set_curr_spacing(cell.cut_spacing1);
      cut_layer.set_curr_prl(-1 * same_table->prl);
      cut_layer.set_curr_prl_spacing(cell.cut_spacing2);
    } else {
      RTLOG.warn(Loc::current(), "Technology layer ", name, " curr layer spacing is unavailable.");
      cut_layer.set_curr_spacing(0);
      cut_layer.set_curr_prl(0);
      cut_layer.set_curr_prl_spacing(0);
    }
  }

  const auto eol_id = storage.lef58EolSpacingRule(layer_id);
  if (eol_id) {
    const auto& src = storage.lef58EolSpacingRule(eol_id);
    cut_layer.set_curr_eol_spacing(src.cut_spacing1);
    cut_layer.set_curr_eol_prl(-1 * src.prl);
    cut_layer.set_curr_eol_prl_spacing(src.cut_spacing2);
  } else {
    RTLOG.warn(Loc::current(), "Technology layer ", name, " eol_spacing is unavailable.");
    cut_layer.set_curr_eol_spacing(0);
    cut_layer.set_curr_eol_prl(0);
    cut_layer.set_curr_eol_prl_spacing(0);
  }

  const eccdb::TechCutLef58SpacingTableRule* below_table = nullptr;
  for (const auto table_id : table_ids) {
    const auto& table = storage.lef58SpacingTableRule(table_id);
    if ((table.flags & eccdb::TechCutLef58SpacingTableRuleFlag::kHasSecondLayer) != 0) {
      below_table = &table;
    }
  }
  if (below_table != nullptr && !below_table->cells.empty()) {
    const auto& cell = below_table->cells.front();
    cut_layer.set_below_spacing(cell.cut_spacing1);
    cut_layer.set_below_prl(-1 * below_table->prl);
    cut_layer.set_below_prl_spacing(cell.cut_spacing2);
  } else {
    cut_layer.set_below_spacing(0);
    cut_layer.set_below_prl(0);
    cut_layer.set_below_prl_spacing(0);
    RTLOG.warn(Loc::current(), "Technology layer ", name, " below layer spacing is unavailable.");
  }
}

}  // namespace

void wrapTechnology(Database& database, const eccdb::DesignStore& design, const eccdb::TechStore& tech, const eccdb::LibraryStore& library,
                    const EccdbLayerTable& layers)
{
  if (design.globalStorage().hasInfo()) {
    database.set_design_name(design.globalStorage().info().name);
    database.set_micron_dbu(design.globalStorage().info().database_units_per_micron);
  }
  if (tech.globalStorage().hasManufacturingGrid()) {
    database.set_manufacture_grid(tech.globalStorage().getManufacturingGrid().value);
  }
  if (design.globalStorage().hasDieArea()) {
    const auto die_bounds = design.globalStorage().dieBounds();
    auto& die = database.get_die();
    die.set_real_ll(die_bounds.ll_x, die_bounds.ll_y);
    die.set_real_ur(die_bounds.ur_x, die_bounds.ur_y);
  }

  {
    int32_t start_x = std::numeric_limits<int32_t>::max();
    int32_t start_y = std::numeric_limits<int32_t>::max();
    int32_t height = -1;
    const auto rows = design.floorplanStorage().rows();
    for (const auto row_id : rows) {
      const auto& row = design.floorplanStorage().row(row_id);
      start_x = std::min(start_x, row.origin.x);
      start_y = std::min(start_y, row.origin.y);
    }
    if (!rows.empty()) {
      const auto& first = design.floorplanStorage().row(rows.front());
      if (first.site && library.siteStorage().contains(first.site)) {
        const auto& site = library.siteStorage().site(first.site);
        height = first.repeat_count_y == 1 ? site.height : site.width;
      } else {
        height = first.step_y;
      }
    }
    auto& row = database.get_row();
    row.set_start_x(start_x);
    row.set_start_y(start_y);
    row.set_height(height);
  }

  auto& routing_layer_list = database.get_routing_layer_list();
  auto& cut_layer_list = database.get_cut_layer_list();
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
  RTI.wrapLayerInfo();

  auto& range = database.get_max_via_stack_routing_range();
  range.reset();
  if (const auto* stack = tech.globalStorage().tryGetMaxViaStack(); stack && layers.routingCount() > 0) {
    range.emplace(0, layers.routingCount() - 1);
    if ((stack->flags & eccdb::TechMaxViaStackFlag::kHasRange) != 0) {
      const auto* low = layers.find(eccdb::TechLayerId{stack->bottom_layer.entity()});
      const auto* high = layers.find(eccdb::TechLayerId{stack->top_layer.entity()});
      if (low && high && low->routing && high->routing)
        range = std::minmax(low->wrap_idx, high->wrap_idx);
    }
  }

  {
    auto& layer_via_master_list = database.get_layer_via_master_list();
    layer_via_master_list.resize(static_cast<size_t>(std::max(layers.routingCount(), 0)));
    if (layer_via_master_list.empty()) {
      RTLOG.error(Loc::current(), "Via list in tech lef is unavailable.");
    }
    for (const auto via_id : tech.viaMasterStorage().viaMasters()) {
      const auto& master = tech.viaMasterStorage().viaMaster(via_id);
      if ((master.flags & eccdb::TechViaMasterFlag::kDefault) == 0) {
        continue;
      }
      const auto& geometry = tech.viaMasterStorage().geometry(via_id);
      const auto top_rects = eccdb::geometryRects(geometry.top_geometry);
      const auto bottom_rects = eccdb::geometryRects(geometry.bottom_geometry);
      const auto cut_rects = eccdb::geometryRects(geometry.cut_geometry);
      const auto* top_index = layers.find(geometry.top_layer.layer());
      const auto* bottom_index = layers.find(geometry.bottom_layer.layer());
      const auto* cut_index = layers.find(eccdb::TechLayerId{geometry.cut_layer.entity()});
      if (top_index == nullptr || bottom_index == nullptr || cut_index == nullptr) {
        continue;
      }
      const auto top_box = boundingBox(top_rects);
      const auto bottom_box = boundingBox(bottom_rects);
      ViaMaster via_master;
      via_master.set_via_name(master.name);
      via_master.set_above_enclosure(LayerRect(top_box.ll_x, top_box.ll_y, top_box.ur_x, top_box.ur_y, top_index->wrap_idx));
      if (geometry.top_layer.kind == eccdb::TechConductorLayerKind::kRouting) {
        via_master.set_above_direction(
            directionFromTech(tech.routingLayerStorage().routingLayer(eccdb::TechRoutingLayerId{geometry.top_layer.entity}).direction));
      }
      via_master.set_below_enclosure(LayerRect(bottom_box.ll_x, bottom_box.ll_y, bottom_box.ur_x, bottom_box.ur_y, bottom_index->wrap_idx));
      if (geometry.bottom_layer.kind == eccdb::TechConductorLayerKind::kRouting) {
        via_master.set_below_direction(
            directionFromTech(tech.routingLayerStorage().routingLayer(eccdb::TechRoutingLayerId{geometry.bottom_layer.entity}).direction));
      }
      std::vector<PlanarRect> cut_shape_list;
      for (const auto& rect : cut_rects) {
        PlanarRect cut_shape;
        cut_shape.set_ll(rect.ll_x, rect.ll_y);
        cut_shape.set_ur(rect.ur_x, rect.ur_y);
        cut_shape_list.push_back(std::move(cut_shape));
      }
      via_master.set_cut_shape_list(cut_shape_list);
      via_master.set_cut_layer_idx(cut_index->wrap_idx);
      layer_via_master_list.front().push_back(std::move(via_master));
    }
    // Give EccDB's materialized input a deterministic order without changing
    // the shared router comparator or the legacy iDB input order. The router
    // still applies its own geometric priorities with an unstable sort.
    auto& via_masters = layer_via_master_list.front();
    std::sort(via_masters.begin(), via_masters.end(),
              [](const ViaMaster& lhs, const ViaMaster& rhs) { return lhs.get_via_name() < rhs.get_via_name(); });
  }
}

}  // namespace irt::eccdb_detail

// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences; Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

#include "FPInterfaceEccdbDetail.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <stdexcept>

#include "Database.hpp"
#include "design/DesignStore.h"
#include "context/DatabaseContext.h"
#include "service/geometry/PhysicalDesignService.h"
#include "tech/TechStore.h"
#include "tech/routing_layer/storage/RoutingLayerStorage.h"

namespace ifp {
namespace {
// IO bridges need the worst spacing of independent wires, including line ends.
// Mesh and via checks query only rules that apply at their actual width and PRL.
void importSpacing(const eccdb::PhysicalDesignService& physical, eccdb::TechRoutingLayerId layer, RoutingLayer& target)
{
  const auto& storage = physical.tech().routingLayerStorage();
  target.set_spacing(physical.routingSpacing(layer, 0));
  int32_t spacing = std::max(0, target.get_spacing());
  for (auto id : storage.spacingRules(layer)) {
    spacing = std::max(spacing, storage.rule(id).min_spacing);
  }
  for (auto id : storage.prlSpacingTableRules(layer)) {
    for (auto cell : storage.prlSpacingTableCells(id)) {
      spacing = std::max(spacing, cell);
    }
  }
  for (auto id : storage.endOfLineSpacingRules(layer)) {
    const auto& rule = storage.rule(id);
    spacing = std::max(spacing, rule.min_spacing);
    if (rule.flags & eccdb::TechRoutingEndOfLineSpacingRuleFlag::kHasParallelEdge) {
      spacing = std::max(spacing, rule.parallel_space);
    }
  }
  for (auto id : storage.lef58SpacingEolRules(layer)) {
    const auto& rule = storage.rule(id);
    spacing = std::max(spacing, rule.eol_space);
    if (rule.flags & eccdb::TechRoutingLef58SpacingEolRuleFlag::kHasParallelEdge) {
      spacing = std::max(spacing, rule.parallel_space);
    }
    if (rule.flags & eccdb::TechRoutingLef58SpacingEolRuleFlag::kHasEndToEnd) {
      spacing = std::max(spacing, rule.end_to_end_space);
    }
  }
  target.set_io_spacing(spacing);

  int64_t area = 0;
  for (auto id : storage.minEncloseAreaRules(layer)) {
    area = std::max(area, storage.rule(id).area);
  }
  if (area > std::numeric_limits<int32_t>::max()) {
    throw std::overflow_error("iFP MINENCLOSEDAREA exceeds the supported DBU range on " + target.get_name());
  }
  target.set_min_enclosed_area(static_cast<int32_t>(area));
}
}  // namespace

int32_t EccdbFpSource::routingLayerSpacing(const std::string& name, int32_t width, int32_t parallel_length)
{
  const eccdb::PhysicalDesignService physical{*_database_context};
  const auto id = physical.tech().findLayer(name);
  if (!id || physical.layerKind(id) != eccdb::GeometryLayerKind::kRouting) {
    return 0;  // FPInterface retains the work model's base spacing.
  }
  const auto layer = eccdb::TechRoutingLayerId{id.entity()};
  const auto& storage = physical.tech().routingLayerStorage();
  int32_t spacing = 0;
  for (auto id : storage.spacingRules(layer)) {
    const auto& rule = storage.rule(id);
    if (rule.type == eccdb::TechRoutingSpacingType::kDefault
        || (rule.type == eccdb::TechRoutingSpacingType::kRange && width >= rule.min_width && (rule.max_width < 0 || width <= rule.max_width))) {
      spacing = std::max(spacing, rule.min_spacing);
    }
  }
  for (auto id : storage.prlSpacingTableRules(layer)) {
    spacing = std::max(spacing, storage.prlSpacingFor(id, width, width, parallel_length));
  }
  return spacing;
}

void eccdb_detail::importRoutingLayers(const eccdb::PhysicalDesignService& physical, Database& database)
{
  physical.forEachRoutingLayer([&](eccdb::TechRoutingLayerId layer, uint32_t sequence_index, uint32_t routing_level,
                                   const eccdb::TechLayerInfo& layer_info, const eccdb::TechRoutingLayer& source) {
    RoutingLayer target;
    target.set_name(layer_info.name);
    // Like iDB's routing-layer ID, this is a routing-only ordinal; order
    // includes cut/other layers. Neither field is an EccDB entity ID.
    target.set_layer_idx(static_cast<int32_t>(routing_level - 1));
    target.set_order(static_cast<int32_t>(sequence_index));
    target.set_pitch_x(source.pitch_x);
    target.set_pitch_y(source.pitch_y);
    target.set_offset_x(source.offset_x);
    target.set_offset_y(source.offset_y);
    target.set_min_width(source.min_width > 0 ? source.min_width : source.width);
    target.set_max_width(source.max_width);
    target.set_wire_width(source.width > 0 ? source.width : target.get_min_width());
    const auto positive = [](double value) { return std::isfinite(value) && value > 0 ? value : 0.0; };
    target.set_resistance_per_sq(positive(source.resistance));
    target.set_capacitance_per_sq_um(positive(source.capacitance));
    target.set_edge_capacitance_per_um(positive(source.edge_capacitance));
    target.set_min_area(std::max<int64_t>(source.area, 0));
    importSpacing(physical, layer, target);
    target.set_prefer_track_offset(source.direction == eccdb::TechRoutingDirection::kHorizontal ? source.offset_y : source.offset_x);
    target.set_prefer_track_pitch(source.direction == eccdb::TechRoutingDirection::kHorizontal ? source.pitch_y : source.pitch_x);
    target.set_nonprefer_track_pitch(source.direction == eccdb::TechRoutingDirection::kHorizontal ? source.pitch_x : source.pitch_y);
    target.set_prefer_direction(source.direction == eccdb::TechRoutingDirection::kHorizontal
                                    ? Direction::kHorizontal
                                    : (source.direction == eccdb::TechRoutingDirection::kVertical ? Direction::kVertical : Direction::kNone));
    int32_t vertical = -1;
    int32_t horizontal = -1;
    physical.design().floorplanStorage().forEachTrackGrid(layer, [&](auto, const eccdb::DesignTrackGrid& grid) {
      const bool x_axis = grid.axis == eccdb::DesignAxis::kX;
      (x_axis ? vertical : horizontal) = grid.step;
      if (x_axis == (source.direction == eccdb::TechRoutingDirection::kVertical)) {
        target.set_prefer_track_pitch(grid.step);
      } else {
        target.set_nonprefer_track_pitch(grid.step);
      }
    });
    if (vertical > 0 || horizontal > 0) {
      auto& track = database.get_track_list().emplace_back();
      track.set_layer_name(layer_info.name);
      track.set_x_pitch(vertical);
      track.set_y_pitch(horizontal);
    }
    database.get_routing_layer_list().push_back(std::move(target));
  });
}
}  // namespace ifp

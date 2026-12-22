// SPDX-License-Identifier: MulanPSL-2.0
#include "routing/RouteEditDetail.h"
#include "tech/TechStore.h"

namespace eccdb::route_edit {
namespace {

DesignWireVia between(const PhysicalDesignService& physical, RoutingService& routing, TechRoutingLayerId bottom, TechRoutingLayerId top,
                      uint32_t rows, uint32_t cols)
{
  const auto matches = [&](const auto& b, const auto& t) { return b.entity == bottom.entity() && t.entity == top.entity(); };
  if (rows == 1 && cols == 1) {
    const auto& storage = physical.design().routingStorage();
    DesignViaId local;
    for (auto id : storage.vias()) {
      const auto layers = storage.viaRoutingLayers({}, id);
      if (!layers || !(((*layers)[0] == bottom && (*layers)[1] == top) || ((*layers)[1] == bottom && (*layers)[0] == top)))
        continue;
      const auto& via = storage.via(id);
      if (via.flags & DesignViaFlag::kGenerated) {
        if (via.generated.row_count != 1 || via.generated.column_count != 1)
          continue;
      } else if (!via.polygons.empty() || std::ranges::count_if(via.rectangles, [&](const auto& r) {
                                            return physical.layerKind(r.layer) == GeometryLayerKind::kCut;
                                          }) != 1) {
        continue;
      }
      local = id;
      break;
    }
    TechViaMasterId selected;
    physical.forEachTechVia([&](auto id, const auto& master, const auto& geometry) {
      if (matches(geometry.bottom_layer, geometry.top_layer) && geometry.cut_geometry.rects.size() == 1
          && ((!local && !selected) || (master.flags & TechViaMasterFlag::kDefault)))
        selected = id;
    });
    if (selected)
      return {.tech_via = selected};
    if (local)
      return {.design_via = local};
  }

  DesignVia via;
  physical.forEachTechViaRuleGenerate([&](auto id, const auto& rule, const auto& b, const auto& cut, const auto& t) {
    if (!matches(b.layer, t.layer) || (!via.name.empty() && !rule.isDefault()))
      return;
    const auto sx = checkedDbu(int64_t{cut.cut_rect.ur_x} - cut.cut_rect.ll_x);
    const auto sy = checkedDbu(int64_t{cut.cut_rect.ur_y} - cut.cut_rect.ll_y);
    if (sx <= 0 || sy <= 0 || cut.spacing_x < sx || cut.spacing_y < sy)
      return;
    // LEF VIARULE SPACING is pitch; DEF CUTSPACING is edge-to-edge.
    int32_t gap_x = cut.spacing_x - sx, gap_y = cut.spacing_y - sy;
    physical.forEachCutSpacingRule(cut.layer, [&](auto, const auto& spacing) {
      if (!spacing.flags) {
        gap_x = std::max(gap_x, spacing.spacing);
        gap_y = std::max(gap_y, spacing.spacing);
      } else if (spacing.flags == TechCutSpacingRuleFlag::kCenterToCenter) {
        gap_x = std::max(gap_x, spacing.spacing - sx);
        gap_y = std::max(gap_y, spacing.spacing - sy);
      }
    });
    const auto enclosure = [&](auto layer, const auto& spec) {
      const auto lo = std::min(spec.enclosure_overhang1, spec.enclosure_overhang2);
      const auto hi = std::max(spec.enclosure_overhang1, spec.enclosure_overhang2);
      return physical.routingLayer(layer).direction == TechRoutingDirection::kVertical ? Point{lo, hi} : Point{hi, lo};
    };
    const auto lower = enclosure(bottom, b);
    const auto upper = enclosure(top, t);
    via = DesignVia{.name = "ECCDB_" + rule.name + "_" + std::to_string(rows) + "x" + std::to_string(cols),
                    .flags = DesignViaFlag::kGenerated,
                    .generated = {.via_rule = id,
                                  .bottom_layer = bottom,
                                  .cut_layer = cut.layer,
                                  .top_layer = top,
                                  .flags = DesignGeneratedViaFlag::kHasRowCol,
                                  .cut_size_x = sx,
                                  .cut_size_y = sy,
                                  .cut_spacing_x = gap_x,
                                  .cut_spacing_y = gap_y,
                                  .bottom_enclosure_x = lower.x,
                                  .bottom_enclosure_y = lower.y,
                                  .top_enclosure_x = upper.x,
                                  .top_enclosure_y = upper.y,
                                  .row_count = rows,
                                  .column_count = cols}};
  });
  if (via.name.empty())
    throw std::invalid_argument("No compatible via master or GENERATE rule");
  if (auto existing = routing.findVia(via.name)) {
    const auto& stored = routing.via(existing);
    const auto& a = stored.generated;
    const auto& b = via.generated;
    if (stored.flags != via.flags || a.via_rule != b.via_rule || a.flags != b.flags || a.row_count != rows || a.column_count != cols
        || a.bottom_layer != bottom || a.top_layer != top || a.cut_layer != b.cut_layer || a.cut_size_x != b.cut_size_x
        || a.cut_size_y != b.cut_size_y || a.cut_spacing_x != b.cut_spacing_x || a.cut_spacing_y != b.cut_spacing_y
        || a.bottom_enclosure_x != b.bottom_enclosure_x || a.bottom_enclosure_y != b.bottom_enclosure_y
        || a.top_enclosure_x != b.top_enclosure_x || a.top_enclosure_y != b.top_enclosure_y)
      throw std::invalid_argument("Generated via name collision");
    return {.design_via = existing};
  }
  if (physical.tech().viaMasterStorage().findViaMaster(via.name))
    throw std::invalid_argument("Generated via name collision");
  return {.design_via = routing.createVia(std::move(via))};
}
}  // namespace

std::vector<DesignRouteShape> vias(DatabaseContext& context, const RouteEditOperation& op)
{
  if (!op.at || !op.rows || !op.cols || uint64_t{op.rows} * op.cols > 65536)
    throw std::invalid_argument("Invalid via location or array dimensions");
  const PhysicalDesignService physical(context);
  RoutingService routing(context);
  std::vector<DesignRouteShape> result;
  auto append = [&](TechRoutingLayerId entry, TechRoutingLayerId exit, DesignWireVia via) {
    result.push_back({.layer = entry, .geometry = DesignRouteVia{{*op.at}, via, exit}});
  };
  if (!op.via_master.empty()) {
    DesignWireVia via;
    via.design_via = routing.findVia(op.via_master);
    if (!via.design_via)
      via.tech_via = physical.tech().viaMasterStorage().findViaMaster(op.via_master);
    if (!via.tech_via && !via.design_via)
      throw std::invalid_argument("via_master_not_found");
    auto layers = physical.routingViaLayers(via.tech_via, via.design_via);
    auto entry = layers.bottom, exit = layers.top;
    if (!op.from_layer.empty() || !op.to_layer.empty()) {
      if (routingLayer(physical, op.from_layer) == exit)
        std::swap(entry, exit);
      if (routingLayer(physical, op.from_layer) != entry || routingLayer(physical, op.to_layer) != exit)
        throw std::invalid_argument("via_master layer mismatch");
    }
    // Array requests may use a single-cut master to select the layer
    // pair. Preserve an explicitly named generated master when it fits.
    auto matches = [&](const auto& formula) { return formula.row_count == op.rows && formula.column_count == op.cols; };
    const auto& masters = physical.tech().viaMasterStorage();
    const bool already_sized = via.tech_via
        ? masters.hasGeneratedViaMaster(via.tech_via) && matches(masters.generatedViaMaster(via.tech_via))
        : (routing.via(via.design_via).flags & DesignViaFlag::kGenerated) && matches(routing.via(via.design_via).generated);
    if ((op.rows != 1 || op.cols != 1) && !already_sized)
      via = between(physical, routing, layers.bottom, layers.top, op.rows, op.cols);
    append(entry, exit, via);
  } else {
    const auto from = routingLayer(physical, op.from_layer);
    const auto to = routingLayer(physical, op.to_layer);
    if (from == to)
      throw std::invalid_argument("Identical via layers");
    std::vector<TechRoutingLayerId> stack;
    physical.forEachRoutingLayer([&](auto id, auto, auto, const auto&, const auto&) { stack.push_back(id); });
    auto entry = std::ranges::find(stack, from), exit = std::ranges::find(stack, to);
    if (entry == stack.end() || exit == stack.end())
      throw std::invalid_argument("Invalid via layers");
    while (entry != exit) {
      auto next = entry + (entry < exit ? 1 : -1);
      append(*entry, *next, between(physical, routing, *std::min(entry, next), *std::max(entry, next), op.rows, op.cols));
      entry = next;
    }
  }
  return result;
}
}  // namespace eccdb::route_edit

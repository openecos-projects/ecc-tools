// SPDX-License-Identifier: MulanPSL-2.0
#include "Technology.hpp"

#include "FPInterface.hpp"
#include "adapters/ifp/FPInterfaceEccdb.h"
#include "tech/routing_layer/model/RoutingLayerComponents.h"
#include "tech/routing_layer/model/RoutingRuleComponents.h"
#include "tech/via_rule_generate/model/ViaRuleGenerateComponents.h"

namespace ifp {

Technology::Technology(int32_t grid)
{
  _technology.globalStorage().setManufacturingGrid(grid);
  eccdb::adapters::bindFpSource(FPI, _context);
  FPI.resetPGViaAdjustment();
}

Technology::~Technology()
{
  FPI.resetPGViaAdjustment();
  eccdb::adapters::bindFpSource(FPI, nullptr);
}

void Technology::addVia(const std::string& bottom_name, const std::string& cut_name, const std::string& top_name, int32_t half, int32_t pitch,
                        int32_t bx, int32_t by, int32_t tx, int32_t ty)
{
  const auto previous = _technology.findLayer(bottom_name);
  const auto bottom = previous ? eccdb::TechRoutingLayerId{previous.entity()} : _technology.createRoutingLayer({.name = bottom_name}, {});
  const auto cut = _technology.createCutLayer({.name = cut_name}, {.width = 2 * half});
  const auto top = _technology.createRoutingLayer({.name = top_name}, {});
  static_cast<void>(_technology.viaRuleGenerateStorage().createViaRuleGenerate(
      {.name = cut_name + "_RULE"},
      {.layer = bottom,
       .flags = eccdb::TechViaRuleGenerateRoutingLayerFlag::kHasEnclosure,
       .enclosure_overhang1 = bx,
       .enclosure_overhang2 = by},
      {.layer = cut,
       .flags = eccdb::TechViaRuleGenerateCutLayerFlag::kHasRect | eccdb::TechViaRuleGenerateCutLayerFlag::kHasSpacing,
       .cut_rect = {-half, -half, half, half},
       .spacing_x = pitch,
       .spacing_y = pitch},
      {.layer = top,
       .flags = eccdb::TechViaRuleGenerateRoutingLayerFlag::kHasEnclosure,
       .enclosure_overhang1 = tx,
       .enclosure_overhang2 = ty}));
}

void Technology::setWideSpacing(const std::string& name)
{
  const auto layer = eccdb::TechRoutingLayerId{_technology.findLayer(name).entity()};
  static_cast<void>(_technology.routingLayerStorage().addPrlSpacingTableRule(
      layer, {.widths = {0, 800}, .parallel_run_lengths = {0}, .cells = {100, 1500}}));
}

}  // namespace ifp

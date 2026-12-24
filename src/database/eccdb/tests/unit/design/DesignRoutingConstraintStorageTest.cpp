// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences; Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

#include <gtest/gtest.h>

#include <iterator>
#include <stdexcept>
#include <variant>
#include <vector>

#include "DesignTestFixture.h"
#include "tech/cut_layer/storage/CutLayerStorage.h"
#include "tech/routing_layer/storage/RoutingLayerStorage.h"
#include "tech/via_rule_generate/storage/ViaRuleGenerateStorage.h"

namespace eccdb {
namespace {

TEST_F(DesignStorageTest, StoresWireShapesAndStandaloneNetGeometry)
{
  auto& netlist = design.netlistStorage();
  auto& routing = design.routingStorage();
  const auto net = netlist.createSpecialNet(DesignNet{.name = "n1"});
  const auto local_via = routing.createVia(
      DesignVia{.name = "LOCAL_VIA", .rectangles = {{.layer = layer, .rectangle = {-5, -5, 5, 5}}}});
  const auto geometry_via = routing.createVia(
      DesignVia{.name = "GEOMETRY_VIA", .rectangles = {{.layer = layer, .rectangle = {-4, -4, 4, 4}}}});

  const auto wire = routing.createWire(DesignWire{.net = net, .status = DesignWireStatus::kRouted});
  const auto segment = routing.createShape(
      wire,
      DesignRouteShape{.wire = wire,
                       .layer = routing_layer,
                       .flags = DesignWirePathFlag::kHasWidth,
                       .source_path = 0,
                       .geometry = DesignRouteSegment{.begin = {.position = {0, 0}},
                                                      .end = {.position = {100, 0}}}},
      DesignRouteShapeAttributes{.width = 20});
  const auto via = routing.createShape(
      wire,
      DesignRouteShape{.wire = wire,
                       .layer = routing_layer,
                       .flags = DesignWirePathFlag::kHasWidth,
                       .source_path = 0,
                       .geometry = DesignRouteVia{.origin = {.position = {100, 0}},
                                                  .via = {.design_via = local_via},
                                                  .exit_layer = routing_layer}},
      DesignRouteShapeAttributes{.width = 20});
  const auto patch = routing.createShape(
      wire,
      DesignRouteShape{.wire = wire,
                       .layer = routing_layer,
                       .flags = DesignWirePathFlag::kHasWidth,
                       .source_path = 1,
                       .geometry = DesignRoutePatch{.anchor = {.position = {120, 0}},
                                                    .rectangle = {118, -2, 122, 2}}},
      DesignRouteShapeAttributes{.width = 20});

  ASSERT_EQ(routing.shapeIds(wire), (std::vector<DesignRouteShapeId>{segment, via, patch}));
  EXPECT_EQ(routing.shape(segment).source_path, 0u);
  EXPECT_EQ(routing.shape(patch).source_path, 1u);
  // SPECIALNETS points default to zero extension along the segment.
  EXPECT_EQ(routing.shapeBoundingBox(segment), (Rect{0, -10, 100, 10}));
  EXPECT_EQ(routing.shapeBoundingBox(patch), (Rect{118, -2, 122, 2}));

  const auto special_rectangle
      = routing.appendNetShape(net, DesignNetRectangle{.layer = routing_layer, .rectangle = {0, 0, 20, 20}});
  const auto special_polygon = routing.appendNetShape(
      net, DesignNetPolygon{.layer = routing_layer, .points = {{0, 0}, {20, 0}, {20, 20}}});
  const auto special_via
      = routing.appendNetShape(net, DesignNetVia{.design_via = geometry_via, .origins = {{10, 10}, {30, 10}}});
  ASSERT_NE(routing.netGeometry(net), nullptr);
  ASSERT_EQ(routing.netGeometry(net)->shapes.size(), 3u);
  EXPECT_EQ(std::get<DesignNetVia>(routing.netShapes(net).back().shape).origins.size(), 2u);
  EXPECT_FALSE(routing.destroyVia(local_via));
  EXPECT_FALSE(routing.destroyVia(geometry_via));

  EXPECT_TRUE(routing.destroyWire(wire));
  EXPECT_TRUE(routing.destroyNetShape(net, special_rectangle));
  EXPECT_TRUE(routing.destroyNetShape(net, special_polygon));
  EXPECT_TRUE(routing.destroyNetShape(net, special_via));
  EXPECT_TRUE(routing.destroyVia(local_via));
  EXPECT_TRUE(netlist.destroyNet(net));
  EXPECT_TRUE(routing.destroyVia(geometry_via));
}

TEST_F(DesignStorageTest, ShapeCrudUpdatesGeometryWithoutDroppingAttributes)
{
  auto& netlist = design.netlistStorage();
  auto& routing = design.routingStorage();
  const auto net = netlist.createSpecialNet(DesignNet{.name = "signal"});
  const auto wire = routing.createWire(DesignWire{.net = net});
  const auto shape = routing.createShape(
      wire,
      DesignRouteShape{.wire = wire,
                       .layer = routing_layer,
                       .flags = DesignWirePathFlag::kHasWidth | DesignWirePathFlag::kHasMask,
                       .geometry = DesignRouteSegment{.begin = {.position = {10, 20}},
                                                      .end = {.position = {30, 20}}}},
      DesignRouteShapeAttributes{.width = 20, .mask = 3});

  auto edited = routing.shape(shape);
  std::get<DesignRouteSegment>(edited.geometry).end.position = {50, 20};
  routing.updateShape(shape, std::move(edited));
  EXPECT_EQ(std::get<DesignRouteSegment>(routing.shape(shape).geometry).end.position, (Point{50, 20}));
  ASSERT_NE(routing.shapeAttributes(shape), nullptr);
  EXPECT_EQ(routing.shapeAttributes(shape)->width, 20);
  EXPECT_EQ(routing.shapeAttributes(shape)->mask, 3u);
  EXPECT_EQ(routing.shapeBoundingBox(shape), (Rect{10, 10, 50, 30}));

  EXPECT_TRUE(routing.destroyShape(shape));
  EXPECT_FALSE(routing.contains(shape));
  EXPECT_TRUE(routing.destroyWire(wire));
  EXPECT_TRUE(netlist.destroyNet(net));
}

TEST_F(DesignStorageTest, ViaShapeKeepsDesignViaAliveUntilWireIsDestroyed)
{
  auto& netlist = design.netlistStorage();
  auto& routing = design.routingStorage();
  const auto net = netlist.createNet(DesignNet{.name = "signal"});
  const auto design_via = routing.createVia(
      DesignVia{.name = "WIRE_VIA", .rectangles = {{.layer = layer, .rectangle = {-2, -2, 2, 2}}}});
  const auto wire = routing.createWire(DesignWire{.net = net});
  const auto shape = routing.createShape(wire,
                                         DesignRouteShape{.wire = wire,
                                                          .layer = routing_layer,
                                                          .geometry = DesignRouteVia{.origin = {.position = {100, 200}},
                                                                                     .via = {.design_via = design_via},
                                                                                     .exit_layer = routing_layer}});
  EXPECT_TRUE(routing.contains(shape));

  EXPECT_FALSE(routing.destroyVia(design_via));
  EXPECT_TRUE(routing.destroyWire(wire));
  EXPECT_TRUE(routing.destroyVia(design_via));
  EXPECT_TRUE(netlist.destroyNet(net));
}

void rejectRoutingDefinition()
{
  throw std::runtime_error("routing definition observer rejected publication");
}

TEST_F(DesignStorageTest, FailedRoutingDefinitionConstructionReclaimsEntitiesAndAllowsRetry)
{
  auto& routing = design.routingStorage();
  auto& registry = design.designRegistry().registry();
  const DesignVia via{.name = "LOCAL", .rectangles = {{.layer = layer, .rectangle = {-1, -1, 1, 1}}}};
  const DesignNonDefaultRule rule{.name = "WIDE", .layer_rules = {{.layer = layer, .width = 8}}};
  const auto live = registry.storage<DesignEntity>().free_list();
  const auto epoch = routing.geometryEpoch();
  {
    entt::scoped_connection reject_via{registry.on_construct<DesignVia>().connect<&rejectRoutingDefinition>()};
    entt::scoped_connection reject_rule{registry.on_construct<DesignNonDefaultRule>().connect<&rejectRoutingDefinition>()};
    EXPECT_THROW((void) routing.createVia(via), std::runtime_error);
    EXPECT_EQ(registry.storage<DesignEntity>().free_list(), live);
    EXPECT_THROW((void) routing.createNonDefaultRule(rule), std::runtime_error);
    EXPECT_EQ(registry.storage<DesignEntity>().free_list(), live);
  }
  EXPECT_EQ(routing.geometryEpoch(), epoch);
  EXPECT_EQ(routing.viaCount(), 0u);
  EXPECT_EQ(routing.nonDefaultRuleCount(), 0u);
  EXPECT_FALSE(routing.findVia(via.name));
  EXPECT_FALSE(routing.findNonDefaultRule(rule.name));
  const auto via_id = routing.createVia(via);
  const auto rule_id = routing.createNonDefaultRule(rule);
  EXPECT_EQ(routing.findVia(via.name), via_id);
  EXPECT_EQ(routing.findNonDefaultRule(rule.name), rule_id);
}

TEST_F(DesignStorageTest, FixedViaRejectsEachGeneratedFieldWithoutChangingGeometry)
{
  auto& routing = design.routingStorage();
  const auto cut = TechCutLayerStorage{tech}.createLayer({.name = "V1"}, {});
  const auto top = TechRoutingLayerStorage{tech}.createLayer({.name = "M2"}, {});
  const auto rule = ViaRuleGenerateStorage{tech}.createViaRuleGenerate(
      {.name = "GEN12"}, {.layer = routing_layer},
      {.layer = cut, .flags = TechViaRuleGenerateCutLayerFlag::kHasRect | TechViaRuleGenerateCutLayerFlag::kHasSpacing,
       .cut_rect = {-1, -1, 1, 1}, .spacing_x = 4, .spacing_y = 4}, {.layer = top});
  const DesignVia fixed{.name = "FIXED", .rectangles = {{.layer = layer, .rectangle = {-1, -1, 1, 1}}}};
  const auto id = routing.createVia(fixed);
  const auto epoch = routing.geometryEpoch();
  const DesignGeneratedVia invalid[] = {
      {.via_rule = rule}, {.bottom_layer = routing_layer}, {.cut_layer = cut}, {.top_layer = top},
      {.flags = DesignGeneratedViaFlag::kHasOrigin}, {.cut_size_x = 1}, {.cut_size_y = 1},
      {.cut_spacing_x = 1}, {.cut_spacing_y = 1}, {.bottom_enclosure_x = 1}, {.bottom_enclosure_y = 1},
      {.top_enclosure_x = 1}, {.top_enclosure_y = 1}, {.row_count = 2}, {.column_count = 2},
      {.origin = {1, 0}}, {.bottom_offset = {1, 0}}, {.top_offset = {0, 1}}, {.cut_pattern = "CUT"}};
  for (std::size_t index = 0; index < std::size(invalid); ++index) {
    SCOPED_TRACE(index);
    auto edit = fixed;
    edit.generated = invalid[index];
    EXPECT_THROW(routing.updateVia(id, edit), std::invalid_argument);
    EXPECT_EQ(routing.geometryEpoch(), epoch);
    EXPECT_EQ(routing.via(id).rectangles, fixed.rectangles);
  }
  EXPECT_NO_THROW(routing.validateRestoredRoutingState());
}

TEST_F(DesignStorageTest, NonDefaultLayerRulesValidateReferencesWidthsOptionalFieldsAndUniqueness)
{
  auto& routing = design.routingStorage();
  const auto top = TechRoutingLayerStorage{tech}.createLayer({.name = "M2"}, {});
  const auto cut = TechCutLayerStorage{tech}.createLayer({.name = "V1"}, {});
  const auto other_cut = TechCutLayerStorage{tech}.createLayer({.name = "V2"}, {});
  const auto stale = tech.registry().create();
  tech.registry().destroy(stale);
  const auto id = routing.createNonDefaultRule({.name = "WIDE", .layer_rules = {{.layer = layer, .width = 8}}});
  const auto epoch = routing.geometryEpoch();
  constexpr auto diagonal = DesignNdrLayerRuleFlag::kHasDiagWidth;
  constexpr auto spacing = DesignNdrLayerRuleFlag::kHasSpacing;
  constexpr auto extension = DesignNdrLayerRuleFlag::kHasWireExtension;
  const DesignNdrLayerRule invalid[] = {
      {.width = 8}, {.layer = TechLayerId{stale}, .width = 8}, {.layer = TechLayerId{tech_via.entity()}, .width = 8},
      {.layer = layer, .width = 0}, {.layer = layer, .flags = 1u << 31, .width = 8},
      {.layer = layer, .flags = diagonal, .width = 8}, {.layer = layer, .width = 8, .diag_width = 1},
      {.layer = layer, .flags = spacing, .width = 8, .spacing = -1}, {.layer = layer, .width = 8, .spacing = 1},
      {.layer = layer, .flags = extension, .width = 8, .wire_extension = -1}, {.layer = layer, .width = 8, .wire_extension = 1}};
  for (std::size_t index = 0; index < std::size(invalid); ++index) {
    SCOPED_TRACE(index);
    EXPECT_THROW(routing.updateNonDefaultRule(id, {.name = "BAD", .layer_rules = {invalid[index]}}), std::invalid_argument);
  }
  const DesignNdrLayerRule first{.layer = layer, .flags = diagonal | spacing | extension, .width = 10, .diag_width = 1};
  EXPECT_THROW(routing.updateNonDefaultRule(id, {.name = "BAD", .layer_rules = {first, first}}), std::invalid_argument);
  EXPECT_EQ(routing.geometryEpoch(), epoch);
  EXPECT_FALSE(routing.findNonDefaultRule("BAD"));
  EXPECT_EQ(routing.findNonDefaultRule("WIDE"), id);
  ASSERT_EQ(routing.nonDefaultRule(id).layer_rules.size(), 1u);
  EXPECT_EQ(routing.nonDefaultRule(id).layer_rules.front().width, 8);
  routing.updateNonDefaultRule(id, {.name = "WIDE", .layer_rules = {first, {.layer = TechLayerId{top.entity()}, .width = 12}},
                                    .min_cuts = {{.layer = cut, .cut_count = 1}, {.layer = other_cut, .cut_count = 2}}});
  const auto& installed = routing.nonDefaultRule(id);
  ASSERT_EQ(installed.layer_rules.size(), 2u);
  EXPECT_EQ(installed.layer_rules.front().flags, first.flags);
  EXPECT_EQ(installed.layer_rules.back().width, 12);
  ASSERT_EQ(installed.min_cuts.size(), 2u);
  EXPECT_EQ(installed.min_cuts.back().layer, other_cut);
  EXPECT_GT(routing.geometryEpoch(), epoch);
}

TEST_F(DesignStorageTest, BlockPinProtectsOnlyReferencedDesignViaUntilPinUpdate)
{
  auto& netlist = design.netlistStorage();
  auto& routing = design.routingStorage();
  const auto owner = netlist.createBlockTerm({.name = "PIN"});
  const auto used = routing.createVia({.name = "USED", .rectangles = {{.layer = layer, .rectangle = {-1, -1, 1, 1}}}});
  const auto other = routing.createVia({.name = "OTHER", .rectangles = {{.layer = layer, .rectangle = {-2, -2, 2, 2}}}});
  const auto pin = netlist.createBlockPin(owner, {.vias = {{.tech_via = tech_via}, {.design_via = used}}});
  EXPECT_FALSE(routing.destroyVia(used));
  EXPECT_TRUE(routing.destroyVia(other));
  ASSERT_EQ(netlist.blockPin(pin).vias.size(), 2u);
  EXPECT_EQ(netlist.blockPin(pin).vias.back().design_via, used);
  netlist.updateBlockPin(pin, {.vias = {{.tech_via = tech_via}}});
  EXPECT_TRUE(routing.destroyVia(used));
  EXPECT_FALSE(routing.findVia("USED"));
  EXPECT_NO_THROW(netlist.validateRestoredBlockPins());
}

TEST_F(DesignStorageTest, StandaloneShapesRequireLiveSpecialNetAndAvailableLocalIds)
{
  auto& routing = design.routingStorage();
  auto& netlist = design.netlistStorage();
  const auto stale = netlist.createSpecialNet({.name = "OLD"});
  ASSERT_TRUE(netlist.destroyNet(stale));
  const auto regular = netlist.createNet({.name = "SIG"});
  const auto net = netlist.createSpecialNet({.name = "VDD"});
  const auto wire = routing.createWire({.net = net});
  const DesignNetId foreign{wire.entity()};
  EXPECT_THROW((void) routing.netGeometry({}), std::out_of_range);
  EXPECT_THROW((void) routing.netGeometry(stale), std::out_of_range);
  EXPECT_THROW((void) routing.netGeometry(foreign), std::out_of_range);
  EXPECT_FALSE(routing.destroyNetShape(regular, {0}));
  EXPECT_FALSE(routing.destroyNetShape(net, {0}));

  const auto first = routing.appendNetShape(net, DesignNetRectangle{.layer = routing_layer, .rectangle = {0, 0, 2, 3}});
  auto& geometry = routing.designRegistry().registry().get<DesignNetGeometry>(net.entity());
  geometry.next_shape_id = UINT64_MAX - 1;
  const auto last = routing.appendNetShape(net, DesignNetVia{.tech_via = tech_via, .origins = {{1, 1}}});
  EXPECT_EQ(last.value, UINT64_MAX - 1);
  const auto before = routing.geometryEpoch();
  const auto reject = [&](const auto& value) {
    EXPECT_THROW((void) routing.appendNetShape(stale, value), std::out_of_range);
    EXPECT_THROW((void) routing.appendNetShape(foreign, value), std::out_of_range);
    EXPECT_THROW((void) routing.appendNetShape(regular, value), std::invalid_argument);
    EXPECT_THROW((void) routing.appendNetShape(net, value), std::overflow_error);
  };
  reject(DesignNetRectangle{.layer = routing_layer, .rectangle = {0, 0, 1, 1}});
  reject(DesignNetPolygon{.layer = routing_layer, .points = {{0, 0}, {3, 1}, {1, 3}}});
  reject(DesignNetVia{.tech_via = tech_via, .origins = {{1, 1}}});
  EXPECT_FALSE(routing.destroyNetShape(net, {}));
  EXPECT_EQ(routing.geometryEpoch(), before);
  ASSERT_EQ(routing.netShapes(net).size(), 2u);
  ASSERT_TRUE(routing.destroyNetShape(net, first));
  EXPECT_FALSE(routing.destroyNetShape(net, first));
  EXPECT_EQ(routing.netShapes(net).front().id, last);
  routing.clearNetGeometry(net);
  EXPECT_TRUE(routing.netShapes(net).empty());
  EXPECT_EQ(geometry.next_shape_id, UINT64_MAX);
  EXPECT_NO_THROW(routing.validateRestoredRoutingState());
}

TEST_F(DesignStorageTest, StandaloneShapeRejectsInconsistentStatusMaskShapeAndShieldBeforePublication)
{
  auto& routing = design.routingStorage();
  const auto net = design.netlistStorage().createSpecialNet({.name = "VSS"});
  const DesignNetRectangle rectangle{.layer = routing_layer, .rectangle = {-2, -3, 2, 3}};
  const auto before = routing.geometryEpoch();
  auto invalid = rectangle;
  invalid.route_status = DesignWireStatus::kNoShield;
  EXPECT_THROW((void) routing.appendNetShape(net, invalid), std::invalid_argument);
  invalid.route_status = DesignWireStatus::kShield;
  EXPECT_THROW((void) routing.appendNetShape(net, invalid), std::invalid_argument);
  invalid = rectangle;
  invalid.shield_net = "SIG";
  EXPECT_THROW((void) routing.appendNetShape(net, invalid), std::invalid_argument);
  invalid = rectangle;
  for (const auto flag : {1u << 31, DesignNetGeometryFlag::kHasMask, DesignNetGeometryFlag::kHasShape}) {
    SCOPED_TRACE(flag);
    invalid.flags = flag;
    EXPECT_THROW((void) routing.appendNetShape(net, invalid), std::invalid_argument);
  }
  invalid = rectangle;
  invalid.shape = "STRIPE";
  EXPECT_THROW((void) routing.appendNetShape(net, invalid), std::invalid_argument);
  invalid = rectangle;
  invalid.mask = 1;
  EXPECT_THROW((void) routing.appendNetShape(net, invalid), std::invalid_argument);
  EXPECT_EQ(routing.geometryEpoch(), before);
  EXPECT_EQ(routing.netGeometry(net), nullptr);

  for (const auto status : {DesignWireStatus::kRouted, DesignWireStatus::kFixed, DesignWireStatus::kCover, DesignWireStatus::kShield}) {
    auto valid = rectangle;
    valid.route_status = status;
    if (status == DesignWireStatus::kShield) valid.shield_net = "SIG";
    valid.flags = DesignNetGeometryFlag::kHasMask | DesignNetGeometryFlag::kHasShape;
    valid.mask = 2;
    valid.shape = "STRIPE";
    const auto id = routing.appendNetShape(net, valid);
    const auto& record = routing.netShapes(net).back();
    EXPECT_EQ(record.id, id);
    const auto& stored = std::get<DesignNetRectangle>(record.shape);
    EXPECT_EQ(stored.route_status, status);
    EXPECT_EQ(stored.shield_net, valid.shield_net);
    EXPECT_EQ(stored.mask, 2u);
    EXPECT_EQ(stored.shape, "STRIPE");
  }
}

TEST_F(DesignStorageTest, StandaloneNetShapesRejectInvalidLayersGeometryAndViaReferences)
{
  auto& routing = design.routingStorage();
  const auto net = design.netlistStorage().createSpecialNet({.name = "VDD"});
  const auto stale = tech.registry().create();
  tech.registry().destroy(stale);
  const auto before = routing.geometryEpoch();
  const auto reject = [&](const auto& shape) {
    EXPECT_THROW((void) routing.appendNetShape(net, shape), std::invalid_argument);
    EXPECT_EQ(routing.netGeometry(net), nullptr);
    EXPECT_EQ(routing.geometryEpoch(), before);
  };
  for (const auto bad : {TechRoutingLayerId{}, TechRoutingLayerId{stale}, TechRoutingLayerId{tech_via.entity()}}) {
    SCOPED_TRACE(bad.packed());
    reject(DesignNetRectangle{.layer = bad, .rectangle = {0, 0, 2, 2}});
    reject(DesignNetPolygon{.layer = bad, .points = {{0, 0}, {2, 0}, {2, 2}}});
  }
  reject(DesignNetRectangle{.layer = routing_layer, .rectangle = {0, 0, 2, 0}});
  reject(DesignNetPolygon{.layer = routing_layer, .points = {{0, 0}, {2, 0}}});
  reject(DesignNetVia{.tech_via = tech_via});
  reject(DesignNetVia{.tech_via = tech_via, .origins = {{1, 1}}, .orientation = static_cast<DesignOrientation>(255)});
  reject(DesignNetVia{.origins = {{1, 1}}});
  reject(DesignNetVia{.tech_via = TechViaMasterId{stale}, .origins = {{1, 1}}});
}

TEST_F(DesignStorageTest, StandaloneViaReferencesFollowRecordsAndSelectiveVisitors)
{
  auto& routing = design.routingStorage();
  const auto net = design.netlistStorage().createSpecialNet({.name = "VSS"});
  const auto local = routing.createVia({.name = "LOCAL", .rectangles = {{.layer = layer, .rectangle = {-1, -1, 1, 1}}}});
  const auto tech_id = routing.appendNetShape(net, DesignNetVia{.tech_via = tech_via, .origins = {{5, 5}}});
  const auto local_id = routing.appendNetShape(net, DesignNetVia{.design_via = local, .origins = {{6, 6}, {7, 7}}});
  EXPECT_FALSE(routing.destroyVia(local));
  std::vector<Point> origins;
  routing.forEachNetGeometry(net, {.via = [&](const DesignNetVia& via) {
                               origins.insert(origins.end(), via.origins.begin(), via.origins.end());
                             }});
  EXPECT_EQ(origins, (std::vector<Point>{{5, 5}, {6, 6}, {7, 7}}));
  EXPECT_NO_THROW(routing.forEachNetGeometry(net, {}));
  EXPECT_NO_THROW(routing.forEachNetWireShape(net, {}));
  ASSERT_TRUE(routing.destroyNetShape(net, local_id));
  EXPECT_TRUE(routing.destroyVia(local));
  ASSERT_EQ(routing.netShapes(net).size(), 1u);
  EXPECT_EQ(routing.netShapes(net).front().id, tech_id);
}

}  // namespace
}  // namespace eccdb

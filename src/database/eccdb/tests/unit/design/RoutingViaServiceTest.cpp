// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences; Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

#include <gtest/gtest.h>

#include <stdexcept>
#include <string>
#include <utility>

#include "DesignTestFixture.h"
#include "service/routing/RoutingService.h"
#include "tech/cut_layer/model/CutLayerComponents.h"
#include "tech/via_rule_generate/model/ViaRuleGenerateComponents.h"

namespace eccdb {
namespace {

TEST_F(DesignStorageTest, FillReferenceKeepsDesignViaAlive)
{
  auto& routing = design.routingStorage();
  const auto via = routing.createVia({.name = "FILL_VIA", .rectangles = {{.layer = TechLayerId{routing_layer.entity()},
                                                                        .rectangle = {-2, -2, 2, 2}}}});
  auto& fills = design.fillStorage();
  const auto fill = fills.createFill({.design_via = via, .origins = {{30, 40}}});
  EXPECT_FALSE(routing.destroyVia(via));
  ASSERT_TRUE(routing.contains(via));
  ASSERT_TRUE(fills.destroyFill(fill));
  EXPECT_TRUE(routing.destroyVia(via));
}

TEST_F(DesignStorageTest, RoutingServiceCreatesFindsUpdatesAndDestroysVias)
{
  DatabaseContext context{design};
  RoutingService service{context};
  const auto via = service.createVia(
      DesignVia{.name = "LOCAL_VIA", .rectangles = {{.layer = layer, .rectangle = {-4, -4, 4, 4}}}});

  ASSERT_TRUE(via);
  EXPECT_EQ(service.findVia("LOCAL_VIA"), via);
  const auto original_rectangle = service.via(via).rectangles.front();
  EXPECT_EQ(original_rectangle.rectangle, (Rect{-4, -4, 4, 4}));

  service.updateVia(via,
                    DesignVia{.name = "LOCAL_VIA_RENAMED",
                                   .rectangles = {{.layer = layer, .rectangle = {-6, -5, 7, 8}, .mask = 3u}}});
  EXPECT_FALSE(service.findVia("LOCAL_VIA"));
  EXPECT_EQ(service.findVia("LOCAL_VIA_RENAMED"), via);
  const auto updated_rectangle = service.via(via).rectangles.front();
  EXPECT_EQ(updated_rectangle.rectangle, (Rect{-6, -5, 7, 8}));
  EXPECT_EQ(updated_rectangle.mask, 3u);
  EXPECT_NE(updated_rectangle, original_rectangle);

  EXPECT_TRUE(service.destroyVia(via));
  EXPECT_FALSE(service.findVia("LOCAL_VIA_RENAMED"));
  EXPECT_FALSE(service.destroyVia(via));
  EXPECT_THROW((void) service.via(via), std::out_of_range);
}

TEST_F(DesignStorageTest, RoutingServicePreservesDuplicateNameAndGeometryValidation)
{
  DatabaseContext context{design};
  RoutingService service{context};
  const auto first = service.createVia(
      DesignVia{.name = "LOCAL_VIA", .rectangles = {{.layer = layer, .rectangle = {-4, -4, 4, 4}}}});
  const auto second = service.createVia(
      DesignVia{.name = "OTHER_VIA", .rectangles = {{.layer = layer, .rectangle = {-3, -3, 3, 3}}}});

  EXPECT_THROW((void) service.createVia(
                   DesignVia{.name = "LOCAL_VIA", .rectangles = {{.layer = layer, .rectangle = {-2, -2, 2, 2}}}}),
               std::invalid_argument);
  EXPECT_THROW(service.updateVia(second,
                                 DesignVia{.name = "LOCAL_VIA", .rectangles = {{.layer = layer, .rectangle = {-2, -2, 2, 2}}}}),
               std::invalid_argument);
  EXPECT_THROW((void) service.createVia(
                   DesignVia{.name = "INVALID_GEOMETRY", .rectangles = {{.layer = layer, .rectangle = {0, 0, 0, 4}}}}),
               std::invalid_argument);

  EXPECT_EQ(service.findVia("LOCAL_VIA"), first);
  EXPECT_EQ(service.findVia("OTHER_VIA"), second);
}

TEST_F(DesignStorageTest, RoutingServiceDoesNotDestroyWireReferencedVia)
{
  DatabaseContext context{design};
  RoutingService service{context};
  const auto via = service.createVia(
      DesignVia{.name = "WIRE_VIA", .rectangles = {{.layer = layer, .rectangle = {-2, -2, 2, 2}}}});
  const auto net = design.netlistStorage().createNet(DesignNet{.name = "signal"});

  const auto wire = design.routingStorage().createWire(DesignWire{.net = net});
  const auto shape = design.routingStorage().createShape(
      wire,
      DesignRouteShape{.wire = wire,
                       .layer = routing_layer,
                       .geometry = DesignRouteVia{.origin = {.position = {100, 200}},
                                                  .via = {.design_via = via},
                                                  .exit_layer = routing_layer}});
  EXPECT_TRUE(design.routingStorage().contains(shape));

  EXPECT_FALSE(service.destroyVia(via));
  ASSERT_TRUE(design.routingStorage().destroyShape(shape));
  EXPECT_TRUE(service.destroyVia(via));
  EXPECT_TRUE(design.routingStorage().destroyWire(wire));
}

TEST_F(DesignStorageTest, FixedViaRejectsInvalidMetadataAndGeometryWithoutReplacingTheOriginal)
{
  DatabaseContext context{design};
  RoutingService service{context};
  const DesignVia original{.name = "LOCAL", .rectangles = {{.layer = layer, .rectangle = {-2, -2, 2, 2}}}};
  const auto via = service.createVia(original);
  const auto before = design.routingStorage().geometryEpoch();
  const auto reject = [&](DesignVia candidate) {
    EXPECT_THROW(service.updateVia(via, std::move(candidate)), std::invalid_argument);
    EXPECT_EQ(service.via(via).rectangles, original.rectangles);
    EXPECT_EQ(service.findVia(original.name), via);
    EXPECT_EQ(design.routingStorage().geometryEpoch(), before);
  };
  auto invalid = original;
  invalid.name.clear();
  reject(invalid);
  invalid = original;
  invalid.flags = 1u << 31;
  reject(invalid);
  invalid.flags = DesignViaFlag::kHasPatternName;
  reject(invalid);
  invalid.flags = 0;
  invalid.pattern_name = "P1";
  reject(invalid);
  reject({.name = "LOCAL"});
  const auto stale = tech.registry().create();
  tech.registry().destroy(stale);
  for (const auto bad : {TechLayerId{}, TechLayerId{stale}, TechLayerId{tech_via.entity()}}) {
    SCOPED_TRACE(bad.packed());
    reject({.name = "LOCAL", .rectangles = {{.layer = bad, .rectangle = {-2, -2, 2, 2}}}});
    reject({.name = "LOCAL", .polygons = {{.layer = bad, .points = {{0, 0}, {1, 0}, {1, 1}}}}});
  }
  reject({.name = "LOCAL", .polygons = {{.layer = layer, .points = {{0, 0}, {1, 0}}}}});
  const DesignVia polygon{.name = "LOCAL", .flags = DesignViaFlag::kHasPatternName, .pattern_name = "P1",
                          .polygons = {{.layer = layer, .points = {{0, 0}, {1, 0}, {1, 1}}}}};
  service.updateVia(via, polygon);
  EXPECT_EQ(service.via(via).polygons, polygon.polygons);
  EXPECT_EQ(service.via(via).pattern_name, "P1");
}

class DesignViaRuleTest : public DesignStorageTest
{
 protected:
  void SetUp() override
  {
    DesignStorageTest::SetUp();
    auto& registry = tech.registry();
    top = TechRoutingLayerId{registry.create()};
    registry.emplace<TechLayerInfo>(top.entity(), TechLayerInfo{.name = "M2"});
    registry.emplace<TechRoutingLayer>(top.entity());
    cut = createCut("V1");
    rule = TechViaRuleGenerateId{registry.create()};
    registry.emplace<TechViaRuleGenerate>(rule.entity(), TechViaRuleGenerate{.name = "V12"});
    registry.emplace<TechViaRuleGenerateBottomLayer>(rule.entity(), TechViaRuleGenerateBottomLayer{.layer = routing_layer});
    registry.emplace<TechViaRuleGenerateCutLayer>(rule.entity(), TechViaRuleGenerateCutLayer{.layer = cut});
    registry.emplace<TechViaRuleGenerateTopLayer>(rule.entity(), TechViaRuleGenerateTopLayer{.layer = top});
    stale = registry.create();
    registry.destroy(stale);
  }

  TechCutLayerId createCut(std::string name)
  {
    const auto entity = tech.registry().create();
    tech.registry().emplace<TechLayerInfo>(entity, TechLayerInfo{.name = std::move(name)});
    tech.registry().emplace<TechCutLayer>(entity);
    return TechCutLayerId{entity};
  }

  DesignRoutingStorage& routing = design.routingStorage();
  TechRoutingLayerId top;
  TechCutLayerId cut;
  TechViaRuleGenerateId rule;
  TechEntity stale;
};

TEST_F(DesignViaRuleTest, GeneratedViaRequiresExactTechnologyStackAndExclusiveFormula)
{
  const DesignVia original{.name = "GENERATED", .flags = DesignViaFlag::kGenerated,
                           .generated = {.via_rule = rule, .bottom_layer = routing_layer, .cut_layer = cut,
                                         .top_layer = top, .cut_size_x = 3, .cut_size_y = 2}};
  const auto via = routing.createVia(original);
  const auto before = routing.geometryEpoch();
  const auto reject = [&](auto change) {
    auto candidate = original;
    change(candidate);
    EXPECT_THROW(routing.updateVia(via, std::move(candidate)), std::invalid_argument);
    EXPECT_EQ(routing.geometryEpoch(), before);
  };
  reject([&](DesignVia& value) { value.rectangles.push_back({.layer = layer, .rectangle = {0, 0, 1, 1}}); });
  reject([&](DesignVia& value) { value.polygons.push_back({.layer = layer, .points = {{0, 0}, {1, 0}, {1, 1}}}); });
  const auto other_cut = createCut("V2");
  for (const auto bad : {TechRoutingLayerId{}, TechRoutingLayerId{stale}, TechRoutingLayerId{cut.entity()}, top}) {
    SCOPED_TRACE(bad.packed());
    reject([&](DesignVia& value) { value.generated.bottom_layer = bad; });
    reject([&](DesignVia& value) { value.generated.top_layer = bad == top ? routing_layer : bad; });
  }
  for (const auto bad : {TechCutLayerId{}, TechCutLayerId{stale}, TechCutLayerId{layer.entity()}, other_cut}) {
    SCOPED_TRACE(bad.packed());
    reject([&](DesignVia& value) { value.generated.cut_layer = bad; });
  }
  for (const auto bad : {TechViaRuleGenerateId{}, TechViaRuleGenerateId{stale}, TechViaRuleGenerateId{layer.entity()}}) {
    SCOPED_TRACE(bad.packed());
    reject([&](DesignVia& value) { value.generated.via_rule = bad; });
  }
  reject([](DesignVia& value) { value.generated.flags = 1u << 31; });
  reject([](DesignVia& value) { value.generated.cut_size_x = 0; });
  reject([](DesignVia& value) { value.generated.row_count = 2; });
  reject([](DesignVia& value) { value.generated.column_count = 2; });
  reject([](DesignVia& value) { value.generated.origin = {1, 2}; });
  reject([](DesignVia& value) { value.generated.bottom_offset = {1, 0}; });
  reject([](DesignVia& value) { value.generated.top_offset = {0, 1}; });
  reject([](DesignVia& value) { value.generated.flags = DesignGeneratedViaFlag::kHasCutPattern; });
  EXPECT_EQ(routing.via(via).generated.via_rule, rule);
  EXPECT_EQ(routing.via(via).generated.top_layer, top);
  EXPECT_EQ(routing.via(via).generated.cut_layer, cut);
  EXPECT_EQ(routing.via(via).generated.bottom_layer, routing_layer);
}

TEST_F(DesignViaRuleTest, NonDefaultRuleChecksNamesReferencesAndNetLifetime)
{
  const auto local = routing.createVia({.name = "LOCAL", .rectangles = {{.layer = layer, .rectangle = {0, 0, 2, 2}}}});
  const DesignNonDefaultRule original{.name = "LOCAL_RULE", .layer_rules = {{.layer = layer, .width = 8}},
                                      .vias = {{.tech_via = tech_via}, {.design_via = local}}, .via_rules = {rule},
                                      .min_cuts = {{.layer = cut, .cut_count = 2}}};
  const auto first = routing.createNonDefaultRule(original);
  const auto second = routing.createNonDefaultRule({.name = "OTHER"});
  EXPECT_FALSE(routing.contains(DesignNonDefaultRuleId{local.entity()}));
  EXPECT_FALSE(routing.destroyVia(local));
  EXPECT_THROW((void) routing.createNonDefaultRule(original), std::invalid_argument);
  EXPECT_THROW(routing.updateNonDefaultRule(second, original), std::invalid_argument);
  EXPECT_THROW(routing.updateNonDefaultRule(first, {}), std::invalid_argument);
  EXPECT_THROW(routing.updateNonDefaultRule(first, {.name = "LOCAL_RULE", .flags = 2}), std::invalid_argument);
  EXPECT_EQ(routing.findNonDefaultRule("OTHER"), second);
  EXPECT_EQ(routing.findNonDefaultRule("LOCAL_RULE"), first);
  EXPECT_EQ(routing.nonDefaultRuleCount(), 2u);
  const auto net = design.netlistStorage().createNet({.name = "SIG", .flags = DesignNetFlag::kHasNonDefaultRule,
                                                       .design_non_default_rule = first});
  ASSERT_TRUE(routing.destroyNonDefaultRule(second));
  EXPECT_FALSE(routing.destroyNonDefaultRule(first));
  auto wider = original;
  wider.layer_rules.front().width = 16;
  const auto before = routing.geometryEpoch();
  routing.updateNonDefaultRule(first, wider);
  EXPECT_GT(routing.geometryEpoch(), before);
  EXPECT_EQ(routing.nonDefaultRule(first).layer_rules.front().width, 16);
  design.netlistStorage().updateNet(net, {.name = "SIG"});
  EXPECT_TRUE(routing.destroyNonDefaultRule(first));
  EXPECT_FALSE(routing.destroyNonDefaultRule(first));
  EXPECT_THROW((void) routing.nonDefaultRule(first), std::out_of_range);
  EXPECT_FALSE(routing.findNonDefaultRule("LOCAL_RULE"));
  EXPECT_TRUE(routing.destroyVia(local));
}

TEST_F(DesignViaRuleTest, NonDefaultRuleRejectsInvalidViaRuleAndCutReferences)
{
  const DesignNonDefaultRule original{.name = "RULE", .via_rules = {rule}, .min_cuts = {{.layer = cut, .cut_count = 1}}};
  const auto id = routing.createNonDefaultRule(original);
  for (const auto bad : {TechViaRuleGenerateId{}, TechViaRuleGenerateId{stale}, TechViaRuleGenerateId{layer.entity()}}) {
    SCOPED_TRACE(bad.packed());
    EXPECT_THROW(routing.updateNonDefaultRule(id, {.name = "RULE", .via_rules = {bad}}), std::invalid_argument);
  }
  for (const auto bad : {TechCutLayerId{}, TechCutLayerId{stale}, TechCutLayerId{layer.entity()}}) {
    SCOPED_TRACE(bad.packed());
    EXPECT_THROW(routing.updateNonDefaultRule(id, {.name = "RULE", .min_cuts = {{.layer = bad, .cut_count = 1}}}),
                 std::invalid_argument);
  }
  auto invalid = original;
  invalid.min_cuts.front().cut_count = 0;
  EXPECT_THROW(routing.updateNonDefaultRule(id, invalid), std::invalid_argument);
  invalid = original;
  invalid.min_cuts.push_back({.layer = cut, .cut_count = 2});
  EXPECT_THROW(routing.updateNonDefaultRule(id, invalid), std::invalid_argument);
  EXPECT_THROW(routing.updateNonDefaultRule(id, {.name = "RULE", .vias = {{}}}), std::invalid_argument);
  EXPECT_THROW(routing.updateNonDefaultRule(id, {.name = "RULE", .properties = {{}}}), std::invalid_argument);
  EXPECT_EQ(routing.nonDefaultRule(id).via_rules, original.via_rules);
  ASSERT_EQ(routing.nonDefaultRule(id).min_cuts.size(), 1u);
  EXPECT_EQ(routing.nonDefaultRule(id).min_cuts.front().cut_count, 1u);
}

}  // namespace
}  // namespace eccdb

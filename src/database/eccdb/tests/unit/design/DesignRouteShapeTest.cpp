// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences; Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

#include <algorithm>
#include <cstdint>
#include <limits>
#include <stdexcept>
#include <string>
#include <variant>
#include <vector>

#include "DesignTestFixture.h"
#include "design/netlist/model/NetlistComponents.h"

namespace eccdb {
namespace {

TEST_F(DesignStorageTest, ShapeCrudKeepsIdsBoundingBoxesAndWireOwnership)
{
  auto& netlist = design.netlistStorage();
  auto& routing = design.routingStorage();
  const auto net = netlist.createSpecialNet(DesignNet{.name = "VDD"});
  const auto wire = routing.createWire(DesignWire{.net = net, .status = DesignWireStatus::kFixed});

  const auto segment = routing.createShape(
      wire,
      DesignRouteShape{.wire = wire,
                       .layer = routing_layer,
                       .flags = DesignWirePathFlag::kHasWidth | DesignWirePathFlag::kHasMask,
                       .geometry = DesignRouteSegment{
                           .begin = {.position = {10, 20}, .flags = DesignWirePointFlag::kHasExtension, .extension = 2},
                           .end = {.position = {30, 20}, .flags = DesignWirePointFlag::kHasExtension, .extension = 4}}},
      DesignRouteShapeAttributes{.width = 20, .mask = 3});
  const auto patch = routing.createShape(
      wire,
      DesignRouteShape{.wire = wire,
                       .layer = routing_layer,
                       .flags = DesignWirePathFlag::kHasWidth,
                       .geometry = DesignRoutePatch{.anchor = {.position = {40, 50}}, .rectangle = {35, 45, 55, 65}}},
      DesignRouteShapeAttributes{.width = 20});
  const auto point = routing.createShape(
      wire,
      DesignRouteShape{.wire = wire,
                       .layer = routing_layer,
                       .flags = DesignWirePathFlag::kHasWidth,
                       .geometry = DesignRoutePoint{.point = {.position = {60, 70}, .flags = DesignWirePointFlag::kVirtual}}},
      DesignRouteShapeAttributes{.width = 20});

  ASSERT_EQ(routing.shapeIds(wire), (std::vector<DesignRouteShapeId>{segment, patch, point}));
  ASSERT_TRUE(routing.contains(segment));
  ASSERT_TRUE(routing.contains(patch));
  ASSERT_NE(routing.shapeAttributes(segment), nullptr);
  EXPECT_EQ(routing.shapeAttributes(segment)->width, 20);
  EXPECT_EQ(routing.shapeAttributes(segment)->mask, 3u);
  EXPECT_EQ(routing.shapeBoundingBox(segment), (Rect{8, 10, 34, 30}));
  EXPECT_EQ(routing.shapeBoundingBox(patch), (Rect{35, 45, 55, 65}));

  auto updated = routing.shape(segment);
  auto& updated_segment = std::get<DesignRouteSegment>(updated.geometry);
  updated_segment.end.position = {50, 20};
  routing.updateShape(segment, std::move(updated));

  EXPECT_EQ(routing.shape(segment).wire, wire);
  EXPECT_EQ(std::get<DesignRouteSegment>(routing.shape(segment).geometry).end.position, (Point{50, 20}));
  ASSERT_NE(routing.shapeAttributes(segment), nullptr);
  EXPECT_EQ(routing.shapeAttributes(segment)->width, 20);
  EXPECT_EQ(routing.shapeAttributes(segment)->mask, 3u);
  EXPECT_EQ(routing.shapeBoundingBox(segment), (Rect{8, 10, 54, 30}));
  EXPECT_EQ(routing.shapeBoundingBox(patch), (Rect{35, 45, 55, 65}));
  EXPECT_TRUE(routing.contains(patch));
  EXPECT_TRUE(routing.contains(point));
  ASSERT_EQ(routing.shapeIds(wire), (std::vector<DesignRouteShapeId>{segment, patch, point}));

  EXPECT_TRUE(routing.destroyShape(patch));
  EXPECT_FALSE(routing.contains(patch));
  ASSERT_EQ(routing.shapeIds(wire), (std::vector<DesignRouteShapeId>{segment, point}));

  EXPECT_TRUE(routing.destroyWire(wire));
  EXPECT_FALSE(routing.contains(wire));
  EXPECT_FALSE(routing.contains(segment));
  EXPECT_FALSE(routing.contains(point));
  EXPECT_TRUE(netlist.destroyNet(net));
}

TEST_F(DesignStorageTest, RoutePointExtensionRequiresItsFlagAndExcludesVirtualJumps)
{
  auto& routing = design.routingStorage();
  const auto net = design.netlistStorage().createNet({.name = "signal"});
  const auto wire = routing.createWire({.net = net});
  const auto append = [&](DesignWirePoint point) {
    return routing.createShape(wire, {.layer = routing_layer, .geometry = DesignRoutePoint{point}});
  };
  const auto epoch = routing.geometryEpoch();
  EXPECT_THROW(append({.flags = 1u << 31}), std::invalid_argument);
  EXPECT_THROW(append({.extension = 4}), std::invalid_argument);
  EXPECT_THROW(append({.flags = DesignWirePointFlag::kVirtual | DesignWirePointFlag::kHasExtension}), std::invalid_argument);
  EXPECT_TRUE(routing.shapeIds(wire).empty());
  EXPECT_EQ(routing.geometryEpoch(), epoch);

  const auto plain = append({});
  const auto extended = append({.flags = DesignWirePointFlag::kHasExtension, .extension = 4});
  const auto jump = append({.flags = DesignWirePointFlag::kVirtual});
  EXPECT_EQ(routing.shapeIds(wire), (std::vector<DesignRouteShapeId>{plain, extended, jump}));
  EXPECT_EQ(std::get<DesignRoutePoint>(routing.shape(extended).geometry).point.extension, 4);
  EXPECT_EQ(std::get<DesignRoutePoint>(routing.shape(jump).geometry).point.flags, DesignWirePointFlag::kVirtual);
}

TEST_F(DesignStorageTest, RouteViaRequiresExactlyOneLiveViaOfTheDeclaredKind)
{
  auto& routing = design.routingStorage();
  const auto net = design.netlistStorage().createNet({.name = "signal"});
  const auto wire = routing.createWire({.net = net});
  const auto local = routing.createVia({.name = "LOCAL", .rectangles = {{.layer = layer, .rectangle = {-2, -2, 2, 2}}}});
  const auto append = [&](DesignWireVia via) {
    return routing.createShape(wire, {.layer = routing_layer, .geometry = DesignRouteVia{.via = via}});
  };
  const auto epoch = routing.geometryEpoch();
  EXPECT_THROW(append({}), std::invalid_argument);
  EXPECT_THROW(append({.tech_via = tech_via, .design_via = local}), std::invalid_argument);
  EXPECT_THROW(append({.tech_via = TechViaMasterId{layer.entity()}}), std::invalid_argument);
  EXPECT_THROW(append({.design_via = DesignViaId{net.entity()}}), std::invalid_argument);
  EXPECT_TRUE(routing.shapeIds(wire).empty());
  EXPECT_EQ(routing.geometryEpoch(), epoch);

  const auto from_tech = append({.tech_via = tech_via});
  const auto from_design = append({.design_via = local});
  EXPECT_EQ(routing.shapeIds(wire), (std::vector<DesignRouteShapeId>{from_tech, from_design}));
  EXPECT_EQ(std::get<DesignRouteVia>(routing.shape(from_tech).geometry).via.tech_via, tech_via);
  EXPECT_EQ(std::get<DesignRouteVia>(routing.shape(from_design).geometry).via.design_via, local);
}

TEST_F(DesignStorageTest, WireOwnersAndShieldNamesMustResolveBeforePublicationAndAfterRestore)
{
  auto& routing = design.routingStorage();
  auto& registry = design.designRegistry().registry();
  const auto net = design.netlistStorage().createNet({.name = "signal"});
  const auto owner = routing.createWire({.net = net});
  const DesignNetId stale{registry.create()};
  registry.destroy(stale.entity());
  const auto epoch = routing.geometryEpoch();
  for (const auto invalid : {DesignNetId{}, stale, DesignNetId{owner.entity()}}) {
    EXPECT_THROW((void) routing.createWire({.net = invalid}), std::invalid_argument);
    EXPECT_THROW((void) routing.wireIds(invalid), std::out_of_range);
  }
  const auto shield = design.designRegistry().symbols().intern("GND");
  const auto unknown = static_cast<SymbolId>(UINT32_MAX);
  const auto create = [&](DesignWireStatus status, SymbolId symbol) {
    return routing.createWire({.net = net, .status = status, .shield_net = symbol});
  };
  EXPECT_THROW(create(static_cast<DesignWireStatus>(255), SymbolId::kInvalid), std::invalid_argument);
  EXPECT_THROW(create(DesignWireStatus::kNoShield, shield), std::invalid_argument);
  EXPECT_THROW(create(DesignWireStatus::kShield, SymbolId::kInvalid), std::invalid_argument);
  EXPECT_THROW(create(DesignWireStatus::kShield, unknown), std::invalid_argument);
  EXPECT_EQ(routing.geometryEpoch(), epoch);
  EXPECT_EQ(routing.wires(net), (std::vector<DesignWireId>{owner}));
  const auto wire = create(DesignWireStatus::kShield, shield);
  EXPECT_EQ(routing.shieldNet(wire), "GND");
  EXPECT_NO_THROW(routing.validateRestoredRoutingState());
  registry.get<DesignWire>(wire.entity()).shield_net = unknown;
  EXPECT_THROW(routing.validateRestoredRoutingState(), std::runtime_error);
}

TEST_F(DesignStorageTest, RestoredSpecialNetGeometryRequiresALiveOwner)
{
  auto& routing = design.routingStorage();
  auto& registry = design.designRegistry().registry();
  const auto net = design.netlistStorage().createSpecialNet({.name = "VDD"});
  const DesignNetRectangle rectangle{.layer = routing_layer, .rectangle = {10, 20, 30, 40}};
  const auto shape = routing.appendNetShape(net, rectangle);
  ASSERT_NO_THROW(routing.validateRestoredRoutingState());

  auto& entities = registry.storage<DesignEntity>();
  const auto live = entities.free_list();
  ASSERT_GT(live, 0u);
  ASSERT_EQ(entities.index(net.entity()), live - 1u);
  {
    struct RestoreActiveCount
    {
      decltype(entities) pool;
      decltype(live) count;
      ~RestoreActiveCount() { pool.free_list(count); }
    } restore{entities, live};
    entities.free_list(live - 1u);
    ASSERT_FALSE(registry.valid(net.entity()));
    ASSERT_TRUE((registry.all_of<DesignNet, DesignSpecialNet, DesignNetGeometry>(net.entity())));
    EXPECT_THROW(routing.validateRestoredRoutingState(), std::runtime_error);
  }
  ASSERT_TRUE(registry.valid(net.entity()));
  EXPECT_NO_THROW(routing.validateRestoredRoutingState());
  const auto records = routing.netShapes(net);
  ASSERT_EQ(records.size(), 1u);
  EXPECT_EQ(records.front().id, shape);
  EXPECT_EQ(std::get<DesignNetRectangle>(records.front().shape).rectangle, rectangle.rectangle);
}

void rejectWireConstruction()
{
  throw std::runtime_error("injected wire construction failure");
}

TEST_F(DesignStorageTest, FailedWireConstructionReleasesEntityAndPreservesNetOrderOnRetry)
{
  auto& routing = design.routingStorage();
  auto& registry = design.designRegistry().registry();
  const auto net = design.netlistStorage().createNet({.name = "signal"});
  std::vector<DesignWireId> published;
  for (const auto status : {DesignWireStatus::kRouted, DesignWireStatus::kCover}) {
    const auto epoch = routing.geometryEpoch();
    const auto live = registry.storage<DesignEntity>().free_list();
    {
      entt::scoped_connection failure{registry.on_construct<DesignWire>().connect<&rejectWireConstruction>()};
      EXPECT_THROW((void) routing.createWire({.net = net, .status = status}), std::runtime_error);
    }
    EXPECT_EQ(registry.storage<DesignEntity>().free_list(), live);
    EXPECT_EQ(routing.wireCount(), published.size());
    EXPECT_EQ(routing.wires(net), published);
    EXPECT_EQ(routing.wiresInNetOrder(), published);
    EXPECT_EQ(routing.geometryEpoch(), epoch);
    published.push_back(routing.createWire({.net = net, .status = status}));
    EXPECT_EQ(routing.wires(net), published);
  }
}

TEST_F(DesignStorageTest, ExhaustedWireGenerationRetiresTheSlotAndItsShapeHandles)
{
  auto& routing = design.routingStorage();
  auto& registry = design.designRegistry().registry();
  const auto net = design.netlistStorage().createNet({.name = "signal"});
  constexpr auto last = std::min<uint64_t>(DesignRouteShapeId::kGenerationMask, ActiveDesignEntitySchema::version_mask - 1);
  const auto slot = registry.create();
  registry.destroy(slot, last);
  const auto wire = routing.createWire({.net = net});
  const auto shape = routing.createShape(wire, {.layer = routing_layer, .geometry = DesignRoutePoint{}});
  ASSERT_EQ(shape.wireGeneration(), last);
  ASSERT_TRUE(routing.destroyWire(wire));
  EXPECT_FALSE(routing.destroyWire(wire));
  EXPECT_FALSE(routing.contains(wire));
  EXPECT_THROW((void) routing.wire(wire), std::out_of_range);
  EXPECT_TRUE(routing.shapeIds(wire).empty());
  if constexpr (ActiveDesignEntitySchema::version_mask > DesignRouteShapeId::kGenerationMask) {
    const auto exhausted = registry.create();
    registry.destroy(exhausted, DesignRouteShapeId::kGenerationMask + 1);
    const auto restored = registry.create();
    registry.emplace<DesignWire>(restored, DesignWire{.net = net});
    EXPECT_THROW(routing.validateRestoredRoutingState(), std::runtime_error);
    registry.destroy(restored);
  }
  const auto replacement = routing.createWire({.net = net});
  const auto next = routing.createShape(replacement, {.layer = routing_layer, .geometry = DesignRoutePoint{}});
  EXPECT_NE(next.wireSlot(), shape.wireSlot());
  EXPECT_FALSE(routing.contains(shape));
  EXPECT_TRUE(routing.contains(next));
  EXPECT_EQ(routing.wires(net), (std::vector<DesignWireId>{replacement}));
}

TEST_F(DesignStorageTest, RestoredWiresRequireARebuiltNetIndexAndExplicitViaExitLayers)
{
  auto& routing = design.routingStorage();
  auto& registry = design.designRegistry().registry();
  const auto net = design.netlistStorage().createNet({.name = "signal"});
  const DesignWireId restored{registry.create()};
  auto& wire = registry.emplace<DesignWire>(restored.entity(), DesignWire{.net = net});
  routing.appendShape(wire, {.layer = routing_layer, .geometry = DesignRouteVia{.via = {.tech_via = tech_via}}});
  EXPECT_THROW((void) routing.wiresInNetOrder(), std::logic_error);
  routing.rebuildWireIndex();
  EXPECT_EQ(routing.wiresInNetOrder(), (std::vector<DesignWireId>{restored}));
  EXPECT_EQ(routing.routingStatistics().vias.count, 1u);
  EXPECT_NO_THROW(routing.validateRestoredRoutingState());
  ASSERT_EQ(wire.vias.size(), 1u);
  wire.vias.front().exit_layer = {};
  EXPECT_THROW(routing.validateRestoredRoutingState(), std::runtime_error);
  const DesignWireId unindexed{registry.create()};
  registry.emplace<DesignWire>(unindexed.entity(), DesignWire{.net = net});
  ASSERT_TRUE(routing.destroyWire(restored));
  EXPECT_TRUE(routing.destroyWire(unindexed));
  EXPECT_TRUE(routing.wiresInNetOrder().empty());
}

TEST_F(DesignStorageTest, CompactWireAcceptsLastOrderSlotThenRejectsFurtherAppends)
{
  auto& routing = design.routingStorage();
  const auto net = design.netlistStorage().createNet({.name = "signal"});
  constexpr auto last = DesignRouteShapeId::kOrderMask;
  DesignWire buffer{.net = net, .next_source_path = last, .last_source_path = last - 1};
  buffer.order.resize(last);
  buffer.segments.resize(last, CompactRouteSegment{routing_layer, 0, 0, 10, 0});
  for (uint32_t index = 0; index < last; ++index) buffer.order[index] = wireOrder(RoutePrimitiveKind::kSegment, index);
  const auto wire = routing.createWire(std::move(buffer));
  const DesignRouteShape point{.layer = routing_layer, .geometry = DesignRoutePoint{{.position = {10, 0}}}};
  const auto handle = routing.createShape(wire, point);
  EXPECT_EQ(handle.orderIndex(), last);
  EXPECT_TRUE(routing.contains(handle));
  const auto epoch = routing.geometryEpoch();
  EXPECT_THROW((void) routing.createShape(wire, point), std::overflow_error);
  EXPECT_EQ(routing.geometryEpoch(), epoch);
  EXPECT_EQ(routing.wire(wire).order.size(), last + 1u);
  EXPECT_EQ(routing.shape(handle).source_path, last);
}

TEST_F(DesignStorageTest, ShapeEditsRejectForeignWiresInvalidLayersAndStaleHandles)
{
  auto& routing = design.routingStorage();
  const auto net = design.netlistStorage().createNet({.name = "signal"});
  const auto wire = routing.createWire({.net = net});
  const auto other = routing.createWire({.net = net});
  const DesignRouteShape point{.wire = wire, .layer = routing_layer, .geometry = DesignRoutePoint{{.position = {4, 5}}}};
  const auto id = routing.createShape(wire, point);
  const auto epoch = routing.geometryEpoch();
  EXPECT_THROW((void) routing.createShape(other, point), std::invalid_argument);
  auto edit = point;
  edit.wire = other;
  EXPECT_THROW(routing.updateShape(id, edit), std::invalid_argument);
  edit.wire = {};
  const TechRoutingLayerId stale{tech.registry().create()};
  tech.registry().destroy(stale.entity());
  for (const auto invalid : {TechRoutingLayerId{}, stale, TechRoutingLayerId{tech_via.entity()}}) {
    edit.layer = invalid;
    EXPECT_THROW(routing.updateShape(id, edit), std::invalid_argument);
  }
  EXPECT_EQ(routing.geometryEpoch(), epoch);
  EXPECT_TRUE(routing.shapeIds(other).empty());
  EXPECT_EQ(routing.shape(id).layer, routing_layer);
  EXPECT_EQ(routing.shape(id).wire, wire);
  ASSERT_TRUE(routing.destroyShape(id));
  const auto deleted_epoch = routing.geometryEpoch();
  for (const auto invalid : {id, DesignRoutingStorage::shapeHandle(wire, 1), DesignRouteShapeId{}}) {
    EXPECT_FALSE(routing.contains(invalid));
    EXPECT_FALSE(routing.destroyShape(invalid));
    EXPECT_THROW((void) routing.shape(invalid), std::out_of_range);
    EXPECT_THROW(routing.updateShape(invalid, point), std::out_of_range);
    EXPECT_EQ(routing.shapeAttributes(invalid), nullptr);
  }
  EXPECT_EQ(routing.geometryEpoch(), deleted_epoch);
}

TEST_F(DesignStorageTest, ShapeAttributeFlagsGateWidthMaskTaperShapeAndStyle)
{
  auto& routing = design.routingStorage();
  const auto net = design.netlistStorage().createNet({.name = "signal"});
  const auto wire = routing.createWire({.net = net});
  const auto append = [&](uint32_t flags, DesignRouteShapeAttributes attributes) {
    return routing.createShape(wire, {.layer = routing_layer, .flags = flags, .geometry = DesignRoutePoint{}}, attributes);
  };
  const auto epoch = routing.geometryEpoch();
  EXPECT_THROW(append(0, {}), std::invalid_argument);
  EXPECT_THROW((void) routing.createShape(wire, {.layer = routing_layer, .flags = 1u << 31}), std::invalid_argument);
  EXPECT_THROW((void) routing.createShape(wire, {.layer = routing_layer, .flags = DesignWirePathFlag::kHasMask}),
               std::invalid_argument);
  EXPECT_THROW(append(DesignWirePathFlag::kHasMask, {.width = 10, .mask = 1}), std::invalid_argument);
  EXPECT_THROW(append(DesignWirePathFlag::kHasWidth, {.width = 10}), std::invalid_argument);
  EXPECT_THROW(append(DesignWirePathFlag::kHasMask, {}), std::invalid_argument);
  EXPECT_THROW(append(DesignWirePathFlag::kHasTaperRule, {}), std::invalid_argument);
  EXPECT_THROW(append(DesignWirePathFlag::kHasShape, {}), std::invalid_argument);
  EXPECT_THROW(append(DesignWirePathFlag::kHasShape, {.shape = "STRIPE"}), std::invalid_argument);
  EXPECT_THROW(append(DesignWirePathFlag::kHasMask, {.mask = 1, .style = 3}), std::invalid_argument);
  EXPECT_TRUE(routing.shapeIds(wire).empty());
  EXPECT_EQ(routing.geometryEpoch(), epoch);

  const auto id = append(DesignWirePathFlag::kHasMask | DesignWirePathFlag::kHasStyle, {.mask = 1, .style = 3});
  ASSERT_NE(routing.shapeAttributes(id), nullptr);
  EXPECT_EQ(routing.shapeAttributes(id)->style, 3);
  EXPECT_EQ(routing.shapeAttributes(id)->mask, 1u);
  routing.updateShape(id, {.layer = routing_layer, .flags = DesignWirePathFlag::kTaper, .geometry = DesignRoutePoint{}});
  EXPECT_EQ(routing.shapeAttributes(id), nullptr);
  EXPECT_EQ(routing.shape(id).flags, DesignWirePathFlag::kTaper);
  EXPECT_THROW(routing.updateShape(id, {.layer = routing_layer, .flags = DesignWirePathFlag::kHasMask}), std::invalid_argument);
  EXPECT_EQ(routing.shape(id).flags, DesignWirePathFlag::kTaper);
}

TEST_F(DesignStorageTest, SpecialNetWidthAllowsZeroOnlyOnViasAndTracksAllocatedPathStrings)
{
  auto& routing = design.routingStorage();
  const auto net = design.netlistStorage().createSpecialNet({.name = "VSS"});
  const auto wire = routing.createWire({.net = net});
  const auto epoch = routing.geometryEpoch();
  DesignRouteShape segment{.layer = routing_layer, .geometry = DesignRouteSegment{.end = {.position = {80, 0}}}};
  EXPECT_THROW((void) routing.createShape(wire, segment), std::invalid_argument);
  segment.flags = DesignWirePathFlag::kHasWidth;
  for (const auto width : {-1, 0}) {
    EXPECT_THROW((void) routing.createShape(wire, segment, DesignRouteShapeAttributes{.width = width}), std::invalid_argument);
  }
  EXPECT_TRUE(routing.shapeIds(wire).empty());
  EXPECT_EQ(routing.geometryEpoch(), epoch);
  const auto via = routing.createShape(wire, {.layer = routing_layer,
                                              .flags = DesignWirePathFlag::kHasWidth,
                                              .geometry = DesignRouteVia{.via = {.tech_via = tech_via}}},
                                       DesignRouteShapeAttributes{.width = 0});
  ASSERT_NE(routing.shapeAttributes(via), nullptr);
  EXPECT_EQ(routing.shapeAttributes(via)->width, 0);
  const auto base = routing.routingStatistics().dynamic_string_capacity_bytes;
  segment.flags |= DesignWirePathFlag::kHasShape | DesignWirePathFlag::kHasTaperRule;
  const std::string rule(128, 'R');
  const auto id = routing.createShape(wire, segment, DesignRouteShapeAttributes{.width = 1, .taper_rule = rule, .shape = "STRIPE"});
  ASSERT_NE(routing.shapeAttributes(id), nullptr);
  EXPECT_EQ(routing.shapeAttributes(id)->taper_rule, rule);
  EXPECT_EQ(routing.shapeAttributes(id)->shape, "STRIPE");
  EXPECT_EQ(routing.routingStatistics().dynamic_string_capacity_bytes, base + routing.shapeAttributes(id)->taper_rule.capacity() + 1);
  const std::string replacement(4096, 'T');
  routing.updateShape(id, segment, DesignRouteShapeAttributes{.width = 1, .taper_rule = replacement, .shape = "STRIPE"});
  ASSERT_NE(routing.shapeAttributes(id), nullptr);
  EXPECT_EQ(routing.shapeAttributes(id)->taper_rule, replacement);
  EXPECT_EQ(routing.routingStatistics().dynamic_string_capacity_bytes, base + routing.shapeAttributes(id)->taper_rule.capacity() + 1);
  EXPECT_TRUE(routing.destroyShape(id));
  EXPECT_EQ(routing.routingStatistics().dynamic_string_capacity_bytes, base);
}

TEST_F(DesignStorageTest, RouteViaMasksAndArraysRequireConsistentFieldsAndNetKind)
{
  auto& routing = design.routingStorage();
  const auto net = design.netlistStorage().createNet({.name = "signal"});
  const auto wire = routing.createWire({.net = net});
  const auto special = design.netlistStorage().createSpecialNet({.name = "VSS"});
  const auto supply = routing.createWire({.net = special});
  const auto append = [&](DesignWireVia via) {
    return routing.createShape(supply, {.layer = routing_layer,
                                        .flags = DesignWirePathFlag::kHasWidth,
                                        .geometry = DesignRouteVia{.via = via}},
                               DesignRouteShapeAttributes{.width = 0});
  };
  const auto epoch = routing.geometryEpoch();
  EXPECT_THROW(append({.tech_via = tech_via, .orientation = static_cast<DesignOrientation>(255)}), std::invalid_argument);
  EXPECT_THROW(append({.tech_via = tech_via, .flags = 1u << 31}), std::invalid_argument);
  EXPECT_THROW(append({.tech_via = tech_via, .flags = DesignWireViaFlag::kHasMask}), std::invalid_argument);
  EXPECT_THROW(append({.tech_via = tech_via, .top_mask = 1}), std::invalid_argument);
  EXPECT_THROW(append({.tech_via = tech_via, .flags = DesignWireViaFlag::kHasArray, .rows = 0}), std::invalid_argument);
  EXPECT_THROW(append({.tech_via = tech_via, .flags = DesignWireViaFlag::kHasArray, .columns = 0}), std::invalid_argument);
  EXPECT_THROW(append({.tech_via = tech_via, .rows = 2}), std::invalid_argument);
  EXPECT_THROW(append({.tech_via = tech_via, .columns = 2}), std::invalid_argument);
  EXPECT_THROW(append({.tech_via = tech_via, .step_x = 8}), std::invalid_argument);
  EXPECT_THROW(append({.tech_via = tech_via, .step_y = 8}), std::invalid_argument);
  const DesignWireVia array{.tech_via = tech_via,
                            .flags = DesignWireViaFlag::kHasArray | DesignWireViaFlag::kHasMask,
                            .bottom_mask = 2,
                            .rows = 2,
                            .columns = 3,
                            .step_x = 8,
                            .step_y = 9};
  EXPECT_THROW((void) routing.createShape(wire, {.layer = routing_layer, .geometry = DesignRouteVia{.via = array}}),
               std::invalid_argument);
  EXPECT_TRUE(routing.shapeIds(wire).empty());
  EXPECT_TRUE(routing.shapeIds(supply).empty());
  EXPECT_EQ(routing.geometryEpoch(), epoch);
  const auto id = append(array);
  const auto stored = std::get<DesignRouteVia>(routing.shape(id).geometry).via;
  EXPECT_EQ(stored.flags, array.flags);
  EXPECT_EQ(stored.bottom_mask, 2u);
  EXPECT_EQ(stored.rows, 2u);
  EXPECT_EQ(stored.columns, 3u);
  EXPECT_EQ(stored.step_x, 8);
  EXPECT_EQ(stored.step_y, 9);
  EXPECT_NO_THROW(routing.validateRestoredRoutingState());
}

TEST_F(DesignStorageTest, SourcePathExhaustionPreservesExplicitPathsAndRejectsRegressedRestoredCounters)
{
  auto& routing = design.routingStorage();
  const auto net = design.netlistStorage().createNet({.name = "signal"});
  const auto wire = routing.createWire({.net = net});
  EXPECT_NO_THROW(routing.validateRestoredRoutingState());
  constexpr auto final_source = std::numeric_limits<uint32_t>::max() - 1u;
  const auto first = routing.createShape(wire, {.layer = routing_layer, .source_path = final_source - 1, .geometry = DesignRoutePoint{}});
  const auto last = routing.createShape(wire, {.layer = routing_layer, .geometry = DesignRoutePoint{}});
  EXPECT_EQ(routing.shape(last).source_path, final_source);
  const auto epoch = routing.geometryEpoch();
  EXPECT_THROW((void) routing.createShape(wire, {.layer = routing_layer, .geometry = DesignRoutePoint{}}), std::overflow_error);
  EXPECT_EQ(routing.geometryEpoch(), epoch);
  EXPECT_EQ(routing.shapeIds(wire), (std::vector<DesignRouteShapeId>{first, last}));
  routing.updateShape(last, {.layer = routing_layer, .geometry = DesignRoutePoint{{.position = {5, 8}}}});
  EXPECT_EQ(routing.shape(last).source_path, final_source);
  const auto explicit_id = routing.createShape(wire, {.layer = routing_layer, .source_path = 0, .geometry = DesignRoutePoint{}});
  EXPECT_EQ(routing.shape(explicit_id).source_path, 0u);
  EXPECT_NO_THROW(routing.validateRestoredRoutingState());
  auto& restored = design.designRegistry().registry().get<DesignWire>(wire.entity());
  restored.next_source_path = final_source;
  EXPECT_THROW(routing.validateRestoredRoutingState(), std::runtime_error);
  ASSERT_TRUE(routing.destroyShape(last));
  EXPECT_NO_THROW(routing.validateRestoredRoutingState());
}

TEST_F(DesignStorageTest, VirtualJumpsCannotCarryMasksOrTerminateMetal)
{
  auto& routing = design.routingStorage();
  const auto net = design.netlistStorage().createNet({.name = "signal"});
  const auto wire = routing.createWire({.net = net});
  const DesignWirePoint jump{.position = {10, 20}, .flags = DesignWirePointFlag::kVirtual};
  const DesignRouteShape masked{.wire = wire,
                                .layer = routing_layer,
                                .flags = DesignWirePathFlag::kHasMask,
                                .geometry = DesignRoutePoint{jump}};
  EXPECT_THROW(static_cast<void>(routing.createShape(wire, masked, DesignRouteShapeAttributes{.mask = 2})), std::invalid_argument);
  EXPECT_TRUE(routing.shapeIds(wire).empty());

  // The real segment after a jump starts at the virtual cursor.
  const auto id = routing.createShape(
      wire,
      DesignRouteShape{.wire = wire,
                       .layer = routing_layer,
                       .flags = DesignWirePathFlag::kHasMask,
                       .geometry = DesignRouteSegment{.begin = jump, .end = {.position = {30, 20}}}},
      DesignRouteShapeAttributes{.mask = 2});
  auto invalid = routing.shape(id);
  std::get<DesignRouteSegment>(invalid.geometry).end.flags = DesignWirePointFlag::kVirtual;
  EXPECT_THROW(routing.updateShape(id, invalid), std::invalid_argument);
  const auto stored = std::get<DesignRouteSegment>(routing.shape(id).geometry);
  EXPECT_EQ(stored.begin.flags, DesignWirePointFlag::kVirtual);
  EXPECT_EQ(stored.end.flags, 0u);
  ASSERT_NE(routing.shapeAttributes(id), nullptr);
  EXPECT_EQ(routing.shapeAttributes(id)->mask, 2u);
}

TEST_F(DesignStorageTest, SpecialNetSegmentsUseFlushDefaultsAndHonorExplicitExtensions)
{
  auto& netlist = design.netlistStorage();
  auto& routing = design.routingStorage();
  const auto special = netlist.createSpecialNet(DesignNet{.name = "VSS"});
  const auto wire = routing.createWire(DesignWire{.net = special, .status = DesignWireStatus::kFixed});

  // SPECIALNETS have flush endpoints unless a point explicitly supplies an
  // extension.  Reverse point order must preserve that endpoint association.
  const auto flush_reversed = routing.createShape(
      wire,
      DesignRouteShape{.wire = wire,
                       .layer = routing_layer,
                       .flags = DesignWirePathFlag::kHasWidth,
                       .geometry = DesignRouteSegment{.begin = {.position = {100, 200}}, .end = {.position = {0, 200}}}},
      DesignRouteShapeAttributes{.width = 20});
  EXPECT_EQ(routing.shapeBoundingBox(flush_reversed), (Rect{0, 190, 100, 210}));

  // SHAPE does not discard an explicit extension.  The zero extension on the
  // lower endpoint is intentional: it must remain flush rather than fall
  // back to half the width.
  const auto stripe_with_extensions = routing.createShape(
      wire,
      DesignRouteShape{
          .wire = wire,
          .layer = routing_layer,
          .flags = DesignWirePathFlag::kHasWidth | DesignWirePathFlag::kHasShape,
          .geometry = DesignRouteSegment{.begin = {.position = {100, 10},
                                                    .flags = DesignWirePointFlag::kHasExtension,
                                                    .extension = 7},
                                         .end = {.position = {0, 10},
                                                 .flags = DesignWirePointFlag::kHasExtension,
                                                 .extension = 0}}},
      DesignRouteShapeAttributes{.width = 20, .shape = "STRIPE"});
  EXPECT_EQ(routing.shapeBoundingBox(stripe_with_extensions), (Rect{0, 0, 107, 20}));
}

TEST_F(DesignStorageTest, RegularNetSegmentsResolveTheirDesignNdrWidth)
{
  auto& netlist = design.netlistStorage();
  auto& routing = design.routingStorage();
  const auto ndr = routing.createNonDefaultRule(
      DesignNonDefaultRule{.name = "WIDE", .layer_rules = {{.layer = TechLayerId{routing_layer.entity()}, .width = 40}}});
  const auto net = netlist.createNet(
      DesignNet{.name = "signal", .flags = DesignNetFlag::kHasNonDefaultRule, .design_non_default_rule = ndr});
  const auto wire = routing.createWire(DesignWire{.net = net});
  const auto segment = routing.createShape(
      wire,
      DesignRouteShape{.wire = wire,
                       .layer = routing_layer,
                       .geometry = DesignRouteSegment{.begin = {.position = {0, 0}}, .end = {.position = {100, 0}}}});

  // A regular NET without an explicit WIDTH uses the design NDR width and
  // its ordinary half-width endpoint extensions.
  EXPECT_EQ(routing.shapeBoundingBox(segment), (Rect{-20, -20, 120, 20}));
}

TEST_F(DesignStorageTest, ShapesKeepLayerTransitionsAndDetectDisconnectedEdit)
{
  const auto m2_entity = tech.registry().create();
  tech.registry().emplace<TechLayerInfo>(m2_entity, TechLayerInfo{.name = "M2"});
  tech.registry().emplace<TechRoutingLayer>(m2_entity, TechRoutingLayer{});
  const auto m2 = TechRoutingLayerId{m2_entity};

  auto& netlist = design.netlistStorage();
  auto& routing = design.routingStorage();
  const auto net = netlist.createNet(DesignNet{.name = "signal"});
  const auto wire = routing.createWire(DesignWire{.net = net});

  const auto first_segment = routing.createShape(
      wire,
      DesignRouteShape{.wire = wire,
                       .layer = routing_layer,
                       .source_path = 0,
                       .geometry = DesignRouteSegment{.begin = {.position = {0, 0}}, .end = {.position = {100, 0}}}});
  const auto via = routing.createShape(
      wire,
      DesignRouteShape{.wire = wire,
                       .layer = routing_layer,
                       .source_path = 0,
                       .geometry = DesignRouteVia{.origin = {.position = {100, 0}},
                                                  .via = {.tech_via = tech_via},
                                                  .exit_layer = m2}});
  const auto second_segment = routing.createShape(
      wire,
      DesignRouteShape{.wire = wire,
                       .layer = m2,
                       .source_path = 0,
                       .geometry = DesignRouteSegment{.begin = {.position = {100, 0}}, .end = {.position = {100, 100}}}});

  ASSERT_EQ(routing.shapeIds(wire).size(), 3u);
  EXPECT_EQ(routing.shape(first_segment).source_path, 0u);
  EXPECT_EQ(routing.shape(via).source_path, 0u);
  EXPECT_EQ(routing.shape(second_segment).source_path, 0u);
  EXPECT_EQ(routing.shape(via).layer, routing_layer);
  EXPECT_EQ(std::get<DesignRouteVia>(routing.shape(via).geometry).exit_layer, m2);

  auto disconnected = routing.shape(second_segment);
  std::get<DesignRouteSegment>(disconnected.geometry).begin.position = {200, 0};
  routing.updateShape(second_segment, std::move(disconnected));

  EXPECT_EQ(routing.shapeIds(wire).size(), 3u);
  EXPECT_EQ(std::get<DesignRouteSegment>(routing.shape(second_segment).geometry).begin.position, (Point{200, 0}));
  EXPECT_EQ(routing.shape(second_segment).layer, m2);
  EXPECT_NE(std::get<DesignRouteSegment>(routing.shape(first_segment).geometry).end.position,
            std::get<DesignRouteSegment>(routing.shape(second_segment).geometry).begin.position);
  EXPECT_TRUE(routing.contains(first_segment));
  EXPECT_TRUE(routing.contains(via));
  EXPECT_TRUE(routing.contains(second_segment));
}

}  // namespace
}  // namespace eccdb

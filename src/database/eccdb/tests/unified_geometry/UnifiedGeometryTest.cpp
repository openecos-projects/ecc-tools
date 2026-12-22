// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences; Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <map>
#include <limits>
#include <stdexcept>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include "DesignTestFixture.h"
#include "design/constraint/model/ConstraintComponents.h"
#include "design/fill/model/FillComponents.h"
#ifdef ECCDB_TEST_VIEWER_SHAPE_INDEX
#include "DesignGeometrySpatialIndex.h"
#endif
#include "design/global/model/DesignGlobalComponents.h"
#include "service/floorplan/FloorplanService.h"
#include "service/geometry/PhysicalDesignService.h"
#include "service/routing/RoutingService.h"
#include "tech/TechStore.h"

namespace eccdb {
namespace {

template <typename Store>
concept HasGeometryRegistry = requires(Store& store) { store.geometryRegistry(); };
static_assert(!HasGeometryRegistry<DesignStore>);
static_assert(std::is_same_v<decltype(LayerGeometry::geometry), PlanarGeometry>);
static_assert(std::is_same_v<decltype(LibraryObsLayerClause::geometry), PlanarGeometry>);
static_assert(std::is_same_v<decltype(DesignBlockage::geometry), PlanarGeometry>);
static_assert(std::is_same_v<decltype(DesignFill::geometry), PlanarGeometry>);
static_assert(std::is_same_v<decltype(DesignVia::rectangles), std::vector<DesignViaRectangle>>);
static_assert(std::is_same_v<decltype(DesignBlockPin::rectangles), std::vector<DesignPinRectangle>>);
static_assert(std::is_same_v<decltype(DesignNetGeometry::shapes), std::vector<DesignNetGeometryRecord>>);

TEST_F(DesignStorageTest, RouteShapeViewDecodesCompactPayload)
{
  const auto net = design.netlistStorage().createNet(DesignNet{.name = "N1"});
  const auto wire = design.routingStorage().createWire(DesignWire{.net = net});
  const auto handle = design.routingStorage().createShape(
      wire, DesignRouteShape{.layer = routing_layer,
                             .geometry = DesignRouteSegment{.begin = {.position = {10, 20}},
                                                            .end = {.position = {30, 20}}}});

  const auto payload = design.routingStorage().shape(handle);
  EXPECT_EQ(payload.wire, wire);
  EXPECT_EQ(std::get<DesignRouteSegment>(payload.geometry).end.position, (Point{30, 20}));
  EXPECT_TRUE(handle.isCompactWire());
  EXPECT_EQ(design.routingStorage().shapeBoundingBox(handle), (Rect{10, 20, 30, 20}));
}

TEST_F(DesignStorageTest, RouteEditKeepsTheCompactHandle)
{
  const auto net = design.netlistStorage().createNet(DesignNet{.name = "N1"});
  const auto wire = design.routingStorage().createWire(DesignWire{.net = net});
  const auto old_handle = design.routingStorage().createShape(
      wire, DesignRouteShape{.layer = routing_layer,
                             .geometry = DesignRouteSegment{.begin = {.position = {0, 0}},
                                                            .end = {.position = {10, 0}}}});
  auto edited = design.routingStorage().shape(old_handle);
  edited.geometry = DesignRoutePatch{.anchor = {.position = {5, 5}}, .rectangle = {4, 4, 6, 6}};

  design.routingStorage().updateShape(old_handle, std::move(edited));

  EXPECT_TRUE(design.routingStorage().contains(old_handle));
  EXPECT_EQ(routeShapeKind(design.routingStorage().shape(old_handle)), GeometryShapeKind::kPatch);
  EXPECT_EQ(design.routingStorage().shapeBoundingBox(old_handle), (Rect{4, 4, 6, 6}));
}

TEST_F(DesignStorageTest, SpecialNetShapeKeepsOwnerLocalSerialAndPayload)
{
  const auto net = design.netlistStorage().createSpecialNet(DesignNet{.name = "VDD"});
  const auto handle = design.routingStorage().appendNetShape(
      net, DesignNetRectangle{.layer = routing_layer, .rectangle = {10, 10, 20, 20}});

  const auto records = design.routingStorage().netShapes(net);
  ASSERT_EQ(records.size(), 1u);
  EXPECT_EQ(std::get<DesignNetRectangle>(records.front().shape).rectangle, (Rect{10, 10, 20, 20}));
  EXPECT_EQ(records.front().id, handle);
}

TEST_F(DesignStorageTest, StandaloneNetEditMaintainsOwnerRelationAndRevision)
{
  const auto net = design.netlistStorage().createSpecialNet(DesignNet{.name = "VDD"});
  const auto before = design.routingStorage().geometryEpoch();
  const auto handle = design.routingStorage().appendNetShape(
      net, DesignNetRectangle{.layer = routing_layer, .rectangle = {1, 2, 3, 4}});

  EXPECT_TRUE(design.routingStorage().geometryEpoch() > before);
  const auto* relation = design.routingStorage().netGeometry(net);
  ASSERT_NE(relation, nullptr);
  ASSERT_EQ(relation->shapes.size(), 1u);
  EXPECT_EQ(relation->shapes.front().id, handle);

  const auto deleted_epoch = design.routingStorage().geometryEpoch();
  EXPECT_TRUE(design.routingStorage().destroyNetShape(net, handle));
  EXPECT_TRUE(design.routingStorage().geometryEpoch() > deleted_epoch);
  EXPECT_TRUE(design.routingStorage().netShapes(net).empty());
  relation = design.routingStorage().netGeometry(net);
  EXPECT_EQ(relation, nullptr);
}

#ifdef ECCDB_TEST_VIEWER_SHAPE_INDEX
TEST_F(DesignStorageTest, SpatialIndexRebuildsAfterCanonicalEdit)
{
  const auto net = design.netlistStorage().createNet(DesignNet{.name = "N1"});
  const auto wire = design.routingStorage().createWire(DesignWire{.net = net});
  const auto shape = design.routingStorage().createShape(
      wire, DesignRouteShape{.layer = routing_layer,
                             .geometry = DesignRouteSegment{.begin = {.position = {10, 10}},
                                                            .end = {.position = {20, 10}}}});

  DesignGeometrySpatialIndex spatial_index{design};
  auto& index = spatial_index;
  const auto first = index.query(net, Rect{0, 0, 32, 32});
  ASSERT_EQ(first.size(), 1u);
  EXPECT_EQ(first.front(), shape);
  EXPECT_EQ(index.indexedShapeCount(), 1u);

  auto updated = design.routingStorage().shape(shape);
  auto& segment = std::get<DesignRouteSegment>(updated.geometry);
  segment.begin.position.x += 100;
  segment.end.position.x += 100;
  design.routingStorage().updateShape(shape, std::move(updated));
  EXPECT_TRUE(index.query(net, Rect{0, 0, 32, 32}).empty());
  const auto moved = index.query(net, Rect{100, 0, 132, 32});
  ASSERT_EQ(moved.size(), 1u);
  EXPECT_EQ(moved.front(), shape);

  EXPECT_TRUE(design.routingStorage().destroyShape(shape));
  EXPECT_TRUE(index.query(net, Rect{100, 0, 132, 32}).empty());
}
#endif

TEST_F(DesignStorageTest, SpecialNetViaBoundsCoverAllStoredOrigins)
{
  tech.registry().emplace<TechViaGeometry>(tech_via.entity(), TechViaGeometry{.bounding_box = {-3, -5, 7, 11}});
  const auto net = design.netlistStorage().createSpecialNet(DesignNet{.name = "VDD"});
  const auto shape = design.routingStorage().appendNetShape(
      net, DesignNetVia{.tech_via = tech_via, .origins = {{100, 100}, {200, 100}}, .orientation = DesignOrientation::kN});

  const auto& via = std::get<DesignNetVia>(design.routingStorage().netShapes(net).front().shape);
  EXPECT_EQ(via.origins, (std::vector<Point>{{100, 100}, {200, 100}}));
  EXPECT_EQ(design.routingStorage().viaPlacementBounds(via.tech_via, via.design_via, via.origins[0], via.orientation),
            (Rect{97, 95, 107, 111}));
  EXPECT_EQ(design.routingStorage().viaPlacementBounds(via.tech_via, via.design_via, via.origins[1], via.orientation),
            (Rect{197, 95, 207, 111}));
  EXPECT_FALSE(design.netlistStorage().destroyNet(net));
  EXPECT_TRUE(design.routingStorage().destroyNetShape(net, shape));
  EXPECT_TRUE(design.netlistStorage().destroyNet(net));
}

TEST_F(DesignStorageTest, UnresolvedTechnologyViaHasNoPhysicalLayerBounds)
{
  // The fixture has a raw TechRegistry, so its TechViaGeometry has no
  // separate TechStore geometry registry to dereference.
  tech.registry().emplace<TechViaGeometry>(tech_via.entity(), TechViaGeometry{.bounding_box = {-3, -5, 7, 11}});
  const auto net = design.netlistStorage().createSpecialNet(DesignNet{.name = "VDD"});
  const auto shape = design.routingStorage().appendNetShape(
      net, DesignNetVia{.tech_via = tech_via, .origins = {{100, 100}}, .orientation = DesignOrientation::kN});
  const auto& via = std::get<DesignNetVia>(design.routingStorage().netShapes(net).front().shape);
  EXPECT_EQ(design.routingStorage().netShapes(net).front().id, shape);
  EXPECT_FALSE(design.routingStorage().forEachViaLayerBounds(via, [](TechLayerId, Rect) {}));
}

TEST(UnifiedGeometryVia, ExpandsRotatedTechnologyViaIntoBottomCutAndTopLayers)
{
  TechStore technology;
  const auto m1 = technology.createRoutingLayer(TechLayerInfo{.name = "M1"});
  const auto cut = technology.createCutLayer(TechLayerInfo{.name = "V1"});
  const auto m2 = technology.createRoutingLayer(TechLayerInfo{.name = "M2"});
  const auto via = technology.viaMasterStorage().createFixedViaMaster(
      TechViaMaster{.name = "VIA12"},
      TechViaMasterShapeInput{.bottom_layer = m1,
                              .bottom_geometry = {.rects = {{-6, -4, 8, 6}}},
                              .cut_layer = cut,
                              .cut_geometry = {.rects = {{-2, -1, 2, 1}}},
                              .top_layer = m2,
                              .top_geometry = {.polygons = {{.points = {{-8, -7}, {10, -7}, {10, 5}, {-8, 5}}}}}});
  LibraryStore library(technology.techRegistry());
  DesignStore design(technology.techRegistry(), library.libraryRegistry());
  const auto net = design.netlistStorage().createSpecialNet(DesignNet{.name = "VDD"});
  const auto wire = design.routingStorage().createWire(DesignWire{.net = net});
  const auto shape = design.routingStorage().createShape(
      wire,
      DesignRouteShape{.layer = m1,
                       .flags = DesignWirePathFlag::kHasWidth,
                       .geometry = DesignRouteVia{.origin = {.position = {100, 100}},
                                                  .via = {.tech_via = via, .orientation = DesignOrientation::kE}}},
      DesignRouteShapeAttributes{.width = 0});
  std::map<uint64_t, Rect> layers;
  ASSERT_TRUE(design.routingStorage().forEachViaLayerBounds(
      shape, [&](TechLayerId physical_layer, Rect bounds) { layers.emplace(physical_layer.packed(), bounds); }));
  ASSERT_EQ(layers.size(), 3u);
  EXPECT_EQ(layers.at(m1.packed()), (Rect{96, 92, 106, 106}));
  EXPECT_EQ(layers.at(cut.packed()), (Rect{99, 98, 101, 102}));
  EXPECT_EQ(layers.at(m2.packed()), (Rect{93, 90, 105, 108}));
}

TEST(UnifiedGeometryVia, ExpandsDesignViaArraysSpecialViasAndPlacedPinVias)
{
  TechStore technology;
  const auto m1 = technology.createRoutingLayer(TechLayerInfo{.name = "M1"});
  const auto cut = technology.createCutLayer(TechLayerInfo{.name = "V1"});
  const auto m2 = technology.createRoutingLayer(TechLayerInfo{.name = "M2"});
  const auto generated_rule = technology.viaRuleGenerateStorage().createViaRuleGenerate(
      TechViaRuleGenerate{.name = "GEN"},
      TechViaRuleGenerateBottomLayer{.layer = m1},
      TechViaRuleGenerateCutLayer{.layer = cut,
                                  .flags = TechViaRuleGenerateCutLayerFlag::kHasRect
                                           | TechViaRuleGenerateCutLayerFlag::kHasSpacing,
                                  .cut_rect = {-2, -2, 2, 2},
                                  .spacing_x = 2,
                                  .spacing_y = 2},
      TechViaRuleGenerateTopLayer{.layer = m2});
  LibraryStore library(technology.techRegistry());
  DesignStore design(technology.techRegistry(), library.libraryRegistry());
  const auto fixed = design.routingStorage().createVia(
      DesignVia{.name = "FIXED",
                     .rectangles = {{.layer = TechLayerId{m1.entity()}, .rectangle = {-6, -4, 8, 6}},
                                    {.layer = TechLayerId{m2.entity()}, .rectangle = {-4, -8, 10, 5}}},
                     .polygons = {{.layer = TechLayerId{cut.entity()},
                                   .points = {{-2, -1}, {2, -1}, {2, 1}, {-2, 1}}}}});
  const auto generated = design.routingStorage().createVia(
      DesignVia{.name = "GENERATED",
                     .flags = DesignViaFlag::kGenerated,
                     .generated = {.via_rule = generated_rule,
                                   .bottom_layer = m1,
                                   .cut_layer = cut,
                                   .top_layer = m2,
                                   .flags = DesignGeneratedViaFlag::kHasRowCol | DesignGeneratedViaFlag::kHasOrigin
                                            | DesignGeneratedViaFlag::kHasOffset,
                                   .cut_size_x = 4,
                                   .cut_size_y = 6,
                                   .cut_spacing_x = 2,
                                   .cut_spacing_y = 4,
                                   .bottom_enclosure_x = 1,
                                   .bottom_enclosure_y = 2,
                                   .top_enclosure_x = 3,
                                   .top_enclosure_y = 4,
                                   .row_count = 1,
                                   .column_count = 2,
                                   .origin = {1, -1},
                                   .bottom_offset = {3, 5},
                                   .top_offset = {-2, 4}}});
  const auto net = design.netlistStorage().createSpecialNet(DesignNet{.name = "VDD"});
  const auto wire = design.routingStorage().createWire(DesignWire{.net = net});
  const auto route = design.routingStorage().createShape(
      wire,
      DesignRouteShape{.layer = m1,
                       .flags = DesignWirePathFlag::kHasWidth,
                       .geometry = DesignRouteVia{.origin = {.position = {1200, 1200}},
                                                  .via = {.design_via = fixed,
                                                          .orientation = DesignOrientation::kW,
                                                          .flags = DesignWireViaFlag::kHasArray,
                                                          .rows = 2,
                                                          .columns = 2,
                                                          .step_x = 60,
                                                          .step_y = 40}}},
      DesignRouteShapeAttributes{.width = 0});
  const auto special = design.routingStorage().appendNetShape(
      net, DesignNetVia{.design_via = generated, .origins = {{1500, 1400}, {1700, 1400}}, .orientation = DesignOrientation::kS});
  const auto term = design.netlistStorage().createBlockTerm(DesignBlockTerm{.name = "IO"});
  const auto pin = design.netlistStorage().createBlockPin(
      term, DesignBlockPin{.flags = DesignBlockPinFlag::kHasPlacement,
                                .placement_status = DesignPlacementStatus::kPlaced,
                                .origin = {1800, 1600},
                                .orientation = DesignOrientation::kE,
                                .vias = {{.design_via = fixed, .origin = {20, 10}}}});
  const auto pin_via = design.netlistStorage().blockPin(pin).vias.front();
  EXPECT_EQ(pin_via.design_via, fixed);
  EXPECT_EQ(pin_via.origin, (Point{20, 10}));

  PhysicalDesignService physical{technology, library, design};
  std::vector<std::pair<uint64_t, Rect>> pin_bounds;
  const PhysicalGeometryVisitor layer_visitor{
      .rectangle = [&](const PhysicalLayerRect& value) { pin_bounds.emplace_back(value.layer.packed(), value.rectangle); },
      .polygon = [&](const PhysicalLayerPolygon& value) { pin_bounds.emplace_back(value.layer.packed(), pointBounds(value.points)); }};
  physical.forEachBlockPinGeometry(pin, {.via = [&](const PhysicalViaPlacement& value) {
    EXPECT_EQ(value.design_via, fixed);
    EXPECT_EQ(value.origin, (Point{1810, 1580}));
    EXPECT_EQ(value.orientation, DesignOrientation::kE);
    physical.forEachDesignViaGeometry(value.design_via, value.origin, value.orientation, layer_visitor);
  }});
  ASSERT_EQ(pin_bounds.size(), 3u);
  EXPECT_NE(std::find(pin_bounds.begin(), pin_bounds.end(), std::pair<uint64_t, Rect>{m1.packed(), Rect{1806, 1572, 1816, 1586}}),
            pin_bounds.end());
  EXPECT_NE(std::find(pin_bounds.begin(), pin_bounds.end(), std::pair<uint64_t, Rect>{cut.packed(), Rect{1809, 1578, 1811, 1582}}),
            pin_bounds.end());
  EXPECT_NE(std::find(pin_bounds.begin(), pin_bounds.end(), std::pair<uint64_t, Rect>{m2.packed(), Rect{1802, 1570, 1815, 1584}}),
            pin_bounds.end());

  std::size_t route_pieces = 0;
  EXPECT_TRUE(design.routingStorage().forEachViaLayerBounds(route, [&](TechLayerId, Rect) { ++route_pieces; }));
  EXPECT_EQ(route_pieces, 12u);
  std::size_t special_pieces = 0;
  const auto& special_via = std::get<DesignNetVia>(design.routingStorage().netShapes(net).front().shape);
  EXPECT_EQ(design.routingStorage().netShapes(net).front().id, special);
  EXPECT_TRUE(design.routingStorage().forEachViaLayerBounds(special_via, [&](TechLayerId, Rect) { ++special_pieces; }));
  EXPECT_EQ(special_pieces, 8u);


}

#ifdef ECCDB_TEST_VIEWER_SHAPE_INDEX
TEST_F(DesignStorageTest, SpatialTreePrunesBranchesAndFiltersNetAndWire)
{
  const auto net = design.netlistStorage().createNet(DesignNet{.name = "N1"});
  const auto other_net = design.netlistStorage().createNet(DesignNet{.name = "N2"});
  const auto wire = design.routingStorage().createWire(DesignWire{.net = net});
  const auto other_wire = design.routingStorage().createWire(DesignWire{.net = other_net});
  std::vector<ShapeHandle> expected;
  std::vector<ShapeHandle> expected_net;
  const Rect window{-25, -5, 25, 5};
  for (int index = 0; index < 40; ++index) {
    const int x = (index - 20) * 10;
    const Rect box{x, -1, x + 2, 1};
    const auto owner = index % 2 == 0 ? wire : other_wire;
    const auto id = design.routingStorage().createShape(
        owner, DesignRouteShape{.layer = routing_layer,
                               .geometry = DesignRoutePatch{.anchor = {.position = {x, 0}}, .rectangle = box}});
    if (box.intersects(window)) {
      expected.push_back(id);
      if (owner == wire) expected_net.push_back(id);
    }
  }
  const auto sorted = [](std::vector<ShapeHandle> values) {
    std::sort(values.begin(), values.end(), [](auto lhs, auto rhs) { return lhs.packed() < rhs.packed(); });
    return values;
  };
  DesignGeometrySpatialIndex spatial_index{design};
  auto& tree = spatial_index;
  EXPECT_EQ(sorted(tree.query(window)), sorted(expected));
  EXPECT_EQ(sorted(tree.query(net, window)), sorted(expected_net));
  EXPECT_EQ(sorted(tree.query(wire, window)), sorted(expected_net));
  EXPECT_EQ(tree.indexedShapeCount(), 40u);
}
#endif

#ifdef ECCDB_TEST_VIEWER_SHAPE_INDEX
TEST_F(DesignStorageTest, SpatialTreeFiltersLayerAndGeometryKindWithoutSecondIndex)
{
  const auto net = design.netlistStorage().createNet(DesignNet{.name = "N1"});
  const auto wire = design.routingStorage().createWire(DesignWire{.net = net});
  const auto segment = design.routingStorage().createShape(
      wire, DesignRouteShape{.layer = routing_layer,
                             .geometry = DesignRouteSegment{.begin = {.position = {0, 0}},
                                                            .end = {.position = {20, 0}}}});
  const auto patch = design.routingStorage().createShape(
      wire, DesignRouteShape{.layer = routing_layer,
                             .geometry = DesignRoutePatch{.anchor = {.position = {5, 5}},
                                                          .rectangle = {4, 4, 8, 8}}});

  GeometryQueryFilter filter;
  filter.layer = routing_layer.packed();
  filter.kind_mask = uint32_t{1} << static_cast<uint8_t>(GeometryShapeKind::kSegment);
  DesignGeometrySpatialIndex spatial_index{design};
  const auto segments = spatial_index.query(Rect{-10, -10, 30, 30}, filter);
  EXPECT_EQ(segments, std::vector<ShapeHandle>{segment});

  filter.kind_mask = uint32_t{1} << static_cast<uint8_t>(GeometryShapeKind::kPatch);
  const auto patches = spatial_index.query(Rect{-10, -10, 30, 30}, filter);
  EXPECT_EQ(patches, std::vector<ShapeHandle>{patch});
}
#endif

#ifdef ECCDB_TEST_VIEWER_SHAPE_INDEX
TEST_F(DesignStorageTest, SpatialIndexTracksNetAndRuleWidthChanges)
{
  const auto rule = design.routingStorage().createNonDefaultRule(
      DesignNonDefaultRule{.name = "RULE", .layer_rules = {{.layer = layer, .width = 40}}});
  const auto net = design.netlistStorage().createNet(DesignNet{.name = "N1"});
  const auto wire = design.routingStorage().createWire(DesignWire{.net = net});
  const auto id = design.routingStorage().createShape(
      wire, DesignRouteShape{.layer = routing_layer,
                             .geometry = DesignRouteSegment{.begin = {.position = {0, 0}},
                                                            .end = {.position = {100, 0}}}});
  const Rect near_line{40, 10, 60, 12};
  DesignGeometrySpatialIndex spatial_index{design};
  EXPECT_TRUE(spatial_index.query(near_line).empty());
  auto value = design.netlistStorage().net(net);
  value.design_non_default_rule = rule;
  value.flags |= DesignNetFlag::kHasNonDefaultRule;
  design.netlistStorage().updateNet(net, std::move(value));
  EXPECT_EQ(spatial_index.query(near_line), std::vector<ShapeHandle>{id});

  design.routingStorage().updateNonDefaultRule(
      rule, DesignNonDefaultRule{.name = "RULE", .layer_rules = {{.layer = layer, .width = 4}}});
  EXPECT_TRUE(spatial_index.query(near_line).empty());
}
#endif

TEST_F(DesignStorageTest, StandaloneEditsKeepSerializablePayloadInvariant)
{
  const auto net = design.netlistStorage().createSpecialNet(DesignNet{.name = "VDD"});
  const auto rectangle = design.routingStorage().appendNetShape(
      net, DesignNetRectangle{.layer = routing_layer, .rectangle = {10, 10, 20, 20}});
  const auto before = design.routingStorage().geometryEpoch();
  EXPECT_THROW(static_cast<void>(design.routingStorage().appendNetShape(
                   net, DesignNetPolygon{.layer = routing_layer, .points = {}})), std::invalid_argument);
  EXPECT_EQ(design.routingStorage().geometryEpoch(), before);
  ASSERT_EQ(design.routingStorage().netShapes(net).size(), 1u);
  EXPECT_EQ(design.routingStorage().netShapes(net).front().id, rectangle);
  EXPECT_EQ(std::get<DesignNetRectangle>(design.routingStorage().netShapes(net).front().shape).rectangle, (Rect{10, 10, 20, 20}));
  EXPECT_NO_THROW(design.routingStorage().validateRestoredRoutingState());
}

TEST(UnifiedGeometryOwnerValues, BlockPinPlacementBoundsAndMoveRemainConnected)
{
  TechStore technology;
  const TechLayerId layer{technology.createRoutingLayer(TechLayerInfo{.name = "M1"}).entity()};
  LibraryStore library{technology.techRegistry()};
  DesignStore design{technology.techRegistry(), library.libraryRegistry()};
  PhysicalDesignService physical{technology, library, design};
  auto& netlist = design.netlistStorage();
  const auto net = netlist.createNet(DesignNet{.name = "signal"});
  const auto term = netlist.createBlockTerm(
      DesignBlockTerm{.name = "IN"},
      {DesignBlockPin{.flags = DesignBlockPinFlag::kExplicit | DesignBlockPinFlag::kHasPlacement,
                           .placement_status = DesignPlacementStatus::kFixed,
                           .origin = {100, 200},
                           .orientation = DesignOrientation::kE,
                           .rectangles = {{.layer = layer, .rectangle = {0, 0, 10, 20}}}}});
  netlist.connect(term, net);

  const auto pin = netlist.blockPins(term).front();
  const auto shape = netlist.blockPin(pin).rectangles.front();
  EXPECT_EQ(shape.rectangle, (Rect{0, 0, 10, 20}));
  std::vector<Rect> placed_bounds;
  const PhysicalGeometryVisitor visitor{
      .rectangle = [&](const PhysicalLayerRect& value) { placed_bounds.push_back(value.rectangle); }};
  physical.forEachBlockPinGeometry(pin, visitor);
  EXPECT_EQ(placed_bounds, (std::vector<Rect>{{100, 190, 120, 200}}));

  DatabaseContext context{design};
  FloorplanService floorplan{context};
  floorplan.placeBlockPin(pin, {110, 220}, DesignOrientation::kE, DesignPlacementStatus::kFixed);

  const auto placed_shape = netlist.blockPin(pin).rectangles.front();
  EXPECT_EQ(placed_shape, shape);
  placed_bounds.clear();
  physical.forEachBlockPinGeometry(pin, visitor);
  EXPECT_EQ(placed_bounds, (std::vector<Rect>{{110, 210, 130, 220}}));
  EXPECT_EQ(netlist.blockPin(pin).term, term);
  EXPECT_EQ(netlist.blockTerm(term).net, net);
}

TEST(UnifiedGeometryOwnerValues, BlockPinBoundsNarrowAfterApplyingOrigin)
{
  TechStore technology;
  const TechLayerId layer{technology.createRoutingLayer(TechLayerInfo{.name = "M1"}).entity()};
  LibraryStore library{technology.techRegistry()};
  DesignStore design{technology.techRegistry(), library.libraryRegistry()};
  PhysicalDesignService physical{technology, library, design};
  const auto min_x = std::numeric_limits<int32_t>::min();
  auto& netlist = design.netlistStorage();
  const auto term = netlist.createBlockTerm(
      DesignBlockTerm{.name = "edge"},
      {DesignBlockPin{.flags = DesignBlockPinFlag::kExplicit | DesignBlockPinFlag::kHasPlacement,
                           .placement_status = DesignPlacementStatus::kFixed,
                           .origin = {min_x, 12},
                           .orientation = DesignOrientation::kFN,
                           .rectangles = {{.layer = layer, .rectangle = {min_x, 0, min_x + 2, 4}}}}});
  const auto pin = netlist.blockPins(term).front();
  std::vector<Rect> placed_bounds;
  physical.forEachBlockPinGeometry(pin, {
      .rectangle = [&](const PhysicalLayerRect& value) { placed_bounds.push_back(value.rectangle); }});
  EXPECT_EQ(placed_bounds, (std::vector<Rect>{{-2, 12, 0, 16}}));
}

#ifdef ECCDB_TEST_VIEWER_SHAPE_INDEX
TEST_F(DesignStorageTest, CompactWireIndexLeavesSourceValuesOnTheirOwners)
{
  auto& netlist = design.netlistStorage();
  auto& routing = design.routingStorage();
  const auto net = netlist.createNet(DesignNet{.name = "signal"});
  const auto wire = design.routingStorage().createWire(DesignWire{.net = net});
  const auto net_shape = design.routingStorage().createShape(
      wire, DesignRouteShape{.layer = routing_layer,
                             .geometry = DesignRoutePatch{.anchor = {.position = {0, 0}}, .rectangle = {0, 0, 10, 10}}});

  const auto term = netlist.createBlockTerm(
      DesignBlockTerm{.name = "IN"},
      {DesignBlockPin{.flags = DesignBlockPinFlag::kExplicit | DesignBlockPinFlag::kHasPlacement,
                           .placement_status = DesignPlacementStatus::kFixed,
                           .origin = {12, 0},
                           .rectangles = {{.layer = layer, .rectangle = {0, 0, 10, 10}}}}});
  netlist.connect(term, net);
  const auto via = design.routingStorage().createVia(
      DesignVia{.name = "LOCAL", .rectangles = {{.layer = layer, .rectangle = {84, 0, 94, 10}}}});

  auto instance = createInstance("bounded");
  instance.flags = DesignInstanceFlag::kHasRegionBounds;
  const std::array<Rect, 1> instance_bounds{{{72, 0, 82, 10}}};
  const auto bounded_instance = netlist.createInstance(instance, instance_bounds);
  EXPECT_EQ(netlist.instance(bounded_instance).region_bounds, (std::vector<Rect>{{72, 0, 82, 10}}));

  design.globalStorage().setDieArea(DesignDieArea{.boundary = {{-20, -20}, {120, 120}}});
  EXPECT_EQ(design.globalStorage().dieArea().boundary, (std::vector<Point>{{-20, -20}, {120, 120}}));
  design.floorplanStorage().setCoreArea(DesignCoreArea{.boundary = {{-10, -10}, {110, 110}}});
  EXPECT_EQ(design.floorplanStorage().coreArea().boundary, (std::vector<Point>{{-10, -10}, {110, 110}}));

  design.guideStorage().replaceGuides(net, {{.box = {24, 0, 34, 10}, .layer = routing_layer}});
  design.guideStorage().replaceTrackAssignments(net, {{.layer = routing_layer, .box = {24, 12, 34, 12}}});
  ASSERT_EQ(design.guideStorage().guides(net).size(), 1u);
  EXPECT_EQ(design.guideStorage().guides(net).front().box, (Rect{24, 0, 34, 10}));
  ASSERT_EQ(design.guideStorage().trackAssignments(net).size(), 1u);
  EXPECT_EQ(design.guideStorage().trackAssignments(net).front().box, (Rect{24, 12, 34, 12}));

  const auto expect_owner = [&](DesignRouteShapeId id, GeometryOwner owner) {
    const auto actual = designWireOwner(routing.shape(id).wire);
    EXPECT_EQ(actual.domain, owner.domain);
    EXPECT_EQ(actual.value, owner.value);
  };
  expect_owner(net_shape, designWireOwner(wire));

  const auto contains = [](const std::vector<ShapeHandle>& values, ShapeHandle id) {
    return std::find(values.begin(), values.end(), id) != values.end();
  };
  const Rect window{-30, -30, 130, 130};
  DesignGeometrySpatialIndex spatial_index{design};
  const auto all = spatial_index.query(window);
  EXPECT_TRUE(contains(all, net_shape));

  const auto net_shapes = spatial_index.query(net, window);
  EXPECT_TRUE(contains(net_shapes, net_shape));
  EXPECT_EQ(spatial_index.query(wire, window), std::vector<ShapeHandle>{net_shape});
  EXPECT_TRUE(spatial_index.query(designViaOwner(via), window).empty());

  design.guideStorage().clearGuides(net);
  design.guideStorage().clearTrackAssignments(net);
  EXPECT_TRUE(design.guideStorage().guides(net).empty());
  EXPECT_TRUE(design.guideStorage().trackAssignments(net).empty());
  netlist.disconnect(term, net);
  EXPECT_TRUE(netlist.destroyBlockTerm(term));
  EXPECT_TRUE(netlist.destroyInstance(bounded_instance));
  EXPECT_TRUE(design.routingStorage().destroyVia(via));
  design.globalStorage().setDieArea(DesignDieArea{.boundary = {{-30, -30}, {130, 130}}});
  design.floorplanStorage().setCoreArea(DesignCoreArea{.boundary = {{-20, -20}, {120, 120}}});

}
#endif

TEST_F(DesignStorageTest, GeometryOwnerUpdatesRejectEmptyPayload)
{
  auto& routing = design.routingStorage();
  const auto via = design.routingStorage().createVia(
      DesignVia{.name = "LOCAL", .rectangles = {{.layer = layer, .rectangle = {0, 0, 10, 10}}}});
  const auto region = design.constraintStorage().createRegion(
      DesignRegion{.name = "FENCE", .rectangles = {{20, 0, 30, 10}}});
  const auto blockage = design.constraintStorage().createBlockage(
      DesignBlockage{.kind = DesignBlockageKind::kPlacement, .geometry = {.rects = {{40, 0, 50, 10}}}});
  const auto fill = design.fillStorage().createFill(
      DesignFill{.layer = layer, .geometry = {.rects = {{60, 0, 70, 10}}}});

  const auto epoch = routing.geometryEpoch();
  EXPECT_THROW(design.routingStorage().updateVia(via, DesignVia{.name = "LOCAL"}), std::invalid_argument);
  EXPECT_THROW(design.constraintStorage().updateRegion(region, DesignRegion{.name = "FENCE"}), std::invalid_argument);
  EXPECT_THROW(design.constraintStorage().updateBlockage(blockage, DesignBlockage{.kind = DesignBlockageKind::kPlacement}),
               std::invalid_argument);
  EXPECT_THROW(design.fillStorage().updateFill(fill, DesignFill{.layer = layer}), std::invalid_argument);
  EXPECT_EQ(routing.geometryEpoch(), epoch);
  EXPECT_EQ(design.routingStorage().via(via).rectangles.front().rectangle, (Rect{0, 0, 10, 10}));
  EXPECT_EQ(design.constraintStorage().region(region).rectangles, (std::vector<Rect>{{20, 0, 30, 10}}));
  EXPECT_EQ(design.constraintStorage().blockage(blockage).geometry.rects, (std::vector<Rect>{{40, 0, 50, 10}}));
  EXPECT_EQ(design.fillStorage().fill(fill).geometry.rects, (std::vector<Rect>{{60, 0, 70, 10}}));

  EXPECT_TRUE(design.routingStorage().destroyVia(via));
  EXPECT_TRUE(design.constraintStorage().destroyRegion(region));
  EXPECT_TRUE(design.constraintStorage().destroyBlockage(blockage));
  EXPECT_TRUE(design.fillStorage().destroyFill(fill));
  EXPECT_FALSE(design.routingStorage().contains(via));
}

TEST_F(DesignStorageTest, AreaOwnerReplacementPreservesIdentityAndSourceValues)
{
  auto& constraints = design.constraintStorage();
  auto& fills = design.fillStorage();
  tech.registry().get<TechLayerInfo>(layer.entity()).mask_count = 3;
  const auto region = constraints.createRegion(
      {.name = "FENCE", .rectangles = {{0, 0, 10, 20}, {30, 40, 50, 60}}});
  const auto blockage = constraints.createBlockage(
      {.kind = DesignBlockageKind::kRouting, .flags = DesignBlockageFlag::kHasLayer | DesignBlockageFlag::kHasSpacing,
       .layer = TechLayerId{routing_layer.entity()}, .spacing = 7, .geometry = {.rects = {{100, 100, 120, 130}},
       .polygons = {Polygon{{{140, 100}, {160, 100}, {160, 120}, {140, 120}}}}}});
  const auto fill = fills.createFill(
      {.layer = layer, .flags = DesignFillFlag::kOpc | DesignFillFlag::kHasMask, .mask = 2,
       .geometry = {.rects = {{200, 100, 210, 120}}}});

  constraints.updateRegion(region, {.name = "GUIDE", .type = DesignRegionType::kGuide,
                                    .rectangles = {{-20, -30, 40, 50}}});
  constraints.updateBlockage(blockage,
      {.kind = DesignBlockageKind::kRouting, .flags = DesignBlockageFlag::kHasLayer | DesignBlockageFlag::kHasSpacing,
       .layer = TechLayerId{routing_layer.entity()}, .spacing = 9, .geometry = {.rects = {{300, 100, 320, 130}},
       .polygons = {Polygon{{{340, 100}, {360, 100}, {360, 120}, {340, 120}}}}}});
  fills.updateFill(fill, {.layer = layer, .flags = DesignFillFlag::kOpc | DesignFillFlag::kHasMask, .mask = 3,
                           .geometry = {.rects = {{400, 100, 410, 120}, {420, 100, 430, 120}}}});
  EXPECT_EQ(constraints.findRegion("GUIDE"), region);
  EXPECT_FALSE(constraints.findRegion("FENCE"));
  EXPECT_EQ(constraints.region(region).type, DesignRegionType::kGuide);

  const auto epoch = design.routingStorage().geometryEpoch();
  EXPECT_THROW(constraints.updateRegion(region, {.name = "BROKEN", .rectangles = {{0, 0, 0, 10}}}),
               std::invalid_argument);
  EXPECT_THROW(constraints.updateBlockage(blockage,
      {.kind = DesignBlockageKind::kRouting, .flags = DesignBlockageFlag::kHasLayer, .layer = TechLayerId{routing_layer.entity()},
       .geometry = {.polygons = {Polygon{{{0, 0}, {10, 10}}}}}}), std::invalid_argument);
  EXPECT_THROW(fills.updateFill(fill,
      {.layer = layer, .flags = DesignFillFlag::kHasMask, .mask = 4, .geometry = {.rects = {{0, 0, 10, 10}}}}),
      std::invalid_argument);
  EXPECT_EQ(design.routingStorage().geometryEpoch(), epoch);
  EXPECT_EQ(constraints.findRegion("GUIDE"), region);
  EXPECT_FALSE(constraints.findRegion("BROKEN"));
  EXPECT_EQ(constraints.region(region).rectangles, (std::vector<Rect>{{-20, -30, 40, 50}}));
  EXPECT_EQ(constraints.blockage(blockage).spacing, 9);
  EXPECT_EQ(constraints.blockage(blockage).geometry.rects, (std::vector<Rect>{{300, 100, 320, 130}}));
  EXPECT_EQ(constraints.blockage(blockage).geometry.polygons,
            (std::vector{Polygon{{{340, 100}, {360, 100}, {360, 120}, {340, 120}}}}));
  EXPECT_EQ(fills.fill(fill).mask, 3u);
  EXPECT_NE(fills.fill(fill).flags & DesignFillFlag::kOpc, 0u);
  EXPECT_EQ(fills.fill(fill).geometry.rects, (std::vector<Rect>{{400, 100, 410, 120}, {420, 100, 430, 120}}));
  EXPECT_NO_THROW(design.routingStorage().validateRestoredRoutingState());

  EXPECT_TRUE(constraints.destroyRegion(region));
  EXPECT_TRUE(constraints.destroyBlockage(blockage));
  EXPECT_TRUE(fills.destroyFill(fill));
  EXPECT_FALSE(constraints.contains(region));
  EXPECT_FALSE(constraints.contains(blockage));
  EXPECT_FALSE(fills.contains(fill));
}

TEST_F(DesignStorageTest, RestoredGeometryValidationRejectsRegularNetOwner)
{
  const auto net = design.netlistStorage().createSpecialNet(DesignNet{.name = "VDD"});
  const auto other = design.netlistStorage().createNet(DesignNet{.name = "N1"});
  const auto rectangle = design.routingStorage().appendNetShape(
      net, DesignNetRectangle{.layer = routing_layer, .rectangle = {0, 0, 10, 10}});

  auto& registry = design.designRegistry().registry();
  registry.emplace<DesignNetGeometry>(other.entity(), registry.get<DesignNetGeometry>(net.entity()));
  EXPECT_EQ(design.routingStorage().netShapes(net).front().id, rectangle);

  EXPECT_THROW(design.routingStorage().validateRestoredRoutingState(), std::runtime_error);
}

TEST_F(DesignStorageTest, RestoredBlockPinValidationRejectsWrongParent)
{
  const auto term = design.netlistStorage().createBlockTerm(
      DesignBlockTerm{.name = "IN"},
      {DesignBlockPin{.rectangles = {{.layer = layer, .rectangle = {0, 0, 10, 10}}}}});
  const auto pin = design.netlistStorage().blockPins(term).front();
  design.designRegistry().registry().get<DesignBlockPin>(pin.entity()).term = {};

  EXPECT_THROW(design.netlistStorage().validateRestoredBlockPins(), std::runtime_error);
}

TEST_F(DesignStorageTest, RestoredGeometryValidationRejectsDuplicateLocalSerials)
{
  const auto net = design.netlistStorage().createSpecialNet(DesignNet{.name = "VDD"});
  const auto rectangle = design.routingStorage().appendNetShape(
      net, DesignNetRectangle{.layer = routing_layer, .rectangle = {0, 0, 10, 10}});
  auto& geometry = design.designRegistry().registry().get<DesignNetGeometry>(net.entity());
  geometry.shapes.push_back({.id = rectangle,
      .shape = DesignNetPolygon{.layer = routing_layer, .points = {{0, 0}, {10, 0}, {10, 10}}}});

  EXPECT_THROW(design.routingStorage().validateRestoredRoutingState(), std::runtime_error);
}

#ifdef ECCDB_TEST_VIEWER_SHAPE_INDEX
TEST(UnifiedGeometryService, BulkRouteWriteMaintainsGeometryIndexAndRollsBackFailedReplacement)
{
  TechStore technology;
  const auto routing_layer = technology.createRoutingLayer(TechLayerInfo{.name = "M1"});
  LibraryStore library(technology.techRegistry());
  DesignStore design(technology.techRegistry(), library.libraryRegistry());
  const auto net = design.netlistStorage().createNet(DesignNet{.name = "N1"});
  DatabaseContext context{design, &technology};
  RoutingService service{context};
  const std::array<RouteShape, 1> first{
      RoutePatch{.layer = routing_layer, .rectangle = {10, 10, 20, 20}}};
  const auto wire = service.replaceRouted(net, first);
  const auto id = design.routingStorage().shapeIds(wire).front();
  DesignGeometrySpatialIndex spatial_index{design};
  const auto initial = spatial_index.query(net, Rect{0, 0, 30, 30});
  ASSERT_EQ(initial.size(), 1u);
  EXPECT_EQ(initial.front(), id);

  const std::array<RouteShape, 2> invalid{
      RoutePatch{.layer = routing_layer, .rectangle = {100, 100, 110, 110}},
      RoutePatch{.layer = routing_layer, .rectangle = {20, 20, 10, 10}}};
  EXPECT_THROW(static_cast<void>(service.replaceRouted(net, invalid)), std::invalid_argument);
  EXPECT_TRUE(design.routingStorage().contains(wire));
  EXPECT_TRUE(design.routingStorage().contains(id));
  EXPECT_EQ(spatial_index.query(Rect{0, 0, 200, 200}), initial);

  const std::array<RouteShape, 1> moved{
      RoutePatch{.layer = routing_layer, .rectangle = {100, 100, 110, 110}}};
  const auto replacement = service.replaceRouted(net, moved);
  EXPECT_FALSE(design.routingStorage().contains(id));
  EXPECT_TRUE(spatial_index.query(net, Rect{0, 0, 30, 30}).empty());
  const auto updated = spatial_index.query(replacement, Rect{90, 90, 120, 120});
  ASSERT_EQ(updated.size(), 1u);
  EXPECT_EQ(updated.front(), design.routingStorage().shapeIds(replacement).front());
}
#endif

}  // namespace
}  // namespace eccdb

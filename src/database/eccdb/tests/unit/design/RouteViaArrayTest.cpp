// SPDX-License-Identifier: MulanPSL-2.0

#include <climits>
#include <stdexcept>
#include <vector>

#include "DesignTestFixture.h"
#include "design/routing/RouteViaArray.h"
#include "geometry/RouteViaArray.h"

namespace eccdb {
namespace {

TEST(RouteViaArrayTest, NonArrayVisitsTheAnchorOnce)
{
  const DesignRouteVia route{.origin = {.position = {10, -20}}};
  std::vector<Point> origins;
  forEachRouteViaOrigin(route, [&](Point point) { origins.push_back(point); });
  EXPECT_EQ(origins, (std::vector<Point>{{10, -20}}));
  origins.clear();
  forEachRouteViaOrigin(route, [&](Point point) { origins.push_back(point); }, true);
  EXPECT_EQ(origins, (std::vector<Point>{{10, -20}}));
  EXPECT_EQ(routeViaArrayOrigin(route, 0, 0), (Point{10, -20}));
  EXPECT_THROW(static_cast<void>(routeViaArrayOrigin(route, 1, 0)), std::out_of_range);
}

TEST(RouteViaArrayTest, VisitsRowsThenColumnsForEitherStepSign)
{
  DesignRouteVia route{.origin = {.position = {100, 200}},
                       .via = {.flags = DesignWireViaFlag::kHasArray,
                               .rows = 2, .columns = 3, .step_x = 7, .step_y = 9}};
  std::vector<Point> origins;
  forEachRouteViaOrigin(route, [&](Point point) { origins.push_back(point); });
  EXPECT_EQ(origins, (std::vector<Point>{{100, 200}, {107, 200}, {114, 200},
                                        {100, 209}, {107, 209}, {114, 209}}));
  EXPECT_EQ(routeViaArrayOrigin(route, 1, 2), (Point{114, 209}));
  route.via.step_x = -7;
  route.via.step_y = -9;
  origins.clear();
  forEachRouteViaOrigin(route, [&](Point point) { origins.push_back(point); });
  EXPECT_EQ(origins, (std::vector<Point>{{100, 200}, {93, 200}, {86, 200},
                                        {100, 191}, {93, 191}, {86, 191}}));
  EXPECT_EQ(routeViaArrayOrigin(route, 1, 2), (Point{86, 191}));
}

TEST(RouteViaArrayTest, EnvelopeVisitsFirstAndLastIncludingOneElementArrays)
{
  DesignRouteVia route{.origin = {.position = {100, 200}},
                       .via = {.flags = DesignWireViaFlag::kHasArray,
                               .rows = 2, .columns = 3, .step_x = -7, .step_y = 9}};
  std::vector<Point> origins;
  forEachRouteViaOrigin(route, [&](Point point) { origins.push_back(point); }, true);
  EXPECT_EQ(origins, (std::vector<Point>{{100, 200}, {86, 209}}));
  route.via.rows = route.via.columns = 1;
  origins.clear();
  forEachRouteViaOrigin(route, [&](Point point) { origins.push_back(point); }, true);
  EXPECT_EQ(origins, (std::vector<Point>{{100, 200}, {100, 200}}));
}

TEST(RouteViaArrayTest, RejectsInvalidDimensionsAndIndicesBeforeVisiting)
{
  DesignRouteVia route{.via = {.flags = DesignWireViaFlag::kHasArray, .rows = 0, .columns = 2}};
  uint32_t visits = 0;
  EXPECT_THROW(forEachRouteViaOrigin(route, [&](Point) { ++visits; }), std::invalid_argument);
  EXPECT_THROW(static_cast<void>(routeViaArrayOrigin(route, 0, 0)), std::invalid_argument);
  route.via.rows = 2;
  route.via.columns = 0;
  EXPECT_THROW(forEachRouteViaOrigin(route, [&](Point) { ++visits; }, true), std::invalid_argument);
  EXPECT_EQ(visits, 0u);
  route.via.columns = 3;
  EXPECT_THROW(static_cast<void>(routeViaArrayOrigin(route, 2, 0)), std::out_of_range);
  EXPECT_THROW(static_cast<void>(routeViaArrayOrigin(route, 0, 3)), std::out_of_range);
}

TEST(RouteViaArrayTest, RejectsBothCoordinateOverflowsAndExtremeIndexProducts)
{
  DesignRouteVia route{.origin = {.position = {INT32_MAX, INT32_MIN}},
                       .via = {.flags = DesignWireViaFlag::kHasArray,
                               .rows = 2, .columns = 2, .step_x = 1, .step_y = -1}};
  EXPECT_THROW(static_cast<void>(routeViaArrayOrigin(route, 0, 1)), std::overflow_error);
  EXPECT_THROW(static_cast<void>(routeViaArrayOrigin(route, 1, 0)), std::overflow_error);
  std::vector<Point> origins;
  EXPECT_THROW(forEachRouteViaOrigin(route, [&](Point point) { origins.push_back(point); }, true), std::overflow_error);
  EXPECT_EQ(origins, (std::vector<Point>{{INT32_MAX, INT32_MIN}}));
  route.origin.position = {INT32_MIN, INT32_MAX};
  route.via.rows = route.via.columns = UINT32_MAX;
  route.via.step_x = INT32_MIN;
  route.via.step_y = INT32_MAX;
  EXPECT_THROW(static_cast<void>(routeViaArrayOrigin(route, 0, UINT32_MAX - 1)), std::overflow_error);
  EXPECT_THROW(static_cast<void>(routeViaArrayOrigin(route, UINT32_MAX - 1, 0)), std::overflow_error);
}

TEST_F(DesignStorageTest, RouteViaPlacementAdapterKeepsDefinitionOrientationAndOrder)
{
  const DesignRouteVia route{.origin = {.position = {100, 200}},
                             .via = {.tech_via = tech_via, .orientation = DesignOrientation::kW,
                                     .flags = DesignWireViaFlag::kHasArray,
                                     .rows = 2, .columns = 2, .step_x = -20, .step_y = 30}};
  std::vector<Point> origins;
  forEachRouteViaPlacement(route, [&](const PhysicalViaPlacement& placement) {
    EXPECT_EQ(placement.tech_via, tech_via);
    EXPECT_FALSE(placement.design_via);
    EXPECT_EQ(placement.orientation, DesignOrientation::kW);
    origins.push_back(placement.origin);
  });
  EXPECT_EQ(origins, (std::vector<Point>{{100, 200}, {80, 200}, {100, 230}, {80, 230}}));
}

TEST_F(DesignStorageTest, RoutedViaArrayBoundsAndLayerVisitsShareCheckedOrigins)
{
  auto& routing = design.routingStorage();
  const auto via = routing.createVia({.name = "ARRAY", .rectangles = {{.layer = layer, .rectangle = {-4, -2, 4, 2}}}});
  const auto net = design.netlistStorage().createSpecialNet(DesignNet{.name = "VDD"});
  const auto wire = routing.createWire(DesignWire{.net = net});
  const auto shape = routing.createShape(
      wire, {.layer = routing_layer, .flags = DesignWirePathFlag::kHasWidth,
             .geometry = DesignRouteVia{.origin = {.position = {100, 200}},
                                        .via = {.design_via = via, .orientation = DesignOrientation::kW,
                                                .flags = DesignWireViaFlag::kHasArray,
                                                .rows = 2, .columns = 3, .step_x = -20, .step_y = 30}}},
      DesignRouteShapeAttributes{.width = 20});
  EXPECT_EQ(routing.shapeBoundingBox(shape), (Rect{58, 196, 102, 234}));
  std::vector<Rect> bounds;
  ASSERT_TRUE(routing.forEachViaLayerBounds(shape, [&](TechLayerId current, Rect rect) {
    EXPECT_EQ(current, layer);
    bounds.push_back(rect);
  }));
  EXPECT_EQ(bounds, (std::vector<Rect>{{98, 196, 102, 204}, {78, 196, 82, 204}, {58, 196, 62, 204},
                                      {98, 226, 102, 234}, {78, 226, 82, 234}, {58, 226, 62, 234}}));
  bounds.clear();
  ASSERT_TRUE(routing.forEachViaLayerBounds(shape, [&](TechLayerId, Rect rect) { bounds.push_back(rect); }, true));
  EXPECT_EQ(bounds, (std::vector<Rect>{{98, 196, 102, 204}, {58, 226, 62, 234}}));
}

TEST_F(DesignStorageTest, RoutedViaBoundsRejectOutOfRangeOriginsEvenForOffsetOutlines)
{
  auto& routing = design.routingStorage();
  const auto via = routing.createVia(
      {.name = "OFFSET", .rectangles = {{.layer = layer, .rectangle = {-1000, -1000, -800, -800}}}});
  const auto net = design.netlistStorage().createSpecialNet(DesignNet{.name = "VSS"});
  const auto wire = routing.createWire(DesignWire{.net = net});
  const auto shape = routing.createShape(
      wire, {.layer = routing_layer, .flags = DesignWirePathFlag::kHasWidth,
             .geometry = DesignRouteVia{.origin = {.position = {INT32_MAX - 100, 0}},
                                        .via = {.design_via = via, .flags = DesignWireViaFlag::kHasArray,
                                                .rows = 1, .columns = 2, .step_x = 200}}},
      DesignRouteShapeAttributes{.width = 20});
  EXPECT_THROW(static_cast<void>(routing.shapeBoundingBox(shape)), std::overflow_error);
  EXPECT_THROW(static_cast<void>(routing.forEachViaLayerBounds(shape, [](TechLayerId, Rect) {}, true)), std::overflow_error);
}

TEST_F(DesignStorageTest, ViaBoundsDistinguishUnresolvedDefinitionsFromEmptyVisits)
{
  auto& routing = design.routingStorage();
  const auto net = design.netlistStorage().createNet({.name = "signal"});
  const auto wire = routing.createWire({.net = net});
  const auto shape = routing.createShape(wire, {.layer = routing_layer, .geometry = DesignRouteVia{.via = {.tech_via = tech_via}}});
  const auto local = routing.createVia({.name = "LOCAL", .rectangles = {{.layer = layer, .rectangle = {-2, -1, 2, 1}}}});
  const auto unexpected = [](TechLayerId, Rect) { ADD_FAILURE() << "Unresolved via emitted geometry"; };
  EXPECT_FALSE(routing.forEachViaLayerBounds(shape, {}));
  EXPECT_FALSE(routing.forEachViaLayerBounds(shape, unexpected));
  EXPECT_FALSE(routing.forEachViaLayerBounds(DesignNetVia{.design_via = local}, unexpected));
  EXPECT_FALSE(routing.forEachViaLayerBounds(DesignNetVia{.design_via = local, .origins = {{0, 0}}}, {}));
  EXPECT_FALSE(routing.viaRoutingLayers(tech_via, local));

  const auto check_unresolved = [&](TechViaMasterId master_id, DesignViaId local_id) {
    const DesignNetVia via{.tech_via = master_id, .design_via = local_id, .origins = {{10, 20}}};
    EXPECT_FALSE(routing.forEachViaLayerBounds(via, unexpected));
    EXPECT_FALSE(routing.viaRoutingLayers(master_id, local_id));
    EXPECT_THROW(static_cast<void>(routing.viaPlacementBounds(master_id, local_id, {}, DesignOrientation::kN)),
                 std::invalid_argument);
  };
  check_unresolved({}, {});
  check_unresolved({}, DesignViaId{net.entity()});
  check_unresolved(tech_via, {});
  ASSERT_TRUE(routing.destroyVia(local));
  tech.registry().destroy(tech_via.entity());
  check_unresolved({}, local);
  check_unresolved(tech_via, {});
}

TEST_F(DesignStorageTest, TechnologyViaPreservesValidBottomBoundsWithoutCutOrTopGeometry)
{
  auto& routing = design.routingStorage();
  auto& geometry = tech.registry().emplace<TechViaGeometry>(tech_via.entity());
  geometry.bottom_layer = routing_layer;
  geometry.bottom_geometry.rects.push_back({-1, -2, 3, 4});
  const DesignNetVia via{.tech_via = tech_via, .origins = {{10, 20}, {-10, -20}}};
  std::vector<Rect> bounds;
  EXPECT_FALSE(routing.viaRoutingLayers(tech_via, {}));
  ASSERT_TRUE(routing.forEachViaLayerBounds(via, [&](TechLayerId current, Rect rect) {
    EXPECT_EQ(current, layer);
    bounds.push_back(rect);
  }));
  EXPECT_EQ(bounds, (std::vector<Rect>{{9, 18, 13, 24}, {-11, -22, -7, -16}}));
}

TEST_F(DesignStorageTest, FixedViaRejectsMissingLayersAndEmptyRestoredPolygons)
{
  auto& routing = design.routingStorage();
  const auto local = routing.createVia({.name = "POLY", .polygons = {{.layer = layer, .points = {{0, 0}, {8, 0}, {4, 4}}}}});
  const DesignNetVia via{.design_via = local, .origins = {{2, 3}}};
  const auto unexpected = [](TechLayerId, Rect) { ADD_FAILURE() << "Invalid geometry emitted bounds"; };
  auto& definition = design.designRegistry().registry().get<DesignVia>(local.entity());
  auto& polygon = definition.polygons.at(0);
  polygon.points.clear();
  EXPECT_THROW(static_cast<void>(routing.forEachViaLayerBounds(via, unexpected)), std::invalid_argument);
  EXPECT_THROW(static_cast<void>(routing.viaPlacementBounds({}, local, {}, DesignOrientation::kN)), std::invalid_argument);
  polygon.points = {{0, 0}, {8, 0}, {4, 4}};
  polygon.layer = TechLayerId{tech_via.entity()};
  EXPECT_FALSE(routing.forEachViaLayerBounds(via, unexpected));
  const auto stale_layer = tech.registry().create();
  tech.registry().destroy(stale_layer);
  definition.rectangles.push_back({.layer = TechLayerId{stale_layer}, .rectangle = {0, 0, 5, 5}});
  EXPECT_FALSE(routing.forEachViaLayerBounds(via, unexpected));
  EXPECT_FALSE(routing.viaRoutingLayers({}, local));
}

TEST_F(DesignStorageTest, RestoredGeneratedViaRejectsEmptyArraysAndVisitsOnlyResolvedLayers)
{
  auto& registry = design.designRegistry().registry();
  const DesignViaId local{registry.create()};
  auto& definition = registry.emplace<DesignVia>(local.entity(), DesignVia{
      .name = "GENERATED", .flags = DesignViaFlag::kGenerated,
      .generated = {.bottom_layer = routing_layer, .cut_size_x = 4, .cut_size_y = 2, .row_count = 0}});
  const DesignNetVia via{.design_via = local, .origins = {{20, 40}}};
  std::vector<Rect> bounds;
  const auto visit = [&](TechLayerId current, Rect rect) {
    EXPECT_EQ(current, layer);
    bounds.push_back(rect);
  };
  auto& routing = design.routingStorage();
  EXPECT_FALSE(routing.forEachViaLayerBounds(via, visit));
  EXPECT_TRUE(bounds.empty());
  definition.generated.row_count = 1;
  ASSERT_TRUE(routing.forEachViaLayerBounds(via, visit));
  EXPECT_EQ(bounds, (std::vector<Rect>{{18, 39, 22, 41}}));
}

TEST_F(DesignStorageTest, ViaExitLayerMustMatchTheUniqueRoutingLayerPair)
{
  const auto add_layer = [&](const char* name) {
    const auto entity = tech.registry().create();
    tech.registry().emplace<TechLayerInfo>(entity, TechLayerInfo{.name = name});
    tech.registry().emplace<TechRoutingLayer>(entity);
    return TechRoutingLayerId{entity};
  };
  const auto middle = add_layer("M2");
  const auto upper = add_layer("M3");
  auto& routing = design.routingStorage();
  const auto net = design.netlistStorage().createNet({.name = "signal"});
  const auto wire = routing.createWire({.net = net});
  DesignVia definition{.name = "STACK", .rectangles = {{.layer = layer, .rectangle = {-4, -4, 4, 4}},
                                                       {.layer = TechLayerId{middle.entity()}, .rectangle = {-2, -2, 2, 2}}}};
  const auto local = routing.createVia(definition);
  const auto append = [&](TechRoutingLayerId entry, TechRoutingLayerId exit_layer) {
    return routing.createShape(wire, {.layer = entry, .geometry = DesignRouteVia{.via = {.design_via = local},
                                                                               .exit_layer = exit_layer}});
  };
  EXPECT_THROW(append(routing_layer, TechRoutingLayerId{tech_via.entity()}), std::invalid_argument);
  EXPECT_THROW(append(routing_layer, routing_layer), std::invalid_argument);
  EXPECT_THROW(append(upper, middle), std::invalid_argument);
  EXPECT_TRUE(routing.shapeIds(wire).empty());
  const auto descending = append(middle, {});
  EXPECT_EQ(std::get<DesignRouteVia>(routing.shape(descending).geometry).exit_layer, routing_layer);
  definition.rectangles.push_back({.layer = TechLayerId{upper.entity()}, .rectangle = {-1, -1, 1, 1}});
  definition.polygons.push_back({.layer = layer, .points = {{0, 0}, {2, 0}, {0, 2}}});
  routing.updateVia(local, definition);
  EXPECT_FALSE(routing.viaRoutingLayers({}, local));
}

TEST_F(DesignStorageTest, RestoredRouteViaRejectsEachZeroArrayDimensionBeforeVisiting)
{
  auto& routing = design.routingStorage();
  const auto local = routing.createVia({.name = "ARRAY", .rectangles = {{.layer = layer, .rectangle = {-2, -2, 2, 2}}}});
  const auto net = design.netlistStorage().createSpecialNet({.name = "VDD"});
  const auto wire = routing.createWire({.net = net});
  const auto shape = routing.createShape(
      wire, {.layer = routing_layer, .flags = DesignWirePathFlag::kHasWidth,
             .geometry = DesignRouteVia{.via = {.design_via = local, .flags = DesignWireViaFlag::kHasArray,
                                                .rows = 2, .columns = 2, .step_x = 10, .step_y = 10}}},
      DesignRouteShapeAttributes{.width = 4});
  auto& stored = design.designRegistry().registry().get<DesignWire>(wire.entity());
  ASSERT_NE(stored.cold, nullptr);
  auto& array = stored.cold->extras.at(stored.vias.at(0).cold_index);
  const auto unexpected = [](TechLayerId, Rect) { ADD_FAILURE() << "Empty array emitted geometry"; };
  array.rows = 0;
  EXPECT_FALSE(routing.forEachViaLayerBounds(shape, unexpected));
  array.rows = 2;
  array.columns = 0;
  EXPECT_FALSE(routing.forEachViaLayerBounds(shape, unexpected, true));
}

TEST_F(DesignStorageTest, SegmentBoundsFallBackToLayerWidthWhenNdrDataBecomesUnavailable)
{
  auto& routing = design.routingStorage();
  auto& registry = design.designRegistry().registry();
  tech.registry().get<TechRoutingLayer>(layer.entity()).width = 5;
  const auto other = tech.registry().create();
  tech.registry().emplace<TechLayerInfo>(other, TechLayerInfo{.name = "M2"});
  tech.registry().emplace<TechRoutingLayer>(other);
  const auto local = routing.createNonDefaultRule(
      {.name = "LOCAL", .layer_rules = {{.layer = TechLayerId{other}, .width = 40}, {.layer = layer, .width = 10}}});
  const auto add_segment = [&](DesignNet net) {
    const auto wire = routing.createWire({.net = design.netlistStorage().createNet(net)});
    return routing.createShape(wire, {.layer = routing_layer,
                                      .geometry = DesignRouteSegment{.begin = {.position = {20, 0}}, .end = {.position = {0, 0}}}});
  };
  const auto local_segment = add_segment({.name = "local", .flags = DesignNetFlag::kHasNonDefaultRule,
                                          .design_non_default_rule = local});
  const Rect fallback{-2, -2, 23, 3};
  EXPECT_EQ(routing.shapeBoundingBox(local_segment), (Rect{-5, -5, 25, 5}));
  registry.get<DesignNonDefaultRule>(local.entity()).layer_rules.back().width = 0;
  EXPECT_EQ(routing.shapeBoundingBox(local_segment), fallback);
  registry.remove<DesignNonDefaultRule>(local.entity());
  EXPECT_EQ(routing.shapeBoundingBox(local_segment), fallback);
  registry.destroy(local.entity());
  EXPECT_EQ(routing.shapeBoundingBox(local_segment), fallback);

  const auto tech_segment = add_segment({.name = "tech", .flags = DesignNetFlag::kHasNonDefaultRule,
                                         .non_default_rule = non_default_rule});
  EXPECT_EQ(routing.shapeBoundingBox(tech_segment), fallback);
  auto& rules = tech.registry().emplace<TechNdrRoutingRules>(non_default_rule.entity());
  rules.values = {{.layer = TechRoutingLayerId{other}, .width = 40}, {.layer = routing_layer, .width = 12}};
  EXPECT_EQ(routing.shapeBoundingBox(tech_segment), (Rect{-6, -6, 26, 6}));
  rules.values.back().width = -1;
  EXPECT_EQ(routing.shapeBoundingBox(tech_segment), fallback);
  tech.registry().destroy(non_default_rule.entity());
  EXPECT_EQ(routing.shapeBoundingBox(tech_segment), fallback);
}

TEST_F(DesignStorageTest, SpecialSegmentBoundsDistinguishFlushEndsDiagonalCapsAndZeroLength)
{
  auto& routing = design.routingStorage();
  const auto net = design.netlistStorage().createSpecialNet({.name = "VDD"});
  const auto wire = routing.createWire({.net = net});
  const auto bounds = [&](DesignWirePoint begin, DesignWirePoint end) {
    const auto shape = routing.createShape(wire, {.layer = routing_layer, .flags = DesignWirePathFlag::kHasWidth,
                                                  .geometry = DesignRouteSegment{begin, end}},
                                           DesignRouteShapeAttributes{.width = 5});
    return routing.shapeBoundingBox(shape);
  };
  const DesignWirePoint start{.position = {10, 20}};
  EXPECT_EQ(bounds(start, start), (Rect{8, 18, 13, 23}));
  EXPECT_EQ(bounds(start, {.position = {30, 20}}), (Rect{10, 18, 30, 23}));
  EXPECT_EQ(bounds(start, {.position = {10, 40}}), (Rect{8, 20, 13, 40}));
  EXPECT_EQ(bounds(start, {.position = {30, 40}}), (Rect{5, 15, 36, 46}));
  EXPECT_EQ(bounds({.position = {30, 40}, .flags = DesignWirePointFlag::kHasExtension, .extension = 7},
                   {.position = {10, 20}, .flags = DesignWirePointFlag::kHasExtension, .extension = 2}),
            (Rect{1, 11, 40, 50}));
  EXPECT_THROW(static_cast<void>(routing.segmentWidth({.flags = DesignWirePathFlag::kHasWidth}, nullptr)),
               std::invalid_argument);
}

TEST_F(DesignStorageTest, PointBoundsAcceptDbuLimitsWhileExpandedSegmentsCheckBothExtremes)
{
  auto& routing = design.routingStorage();
  tech.registry().get<TechRoutingLayer>(layer.entity()).width = 2;
  const auto net = design.netlistStorage().createNet({.name = "signal"});
  const auto wire = routing.createWire({.net = net});
  const auto point = routing.createShape(
      wire, {.layer = routing_layer, .geometry = DesignRoutePoint{.point = {.position = {INT32_MIN, INT32_MAX}}}});
  EXPECT_EQ(routing.shapeBoundingBox(point), (Rect{INT32_MIN, INT32_MAX, INT32_MIN, INT32_MAX}));
  const auto unexpected = [](TechLayerId, Rect) { ADD_FAILURE() << "A point emitted via bounds"; };
  EXPECT_FALSE(routing.forEachViaLayerBounds(point, unexpected));
  ASSERT_TRUE(routing.destroyShape(point));
  EXPECT_FALSE(routing.forEachViaLayerBounds(point, unexpected));
  EXPECT_THROW(static_cast<void>(routing.shapeBoundingBox(point)), std::out_of_range);
  for (const auto coordinate : {INT32_MIN, INT32_MAX}) {
    const auto segment = routing.createShape(
        wire, {.layer = routing_layer, .geometry = DesignRouteSegment{.begin = {.position = {coordinate, 0}},
                                                                      .end = {.position = {coordinate, 20}}}});
    EXPECT_THROW(static_cast<void>(routing.shapeBoundingBox(segment)), std::overflow_error);
  }
}

}  // namespace
}  // namespace eccdb

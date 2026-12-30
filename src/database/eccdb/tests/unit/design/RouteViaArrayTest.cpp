// SPDX-License-Identifier: MulanPSL-2.0

#include <climits>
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

}  // namespace
}  // namespace eccdb

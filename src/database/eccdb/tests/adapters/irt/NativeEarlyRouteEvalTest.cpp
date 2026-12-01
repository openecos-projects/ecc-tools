// SPDX-License-Identifier: MulanPSL-2.0

#include <gtest/gtest.h>

#include "adapters/irt/NativeEarlyRoute.h"
#include "adapters/irt/NativeRudyEval.h"
#include "design/DesignStore.h"
#include "library/LibraryStore.h"
#include "service/context/DatabaseContext.h"
#include "service/floorplan/FloorplanService.h"
#include "service/geometry/PhysicalDesignService.h"
#include "tech/TechStore.h"

namespace eccdb::adapters {
namespace {

class NativeEvalTest : public testing::Test
{
 protected:
  TechRoutingLayerId addLayer(std::string name)
  {
    return tech.createRoutingLayer({.name = std::move(name)}, {.direction = TechRoutingDirection::kHorizontal, .width = 1});
  }

  void setDie(int32_t width, int32_t height, int32_t row_height = 1)
  {
    pin_layer = addLayer("M1");
    FloorplanService floorplan(context);
    floorplan.setDieArea({.boundary = {{0, 0}, {width, 0}, {width, height}, {0, height}}});
    const auto site = library.siteStorage().createSite({.name = "core", .width = 1, .height = row_height});
    static_cast<void>(floorplan.createRow(
        {.name = "ROW", .site = site, .repeat_count_x = static_cast<uint32_t>(width), .repeat_count_y = 1, .step_x = 1}));
  }

  void addNet(std::initializer_list<Point> points, DesignSignalUse use = DesignSignalUse::kSignal)
  {
    auto& netlist = design.netlistStorage();
    const auto net = netlist.createNet({.name = "net" + std::to_string(net_count++), .use = use});
    int pin_index = 0;
    for (const auto point : points) {
      const auto io = netlist.createIoPin(
          {.name = "pin" + std::to_string(net_count) + "_" + std::to_string(pin_index++)},
          {DesignBlockPinInput{.flags = DesignIoPinPortFlag::kExplicit | DesignIoPinPortFlag::kHasPlacement,
                               .placement_status = DesignPlacementStatus::kFixed,
                               .origin = point,
                               .rectangles = {{.layer = TechLayerId{pin_layer.entity()}, .rectangle = {0, 0, 2, 2}}}}});
      netlist.connect(io, net);
    }
  }

  void expectUtilization(const DirectionalUtilization& stats, double h, double v, double u)
  {
    EXPECT_DOUBLE_EQ(stats.horizontal.max, h);
    EXPECT_DOUBLE_EQ(stats.vertical.max, v);
    EXPECT_DOUBLE_EQ(stats.combined.max, u);
    EXPECT_DOUBLE_EQ(stats.horizontal.top_average, h / 4);
    EXPECT_DOUBLE_EQ(stats.vertical.top_average, v / 4);
    EXPECT_DOUBLE_EQ(stats.combined.top_average, u / 4);
  }

  TechStore tech;
  LibraryStore library{tech.techRegistry()};
  DesignStore design{tech.techRegistry(), library.libraryRegistry(), &tech.geometryRegistry()};
  DatabaseContext context{tech, library, design};
  TechRoutingLayerId pin_layer;
  int net_count = 0;
};

TEST_F(NativeEvalTest, IrtEarlyRouteUsesLegacySignalLayerBounds)
{
  const PhysicalDesignService physical(context);
  for (const auto* name : {"MET1", "MET2", "MET3", "MET4", "MET5", "TOPMETAL"}) {
    static_cast<void>(addLayer(name));
  }
  const auto bounds = defaultEarlyRouteLayerBounds(physical);
  ASSERT_TRUE(bounds);
  EXPECT_EQ(bounds->bottom, "MET2");
  EXPECT_EQ(bounds->top, "MET4");
}

TEST_F(NativeEvalTest, IrtEarlyRouteLeavesShortStackBoundsUnset)
{
  const PhysicalDesignService physical(context);
  static_cast<void>(addLayer("M1"));
  static_cast<void>(addLayer("M2"));
  EXPECT_FALSE(defaultEarlyRouteLayerBounds(physical));
  static_cast<void>(addLayer("M3"));
  EXPECT_FALSE(defaultEarlyRouteLayerBounds(physical));
  static_cast<void>(addLayer("M4"));
  EXPECT_FALSE(defaultEarlyRouteLayerBounds(physical));
  static_cast<void>(addLayer("M5"));
  const auto bounds = defaultEarlyRouteLayerBounds(physical);
  ASSERT_TRUE(bounds);
  EXPECT_EQ(bounds->bottom, "M2");
  EXPECT_EQ(bounds->top, "M3");
}

TEST_F(NativeEvalTest, RudyHorizontalNet)
{
  setDie(5, 5);
  addNet({{0, 0}, {3, 0}});
  const auto result = evaluateNativeRudy(context);
  expectUtilization(result.rudy, 3.0 / 25, 1.0 / 25, 4.0 / 25);
  expectUtilization(result.lutrudy, 3.0 / 25, 1.0 / 25, 4.0 / 25);
}

TEST_F(NativeEvalTest, RudyVerticalNet)
{
  setDie(5, 5);
  addNet({{0, 0}, {0, 3}});
  const auto result = evaluateNativeRudy(context);
  expectUtilization(result.rudy, 1.0 / 25, 3.0 / 25, 4.0 / 25);
  expectUtilization(result.lutrudy, 1.0 / 25, 3.0 / 25, 4.0 / 25);
}

TEST_F(NativeEvalTest, RudyDiagonalNet)
{
  setDie(5, 5);
  addNet({{0, 0}, {3, 2}});
  const auto result = evaluateNativeRudy(context);
  expectUtilization(result.rudy, 3.0 / 25, 2.0 / 25, 5.0 / 25);
  expectUtilization(result.lutrudy, 3.0 / 25, 2.0 / 25, 5.0 / 25);
}

TEST_F(NativeEvalTest, RudyLShapedNetUsesLnessAndWideGridAreas)
{
  setDie(100'000, 100'000, 20'000);
  addNet({{0, 0}, {90'000, 0}, {0, 90'000}, {45'000, 45'000}});
  const auto result = evaluateNativeRudy(context);
  constexpr double direction = 90'000.0 / 10'000'000'000;
  expectUtilization(result.rudy, direction, direction, 2 * direction);
  // A square with four pins and L-ness 0.5 selects the 1.115 LUT entry.
  expectUtilization(result.lutrudy, 1.115 * direction, 1.115 * direction, 2 * 1.115 * direction);
}

TEST_F(NativeEvalTest, RudyClampsOutOfDieIndicesAndClipsOverlap)
{
  setDie(7, 5);
  addNet({{2, 0}, {9, 0}});
  addNet({{7, 1}, {9, 1}});
  const auto result = evaluateNativeRudy(context);
  // Only the last cell has full horizontal overlap. It is 2 DBU wide.
  expectUtilization(result.rudy, 2.0 / 10, 2.0 / 70, 16.0 / 70);
  expectUtilization(result.lutrudy, 2.0 / 10, 2.0 / 70, 16.0 / 70);
}

TEST_F(NativeEvalTest, RudyWeightsTopPercentiles)
{
  setDie(100, 100);
  addNet({{0, 0}, {98, 0}});
  const auto result = evaluateNativeRudy(context);
  for (const auto& stats : {result.rudy, result.lutrudy}) {
    EXPECT_DOUBLE_EQ(stats.horizontal.max, 5.0 / 25);
    EXPECT_DOUBLE_EQ(stats.vertical.max, 5.0 / (25 * 98));
    EXPECT_DOUBLE_EQ(stats.combined.max, (5.0 / 25) * (1 + 1.0 / 98));
    // 400 cells. The top 2, 4, 8 and 20 cells have 10, 20, 40 and 98 DBU of overlap.
    const double top = (0.4 * 10 + 0.3 * 20 + 0.2 * 40 + 0.1 * 98) / (4 * 25);
    EXPECT_DOUBLE_EQ(stats.horizontal.top_average, top);
    EXPECT_DOUBLE_EQ(stats.vertical.top_average, top / 98);
    EXPECT_DOUBLE_EQ(stats.combined.top_average, top * (1 + 1.0 / 98));
  }
}

TEST_F(NativeEvalTest, RudyEmptyDesignAndNets)
{
  auto result = evaluateNativeRudy(context);
  expectUtilization(result.rudy, 0, 0, 0);
  expectUtilization(result.lutrudy, 0, 0, 0);

  pin_layer = addLayer("M1");
  FloorplanService(context).setDieArea({.boundary = {{0, 0}, {6, 0}, {6, 6}, {0, 6}}});
  addNet({});
  addNet({{0, 0}, {3, 3}}, DesignSignalUse::kPower);
  result = evaluateNativeRudy(context);
  expectUtilization(result.rudy, 0, 0, 0);
  expectUtilization(result.lutrudy, 0, 0, 0);
}

}  // namespace
}  // namespace eccdb::adapters

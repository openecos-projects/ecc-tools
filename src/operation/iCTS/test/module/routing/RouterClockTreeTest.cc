// ***************************************************************************************
// Copyright (c) 2023-2025 Peng Cheng Laboratory
// Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip
//
// iEDA is licensed under Mulan PSL v2.
// You can use this software according to the terms and conditions of the Mulan PSL v2.
// You may obtain a copy of Mulan PSL v2 at:
// http://license.coscl.org.cn/MulanPSL2
//
// THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
// EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT,
// MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
//
// See the Mulan PSL v2 for more details.
// ***************************************************************************************
/**
 * @file RouterClockTreeTest.cc
 * @author Dawn Li (dawnli619215645@gmail.com)
 * @date 2026-03-29
 * @brief Unit tests for clock routing tree specialization.
 */

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <numeric>
#include <span>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

#include "ClockWireTechnology.hh"
#include "FLUTERouter.hh"
#include "IdbCellMaster.h"
#include "IdbDesign.h"
#include "IdbDie.h"
#include "IdbEnum.h"
#include "IdbInstance.h"
#include "IdbLayer.h"
#include "IdbLayerShape.h"
#include "IdbLayout.h"
#include "IdbNet.h"
#include "IdbObs.h"
#include "IdbSpecialNet.h"
#include "IdbSpecialWire.h"
#include "IdbUnits.h"
#include "IdbViaMaster.h"
#include "IdbVias.h"
#include "SteinerTree.hh"
#include "data_manager/io/Wrapper.hh"
#include "flute3/flute.h"
#include "geometry/Point.hh"
#include "gtest/gtest.h"
#include "routing/Router.hh"
#include "routing/route_geometry/ClockRouteObstacles.hh"
#include "toolkit/RootedFlute.hh"

namespace icts_test {
namespace {

using icts::ClockRouteLengthDbu;
using icts::ClockRoutePath;
using Router = icts::Router;
using Point = icts::Point<int>;

constexpr int kTerminalX = 100;
constexpr int kTerminalY = 200;
constexpr int kSteinerX = 80;
constexpr int kSteinerY = 180;
constexpr double kTerminalPinCap = 0.18;
constexpr double kTerminalInsertionDelay = 0.9;
constexpr double kDriverPinCap = 0.26;
constexpr double kDriverInsertionDelay = 0.35;
constexpr double kLoadPinCap0 = 0.11;
constexpr double kLoadPinCap1 = 0.13;
constexpr double kLoadPinCap2 = 0.17;
constexpr double kLoadInsertionDelay0 = 0.51;
constexpr double kLoadInsertionDelay1 = 0.63;
constexpr double kLoadInsertionDelay2 = 0.74;
constexpr int kFluteLoad0X = 100;
constexpr int kFluteLoad0Y = 20;
constexpr int kFluteLoad1X = 20;
constexpr int kFluteLoad1Y = 130;
constexpr int kFluteLoad2X = 150;
constexpr int kFluteLoad2Y = 120;

auto ExpectTerminalNodeMetadata(const Router::ClockSteinerTreeType& clock_tree, const Router::ClockTerminal& terminal) -> void
{
  const auto* node = clock_tree.findNode(terminal.name);
  ASSERT_NE(node, nullptr);
  EXPECT_TRUE(node->is_terminal);
  EXPECT_DOUBLE_EQ(node->pin_cap, terminal.pin_cap);
  EXPECT_DOUBLE_EQ(node->insertion_delay, terminal.insertion_delay);
}

auto ExpectSteinerNodeDefaults(const Router::ClockSteinerTreeType& clock_tree) -> void
{
  for (const auto& node : clock_tree.get_nodes()) {
    if (node.is_terminal) {
      continue;
    }
    EXPECT_DOUBLE_EQ(node.pin_cap, 0.0);
    EXPECT_DOUBLE_EQ(node.insertion_delay, 0.0);
  }
}

TEST(RouterClockTreeTest, FluteRootsLargeNetWithBoundedDepth)
{
  constexpr int terminal_count = 100000;
  const Router::ClockTerminal driver{{"root", Point(0, 0)}};
  std::vector<Router::ClockTerminal> loads;
  loads.reserve(terminal_count - 1);
  for (int x = 1; x < terminal_count; ++x) {
    loads.push_back({{"load_" + std::to_string(x), Point(x, 0)}});
  }

  const auto tree = icts::FLUTERouter::buildTree(driver, loads);
  ASSERT_TRUE(tree.validate());
  ASSERT_EQ(tree.node_count(), terminal_count);
  ASSERT_EQ(tree.edge_count(), terminal_count - 1);
  ASSERT_EQ(tree.get_root(), 0U);
  std::vector<std::vector<std::size_t>> children(terminal_count);
  for (const auto& edge : tree.get_edges())
    children[edge.source_node_id].push_back(edge.target_node_id);
  std::vector<std::size_t> depths(terminal_count, 0U);
  std::vector<std::size_t> pending{tree.get_root()};
  std::size_t max_depth = 0U;
  while (!pending.empty()) {
    const auto node = pending.back();
    pending.pop_back();
    max_depth = std::max(max_depth, depths[node]);
    for (const auto child : children[node]) {
      depths[child] = depths[node] + 1U;
      pending.push_back(child);
    }
  }
  EXPECT_LT(max_depth, static_cast<std::size_t>(terminal_count / 4));
}

TEST(RouterClockTreeTest, FlutePreservesAllCoincidentTerminals)
{
  const Router::ClockTerminal driver{{"root", Point(0, 0)}};
  const std::vector<Router::ClockTerminal> loads{
      {{"root_alias", Point(0, 0)}},
      {{"load", Point(10, 0)}},
      {{"load_alias", Point(10, 0)}},
  };
  const auto tree = icts::FLUTERouter::buildTree(driver, loads);
  ASSERT_TRUE(tree.validate());
  ASSERT_EQ(tree.node_count(), 4U);
  ASSERT_EQ(tree.get_root(), 0U);
  const auto& edges = tree.get_edges();
  ASSERT_EQ(edges.size(), 3U);
  EXPECT_EQ(edges[0].source_node_id, 0U);
  EXPECT_EQ(edges[0].target_node_id, 3U);
  EXPECT_EQ(edges[0].distance, 10);
  EXPECT_EQ(edges[1].source_node_id, 0U);
  EXPECT_EQ(edges[1].target_node_id, 1U);
  EXPECT_EQ(edges[1].distance, 0);
  EXPECT_EQ(edges[2].source_node_id, 3U);
  EXPECT_EQ(edges[2].target_node_id, 2U);
  EXPECT_EQ(edges[2].distance, 0);
}

TEST(RouterClockTreeTest, FluteRootsAMediumNetAtAnInteriorTerminal)
{
  constexpr int span = 32;
  const Router::ClockTerminal driver{{"root", Point(span / 2, 0)}};
  std::vector<Router::ClockTerminal> loads;
  for (int x = 0; x <= span; ++x) {
    if (x != span / 2) {
      loads.push_back({{"load_" + std::to_string(x), Point(x, 0)}});
    }
  }
  loads.push_back({{"root_alias", driver.location}});
  const auto tree = icts::FLUTERouter::buildTree(driver, loads);
  ASSERT_TRUE(tree.validate());
  ASSERT_EQ(tree.node_count(), loads.size() + 1U);

  for (const auto& edge : tree.get_edges()) {
    const auto& parent = *tree.get_node(edge.source_node_id);
    const auto& child = *tree.get_node(edge.target_node_id);
    const auto x = child.location.get_x();
    if (x == span / 2) {
      EXPECT_EQ(parent.id, tree.get_root());
      EXPECT_EQ(edge.distance, 0);
    } else {
      EXPECT_EQ(parent.location.get_x(), x + (x < span / 2 ? 1 : -1));
      EXPECT_EQ(edge.distance, 1);
    }
  }
}

TEST(RouterClockTreeTest, ClockSteinerNodeDefaultsAndExplicitMetadata)
{
  Router::ClockSteinerTreeType clock_tree;

  auto terminal_id = clock_tree.addNode("sink0", Point(kTerminalX, kTerminalY), true, kTerminalPinCap, kTerminalInsertionDelay);
  auto steiner_id = clock_tree.addNode("steiner0", Point(kSteinerX, kSteinerY), false);

  const auto* terminal = clock_tree.get_node(terminal_id);
  const auto* steiner = clock_tree.get_node(steiner_id);
  ASSERT_NE(terminal, nullptr);
  ASSERT_NE(steiner, nullptr);

  EXPECT_DOUBLE_EQ(terminal->pin_cap, kTerminalPinCap);
  EXPECT_DOUBLE_EQ(terminal->insertion_delay, kTerminalInsertionDelay);
  EXPECT_DOUBLE_EQ(steiner->pin_cap, 0.0);
  EXPECT_DOUBLE_EQ(steiner->insertion_delay, 0.0);
}

TEST(RouterClockTreeTest, BuildFluteClockTreePreservesTerminalMetadata)
{
  Router::ClockTerminal driver;
  driver.name = "driver";
  driver.location = Point(0, 0);
  driver.pin_cap = kDriverPinCap;
  driver.insertion_delay = kDriverInsertionDelay;

  Router::ClockTerminal load0;
  load0.name = "load0";
  load0.location = Point(kFluteLoad0X, kFluteLoad0Y);
  load0.pin_cap = kLoadPinCap0;
  load0.insertion_delay = kLoadInsertionDelay0;

  Router::ClockTerminal load1;
  load1.name = "load1";
  load1.location = Point(kFluteLoad1X, kFluteLoad1Y);
  load1.pin_cap = kLoadPinCap1;
  load1.insertion_delay = kLoadInsertionDelay1;

  Router::ClockTerminal load2;
  load2.name = "load2";
  load2.location = Point(kFluteLoad2X, kFluteLoad2Y);
  load2.pin_cap = kLoadPinCap2;
  load2.insertion_delay = kLoadInsertionDelay2;

  const std::vector<Router::ClockTerminal> loads = {load0, load1, load2};

  const auto clock_tree = Router::buildFluteTree(driver, loads);
  EXPECT_TRUE(clock_tree.validate());

  ExpectTerminalNodeMetadata(clock_tree, driver);
  for (const auto& load : loads) {
    ExpectTerminalNodeMetadata(clock_tree, load);
  }
  ExpectSteinerNodeDefaults(clock_tree);
}

TEST(RouterClockTreeTest, BuildFluteClockTreeLegalizesOverlappingTerminals)
{
  Router::ClockTerminal driver;
  driver.name = "driver";
  driver.location = Point(0, 0);
  driver.pin_cap = kDriverPinCap;
  driver.insertion_delay = kDriverInsertionDelay;

  Router::ClockTerminal load0;
  load0.name = "load0";
  load0.location = Point(0, 0);
  load0.pin_cap = kLoadPinCap0;
  load0.insertion_delay = kLoadInsertionDelay0;

  Router::ClockTerminal load1;
  load1.name = "load1";
  load1.location = Point(0, 0);
  load1.pin_cap = kLoadPinCap1;
  load1.insertion_delay = kLoadInsertionDelay1;

  Router::ClockTerminal load2;
  load2.name = "load2";
  load2.location = Point(kFluteLoad2X, kFluteLoad2Y);
  load2.pin_cap = kLoadPinCap2;
  load2.insertion_delay = kLoadInsertionDelay2;

  const std::vector<Router::ClockTerminal> loads = {load0, load1, load2};

  const auto clock_tree = Router::buildFluteTree(driver, loads);
  ASSERT_TRUE(clock_tree.validate());

  ExpectTerminalNodeMetadata(clock_tree, driver);
  for (const auto& load : loads) {
    ExpectTerminalNodeMetadata(clock_tree, load);
  }

  const auto* driver_node = clock_tree.findNode(driver.name);
  const auto* load0_node = clock_tree.findNode(load0.name);
  const auto* load1_node = clock_tree.findNode(load1.name);
  const auto* load2_node = clock_tree.findNode(load2.name);
  ASSERT_NE(driver_node, nullptr);
  ASSERT_NE(load0_node, nullptr);
  ASSERT_NE(load1_node, nullptr);
  ASSERT_NE(load2_node, nullptr);

  EXPECT_EQ(driver_node->location, driver.location);
  EXPECT_NE(load0_node->location, driver_node->location);
  EXPECT_NE(load1_node->location, driver_node->location);
  EXPECT_NE(load0_node->location, load1_node->location);
  EXPECT_NE(load2_node->location, driver_node->location);
}

// A region closed to the clock wires for the lifetime of one test.
class InstalledObstructions
{
 public:
  InstalledObstructions(std::vector<icts::ClockWireRect> vertical_blocked, std::vector<icts::ClockWireRect> horizontal_blocked,
                        std::vector<icts::ClockWireRect> via_blocked = {})
  {
    Router::installClockRouteObstructions(std::move(vertical_blocked), std::move(horizontal_blocked), std::move(via_blocked));
  }
  InstalledObstructions(const InstalledObstructions&) = delete;
  auto operator=(const InstalledObstructions&) -> InstalledObstructions& = delete;
  ~InstalledObstructions() { Router::installClockRouteObstructions({}, {}); }
};

constexpr icts::ClockWireRect kMacro{.xmin = 100, .ymin = 100, .xmax = 300, .ymax = 200};

auto slabCoordinates(const std::vector<icts::ClockWireRect>& slabs) -> std::vector<std::array<std::int64_t, 4>>
{
  std::vector<std::array<std::int64_t, 4>> coordinates;
  coordinates.reserve(slabs.size());
  for (const auto& slab : slabs) {
    coordinates.push_back({slab.xmin, slab.ymin, slab.xmax, slab.ymax});
  }
  return coordinates;
}

TEST(RouterClockTreeTest, ObstructionSlabsPreserveEveryWireAndViaQueryOnTheLattice)
{
  const std::array<std::vector<icts::ClockWireRect>, 4> piles{{
      {{-4, -3, 3, 5}, {0, 1, 7, 6}, {1, 2, 2, 4}, {3, -3, 6, 1}, {3, 6, 7, 8}},
      {{-4, -3, 0, 1}, {0, -3, 4, 1}, {-4, 1, 0, 5}, {0, 1, 4, 5}, {-1, 0, 2, 2}},
      {{-4, -3, 3, 6}, {0, -3, 7, 6}, {-4, -2, 7, 3}, {-3, -2, 5, 5}},
      {{-4, -3, -3, 8}, {-2, -3, 1, -2}, {3, -3, 5, -1}, {4, -3, 6, -1}, {6, -1, 7, 0}},
  }};
  for (std::size_t i = 0; i < piles.size(); ++i) {
    SCOPED_TRACE(i);
    const auto& pile = piles[i];
    const icts::ClockRouteObstacles original_wires(pile, pile);
    const icts::ClockRouteObstacles slab_wires(icts::BuildClockWireBlockedSlabs(pile, false), icts::BuildClockWireBlockedSlabs(pile, true));
    const icts::ClockRouteObstacles original_vias({}, {}, pile);
    const icts::ClockRouteObstacles slab_vias({}, {}, icts::BuildClockViaBlockedSlabs(pile));
    for (int fixed = -5; fixed <= 9; ++fixed) {
      for (int start = -5; start <= 9; ++start) {
        SCOPED_TRACE(testing::Message() << "fixed=" << fixed << " start=" << start);
        EXPECT_EQ(slab_vias.contains(Point(fixed, start)), original_vias.contains(Point(fixed, start)));
        for (int end = start + 1; end <= 9; ++end) {
          SCOPED_TRACE(end);
          EXPECT_EQ(slab_wires.direct(Point(fixed, start), Point(fixed, end)), original_wires.direct(Point(fixed, start), Point(fixed, end)));
          EXPECT_EQ(slab_wires.direct(Point(start, fixed), Point(end, fixed)), original_wires.direct(Point(start, fixed), Point(end, fixed)));
        }
      }
    }
  }
}

TEST(RouterClockTreeTest, ObstructionSlabsDependOnTheRegion)
{
  const std::vector<icts::ClockWireRect> whole{{-4, -3, 7, 6}};
  const std::vector<icts::ClockWireRect> fragments{{-4, -3, 3, 6}, {0, -3, 7, 6}, {-4, -2, 7, 3}};
  const std::vector<icts::ClockWireRect> stepped{{-4, -3, 3, 6}, {0, -1, 7, 6}};
  const std::vector<icts::ClockWireRect> stepped_fragments{{0, 1, 7, 6}, {-4, -3, 3, 1}, {0, -1, 7, 4}, {-4, 0, 3, 6}};
  for (const bool across_x : {false, true}) {
    EXPECT_EQ(slabCoordinates(icts::BuildClockWireBlockedSlabs(fragments, across_x)), slabCoordinates(whole));
    const auto slabs = icts::BuildClockWireBlockedSlabs(stepped, across_x);
    EXPECT_EQ(slabCoordinates(icts::BuildClockWireBlockedSlabs(stepped_fragments, across_x)), slabCoordinates(slabs));
    EXPECT_EQ(slabCoordinates(icts::BuildClockWireBlockedSlabs(slabs, across_x)), slabCoordinates(slabs));
  }
  const std::vector<icts::ClockWireRect> adjacent_sites{{-4, -3, 1, 6}, {0, -3, 7, 6}};
  EXPECT_EQ(slabCoordinates(icts::BuildClockViaBlockedSlabs(adjacent_sites)), slabCoordinates(whole));
}

TEST(RouterClockTreeTest, VerticalSlabsPreserveFreeColumnsAndRemoveStackedSeams)
{
  const std::vector<icts::ClockWireRect> side_by_side{{0, 0, 4, 6}, {4, 0, 8, 6}};
  const auto separate = icts::BuildClockWireBlockedSlabs(side_by_side, false);
  EXPECT_EQ(slabCoordinates(separate), slabCoordinates(side_by_side));
  const icts::ClockRouteObstacles side_route(separate, {});
  EXPECT_TRUE(side_route.direct(Point(4, -1), Point(4, 7)));
  EXPECT_FALSE(side_route.contains(Point(4, 3)));

  const std::vector<icts::ClockWireRect> stacked{{0, 0, 4, 3}, {0, 3, 4, 6}};
  const auto joined = icts::BuildClockWireBlockedSlabs(stacked, false);
  EXPECT_EQ(slabCoordinates(joined), slabCoordinates({{0, 0, 4, 6}}));
  EXPECT_TRUE(icts::ClockRouteObstacles(stacked, {}).contains(Point(2, 3)));
  EXPECT_TRUE(icts::ClockRouteObstacles(joined, {}).contains(Point(2, 3)));
}

TEST(RouterClockTreeTest, ViaSlabsKeepUncoveredPointsOnTouchingEdgesOpen)
{
  for (const bool across_x : {false, true}) {
    std::vector<icts::ClockWireRect> pile{{0, 0, 4, 4}, across_x ? icts::ClockWireRect{4, 0, 8, 4} : icts::ClockWireRect{0, 4, 4, 8}};
    const auto seam = across_x ? Point(4, 2) : Point(2, 4);
    EXPECT_FALSE(icts::ClockRouteObstacles({}, {}, icts::BuildClockViaBlockedSlabs(pile)).contains(seam));
    pile.push_back({1, 1, 6, 6});
    EXPECT_TRUE(icts::ClockRouteObstacles({}, {}, icts::BuildClockViaBlockedSlabs(pile)).contains(seam));
  }
}

TEST(RouterClockTreeTest, WireLayerIntersectionMatchesOpenBoxLattice)
{
  using icts::ClockWireRect;
  const std::array<std::vector<ClockWireRect>, 3> vertical_layers{{
      {{-5, -4, 0, 0}, {-5, 0, 0, 4}, {0, -4, 5, 4}, {6, -2, 7, 2}, {2, 3, 6, 5}},
      {{-6, -3, 2, 3}, {-2, -1, 6, 5}, {2, -5, 8, -1}, {5, -2, 8, 3}},
      {{-4, -5, 2, 0}, {-3, 0, 3, 5}, {3, -3, 8, 4}, {-7, 1, -4, 2}},
  }};
  for (const bool across_x : {false, true}) {
    auto layers = vertical_layers;
    if (across_x) {
      for (auto& boxes : layers) {
        for (auto& box : boxes) {
          box = {box.ymin, box.xmin, box.ymax, box.xmax};
        }
      }
    }
    for (const std::size_t count : {2U, 3U}) {
      SCOPED_TRACE(testing::Message() << "across_x=" << across_x << " layers=" << count);
      const auto inputs = std::span(layers).first(count);
      const std::vector<std::span<const ClockWireRect>> views(inputs.begin(), inputs.end());
      const auto slabs = icts::IntersectClockWireBlockedLayers(views, across_x);
      EXPECT_EQ(slabCoordinates(icts::BuildClockWireBlockedSlabs(slabs, across_x)), slabCoordinates(slabs));

      // Each unit segment is blocked only if every layer covers its interior.
      // Doubled coordinates also sample half-DBU tracks inside unit-width boxes.
      for (int fixed = -12; fixed <= 18; ++fixed) {
        for (int run = -6; run <= 8; ++run) {
          const auto covers = [=](const ClockWireRect& box) -> bool {
            const auto lo = across_x ? box.ymin : box.xmin;
            const auto hi = across_x ? box.ymax : box.xmax;
            const auto start = across_x ? box.xmin : box.ymin;
            const auto end = across_x ? box.xmax : box.ymax;
            return 2 * lo < fixed && fixed < 2 * hi && start <= run && run < end;
          };
          const bool expected = std::ranges::all_of(inputs, [&](const auto& boxes) -> bool { return std::ranges::any_of(boxes, covers); });
          EXPECT_EQ(std::ranges::any_of(slabs, covers), expected) << "transverse=" << fixed << "/2 run=" << run;
        }
      }
    }
  }
}

TEST(RouterClockTreeTest, WireLayerIntersectionPreservesExtremeCoordinates)
{
  using icts::ClockWireRect;
  constexpr auto lo = std::numeric_limits<int64_t>::min();
  constexpr auto hi = std::numeric_limits<int64_t>::max();
  const std::array<ClockWireRect, 2> first{{{lo, lo, lo + 1, hi}, {lo + 1, lo, hi, hi}}};
  const std::array<ClockWireRect, 1> second{{{lo, -2, hi, 2}}};
  const std::array<std::span<const ClockWireRect>, 2> layers{first, second};
  EXPECT_EQ(slabCoordinates(icts::IntersectClockWireBlockedLayers(layers, false)), slabCoordinates({{lo, -2, lo + 1, 2}, {lo + 1, -2, hi, 2}}));
  EXPECT_EQ(slabCoordinates(icts::BuildClockViaBlockedSlabs(second)), slabCoordinates({{lo, -2, hi, 2}}));
}

TEST(RouterClockTreeTest, WireLayerIntersectionHandlesLargeStaircases)
{
  using icts::ClockWireRect;
  constexpr int step_count = 2500;
  constexpr int staircase_width = step_count + 100;
  std::vector<ClockWireRect> first;
  std::vector<ClockWireRect> second;
  std::vector<ClockWireRect> expected;
  first.reserve(step_count);
  second.reserve(step_count);
  expected.reserve(step_count);
  for (int i = 0; i < step_count; ++i) {
    first.push_back({i, 0, i + staircase_width, i + 1});
    second.push_back({i + 1, 0, i + staircase_width + 1, i + 1});
    expected.push_back({i + 1, i, step_count - 1 + staircase_width, i + 1});
  }
  const std::array<std::span<const ClockWireRect>, 2> layers{first, second};
  const auto start = std::chrono::steady_clock::now();
  const auto slabs = icts::IntersectClockWireBlockedLayers(layers, false);
  const auto elapsed = std::chrono::steady_clock::now() - start;
  EXPECT_EQ(slabCoordinates(slabs), slabCoordinates(expected));
  EXPECT_LT(elapsed, std::chrono::seconds(1));
}

TEST(RouterClockTreeTest, ClockRouteIsTheDirectConnectionWithoutObstructions)
{
  const std::vector<Point> direct{Point(200, 50), Point(250, 250)};
  EXPECT_EQ(ClockRoutePath(direct.front(), direct.back()), direct);
  EXPECT_EQ(ClockRouteLengthDbu(direct.front(), direct.back()), 250);
}

TEST(RouterClockTreeTest, ClockRouteResultCarriesAnExplicitRoutabilityStatus)
{
  const icts::ClockRouteObstacles enclosed({{-100, -100, 100, 100}}, {{-100, -100, 100, 100}});
  const auto unroutable = enclosed.routeResult(Point(0, 0), Point(1, 1), false, false);
  EXPECT_EQ(unroutable.status, icts::ClockRouteObstacles::RouteStatus::kUnroutable);
  EXPECT_TRUE(unroutable.points.empty());

  const icts::ClockRouteObstacles obstacles({{100, 100, 300, 200}}, {{100, 100, 300, 200}});
  const auto result = obstacles.routeResult(Point(50, 50), Point(350, 250), false, false);
  EXPECT_EQ(result.status, icts::ClockRouteObstacles::RouteStatus::kRouted);
  ASSERT_TRUE(result.routed());
  ASSERT_GE(result.points.size(), 2U);
  EXPECT_EQ(result.points.front(), Point(50, 50));
  EXPECT_EQ(result.points.back(), Point(350, 250));
  for (std::size_t index = 1U; index < result.points.size(); ++index) {
    EXPECT_TRUE(obstacles.direct(result.points[index - 1U], result.points[index]));
  }
}

TEST(RouterClockTreeTest, MacroAccessObstructionsAreSelectedPerMacroTerminal)
{
  const icts::ClockRouteObstructions obstructions{.vertical_blocked = {kMacro},
                                                  .horizontal_blocked = {kMacro},
                                                  .physical_vertical_blocked = {},
                                                  .physical_horizontal_blocked = {},
                                                  .has_placement_halo_pinch = true};
  Router::installClockRouteObstructions(obstructions);
  struct ClearObstructions
  {
    ~ClearObstructions() { Router::clearClockRouteObstructions(); }
  } clear;

  icts::ClockSteinerTree<> topology;
  const auto driver = topology.addNode("driver", Point(0, 0), true, 0.0, 0.0);
  const auto macro = topology.addNode("macro/CLK", Point(200, 150), true, 0.0, 0.0);
  const auto ordinary = topology.addNode("ordinary/CLK", Point(200, 250), true, 0.0, 0.0);
  topology.setRoot(driver);
  ASSERT_NE(topology.addEdge(driver, macro, 350, 350), icts::ClockSteinerTree<>::kInvalidId);
  ASSERT_NE(topology.addEdge(driver, ordinary, 450, 450), icts::ClockSteinerTree<>::kInvalidId);

  const auto routed = icts::RouteClockTree(topology, std::unordered_set<std::string>{"macro/CLK"});
  ASSERT_TRUE(routed.validate());
  const auto* macro_node = routed.findNode("macro/CLK");
  ASSERT_NE(macro_node, nullptr);
  EXPECT_EQ(macro_node->location, Point(200, 150));
  EXPECT_GT(routed.edge_count(), topology.edge_count());
}

TEST(RouterClockTreeTest, FluteUses64BitWirelengthForLargeCoordinates)
{
  std::array<Flute::DTYPE, 2> x = {0, 3000000000LL};
  std::array<Flute::DTYPE, 2> y = {0, 0};
  const auto tree = Flute::flute(2, x.data(), y.data(), FLUTE_ACCURACY);
  ASSERT_EQ(tree.deg, 2);
  EXPECT_EQ(tree.length, 3000000000LL);
  EXPECT_EQ(Flute::wirelength(tree), 3000000000LL);
  Flute::free_tree(tree);
}

TEST(RouterClockTreeTest, FluteKeepsCoincidentLoadsWithoutPassingDuplicatesToTheCore)
{
  const Router::ClockTerminal driver{{"root", Point(0, 0)}};
  std::vector<Router::ClockTerminal> loads;
  loads.reserve(64);
  for (int index = 0; index < 64; ++index) {
    loads.push_back({{"same_" + std::to_string(index), Point(100, 100)}});
  }
  loads.push_back({{"other", Point(200, 100)}});
  const auto tree = Router::buildFluteTree(driver, loads);
  ASSERT_TRUE(tree.validate());
  EXPECT_EQ(tree.node_count(), loads.size() + 1U);
}

TEST(RouterClockTreeTest, RootedFluteBranchesLargeTerminalSets)
{
  std::vector<icts::FluteCoordinate> terminals;
  terminals.reserve(3000U);
  terminals.emplace_back(0, 0);
  for (std::size_t index = 1U; index < 3000U; ++index)
    terminals.emplace_back(static_cast<Flute::DTYPE>((index % 75U) * 100), static_cast<Flute::DTYPE>((index / 75U) * 100));

  std::vector<std::size_t> parents;
  std::vector<std::size_t> depths;
  std::vector<double> edge_lengths;
  const auto ok
      = icts::VisitRootedFluteTree(std::span<const icts::FluteCoordinate>(terminals), false,
                                   [&](icts::FluteCoordinate point, std::size_t, std::size_t parent, icts::FluteCoordinate parent_point) -> std::size_t {
                                     const auto id = parents.size();
                                     parents.push_back(parent);
                                     depths.push_back(parent == icts::kNoFluteNode ? 0U : depths.at(parent) + 1U);
                                     edge_lengths.push_back(std::abs(static_cast<double>(point.first - parent_point.first))
                                                            + std::abs(static_cast<double>(point.second - parent_point.second)));
                                     return id;
                                   });
  ASSERT_TRUE(ok);
  ASSERT_GE(parents.size(), terminals.size());
  const auto total_wirelength = std::accumulate(edge_lengths.begin(), edge_lengths.end(), 0.0);
  const auto max_depth = *std::ranges::max_element(depths);
  EXPECT_GT(total_wirelength, 0.0);
  EXPECT_LT(static_cast<double>(max_depth), static_cast<double>(parents.size()) / 8.0);
}

TEST(RouterClockTreeTest, ClockRouteRunsAroundARegionClosedToBothDirections)
{
  const InstalledObstructions installed({kMacro}, {kMacro});
  const auto route = ClockRoutePath(Point(200, 50), Point(200, 250));
  ASSERT_EQ(route.size(), 4U);
  EXPECT_EQ(route.front(), Point(200, 50));
  EXPECT_EQ(route.back(), Point(200, 250));
  EXPECT_EQ(route[1].get_x(), route[2].get_x());
  EXPECT_TRUE(route[1].get_x() == 100 || route[1].get_x() == 300);
  EXPECT_EQ(ClockRouteLengthDbu(Point(200, 50), Point(200, 250)), 400);
}

TEST(RouterClockTreeTest, ClockRouteBridgesOnlyPinchedChannelsBetweenHardPlacementHalos)
{
  idb::IdbLayout layout;
  idb::IdbCellMaster master;
  idb::IdbDesign design(&layout);
  master.set_type(idb::CellMasterType::kBlock);
  master.set_width(100);
  master.set_height(100);
  auto* obs = master.add_obs();
  for (const bool vertical : {true, false}) {
    auto* layer = dynamic_cast<idb::IdbLayerRouting*>(layout.get_layers()->set_layer(vertical ? "vertical" : "horizontal", "ROUTING"));
    ASSERT_NE(layer, nullptr);
    layer->set_direction(vertical ? idb::IdbLayerDirection::kVertical : idb::IdbLayerDirection::kHorizontal);
    layout.get_layers()->add_routing_layer(layer);
    auto* metal = obs->add_obs_layer()->get_shape();
    metal->set_layer(layer);
    metal->add_rect(0, 0, 100, 100);
  }
  auto* first = design.get_instance_list()->add_instance("first");
  auto* second = design.get_instance_list()->add_instance("second");
  auto* first_halo = first->set_halo();
  auto* second_halo = second->set_halo();
  for (auto* instance : {first, second}) {
    instance->set_cell_master(&master);
    instance->set_orient(idb::IdbOrient::kN_R0, false);
    instance->set_status_placed();
  }
  first->set_coodinate(100, 100);
  icts::Wrapper wrapper;
  wrapper.set_idb_layout(&layout);
  wrapper.set_idb_design(&design);

  struct Scenario
  {
    int gap;
    int margin;
    bool soft;
    bool pinched;
  };
  for (const bool vertical : {true, false}) {
    const auto point = [vertical](int across, int along) -> Point { return vertical ? Point(across, along) : Point(along, across); };
    for (const auto [gap, margin, soft, pinched] : {Scenario{20, 15, false, true}, Scenario{30, 15, false, true}, Scenario{40, 15, false, false},
                                                    Scenario{20, 0, false, false}, Scenario{20, 15, true, false}}) {
      SCOPED_TRACE(testing::Message() << "vertical=" << vertical << " gap=" << gap << " margin=" << margin << " soft=" << soft);
      for (auto* halo : {first_halo, second_halo}) {
        halo->set_extend_lef(margin);
        halo->set_extend_bottom(margin);
        halo->set_extend_right(margin);
        halo->set_extend_top(margin);
        halo->set_soft(soft);
      }
      const auto origin = point(200 + gap, 120);
      second->set_coodinate(origin.get_x(), origin.get_y());
      auto obstructions = wrapper.queryClockRouteObstructions({1U, 2U});
      const icts::ClockRouteObstacles route(std::move(obstructions.vertical_blocked), std::move(obstructions.horizontal_blocked),
                                            std::move(obstructions.via_blocked));
      const auto channel = point(200 + gap / 2, 150);
      const auto start = point(200 + gap / 2, 50);
      const auto end = point(200 + gap / 2, 250);
      EXPECT_EQ(route.contains(channel), pinched);
      EXPECT_NE(route.direct(start, end), pinched);
      EXPECT_FALSE(route.contains(point(95, 150)));
      EXPECT_FALSE(route.contains(point(305 + gap, 150)));
      EXPECT_FALSE(route.contains(point(200 + gap / 2, 110)));
      if (pinched) {
        EXPECT_TRUE(route.contains(point(200, 150)));
        EXPECT_TRUE(route.contains(point(200 + gap, 150)));
        EXPECT_FALSE(route.contains(route.projectOutside(channel)));
        EXPECT_EQ(route.route(start, channel, true, true).back(), channel);
      }
    }
  }
}

TEST(RouterClockTreeTest, NonCoreMetalClosesVerticalLayersAndPinchesAChannelToAHardMacro)
{
  idb::IdbLayout layout;
  idb::IdbCellMaster pad_master;
  idb::IdbCellMaster block_master;
  idb::IdbCellMaster core_master;
  idb::IdbDesign design(&layout);
  pad_master.set_type(idb::CellMasterType::kPad);
  block_master.set_type(idb::CellMasterType::kBlock);
  core_master.set_type(idb::CellMasterType::kCore);
  for (auto* master : {&pad_master, &block_master, &core_master}) {
    master->set_width(100);
    master->set_height(100);
  }
  for (const auto* name : {"vertical_lower", "vertical_upper"}) {
    auto* layer = dynamic_cast<idb::IdbLayerRouting*>(layout.get_layers()->set_layer(name, "ROUTING"));
    ASSERT_NE(layer, nullptr);
    layer->set_direction(idb::IdbLayerDirection::kVertical);
    layout.get_layers()->add_routing_layer(layer);
    for (auto* master : {&pad_master, &block_master, &core_master}) {
      auto* shape = master->add_obs()->add_obs_layer()->get_shape();
      shape->set_layer(layer);
      shape->add_rect(0, 0, 100, 100);
    }
  }
  const auto place = [&](const char* name, idb::IdbCellMaster& master, int x, idb::IdbPlacementStatus status) -> idb::IdbInstance* {
    auto* inst = design.get_instance_list()->add_instance(name);
    inst->set_cell_master(&master);
    inst->set_orient(idb::IdbOrient::kN_R0, false);
    inst->set_status(status);
    inst->set_coodinate(x, 100);
    return inst;
  };
  auto* pad = place("pad", pad_master, 100, idb::IdbPlacementStatus::kFixed);
  auto* block = place("block", block_master, 215, idb::IdbPlacementStatus::kPlaced);
  place("core", core_master, 400, idb::IdbPlacementStatus::kFixed);
  auto* halo = block->set_halo();
  halo->set_extend_lef(15);
  halo->set_soft(false);
  icts::Wrapper wrapper;
  wrapper.set_idb_layout(&layout);
  wrapper.set_idb_design(&design);
  for (const auto gap : {14, 15, 16}) {
    SCOPED_TRACE(gap);
    block->set_coodinate(200 + gap, 100);
    auto obstructions = wrapper.queryClockRouteObstructions({1U, 2U});
    EXPECT_TRUE(obstructions.horizontal_blocked.empty());
    const icts::ClockRouteObstacles route(std::move(obstructions.vertical_blocked), {}, {});
    EXPECT_TRUE(route.contains(Point(150, 150)));
    EXPECT_FALSE(route.contains(Point(450, 150)));
    EXPECT_EQ(route.contains(Point(207, 150)), gap <= 15);
  }
  pad->set_status_coverd();
  auto cover = wrapper.queryClockRouteObstructions({1U, 2U});
  EXPECT_TRUE(icts::ClockRouteObstacles(std::move(cover.vertical_blocked), {}, {}).contains(Point(150, 150)));
  pad->set_status_unplaced();
  const auto without_pad = wrapper.queryClockRouteObstructions({1U, 2U});
  EXPECT_EQ(without_pad.vertical_blocked.size(), 1U);
}

TEST(RouterClockTreeTest, OccupancyPricesThePlacementSignalTreeInsteadOfItsPinBox)
{
  idb::IdbLayout layout;
  layout.get_die()->add_point(0, 0);
  layout.get_die()->add_point(320, 160);
  ASSERT_TRUE(layout.get_die()->set_bounding_box());
  idb::IdbDesign design(&layout);
  auto* net = design.get_net_list()->add_net("signal", idb::IdbConnectType::kSignal);
  ASSERT_NE(net, nullptr);
  const std::array points{Point(0, 1), Point(10, 1), Point(10, 9), Point(0, 9)};
  for (std::size_t i = 0; i < points.size(); ++i) {
    auto* instance = design.get_instance_list()->add_instance("terminal_" + std::to_string(i));
    ASSERT_NE(instance, nullptr);
    instance->set_status_placed();
    instance->set_coodinate(points[i].get_x(), points[i].get_y(), false);
    auto* pin = instance->addPin("pin");
    ASSERT_NE(pin, nullptr);
    net->add_instance_pin(pin);
  }
  icts::Wrapper wrapper;
  wrapper.set_idb_layout(&layout);
  wrapper.set_idb_design(&design);
  icts::ClockWireTechnology technology;
  technology.dbu_per_um = 1;
  technology.layers.resize(2);
  technology.layers[0].horizontal = true;
  technology.layers[0].preferred_pitch_dbu = 2;
  technology.layers[1].preferred_pitch_dbu = 2;
  const auto footprint = wrapper.queryClockWireOccupancy(technology);
  ASSERT_NE(footprint, nullptr);
  icts::WrapperTimingGraph graph;
  graph.status = icts::WrapperTimingGraphStatus::kComplete;
  auto& signal = graph.nets.emplace_back();
  signal.net_name = net->get_net_name();
  signal.driver_pin = "terminal_0/pin";
  signal.load_pins = {"terminal_1/pin", "terminal_2/pin", "terminal_3/pin"};
  signal.total_wirelength_dbu = 28;
  signal.rc_segments = {{0, 1, 10, 1}, {0, 1, 0, 9}, {0, 9, 10, 9}};
  const auto routed = wrapper.queryClockWireOccupancy(technology, &graph);
  ASSERT_NE(routed, nullptr);
  EXPECT_EQ(wrapper.queryClockWireOccupancy(technology), routed);
  const icts::ClockWireRect sample{0, 5, 10, 5};
  EXPECT_DOUBLE_EQ(footprint->querySegmentOccupancy(sample).horizontal, 10.0 / 50.0);
  EXPECT_DOUBLE_EQ(routed->querySegmentOccupancy(sample).horizontal, 20.0 / 50.0);
  EXPECT_DOUBLE_EQ(routed->querySegmentOccupancy(sample).vertical, 8.0 / 50.0);
  signal.rc_segments.pop_back();
  const auto incomplete = wrapper.queryClockWireOccupancy(technology, &graph);
  ASSERT_NE(incomplete, nullptr);
  EXPECT_DOUBLE_EQ(incomplete->querySegmentOccupancy(sample).horizontal, footprint->querySegmentOccupancy(sample).horizontal);

  auto* layer = layout.get_layers()->set_layer("horizontal", "ROUTING");
  ASSERT_NE(layer, nullptr);
  technology.layers[0].id = static_cast<unsigned char>(layer->get_id());
  auto* segment = design.get_special_net_list()->add_net("power")->get_wire_list()->add_wire()->add_segment();
  segment->set_layer(layer);
  segment->set_route_width(4);
  segment->add_flush_point(2, 5, 2);
  segment->add_flush_point(8, 5, 2);
  ASSERT_TRUE(segment->set_bounding_box());
  wrapper.set_idb_design(&design);
  const auto pg = wrapper.queryClockWireOccupancy(technology);
  ASSERT_NE(pg, nullptr);
  // A 10-by-4 stripe, including both flush ends, leaves 30 um of horizontal capacity in the tile.
  EXPECT_DOUBLE_EQ(pg->querySegmentOccupancy(sample).horizontal, 10.0 / 30.0);
}

TEST(RouterClockTreeTest, ClockRouteUsesMetalGapsAndOpenLayersInsideAMacro)
{
  idb::IdbLayout layout;
  idb::IdbCellMaster master;
  idb::IdbDesign design(&layout);
  master.set_type(idb::CellMasterType::kBlock);
  master.set_width(100);
  master.set_height(100);
  auto* strips = dynamic_cast<idb::IdbLayerRouting*>(layout.get_layers()->set_layer("strips", "ROUTING"));
  auto* alternate = dynamic_cast<idb::IdbLayerRouting*>(layout.get_layers()->set_layer("alternate", "ROUTING"));
  for (auto* layer : {strips, alternate}) {
    ASSERT_NE(layer, nullptr);
    layer->set_direction(idb::IdbLayerDirection::kVertical);
    layout.get_layers()->add_routing_layer(layer);
  }
  auto* metal = master.add_obs()->add_obs_layer()->get_shape();
  metal->set_layer(strips);
  metal->add_rect(0, 0, 40, 100);
  metal->add_rect(60, 0, 100, 100);
  auto* alternate_metal = master.add_obs()->add_obs_layer()->get_shape();
  alternate_metal->set_layer(alternate);
  alternate_metal->add_rect(0, 0, 70, 100);
  auto* macro = design.get_instance_list()->add_instance("macro");
  macro->set_cell_master(&master);
  macro->set_orient(idb::IdbOrient::kN_R0, false);
  macro->set_status_placed();
  macro->set_coodinate(100, 100);
  icts::Wrapper wrapper;
  wrapper.set_idb_layout(&layout);
  wrapper.set_idb_design(&design);
  auto obstructions = wrapper.queryClockRouteObstructions({1U, 2U});
  ASSERT_EQ(obstructions.vertical_blocked.size(), 2U);
  EXPECT_TRUE(obstructions.horizontal_blocked.empty());
  const InstalledObstructions installed(std::move(obstructions.vertical_blocked), std::move(obstructions.horizontal_blocked));
  EXPECT_EQ(ClockRouteLengthDbu(Point(150, 50), Point(150, 250)), 200);
  EXPECT_EQ(ClockRouteLengthDbu(Point(180, 50), Point(180, 250)), 200);
  EXPECT_EQ(ClockRouteLengthDbu(Point(125, 50), Point(125, 250)), 230);
  EXPECT_EQ(ClockRouteLengthDbu(Point(165, 50), Point(165, 250)), 210);
}

TEST(RouterClockTreeTest, ConfiguredObstructionMergeKeepsSharedIntersectionFaces)
{
  idb::IdbLayout layout;
  idb::IdbCellMaster master;
  idb::IdbDesign design(&layout);
  master.set_type(idb::CellMasterType::kBlock);
  master.set_width(100);
  master.set_height(100);
  const std::array<const char*, 2> layer_names{"lower", "upper"};
  using MetalBox = std::array<int, 4>;
  const std::array metal{std::array{MetalBox{4, 5, 6, 7}, MetalBox{4, 6, 9, 9}}, std::array{MetalBox{1, 6, 5, 7}, MetalBox{5, 5, 6, 7}}};
  for (std::size_t i = 0; i < layer_names.size(); ++i) {
    auto* layer = dynamic_cast<idb::IdbLayerRouting*>(layout.get_layers()->set_layer(layer_names[i], "ROUTING"));
    ASSERT_NE(layer, nullptr);
    layer->set_direction(idb::IdbLayerDirection::kVertical);
    layout.get_layers()->add_routing_layer(layer);
    auto* shape = master.add_obs()->add_obs_layer()->get_shape();
    shape->set_layer(layer);
    for (const auto& [xmin, ymin, xmax, ymax] : metal[i]) {
      shape->add_rect(xmin, ymin, xmax, ymax);
    }
  }
  auto* macro = design.get_instance_list()->add_instance("macro");
  macro->set_cell_master(&master);
  macro->set_orient(idb::IdbOrient::kN_R0, false);
  macro->set_status_placed();
  macro->set_coodinate(100, 100);
  icts::Wrapper wrapper;
  wrapper.set_idb_layout(&layout);
  wrapper.set_idb_design(&design);
  EXPECT_FALSE(wrapper.queryClockWireTechnology(1, {1U, 2U}));
  const auto obstructions = wrapper.queryClockRouteObstructions({1U, 2U});
  const icts::ClockRouteObstacles route(obstructions.vertical_blocked, {});
  EXPECT_TRUE(route.direct(Point(105, 105), Point(105, 106)));
  EXPECT_FALSE(route.direct(Point(105, 106), Point(105, 107)));
}

TEST(RouterClockTreeTest, MacroObstructionRequiresEveryRoutableLayerOfItsDirection)
{
  idb::IdbLayout layout;
  idb::IdbCellMaster lower_only;
  idb::IdbCellMaster full_stack;
  idb::IdbDesign design(&layout);
  layout.get_units()->set_microns_dbu(100);
  const std::array<std::string, 7> names{"lower", "cross", "upper", "bump", "trackless", "gap", "above_gap"};
  std::array<idb::IdbLayerRouting*, names.size()> layers{};
  for (std::size_t i = 0; i < layers.size(); ++i) {
    auto* layer = dynamic_cast<idb::IdbLayerRouting*>(layout.get_layers()->set_layer(names[i], "ROUTING"));
    ASSERT_NE(layer, nullptr);
    layer->set_direction(i == 1 ? idb::IdbLayerDirection::kHorizontal : idb::IdbLayerDirection::kVertical);
    const int width = i == 2U ? 16 : 4;
    const int pitch = i == 2U ? 40 : 10;
    layer->set_width(width);
    layer->set_resistance(1.0);
    layer->set_capacitance(0.01);
    layer->set_edge_capacitance(0.01);
    layer->set_offset({idb::IdbLayerOrientType::kBothXY, 0, 0});
    if (i != 4U)
      layer->set_pitch({idb::IdbLayerOrientType::kBothXY, pitch, pitch});
    layout.get_layers()->add_routing_layer(layer);
    layers[i] = layer;
  }
  for (std::size_t i = 1; i < layers.size(); ++i) {
    if (i == 5U)
      continue;
    auto* master = layout.get_via_list()->add_via(names[i])->get_instance();
    master->set_default(true);
    master->set_resistance(1.0);
    master->get_bottom_layer_shape()->set_layer(layers[i - 1]);
    master->get_top_layer_shape()->set_layer(layers[i]);
    master->get_bottom_layer_shape()->add_rect(-2, -2, 2, 2);
    if (i == 3U) {
      master->get_top_layer_shape()->add_rect(-6, -2, -2, 2);
      master->get_top_layer_shape()->add_rect(2, -2, 6, 2);
    } else {
      const int half_width = i == 2U ? 8 : 2;
      master->get_top_layer_shape()->add_rect(-half_width, -2, half_width, 2);
    }
  }
  for (auto* master : {&lower_only, &full_stack}) {
    master->set_type(idb::CellMasterType::kBlock);
    master->set_width(100);
    master->set_height(100);
    auto* lower = master->add_obs()->add_obs_layer()->get_shape();
    lower->set_layer(layers[0]);
    lower->add_rect(0, 0, 100, 100);
    if (master == &full_stack) {
      auto* upper = master->add_obs()->add_obs_layer()->get_shape();
      upper->set_layer(layers[2]);
      upper->add_rect(10, 0, 90, 100);
    }
    auto* macro = design.get_instance_list()->add_instance(master == &lower_only ? "open_above" : "closed");
    macro->set_cell_master(master);
    macro->set_orient(idb::IdbOrient::kN_R0, false);
    macro->set_status_placed();
    macro->set_coodinate(master == &lower_only ? 100 : 300, 100);
  }
  icts::Wrapper wrapper;
  wrapper.set_idb_layout(&layout);
  wrapper.set_idb_design(&design);
  const auto technology = wrapper.queryClockWireTechnology(2, {1U});
  if (!technology.has_value()) {
    FAIL() << "Clock routing technology unavailable";
  }
  const auto& routable_layers = technology.value().layers;
  EXPECT_TRUE(routable_layers[2].macro_bypass_eligible);
  EXPECT_FALSE(routable_layers[3].macro_bypass_eligible);
  EXPECT_FALSE(routable_layers[4].macro_bypass_eligible);
  EXPECT_FALSE(routable_layers[5].macro_bypass_eligible);
  EXPECT_FALSE(routable_layers[6].macro_bypass_eligible);
  const auto explicit_bump = wrapper.queryClockWireTechnology(2, {1U, 4U});
  if (!explicit_bump.has_value()) {
    FAIL() << "Explicit upper routing technology unavailable";
  }
  EXPECT_TRUE(explicit_bump.value().layers[3].macro_bypass_eligible);
  EXPECT_TRUE(wrapper.queryClockRouteObstructions({2U, 1U, 4U}).vertical_blocked.empty());
  auto obstructions = wrapper.queryClockRouteObstructions({2U, 1U});
  ASSERT_EQ(obstructions.vertical_blocked.size(), 1U);
  const auto& obstruction = obstructions.vertical_blocked.front();
  EXPECT_EQ(obstruction.xmin, 280);
  EXPECT_EQ(obstruction.xmax, 400);
  EXPECT_EQ(obstruction.ymin, 90);
  EXPECT_EQ(obstruction.ymax, 210);
  EXPECT_TRUE(obstructions.horizontal_blocked.empty());
  const InstalledObstructions installed(std::move(obstructions.vertical_blocked), std::move(obstructions.horizontal_blocked));
  EXPECT_EQ(ClockRouteLengthDbu(Point(150, 50), Point(150, 250)), 200);
  EXPECT_GT(ClockRouteLengthDbu(Point(350, 50), Point(350, 250)), 200);

  for (int i = 0; i < 2; ++i) {
    auto* net = design.get_net_list()->add_net("signal_" + std::to_string(i), idb::IdbConnectType::kSignal);
    for (const int coordinate : {100, 200}) {
      auto* inst = design.get_instance_list()->add_instance("port_" + std::to_string(i) + "_" + std::to_string(coordinate));
      inst->set_status_placed();
      inst->set_coodinate(coordinate, coordinate, false);
      net->add_instance_pin(inst->addPin("pin"));
    }
  }
  wrapper.set_idb_design(&design);
  const auto before_stripe = wrapper.queryClockRouteObstructions({2U, 1U});
  EXPECT_TRUE(icts::ClockRouteObstacles(before_stripe.vertical_blocked, {}).direct(Point(150, 50), Point(150, 250)));
  auto* stripe = design.get_special_net_list()->add_net("power")->get_wire_list()->add_wire()->add_segment();
  stripe->set_layer(layers[2]);
  stripe->set_is_rect(true);
  stripe->set_delta_rect(94, 50, 112, 250);
  wrapper.set_idb_design(&design);
  const auto after_stripe = wrapper.queryClockRouteObstructions({2U, 1U});
  // The bare stripe leaves 2.2 um of capacity. With half-wire clearance it leaves 2 um, equal to demand.
  EXPECT_FALSE(icts::ClockRouteObstacles(after_stripe.vertical_blocked, {}).direct(Point(150, 50), Point(150, 250)));
}

TEST(RouterClockTreeTest, ConfiguredLayersOnlyClosesAnUnsaturatedMacroBypass)
{
  idb::IdbLayout layout;
  idb::IdbCellMaster master;
  idb::IdbDesign design(&layout);
  layout.get_units()->set_microns_dbu(100);
  const std::array names{"lower", "upper"};
  std::array<idb::IdbLayerRouting*, names.size()> layers{};
  for (std::size_t i = 0; i < layers.size(); ++i) {
    auto* layer = dynamic_cast<idb::IdbLayerRouting*>(layout.get_layers()->set_layer(names[i], "ROUTING"));
    ASSERT_NE(layer, nullptr);
    layer->set_direction(idb::IdbLayerDirection::kVertical);
    layer->set_width(i == 0U ? 4 : 16);
    layer->set_resistance(1.0);
    layer->set_capacitance(0.01);
    layer->set_edge_capacitance(0.01);
    const int pitch = i == 0U ? 10 : 40;
    layer->set_offset({idb::IdbLayerOrientType::kBothXY, 0, 0});
    layer->set_pitch({idb::IdbLayerOrientType::kBothXY, pitch, pitch});
    layout.get_layers()->add_routing_layer(layer);
    layers[i] = layer;
  }
  auto* via = layout.get_via_list()->add_via("bypass_via")->get_instance();
  via->set_default(true);
  via->set_resistance(1.0);
  via->get_bottom_layer_shape()->set_layer(layers[0]);
  via->get_bottom_layer_shape()->add_rect(-2, -2, 2, 2);
  via->get_top_layer_shape()->set_layer(layers[1]);
  via->get_top_layer_shape()->add_rect(-8, -2, 8, 2);
  master.set_type(idb::CellMasterType::kBlock);
  master.set_width(100);
  master.set_height(100);
  auto* obstruction = master.add_obs()->add_obs_layer()->get_shape();
  obstruction->set_layer(layers[0]);
  obstruction->add_rect(0, 0, 100, 100);
  for (const int x : {100, 300}) {
    auto* macro = design.get_instance_list()->add_instance("block_" + std::to_string(x));
    macro->set_cell_master(&master);
    macro->set_orient(idb::IdbOrient::kN_R0, false);
    macro->set_status_placed();
    macro->set_coodinate(x, 100);
  }
  for (int i = 0; i < 2; ++i) {
    auto* net = design.get_net_list()->add_net("signal_" + std::to_string(i), idb::IdbConnectType::kSignal);
    for (const int y : {100, 200}) {
      auto* inst = design.get_instance_list()->add_instance("pin_" + std::to_string(i) + "_" + std::to_string(y));
      inst->set_status_placed();
      inst->set_coodinate(300 + y - 100, y, false);
      net->add_instance_pin(inst->addPin("pin"));
    }
  }
  auto* stripe = design.get_special_net_list()->add_net("power")->get_wire_list()->add_wire()->add_segment();
  stripe->set_layer(layers[1]);
  stripe->set_is_rect(true);
  stripe->set_delta_rect(294, 50, 312, 250);
  icts::Wrapper wrapper;
  wrapper.set_idb_layout(&layout);
  wrapper.set_idb_design(&design);
  using Policy = icts::ClockMacroBypassPolicy;
  const auto configured = wrapper.queryClockRouteObstructions({1U}, std::nullopt, Policy::kConfiguredLayersOnly);
  const auto capacity = wrapper.queryClockRouteObstructions({1U}, std::nullopt, Policy::kCapacityAwareUpperBypass);
  const icts::ClockRouteObstacles synthesis(configured.vertical_blocked, {});
  const icts::ClockRouteObstacles extraction(capacity.vertical_blocked, {});
  EXPECT_FALSE(synthesis.direct(Point(150, 50), Point(150, 250)));
  EXPECT_TRUE(extraction.direct(Point(150, 50), Point(150, 250)));
  EXPECT_FALSE(synthesis.direct(Point(350, 50), Point(350, 250)));
  EXPECT_FALSE(extraction.direct(Point(350, 50), Point(350, 250)));

  auto* first = design.get_instance_list()->find_instance("block_100");
  ASSERT_NE(first, nullptr);
  auto* wide_stripe = design.get_special_net_list()->add_net("supply")->get_wire_list()->add_wire()->add_segment();
  wide_stripe->set_layer(layers[1]);
  wide_stripe->set_is_rect(true);
  wide_stripe->set_delta_rect(100, 50, 400, 250);
  for (const auto& [location, channel, clear] : {std::tuple{193, 296, false}, std::tuple{170, 280, true}}) {
    first->set_coodinate(location, 100);
    wrapper.set_idb_design(&design);
    const auto keepouts = wrapper.queryClockRouteObstructions({1U}, std::nullopt, Policy::kCapacityAwareUpperBypass);
    const icts::ClockRouteObstacles route(keepouts.vertical_blocked, {});
    EXPECT_EQ(route.direct(Point(channel, 50), Point(channel, 250)), clear);
  }
}

TEST(RouterClockTreeTest, CachedDetourBelongsToTheInstalledObstructions)
{
  const Point from(200, 50);
  const Point to(200, 250);
  const InstalledObstructions installed({kMacro}, {kMacro});
  const auto forward = ClockRoutePath(from, to);
  const auto reverse = ClockRoutePath(to, from);
  ASSERT_EQ(forward.size(), 4U);
  ASSERT_EQ(reverse.size(), 4U);
  EXPECT_EQ(ClockRoutePath(from, to), forward);
  EXPECT_EQ(ClockRoutePath(to, from), reverse);

  constexpr icts::ClockWireRect narrow{.xmin = 190, .ymin = 100, .xmax = 220, .ymax = 200};
  Router::installClockRouteObstructions({narrow}, {narrow});
  const std::vector<Point> expected{from, Point(190, 50), Point(190, 250), to};
  EXPECT_EQ(ClockRoutePath(from, to), expected);
  EXPECT_EQ(ClockRouteLengthDbu(from, to), 220);
}

TEST(RouterClockTreeTest, ClockRouteCrossesARegionOnTheDirectionLeftOpen)
{
  const InstalledObstructions installed({kMacro}, {});
  const std::vector<Point> across{Point(50, 150), Point(350, 150)};
  EXPECT_EQ(ClockRoutePath(across.front(), across.back()), across);
  EXPECT_EQ(ClockRouteLengthDbu(Point(200, 50), Point(200, 250)), 400);
}

TEST(RouterClockTreeTest, ClockRouteSwitchesColumnsBetweenVerticalObstructions)
{
  const InstalledObstructions installed({{145, 100, 300, 150}, {0, 200, 155, 250}}, {});
  EXPECT_EQ(ClockRouteLengthDbu(Point(100, 0), Point(200, 300)), 400);
}

TEST(RouterClockTreeTest, BoundedDetourIgnoresColumnsFromRegionsOutsideItsWindow)
{
  const Point from(0, 0);
  const Point to(20, 20);
  const std::vector<icts::ClockWireRect> horizontal{{6, -4, 21, 7}, {13, 9, 21, 19}, {12, 2, 21, 17}};
  const icts::ClockWireRect wall{-4, 10, 12, 22};
  const icts::ClockRouteObstacles walls({wall}, horizontal);
  // The single crossing at x = -4 bounds the search window at y = 24.
  // The fragments add x coordinates inside that window, but lie above it.
  const icts::ClockRouteObstacles with_fragments({wall, {0, 26, 2, 30}, {2, 26, 4, 30}}, horizontal);
  const std::vector<Point> expected{from, Point(0, 7), Point(12, 7), Point(12, 20), to};
  EXPECT_EQ(walls.route(from, to, false, false), expected);
  EXPECT_EQ(with_fragments.route(from, to, false, false), expected);
}

TEST(RouterClockTreeTest, ClockRouteKeepsTheBendOrderThatIsOpen)
{
  const InstalledObstructions installed({kMacro}, {kMacro});
  const std::vector<Point> bend{Point(50, 150), Point(50, 250), Point(200, 250)};
  EXPECT_EQ(ClockRoutePath(bend.front(), bend.back()), bend);
  EXPECT_EQ(ClockRouteLengthDbu(bend.front(), bend.back()), 250);
}

TEST(RouterClockTreeTest, ClockRouteEntersAViaCoveredPinThroughItsDoor)
{
  const InstalledObstructions installed({kMacro}, {}, {kMacro});
  const Point from(350, 110);
  const Point pin(200, 110);
  const Point door(200, 100);
  const std::vector<Point> expected{from, Point(350, 100), door, pin};
  EXPECT_EQ(ClockRoutePath(from, pin), expected);
  EXPECT_EQ(ClockRouteLengthDbu(from, pin), 170);
  const std::vector<Point> collinear{Point(200, 80), door, pin};
  EXPECT_EQ(ClockRoutePath(collinear.front(), pin), collinear);
}

TEST(RouterClockTreeTest, ClockRouteUsesTheOpenRowForAViaClearPin)
{
  const InstalledObstructions installed({kMacro}, {});
  const std::vector<Point> expected{Point(350, 110), Point(200, 110)};
  EXPECT_EQ(ClockRoutePath(expected.front(), expected.back()), expected);
  EXPECT_EQ(ClockRouteLengthDbu(expected.front(), expected.back()), 150);
}

TEST(RouterClockTreeTest, ClockRouteLeavesAViaCoveredPinThroughItsDoor)
{
  const InstalledObstructions installed({kMacro}, {}, {kMacro});
  const std::vector<Point> expected{Point(200, 110), Point(200, 100), Point(350, 100), Point(350, 110)};
  EXPECT_EQ(ClockRoutePath(expected.front(), expected.back()), expected);
  EXPECT_EQ(ClockRouteLengthDbu(expected.front(), expected.back()), 170);
}

TEST(RouterClockTreeTest, ClockTreeKeepsTheSteinerEdgeOutsideTheViaKeepout)
{
  const InstalledObstructions installed({kMacro}, {}, {kMacro});
  icts::ClockSteinerTree<> topology;
  const auto driver = topology.addNode("driver", Point(350, 80), true, 0.0, 0.0);
  const auto steiner = topology.addNode("steiner", Point(350, 110), false, 0.0, 0.0);
  const auto pin = topology.addNode("pin", Point(200, 110), true, 0.0, 0.0);
  topology.setRoot(driver);
  topology.addEdge(driver, steiner, 30, 30);
  topology.addEdge(steiner, pin, 150, 150);

  const auto routed = icts::RouteClockTree(topology);
  ASSERT_TRUE(routed.validate());
  using Segment = std::pair<Point, Point>;
  std::vector<Segment> edges;
  edges.reserve(routed.edge_count());
  for (const auto& edge : routed.get_edges()) {
    edges.emplace_back(routed.get_node(edge.source_node_id)->location, routed.get_node(edge.target_node_id)->location);
  }
  const std::vector<Segment> expected{
      {Point(350, 80), Point(350, 110)}, {Point(350, 110), Point(350, 100)}, {Point(350, 100), Point(200, 100)}, {Point(200, 100), Point(200, 110)}};
  EXPECT_EQ(edges, expected);
}

TEST(RouterClockTreeTest, ClockRouteReachesAPinInsideARegionFromItsNearestEdge)
{
  const InstalledObstructions installed({kMacro}, {kMacro});
  const std::vector<Point> below{Point(200, 50), Point(200, 101)};
  EXPECT_EQ(ClockRoutePath(below.front(), below.back()), below);
  // From the far side the pin is still entered through its own edge, not through the region.
  EXPECT_EQ(ClockRouteLengthDbu(Point(200, 250), Point(200, 101)), 351);
}

TEST(RouterClockTreeTest, PlacementHaloPinchRetainsPhysicalChannelsWhileRouteHaloClosesBoth)
{
  idb::IdbLayout layout;
  idb::IdbCellMaster master;
  idb::IdbDesign design(&layout);
  master.set_type(idb::CellMasterType::kBlock);
  master.set_width(100);
  master.set_height(100);
  auto* vertical = dynamic_cast<idb::IdbLayerRouting*>(layout.get_layers()->set_layer("vertical", "ROUTING"));
  ASSERT_NE(vertical, nullptr);
  vertical->set_direction(idb::IdbLayerDirection::kVertical);
  layout.get_layers()->add_routing_layer(vertical);
  auto* metal = master.add_obs()->add_obs_layer()->get_shape();
  metal->set_layer(vertical);
  metal->add_rect(0, 0, 100, 100);

  auto* first = design.get_instance_list()->add_instance("first");
  auto* second = design.get_instance_list()->add_instance("second");
  for (auto* inst : {first, second}) {
    inst->set_cell_master(&master);
    inst->set_orient(idb::IdbOrient::kN_R0, false);
    inst->set_status_placed();
  }
  first->set_coodinate(100, 100);
  second->set_coodinate(230, 100);
  for (auto* inst : {first, second}) {
    auto* halo = inst->set_halo();
    halo->set_extend_lef(15);
    halo->set_extend_right(15);
    halo->set_soft(false);
  }
  icts::Wrapper wrapper;
  wrapper.set_idb_layout(&layout);
  wrapper.set_idb_design(&design);

  const auto placement_only = wrapper.queryClockRouteObstructions({1U});
  EXPECT_TRUE(placement_only.has_placement_halo_pinch);
  const icts::ClockRouteObstacles pinched(placement_only.vertical_blocked, placement_only.horizontal_blocked, placement_only.via_blocked);
  const icts::ClockRouteObstacles physical(placement_only.physical_vertical_blocked, placement_only.physical_horizontal_blocked, placement_only.via_blocked);
  EXPECT_FALSE(pinched.direct(Point(215, 50), Point(215, 250)));
  EXPECT_TRUE(physical.direct(Point(215, 50), Point(215, 250)));
  EXPECT_FALSE(physical.direct(Point(150, 50), Point(150, 250)));
  EXPECT_FALSE(physical.direct(Point(280, 50), Point(280, 250)));

  // An explicit ROUTEHALO covering the same gap closes the physical channel too.
  for (auto* inst : {first, second}) {
    auto* route_halo = inst->set_route_halo();
    route_halo->set_route_distance(15);
    route_halo->set_layer_bottom(vertical);
    route_halo->set_layer_top(vertical);
  }
  const auto with_route_halo = wrapper.queryClockRouteObstructions({1U});
  EXPECT_FALSE(with_route_halo.has_placement_halo_pinch);
  const icts::ClockRouteObstacles route_blocked(with_route_halo.vertical_blocked, with_route_halo.horizontal_blocked, with_route_halo.via_blocked);
  EXPECT_FALSE(route_blocked.direct(Point(215, 50), Point(215, 250)));
}

TEST(RouterClockTreeTest, PinchedChannelSweepUsesIndexedMacroCandidates)
{
  idb::IdbLayout layout;
  idb::IdbCellMaster master;
  idb::IdbDesign design(&layout);
  master.set_type(idb::CellMasterType::kBlock);
  master.set_width(100);
  master.set_height(100);
  auto* vertical = dynamic_cast<idb::IdbLayerRouting*>(layout.get_layers()->set_layer("vertical", "ROUTING"));
  ASSERT_NE(vertical, nullptr);
  vertical->set_direction(idb::IdbLayerDirection::kVertical);
  layout.get_layers()->add_routing_layer(vertical);
  auto* metal = master.add_obs()->add_obs_layer()->get_shape();
  metal->set_layer(vertical);
  metal->add_rect(0, 0, 100, 100);
  for (const auto [name, x] : {std::pair{"left", 100}, std::pair{"middle", 220}, std::pair{"right", 340}}) {
    auto* inst = design.get_instance_list()->add_instance(name);
    inst->set_cell_master(&master);
    inst->set_orient(idb::IdbOrient::kN_R0, false);
    inst->set_status_placed();
    inst->set_coodinate(x, 100);
    auto* halo = inst->set_halo();
    halo->set_extend_lef(15);
    halo->set_extend_right(15);
    halo->set_soft(false);
  }
  icts::Wrapper wrapper;
  wrapper.set_idb_layout(&layout);
  wrapper.set_idb_design(&design);
  const auto obstructions = wrapper.queryClockRouteObstructions({1U});
  const icts::ClockRouteObstacles route(obstructions.vertical_blocked, obstructions.horizontal_blocked, obstructions.via_blocked);
  EXPECT_FALSE(route.direct(Point(210, 50), Point(210, 250)));
  EXPECT_TRUE(route.direct(Point(500, 50), Point(500, 250)));
}

TEST(RouterClockTreeTest, EscapeCornersExposeBothSidesOfBlockingObstacle)
{
  const icts::ClockRouteObstacles vertical_wall({{100, 100, 300, 200}}, {}, {});
  const auto vertical_corners = vertical_wall.escapeCorners(Point(200, 50), Point(200, 250));
  EXPECT_NE(std::ranges::find(vertical_corners, Point(100, 50)), vertical_corners.end());
  EXPECT_NE(std::ranges::find(vertical_corners, Point(300, 50)), vertical_corners.end());
  EXPECT_NE(std::ranges::find(vertical_corners, Point(100, 250)), vertical_corners.end());
  EXPECT_NE(std::ranges::find(vertical_corners, Point(300, 250)), vertical_corners.end());

  const icts::ClockRouteObstacles horizontal_wall({}, {{100, 100, 200, 300}}, {});
  const auto horizontal_corners = horizontal_wall.escapeCorners(Point(50, 200), Point(250, 200));
  EXPECT_NE(std::ranges::find(horizontal_corners, Point(50, 100)), horizontal_corners.end());
  EXPECT_NE(std::ranges::find(horizontal_corners, Point(50, 300)), horizontal_corners.end());
  EXPECT_NE(std::ranges::find(horizontal_corners, Point(250, 100)), horizontal_corners.end());
  EXPECT_NE(std::ranges::find(horizontal_corners, Point(250, 300)), horizontal_corners.end());
}

}  // namespace
}  // namespace icts_test

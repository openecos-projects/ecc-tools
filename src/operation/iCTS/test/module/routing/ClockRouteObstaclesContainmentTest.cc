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
// SPDX-License-Identifier: MulanPSL-2.0
#include <algorithm>
#include <cstdint>
#include <span>
#include <vector>

#include "geometry/Point.hh"
#include "gtest/gtest.h"
#include "routing/route_geometry/ClockRouteObstacles.hh"

namespace icts_test {
namespace {

using Point = icts::Point<int>;

auto containsStrictRectangleReference(std::span<const icts::ClockWireRect> rectangles, int x, int y) -> bool
{
  for (const auto& rectangle : rectangles) {
    const bool inside_x = rectangle.xmin == rectangle.xmax ? x == rectangle.xmin : rectangle.xmin < x && x < rectangle.xmax;
    const bool inside_y = rectangle.ymin == rectangle.ymax ? y == rectangle.ymin : rectangle.ymin < y && y < rectangle.ymax;
    if (inside_x && inside_y) {
      return true;
    }
  }
  return false;
}

auto makeRandomClockWireRectangles() -> std::vector<icts::ClockWireRect>
{
  std::vector<icts::ClockWireRect> rectangles;
  std::uint32_t state = 0x13579BDFU;
  const auto next = [&]() -> int {
    state = state * 1664525U + 1013904223U;
    return static_cast<int>((state >> 24U) % 13U) - 6;
  };
  for (int index = 0; index < 96; ++index) {
    const int x_first = next();
    const int x_second = next();
    const int y_first = next();
    const int y_second = next();
    rectangles.push_back({std::min(x_first, x_second), std::min(y_first, y_second), std::max(x_first, x_second), std::max(y_first, y_second)});
  }
  return rectangles;
}

TEST(ClockRouteObstaclesContainmentTest, PreservesStrictAndDegenerateRectangleSemantics)
{
  const icts::ClockRouteObstacles obstacles({}, {}, {{0, 0, 4, 4}, {8, 1, 8, 5}, {12, 7, 12, 7}});
  EXPECT_TRUE(obstacles.contains(Point(2, 2)));
  EXPECT_FALSE(obstacles.contains(Point(0, 2)));
  EXPECT_FALSE(obstacles.contains(Point(4, 2)));
  EXPECT_FALSE(obstacles.contains(Point(2, 0)));
  EXPECT_TRUE(obstacles.contains(Point(8, 3)));
  EXPECT_FALSE(obstacles.contains(Point(8, 0)));
  EXPECT_TRUE(obstacles.contains(Point(12, 7)));
  EXPECT_FALSE(icts::ClockRouteObstacles({}, {}, {}).contains(Point(2, 2)));
}

TEST(ClockRouteObstaclesContainmentTest, MatchesLinearRectangleReference)
{
  const auto rectangles = makeRandomClockWireRectangles();
  const icts::ClockRouteObstacles obstacles({}, {}, rectangles);
  for (int x = -8; x <= 8; ++x) {
    for (int y = -8; y <= 8; ++y) {
      EXPECT_EQ(obstacles.contains(Point(x, y)), containsStrictRectangleReference(rectangles, x, y)) << "point=" << x << "," << y;
    }
  }
}

}  // namespace
}  // namespace icts_test

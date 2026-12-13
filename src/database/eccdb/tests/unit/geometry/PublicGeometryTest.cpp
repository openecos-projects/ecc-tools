// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences; Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <limits>
#include <sstream>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <vector>

#include <boost/geometry/algorithms/area.hpp>
#include <boost/geometry/algorithms/covered_by.hpp>
#include <boost/geometry/algorithms/envelope.hpp>
#include <boost/geometry/algorithms/intersects.hpp>
#include <boost/geometry/algorithms/is_valid.hpp>

#include "common/GeometryBoost.h"
#include "common/GeometryTypes.h"
#include "adapters/common/PolygonRectDecomposer.h"
#include "common/PlanarGeometry.h"
#include "io/binary/BinaryArchive.h"

namespace eccdb {
namespace {

static_assert(std::is_same_v<boost::geometry::tag<Point>::type, boost::geometry::point_tag>);
static_assert(std::is_same_v<boost::geometry::tag<Rect>::type, boost::geometry::box_tag>);
static_assert(std::is_same_v<boost::geometry::tag<Polygon>::type, boost::geometry::ring_tag>);
static_assert(std::is_same_v<boost::geometry::coordinate_type<Point>::type, int32_t>);
static_assert(boost::geometry::dimension<Point>::value == 2);
static_assert(boost::geometry::closure<Polygon>::value == boost::geometry::open);

TEST(PublicGeometryTest, BoostBoxBoundaryOperationsMatchEccdbRules)
{
  namespace bg = boost::geometry;
  const auto rectangle = Rect{8, 9, -2, -3}.normalized();
  EXPECT_EQ(rectangle, (Rect{-2, -3, 8, 9}));
  EXPECT_EQ((bg::get<bg::min_corner, 0>(rectangle)), -2);
  EXPECT_EQ((bg::get<bg::max_corner, 1>(rectangle)), 9);
  for (const Point point : std::array<Point, 4>{{{-2, 4}, {8, 9}, {2, 3}, {9, 4}}}) {
    EXPECT_EQ(bg::covered_by(point, rectangle), rectangle.contains(point));
  }
  for (const Rect other : std::array<Rect, 3>{{{8, 0, 12, 2}, {9, 0, 12, 2}, {0, 0, 3, 3}}}) {
    EXPECT_EQ(bg::intersects(rectangle, other), rectangle.intersects(other));
  }
  EXPECT_TRUE(rectangle.intersects({8, 0, 12, 2}));
  EXPECT_FALSE(rectangle.intersects({8, 0, 12, 2}, false));
  EXPECT_FALSE(rectangle.contains(Point{-2, 4}, false));
  EXPECT_EQ(bg::area(rectangle), 120);
}

TEST(PublicGeometryTest, PolygonViewsMatchEitherWindingWithoutChangingSource)
{
  namespace bg = boost::geometry;
  const Polygon original{{{0, 0}, {12, 0}, {12, 8}, {0, 8}}};
  for (const bool clockwise : {false, true}) {
    for (const bool explicit_closing_point : {false, true}) {
      auto polygon = original;
      if (clockwise) std::reverse(polygon.points.begin(), polygon.points.end());
      if (explicit_closing_point) polygon.points.push_back(polygon.points.front());
      const auto source = polygon.points;
      EXPECT_NO_THROW(polygon.validate());
      withPolygonRing(polygon, [&](const auto& ring) {
        EXPECT_EQ(ring.size(), 4u);
        EXPECT_EQ(bg::area(ring), 96);
        EXPECT_TRUE(bg::is_valid(ring));
        Rect envelope;
        bg::envelope(ring, envelope);
        EXPECT_EQ(envelope, (Rect{0, 0, 12, 8}));
        EXPECT_TRUE(bg::intersects(ring, Rect{11, 2, 15, 4}));
        EXPECT_FALSE(bg::intersects(ring, Rect{13, 2, 15, 4}));
      });
      EXPECT_EQ(polygon.bounds(), (Rect{0, 0, 12, 8}));
      EXPECT_EQ(polygon.points, source);
      EXPECT_THROW(polygon.validate(clockwise ? PolygonWinding::kCounterclockwise : PolygonWinding::kClockwise),
                   PolygonValidationError);
    }
  }
}

TEST(PublicGeometryTest, PolygonValidationRejectsTouchingOverlappingAndMissingEdges)
{
  const std::vector<std::vector<Point>> invalid{
      {},
      {{0, 0}, {10, 0}},
      {{0, 0}, {10, 0}, {10, 0}, {0, 10}},
      {{0, 0}, {4, 4}, {8, 8}},
      {{0, 0}, {10, 0}, {5, 0}, {5, 10}, {0, 10}},
      {{0, 0}, {8, 8}, {0, 8}, {8, 0}, {10, -2}},
      {{0, 0}, {10, 0}, {10, 10}, {5, 0}, {0, 10}},
      {{0, 0}, {10, 0}, {10, 10}, {0, 10}, {0, 0}, {0, 0}}};
  for (const auto& points : invalid) {
    EXPECT_THROW(validatePolygon(points), PolygonValidationError);
  }
  const Polygon collinear_continuation{{{0, 0}, {5, 0}, {10, 0}, {10, 10}, {0, 10}}};
  EXPECT_NO_THROW(collinear_continuation.validate());
}

TEST(PublicGeometryTest, PolygonIntegerValidationHandlesFullDbuRange)
{
  constexpr auto minimum = std::numeric_limits<int32_t>::min();
  constexpr auto maximum = std::numeric_limits<int32_t>::max();
  const Polygon polygon{{{minimum, minimum}, {maximum, minimum}, {maximum, maximum}, {minimum, maximum}}};
  EXPECT_NO_THROW(polygon.validate(PolygonWinding::kCounterclockwise));
  const auto side = static_cast<PolygonWideArea>(UINT64_C(4294967295));
  EXPECT_TRUE(polygonTwiceSignedArea(polygon.points) == 2 * side * side);
  EXPECT_EQ(polygon.bounds(), (Rect{minimum, minimum, maximum, maximum}));
  EXPECT_EQ(decomposePolygonToRectangles(polygon.points), (std::vector<Rect>{{minimum, minimum, maximum, maximum}}));
  EXPECT_NO_THROW(validatePolygon(std::vector<Point>{{minimum, minimum}, {maximum, maximum}, {minimum, maximum}}));
}

TEST(PublicGeometryTest, RectangleDecompositionRejectsInvalidContourWithoutRewritingSource)
{
  const std::vector<Point> invalid{{0, 0}, {8, 0}, {8, 0}, {8, 8}, {0, 8}};
  EXPECT_THROW(static_cast<void>(decomposePolygonToRectangles(invalid)), std::invalid_argument);
  const std::vector<Point> points{{0, 0}, {6, 0}, {6, 4}, {0, 4}};
  EXPECT_EQ(decomposePolygonToRectangles(points), (std::vector<Rect>{{0, 0, 6, 4}}));
  EXPECT_EQ(points, (std::vector<Point>{{0, 0}, {6, 0}, {6, 4}, {0, 4}}));
}

TEST(PublicGeometryTest, PlanarGeometryPreservesArrayOrderForAdaptersAndArchives)
{
  const PlanarGeometry geometry{.rects = {{10, 20, 30, 40}},
                                .polygons = {Polygon{{{0, 0}, {6, 0}, {6, 4}, {0, 4}}}}};
  EXPECT_EQ(geometryRects(geometry), (std::vector<Rect>{{10, 20, 30, 40}, {0, 0, 6, 4}}));
  std::stringstream stream;
  binary_detail::BinaryOutputArchive output{stream};
  output(geometry);
  output.flush();
  std::vector<Rect> rects;
  std::vector<Polygon> polygons;
  binary_detail::BinaryInputArchive input{stream};
  input(rects, polygons);
  EXPECT_EQ(rects, geometry.rects);
  EXPECT_EQ(polygons, geometry.polygons);
}

TEST(PublicGeometryTest, BinaryValueEncodingKeepsWidthFieldOrderAndSourcePoints)
{
  const Point point{-1, 2};
  const Rect rectangle{-3, 4, 5, 6};
  const Polygon polygon{{{1, 1}, {1, 3}, {4, 3}, {1, 1}}};
  std::stringstream stream;
  binary_detail::BinaryOutputArchive output{stream};
  output(point, rectangle, polygon);
  output.flush();
  const std::vector<uint8_t> expected{
      255, 255, 255, 255, 2, 0, 0, 0,
      253, 255, 255, 255, 4, 0, 0, 0, 5, 0, 0, 0, 6, 0, 0, 0,
      4, 0, 0, 0, 0, 0, 0, 0,
      1, 0, 0, 0, 1, 0, 0, 0,
      1, 0, 0, 0, 3, 0, 0, 0,
      4, 0, 0, 0, 3, 0, 0, 0,
      1, 0, 0, 0, 1, 0, 0, 0};
  const auto bytes = stream.str();
  EXPECT_EQ((std::vector<uint8_t>{bytes.begin(), bytes.end()}), expected);
  Point restored_point;
  Rect restored_rectangle;
  Polygon restored_polygon;
  binary_detail::BinaryInputArchive input{stream};
  input(restored_point, restored_rectangle, restored_polygon);
  EXPECT_EQ(restored_point, point);
  EXPECT_EQ(restored_rectangle, rectangle);
  EXPECT_EQ(restored_polygon, polygon);
}

TEST(PublicGeometryTest, RectangleArithmeticRejectsUnrepresentableDbuResults)
{
  constexpr auto minimum = std::numeric_limits<int32_t>::min();
  constexpr auto maximum = std::numeric_limits<int32_t>::max();
  const Rect full_range{minimum, minimum, maximum, maximum};
  EXPECT_EQ(full_range.width(), INT64_C(4294967295));
  EXPECT_EQ(full_range.height(), INT64_C(4294967295));
  EXPECT_EQ(full_range.center(), (Point{-1, -1}));
  EXPECT_THROW(static_cast<void>(full_range.area()), std::overflow_error);
  EXPECT_THROW(static_cast<void>(full_range.offset(1, 0)), std::overflow_error);
  EXPECT_THROW(static_cast<void>(full_range.enlarged(1)), std::overflow_error);
  EXPECT_EQ((Rect{minimum, minimum, -1, -1}.area()), INT64_C(4611686014132420609));
  EXPECT_EQ((Rect{0, 0, 5, 7}.offset(-4, 3)), (Rect{-4, 3, 1, 10}));
  EXPECT_EQ((Rect{0, 0, 5, 7}.enlarged(1, 2, 3, 4)), (Rect{-1, -2, 8, 11}));
}

}  // namespace
}  // namespace eccdb

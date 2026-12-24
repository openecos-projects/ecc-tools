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

TEST(PublicGeometryTest, EachRectangleEdgeIndependentlyControlsContainmentAndOverlap)
{
  const Rect box{0, 0, 10, 10};
  for (const bool boundary : {true, false}) {
    SCOPED_TRACE(boundary);
    EXPECT_TRUE(box.contains(Point{5, 5}, boundary));
    EXPECT_TRUE(box.contains(Rect{1, 1, 9, 9}, boundary));
    EXPECT_TRUE(box.intersects({1, 1, 9, 9}, boundary));
    for (const Point point : std::array<Point, 4>{{{0, 5}, {10, 5}, {5, 0}, {5, 10}}}) {
      EXPECT_EQ(box.contains(point, boundary), boundary);
    }
    for (const Point point : std::array<Point, 4>{{{-1, 5}, {11, 5}, {5, -1}, {5, 11}}}) {
      EXPECT_FALSE(box.contains(point, boundary));
    }
    for (const Rect touching : std::array<Rect, 4>{{{0, 1, 9, 9}, {1, 1, 10, 9}, {1, 0, 9, 9}, {1, 1, 9, 10}}}) {
      EXPECT_EQ(box.contains(touching, boundary), boundary);
    }
    for (const Rect crossing : std::array<Rect, 4>{{{-1, 1, 9, 9}, {1, 1, 11, 9}, {1, -1, 9, 9}, {1, 1, 9, 11}}}) {
      EXPECT_FALSE(box.contains(crossing, boundary));
      EXPECT_TRUE(box.intersects(crossing, boundary));
    }
    for (const Rect neighbor : std::array<Rect, 4>{{{-5, 1, 0, 9}, {10, 1, 15, 9}, {1, -5, 9, 0}, {1, 10, 9, 15}}}) {
      EXPECT_EQ(box.intersects(neighbor, boundary), boundary);
      EXPECT_FALSE(box.intersects(neighbor.enlarged(-1), boundary));
    }
  }
}

TEST(PublicGeometryTest, InvalidRectanglesAreExcludedUntilNormalized)
{
  const Rect valid{0, 0, 10, 10};
  for (const Rect invalid : {Rect{9, 1, 1, 9}, Rect{1, 9, 9, 1}}) {
    EXPECT_FALSE(invalid.isValid());
    EXPECT_EQ(invalid.area(), 0);
    EXPECT_FALSE(invalid.contains(Point{5, 5}));
    EXPECT_FALSE(invalid.contains(valid));
    EXPECT_FALSE(valid.contains(invalid));
    EXPECT_FALSE(invalid.intersects(valid));
    EXPECT_FALSE(valid.intersects(invalid));
    EXPECT_EQ(valid.united(invalid), valid);
    EXPECT_EQ(invalid.united(valid), valid);
    EXPECT_EQ(invalid.normalized(), (Rect{1, 1, 9, 9}));
  }
  EXPECT_EQ(valid.united({-2, 1, 4, 12}), (Rect{-2, 0, 10, 12}));
  for (const Rect line : {Rect{5, 1, 5, 9}, Rect{1, 5, 9, 5}}) {
    EXPECT_TRUE(line.isValid());
    EXPECT_FALSE(line.hasArea());
    EXPECT_EQ(line.area(), 0);
  }
}

TEST(PublicGeometryTest, RectangleEqualityDistinguishesChangesToEachBoundary)
{
  const Rect original{-3, -7, 11, 19};
  for (const auto edited : {original.enlarged(1, 0, 0, 0), original.enlarged(0, 1, 0, 0),
                            original.enlarged(0, 0, 1, 0), original.enlarged(0, 0, 0, 1)}) {
    EXPECT_NE(edited, original);
    EXPECT_TRUE(edited.contains(original));
    EXPECT_EQ(edited.united(original), edited);
  }
  const Point corner{original.ur_x, original.ur_y};
  EXPECT_NE(corner, (Point{original.ll_x, original.ur_y}));
  EXPECT_NE(corner, (Point{original.ur_x, original.ll_y}));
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

TEST(PublicGeometryTest, PolygonEdgesTouchOnlyWithinTheSegmentBounds)
{
  const Point start{0, 0};
  const Point end{10, 0};
  const Point tip{5, 2};
  EXPECT_TRUE(detail::polygonEdgesIntersect(start, end, {5, 0}, tip));
  EXPECT_FALSE(detail::polygonEdgesIntersect(start, end, {5, 1}, tip));
  EXPECT_FALSE(detail::polygonEdgesIntersect(start, end, {11, 0}, tip));
  EXPECT_TRUE(detail::polygonEdgesIntersect(start, end, end, tip));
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

TEST(PublicGeometryTest, PolygonIteratorsPreserveExplicitClosureDuringTranslation)
{
  const Polygon empty;
  EXPECT_EQ(empty.begin(), empty.end());
  EXPECT_EQ(empty.bounds(), Rect{});
  EXPECT_TRUE(polygonTwiceSignedArea(empty.points) == 0);
  Polygon contour{{{0, 0}, {8, 0}, {8, 5}, {0, 5}, {0, 0}}};
  for (auto& vertex : contour) {
    vertex = checkedDbuPoint(vertex.x - 3, vertex.y + 7);
  }
  const Polygon& translated = contour;
  const std::vector<Point> expected{{-3, 7}, {5, 7}, {5, 12}, {-3, 12}, {-3, 7}};
  EXPECT_EQ(std::vector<Point>(translated.begin(), translated.end()), expected);
  EXPECT_EQ(openPolygonPoints(translated.points).size(), 4u);
  EXPECT_EQ(translated.bounds(), (Rect{-3, 7, 5, 12}));
  EXPECT_TRUE(polygonTwiceSignedArea(translated.points) == 80);
  EXPECT_NO_THROW(translated.validate(PolygonWinding::kCounterclockwise));
}

TEST(PublicGeometryTest, ClassifiesContourFailuresWithoutChangingSourceOrder)
{
  const auto reject = [](const Polygon& polygon, PolygonValidationCode expected, PolygonWinding winding = PolygonWinding::kEither) {
    const auto before = polygon.points;
    try {
      polygon.validate(winding);
      FAIL() << "Expected invalid contour";
    } catch (const PolygonValidationError& error) {
      EXPECT_EQ(error.code(), expected);
    }
    EXPECT_EQ(polygon.points, before);
  };
  reject({{{0, 0}, {1, 1}, {0, 0}}}, PolygonValidationCode::kTooFewPoints);
  reject({{{0, 0}, {1, 0}, {1, 0}, {0, 1}}}, PolygonValidationCode::kRepeatedPoint);
  reject({{{0, 0}, {4, 4}, {0, 4}, {4, 0}}}, PolygonValidationCode::kDegenerateArea);
  reject({{{0, 0}, {2, 0}, {0, 2}}}, PolygonValidationCode::kWrongWinding, PolygonWinding::kClockwise);
  Polygon touching{{{5, 0}, {0, 10}, {0, 0}, {10, 0}, {10, 10}}};
  for (std::size_t start = 0; start < touching.size(); ++start) {
    SCOPED_TRACE(start);
    reject(touching, PolygonValidationCode::kSelfIntersection);
    std::rotate(touching.begin(), touching.begin() + 1, touching.end());
  }
}

TEST(PublicGeometryTest, CollinearSeparatedEdgesKeepValidNotchesInEitherWinding)
{
  Polygon notch{{{0, 0}, {3, 0}, {3, 5}, {6, 5}, {6, 0}, {9, 0}, {9, 8}, {0, 8}}};
  for (const auto winding : {PolygonWinding::kCounterclockwise, PolygonWinding::kClockwise}) {
    EXPECT_NO_THROW(notch.validate(winding));
    int64_t area = 0;
    for (const auto& rectangle : decomposePolygonToRectangles(notch.points)) {
      EXPECT_FALSE(rectangle.contains(Point{4, 2}));
      EXPECT_FALSE(rectangle.intersects({4, 1, 5, 4}));
      area += rectangle.area();
    }
    EXPECT_EQ(area, 57);
    std::reverse(notch.begin(), notch.end());
  }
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

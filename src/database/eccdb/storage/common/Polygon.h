// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences; Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <stdexcept>
#include <vector>

#include "common/GeometryTypes.h"

namespace eccdb {

enum class PolygonWinding : uint8_t
{
  kEither,
  kClockwise,
  kCounterclockwise
};

enum class PolygonValidationCode : uint8_t
{
  kTooFewPoints,
  kRepeatedPoint,
  kDegenerateArea,
  kSelfIntersection,
  kWrongWinding
};

class PolygonValidationError : public std::invalid_argument
{
 public:
  PolygonValidationError(PolygonValidationCode code, const char* message) : std::invalid_argument(message), _code(code) {}
  [[nodiscard]] PolygonValidationCode code() const noexcept { return _code; }

 private:
  PolygonValidationCode _code;
};

// Exact integer arithmetic: even a triangle spanning the complete int32 DBU
// domain can exceed signed 64-bit in a single cross product.
using PolygonWideArea = __int128_t;

// Open storage is preferred. A single explicit closing vertex is accepted
// from LEF/DEF and retained in the source, but omitted from algorithm views.
[[nodiscard]] inline std::span<const Point> openPolygonPoints(std::span<const Point> points) noexcept
{
  if (points.size() > 1u && points.front() == points.back()) return points.first(points.size() - 1u);
  return points;
}

[[nodiscard]] inline PolygonWideArea polygonTwiceSignedArea(std::span<const Point> points) noexcept
{
  PolygonWideArea result = 0;
  if (points.empty()) return result;
  auto previous = points.back();
  for (const auto point : points) {
    result += static_cast<PolygonWideArea>(previous.x) * point.y - static_cast<PolygonWideArea>(point.x) * previous.y;
    previous = point;
  }
  return result;
}

namespace detail {

[[nodiscard]] inline PolygonWideArea polygonCross(Point first, Point second, Point third) noexcept
{
  return (static_cast<PolygonWideArea>(second.x) - first.x) * (static_cast<PolygonWideArea>(third.y) - first.y)
         - (static_cast<PolygonWideArea>(second.y) - first.y) * (static_cast<PolygonWideArea>(third.x) - first.x);
}

[[nodiscard]] inline bool polygonOnSegment(Point point, Point first, Point second) noexcept
{
  return point.x >= std::min(first.x, second.x) && point.x <= std::max(first.x, second.x)
         && point.y >= std::min(first.y, second.y) && point.y <= std::max(first.y, second.y);
}

[[nodiscard]] inline bool polygonEdgesIntersect(Point a, Point b, Point c, Point d) noexcept
{
  const auto abc = polygonCross(a, b, c);
  const auto abd = polygonCross(a, b, d);
  const auto cda = polygonCross(c, d, a);
  const auto cdb = polygonCross(c, d, b);
  if (abc == 0 && polygonOnSegment(c, a, b)) return true;
  if (abd == 0 && polygonOnSegment(d, a, b)) return true;
  if (cda == 0 && polygonOnSegment(a, c, d)) return true;
  if (cdb == 0 && polygonOnSegment(b, c, d)) return true;
  return ((abc < 0 && abd > 0) || (abc > 0 && abd < 0)) && ((cda < 0 && cdb > 0) || (cda > 0 && cdb < 0));
}

}  // namespace detail

// A valid source contour is simple, has nonzero area, and has no touching or
// overlapping nonadjacent edges. Collinear continuation vertices are legal;
// duplicate vertices and retraced edges are not. Both windings are legal by
// default. This function never closes, reverses, or otherwise edits points.
inline void validatePolygon(std::span<const Point> source, PolygonWinding required = PolygonWinding::kEither)
{
  const auto points = openPolygonPoints(source);
  const auto count = points.size();
  if (count < 3u) {
    throw PolygonValidationError(PolygonValidationCode::kTooFewPoints, "geometry polygon requires at least three vertices");
  }
  for (std::size_t index = 0; index < count; ++index) {
    const auto next = (index + 1u) % count;
    if (points[index] == points[next]) {
      throw PolygonValidationError(PolygonValidationCode::kRepeatedPoint, "geometry polygon contains a repeated vertex");
    }
    const auto previous = (index + count - 1u) % count;
    if (detail::polygonCross(points[previous], points[index], points[next]) == 0) {
      const auto dx1 = static_cast<PolygonWideArea>(points[previous].x) - points[index].x;
      const auto dy1 = static_cast<PolygonWideArea>(points[previous].y) - points[index].y;
      const auto dx2 = static_cast<PolygonWideArea>(points[next].x) - points[index].x;
      const auto dy2 = static_cast<PolygonWideArea>(points[next].y) - points[index].y;
      if (dx1 * dx2 + dy1 * dy2 > 0) {
        throw PolygonValidationError(PolygonValidationCode::kSelfIntersection, "geometry polygon retraces an adjacent edge");
      }
    }
  }
  const auto area = polygonTwiceSignedArea(points);
  if (area == 0) {
    throw PolygonValidationError(PolygonValidationCode::kDegenerateArea, "geometry polygon has zero signed area");
  }
  for (std::size_t first = 0; first < count; ++first) {
    const auto first_next = (first + 1u) % count;
    for (std::size_t second = first + 1u; second < count; ++second) {
      const auto second_next = (second + 1u) % count;
      if (first_next == second || second_next == first) continue;
      if (detail::polygonEdgesIntersect(points[first], points[first_next], points[second], points[second_next])) {
        throw PolygonValidationError(PolygonValidationCode::kSelfIntersection, "geometry polygon has intersecting or touching edges");
      }
    }
  }
  if ((required == PolygonWinding::kClockwise && area > 0) || (required == PolygonWinding::kCounterclockwise && area < 0)) {
    throw PolygonValidationError(PolygonValidationCode::kWrongWinding, "geometry polygon has the wrong winding");
  }
}

// One hole-free source contour in int32 DBU. The sole persisted field is the
// ordered point vector: its binary representation preserves the source vertex order.
// Reading values does not require Boost, EnTT, a layer, or an owner entity.
struct Polygon
{
  std::vector<Point> points;

  using value_type = Point;
  using iterator = std::vector<Point>::iterator;
  using const_iterator = std::vector<Point>::const_iterator;
  [[nodiscard]] iterator begin() noexcept { return points.begin(); }
  [[nodiscard]] iterator end() noexcept { return points.end(); }
  [[nodiscard]] const_iterator begin() const noexcept { return points.begin(); }
  [[nodiscard]] const_iterator end() const noexcept { return points.end(); }
  [[nodiscard]] std::size_t size() const noexcept { return points.size(); }

  [[nodiscard]] Rect bounds() const noexcept { return points.empty() ? Rect{} : pointBounds(points); }
  void validate(PolygonWinding required = PolygonWinding::kEither) const { validatePolygon(points, required); }

  template <typename Visitor>
  void visitFields(Visitor& visitor)
  {
    visitor("points", points);
  }

  template <typename Visitor>
  void visitFields(Visitor& visitor) const
  {
    visitor("points", points);
  }

  friend bool operator==(const Polygon&, const Polygon&) = default;
};

}  // namespace eccdb

// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences; Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

#pragma once

#include <functional>
#include <span>
#include <utility>

#include <boost/geometry/core/access.hpp>
#include <boost/geometry/core/closure.hpp>
#include <boost/geometry/core/coordinate_dimension.hpp>
#include <boost/geometry/core/coordinate_system.hpp>
#include <boost/geometry/core/coordinate_type.hpp>
#include <boost/geometry/core/cs.hpp>
#include <boost/geometry/core/point_order.hpp>
#include <boost/geometry/core/point_type.hpp>
#include <boost/geometry/geometries/register/box.hpp>
#include <boost/geometry/geometries/register/point.hpp>

#include "common/Polygon.h"

// Boost is opt-in: reading or serializing the public values needs only
// GeometryTypes.h/Polygon.h, not this adaptation or any geometry algorithm.
BOOST_GEOMETRY_REGISTER_POINT_2D(eccdb::Point, int32_t, boost::geometry::cs::cartesian, x, y)
BOOST_GEOMETRY_REGISTER_BOX_2D_4VALUES(eccdb::Rect, eccdb::Point, ll_x, ll_y, ur_x, ur_y)

namespace eccdb {

// A borrowed, validated open ring. Its winding is part of the type, as Boost
// requires. The source must outlive the view and must not be edited while it
// is borrowed. A duplicated source closing vertex is hidden, not removed.
template <PolygonWinding Winding>
  requires(Winding == PolygonWinding::kClockwise || Winding == PolygonWinding::kCounterclockwise)
class PolygonRingView
{
 public:
  using value_type = Point;
  using const_iterator = std::span<const Point>::iterator;
  using iterator = const_iterator;

  explicit PolygonRingView(std::span<const Point> points) : _points(openPolygonPoints(points)) { validatePolygon(points, Winding); }

  [[nodiscard]] const_iterator begin() const noexcept { return _points.begin(); }
  [[nodiscard]] const_iterator end() const noexcept { return _points.end(); }
  [[nodiscard]] std::size_t size() const noexcept { return _points.size(); }

 private:
  std::span<const Point> _points;
};

// Selects the matching Boost winding without copying/reversing source data.
// The callback is synchronous; any borrowed result retains the source's
// lifetime. Use ECCDB's polygonTwiceSignedArea for exact integer DBU area.
template <typename Visitor>
auto withPolygonRing(const Polygon& polygon, Visitor&& visitor)
{
  if (polygonTwiceSignedArea(polygon.points) > 0) {
    const PolygonRingView<PolygonWinding::kCounterclockwise> ring{polygon.points};
    return std::invoke(std::forward<Visitor>(visitor), ring);
  }
  const PolygonRingView<PolygonWinding::kClockwise> ring{polygon.points};
  return std::invoke(std::forward<Visitor>(visitor), ring);
}

}  // namespace eccdb

namespace boost::geometry::traits {

// Direct Polygon algorithms follow this fixed open/CCW convention. Sources
// accepting both windings must use withPolygonRing instead; traits cannot
// describe dynamic winding and no algorithm is allowed to correct the source.
template <>
struct tag<eccdb::Polygon>
{
  using type = ring_tag;
};

template <>
struct closure<eccdb::Polygon>
{
  static constexpr closure_selector value = open;
};

template <>
struct point_order<eccdb::Polygon>
{
  static constexpr order_selector value = counterclockwise;
};

template <eccdb::PolygonWinding Winding>
struct tag<eccdb::PolygonRingView<Winding>>
{
  using type = ring_tag;
};

template <eccdb::PolygonWinding Winding>
struct closure<eccdb::PolygonRingView<Winding>>
{
  static constexpr closure_selector value = open;
};

template <eccdb::PolygonWinding Winding>
struct point_order<eccdb::PolygonRingView<Winding>>
{
  static constexpr order_selector value = Winding == eccdb::PolygonWinding::kClockwise ? clockwise : counterclockwise;
};

}  // namespace boost::geometry::traits

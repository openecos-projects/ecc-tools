// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences; Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

#include "adapters/common/PolygonRectDecomposer.h"

#include <cstdint>
#include <stdexcept>
#include <vector>

#include <boost/polygon/polygon.hpp>

#include "common/Polygon.h"

namespace eccdb {

std::vector<Rect> decomposePolygonToRectangles(std::span<const Point> points)
{
  validatePolygon(points);

  namespace gtl = boost::polygon;
  std::vector<gtl::point_data<int32_t>> boost_points;
  boost_points.reserve(points.size());
  for (const auto point : points) {
    boost_points.emplace_back(point.x, point.y);
  }

  gtl::polygon_90_data<int32_t> polygon;
  gtl::set_points(polygon, boost_points.begin(), boost_points.end());

  // Boost's inferred winding accumulates area in int64. Even one legal
  // full-range DBU rectangle can exceed that range. Measure the actual
  // orthogonal cover (which can differ from a diagonal source) in 128 bits.
  const auto start = *polygon.begin();
  const Point anchor{start.x(), start.y()};
  Point previous = anchor;
  PolygonWideArea twice_area = 0;
  for (const auto& vertex : polygon) {
    const Point current{vertex.x(), vertex.y()};
    twice_area += detail::polygonCross(anchor, previous, current);
    previous = current;
  }
  const auto winding = twice_area > 0 ? gtl::COUNTERCLOCKWISE : gtl::CLOCKWISE;
  using Events = gtl::iterator_geometry_to_set<gtl::polygon_90_concept, decltype(polygon)>;
  gtl::polygon_90_set_data<int32_t> polygon_set(gtl::VERTICAL);
  polygon_set.insert(Events(polygon, gtl::LOW, gtl::VERTICAL, false, true, winding),
                     Events(polygon, gtl::HIGH, gtl::VERTICAL), gtl::VERTICAL);
  std::vector<gtl::rectangle_data<int32_t>> boost_rectangles;
  polygon_set.get_rectangles(boost_rectangles);
  if (boost_rectangles.empty()) {
    throw std::invalid_argument("polygon decomposition produced no rectangles");
  }

  std::vector<Rect> rectangles;
  rectangles.reserve(boost_rectangles.size());
  for (const auto& rectangle : boost_rectangles) {
    const Rect result{gtl::xl(rectangle), gtl::yl(rectangle), gtl::xh(rectangle), gtl::yh(rectangle)};
    if (!result.hasArea()) {
      throw std::invalid_argument("polygon decomposition produced invalid rectangle");
    }
    rectangles.push_back(result);
  }
  return rectangles;
}

std::vector<Rect> geometryRects(const PlanarGeometry& geometry)
{
  std::vector<Rect> rectangles;
  rectangles.reserve(geometry.rects.size());
  forEachGeometryRect(geometry, [&](Rect rect) { rectangles.push_back(rect); });
  return rectangles;
}

}  // namespace eccdb

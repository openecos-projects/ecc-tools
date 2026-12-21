// SPDX-License-Identifier: MulanPSL-2.0
#pragma once

#include <algorithm>
#include <compare>
#include <cstdint>
#include <utility>

#include "Segment.hpp"

namespace ircx::route_geom {

namespace gtl = boost::polygon;

using Interval = std::pair<int32_t, int32_t>;

struct Track
{
  int32_t layer = -1;
  bool horizontal = false;
  int32_t transverse = 0;

  auto operator<=>(const Track&) const = default;
};

struct Bounds
{
  int32_t left = 0;
  int32_t bottom = 0;
  int32_t right = 0;
  int32_t top = 0;

  bool contains(const GTLPointInt& p) const { return left <= p.x() && p.x() <= right && bottom <= p.y() && p.y() <= top; }
  bool hasArea() const { return left < right && bottom < top; }
  bool hasContact() const { return left <= right && bottom <= top && (left < right || bottom < top); }
};

inline Bounds bounds(const GTLRectInt& rect)
{
  return {gtl::xl(rect), gtl::yl(rect), gtl::xh(rect), gtl::yh(rect)};
}

inline Bounds intersection(const Bounds& a, const Bounds& b)
{
  return {std::max(a.left, b.left), std::max(a.bottom, b.bottom), std::min(a.right, b.right), std::min(a.top, b.top)};
}

struct Line
{
  int32_t layer = -1;
  GTLPointInt a;
  GTLPointInt b;
  bool wire = false;

  Bounds bounds() const
  {
    return {std::min(a.x(), b.x()), std::min(a.y(), b.y()), std::max(a.x(), b.x()), std::max(a.y(), b.y())};
  }
  bool isPoint() const { return a == b; }
  bool hasEndpoint(const GTLPointInt& p) const { return a == p || b == p; }
};

inline Segment makeBridge(const Track& track, int32_t start, int32_t end, const Interval& transverse)
{
  Segment result;
  result.set_layer_idx(track.layer);
  if (track.horizontal) {
    result.set_start_point(GTLPointInt(start, track.transverse));
    result.set_end_point(GTLPointInt(end, track.transverse));
    result.set_shape(GTLRectInt(start, transverse.first, end, transverse.second));
  } else {
    result.set_start_point(GTLPointInt(track.transverse, start));
    result.set_end_point(GTLPointInt(track.transverse, end));
    result.set_shape(GTLRectInt(transverse.first, start, transverse.second, end));
  }
  return result;
}

}  // namespace ircx::route_geom

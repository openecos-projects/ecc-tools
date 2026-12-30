// SPDX-License-Identifier: MulanPSL-2.0

#pragma once

#include <array>
#include <stdexcept>

#include "common/GeometryTypes.h"
#include "design/Orientation.h"

namespace eccdb {

// DEF orientation around the origin. Use wide coordinates so callers can
// apply placement offsets before narrowing to the design coordinate range.
// Master-local geometry is shifted into the positive quadrant of its oriented
// footprint. Pin and Via placements rotate about their anchor (zero extent).
[[nodiscard]] inline std::array<int64_t, 2> orientCoordinates(Point point, DesignOrientation orientation,
                                                              uint32_t width, uint32_t height)
{
  const int64_t x = point.x;
  const int64_t y = point.y;
  switch (orientation) {
    case DesignOrientation::kN: return {x, y};
    case DesignOrientation::kS: return {width - x, height - y};
    case DesignOrientation::kE: return {y, width - x};
    case DesignOrientation::kW: return {height - y, x};
    case DesignOrientation::kFN: return {width - x, y};
    case DesignOrientation::kFS: return {x, height - y};
    case DesignOrientation::kFE: return {height - y, width - x};
    case DesignOrientation::kFW: return {y, x};
  }
  throw std::invalid_argument("invalid geometry orientation");
}

[[nodiscard]] inline Point placeMasterPoint(Point local, Point origin, DesignOrientation orientation, uint32_t width, uint32_t height)
{
  const auto [x, y] = orientCoordinates(local, orientation, width, height);
  return checkedDbuPoint(x + origin.x, y + origin.y);
}

[[nodiscard]] inline Rect placeMasterRect(Rect local, Point origin, DesignOrientation orientation, uint32_t width, uint32_t height)
{
  const auto lo = placeMasterPoint({local.ll_x, local.ll_y}, origin, orientation, width, height);
  const auto hi = placeMasterPoint({local.ur_x, local.ur_y}, origin, orientation, width, height);
  return Rect{lo.x, lo.y, hi.x, hi.y}.normalized();
}

// DEF instance origin is the lower-left of the oriented master footprint.
[[nodiscard]] inline std::array<int64_t, 2> placedMasterUpperCorner(Point origin, DesignOrientation orientation,
                                                                    uint32_t width, uint32_t height) noexcept
{
  const bool rotated = isQuarterTurnOrientation(orientation);
  return {int64_t{origin.x} + (rotated ? height : width), int64_t{origin.y} + (rotated ? width : height)};
}

[[nodiscard]] inline Rect placedMasterBounds(Point origin, DesignOrientation orientation, uint32_t width, uint32_t height)
{
  const auto [x, y] = placedMasterUpperCorner(origin, orientation, width, height);
  return {origin.x, origin.y, checkedDbu(x), checkedDbu(y)};
}

[[nodiscard]] inline Point placeOrientedPoint(Point local, Point origin, DesignOrientation orientation)
{
  return placeMasterPoint(local, origin, orientation, 0, 0);
}

[[nodiscard]] inline Rect placeOrientedRect(Rect local, Point origin, DesignOrientation orientation)
{
  return placeMasterRect(local, origin, orientation, 0, 0);
}

}  // namespace eccdb

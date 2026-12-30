// SPDX-License-Identifier: MulanPSL-2.0
#pragma once

#include <algorithm>

#include "Instance.hpp"
#include "PlanarRect.hpp"

namespace ifp {

// Project master-local coordinates into the oriented instance bounding box.
inline PlanarCoord placePoint(const Instance& instance, int32_t x, int32_t y)
{
  const auto ox = instance.get_x();
  const auto oy = instance.get_y();
  const auto width = instance.get_width();
  const auto height = instance.get_height();
  switch (instance.get_orient()) {
    case PlacementOrientation::kW: return {ox + height - y, oy + x};
    case PlacementOrientation::kS: return {ox + width - x, oy + height - y};
    case PlacementOrientation::kE: return {ox + y, oy + width - x};
    case PlacementOrientation::kFN: return {ox + width - x, oy + y};
    case PlacementOrientation::kFS: return {ox + x, oy + height - y};
    case PlacementOrientation::kFW: return {ox + y, oy + x};
    case PlacementOrientation::kFE: return {ox + height - y, oy + width - x};
    default: return {ox + x, oy + y};
  }
}

inline PlanarRect placeRect(const Instance& instance, const PlanarRect& rect)
{
  const auto ll = placePoint(instance, rect.get_ll_x(), rect.get_ll_y());
  const auto ur = placePoint(instance, rect.get_ur_x(), rect.get_ur_y());
  return {std::min(ll.get_x(), ur.get_x()), std::min(ll.get_y(), ur.get_y()),
          std::max(ll.get_x(), ur.get_x()), std::max(ll.get_y(), ur.get_y())};
}

}  // namespace ifp

// SPDX-License-Identifier: MulanPSL-2.0

#pragma once

#include <algorithm>
#include <stdexcept>
#include <utility>

#include "service/geometry/PhysicalDesignService.h"

namespace eccdb {

inline void visitViaPlacement(const PhysicalDesignService& physical, const PhysicalViaPlacement& via,
                              const PhysicalGeometryVisitor& visitor)
{
  if (via.tech_via) {
    physical.forEachTechViaGeometry(via.tech_via, via.origin, via.orientation, visitor);
  } else if (via.design_via) {
    physical.forEachDesignViaGeometry(via.design_via, via.origin, via.orientation, visitor);
  }
}

template <class Visitor>
void forEachRouteViaPlacement(const DesignRouteVia& route, Visitor&& visit)
{
  const auto& via = route.via;
  for (uint32_t row = 0; row < std::max(via.rows, 1u); ++row) {
    for (uint32_t col = 0; col < std::max(via.columns, 1u); ++col) {
      const auto x = int64_t{route.origin.position.x} + int64_t{col} * via.step_x;
      const auto y = int64_t{route.origin.position.y} + int64_t{row} * via.step_y;
      if (!std::in_range<int32_t>(x) || !std::in_range<int32_t>(y)) {
        throw std::overflow_error("route via array lies outside the DBU coordinate range");
      }
      visit(PhysicalViaPlacement{.tech_via = via.tech_via, .design_via = via.design_via,
                                 .origin = {static_cast<int32_t>(x), static_cast<int32_t>(y)}, .orientation = via.orientation});
    }
  }
}

}  // namespace eccdb

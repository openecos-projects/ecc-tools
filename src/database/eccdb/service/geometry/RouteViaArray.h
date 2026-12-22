// SPDX-License-Identifier: MulanPSL-2.0

#pragma once

#include "design/routing/RouteViaArray.h"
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
  forEachRouteViaOrigin(route, [&](Point origin) {
    visit(PhysicalViaPlacement{.tech_via = via.tech_via, .design_via = via.design_via,
                               .origin = origin, .orientation = via.orientation});
  });
}

}  // namespace eccdb

// SPDX-License-Identifier: MulanPSL-2.0
#pragma once
#include <algorithm>
#include <stdexcept>
#include "design/DesignStore.h"
#include "design/routing/RouteViaArray.h"
#include "geometry/PhysicalDesignService.h"

namespace eccdb::route_contacts {
struct Footprint {
  uint64_t layer;
  eccdb::Rect bounds;
  bool polygon = false;
  size_t placement = 0;  // Each DO/BY placement has its own metal enclosure.
};

// Keep each via layer and array element separate. The envelope spans empty space.
template <class Visit>
void visit_metal(const eccdb::DesignRoutingStorage& storage, const eccdb::PhysicalDesignService& physical,
                 eccdb::ShapeHandle id, Visit visit)
{
  const auto shape = storage.shape(id);
  // A standalone path point (including a DEF VIRTUAL jump) carries no metal.
  if (std::holds_alternative<eccdb::DesignRoutePoint>(shape.geometry)) return;
  if (const auto* route = std::get_if<eccdb::DesignRouteVia>(&shape.geometry)) {
    const auto& via = route->via;
    bool emitted = false;
    size_t placement = 0;
    const eccdb::PhysicalGeometryVisitor geometry{
        .rectangle = [&](const eccdb::PhysicalLayerRect& rect) {
          emitted = true;
          visit(Footprint{rect.layer.packed(), rect.rectangle, false, placement});
        },
        .polygon = [](const eccdb::PhysicalLayerPolygon&) {
          throw std::invalid_argument("Cannot validate a polygonal via contact");
        },
        .via = {}};
    eccdb::forEachRouteViaOrigin(*route, [&](eccdb::Point origin) {
      if (via.tech_via) physical.forEachTechViaGeometry(via.tech_via, origin, via.orientation, geometry);
      else if (via.design_via) physical.forEachDesignViaGeometry(via.design_via, origin, via.orientation, geometry);
      ++placement;
    });
    if (!emitted) throw std::invalid_argument("Cannot validate route contacts without via geometry");
  } else {
    if (const auto* segment = std::get_if<eccdb::DesignRouteSegment>(&shape.geometry)) {
      const auto a = segment->begin.position;
      const auto b = segment->end.position;
      if (a.x != b.x && a.y != b.y)
        throw std::invalid_argument("Cannot validate contacts on a diagonal wire");
    }
    if (!shape.layer) throw std::invalid_argument("Missing route layer");
    visit(Footprint{shape.layer.packed(), storage.shapeBoundingBox(id)});
  }
}


inline Rect translated(Rect box, int64_t dx, int64_t dy)
{
  return {checkedDbu(box.ll_x + dx), checkedDbu(box.ll_y + dy), checkedDbu(box.ur_x + dx), checkedDbu(box.ur_y + dy)};
}

// The validated DEF boundary is orthogonal. If no edge crosses the open
// metal rectangle, one interior sample determines containment. Doubled
// coordinates preserve half-DBU centers on either side of the origin.
inline void requireInsideDie(const PhysicalDesignService& physical, Rect box)
{
  if (!physical.hasDieArea() || !box.hasArea() || !physical.dieBounds().contains(box))
    throw std::invalid_argument("Move would extend outside DIEAREA");
  const auto ring = physical.dieBoundary();
  if (ring.size() == 2) return;
  const int64_t x = int64_t{box.ll_x} + box.ur_x, y = int64_t{box.ll_y} + box.ur_y;
  bool inside = false;
  auto a = ring.back();
  for (auto b : ring) {
    if (std::max(a.x, b.x) > box.ll_x && std::min(a.x, b.x) < box.ur_x &&
        std::max(a.y, b.y) > box.ll_y && std::min(a.y, b.y) < box.ur_y)
      throw std::invalid_argument("Move would cross DIEAREA boundary");
    if ((2LL * a.y > y) != (2LL * b.y > y) && 2LL * a.x > x) inside = !inside;
    a = b;
  }
  if (!inside) throw std::invalid_argument("Move would extend outside DIEAREA");
}

inline void checkContact(bool same_net, Rect before, Rect after, Footprint other, Rect final_bounds)
{
  if (!same_net) {
    if (after.intersects(final_bounds))
      throw std::invalid_argument("Move would short another net or touch an unconnected pin");
    return;
  }
  if (!before.intersects(other.bounds)) return;
  if (other.polygon) throw std::invalid_argument("Cannot validate a polygon contact");
  const auto& b = final_bounds;
  const bool point_only = std::max(after.ll_x, b.ll_x) == std::min(after.ur_x, b.ur_x)
                          && std::max(after.ll_y, b.ll_y) == std::min(after.ur_y, b.ur_y);
  if (!after.intersects(b) || point_only)
    throw std::invalid_argument("Move would disconnect a wire, via or pin on the same net");
}
}  // namespace eccdb::route_contacts

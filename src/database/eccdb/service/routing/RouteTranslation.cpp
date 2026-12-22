// SPDX-License-Identifier: MulanPSL-2.0
#include "routing/RoutingService.h"

#include <algorithm>
#include <stdexcept>
#include <unordered_set>

#include "design/DesignStore.h"
#include "design/routing/RouteViaArray.h"

namespace eccdb {

Rect RoutingService::previewTranslation(RouteTranslation move) const
{
  const auto& nets = design().netlistStorage();
  if (const auto id = nets.findUnmodeledRouting()) {
    throw std::invalid_argument("cannot check edits against unmodeled DEF routing on net " + nets.net(id).name);
  }
  const auto& storage = design().routingStorage();
  const auto source = storage.shape(move.shape);
  const auto status = storage.wire(source.wire).status;
  if (status == DesignWireStatus::kFixed || status == DesignWireStatus::kCover)
    throw std::invalid_argument("fixed and cover routes cannot be moved");

  constexpr int64_t limit = UINT32_MAX;
  if (move.dx < -limit || move.dx > limit || move.dy < -limit || move.dy > limit)
    throw std::overflow_error("route translation exceeds DBU range");
  const auto translate = [&](Point point) { return checkedDbuPoint(point.x + move.dx, point.y + move.dy); };
  if (const auto* segment = std::get_if<DesignRouteSegment>(&source.geometry)) {
    translate(segment->begin.position);
    translate(segment->end.position);
  } else if (const auto* via = std::get_if<DesignRouteVia>(&source.geometry)) {
    forEachRouteViaOrigin(*via, translate, true);
  } else {
    throw std::invalid_argument("only wire segments and vias can be moved");
  }
  const auto bounds = storage.shapeBoundingBox(move.shape);
  const auto lower = translate({bounds.ll_x, bounds.ll_y});
  const auto upper = translate({bounds.ur_x, bounds.ur_y});
  return {lower.x, lower.y, upper.x, upper.y};
}

void RoutingService::translateRoutes(std::span<const RouteTranslation> moves)
{
  const auto write = _context.writeGuard();
  auto& storage = design().routingStorage();
  std::vector<DesignRouteShapeId> shapes;
  std::vector<DesignNetId> nets;
  std::unordered_set<uint64_t> seen;
  for (const auto& move : moves) {
    if (!seen.insert(move.shape.packed()).second)
      throw std::invalid_argument("duplicate route translation target");
    static_cast<void>(previewTranslation(move));
    if (move.dx == 0 && move.dy == 0) continue;
    shapes.push_back(move.shape);
    nets.push_back(storage.wire(DesignRoutingStorage::shapeWire(move.shape)).net);
  }
  if (shapes.empty()) return;
  std::ranges::sort(nets, {}, [](auto id) { return id.packed(); });
  nets.erase(std::unique(nets.begin(), nets.end()), nets.end());
  notifyBefore(routingGeometryDomains(), {}, nets, shapes);
  storage.applyTranslations(moves);
  notifyAfter(routingGeometryDomains(), {}, nets, shapes);
}

}  // namespace eccdb

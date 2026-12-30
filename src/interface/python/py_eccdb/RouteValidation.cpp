// SPDX-License-Identifier: MulanPSL-2.0
#include "bindings.h"
#include "routing/RouteFixedContacts.h"
#include "routing/RoutingService.h"
#include <boost/geometry.hpp>
#include <boost/geometry/geometries/box.hpp>
#include <boost/geometry/geometries/point_xy.hpp>
#include <boost/geometry/index/rtree.hpp>
#include <unordered_map>

namespace python_interface::sdk {
namespace {
using namespace eccdb;
using namespace eccdb::route_contacts;
namespace bgi = boost::geometry::index;
using Box = boost::geometry::model::box<boost::geometry::model::d2::point_xy<int64_t>>;
Box box(Rect r) { return {{r.ll_x, r.ll_y}, {r.ur_x, r.ur_y}}; }

struct MovedMetal {
  ShapeHandle shape;
  DesignNetId net;
  Footprint metal;
  Rect after;
  bool power;
};

// Index only edited metal. Stream the original design once, comparing both
// shapes at their final positions even when both belong to the same batch.
struct Contacts {
  std::vector<MovedMetal> moved;
  bgi::rtree<std::pair<Box, size_t>, bgi::quadratic<16>> index;
  void add(MovedMetal item)
  {
    // Compare with earlier edits at their final positions. Only a prior
    // contact or a final overlap can affect the result.
    for (Rect area : {item.metal.bounds, item.after}) {
      for (auto it = index.qbegin(bgi::intersects(box(area))); it != index.qend(); ++it) {
        const auto& other = moved[it->second];
        if (item.shape != other.shape && item.metal.layer == other.metal.layer)
          checkContact(item.net == other.net, item.metal.bounds, item.after, other.metal, other.after);
      }
    }
    index.insert({box(item.metal.bounds), moved.size()});
    if (item.metal.bounds != item.after) index.insert({box(item.after), moved.size()});
    moved.push_back(item);
  }

  void check(DesignNetId net, Footprint other, ShapeHandle shape = {}, bool except_pg = false) const
  {
    for (auto it = index.qbegin(bgi::intersects(box(other.bounds))); it != index.qend(); ++it) {
      const auto& a = moved[it->second];
      if (a.shape == shape || a.metal.layer != other.layer || (except_pg && a.power)) continue;
      checkContact(a.net == net, a.metal.bounds, a.after, other, other.bounds);
    }
  }
};

}  // namespace

void validateRouteTranslations(Database& database, const std::vector<std::tuple<uint64_t, bool, uint32_t, int64_t, int64_t>>& changes)
{
  auto& context = database.context();
  const auto guard = context.freezeReads();
  const PhysicalDesignService physical(context);
  const auto& design = physical.design();
  const auto& storage = design.routingStorage();
  Contacts contacts;
  std::unordered_map<uint64_t, RouteTranslation> moves;
  for (const auto& [raw, via, typed, dx, dy] : changes) {
    const DesignWireId id{static_cast<DesignEntity>(raw)};
    const auto& wire = storage.wire(id);
    const auto kind = via ? RoutePrimitiveKind::kVia : RoutePrimitiveKind::kSegment;
    const auto it = std::ranges::find_if(wire.order, [&](uint32_t entry) {
      return wireOrderKind(entry) == kind && wireTypedIndex(entry) == typed;
    });
    if (it == wire.order.end()) throw std::invalid_argument("Unreferenced route primitive");
    const auto shape = storage.shapeHandle(id, it - wire.order.begin());
    RouteTranslation move{shape, dx, dy};
    if (!storage.contains(shape) || !moves.emplace(shape.packed(), move).second)
      throw std::invalid_argument("Invalid route translation target");
    static_cast<void>(RoutingService{context}.previewTranslation(move));
    const auto use = design.netlistStorage().net(wire.net).use;
    visit_metal(storage, physical, shape, [&](Footprint metal) {
      const auto after = translated(metal.bounds, dx, dy);
      requireInsideDie(physical, after);
      contacts.add({shape, wire.net, metal, after, use == DesignSignalUse::kPower || use == DesignSignalUse::kGround});
    });
  }
  for (auto wire : storage.wiresInNetOrder()) {
    storage.forEachShapeId(wire, [&](ShapeHandle shape) {
      if (moves.contains(shape.packed()) || contacts.index.qbegin(bgi::intersects(box(storage.shapeBoundingBox(shape)))) == contacts.index.qend()) return;
      visit_metal(storage, physical, shape, [&](Footprint metal) { contacts.check(storage.wire(wire).net, metal, shape); });
    });
  }
  checkFixed(physical, contacts);
}
}  // namespace python_interface::sdk

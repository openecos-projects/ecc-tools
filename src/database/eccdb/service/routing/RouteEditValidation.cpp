// SPDX-License-Identifier: MulanPSL-2.0
#include <boost/geometry.hpp>
#include <boost/geometry/index/rtree.hpp>
#include <unordered_set>

#include "routing/RouteEditDetail.h"
#include "routing/RouteFixedContacts.h"

namespace eccdb::route_edit {
namespace {
using namespace route_contacts;
namespace bgi = boost::geometry::index;
using Box = boost::geometry::model::box<boost::geometry::model::d2::point_xy<int64_t>>;
Box box(Rect r)
{
  return {{r.ll_x, r.ll_y}, {r.ur_x, r.ur_y}};
}

struct Components
{
  std::vector<size_t> parent;
  void add() { parent.push_back(parent.size()); }
  size_t root(size_t n)
  {
    while (parent[n] != n) {
      parent[n] = parent[parent[n]];
      n = parent[n];
    }
    return n;
  }
  void join(size_t a, size_t b) { parent[root(a)] = root(b); }
};

struct Contact
{
  DesignNetId net;
  Footprint metal;
  size_t node;
  bool before;
  bool after;
  bool edited;
  bool power;
};

// Only affected nets need a connectivity graph. Track one node per primitive,
// including both metal faces of a via. A removed bridge is legal if another
// path in the same batch reconnects the surviving anchors.
struct Circuit
{
  Components before;
  Components after;
  std::vector<size_t> anchors;
  std::vector<Contact> contacts;
  bgi::rtree<std::pair<Box, size_t>, bgi::quadratic<16>> index;
  std::unordered_set<uint64_t> affected;
  size_t fixed_placement = 0;
  size_t fixed_node = 0;

  size_t node(bool anchor)
  {
    const auto n = before.parent.size();
    before.add();
    after.add();
    if (anchor)
      anchors.push_back(n);
    return n;
  }

  void check(DesignNetId net, Footprint metal, ShapeHandle = {}, bool except_pg = false)
  {
    if (affected.contains(net.packed())) {
      if (!metal.placement || fixed_placement != metal.placement) {
        fixed_placement = metal.placement;
        fixed_node = node(true);
      }
      add({net, metal, fixed_node, true, true, false, false});
    } else {
      compare({net, metal, 0, true, true, false, false}, except_pg);
    }
  }

  bool nearEdit(DesignNetId net, Rect bounds, uint64_t layer) const
  {
    for (auto it = index.qbegin(bgi::intersects(box(bounds))); it != index.qend(); ++it) {
      const auto& c = contacts[it->second];
      if (c.edited && c.after && c.net != net && c.metal.layer == layer)
        return true;
    }
    return false;
  }

  void compare(const Contact& a, bool except_pg)
  {
    const auto r = a.metal.bounds;
    for (auto it = index.qbegin(bgi::intersects(box(r))); it != index.qend(); ++it) {
      const auto& b = contacts[it->second];
      if (a.metal.layer != b.metal.layer || (except_pg && b.power))
        continue;
      if (a.net != b.net) {
        if (a.after && b.after && (a.edited || b.edited))
          throw std::invalid_argument("Route would short another net or touch a blockage or unconnected pin");
        continue;
      }
      if (!affected.contains(a.net.packed()) || a.node == b.node)
        continue;
      if (a.metal.polygon || b.metal.polygon) {
        if (a.edited || b.edited)
          throw std::invalid_argument("Cannot validate a polygon contact");
        continue;
      }
      const auto s = b.metal.bounds;
      if (std::max(r.ll_x, s.ll_x) == std::min(r.ur_x, s.ur_x) && std::max(r.ll_y, s.ll_y) == std::min(r.ur_y, s.ur_y))
        continue;
      if (a.before && b.before)
        before.join(a.node, b.node);
      if (a.after && b.after)
        after.join(a.node, b.node);
    }
  }

  void add(Contact c)
  {
    compare(c, false);
    index.insert({box(c.metal.bounds), contacts.size()});
    contacts.push_back(c);
  }

  void verify()
  {
    std::unordered_map<size_t, size_t> roots;
    for (auto n : anchors) {
      const auto final = after.root(n);
      if (roots.try_emplace(before.root(n), final).first->second != final)
        throw std::invalid_argument("Route would disconnect wires, vias or pins on the same net");
    }
  }
};
}  // namespace

void validate(const PhysicalDesignService& physical, const Changes& changes)
{
  if (changes.empty())
    return;
  const auto& storage = physical.design().routingStorage();
  Circuit circuit;
  // Classify the whole batch first. An added path may precede the old
  // bridge in the change map and must still join the final circuit.
  for (const auto& [_, change] : changes)
    if (!change.before.empty())
      circuit.affected.insert(change.net.packed());
  std::unordered_set<uint64_t> edited;
  for (const auto& [_, change] : changes) {
    const auto net = change.net;
    const auto use = physical.design().netlistStorage().net(net).use;
    const auto power = use == DesignSignalUse::kPower || use == DesignSignalUse::kGround;
    std::vector<size_t> placements;
    auto node = [&](Footprint metal) {
      while (placements.size() <= metal.placement)
        placements.push_back(circuit.node(!change.before.empty() && change.after));
      return placements[metal.placement];
    };
    for (auto metal : change.before)
      circuit.add({net, metal, node(metal), true, false, true, power});
    if (change.after) {
      edited.insert(change.after.packed());
      visit_metal(storage, physical, change.after, [&](Footprint metal) {
        requireInsideDie(physical, metal.bounds);
        circuit.add({net, metal, node(metal), false, true, true, power});
      });
    }
  }
  for (auto wire : storage.wiresInNetOrder()) {
    const auto net = storage.wire(wire).net;
    const bool affected = circuit.affected.contains(net.packed());
    storage.forEachShapeId(wire, [&](ShapeHandle id) {
      if (edited.contains(id.packed()))
        return;
      if (!affected && circuit.index.qbegin(bgi::intersects(box(storage.shapeBoundingBox(id)))) == circuit.index.qend())
        return;
      const auto shape = storage.shape(id);
      if (std::holds_alternative<DesignRoutePoint>(shape.geometry))
        return;
      if (!affected) {
        // A different net is only relevant to a possible final short.
        // Do not reject a diagonal or polygonal route on an unrelated layer.
        if (std::holds_alternative<DesignRouteVia>(shape.geometry)) {
          bool near = false;
          if (!storage.forEachViaLayerBounds(id, [&](TechLayerId layer, Rect bounds) {
                near |= circuit.nearEdit(net, bounds, layer.packed());
              }, true)) throw std::invalid_argument("Missing via geometry");
          if (!near) return;
        } else if (!circuit.nearEdit(net, storage.shapeBoundingBox(id), shape.layer.packed())) {
          return;
        }
      }
      size_t n = 0, placement = SIZE_MAX;
      visit_metal(storage, physical, id, [&](Footprint metal) {
        if (affected) {
          if (placement != metal.placement) {
            placement = metal.placement;
            n = circuit.node(true);
          }
          circuit.add({net, metal, n, true, true, false, false});
        } else {
          circuit.check(net, metal);
        }
      });
    });
  }
  checkFixed(physical, circuit);
  circuit.verify();
}
}  // namespace eccdb::route_edit

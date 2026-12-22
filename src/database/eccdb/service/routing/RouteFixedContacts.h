// SPDX-License-Identifier: MulanPSL-2.0
#pragma once

#include "routing/RouteContacts.h"

namespace eccdb::route_contacts {
template <class Contacts>
void checkFixed(const PhysicalDesignService& physical, Contacts& contacts)
{
  const auto& design = physical.design();
  DesignNetId owner;
  bool except_pg = false;
  // The faces of one fixed via share a contact node, while separate
  // placements of the same master must remain independent.
  size_t next_via = 0;
  size_t via_placement = 0;
  const PhysicalGeometryVisitor visitor{
      .rectangle = [&](const auto& r) { contacts.check(owner, {r.layer.packed(), r.rectangle, false, via_placement}, {}, except_pg); },
      .polygon = [&](const auto& p) { contacts.check(owner, {p.layer.packed(), pointBounds(p.points), true, via_placement}, {}, except_pg); },
      .via = [&](const PhysicalViaPlacement& via) {
        via_placement = ++next_via;
        if (via.tech_via) physical.forEachTechViaGeometry(via.tech_via, via.origin, via.orientation, visitor);
        else physical.forEachDesignViaGeometry(via.design_via, via.origin, via.orientation, visitor);
        via_placement = 0;
      }};
  physical.forEachRoutingBlockage([&](auto id, const auto& b) {
    except_pg = b.flags & DesignBlockageFlag::kExceptPgNet;
    physical.forEachRoutingBlockageGeometry(id, visitor);
  });
  except_pg = false;
  physical.forEachInstance([&](auto id, const auto&, auto terms) {
    if (!physical.isPlaced(id))
      return;
    owner = {};
    physical.forEachPlacedMasterObstructionGeometry(id, visitor);
    for (auto term : terms) {
      const auto& pin = physical.instanceTerm(term);
      // SPECIALNETS ( * VDD ) selectors are intentionally kept lazy in ECCDB.
      owner = design.netlistStorage().specialNetForInstanceTerm(term);
      if (!owner)
        owner = pin.net;
      physical.forEachPlacedInstancePinGeometry(term, visitor);
    }
  });
  physical.forEachBlockTerm([&](auto id, const auto& term) {
    owner = term.special_net ? term.special_net : term.net;
    physical.forEachBlockPin(id, [&](auto pin, const auto& b) {
      if (b.placement_status != DesignPlacementStatus::kUnplaced)
        physical.forEachBlockPinGeometry(pin, visitor);
    });
  });
  physical.forEachSpecialNet([&](auto net, const auto&) {
    owner = net;
    for (const auto& record : design.routingStorage().netShapes(net)) {
      std::visit(
          [&](const auto& shape) {
            if constexpr (requires { shape.rectangle; })
              contacts.check(net, {shape.layer.packed(), shape.rectangle});
            else if constexpr (requires { shape.points; })
              contacts.check(net, {shape.layer.packed(), pointBounds(shape.points), true});
            else
              for (auto origin : shape.origins)
                visitor.via({shape.tech_via, shape.design_via, origin, shape.orientation});
          },
          record.shape);
    }
  });
  owner = {};
  for (auto id : design.fillStorage().fills()) {
    const auto& fill = design.fillStorage().fill(id);
    for (auto r : fill.geometry.rects)
      contacts.check({}, {fill.layer.packed(), r});
    for (const auto& p : fill.geometry.polygons)
      contacts.check({}, {fill.layer.packed(), p.bounds(), true});
    for (auto origin : fill.origins)
      visitor.via({fill.tech_via, fill.design_via, origin});
  }
}
}  // namespace eccdb::route_contacts

// SPDX-License-Identifier: MulanPSL-2.0

#include <algorithm>
#include <stdexcept>
#include <unordered_set>

#include "connectivity/ConnectivityService.h"
#include "design/DesignStore.h"
#include "design/floorplan/model/DefFloorplanComponents.h"
#include "routing/RoutingService.h"

namespace eccdb {
namespace {

template <typename Id>
auto orderedIds(std::span<const Id> values) -> std::vector<Id>
{
  std::vector<Id> ids(values.begin(), values.end());
  std::ranges::sort(ids, {}, &Id::packed);
  if (std::adjacent_find(ids.begin(), ids.end()) != ids.end()) {
    throw std::invalid_argument("duplicate retirement target");
  }
  return ids;
}

bool supply(DesignSignalUse use)
{
  return use == DesignSignalUse::kPower || use == DesignSignalUse::kGround;
}

}  // namespace

void ConnectivityService::retireInstancesAndNets(std::span<const DesignInstanceId> instances, std::span<const DesignNetId> nets,
                                                 std::span<const RoutedNetResult> routes)
{
  const auto write = _context.writeGuard();
  auto& store = design();
  auto& graph = store.netlistStorage();
  auto& access = store.pinAccessStorage();
  auto& registry = store.designRegistry();
  const auto cells = orderedIds(instances);
  const auto removed = orderedIds(nets);
  const auto retiring = [&](DesignNetId net) { return std::ranges::binary_search(removed, net.packed(), {}, &DesignNetId::packed); };
  std::vector<DesignNetId> affected = removed;
  for (const auto& route : routes) {
    if (!graph.contains(route.net) || graph.isSpecialNet(route.net) || retiring(route.net)
        || (graph.net(route.net).flags & DesignNetFlag::kUnmodeledRouting) != 0u
        || (route.outcome != RoutedResultOutcome::kClear && route.outcome != RoutedResultOutcome::kReplace)) {
      throw std::invalid_argument("invalid retirement route target or outcome");
    }
    affected.push_back(route.net);
  }
  if (cells.empty() && removed.empty()) {
    if (!routes.empty()) {
      static_cast<void>(RoutingService(_context).commitRoutedResults(routes));
    }
    return;
  }
  // DEF PINPROPERTIES refers to the owning component by name rather
  // than by registry component. Reject any reference that would dangle.
  if (const auto* def = store.floorplanStorage().defExtensions(); def && !cells.empty()) {
    for (const auto& property : def->pin_properties) {
      const auto owner = graph.findInstance(property.instance);
      if (owner && std::ranges::binary_search(cells, owner.packed(), {}, &DesignInstanceId::packed)) {
        throw std::invalid_argument("retirement would orphan DEF pin properties");
      }
    }
  }
  std::unordered_set<uint64_t> signal_terms;
  std::unordered_set<uint64_t> supply_terms;
  for (const auto cell : cells) {
    if (!graph.contains(cell)) {
      throw std::invalid_argument("stale retirement instance");
    }
    const auto& data = graph.instance(cell);
    if (data.placement_status == DesignPlacementStatus::kFixed || data.placement_status == DesignPlacementStatus::kCover
        || (data.flags & ~DesignInstanceFlag::kDefNameEscapes) != 0u || registry.registry().all_of<DesignObjectProperties>(cell.entity())
        || data.region || !data.region_bounds.empty() || !store.constraintStorage().instanceConstraints(cell).empty()) {
      throw std::invalid_argument("retirement would remove a constrained instance");
    }
    for (const auto pin : graph.instanceTerms(cell)) {
      const auto& item = graph.instanceTerm(pin);
      if (item.instance != cell || registry.registry().all_of<DesignObjectProperties>(pin.entity())) {
        throw std::invalid_argument("retirement instance has a foreign terminal");
      }
      if (item.net && (!retiring(item.net) || !signal_terms.insert(pin.packed()).second)) {
        throw std::invalid_argument("retirement instance still owns a live signal terminal");
      }
      if (const auto net = graph.specialNetForInstanceTerm(pin)) {
        if (!graph.contains(net) || !graph.isSpecialNet(net) || !supply(graph.net(net).use)
            || (graph.net(net).flags & (DesignNetFlag::kMustJoin | DesignNetFlag::kUnmodeledRouting)) != 0u
            || (item.special_net && !supply_terms.insert(pin.packed()).second)) {
          throw std::invalid_argument("retirement would detach a protected special net terminal");
        }
        affected.push_back(net);
      }
    }
  }
  for (const auto net : removed) {
    if (!graph.contains(net) || graph.isSpecialNet(net) || supply(graph.net(net).use) || graph.net(net).flags != 0u || graph.netOptions(net)
        || graph.netAliases(net) || registry.registry().all_of<DesignObjectProperties>(net.entity())
        || graph.findSpecialNet(graph.net(net).name) || !graph.blockTerms(net).empty() || graph.specialNetWildcard(net)
        || !store.routingStorage().wireIds(net).empty() || !store.routingStorage().netShapes(net).empty()
        || !store.guideStorage().guides(net).empty() || !store.guideStorage().trackAssignments(net).empty()) {
      throw std::invalid_argument("retirement would remove a stale, protected, or routed net");
    }
    for (const auto pin : graph.instanceTerms(net)) {
      if (!signal_terms.erase(pin.packed()) || graph.instanceTerm(pin).net != net) {
        throw std::invalid_argument("retirement net has a live or inconsistent endpoint");
      }
    }
  }
  // Traverse each supply once, even for a large group sharing the same rails.
  std::ranges::sort(affected, {}, &DesignNetId::packed);
  affected.erase(std::unique(affected.begin(), affected.end()), affected.end());
  for (const auto net : affected) {
    if (!supply_terms.empty() && graph.isSpecialNet(net)) {
      for (const auto pin : graph.instanceTerms(net)) {
        if (graph.instanceTerm(pin).special_net != net) {
          throw std::invalid_argument("inconsistent retirement supply endpoint");
        }
        supply_terms.erase(pin.packed());
      }
    }
  }
  if (!signal_terms.empty() || !supply_terms.empty()) {
    throw std::invalid_argument("retirement terminal has no matching net membership");
  }
  // The routing service stages every replacement before publishing. Keep
  // validation and the final non-allocating retirement under this write lock.
  const DatabaseChange change{
      .domains = DatabaseChangeDomain::kInstances | DatabaseChangeDomain::kConnectivity | DatabaseChangeDomain::kGeometry
                 | DatabaseChangeDomain::kPinAccess | (routes.empty() ? DatabaseChangeDomain::kNone : DatabaseChangeDomain::kRouting),
      .instances = cells,
      .nets = affected,
  };
  if (routes.empty()) {
    _context.notifyBefore(change);
  } else {
    static_cast<void>(RoutingService(_context).commitRoutedResultsImpl(
        routes.size(),
        [&](const RoutingService::RoutedResultSink& emit) {
          for (const auto& route : routes)
            emit(route);
        },
        &change));
  }
  const auto commit = [&]() noexcept {
    for (const auto cell : cells) {
      for (const auto pin : graph.instanceTerms(cell)) {
        static_cast<void>(access.clearPreferredInstancePinAccess(pin));
        graph.disconnect(pin);
      }
      static_cast<void>(access.clearInstancePinAccessGroup(cell));
      // All terms, memberships and constraint references were validated above.
      graph.destroyDetachedInstance(cell, graph.instanceTerms(cell));
    }
    for (const auto net : removed) {
      graph.destroyDetachedNet(net);
    }
    registry.markGeometryChanged();
    _context.notifyAfter(change);
  };
  commit();
}

}  // namespace eccdb

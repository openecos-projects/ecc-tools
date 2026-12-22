// SPDX-License-Identifier: MulanPSL-2.0

#pragma once

#include <algorithm>
#include <map>
#include <span>
#include <utility>

#include "CtsWritebackMetal.h"
#include "adapter/fast_sta/state/FastSTATypes.hh"
#include "service/routing/RoutingService.h"
#include "storage/tech/TechStore.h"
#include "wire/ClockWireTechnology.hh"

namespace eccdb::adapter::icts::detail {

class WritebackRoutes
{
 public:
  WritebackRoutes(DatabaseContext& context, const ::icts::ClockWireTechnology* technology) : _context(context), _technology(technology) {}

  auto stage(DesignNetId net, const std::string& name, std::span<const ::icts::FastStaParasiticNetFact> routes) -> bool
  {
    if (!_technology)
      return false;
    const auto route = std::ranges::find(routes, name, &::icts::FastStaParasiticNetFact::net_name);
    if (route == routes.end() || route->edges.empty())
      return false;
    // Multiple clocks can share a FastSTA context. Only the physical route is
    // written once, even if its per-clock electrical measurements differ.
    if (std::any_of(route + 1, routes.end(), [&](const auto& fact) { return fact.net_name == name && !sameRoute(*route, fact); }))
      return false;
    const auto& netlist = _context.design().netlistStorage();
    const auto special = netlist.findSpecialNet(name);
    const PhysicalDesignService physical(_context);
    if (!special || _technology->dbu_per_um <= 0 || _technology->dbu_per_um != physical.databaseUnitsPerMicron())
      return false;
    // This adapter emits default-width NET segments. NDR widths and
    // clearances cannot be inferred from the clock technology stack.
    const auto& target = netlist.net(net);
    if (target.non_default_rule || target.design_non_default_rule)
      return false;
    if (_layers.empty()) {
      physical.forEachRoutingLayer(
          [&](auto id, auto, auto, const auto&, const auto&) { _layers.emplace(physical.layerInfo(TechLayerId{id.entity()}).name, id); });
    }
    Branch branch{net, special, {}};
    for (const auto& edge : route->edges) {
      if (edge.source_node_index >= route->nodes.size() || edge.target_node_index >= route->nodes.size())
        return false;
      const auto& a = route->nodes[edge.source_node_index];
      const auto& b = route->nodes[edge.target_node_index];
      auto [low, high] = std::minmax(a.routing_layer, b.routing_layer);
      if (low < 0 || static_cast<size_t>(high) >= _technology->layers.size())
        return false;
      auto bottom = _layers.find(_technology->layers[low].name);
      auto top = _layers.find(_technology->layers[high].name);
      if (bottom == _layers.end() || top == _layers.end()
          || physical.routingLayer(bottom->second).width != _technology->layers[low].width_dbu
          || physical.routingLayer(top->second).width != _technology->layers[high].width_dbu)
        return false;
      const Point p{a.location.x_dbu, a.location.y_dbu}, q{b.location.x_dbu, b.location.y_dbu};
      if (low == high) {
        if ((p.x == q.x) == (p.y == q.y))
          return false;
        branch.shapes.push_back(
            {.layer = bottom->second, .geometry = DesignRouteSegment{.begin = {.position = p}, .end = {.position = q}}});
        continue;
      }
      if (high != low + 1 || p != q || static_cast<size_t>(low) >= _technology->vias.size() || !_technology->vias[low])
        return false;
      const auto& via = _technology->vias[low]->name;
      const auto tech = physical.tech().viaMasterStorage().findViaMaster(via);
      // queryClockWireTechnology builds its via choices from LEF.
      const auto local = tech ? DesignViaId{} : RoutingService(_context).findVia(via);
      if (!tech && !local)
        return false;
      const auto pair = physical.routingViaLayers(tech, local);
      if (pair.bottom != bottom->second || pair.top != top->second)
        return false;
      branch.shapes.push_back(
          {.layer = top->second,
           .geometry
           = DesignRouteVia{.origin = {.position = p}, .via = {.tech_via = tech, .design_via = local}, .exit_layer = bottom->second}});
    }
    _branches.push_back(std::move(branch));
    return true;
  }

  // Returned shape spans borrow _branches until the caller commits the
  // routing and retirement transaction. Keep this plan alive until then.
  [[nodiscard]] auto validateAndPrepare(std::string& failed,
                                        std::span<const DesignInstanceId> retired = {}) & -> std::vector<RoutedNetResult>
  {
    if (_branches.empty())
      return {};
    const PhysicalDesignService physical(_context);
    ClockMetal metal(physical, failed);
    for (const auto& layer : _technology->layers) {
      const auto it = _layers.find(layer.name);
      if (it != _layers.end())
        metal.setSpacing(it->second, std::max(layer.spacing_dbu.value_or(0), physical.routingSpacing(it->second, layer.width_dbu)));
    }
    std::vector<RoutedNetResult> updates;
    for (const auto& branch : _branches) {
      metal.stage(branch.net, branch.trunk, branch.shapes);
      updates.push_back({.net = branch.net, .outcome = RoutedResultOutcome::kReplace, .shapes = branch.shapes});
    }
    metal.validate(retired);
    return updates;
  }

 private:
  static auto sameRoute(const ::icts::FastStaParasiticNetFact& a, const ::icts::FastStaParasiticNetFact& b) -> bool
  {
    return a.driver_pin_name == b.driver_pin_name && a.load_pin_names == b.load_pin_names
           && std::ranges::equal(a.nodes, b.nodes,
                                 [](const auto& x, const auto& y) {
                                   return x.location == y.location && x.routing_layer == y.routing_layer
                                          && x.terminal_pin_names == y.terminal_pin_names;
                                 })
           && std::ranges::equal(a.edges, b.edges, [](const auto& x, const auto& y) {
                return x.source_node_index == y.source_node_index && x.target_node_index == y.target_node_index;
              });
  }

  struct Branch
  {
    DesignNetId net;
    DesignNetId trunk;
    std::vector<DesignRouteShape> shapes;
  };
  DatabaseContext& _context;
  const ::icts::ClockWireTechnology* _technology;
  std::map<std::string, TechRoutingLayerId> _layers;
  std::vector<Branch> _branches;
};

}  // namespace eccdb::adapter::icts::detail

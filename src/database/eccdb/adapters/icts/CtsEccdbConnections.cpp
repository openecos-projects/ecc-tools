// SPDX-License-Identifier: MulanPSL-2.0
#include "CtsEccdbAdapter.hh"

#include <algorithm>
#include <ranges>
#include <unordered_set>

#include "CtsEccdbEndpointDetail.h"
#include "context/DatabaseContext.h"
#include "design/DesignStore.h"
#include "geometry/PhysicalDesignService.h"

namespace eccdb::adapter::icts {
namespace {

// These queries also run under a read freeze and a writeback transaction.
// Use the const overload without taking an incompatible nested guard.
auto netlistOf(const DatabaseContext& context) -> const DesignNetlistStorage&
{
  const auto& design = context.design();
  return design.netlistStorage();
}

auto supply(DesignSignalUse use) -> bool
{
  return use == DesignSignalUse::kPower || use == DesignSignalUse::kGround;
}

struct RoutingFacts
{
  bool present = false;
  bool routed = false;
  bool trunk = false;
  bool protected_route = false;
};

// Geometry outside ordinary wire records also constrains pin access, even
// when the import retained only a marker for unsupported physical routing.
auto hasLooseRouting(const DesignStore& design, DesignNetId id) -> bool
{
  return id && (!design.routingStorage().netShapes(id).empty() || (design.netlistStorage().net(id).flags & DesignNetFlag::kUnmodeledRouting));
}

auto routingFacts(const DesignStore& design, const std::string& name) -> RoutingFacts
{
  const auto& nets = design.netlistStorage();
  const auto& routes = design.routingStorage();
  const auto regular = nets.findRegularNet(name);
  const auto special = nets.findSpecialNet(name);
  const bool special_wire = special && !routes.wireIds(special).empty();
  const bool loose = hasLooseRouting(design, special) || hasLooseRouting(design, regular);
  const bool trunk = regular && special_wire && !supply(nets.net(regular).use) && !supply(nets.net(special).use);
  const bool routed = special_wire || loose || (regular && !routes.wireIds(regular).empty());
  // A non-PG special wire is an immutable trunk. Only ordinary ROUTED
  // branches can be replaced; unmodeled geometry always vetoes an edit.
  const bool blocked = !trunk ? routed : loose || std::ranges::any_of(routes.wireIds(regular), [&](DesignWireId wire) {
    return routes.wire(wire).status != DesignWireStatus::kRouted;
  });
  return {.present = static_cast<bool>(regular), .routed = routed, .trunk = trunk, .protected_route = blocked};
}

}  // namespace

auto CtsEccdbAdapter::hasSignalTrunk(const std::string& name) const -> bool
{
  return isDesignReady() && routingFacts(_context->design(), name).trunk;
}

auto CtsEccdbAdapter::isPreexistingRoutedNet(const std::string& name) const -> bool
{
  return !isDesignReady() || name.empty() || routingFacts(_context->design(), name).protected_route;
}

auto CtsEccdbAdapter::hasPreexistingNetRouting(const std::string& name) const -> bool
{
  if (!isDesignReady()) {
    return true;
  }
  const auto facts = routingFacts(_context->design(), name);
  return !facts.present || facts.routed;
}

auto CtsEccdbAdapter::hasPreexistingClockEditName(const std::string& instance, const std::string& net) const -> bool
{
  if (!isDesignReady()) {
    return false;
  }
  const auto& store = netlistOf(*_context);
  return (!instance.empty() && store.findInstance(instance)) || (!net.empty() && store.findNet(net));
}

auto CtsEccdbAdapter::clockInstanceConnections(const std::string& instance) const -> std::optional<::icts::ClockInstanceConnections>
{
  if (!isDesignReady()) {
    return std::nullopt;
  }
  const auto& design = _context->design();
  const auto& store = design.netlistStorage();
  const auto id = store.findInstance(instance);
  if (!id) {
    return std::nullopt;
  }
  const PhysicalDesignService physical{*_context};
  const auto& data = store.instance(id);
  ::icts::ClockInstanceConnections result{.master = physical.master(data.master).name,
                                          .origin = {data.origin.x, data.origin.y},
                                          .placed = data.placement_status == DesignPlacementStatus::kPlaced, .pins = {}};
  result.pins.reserve(store.instanceTerms(id).size());
  for (const auto term_id : store.instanceTerms(id)) {
    const auto& term = store.instanceTerm(term_id);
    const auto linked = [&](DesignNetId net) {
      const auto members = store.instanceTerms(net);
      return std::ranges::find(members, term_id) != members.end();
    };
    if ((term.net && !linked(term.net)) || (term.special_net && !linked(term.special_net))) {
      return std::nullopt;
    }
    auto& pin = result.pins.emplace_back();
    pin.name = physical.masterTerm(term.master_term).name;
    if (term.net) {
      pin.net = store.net(term.net).name;
      const auto routing = routingFacts(design, pin.net);
      pin.routed = routing.routed;
      pin.non_pg_special = routing.trunk;
    }
    // DEF wildcard power connections are effective links even when there is
    // no explicit term in the reverse membership of the special net.
    if (const auto special = store.specialNetForInstanceTerm(term_id)) {
      pin.special_net = store.net(special).name;
      pin.special_routed = !design.routingStorage().wireIds(special).empty() || hasLooseRouting(design, special);
      pin.non_pg_special |= !supply(store.net(special).use);
    }
  }
  return result;
}

auto CtsEccdbAdapter::countClockNetDrivers(const std::string& name) const -> std::size_t
{
  if (!isDesignReady()) {
    return 0U;
  }
  const auto& store = netlistOf(*_context);
  const auto net = store.findRegularNet(name);
  if (!net) {
    return 0U;
  }
  const PhysicalDesignService physical{*_context};
  // For edit authority, count only strict outputs and primary inputs.
  // The graph's fallback driver for a floating net cannot authorize edits.
  const auto outputs = std::ranges::count_if(store.instanceTerms(net), [&](auto id) {
    return physical.masterTerm(store.instanceTerm(id).master_term).direction == LibraryMasterTermDirection::kOutput;
  });
  const auto inputs = std::ranges::count_if(store.blockTerms(net), [&](auto id) {
    return store.blockTerm(id).direction == DesignBlockTermDirection::kInput;
  });
  return static_cast<std::size_t>(outputs + inputs);
}

auto CtsEccdbAdapter::clockNetPinNames(const std::string& name) const -> std::optional<std::vector<std::string>>
{
  if (!isDesignReady()) {
    return std::nullopt;
  }
  const auto& store = netlistOf(*_context);
  const auto net = store.findRegularNet(name);
  if (!net) {
    return std::nullopt;
  }
  const PhysicalDesignService physical{*_context};
  std::vector<std::string> result;
  result.reserve(store.instanceTerms(net).size() + store.blockTerms(net).size());
  for (const auto id : store.instanceTerms(net)) {
    const auto& pin = store.instanceTerm(id);
    result.push_back(store.instance(pin.instance).name + "/" + physical.masterTerm(pin.master_term).name);
  }
  for (const auto id : store.blockTerms(net)) {
    result.push_back(store.blockTerm(id).name);
  }
  // The CTS model joins pins by full name. Check every hierarchy split,
  // including matches on other nets, before using this list to authorize
  // topology edits. A top-level port may itself contain a slash.
  std::unordered_set<std::string_view> seen;
  seen.reserve(result.size());
  for (const std::string_view full : result) {
    if (full.empty() || !seen.insert(full).second) {
      return std::nullopt;
    }
    bool matched = static_cast<bool>(store.findBlockTerm(full));
    for (auto split = full.find('/'); split != std::string_view::npos; split = full.find('/', split + 1U)) {
      const auto owner = store.findInstance(full.substr(0U, split));
      if (owner && store.findInstanceTerm(owner, full.substr(split + 1U))) {
        if (matched) {
          return std::nullopt;
        }
        matched = true;
      }
    }
    if (!matched) {
      return std::nullopt;
    }
  }
  return result;
}

auto CtsEccdbAdapter::clockInputConnections(const std::string& instance, const std::string& port) const
    -> std::optional<::icts::ClockInputConnections>
{
  if (!isDesignReady()) {
    return std::nullopt;
  }
  const auto& store = netlistOf(*_context);
  const auto inst = store.findInstance(instance);
  if (!inst) {
    return std::nullopt;
  }
  const auto input = store.findInstanceTerm(inst, port);
  if (!input || !store.instanceTerm(input).net) {
    return std::nullopt;
  }
  const auto net = store.instanceTerm(input).net;
  const auto& name = store.net(net).name;
  if (countClockNetDrivers(name) != 1U) {
    return std::nullopt;
  }
  const PhysicalDesignService physical{*_context};
  const auto location = [&](DesignInstanceTermId term) {
    return detail::averageInstancePinLocationLikeIdb(physical, term, store.instance(store.instanceTerm(term).instance).origin);
  };
  const auto at = location(input);
  ::icts::ClockInputConnections result;
  result.driver.net_name = name;
  result.driver.original_input_location = {at.x, at.y};
  DesignInstanceTermId driver;
  for (const auto id : store.instanceTerms(net)) {
    const auto& pin = store.instanceTerm(id);
    const auto& term = physical.masterTerm(pin.master_term);
    if (term.direction == LibraryMasterTermDirection::kOutput || term.direction == LibraryMasterTermDirection::kOutputTriState) {
      driver = id;
      break;
    }
  }
  // Accumulate other loads in DEF port order, then in instance-pin order.
  for (const auto id : store.blockTerms(net)) {
    const auto& term = store.blockTerm(id);
    const auto pos = detail::averageBlockPinLocation(physical, id, Point{});
    if (!driver && term.direction == DesignBlockTermDirection::kInput) {
      result.driver.driver_port = term.name;
      result.driver.driver_location = {pos.x, pos.y};
      result.driver.top_level = true;
    } else {
      result.other_loads.push_back({{}, term.name, {pos.x, pos.y}});
    }
  }
  for (const auto id : store.instanceTerms(net)) {
    const auto& pin = store.instanceTerm(id);
    const auto& master = physical.master(store.instance(pin.instance).master);
    const auto& terminal = physical.masterTerm(pin.master_term);
    const auto pos = location(id);
    if (id == driver) {
      result.driver.driver_master = master.name;
      result.driver.driver_port = terminal.name;
      result.driver.driver_location = {pos.x, pos.y};
    } else if (id != input) {
      result.other_loads.push_back({master.name, terminal.name, {pos.x, pos.y}});
    }
  }
  return result;
}

}  // namespace eccdb::adapter::icts

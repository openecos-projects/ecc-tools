// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences; Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

#include "geometry/PhysicalDesignService.h"

#include "design/DesignStore.h"
#include "library/LibraryStore.h"
#include "tech/TechStore.h"

#include <stdexcept>

namespace eccdb {

void PhysicalDesignService::forEachRegularNet(const NetVisitor& visitor) const
{
  if (!visitor) {
    return;
  }
  _design.netlistStorage().forEachRegularNet(visitor);
}

void PhysicalDesignService::forEachSpecialNet(const NetVisitor& visitor) const
{
  if (!visitor) {
    return;
  }
  _design.netlistStorage().forEachSpecialNet(visitor);
}

std::span<const LibraryMasterPortId> PhysicalDesignService::masterPorts(LibraryMasterTermId term) const
{
  return _library.masterTermStorage().masterTerm(term).ports;
}

std::span<const DesignBlockPinId> PhysicalDesignService::blockPins(DesignBlockTermId term) const
{
  return _design.netlistStorage().blockPins(term);
}

void PhysicalDesignService::forEachBlockPin(DesignBlockTermId term, const BlockPinVisitor& visitor) const
{
  if (!visitor) {
    return;
  }
  _design.netlistStorage().forEachBlockPin(term, visitor);
}

void PhysicalDesignService::forEachNetPin(DesignNetId net, const PhysicalNetPinVisitor& visitor) const
{
  const auto& design_registry = _design.designRegistry().registry();
  const auto& netlist = _design.netlistStorage();
  if (visitor.instance_pin) {
    const auto& terms = _library.masterTermStorage();
    netlist.forEachConnectedInstanceTerm(net, [&](const auto pin_id) {
      const auto& pin = netlist.instanceTerm(pin_id);
      if (terms.contains(pin.master_term)) {
        visitor.instance_pin(pin_id, pin, netlist.instance(pin.instance), terms.masterTerm(pin.master_term));
      }
    });
  }
  if (visitor.io_pin) {
    if (const auto* connections = design_registry.try_get<const DesignNetBlockTerms>(net.entity()); connections != nullptr) {
      const auto* terms = design_registry.storage<DesignBlockTerm>();
      for (const auto pin_id : connections->values) {
        visitor.io_pin(pin_id, terms->get(pin_id.entity()));
      }
    }
  }
}

PhysicalNdrReference PhysicalDesignService::nonDefaultRule(DesignNetId net) const
{
  const auto& value = _design.netlistStorage().net(net);
  return PhysicalNdrReference{.tech_rule = value.non_default_rule, .design_rule = value.design_non_default_rule};
}

std::string_view PhysicalDesignService::viaName(TechViaMasterId tech_via, DesignViaId design_via) const
{
  if (static_cast<bool>(tech_via) == static_cast<bool>(design_via)) {
    throw std::invalid_argument("routing VIA requires exactly one technology or design VIA definition");
  }
  if (tech_via) {
    return _tech.viaMasterStorage().viaMaster(tech_via).name;
  }
  return _design.routingStorage().via(design_via).name;
}

PhysicalRoutingViaLayers PhysicalDesignService::routingViaLayers(TechViaMasterId tech_via, DesignViaId design_via) const
{
  if (static_cast<bool>(tech_via) == static_cast<bool>(design_via)) {
    throw std::invalid_argument("routing VIA requires exactly one technology or design VIA definition");
  }

  const auto order = [this](TechRoutingLayerId first, TechRoutingLayerId second) {
    const auto& registry = _tech.techRegistry().registry();
    if (!first || !second || first == second || !registry.valid(first.entity()) || !registry.valid(second.entity())
        || !registry.all_of<TechRoutingLayer>(first.entity()) || !registry.all_of<TechRoutingLayer>(second.entity())) {
      throw std::invalid_argument("routing VIA does not connect two distinct routing layers");
    }
    const auto first_layer = TechLayerId{first.entity()};
    const auto second_layer = TechLayerId{second.entity()};
    if (_tech.isBelow(first_layer, second_layer)) {
      return PhysicalRoutingViaLayers{.bottom = first, .top = second};
    }
    if (_tech.isBelow(second_layer, first_layer)) {
      return PhysicalRoutingViaLayers{.bottom = second, .top = first};
    }
    throw std::invalid_argument("routing VIA layers do not have a technology-stack order");
  };

  const auto& routing = _design.routingStorage();
  if (tech_via) {
    static_cast<void>(_tech.viaMasterStorage().geometry(tech_via));
  } else {
    static_cast<void>(routing.via(design_via));
  }
  const auto layers = routing.viaRoutingLayers(tech_via, design_via);
  if (!layers) {
    throw std::invalid_argument(tech_via ? "technology VIA does not have routing layers on both sides"
                                        : "fixed design VIA does not have geometry on exactly two routing layers");
  }
  return order((*layers)[0], (*layers)[1]);
}

void PhysicalDesignService::forEachTechVia(const TechViaVisitor& visitor) const
{
  if (!visitor) {
    return;
  }
  const auto view = _tech.techRegistry().registry().view<const TechViaMaster, const TechViaGeometry>();
  view.each([&visitor](const auto entity, const TechViaMaster& via, const TechViaGeometry& geometry) {
    visitor(TechViaMasterId{entity}, via, geometry);
  });
}

void PhysicalDesignService::forEachTechViaRuleGenerate(const TechViaRuleGenerateVisitor& visitor) const
{
  if (!visitor) {
    return;
  }
  const auto view = _tech.techRegistry().registry().view<const TechViaRuleGenerate, const TechViaRuleGenerateBottomLayer,
                                                         const TechViaRuleGenerateCutLayer, const TechViaRuleGenerateTopLayer>();
  view.each([&visitor](const auto entity, const TechViaRuleGenerate& rule, const TechViaRuleGenerateBottomLayer& bottom,
                       const TechViaRuleGenerateCutLayer& cut, const TechViaRuleGenerateTopLayer& top) {
    visitor(TechViaRuleGenerateId{entity}, rule, bottom, cut, top);
  });
}

void PhysicalDesignService::forEachDesignVia(const DesignViaVisitor& visitor) const
{
  if (!visitor) {
    return;
  }
  const auto view = _design.designRegistry().registry().view<const DesignVia>();
  view.each([&visitor](const auto entity, const DesignVia& via) {
    visitor(DesignViaId{entity}, via);
  });
}

}  // namespace eccdb

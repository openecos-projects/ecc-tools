// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences;
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

#include <algorithm>
#include <stdexcept>

#include "design/DesignStore.h"
#include "design/geometry/DesignGeometryComponents.h"
#include "geometry/GeometryRegistry.h"
#include "geometry/PhysicalDesignService.h"
#include "library/LibraryStore.h"
#include "tech/TechStore.h"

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

DesignNetId PhysicalDesignService::findRegularNet(std::string_view name) const
{
  return _design.netlistStorage().findRegularNet(name);
}

DesignInstanceId PhysicalDesignService::findInstance(std::string_view name) const
{
  return _design.netlistStorage().findInstance(name);
}

DesignInstancePinId PhysicalDesignService::findInstancePin(DesignInstanceId instance, std::string_view master_term_name) const
{
  return _design.netlistStorage().findInstancePin(instance, master_term_name);
}

DesignInstanceTermId PhysicalDesignService::findInstanceTerm(DesignInstanceId instance, std::string_view master_term_name) const
{
  return _design.netlistStorage().findInstanceTerm(instance, master_term_name);
}

const DesignInstanceTerm* PhysicalDesignService::findInstanceTermData(DesignInstanceId instance, std::string_view master_term_name) const
{
  return _design.netlistStorage().findInstanceTermData(instance, master_term_name);
}

DesignIoPinId PhysicalDesignService::findIoPin(std::string_view name) const
{
  return _design.netlistStorage().findIoPin(name);
}

DesignBlockTermId PhysicalDesignService::findBlockTerm(std::string_view name) const
{
  return _design.netlistStorage().findBlockTerm(name);
}

LibraryCellMasterId PhysicalDesignService::findMaster(std::string_view name) const
{
  return _library.cellMasterStorage().findCellMaster(name);
}

LibraryMasterTermId PhysicalDesignService::findMasterTerm(LibraryCellMasterId master, std::string_view name) const
{
  return _library.masterTermStorage().findMasterTerm(master, name);
}

std::span<const LibraryMasterPortId> PhysicalDesignService::masterPorts(LibraryMasterTermId term) const
{
  return _library.masterTermStorage().masterTerm(term).ports;
}

std::span<const LibraryMasterPinId> PhysicalDesignService::masterPins(LibraryMasterTermId term) const
{
  return masterPorts(term);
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
    netlist.forEachConnectedInstancePin(net, [&](const auto pin_id) {
      const auto& pin = netlist.instanceTerm(pin_id);
      if (terms.contains(pin.master_term)) {
        visitor.instance_pin(pin_id, pin, netlist.instance(pin.instance), terms.masterTerm(pin.master_term));
      }
    });
  }
  if (visitor.io_pin) {
    if (const auto* connections = design_registry.try_get<const DesignNetIoPins>(net.entity()); connections != nullptr) {
      const auto* terms = design_registry.storage<DesignIoPin>();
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

bool PhysicalDesignService::netHasJumpers(DesignNetId net) const
{
  return (_design.netlistStorage().net(net).flags & DesignNetFlag::kHasJumpers) != 0u;
}

std::optional<std::string_view> PhysicalDesignService::nonDefaultRuleName(DesignNetId net) const
{
  const auto reference = nonDefaultRule(net);
  if (reference.tech_rule && reference.design_rule) {
    throw std::logic_error("design net references both a technology and design non-default rule");
  }
  if (reference.tech_rule) {
    return _tech.nonDefaultRuleStorage().nonDefaultRule(reference.tech_rule).name;
  }
  if (reference.design_rule) {
    return _design.routingStorage().nonDefaultRule(reference.design_rule).name;
  }
  return std::nullopt;
}

void PhysicalDesignService::forEachNetWire(DesignNetId net, const NetWireVisitor& visitor) const
{
  if (!visitor) {
    return;
  }
  _design.routingStorage().forEachWire(net, visitor);
}

void PhysicalDesignService::forEachNetWireShape(DesignNetId net, const NetWireShapeVisitor& visitor) const
{
  if (!visitor)
    return;
  const auto& storage = _design.routingStorage();
  storage.forEachWire(net, [&](DesignWireId wire_id, const DesignWire& wire) {
    storage.forEachShape(wire_id, [&](DesignRouteShapeId id, const DesignRouteShape& shape, const DesignRouteShapeAttributes* attributes) {
      visitor(wire_id, wire, id, shape, attributes);
    });
  });
}

Rect PhysicalDesignService::routeShapeBounds(DesignRouteShapeId shape) const
{
  return _design.routingStorage().shapeBoundingBox(shape);
}

void PhysicalDesignService::forEachNetGeometry(DesignNetId net, const PhysicalNetGeometryVisitor& visitor) const
{
  const auto* geometry = _design.routingStorage().netGeometry(net);
  if (geometry == nullptr) {
    return;
  }
  const auto& storage = _design.routingStorage();
  const auto& registry = storage.geometryRegistry();
  for (const auto id : geometry->shapes) {
    const auto kind = registry.shape(id).kind;
    if (kind == GeometryShapeKind::kRectangle && visitor.rectangle) {
      const auto& value = registry.get<const DesignGeometryRectangle>(id);
      visitor.rectangle(value);
    } else if (kind == GeometryShapeKind::kPolygon && visitor.polygon) {
      const auto& value = registry.get<const DesignGeometryPolygon>(id);
      visitor.polygon(value);
    } else if (kind == GeometryShapeKind::kNetVia && visitor.via) {
      const auto& value = registry.get<const DesignGeometryNetVia>(id);
      visitor.via(value);
    }
  }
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

  if (tech_via) {
    const auto& geometry = _tech.viaMasterStorage().geometry(tech_via);
    if (geometry.bottom_layer.kind != TechConductorLayerKind::kRouting || geometry.top_layer.kind != TechConductorLayerKind::kRouting) {
      throw std::invalid_argument("technology VIA does not have routing layers on both sides");
    }
    return order(TechRoutingLayerId{geometry.bottom_layer.entity}, TechRoutingLayerId{geometry.top_layer.entity});
  }

  const auto& via = _design.routingStorage().via(design_via);
  if ((via.flags & DesignViaFlag::kGenerated) != 0u) {
    return order(via.generated.bottom_layer, via.generated.top_layer);
  }

  const auto& registry = _tech.techRegistry().registry();
  std::vector<TechRoutingLayerId> layers;
  const auto append = [&](TechLayerId layer) {
    if (!layer || !registry.valid(layer.entity()) || !registry.all_of<TechRoutingLayer>(layer.entity())) {
      return;
    }
    const auto routing_layer = TechRoutingLayerId{layer.entity()};
    if (std::find(layers.begin(), layers.end(), routing_layer) == layers.end()) {
      layers.push_back(routing_layer);
    }
  };
  const auto& geometry = _design.geometryRegistry();
  for (const auto id : via.rectangles) {
    const auto& rectangle = geometry.get<DesignViaRectangle>(id);
    append(rectangle.layer);
  }
  for (const auto id : via.polygons) {
    const auto& polygon = geometry.get<DesignViaPolygon>(id);
    append(polygon.layer);
  }
  if (layers.size() != 2u) {
    throw std::invalid_argument("fixed design VIA does not have geometry on exactly two routing layers");
  }
  return order(layers[0], layers[1]);
}

}  // namespace eccdb

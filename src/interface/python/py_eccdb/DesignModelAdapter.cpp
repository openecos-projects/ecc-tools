// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences; Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

#include "DesignModelAdapter.h"

#include <algorithm>
#include <functional>
#include <limits>
#include <span>
#include <type_traits>
#include <unordered_set>
#include <utility>

#include "context/DatabaseContext.h"
#include "design/DesignStore.h"
#include "design/GeometryTransform.h"
#include "design/netlist/model/NetlistComponents.h"
#include "design/routing/component/RoutingComponents.h"
#include "library/LibraryStore.h"
#include "library/cell_master/model/CellMasterComponents.h"
#include "library/master_port/model/MasterPortComponents.h"
#include "library/master_term/model/MasterTermComponents.h"
#include "tech/layer/TechLayerTypes.h"
#include "tech/cut_layer/model/CutLayerComponents.h"
#include "tech/routing_layer/model/RoutingLayerComponents.h"

namespace eccdb {
namespace {

using namespace ModelEntityKind;

struct ModelContext
{
  const DesignStore& design;
  const LibraryStore* library = nullptr;
  const DesignRegistry::registry_type& design_registry;
  const LibraryRegistry::registry_type& library_registry;
  const TechRegistry::registry_type& tech_registry;
};

[[nodiscard]] ModelObjectRef ref(std::string_view kind, uint64_t id)
{
  return ModelObjectRef{.kind = std::string(kind), .id = id};
}

template <typename Id>
[[nodiscard]] uint64_t packed(Id id)
{
  return static_cast<uint64_t>(id.packed());
}

[[nodiscard]] DesignEntity designEntity(uint64_t id)
{
  return static_cast<DesignEntity>(id);
}

[[nodiscard]] LibraryEntity libraryEntity(uint64_t id)
{
  return static_cast<LibraryEntity>(id);
}

[[nodiscard]] std::size_t pageSize(std::size_t requested) noexcept
{
  return std::clamp(requested == 0u ? std::size_t{256} : requested, std::size_t{1}, DesignModelAdapter::kMaxPageSize);
}

[[nodiscard]] std::optional<int32_t> checkedCoordinate(int64_t value) noexcept
{
  if (value < std::numeric_limits<int32_t>::min() || value > std::numeric_limits<int32_t>::max()) {
    return std::nullopt;
  }
  return static_cast<int32_t>(value);
}

[[nodiscard]] std::optional<Rect> masterEnvelope(const LibraryCellMaster& master) noexcept
{
  const auto width = checkedCoordinate(master.width);
  const auto height = checkedCoordinate(master.height);
  if (!width || !height) return std::nullopt;
  return Rect{.ll_x = 0, .ll_y = 0, .ur_x = *width, .ur_y = *height};
}

template <typename IdRange>
[[nodiscard]] std::optional<Rect> boundsForShapes(const ModelContext& context, const IdRange& ids)
{
  std::optional<Rect> result;
  const auto& routing = context.design.routingStorage();
  for (const auto id : ids) {
    if (!routing.contains(id)) continue;
    const auto bounds = routing.shapeBoundingBox(id);
    result = result ? result->united(bounds) : bounds;
  }
  return result;
}

[[nodiscard]] std::optional<ModelObjectRef> netRef(DesignNetId id)
{
  if (!id) return std::nullopt;
  return ref(kNet, packed(id));
}

[[nodiscard]] ModelEntity modelInstance(const ModelContext& context, DesignInstanceId id, bool with_relations)
{
  const auto& instance = context.design.netlistStorage().instance(id);
  ModelEntity result{
      .object = ref(kInstance, packed(id)),
      .name = instance.name,
      .master = ref(kMaster, packed(instance.master)),
      .bounds = placedInstanceBounds(context.design.libraryRegistry(), instance),
      .status = static_cast<uint8_t>(instance.placement_status),
      .orientation = static_cast<uint8_t>(instance.orientation),
      .has_origin = true,
      .origin = instance.origin,
      .flags = instance.flags,
  };
  if (with_relations) {
    result.relations.push_back(*result.master);
    for (const auto term : context.design.netlistStorage().instanceTerms(id)) {
      result.relations.push_back(ref(kInstanceTerm, packed(term)));
    }
  }
  return result;
}

[[nodiscard]] std::optional<ModelEntity> modelLayer(const ModelContext& context, TechLayerId id)
{
  const auto entity = id.entity();
  const auto* info = context.tech_registry.try_get<const TechLayerInfo>(entity);
  if (info == nullptr) return std::nullopt;

  ModelEntity result{
      .object = ref(kLayer, packed(id)),
      .name = info->name,
      .layer = packed(id),
      .flags = info->flags,
  };
  if (const auto* routing = context.tech_registry.try_get<const TechRoutingLayer>(entity); routing != nullptr) {
    result.geometry_kind = static_cast<uint8_t>(GeometryLayerKind::kRouting);
    result.status = static_cast<uint8_t>(routing->direction);
  } else if (context.tech_registry.all_of<const TechCutLayer>(entity)) {
    result.geometry_kind = static_cast<uint8_t>(GeometryLayerKind::kCut);
  } else {
    result.geometry_kind = static_cast<uint8_t>(GeometryLayerKind::kOther);
  }
  return result;
}

[[nodiscard]] ModelEntity modelMaster(const ModelContext& context, LibraryCellMasterId id, bool with_relations)
{
  const auto& master = context.library_registry.get<const LibraryCellMaster>(id.entity());
  ModelEntity result{
      .object = ref(kMaster, packed(id)),
      .name = master.name,
      .bounds = masterEnvelope(master),
      .status = static_cast<uint8_t>(master.type),
  };
  const auto origin_x = checkedCoordinate(master.origin_x);
  const auto origin_y = checkedCoordinate(master.origin_y);
  if (origin_x && origin_y) {
    result.has_origin = true;
    result.origin = {.x = *origin_x, .y = *origin_y};
  }
  if (with_relations) {
    result.relations.reserve(master.terms.size());
    for (const auto term : master.terms) result.relations.push_back(ref(kMasterTerm, packed(term)));
  }
  return result;
}

[[nodiscard]] ModelEntity modelMasterTerm(const ModelContext& context, LibraryMasterTermId id, bool with_relations)
{
  const auto& term = context.library_registry.get<const LibraryMasterTerm>(id.entity());
  ModelEntity result{
      .object = ref(kMasterTerm, packed(id)),
      .name = term.name,
      .parent = ref(kMaster, packed(term.master)),
      .master = ref(kMaster, packed(term.master)),
      .status = static_cast<uint8_t>(term.direction),
      .flags = static_cast<uint32_t>(term.use),
  };
  if (with_relations) {
    result.relations.reserve(term.ports.size() + 1u);
    result.relations.push_back(*result.parent);
    for (const auto pin : term.ports) result.relations.push_back(ref(kMasterPin, packed(pin)));
  }
  return result;
}

[[nodiscard]] ModelEntity modelMasterPin(const ModelContext& context, LibraryMasterPortId id, bool with_relations)
{
  const auto& pin = context.library_registry.get<const LibraryMasterPort>(id.entity());
  ModelEntity result{
      .object = ref(kMasterPin, packed(id)),
      .parent = ref(kMasterTerm, packed(pin.term)),
      .status = static_cast<uint8_t>(pin.port_class),
  };
  if (context.library != nullptr) {
    result.bounds = context.library->masterPortStorage().boundingBox(id);
  }
  if (with_relations) result.relations.push_back(*result.parent);
  return result;
}

[[nodiscard]] ModelEntity modelInstanceTerm(const ModelContext& context, DesignInstanceTermId id, bool with_relations)
{
  const auto& netlist = context.design.netlistStorage();
  const auto& term = netlist.instanceTerm(id);
  const auto& master_term = context.library_registry.get<const LibraryMasterTerm>(term.master_term.entity());
  ModelEntity result{
      .object = ref(kInstanceTerm, packed(id)),
      .name = master_term.name,
      .parent = ref(kInstance, packed(term.instance)),
      .master = ref(kMasterTerm, packed(term.master_term)),
      .net = netRef(term.net ? term.net : netlist.specialNetForInstanceTerm(id)),
      .status = static_cast<uint8_t>(master_term.direction),
      .flags = static_cast<uint32_t>(master_term.use),
  };
  if (with_relations) {
    result.relations.push_back(*result.parent);
    result.relations.push_back(*result.master);
    if (result.net) result.relations.push_back(*result.net);
  }
  return result;
}

[[nodiscard]] ModelEntity modelBlockTerm(const ModelContext& context, DesignBlockTermId id, bool with_relations)
{
  const auto& term = context.design.netlistStorage().blockTerm(id);
  ModelEntity result{
      .object = ref(kBlockTerm, packed(id)),
      .name = term.name,
      .net = netRef(term.net ? term.net : term.special_net),
      .status = static_cast<uint8_t>(term.direction),
      .flags = term.flags,
  };
  if (with_relations) {
    result.relations.reserve(term.pins.size() + (result.net ? 1u : 0u));
    if (result.net) result.relations.push_back(*result.net);
    for (const auto pin : term.pins) result.relations.push_back(ref(kBlockPin, packed(pin)));
  }
  return result;
}

[[nodiscard]] ModelEntity modelBlockPin(const ModelContext& context, DesignBlockPinId id, bool with_relations)
{
  const auto& pin = context.design.netlistStorage().blockPin(id);
  const bool placed = (pin.flags & DesignBlockPinFlag::kHasPlacement) != 0u;
  const auto origin = placed ? pin.origin : Point{};
  const auto orientation = placed ? pin.orientation : DesignOrientation::kN;
  std::optional<Rect> bounds;
  const auto append = [&](Rect current) { bounds = bounds ? bounds->united(current) : current; };
  for (const auto& rectangle : pin.rectangles) append(placeOrientedRect(rectangle.rectangle, origin, orientation));
  for (const auto& polygon : pin.polygons) {
    append(placeOrientedRect(pointBounds(polygon.points), origin, orientation));
  }
  for (const auto& via : pin.vias) {
    append(context.design.routingStorage().viaPlacementBounds(
        via.tech_via, via.design_via, placeOrientedPoint(via.origin, origin, orientation), orientation));
  }
  ModelEntity result{
      .object = ref(kBlockPin, packed(id)),
      .parent = ref(kBlockTerm, packed(pin.term)),
      .bounds = bounds,
      .status = static_cast<uint8_t>(pin.placement_status),
      .orientation = static_cast<uint8_t>(pin.orientation),
      .has_origin = true,
      .origin = pin.origin,
      .flags = pin.flags,
  };
  if (with_relations) {
    result.relations.push_back(*result.parent);
    result.block_pin_geometry = ModelBlockPinGeometry{pin.rectangles, pin.polygons, pin.vias};
  }
  return result;
}

[[nodiscard]] ModelEntity modelNet(const ModelContext& context, DesignNetId id, bool with_relations)
{
  const auto& net = context.design.netlistStorage().net(id);
  ModelEntity result{
      .object = ref(kNet, packed(id)),
      .name = net.name,
      .status = context.design.netlistStorage().isSpecialNet(id) ? uint8_t{1} : uint8_t{0},
      .flags = net.flags,
  };
  if (with_relations) {
    for (const auto term : context.design.netlistStorage().instanceTerms(id)) {
      result.relations.push_back(ref(kInstanceTerm, packed(term)));
    }
    for (const auto term : context.design.netlistStorage().blockTerms(id)) {
      result.relations.push_back(ref(kBlockTerm, packed(term)));
    }
    for (const auto wire : context.design.routingStorage().wireIds(id)) {
      result.relations.push_back(ref(kWire, packed(wire)));
    }
    for (const auto& record : context.design.routingStorage().netShapes(id)) {
      result.relations.push_back(ModelObjectRef{.kind = std::string(kShape), .id = record.id.value, .owner = packed(id)});
    }
  }
  return result;
}

[[nodiscard]] ModelEntity modelWire(const ModelContext& context, DesignWireId id, bool with_relations)
{
  const auto& routing = context.design.routingStorage();
  const auto& wire = routing.wire(id);
  const auto ids = routing.shapeIds(id);
  ModelEntity result{
      .object = ref(kWire, packed(id)),
      .parent = ref(kNet, packed(wire.net)),
      .net = ref(kNet, packed(wire.net)),
      .bounds = boundsForShapes(context, ids),
      .status = static_cast<uint8_t>(wire.status),
  };
  if (with_relations) {
    result.relations.reserve(ids.size() + 1u);
    result.relations.push_back(*result.net);
    for (const auto shape : ids) result.relations.push_back(ref(kShape, packed(shape)));
  }
  return result;
}

[[nodiscard]] ModelEntity modelShape(const ModelContext& context, DesignRouteShapeId id, bool with_relations)
{
  const auto& routing = context.design.routingStorage();
  const auto shape = routing.shape(id);
  const auto& wire = routing.wire(shape.wire);
  ModelEntity result{
      .object = ref(kShape, packed(id)),
      .parent = ref(kWire, packed(shape.wire)),
      .net = netRef(wire.net),
      .bounds = routing.shapeBoundingBox(id),
      .geometry_kind = static_cast<uint8_t>(routeShapeKind(shape)),
      .flags = shape.flags,
  };
  if (shape.layer) result.layer = packed(shape.layer);
  if (with_relations) {
    if (result.parent) result.relations.push_back(*result.parent);
    if (result.net && (!result.parent || *result.net != *result.parent)) result.relations.push_back(*result.net);
  }
  return result;
}

[[nodiscard]] ModelEntity modelNetShape(const ModelContext& context, DesignNetId net,
                                       const DesignNetGeometryRecord& record, bool with_relations)
{
  ModelEntity result{
      .object = {.kind = std::string(kShape), .id = record.id.value, .owner = packed(net)},
      .parent = ref(kNet, packed(net)),
      .net = ref(kNet, packed(net)),
  };
  const auto& routing = context.design.routingStorage();
  std::visit([&](const auto& value) {
    result.geometry_kind = static_cast<uint8_t>(netShapeKind(value));
    result.flags = value.flags;
    result.status = static_cast<uint8_t>(value.route_status);
    if constexpr (requires { value.layer; }) result.layer = packed(value.layer);
    if constexpr (requires { value.rectangle; }) result.bounds = value.rectangle;
    else if constexpr (requires { value.points; }) result.bounds = pointBounds(value.points);
    else {
      for (const auto origin : value.origins) {
        const auto bounds = routing.viaPlacementBounds(value.tech_via, value.design_via, origin, value.orientation);
        result.bounds = result.bounds ? result.bounds->united(bounds) : bounds;
      }
      result.orientation = static_cast<uint8_t>(value.orientation);
    }
  }, record.shape);
  if (with_relations) result.relations.push_back(*result.parent);
  return result;
}

[[nodiscard]] std::optional<ModelEntity> describe(const ModelContext& context, std::string_view kind, uint64_t id,
                                                 bool with_relations, std::optional<uint64_t> owner)
{
  const auto& netlist = context.design.netlistStorage();
  const auto& routing = context.design.routingStorage();
  if (kind == kLayer) return modelLayer(context, TechLayerId{static_cast<TechEntity>(id)});
  if (kind == kInstance) {
    const auto typed = DesignInstanceId{designEntity(id)};
    return netlist.contains(typed) ? std::optional<ModelEntity>{modelInstance(context, typed, with_relations)} : std::nullopt;
  }
  if (kind == kMaster) {
    const auto entity = libraryEntity(id);
    return context.library_registry.valid(entity) && context.library_registry.all_of<LibraryCellMaster>(entity)
               ? std::optional<ModelEntity>{modelMaster(context, LibraryCellMasterId{entity}, with_relations)}
               : std::nullopt;
  }
  if (kind == kMasterTerm) {
    const auto entity = libraryEntity(id);
    return context.library_registry.valid(entity) && context.library_registry.all_of<LibraryMasterTerm>(entity)
               ? std::optional<ModelEntity>{modelMasterTerm(context, LibraryMasterTermId{entity}, with_relations)}
               : std::nullopt;
  }
  if (kind == kMasterPin) {
    const auto entity = libraryEntity(id);
    return context.library_registry.valid(entity) && context.library_registry.all_of<LibraryMasterPort>(entity)
               ? std::optional<ModelEntity>{modelMasterPin(context, LibraryMasterPortId{entity}, with_relations)}
               : std::nullopt;
  }
  if (kind == kInstanceTerm) {
    const auto typed = DesignInstanceTermId{designEntity(id)};
    return netlist.contains(typed) ? std::optional<ModelEntity>{modelInstanceTerm(context, typed, with_relations)} : std::nullopt;
  }
  if (kind == kBlockTerm) {
    const auto typed = DesignBlockTermId{designEntity(id)};
    return netlist.contains(typed) ? std::optional<ModelEntity>{modelBlockTerm(context, typed, with_relations)} : std::nullopt;
  }
  if (kind == kBlockPin) {
    const auto typed = DesignBlockPinId{designEntity(id)};
    return netlist.contains(typed) ? std::optional<ModelEntity>{modelBlockPin(context, typed, with_relations)} : std::nullopt;
  }
  if (kind == kNet) {
    const auto typed = DesignNetId{designEntity(id)};
    return netlist.contains(typed) ? std::optional<ModelEntity>{modelNet(context, typed, with_relations)} : std::nullopt;
  }
  if (kind == kWire) {
    const auto typed = DesignWireId{designEntity(id)};
    return routing.contains(typed) ? std::optional<ModelEntity>{modelWire(context, typed, with_relations)} : std::nullopt;
  }
  if (kind == kShape) {
    if (owner) {
      const DesignNetId net{designEntity(*owner)};
      if (!netlist.contains(net)) return std::nullopt;
      for (const auto& record : routing.netShapes(net)) {
        if (record.id.value == id) return modelNetShape(context, net, record, with_relations);
      }
      return std::nullopt;
    }
    const DesignRouteShapeId typed{id};
    return routing.contains(typed) ? std::optional<ModelEntity>{modelShape(context, typed, with_relations)} : std::nullopt;
  }
  return std::nullopt;
}

template <typename Range, typename Id, typename Build>
[[nodiscard]] ModelEntityPage pageFrom(const Range& values, uint64_t offset, std::size_t limit, Build&& build)
{
  ModelEntityPage result;
  const auto maximum = pageSize(limit);
  uint64_t ordinal = 0;
  for (const auto value : values) {
    if (ordinal++ < offset) continue;
    if (result.records.size() == maximum) {
      result.has_more = true;
      break;
    }
    result.records.push_back(std::invoke(build, Id{value}));
  }
  result.next_offset = offset + result.records.size();
  return result;
}

template <typename Range, typename Id>
[[nodiscard]] std::vector<ModelObjectRef> idPageFrom(const Range& values, std::string_view kind, uint64_t offset,
                                                      std::size_t limit)
{
  std::vector<ModelObjectRef> result;
  const auto maximum = pageSize(limit);
  result.reserve(maximum);
  uint64_t ordinal = 0;
  for (const auto value : values) {
    if (ordinal++ < offset) continue;
    if (result.size() == maximum) break;
    result.push_back(ref(kind, packed(Id{value})));
  }
  return result;
}

[[nodiscard]] bool validParent(const std::optional<ModelObjectRef>& parent, std::string_view expected_kind) noexcept
{
  return parent && parent->kind == expected_kind && parent->valid();
}

template <typename Emit>
void appendShapePage(const ModelContext& context, const std::optional<ModelObjectRef>& parent,
                     uint64_t offset, std::size_t limit, Emit emit)
{
  const auto& routing = context.design.routingStorage();
  const auto& netlist = context.design.netlistStorage();
  const auto append = [&](ModelObjectRef object, const DesignNetGeometryRecord* record) {
    if (offset != 0) --offset;
    else if (limit != 0) {
      emit(std::move(object), record);
      --limit;
    }
  };
  const auto append_net = [&](DesignNetId net) {
    for (const auto& record : routing.netShapes(net)) {
      append({.kind = std::string(kShape), .id = record.id.value, .owner = packed(net)}, &record);
      if (limit == 0) return;
    }
  };
  const auto append_wire = [&](DesignWireId wire) {
    routing.forEachShapeId(wire, [&](DesignRouteShapeId id) { append(ref(kShape, packed(id)), nullptr); });
  };
  if (validParent(parent, kNet)) {
    const DesignNetId net{designEntity(parent->id)};
    if (netlist.contains(net)) append_net(net);
    return;
  }
  if (validParent(parent, kWire)) {
    const DesignWireId wire{designEntity(parent->id)};
    if (routing.contains(wire)) append_wire(wire);
    return;
  }
  if (parent) return;
  for (const auto net : netlist.specialNets()) {
    append_net(net);
    if (limit == 0) return;
  }
  for (const auto wire : routing.wires()) {
    append_wire(wire);
    if (limit == 0) return;
  }
}

[[nodiscard]] ModelContext contextFor(const DatabaseContext& state)
{
  const auto& design = state.design();
  return ModelContext{.design = design,
                      .library = state.library(),
                      .design_registry = design.designRegistry().registry(),
                      .library_registry = design.libraryRegistry().registry(),
                      .tech_registry = design.techRegistry().registry()};
}

}  // namespace

ModelEntityPage DesignModelAdapter::list(std::string_view kind, uint64_t offset, std::size_t limit,
                                         std::optional<ModelObjectRef> parent) const
{
  if (_context == nullptr) return {};
  const auto context = std::optional<ModelContext>{contextFor(*_context)};
  const auto& design = context->design;
  const auto& netlist = design.netlistStorage();
  const auto& routing = design.routingStorage();

  if (kind == kLayer) {
    const auto roots = context->tech_registry.view<const TechLayerSequence>();
    if (roots.begin() == roots.end()) return {};
    const auto& sequence = roots.get<const TechLayerSequence>(*roots.begin()).layers;
    ModelEntityPage result;
    const auto maximum = pageSize(limit);
    uint64_t ordinal = 0;
    for (const auto id : sequence) {
      if (ordinal++ < offset) continue;
      if (result.records.size() == maximum) {
        result.has_more = true;
        break;
      }
      const auto descriptor = modelLayer(*context, id);
      if (descriptor) result.records.push_back(*descriptor);
    }
    result.next_offset = offset + result.records.size();
    return result;
  }
  if (kind == kInstance) {
    const auto view = context->design_registry.view<const DesignInstance>();
    return pageFrom<decltype(view), DesignInstanceId>(view, offset, limit,
                                                       [&context](DesignInstanceId id) { return modelInstance(*context, id, false); });
  }
  if (kind == kMaster) {
    const auto view = context->library_registry.view<const LibraryCellMaster>();
    return pageFrom<decltype(view), LibraryCellMasterId>(view, offset, limit,
                                                          [&context](LibraryCellMasterId id) { return modelMaster(*context, id, false); });
  }
  if (kind == kMasterTerm) {
    if (validParent(parent, kMaster)) {
      const auto master = LibraryCellMasterId{libraryEntity(parent->id)};
      if (!context->library_registry.valid(master.entity()) || !context->library_registry.all_of<LibraryCellMaster>(master.entity())) return {};
      return pageFrom<decltype(context->library_registry.get<const LibraryCellMaster>(master.entity()).terms), LibraryMasterTermId>(
          context->library_registry.get<const LibraryCellMaster>(master.entity()).terms, offset, limit,
          [&context](LibraryMasterTermId id) { return modelMasterTerm(*context, id, false); });
    }
    const auto view = context->library_registry.view<const LibraryMasterTerm>();
    return pageFrom<decltype(view), LibraryMasterTermId>(view, offset, limit,
                                                          [&context](LibraryMasterTermId id) { return modelMasterTerm(*context, id, false); });
  }
  if (kind == kMasterPin) {
    if (validParent(parent, kMasterTerm)) {
      const auto term = LibraryMasterTermId{libraryEntity(parent->id)};
      if (!context->library_registry.valid(term.entity()) || !context->library_registry.all_of<LibraryMasterTerm>(term.entity())) return {};
      return pageFrom<decltype(context->library_registry.get<const LibraryMasterTerm>(term.entity()).ports), LibraryMasterPortId>(
          context->library_registry.get<const LibraryMasterTerm>(term.entity()).ports, offset, limit,
          [&context](LibraryMasterPortId id) { return modelMasterPin(*context, id, false); });
    }
    const auto view = context->library_registry.view<const LibraryMasterPort>();
    return pageFrom<decltype(view), LibraryMasterPortId>(view, offset, limit,
                                                         [&context](LibraryMasterPortId id) { return modelMasterPin(*context, id, false); });
  }
  if (kind == kInstanceTerm) {
    if (validParent(parent, kInstance)) {
      const auto instance = DesignInstanceId{designEntity(parent->id)};
      if (!netlist.contains(instance)) return {};
      return pageFrom<decltype(netlist.instanceTerms(instance)), DesignInstanceTermId>(
          netlist.instanceTerms(instance), offset, limit,
          [&context](DesignInstanceTermId id) { return modelInstanceTerm(*context, id, false); });
    }
    if (validParent(parent, kNet)) {
      const auto net = DesignNetId{designEntity(parent->id)};
      if (!netlist.contains(net)) return {};
      const auto terms = netlist.resolvedInstanceTerms(net);
      return pageFrom<decltype(terms), DesignInstanceTermId>(
          terms, offset, limit,
          [&context](DesignInstanceTermId id) { return modelInstanceTerm(*context, id, false); });
    }
    const auto view = context->design_registry.view<const DesignInstanceTerm>();
    return pageFrom<decltype(view), DesignInstanceTermId>(view, offset, limit,
                                                         [&context](DesignInstanceTermId id) { return modelInstanceTerm(*context, id, false); });
  }
  if (kind == kBlockTerm) {
    if (validParent(parent, kNet)) {
      const auto net = DesignNetId{designEntity(parent->id)};
      if (!netlist.contains(net)) return {};
      return pageFrom<decltype(netlist.blockTerms(net)), DesignBlockTermId>(
          netlist.blockTerms(net), offset, limit,
          [&context](DesignBlockTermId id) { return modelBlockTerm(*context, id, false); });
    }
    const auto view = context->design_registry.view<const DesignBlockTerm>();
    return pageFrom<decltype(view), DesignBlockTermId>(view, offset, limit,
                                                        [&context](DesignBlockTermId id) { return modelBlockTerm(*context, id, false); });
  }
  if (kind == kBlockPin) {
    if (validParent(parent, kBlockTerm)) {
      const auto term = DesignBlockTermId{designEntity(parent->id)};
      if (!netlist.contains(term)) return {};
      return pageFrom<decltype(netlist.blockPins(term)), DesignBlockPinId>(
          netlist.blockPins(term), offset, limit,
          [&context](DesignBlockPinId id) { return modelBlockPin(*context, id, false); });
    }
    const auto view = context->design_registry.view<const DesignBlockPin>();
    return pageFrom<decltype(view), DesignBlockPinId>(view, offset, limit,
                                                       [&context](DesignBlockPinId id) { return modelBlockPin(*context, id, false); });
  }
  if (kind == kNet) {
    const auto view = context->design_registry.view<const DesignNet>();
    return pageFrom<decltype(view), DesignNetId>(view, offset, limit,
                                                  [&context](DesignNetId id) { return modelNet(*context, id, false); });
  }
  if (kind == kWire) {
    if (validParent(parent, kNet)) {
      const auto net = DesignNetId{designEntity(parent->id)};
      if (!netlist.contains(net)) return {};
      return pageFrom<decltype(routing.wireIds(net)), DesignWireId>(
          routing.wireIds(net), offset, limit, [&context](DesignWireId id) { return modelWire(*context, id, false); });
    }
    const auto view = context->design_registry.view<const DesignWire>();
    return pageFrom<decltype(view), DesignWireId>(view, offset, limit,
                                                   [&context](DesignWireId id) { return modelWire(*context, id, false); });
  }
  if (kind == kShape) {
    ModelEntityPage page;
    const auto maximum = pageSize(limit);
    appendShapePage(*context, parent, offset, maximum + 1,
                    [&](const ModelObjectRef& object, const DesignNetGeometryRecord* record) {
      if (page.records.size() == maximum) page.has_more = true;
      else if (record) page.records.push_back(modelNetShape(*context, DesignNetId{designEntity(object.owner)}, *record, false));
      else page.records.push_back(modelShape(*context, DesignRouteShapeId{object.id}, false));
    });
    page.next_offset = offset + page.records.size();
    return page;
  }
  return {};
}

std::vector<ModelObjectRef> DesignModelAdapter::listIds(std::string_view kind, uint64_t offset, std::size_t limit,
                                                         std::optional<ModelObjectRef> parent) const
{
  if (_context == nullptr) return {};
  const auto context = std::optional<ModelContext>{contextFor(*_context)};
  const auto& design = context->design;
  const auto& netlist = design.netlistStorage();
  const auto& routing = design.routingStorage();

  if (kind == kLayer) {
    const auto roots = context->tech_registry.view<const TechLayerSequence>();
    if (roots.begin() == roots.end()) return {};
    const auto& sequence = roots.get<const TechLayerSequence>(*roots.begin()).layers;
    return idPageFrom<decltype(sequence), TechLayerId>(sequence, kind, offset, limit);
  }
  if (kind == kInstance) {
    const auto view = context->design_registry.view<const DesignInstance>();
    return idPageFrom<decltype(view), DesignInstanceId>(view, kind, offset, limit);
  }
  if (kind == kMaster) {
    const auto view = context->library_registry.view<const LibraryCellMaster>();
    return idPageFrom<decltype(view), LibraryCellMasterId>(view, kind, offset, limit);
  }
  if (kind == kMasterTerm) {
    if (validParent(parent, kMaster)) {
      const auto master = LibraryCellMasterId{libraryEntity(parent->id)};
      if (!context->library_registry.valid(master.entity()) || !context->library_registry.all_of<LibraryCellMaster>(master.entity())) return {};
      const auto& terms = context->library_registry.get<const LibraryCellMaster>(master.entity()).terms;
      return idPageFrom<decltype(terms), LibraryMasterTermId>(terms, kind, offset, limit);
    }
    const auto view = context->library_registry.view<const LibraryMasterTerm>();
    return idPageFrom<decltype(view), LibraryMasterTermId>(view, kind, offset, limit);
  }
  if (kind == kMasterPin) {
    if (validParent(parent, kMasterTerm)) {
      const auto term = LibraryMasterTermId{libraryEntity(parent->id)};
      if (!context->library_registry.valid(term.entity()) || !context->library_registry.all_of<LibraryMasterTerm>(term.entity())) return {};
      const auto& ports = context->library_registry.get<const LibraryMasterTerm>(term.entity()).ports;
      return idPageFrom<decltype(ports), LibraryMasterPortId>(ports, kind, offset, limit);
    }
    const auto view = context->library_registry.view<const LibraryMasterPort>();
    return idPageFrom<decltype(view), LibraryMasterPortId>(view, kind, offset, limit);
  }
  if (kind == kInstanceTerm) {
    if (validParent(parent, kInstance)) {
      const auto instance = DesignInstanceId{designEntity(parent->id)};
      if (!netlist.contains(instance)) return {};
      const auto terms = netlist.instanceTerms(instance);
      return idPageFrom<decltype(terms), DesignInstanceTermId>(terms, kind, offset, limit);
    }
    if (validParent(parent, kNet)) {
      const auto net = DesignNetId{designEntity(parent->id)};
      if (!netlist.contains(net)) return {};
      const auto terms = netlist.resolvedInstanceTerms(net);
      return idPageFrom<decltype(terms), DesignInstanceTermId>(terms, kind, offset, limit);
    }
    const auto view = context->design_registry.view<const DesignInstanceTerm>();
    return idPageFrom<decltype(view), DesignInstanceTermId>(view, kind, offset, limit);
  }
  if (kind == kBlockTerm) {
    if (validParent(parent, kNet)) {
      const auto net = DesignNetId{designEntity(parent->id)};
      if (!netlist.contains(net)) return {};
      const auto terms = netlist.blockTerms(net);
      return idPageFrom<decltype(terms), DesignBlockTermId>(terms, kind, offset, limit);
    }
    const auto view = context->design_registry.view<const DesignBlockTerm>();
    return idPageFrom<decltype(view), DesignBlockTermId>(view, kind, offset, limit);
  }
  if (kind == kBlockPin) {
    if (validParent(parent, kBlockTerm)) {
      const auto term = DesignBlockTermId{designEntity(parent->id)};
      if (!netlist.contains(term)) return {};
      const auto pins = netlist.blockPins(term);
      return idPageFrom<decltype(pins), DesignBlockPinId>(pins, kind, offset, limit);
    }
    const auto view = context->design_registry.view<const DesignBlockPin>();
    return idPageFrom<decltype(view), DesignBlockPinId>(view, kind, offset, limit);
  }
  if (kind == kNet) {
    const auto view = context->design_registry.view<const DesignNet>();
    return idPageFrom<decltype(view), DesignNetId>(view, kind, offset, limit);
  }
  if (kind == kWire) {
    if (validParent(parent, kNet)) {
      const auto net = DesignNetId{designEntity(parent->id)};
      if (!netlist.contains(net)) return {};
      const auto wires = routing.wireIds(net);
      return idPageFrom<decltype(wires), DesignWireId>(wires, kind, offset, limit);
    }
    const auto view = context->design_registry.view<const DesignWire>();
    return idPageFrom<decltype(view), DesignWireId>(view, kind, offset, limit);
  }
  if (kind == kShape) {
    std::vector<ModelObjectRef> page;
    appendShapePage(*context, parent, offset, pageSize(limit),
                    [&](ModelObjectRef object, const DesignNetGeometryRecord*) { page.push_back(std::move(object)); });
    return page;
  }
  return {};
}

std::optional<ModelEntity> DesignModelAdapter::describe(std::string_view kind, uint64_t id, std::optional<uint64_t> owner) const
{
  if (_context == nullptr) return std::nullopt;
  return ::eccdb::describe(contextFor(*_context), kind, id, true, owner);
}

std::optional<ModelObjectRef> DesignModelAdapter::find(std::string_view kind, std::string_view name,
                                                        std::optional<ModelObjectRef> parent) const
{
  if (_context == nullptr) return std::nullopt;
  const auto context = std::optional<ModelContext>{contextFor(*_context)};
  const auto& netlist = context->design.netlistStorage();
  if (kind == kLayer) {
    const auto roots = context->tech_registry.view<const TechLayerSequence>();
    if (roots.begin() == roots.end()) return std::nullopt;
    const auto& sequence = roots.get<const TechLayerSequence>(*roots.begin()).layers;
    for (const auto id : sequence) {
      const auto* info = context->tech_registry.try_get<const TechLayerInfo>(id.entity());
      if (info != nullptr && info->name == name) return ref(kLayer, packed(id));
    }
    return std::nullopt;
  }
  if (kind == kInstance) {
    const auto id = netlist.findInstance(name);
    return id ? std::optional<ModelObjectRef>{ref(kInstance, packed(id))} : std::nullopt;
  }
  if (kind == kMaster) {
    if (context->library != nullptr) {
      const auto id = context->library->cellMasterStorage().findCellMaster(name);
      return id ? std::optional<ModelObjectRef>{ref(kMaster, packed(id))} : std::nullopt;
    }
    const auto view = context->library_registry.view<const LibraryCellMaster>();
    for (const auto entity : view) {
      if (view.get<const LibraryCellMaster>(entity).name == name) return ref(kMaster, packed(LibraryCellMasterId{entity}));
    }
    return std::nullopt;
  }
  if (kind == kMasterTerm && validParent(parent, kMaster)) {
    const auto master = LibraryCellMasterId{libraryEntity(parent->id)};
    if (!context->library_registry.valid(master.entity()) || !context->library_registry.all_of<LibraryCellMaster>(master.entity())) return std::nullopt;
    for (const auto id : context->library_registry.get<const LibraryCellMaster>(master.entity()).terms) {
      if (context->library_registry.get<const LibraryMasterTerm>(id.entity()).name == name) return ref(kMasterTerm, packed(id));
    }
    return std::nullopt;
  }
  if (kind == kInstanceTerm && validParent(parent, kInstance)) {
    const auto instance = DesignInstanceId{designEntity(parent->id)};
    if (!netlist.contains(instance)) return std::nullopt;
    const auto id = netlist.findInstanceTerm(instance, name);
    return id ? std::optional<ModelObjectRef>{ref(kInstanceTerm, packed(id))} : std::nullopt;
  }
  if (kind == kBlockTerm) {
    const auto id = netlist.findBlockTerm(name);
    return id ? std::optional<ModelObjectRef>{ref(kBlockTerm, packed(id))} : std::nullopt;
  }
  if (kind == kNet) {
    auto id = netlist.findRegularNet(name);
    if (!id) id = netlist.findSpecialNet(name);
    return id ? std::optional<ModelObjectRef>{ref(kNet, packed(id))} : std::nullopt;
  }
  return std::nullopt;
}

std::vector<ModelLayerRecord> DesignModelAdapter::layers() const
{
  if (_context == nullptr) return {};
  const auto context = std::optional<ModelContext>{contextFor(*_context)};
  const auto roots = context->tech_registry.view<const TechLayerSequence>();
  if (roots.begin() == roots.end()) return {};
  const auto& sequence = roots.get<const TechLayerSequence>(*roots.begin()).layers;
  std::vector<ModelLayerRecord> result;
  result.reserve(sequence.size());
  uint32_t routing_level = 0;
  for (uint32_t index = 0; index < sequence.size(); ++index) {
    const auto layer = sequence[index];
    const auto entity = layer.entity();
    const auto* info = context->tech_registry.try_get<const TechLayerInfo>(entity);
    if (info == nullptr) continue;
    if (const auto* routing = context->tech_registry.try_get<const TechRoutingLayer>(entity); routing != nullptr) {
      ++routing_level;
      result.push_back(ModelLayerRecord{.id = packed(layer),
                                        .name = info->name,
                                        .sequence_index = index,
                                        .routing_level = routing_level,
                                        .mask_count = info->mask_count,
                                        .kind = static_cast<uint8_t>(GeometryLayerKind::kRouting),
                                        .direction = static_cast<uint8_t>(routing->direction),
                                        .flags = routing->flags,
                                        .width = routing->width,
                                        .pitch_x = routing->pitch_x,
                                        .pitch_y = routing->pitch_y,
                                        .offset_x = routing->offset_x,
                                        .offset_y = routing->offset_y});
    } else if (const auto* cut = context->tech_registry.try_get<const TechCutLayer>(entity); cut != nullptr) {
      result.push_back(ModelLayerRecord{.id = packed(layer),
                                        .name = info->name,
                                        .sequence_index = index,
                                        .mask_count = info->mask_count,
                                        .kind = static_cast<uint8_t>(GeometryLayerKind::kCut),
                                        .flags = cut->flags,
                                        .width = cut->width});
    }
  }
  return result;
}

std::vector<ModelTrackGridRecord> DesignModelAdapter::trackGrids(std::optional<uint64_t> layer) const
{
  if (_context == nullptr) return {};
  const auto context = std::optional<ModelContext>{contextFor(*_context)};
  std::vector<ModelTrackGridRecord> result;
  for (const auto id : context->design.floorplanStorage().trackGrids()) {
    const auto& grid = context->design.floorplanStorage().trackGrid(id);
    for (const auto target_layer : grid.layers) {
      if (layer && packed(target_layer) != *layer) continue;
      result.push_back(ModelTrackGridRecord{.source_id = packed(id),
                                             .layer = packed(target_layer),
                                             .axis = static_cast<uint8_t>(grid.axis),
                                             .start = grid.start,
                                             .track_count = grid.track_count,
                                             .step = grid.step,
                                             .flags = grid.flags,
                                             .mask = grid.mask});
    }
  }
  return result;
}

ModelEntityPage DesignModelAdapter::listPlacedInstances(Rect viewport, uint64_t offset, std::size_t limit) const
{
  if (_context == nullptr) return {};
  const auto context = contextFor(*_context);
  const auto ids = context.design.instanceIndex().queryInstances(viewport);
  ModelEntityPage result;
  result.next_offset = offset;
  if (offset >= ids.size())
    return result;

  const auto first = static_cast<std::size_t>(offset);
  const auto count = std::min(pageSize(limit), ids.size() - first);
  result.records.reserve(count);
  for (auto i = first; i < first + count; ++i) {
    result.records.push_back(modelInstance(context, ids[i], false));
  }
  result.next_offset += count;
  result.has_more = first + count < ids.size();
  return result;
}

}  // namespace eccdb

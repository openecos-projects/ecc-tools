// SPDX-License-Identifier: MulanPSL-2.0
#pragma once

#include <algorithm>
#include <numeric>
#include <variant>
#include <vector>

#include "adapters/common/PolygonRectDecomposer.h"
#include "service/geometry/RouteViaArray.h"
#include "storage/design/DesignStore.h"

namespace eccdb::adapters::fixed_routing {

template <typename Append>
PhysicalGeometryVisitor geometryVisitor(Append append)
{
  return {.rectangle = [append](const auto& shape) { append(shape.layer, shape.rectangle); },
          .polygon =
              [append](const auto& shape) {
                for (auto rect : decomposePolygonToRectangles(shape.points))
                  append(shape.layer, rect);
              }};
}

// Each leg and patch is a separate conductor. All enclosures of a single
// via share a conductor across layers, but array elements do not.
template <typename Append>
void visitWires(const PhysicalDesignService& physical, DesignNetId net, Append append, bool fixed_only = false)
{
  const auto& routing = physical.design().routingStorage();
  size_t conductor = 0;
  const auto geometry = geometryVisitor([&](TechLayerId layer, Rect rect) { append(layer, rect, conductor); });
  routing.forEachNetWireShape(net, [&](auto, const auto& wire, auto id, const auto& shape, const auto*) {
    if (fixed_only && wire.status != DesignWireStatus::kFixed && wire.status != DesignWireStatus::kCover)
      return;
    const auto layer = TechLayerId{shape.layer.entity()};
    if (const auto* via = std::get_if<DesignRouteVia>(&shape.geometry)) {
      forEachRouteViaPlacement(*via, [&](const auto& placement) {
        visitViaPlacement(physical, placement, geometry);
        ++conductor;
      });
    } else if (const auto* patch = std::get_if<DesignRoutePatch>(&shape.geometry)) {
      append(layer, patch->rectangle, conductor++);
    } else if (std::holds_alternative<DesignRouteSegment>(shape.geometry)) {
      append(layer, routing.shapeBoundingBox(id), conductor++);
    }
  });
}

// Same preservation rule as iRT's fixedGeometryConnectsPins. Connectivity
// must include metal outside the selected FastEGR supply layer range.
inline bool fixedGeometryConnectsPins(const PhysicalDesignService& physical, DesignNetId net, bool fixed_only = false)
{
  const auto& nl = physical.design().netlistStorage();
  const auto terms = nl.instanceTerms(net);
  const auto ports = nl.blockTerms(net);
  const auto pin_count = terms.size() + ports.size();
  if (pin_count < 2)
    return false;
  struct Metal
  {
    uint64_t layer;
    Rect box;
    size_t conductor;
  };
  std::vector<Metal> metal;
  size_t count = pin_count;
  const auto add = [&](TechLayerId layer, Rect rect, size_t conductor) {
    if (physical.layerKind(layer) == GeometryLayerKind::kRouting) {
      metal.push_back({layer.packed(), rect, conductor});
      count = std::max(count, conductor + 1);
    }
  };
  visitWires(physical, net, [&](auto layer, auto rect, size_t index) { add(layer, rect, pin_count + index); }, fixed_only);
  if (metal.empty())
    return false;
  size_t pin = 0;
  const auto geometry = geometryVisitor([&](auto layer, auto rect) { add(layer, rect, pin); });
  for (auto port : ports) {
    physical.forEachIoPinGeometry(port, geometry);
    ++pin;
  }
  for (auto term : terms) {
    if (!physical.isPlaced(nl.instanceTerm(term).instance))
      return false;
    physical.forEachPlacedInstancePinGeometry(term, geometry);
    ++pin;
  }

  std::vector<size_t> parent(count);
  std::iota(parent.begin(), parent.end(), size_t{0});
  const auto root = [&](size_t index) {
    while (index != parent[index])
      index = parent[index] = parent[parent[index]];
    return index;
  };
  std::ranges::sort(metal, {}, [](const Metal& m) { return std::pair{m.layer, m.box.ll_x}; });
  for (size_t i = 0; i < metal.size(); ++i) {
    const auto& a = metal[i];
    for (size_t j = i + 1; j < metal.size(); ++j) {
      const auto& b = metal[j];
      if (a.layer != b.layer || a.box.ur_x < b.box.ll_x)
        break;
      if (a.conductor < pin_count && b.conductor < pin_count)
        continue;
      if (a.box.ur_y >= b.box.ll_y && a.box.ll_y <= b.box.ur_y)
        parent[root(b.conductor)] = root(a.conductor);
    }
  }
  for (size_t i = 1; i < pin_count; ++i)
    if (root(i) != root(0))
      return false;
  return true;
}

struct WireState
{
  bool fixed = false;
  bool routed = false;
};

inline WireState wireState(const PhysicalDesignService& physical, DesignNetId id)
{
  WireState state;
  physical.design().routingStorage().forEachWire(id, [&](auto, const DesignWire& wire) {
    if (wire.status == DesignWireStatus::kFixed || wire.status == DesignWireStatus::kCover)
      state.fixed = true;
    else if (!wire.order.empty())
      state.routed = true;
  });
  return state;
}

// A completed fixed path or a mixed solution must survive rerouting intact.
// An unfinished fixed trunk remains routable by its own net.
inline bool preserve(const PhysicalDesignService& physical, DesignNetId id, WireState state)
{
  return state.fixed && (state.routed || !physical.design().routingStorage().netShapes(id).empty() || fixedGeometryConnectsPins(physical, id));
}

}  // namespace eccdb::adapters::fixed_routing

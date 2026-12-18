// SPDX-License-Identifier: MulanPSL-2.0
#include "NativeFastEgr.h"

#include <algorithm>
#include <numeric>
#include <stdexcept>
#include <unordered_map>
#include <unordered_set>
#include <variant>

#include "FastEgr.hpp"
#include "adapters/common/PolygonRectDecomposer.h"
#include "service/context/DatabaseContext.h"
#include "service/geometry/RouteViaArray.h"
#include "storage/design/DesignStore.h"

namespace eccdb::adapters {
namespace {

struct SupplyInputs
{
  std::vector<irt::FastEgrStaticLayerSpec> layers;
  std::vector<irt::FastEgrStaticObsRect> obstacles;
  std::unordered_map<uint64_t, int32_t> indices;

  void append(TechLayerId layer, Rect rect, bool macro = false)
  {
    const auto found = indices.find(layer.packed());
    if (found != indices.end() && rect.ur_x > rect.ll_x && rect.ur_y > rect.ll_y)
      obstacles.push_back({found->second, double(rect.ll_x), double(rect.ll_y), double(rect.ur_x), double(rect.ur_y), macro});
  }
};

void readLayers(const PhysicalDesignService& physical, irt::FastEgrInitConfig& config, SupplyInputs& inputs)
{
  auto& grid = config.grid_spec;
  if (!grid.uniform_mode || grid.nx <= 0 || grid.ny <= 0 || (grid.xh == grid.xl && grid.yh == grid.yl)) {
    const auto bounds = physical.dieBounds();
    grid.xl = bounds.ll_x;
    grid.yl = bounds.ll_y;
    grid.xh = bounds.ur_x;
    grid.yh = bounds.ur_y;
  }
  // PhysicalDesignService visits routing layers in technology stack order.
  std::vector<TechRoutingLayerId> layers;
  physical.forEachRoutingLayer([&](auto id, auto, auto, const auto&, const auto&) { layers.push_back(id); });
  if (layers.empty())
    throw std::invalid_argument("FastEGR requires routing layers");
  const auto name = [&](auto id) { return physical.layerInfo(TechLayerId{id.entity()}).name; };
  const auto resolve = [&](const std::string& requested, size_t fallback) {
    if (requested.empty())
      return fallback;
    const auto it = std::ranges::find(layers, requested, name);
    if (it == layers.end())
      throw std::invalid_argument("Unknown FastEGR routing layer " + requested);
    return static_cast<size_t>(it - layers.begin());
  };
  const auto first = resolve(config.bottom_routing_layer, config.skip_bottom_layer && layers.size() > 1 ? 1 : 0);
  const auto last = resolve(config.top_routing_layer, layers.size() - 1);
  if (first > last)
    throw std::invalid_argument("Empty active routing layer range");
  config.bottom_routing_layer = name(layers[first]);
  config.top_routing_layer = name(layers[last]);
  for (auto i = first; i <= last; ++i) {
    const auto id = layers[i];
    const auto& layer = physical.routingLayer(id);
    const bool horizontal = layer.direction == TechRoutingDirection::kHorizontal;
    const auto width = (layer.flags & TechRoutingLayerFlag::kHasMinWidth) ? layer.min_width : layer.width;
    const auto spacing = physical.routingSpacing(id, width);
    double pitch = horizontal ? layer.pitch_y : layer.pitch_x;
    if (pitch <= 0)
      pitch = horizontal ? layer.pitch_x : layer.pitch_y;
    if (pitch <= 0)
      pitch = std::max(1., double(width) + spacing);
    inputs.indices.emplace(TechLayerId{id.entity()}.packed(), static_cast<int32_t>(inputs.layers.size()));
    inputs.layers.push_back({horizontal, pitch, std::max(0., double(spacing)), std::max(0., double(width))});
  }
}

bool isPad(LibraryCellMasterType type)
{
  return type >= LibraryCellMasterType::kPad && type <= LibraryCellMasterType::kPadAreaIo;
}

bool isRoutable(const PhysicalDesignService& physical, DesignNetId id, const DesignNet& net)
{
  if (net.use == DesignSignalUse::kClock || net.use == DesignSignalUse::kPower || net.use == DesignSignalUse::kGround)
    return false;
  const auto& design = physical.design();
  const auto& nl = design.netlistStorage();
  const auto terms = nl.instanceTerms(id);
  const auto ports = nl.blockTerms(id);
  if (terms.size() == 1 && ports.size() == 1 && isPad(physical.master(nl.instance(nl.instanceTerm(terms.front()).instance).master).type))
    return false;
  int count = 0;
  for (const auto term : terms)
    if (!physical.masterTerm(nl.instanceTerm(term).master_term).ports.empty() && ++count > 1)
      return true;
  for (const auto port : ports)
    if (!nl.blockPins(port).empty() && ++count > 1)
      return true;
  return false;
}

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
void visitWires(const PhysicalDesignService& physical, DesignNetId net, Append append)
{
  const auto& routing = physical.design().routingStorage();
  size_t conductor = 0;
  const auto geometry = geometryVisitor([&](TechLayerId layer, Rect rect) { append(layer, rect, conductor); });
  routing.forEachNetWireShape(net, [&](auto, const auto&, auto id, const auto& shape, const auto*) {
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
bool fixedGeometryConnectsPins(const PhysicalDesignService& physical, DesignNetId net)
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
  visitWires(physical, net, [&](auto layer, auto rect, size_t index) { add(layer, rect, pin_count + index); });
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

void readObstacles(const PhysicalDesignService& physical, SupplyInputs& inputs)
{
  const auto& design = physical.design();
  const auto& routing = design.routingStorage();
  const auto& nl = design.netlistStorage();
  const auto append = [&](TechLayerId layer, Rect rect) { inputs.append(layer, rect); };
  auto fixed = geometryVisitor(append);
  const auto via = [&](const PhysicalViaPlacement& placement) { visitViaPlacement(physical, placement, fixed); };
  fixed.via = via;
  auto macro = geometryVisitor([&](TechLayerId layer, Rect rect) { inputs.append(layer, rect, true); });
  // FastEGR charges top/bottom via enclosures as fixed usage even on a
  // macro. Only its port and obstruction shapes contribute to macro masks.
  macro.via = via;
  const auto appendWires
      = [&](DesignNetId id) { visitWires(physical, id, [&](TechLayerId layer, Rect rect, size_t) { append(layer, rect); }); };
  const auto appendNetGeometry = [&](DesignNetId id) {
    routing.forEachNetGeometry(
        id, {.rectangle = [&](const auto& shape) { inputs.append(TechLayerId{shape.layer.entity()}, shape.rectangle); },
             .polygon =
                 [&](const auto& polygon) {
                   for (auto rect : decomposePolygonToRectangles(polygon.points))
                     inputs.append(TechLayerId{polygon.layer.entity()}, rect);
                 },
             .via =
                 [&](const auto& shape) {
                   for (auto origin : shape.origins)
                     via({.tech_via = shape.tech_via, .design_via = shape.design_via, .origin = origin, .orientation = shape.orientation});
                 }});
  };
  physical.forEachSpecialNet([&](auto id, const auto&) {
    appendWires(id);
    appendNetGeometry(id);
  });
  // Movable signal pins are supplied by DREAMPlace at every refresh.
  std::unordered_set<uint64_t> active;
  physical.forEachRegularNet([&](auto id, const auto& net) {
    appendNetGeometry(id);
    bool has_fixed = false;
    bool has_routed = false;
    routing.forEachWire(id, [&](auto, const DesignWire& wire) {
      if (wire.status == DesignWireStatus::kFixed || wire.status == DesignWireStatus::kCover)
        has_fixed = true;
      else if (!wire.order.empty())
        has_routed = true;
    });
    // An unfinished fixed trunk still occupies tracks, but leaves its pins
    // available to the router. A mixed routing solution stays intact.
    const bool routable = isRoutable(physical, id, net);
    if (has_fixed || !routable)
      appendWires(id);
    if (routable && (!has_fixed || (!has_routed && routing.netShapes(id).empty() && !fixedGeometryConnectsPins(physical, id))))
      active.insert(id.packed());
  });
  // Instance creation materializes every master term, including PG and
  // unconnected pins. Their geometry still consumes static supply.
  physical.forEachInstance([&](auto id, const auto& inst, auto terms) {
    const auto type = physical.master(inst.master).type;
    const bool block = type >= LibraryCellMasterType::kBlock && type <= LibraryCellMasterType::kBlockSoft;
    const auto status = inst.placement_status;
    if (status != DesignPlacementStatus::kFixed && status != DesignPlacementStatus::kCover
        && !(status == DesignPlacementStatus::kPlaced && (block || isPad(type))))
      return;
    const auto& visitor = block ? macro : fixed;
    physical.forEachPlacedMasterObstructionGeometry(id, visitor);
    for (auto pin : terms)
      if (!active.contains(nl.instanceTerm(pin).net.packed()))
        physical.forEachPlacedInstancePinGeometry(pin, visitor);
  });
  physical.forEachBlockTerm([&](auto id, const auto& port) {
    if (!active.contains(port.net.packed()))
      physical.forEachIoPinGeometry(id, fixed);
  });
  physical.forEachRoutingBlockage([&](auto id, const auto&) { physical.forEachRoutingBlockageGeometry(id, fixed); });
}
}  // namespace

std::unique_ptr<irt::FastEgrSession> makeFastEgr(DatabaseContext& context, irt::FastEgrInitConfig config)
{
  SupplyInputs inputs;
  {
    const auto guard = context.freezeReads();
    const PhysicalDesignService physical(context);
    readLayers(physical, config, inputs);
    readObstacles(physical, inputs);
  }
  return irt::FastEgrSession::initSynthetic(config, inputs.layers, inputs.obstacles);
}
}  // namespace eccdb::adapters

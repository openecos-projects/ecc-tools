// SPDX-License-Identifier: MulanPSL-2.0
#include "NativeFastEgr.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <numeric>
#include <stdexcept>
#include <unordered_map>
#include <unordered_set>
#include <variant>

#include "FastEgr.hpp"
#include "FixedRouting.h"
#include "adapters/common/PolygonRectDecomposer.h"
#include "service/context/DatabaseContext.h"
#include "service/geometry/RouteViaArray.h"
#include "storage/design/DesignStore.h"
#include "storage/design/GeometryTransform.h"

namespace eccdb::adapters {
namespace {

struct SupplyInputs
{
  std::vector<irt::FastEgrStaticLayerSpec> layers;
  std::vector<irt::FastEgrStaticObsRect> obstacles;
  std::unordered_map<uint64_t, int32_t> indices;

  void append(TechLayerId layer, Rect rect, bool macro = false, bool pg = false)
  {
    const auto found = indices.find(layer.packed());
    if (found != indices.end() && rect.ur_x > rect.ll_x && rect.ur_y > rect.ll_y)
      obstacles.push_back({found->second, double(rect.ll_x), double(rect.ll_y), double(rect.ur_x), double(rect.ur_y), macro, pg});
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
    auto& spec = inputs.layers.emplace_back(horizontal, pitch, std::max(0., double(spacing)), std::max(0., double(width)));
    int preferred = 0;
    physical.design().floorplanStorage().forEachTrackGrid(id, [&](auto, const DesignTrackGrid& tracks) {
      if (tracks.axis != (horizontal ? DesignAxis::kY : DesignAxis::kX)) return;
      ++preferred;
      spec.has_track_origin = preferred == 1 && std::abs(tracks.step - pitch) <= 1e-3 * pitch;
      if (spec.has_track_origin) spec.track_origin = tracks.start;
    });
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

using fixed_routing::geometryVisitor;
using fixed_routing::visitWires;

bool isPgName(std::string name)
{
  std::ranges::transform(name, name.begin(), [](unsigned char ch) { return std::toupper(ch); });
  return name == "POWER" || name == "GROUND" || name == "VDD" || name == "VSS";
}

void readMaster(const PhysicalDesignService& physical, const SupplyInputs& inputs, const DesignInstance& inst, irt::FastEgrMaster& model)
{
  const auto& master = physical.master(inst.master);
  bool pg = false;
  uint8_t access = 0;
  auto visitor = geometryVisitor([&](TechLayerId layer, Rect rect) {
    const auto it = inputs.indices.find(layer.packed());
    if (it == inputs.indices.end()) return;
    const auto index = it->second;
    access |= inputs.layers[index].horizontal ? irt::kFastEgrAccessH : irt::kFastEgrAccessV;
    const auto box = placeMasterRect(rect, {}, inst.orientation, master.width, master.height);
    model.metal.push_back({index, double(box.ll_x), double(box.ll_y), double(box.ur_x), double(box.ur_y), false, pg});
  });
  visitor.via = [&](const PhysicalViaPlacement& via) { visitViaPlacement(physical, via, visitor); };
  // Master-local geometry also works for instances without a placement yet.
  physical.forEachMasterObstructionGeometry(inst.master, visitor);
  for (const auto id : master.terms) {
    const auto& term = physical.masterTerm(id);
    if (term.ports.empty()) continue;
    pg = term.use == LibraryMasterTermUse::kPower || term.use == LibraryMasterTermUse::kGround || isPgName(term.name);
    access = 0;
    for (const auto port : term.ports) physical.forEachMasterPinGeometry(port, visitor);
    if (!pg) model.pin_access.push_back(access);
  }
}

void readObstacles(const PhysicalDesignService& physical, SupplyInputs& inputs, irt::FastEgrNetlist& netlist)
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
  const auto appendWires = [&](DesignNetId id, bool pg = false) {
    visitWires(physical, id, [&](TechLayerId layer, Rect rect, size_t) { inputs.append(layer, rect, false, pg); });
  };
  const auto pg_metal = geometryVisitor([&](TechLayerId layer, Rect rect) { inputs.append(layer, rect, false, true); });
  const auto appendNetGeometry = [&](DesignNetId id, bool pg = false) {
    routing.forEachNetGeometry(
        id, {.rectangle = [&](const auto& shape) { inputs.append(TechLayerId{shape.layer.entity()}, shape.rectangle, false, pg); },
             .polygon =
                 [&](const auto& polygon) {
                   for (auto rect : decomposePolygonToRectangles(polygon.points))
                     inputs.append(TechLayerId{polygon.layer.entity()}, rect, false, pg);
                 },
             .via =
                 [&](const auto& shape) {
                   for (auto origin : shape.origins)
                     visitViaPlacement(physical, {.tech_via = shape.tech_via, .design_via = shape.design_via,
                                                  .origin = origin, .orientation = shape.orientation}, pg ? pg_metal : fixed);
                 }});
  };
  physical.forEachSpecialNet([&](auto id, const auto& net) {
    const bool pg = net.use == DesignSignalUse::kPower || net.use == DesignSignalUse::kGround || isPgName(net.name);
    appendWires(id, pg);
    appendNetGeometry(id, pg);
  });
  // Movable signal pins are supplied by DREAMPlace at every refresh.
  std::unordered_set<uint64_t> active;
  physical.forEachRegularNet([&](auto id, const auto& net) {
    appendNetGeometry(id);
    const auto wires = fixed_routing::wireState(physical, id);
    // An unfinished fixed trunk still occupies tracks, but leaves its pins
    // available to the router. A mixed routing solution stays intact.
    const bool routable = isRoutable(physical, id, net);
    if (wires.fixed || !routable)
      appendWires(id);
    if (routable && !fixed_routing::preserve(physical, id, wires))
      active.insert(id.packed());
  });
  // Movable cells share a local footprint per oriented master. Fixed
  // cells contribute their placed geometry directly to static supply.
  std::unordered_map<uint64_t, std::unordered_map<DesignOrientation, size_t>> master_ids;
  physical.forEachInstance([&](auto id, const auto& inst, auto terms) {
    const auto type = physical.master(inst.master).type;
    const bool block = type >= LibraryCellMasterType::kBlock && type <= LibraryCellMasterType::kBlockSoft;
    const auto status = inst.placement_status;
    if (status != DesignPlacementStatus::kFixed && status != DesignPlacementStatus::kCover
        && !(status == DesignPlacementStatus::kPlaced && (block || isPad(type)))) {
      auto [it, inserted] = master_ids[inst.master.packed()].try_emplace(inst.orientation, netlist.masters.size());
      if (inserted) readMaster(physical, inputs, inst, netlist.masters.emplace_back());
      ++netlist.masters[it->second].instances;
      return;
    }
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
  physical.forEachRoutingBlockage([&](auto id, const auto& blockage) {
    if (blockage.flags & (DesignBlockageFlag::kSlots | DesignBlockageFlag::kFills)) return;
    physical.forEachRoutingBlockageGeometry(id, macro);
  });
}
}  // namespace

std::unique_ptr<irt::FastEgrSession> makeFastEgr(DatabaseContext& context, irt::FastEgrInitConfig config)
{
  SupplyInputs inputs;
  irt::FastEgrNetlist netlist;
  {
    const auto guard = context.freezeReads();
    const PhysicalDesignService physical(context);
    readLayers(physical, config, inputs);
    readObstacles(physical, inputs, netlist);
  }
  return irt::FastEgrSession::initSynthetic(config, inputs.layers, inputs.obstacles, std::move(netlist));
}
}  // namespace eccdb::adapters

// SPDX-License-Identifier: MulanPSL-2.0
#include <algorithm>
#include <limits>
#include <stdexcept>
#include <unordered_map>

#include "CtsEccdbAdapter.hh"
#include "adapters/common/PolygonRectDecomposer.h"
#include "adapters/common/TimingPinLocation.h"
#include "context/DatabaseContext.h"
#include "design/DesignStore.h"
#include "geometry/PhysicalDesignService.h"

namespace eccdb::adapter::icts {
namespace {

// Order spans the full LEF stack. Layer IDs count routing layers from 0,
// while the route configuration counts the same routing layers from 1.
auto layerFacts(uint32_t order, uint32_t level, const TechLayerInfo& info, const TechRoutingLayer& layer) -> ::icts::ClockWireLayer
{
  if (level == 0 || level - 1U > static_cast<uint32_t>(std::numeric_limits<int32_t>::max()))
    throw std::overflow_error("CTS layer index exceeds int32");
  const bool horizontal = layer.direction == TechRoutingDirection::kHorizontal;
  ::icts::ClockWireLayer result{.name = info.name,
                                .id = static_cast<int32_t>(level - 1U),
                                .order = order,
                                .horizontal = horizontal,
                                .width_dbu = layer.width,
                                .sheet_resistance_ohm = layer.resistance,
                                .area_capacitance_pf_per_um2 = layer.capacitance,
                                .edge_capacitance_pf_per_um = layer.edge_capacitance};
  result.preferred_pitch_dbu = horizontal ? layer.pitch_y : layer.pitch_x;
  if (layer.thickness > 0)
    result.thickness_dbu = layer.thickness;
  if (layer.height > 0)
    result.height_dbu = layer.height;
  return result;
}

auto landing(const PlanarGeometry& geometry) -> std::vector<::icts::ClockWireRect>
{
  std::vector<::icts::ClockWireRect> result;
  const auto add = [&](Rect r) {
    if (r.ll_x < r.ur_x && r.ll_y < r.ur_y)
      result.push_back({r.ll_x, r.ll_y, r.ur_x, r.ur_y});
  };
  for (auto r : geometry.rects)
    add(r);
  for (const auto& polygon : geometry.polygons)
    for (auto r : decomposePolygonToRectangles(polygon.points))
      add(r);
  return result;
}

auto signal(const DesignNet& net) -> bool
{
  return net.use == DesignSignalUse::kNone || net.use == DesignSignalUse::kSignal;
}

}  // namespace

auto CtsEccdbAdapter::queryRoutingLayer(int index) const -> std::optional<::icts::ClockWireLayer>
{
  if (!isLayoutReady() || index <= 0)
    return std::nullopt;
  const PhysicalDesignService physical{*_context};
  std::optional<::icts::ClockWireLayer> result;
  physical.forEachRoutingLayer(
      [&](TechRoutingLayerId, uint32_t order, uint32_t level, const TechLayerInfo& info, const TechRoutingLayer& layer) {
        if (level == static_cast<uint32_t>(index))
          result = layerFacts(order, level, info, layer);
      });
  return result;
}

auto CtsEccdbAdapter::queryRoutingStack() const -> ::icts::CtsRoutingStack
{
  ::icts::CtsRoutingStack result;
  if (!isLayoutReady())
    return result;
  const PhysicalDesignService physical{*_context};
  std::unordered_map<uint64_t, std::size_t> indices;
  physical.forEachRoutingLayer(
      [&](TechRoutingLayerId id, uint32_t order, uint32_t level, const TechLayerInfo& info, const TechRoutingLayer& layer) {
        indices.emplace(id.packed(), result.layers.size());
        auto& facts = result.layers.emplace_back(layerFacts(order, level, info, layer));
        result.min_width.push_back(layer.min_width > 0 ? layer.min_width : layer.width);
        if (const auto spacing = physical.routingSpacing(id, layer.width); spacing >= 0)
          facts.spacing_dbu = spacing;
        physical.design().floorplanStorage().forEachTrackGrid(id, [&](DesignTrackGridId, const DesignTrackGrid& grid) {
          if (grid.step > 0 && grid.track_count > 0)
            facts.tracks.push_back({grid.axis == DesignAxis::kX, grid.start, grid.step, grid.track_count});
        });
        for (const bool vertical : {false, true}) {
          const auto pitch = vertical ? layer.pitch_x : layer.pitch_y;
          if (pitch > 0 && std::ranges::none_of(facts.tracks, [&](const auto& track) { return track.vertical == vertical; }))
            facts.tracks.push_back({vertical, vertical ? layer.offset_x : layer.offset_y, pitch, std::nullopt});
        }
      });
  physical.forEachTechVia([&](TechViaMasterId, const TechViaMaster& via, const TechViaGeometry& geometry) {
    const auto low = indices.find(geometry.bottom_layer.layer().packed());
    const auto high = indices.find(geometry.top_layer.layer().packed());
    if (low == indices.end() || high == indices.end() || high->second != low->second + 1)
      return;
    result.vias.push_back({{via.name, via.resistance, landing(geometry.bottom_geometry), landing(geometry.top_geometry)},
                           low->second,
                           (via.flags & TechViaMasterFlag::kDefault) != 0u,
                           geometry.cut_geometry.rects.size() + geometry.cut_geometry.polygons.size() == 1});
  });
  return result;
}

auto CtsEccdbAdapter::queryDieBounds() const -> std::optional<::icts::ClockWireRect>
{
  if (!isDesignReady())
    return std::nullopt;
  const PhysicalDesignService physical{*_context};
  if (!physical.hasDieArea())
    return std::nullopt;
  const auto bounds = physical.dieBounds();
  return ::icts::ClockWireRect{bounds.ll_x, bounds.ll_y, bounds.ur_x, bounds.ur_y};
}

auto CtsEccdbAdapter::querySignalNetNames() const -> std::vector<std::string>
{
  std::vector<std::string> result;
  if (isDesignReady())
    PhysicalDesignService{*_context}.forEachRegularNet([&](DesignNetId, const DesignNet& net) {
      if (signal(net))
        result.push_back(net.name);
    });
  // EnTT visits records in reverse DEF order. Match signal timing accumulation.
  std::ranges::reverse(result);
  return result;
}

auto CtsEccdbAdapter::querySignalBounds(const std::string& name) const -> std::optional<::icts::CtsSignalBounds>
{
  if (!isDesignReady())
    return std::nullopt;
  const PhysicalDesignService physical{*_context};
  const auto& nets = physical.design().netlistStorage();
  const auto id = nets.findRegularNet(name);
  if (!id || !signal(nets.net(id)))
    return std::nullopt;
  ::icts::CtsSignalBounds result;
  const auto add = [&](Point point) {
    auto& box = result.box;
    const int64_t x = point.x, y = point.y;
    if (result.placed++ == 0) {
      box = {x, y, x, y};
    } else {
      box = {std::min(box.xmin, x), std::min(box.ymin, y), std::max(box.xmax, x), std::max(box.ymax, y)};
    }
  };
  physical.forEachNetPin(
      id, {.instance_pin =
               [&](DesignInstanceTermId, const DesignInstanceTerm& pin, const DesignInstance& instance, const LibraryMasterTerm&) {
                 ++result.total;
                 if (!physical.isPlaced(pin.instance))
                   return;
                 const auto anchor = adapters::timingMasterPinLocation(physical, pin.master_term);
                 add(anchor ? physical.placeInstanceMasterPoint(pin.instance, *anchor) : instance.origin);
               },
           .io_pin =
               [&](DesignBlockTermId term, const DesignBlockTerm&) {
                 ++result.total;
                 if (const auto anchor = adapters::timingBlockPinLocation(physical, term)) {
                   add(*anchor);
                 } else if (const auto pins = physical.blockPins(term); !pins.empty()) {
                   const auto& pin = physical.blockPin(pins.front());
                   if ((pin.flags & DesignBlockPinFlag::kHasPlacement) != 0 && pin.placement_status != DesignPlacementStatus::kUnplaced)
                     add(pin.origin);
                 }
               }});
  return result;
}
}  // namespace eccdb::adapter::icts

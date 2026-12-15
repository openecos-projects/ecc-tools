// ***************************************************************************************
// Copyright (c) 2023-2025 Peng Cheng Laboratory
// Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip
//
// iEDA is licensed under Mulan PSL v2.
// You can use this software according to the terms and conditions of the Mulan PSL v2.
// You may obtain a copy of Mulan PSL v2 at:
// http://license.coscl.org.cn/MulanPSL2
//
// THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
// EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT,
// MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
//
// See the Mulan PSL v2 for more details.
// ***************************************************************************************
/** @file WrapperClockPinAccess.cc
 *  @brief Owned pin metal at the active representative pin position and orientation.
 */
#include <algorithm>
#include <array>
#include <boost/polygon/polygon.hpp>
#include <cmath>
#include <cstdint>
#include <iterator>
#include <limits>
#include <map>
#include <optional>
#include <ranges>
#include <span>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include "IdbCellMaster.h"
#include "IdbDesign.h"
#include "IdbInstance.h"
#include "IdbLayer.h"
#include "IdbLayerShape.h"
#include "IdbLayout.h"
#include "IdbNet.h"
#include "IdbPins.h"
#include "IdbSpecialNet.h"
#include "IdbSpecialWire.h"
#include "IdbTerm.h"
#include "IdbVias.h"
#include "Wrapper.hh"
#include "boost/geometry/algorithms/intersects.hpp"
#include "boost/geometry/geometries/box.hpp"
#include "boost/geometry/geometries/point.hpp"
#include "boost/geometry/index/rtree.hpp"
#include "wire/ClockWireGeometry.hh"

namespace icts {
namespace {
namespace bg = boost::geometry;
namespace bgi = boost::geometry::index;
namespace bp = boost::polygon;

using IndexPoint = bg::model::point<int64_t, 2, bg::cs::cartesian>;
using IndexBox = bg::model::box<IndexPoint>;
using BoxIndex = bgi::rtree<IndexBox, bgi::quadratic<16>>;
using MetalByLayer = std::map<int32_t, std::vector<ClockWireRect>>;
using MetalArea = bp::polygon_90_set_data<int64_t>;

auto indexBox(const ClockWireRect& box) -> IndexBox
{
  return {IndexPoint{box.xmin, box.ymin}, IndexPoint{box.xmax, box.ymax}};
}

auto routingRect(const idb::IdbRect* rect) -> std::optional<ClockWireRect>
{
  if (rect == nullptr || rect->get_low_x() >= rect->get_high_x() || rect->get_low_y() >= rect->get_high_y()) {
    return std::nullopt;
  }
  return ClockWireRect{rect->get_low_x(), rect->get_low_y(), rect->get_high_x(), rect->get_high_y()};
}

auto layerId(idb::IdbLayer* layer) -> std::optional<int32_t>
{
  if (layer == nullptr || !layer->is_routing()) {
    return std::nullopt;
  }
  return static_cast<int32_t>(static_cast<unsigned char>(layer->get_id()));
}

auto layerId(idb::IdbLayerShape* shape) -> std::optional<int32_t>
{
  return layerId(shape == nullptr ? nullptr : shape->get_layer());
}

auto appendRoutingShape(idb::IdbLayerShape* shape, const auto& append) -> void
{
  if (const auto layer = layerId(shape)) {
    for (const auto* rect : shape->get_rect_list()) {
      if (const auto bounds = routingRect(rect)) {
        append(ClockWirePinMetal{*layer, *bounds});
      }
    }
  }
}

auto appendFixedMetal(auto& wires, const auto& append) -> void
{
  for (auto* wire : wires.get_wire_list()) {
    if (!wire)
      continue;
    for (auto* segment : wire->get_segment_list()) {
      if (!segment)
        continue;
      const idb::IdbRoutingGeometry geometry(segment);
      for (const auto& [layer, rect] : geometry.rectangles()) {
        const auto id = layerId(layer);
        const auto bounds = routingRect(&rect);
        if (id && bounds)
          append(ClockWirePinMetal{*id, *bounds});
      }
    }
  }
}

auto appendMacroObstructions(idb::IdbInstance& inst, const auto& append) -> void
{
  if (inst.get_cell_master() == nullptr || !inst.get_cell_master()->is_block()) {
    return;
  }
  // IDB places and orients the LEF obstruction boxes with the instance.
  for (auto* shape : inst.get_obs_box_list()) {
    appendRoutingShape(shape, append);
  }
}

auto isPlacedMacro(idb::IdbInstance* inst) -> bool
{
  return inst != nullptr && inst->get_cell_master() != nullptr && !inst->get_cell_master()->is_core()
         && (inst->is_placed() || inst->is_fixed() || inst->is_cover());
}

auto macroRoutingMetal(idb::IdbInstance& inst) -> MetalByLayer
{
  MetalByLayer result;
  const auto append = [&](const ClockWirePinMetal& metal) -> void { result[metal.layer_id].push_back(metal.rect); };
  for (auto* shape : inst.get_obs_box_list()) {
    appendRoutingShape(shape, append);
  }
  // A pin occupies tracks even where the macro OBS leaves an access opening.
  if (auto* pins = inst.get_pin_list()) {
    for (auto* pin : pins->get_pin_list()) {
      if (pin != nullptr) {
        for (auto* shape : pin->get_port_box_list()) {
          appendRoutingShape(shape, append);
        }
      }
    }
  }
  return result;
}

auto appendConnectedTrunk(idb::IdbNet& net, std::vector<ClockWirePinMetal>& access) -> void
{
  // Flood only from actual terminal metal. Separate path legs and RECTs
  // require contact, while both landings of one via are connected.
  using Index = bgi::rtree<std::pair<IndexBox, size_t>, bgi::quadratic<16>>;
  std::map<int32_t, Index> layers;
  std::vector<std::vector<ClockWirePinMetal>> groups;
  const auto append = [&](const ClockWirePinMetal& metal) {
    layers[metal.layer_id].insert({indexBox(metal.rect), groups.size() - 1});
    groups.back().push_back(metal);
  };
  for (auto* wire : net.get_special_wire_list()->get_wire_list()) {
    for (auto* segment : wire->get_segment_list()) {
      if (auto id = layerId(segment->get_layer())) {
        for (const auto& rect : segment->get_metal_rects()) {
          if (auto box = routingRect(&rect)) {
            groups.emplace_back();
            append({*id, *box});
          }
        }
      }
      for (auto* via : segment->get_via_list()) {
        auto bottom = via->get_bottom_layer_shape();
        auto top = via->get_top_layer_shape();
        groups.emplace_back();
        appendRoutingShape(&bottom, append);
        appendRoutingShape(&top, append);
      }
    }
  }
  for (size_t i = 0; i < access.size(); ++i) {
    const auto layer = layers.find(access[i].layer_id);
    if (layer == layers.end()) {
      continue;
    }
    const auto box = indexBox(access[i].rect);
    for (auto it = layer->second.qbegin(bgi::intersects(box)); it != layer->second.qend(); ++it) {
      auto& group = groups[it->second];
      access.insert(access.end(), group.begin(), group.end());
      group.clear();
    }
  }
}

auto copyPlacedPin(idb::IdbPin* pin, const Point<int>& canonical) -> std::optional<std::vector<ClockWirePinMetal>>
{
  if (pin == nullptr || pin->get_average_coordinate() == nullptr)
    return std::nullopt;
  const auto dx = static_cast<int64_t>(canonical.get_x()) - pin->get_average_coordinate()->get_x();
  const auto dy = static_cast<int64_t>(canonical.get_y()) - pin->get_average_coordinate()->get_y();
  std::vector<ClockWirePinMetal> result;
  const idb::IdbRoutingGeometry geometry(pin);
  for (const auto& [layer, rect] : geometry.rectangles()) {
    auto id = layerId(layer);
    if (id && routingRect(&rect)) {
      result.push_back({*id, {rect.get_low_x() + dx, rect.get_low_y() + dy, rect.get_high_x() + dx, rect.get_high_y() + dy}});
    }
  }
  // Fixed metal stays in design coordinates if a candidate cell moves.
  if (auto* net = pin->get_net(); net && net->has_special_wires() && !dx && !dy) {
    appendConnectedTrunk(*net, result);
  }
  return result.empty() ? std::nullopt : std::optional{std::move(result)};
}

auto mergeCollinearObstructions(std::vector<ClockWireRect>& rects, bool horizontal, bool merge_touching = true) -> void
{
  if (!horizontal) {
    for (auto& rect : rects) {
      std::swap(rect.xmin, rect.ymin);
      std::swap(rect.xmax, rect.ymax);
    }
  }
  std::ranges::sort(rects, {}, [](const ClockWireRect& rect) -> std::tuple<int64_t, int64_t, int64_t> { return {rect.ymin, rect.ymax, rect.xmin}; });
  auto out = rects.begin();
  for (const auto rect : rects) {
    if (out != rects.begin()) {
      auto& previous = *(out - 1);
      if (previous.ymin == rect.ymin && previous.ymax == rect.ymax && (rect.xmin < previous.xmax || (merge_touching && rect.xmin == previous.xmax))) {
        previous.xmax = std::max(previous.xmax, rect.xmax);
        continue;
      }
    }
    *out++ = rect;
  }
  rects.erase(out, rects.end());
  if (!horizontal) {
    for (auto& rect : rects) {
      std::swap(rect.xmin, rect.ymin);
      std::swap(rect.xmax, rect.ymax);
    }
  }
}

using LayerBoxes = std::vector<std::vector<ClockWireRect>>;

// Halo bridging and the no-technology collinear merge use individual box
// faces. A slab union can remove those faces, so retain the actual rectangle
// intersections for these operations. Query only spatially intersecting boxes.
auto intersectObstructionFaces(const LayerBoxes& layers) -> std::vector<ClockWireRect>
{
  auto common = layers.front();
  for (std::size_t i = 1; i < layers.size() && !common.empty(); ++i) {
    std::vector<IndexBox> boxes;
    boxes.reserve(layers[i].size());
    std::ranges::transform(layers[i], std::back_inserter(boxes), indexBox);
    const BoxIndex index(boxes.begin(), boxes.end());
    std::vector<ClockWireRect> overlap;
    for (const auto& a : common) {
      for (auto it = index.qbegin(bgi::intersects(indexBox(a))); it != index.qend(); ++it) {
        const ClockWireRect rect{std::max(a.xmin, it->min_corner().get<0>()), std::max(a.ymin, it->min_corner().get<1>()),
                                 std::min(a.xmax, it->max_corner().get<0>()), std::min(a.ymax, it->max_corner().get<1>())};
        if (rect.xmin < rect.xmax && rect.ymin < rect.ymax) {
          overlap.push_back(rect);
        }
      }
    }
    common = std::move(overlap);
  }
  return common;
}

struct MacroRouteObstructions
{
  ClockWireRect bounds;
  LayerBoxes layers;
  int64_t lower_halo;
  int64_t upper_halo;

  auto channelBoxes() -> const std::vector<ClockWireRect>&
  {
    if (layers.size() > 1) {
      layers.front() = intersectObstructionFaces(layers);
      layers.resize(1);
    }
    return layers.front();
  }
};

auto obstructionBounds(std::span<const ClockWireRect> boxes) -> ClockWireRect
{
  auto bounds = boxes.front();
  for (const auto& box : boxes.subspan(1)) {
    bounds = {std::min(bounds.xmin, box.xmin), std::min(bounds.ymin, box.ymin), std::max(bounds.xmax, box.xmax), std::max(bounds.ymax, box.ymax)};
  }
  return bounds;
}

auto routeHaloDistance(idb::IdbRouteHalo* halo, const std::vector<int32_t>& ids, const std::vector<idb::IdbLayerRouting*>& layers) -> int64_t
{
  if (halo == nullptr || halo->get_layer_bottom() == nullptr || halo->get_layer_top() == nullptr)
    return 0;
  const auto bottom = halo->get_layer_bottom()->get_order();
  const auto top = halo->get_layer_top()->get_order();
  // The obstruction map rules out a direction only when every usable layer is blocked.
  const bool covers_direction = std::ranges::all_of(ids, [&](int32_t id) -> bool {
    return std::ranges::any_of(layers, [&](idb::IdbLayerRouting* layer) -> bool {
      const int32_t layer_id = static_cast<unsigned char>(layer->get_id());
      const auto order = layer->get_order();
      return layer_id == id && bottom <= order && order <= top;
    });
  });
  return covers_direction ? std::max(0, halo->get_route_distance()) : 0;
}

auto appendPinchedChannels(std::vector<MacroRouteObstructions>& macros, bool vertical, std::vector<ClockWireRect>& blocked) -> void
{
  const auto across_channel = [vertical](ClockWireRect box) -> ClockWireRect {
    if (!vertical) {
      std::swap(box.xmin, box.ymin);
      std::swap(box.xmax, box.ymax);
    }
    return box;
  };
  for (auto& lower : macros) {
    const auto lower_bounds = across_channel(lower.bounds);
    for (auto& upper : macros) {
      const auto reach = lower.upper_halo + upper.lower_halo;
      if (&lower == &upper || reach <= 0) {
        continue;
      }
      const auto upper_bounds = across_channel(upper.bounds);
      if (lower_bounds.xmin >= upper_bounds.xmax || upper_bounds.xmin - lower_bounds.xmax > reach
          || std::max(lower_bounds.ymin, upper_bounds.ymin) >= std::min(lower_bounds.ymax, upper_bounds.ymax)) {
        continue;
      }
      const auto& upper_boxes = upper.channelBoxes();
      for (const auto& first : lower.channelBoxes()) {
        const auto a = across_channel(first);
        for (const auto& second : upper_boxes) {
          const auto b = across_channel(second);
          const auto overlap_low = std::max(a.ymin, b.ymin);
          const auto overlap_high = std::min(a.ymax, b.ymax);
          if (a.xmax >= b.xmin || b.xmin - a.xmax > reach || overlap_low >= overlap_high)
            continue;
          // Include the already blocked faces in the shared strip. The route index uses
          // open bounds, so a gap-only rectangle would leave a seam at either face.
          blocked.push_back(across_channel({a.xmin, overlap_low, b.xmax, overlap_high}));
        }
      }
    }
  }
}

// ClockRouteObstacles treats its stored bounds as open. At an integer
// center just outside a closed physical keepout there is one DBU of room.
auto centerlineKeepout(const ClockWireRect& metal, const ClockWireRect& footprint, const ClockWireTechnology& technology) -> ClockWireRect
{
  ClockWireRect result{metal.xmin - footprint.xmax - 1, metal.ymin - footprint.ymax - 1, metal.xmax - footprint.xmin + 1, metal.ymax - footprint.ymin + 1};
  const auto snap_outward = [&](int64_t coordinate, bool vertical, bool below) -> int64_t {
    const auto& layer = technology.layers[vertical ? technology.vertical_layer : technology.horizontal_layer];
    const auto low = below ? std::numeric_limits<int>::min() : coordinate;
    const auto high = below ? coordinate : std::numeric_limits<int>::max();
    return NearestClockTrack(layer, vertical, coordinate, low, high).value_or(coordinate);
  };
  return {snap_outward(result.xmin, true, true), snap_outward(result.ymin, false, true), snap_outward(result.xmax, true, false),
          snap_outward(result.ymax, false, false)};
}

auto conductorRadius(const ClockWireTechnology& technology, std::size_t layer, std::optional<double> width_um) -> int64_t
{
  // All legal centers have integer DBU coordinates. Rounding the doubled
  // clearance down identifies the last integer center in the closed keepout.
  return ClockWireSpacingMargin(technology.layers[layer], ClockWireWidthDbu(technology, layer, width_um)) / 2;
}

auto appendViaKeepouts(const ClockWireTechnology& technology, const std::map<int32_t, std::vector<ClockWireRect>>& metal_by_layer,
                       std::optional<double> width_um, std::vector<ClockWireRect>& blocked) -> void
{
  const auto append = [&](std::size_t layer, const ClockWireRect& enclosure) -> void {
    if (const auto found = metal_by_layer.find(technology.layers[layer].id); found != metal_by_layer.end()) {
      for (const auto& metal : found->second)
        blocked.push_back(centerlineKeepout(metal, enclosure, technology));
    }
  };
  const auto [low, high] = std::minmax(technology.horizontal_layer, technology.vertical_layer);
  for (const auto layer : {low, high}) {
    const auto half_width = std::llround(ClockWireWidthDbu(technology, layer, width_um)) / 2;
    append(layer, {-half_width, -half_width, half_width, half_width});
  }
  for (auto index = low; index < high; ++index) {
    if (const auto& via = technology.vias[index]; via) {
      for (const auto& enclosure : via->bottom_metal)
        append(index, enclosure);
      for (const auto& enclosure : via->top_metal)
        append(index + 1U, enclosure);
    }
  }
}

auto isUpperBypassLayer(const ClockWireLayer& layer) -> bool
{
  return layer.macro_bypass_eligible && !layer.clock_configured && layer.preferred_pitch_dbu > 0
         && std::ranges::any_of(layer.tracks, [&](const auto& track) -> bool { return track.vertical != layer.horizontal && track.pitch_dbu > 0; });
}

auto macroBlockedRegion(const MetalByLayer& macro, std::span<const int32_t> configured, bool horizontal) -> std::vector<ClockWireRect>
{
  std::vector<std::span<const ClockWireRect>> layers;
  for (const auto id : configured) {
    const auto found = macro.find(id);
    if (found == macro.end()) {
      return {};
    }
    layers.emplace_back(found->second);
  }
  return IntersectClockWireBlockedLayers(layers, horizontal);
}

auto metalAreaInRegion(const MetalArea& region, const ClockWireRect& bounds, const MetalByLayer& macro, const MetalByLayer& special, int32_t id, int64_t margin)
    -> long double
{
  MetalArea blocked;
  const auto append = [&](const MetalByLayer& by_layer, int64_t clearance) -> void {
    if (const auto found = by_layer.find(id); found != by_layer.end()) {
      for (const auto& rect : found->second) {
        const auto x0 = std::max(2 * rect.xmin - clearance, 2 * bounds.xmin);
        const auto y0 = std::max(2 * rect.ymin - clearance, 2 * bounds.ymin);
        const auto x1 = std::min(2 * rect.xmax + clearance, 2 * bounds.xmax);
        const auto y1 = std::min(2 * rect.ymax + clearance, 2 * bounds.ymax);
        if (x0 < x1 && y0 < y1) {
          blocked.insert(bp::rectangle_data<int64_t>{x0, y0, x1, y1});
        }
      }
    }
  };
  // Doubled DBU preserve half-DBU clearances for odd conductor widths.
  append(macro, 0);
  append(special, margin);
  using namespace boost::polygon::operators;
  blocked &= region;
  return bp::area(blocked);
}

auto signalDemand(const BoxIndex& signal, std::span<const ClockWireRect> region, bool horizontal, int32_t dbu_per_um) -> long double
{
  long double demand = 0;
  for (const auto& r : region) {
    for (auto it = signal.qbegin(bgi::intersects(indexBox(r))); it != signal.qend(); ++it) {
      const auto& low = it->min_corner();
      const auto& high = it->max_corner();
      const auto ox = std::min(r.xmax, high.get<0>()) - std::max(r.xmin, low.get<0>());
      const auto oy = std::min(r.ymax, high.get<1>()) - std::max(r.ymin, low.get<1>());
      if (ox > 0 && oy > 0) {
        const auto cross_span = horizontal ? high.get<1>() - low.get<1>() : high.get<0>() - low.get<0>();
        demand += static_cast<long double>(ox) * oy / cross_span / dbu_per_um;
      }
    }
  }
  return demand;
}

}  // namespace

auto Wrapper::queryClockPinAccessObstructions(const ClockWireTechnology& technology, std::optional<double> width_um) const -> ClockRouteObstructions
{
  if (_idb_design == nullptr || _idb_design->get_instance_list() == nullptr) {
    return {};
  }
  const auto h = technology.horizontal_layer;
  const auto v = technology.vertical_layer;
  ClockRouteObstructions result;
  for (auto* inst : _idb_design->get_instance_list()->get_instance_list()) {
    if (inst == nullptr || inst->get_cell_master() == nullptr || !inst->get_cell_master()->is_block()
        || (!inst->is_placed() && !inst->is_fixed() && !inst->is_cover())) {
      continue;
    }
    for (auto* shape : inst->get_obs_box_list()) {
      const auto id = layerId(shape);
      if (!id || (*id != technology.layers[h].id && *id != technology.layers[v].id)) {
        continue;
      }
      const bool horizontal = *id == technology.layers[h].id;
      const auto margin = conductorRadius(technology, horizontal ? h : v, width_um);
      auto& blocked = horizontal ? result.horizontal_blocked : result.vertical_blocked;
      for (const auto* rect : shape->get_rect_list()) {
        if (rect != nullptr && rect->get_width() > 0 && rect->get_height() > 0) {
          const ClockWireRect bounds{rect->get_low_x(), rect->get_low_y(), rect->get_high_x(), rect->get_high_y()};
          blocked.push_back(centerlineKeepout(bounds, {-margin, -margin, margin, margin}, technology));
        }
      }
    }
  }
  for (auto* blocked : {&result.horizontal_blocked, &result.vertical_blocked}) {
    mergeCollinearObstructions(*blocked, true, false);
    mergeCollinearObstructions(*blocked, false, false);
  }
  return result;
}

auto Wrapper::collectFixedMacroObstructions() const -> std::vector<ClockWirePinMetal>
{
  std::vector<ClockWirePinMetal> result;
  if (_idb_design != nullptr && _idb_design->get_instance_list() != nullptr) {
    for (auto* inst : _idb_design->get_instance_list()->get_instance_list()) {
      if (inst != nullptr && (inst->is_fixed() || inst->is_cover())) {
        appendMacroObstructions(*inst, [&](const ClockWirePinMetal& metal) -> void { result.push_back(metal); });
      }
    }
  }
  return result;
}

auto Wrapper::collectSpecialNetRoutingMetal() const -> const std::vector<ClockWirePinMetal>&
{
  if (_special_net_routing_metal) {
    return *_special_net_routing_metal;
  }
  auto& result = _special_net_routing_metal.emplace();
  const auto append = [&](const ClockWirePinMetal& metal) -> void { result.push_back(metal); };
  auto* nets = _idb_design == nullptr ? nullptr : _idb_design->get_special_net_list();
  if (nets == nullptr) {
    return result;
  }
  for (auto* net : nets->get_net_list()) {
    if (net == nullptr || net->get_wire_list() == nullptr) {
      continue;
    }
    appendFixedMetal(*net->get_wire_list(), append);
  }
  return result;
}

auto Wrapper::collectSaturatedMacroBypassKeepouts(const ClockWireTechnology& technology, std::optional<double> wire_width_um) const
    -> const MacroBypassKeepouts&
{
  static const MacroBypassKeepouts empty;
  auto* instances = _idb_design == nullptr ? nullptr : _idb_design->get_instance_list();
  if (instances == nullptr || technology.dbu_per_um <= 0 || std::ranges::none_of(technology.layers, isUpperBypassLayer)) {
    return empty;
  }
  std::vector<int32_t> configured_ids;
  std::array<std::vector<int32_t>, 2> configured;
  std::array<std::vector<int32_t>, 2> upper;
  for (const auto& layer : technology.layers) {
    const auto direction = static_cast<std::size_t>(layer.horizontal);
    if (layer.clock_configured) {
      configured_ids.push_back(layer.id);
      configured[direction].push_back(layer.id);
    } else if (isUpperBypassLayer(layer)) {
      upper[direction].push_back(layer.id);
    }
  }
  if (_clock_bypass_cache && _clock_bypass_cache->configured_ids == configured_ids && _clock_bypass_cache->wire_width_um == wire_width_um) {
    return _clock_bypass_cache->keepouts;
  }
  MacroBypassKeepouts keepouts;
  if (std::ranges::any_of(instances->get_instance_list(), isPlacedMacro)) {
    const auto& bounds = placedSignalNetBounds();
    auto boxes = bounds | std::views::transform(indexBox);
    const BoxIndex signal(boxes.begin(), boxes.end());
    MetalByLayer special;
    for (const auto& piece : collectSpecialNetRoutingMetal()) {
      special[piece.layer_id].push_back(piece.rect);
    }
    const auto authority = queryConfiguredSignalRoutingAuthority();
    const auto dbu_per_um = technology.dbu_per_um;
    for (auto* inst : instances->get_instance_list()) {
      if (!isPlacedMacro(inst)) {
        continue;
      }
      const auto macro = macroRoutingMetal(*inst);
      for (const bool horizontal : {false, true}) {
        const auto direction = static_cast<std::size_t>(horizontal);
        if (upper[direction].empty() || configured[direction].empty()) {
          continue;
        }
        const auto rectangles = macroBlockedRegion(macro, configured[direction], horizontal);
        if (rectangles.empty()) {
          continue;
        }
        MetalArea region;
        for (const auto& r : rectangles) {
          region.insert(bp::rectangle_data<int64_t>{2 * r.xmin, 2 * r.ymin, 2 * r.xmax, 2 * r.ymax});
        }
        const auto area = bp::area(region);
        const auto region_bounds = obstructionBounds(rectangles);
        if (std::ranges::all_of(upper[direction], [&](int32_t id) -> bool { return metalAreaInRegion(region, region_bounds, macro, {}, id, 0) >= area; })) {
          continue;
        }
        long double capacity = 0;
        for (const auto& layer : technology.layers) {
          const auto pitch = layer.preferred_pitch_dbu;
          const bool in_stack = !technology.clock_stack_top_order || layer.order <= *technology.clock_stack_top_order || layer.macro_bypass_eligible;
          if (!in_stack || layer.horizontal != horizontal || pitch <= 0 || (authority.complete() && layer.order < authority.anchor_order)) {
            continue;
          }
          const auto width = std::max(static_cast<double>(layer.width_dbu), wire_width_um.value_or(0.0) * dbu_per_um);
          const auto blocked = metalAreaInRegion(region, region_bounds, macro, special, layer.id, ClockWireSpacingMargin(layer, width));
          capacity += (area - blocked) / (4.0L * dbu_per_um * pitch);
        }
        const auto demand = signalDemand(signal, rectangles, horizontal, dbu_per_um);
        if (capacity <= 0 || demand >= capacity) {
          auto& blocked = keepouts[inst->get_name()];
          for (const auto id : upper[direction]) {
            for (const auto& rect : rectangles) {
              blocked.push_back({id, rect});
            }
          }
        }
      }
    }
  }
  return _clock_bypass_cache.emplace(std::move(configured_ids), wire_width_um, std::move(keepouts)).keepouts;
}

auto Wrapper::queryClockBypassFixedMetal(const ClockWireTechnology& technology, std::optional<double> wire_width_um) const -> std::vector<ClockWirePinMetal>
{
  std::vector<int32_t> upper;
  for (const auto& layer : technology.layers) {
    if (isUpperBypassLayer(layer)) {
      upper.push_back(layer.id);
    }
  }
  if (upper.empty()) {
    return {};
  }
  std::vector<ClockWirePinMetal> result;
  for (const auto& metal : collectSpecialNetRoutingMetal()) {
    if (std::ranges::find(upper, metal.layer_id) != upper.end()) {
      result.push_back(metal);
    }
  }
  for (const auto& [inst, keepouts] : collectSaturatedMacroBypassKeepouts(technology, wire_width_um)) {
    result.insert(result.end(), keepouts.begin(), keepouts.end());
  }
  return result;
}

auto Wrapper::queryPlacedPinRoutingMetal(std::unordered_set<std::string>* movable_core_instances,
                                         const ClockWireTechnology* technology) const -> std::optional<std::vector<ClockWireFixedMetal>>
{
  if (_idb_design == nullptr || _idb_design->get_instance_list() == nullptr || _idb_design->get_io_pin_list() == nullptr)
    return std::nullopt;
  if (movable_core_instances != nullptr)
    movable_core_instances->clear();
  std::vector<ClockWireFixedMetal> result;
  const auto append = [&](idb::IdbPin* pin, const std::string& name, const std::string& inst_name, bool hard_obstacle = true) -> void {
    if (pin == nullptr)
      return;
    const auto net = pin->get_net() == nullptr ? pin->get_net_name() : pin->get_net()->get_net_name();
    for (auto* shape : pin->get_port_box_list()) {
      const auto layer = layerId(shape);
      if (!layer)
        continue;
      for (const auto* rect : shape->get_rect_list()) {
        if (rect != nullptr && rect->get_width() > 0 && rect->get_height() > 0) {
          if (!hard_obstacle && movable_core_instances != nullptr) {
            movable_core_instances->insert(inst_name);
            return;
          }
          result.push_back({name, net, {*layer, {rect->get_low_x(), rect->get_low_y(), rect->get_high_x(), rect->get_high_y()}}, inst_name, hard_obstacle});
        }
      }
    }
  };
  for (auto* inst : _idb_design->get_instance_list()->get_instance_list()) {
    if (inst == nullptr || inst->get_pin_list() == nullptr)
      continue;
    const auto status = inst->get_status();
    if (status != idb::IdbPlacementStatus::kPlaced && status != idb::IdbPlacementStatus::kFixed && status != idb::IdbPlacementStatus::kCover)
      continue;
    const bool hard = status != idb::IdbPlacementStatus::kPlaced || inst->get_cell_master() == nullptr || !inst->get_cell_master()->is_core();
    for (auto* pin : inst->get_pin_list()->get_pin_list()) {
      if (pin != nullptr)
        append(pin, inst->get_name() + '/' + pin->get_pin_name(), inst->get_name(), hard);
      if (!hard && movable_core_instances != nullptr && movable_core_instances->contains(inst->get_name()))
        break;
    }
    appendMacroObstructions(*inst, [&](const ClockWirePinMetal& metal) -> void { result.push_back({{}, {}, metal, inst->get_name(), true}); });
  }
  for (auto* pin : _idb_design->get_io_pin_list()->get_pin_list()) {
    if (pin != nullptr)
      append(pin, pin->get_pin_name(), "");
  }
  // The global macro/bypass slabs have no net identity. Only the physical
  // index can exempt a clock from its own fixed trunk on every routing layer.
  if (auto* nets = _idb_design->get_net_list()) {
    for (auto* net : nets->get_net_list()) {
      if (net && (net->has_special_wires() || net->get_wire_list()->get_num())) {
        const auto add_metal = [&](ClockWirePinMetal metal) {
          // Base-layer detours test the actual wire footprint. Upper bypasses
          // already include spacing in their search envelope. The index uses
          // closed boxes, so a gap exactly equal to SPACING remains legal.
          if (technology) {
            for (const auto idx : {technology->horizontal_layer, technology->vertical_layer}) {
              if (idx < technology->layers.size() && technology->layers[idx].id == metal.layer_id) {
                const auto margin = std::max(0, technology->layers[idx].spacing_dbu.value_or(0) - 1);
                metal.rect.xmin -= margin;
                metal.rect.ymin -= margin;
                metal.rect.xmax += margin;
                metal.rect.ymax += margin;
                break;
              }
            }
          }
          result.push_back({{}, net->get_net_name(), metal, {}, true});
        };
        appendFixedMetal(*net->get_special_wire_list(), add_metal);
        // Existing foreign routed nets block a candidate; the index exempts
        // the owner when its own ordinary routing is replaced.
        appendFixedMetal(*net->get_wire_list(), add_metal);
      }
    }
  }
  return result;
}

auto Wrapper::queryClockRouteObstructions(const std::vector<unsigned>& clock_layers, std::optional<double> wire_width_um,
                                          ClockMacroBypassPolicy bypass_policy) const -> ClockRouteObstructions
{
  ClockRouteObstructions result;
  if (_idb_layout == nullptr || _idb_layout->get_layers() == nullptr || _idb_design == nullptr || _idb_design->get_instance_list() == nullptr)
    return result;
  std::vector<idb::IdbLayerRouting*> layers;
  for (auto* raw : _idb_layout->get_layers()->get_routing_layers()) {
    if (auto* layer = dynamic_cast<idb::IdbLayerRouting*>(raw); layer != nullptr)
      layers.push_back(layer);
  }
  std::ranges::sort(layers, {}, &idb::IdbLayerRouting::get_order);
  const auto valid = [&](unsigned configured) -> bool { return configured != 0U && configured <= layers.size(); };
  unsigned first = 0;
  for (const auto configured : clock_layers) {
    if (valid(configured) && (first == 0U || layers[configured - 1U]->get_order() < layers[first - 1U]->get_order()))
      first = configured;
  }
  if (first == 0U)
    return result;

  std::vector<int32_t> vertical_ids;
  std::vector<int32_t> horizontal_ids;
  const auto technology = queryClockWireTechnology(static_cast<int>(valid(clock_layers.front()) ? clock_layers.front() : first), clock_layers);
  const bool capacity_aware = bypass_policy == ClockMacroBypassPolicy::kCapacityAwareUpperBypass;
  std::map<int32_t, int64_t> margins;
  if (technology) {
    const auto low = std::min(technology->horizontal_layer, technology->vertical_layer);
    for (std::size_t i = 0; i < technology->layers.size(); ++i) {
      const auto& layer = technology->layers[i];
      if (capacity_aware && i > low) {
        const auto& via = technology->vias[i - 1];
        if (!via.has_value() || !std::isfinite(via.value().resistance_ohm))
          break;  // No higher layer can be reached across a gap in the via stack.
      }
      const bool eligible = capacity_aware ? layer.macro_bypass_eligible : layer.clock_configured;
      if (eligible && std::ranges::any_of(layer.tracks, [&](const auto& track) -> bool { return track.vertical != layer.horizontal; })) {
        (layer.horizontal ? horizontal_ids : vertical_ids).push_back(layer.id);
        margins.emplace(layer.id, conductorRadius(*technology, i, wire_width_um));
      }
    }
  }
  // Keep the configured obstruction map when the live database cannot supply
  // usable layer/track facts for a direction.
  const bool configured_vertical = vertical_ids.empty();
  const bool configured_horizontal = horizontal_ids.empty();
  for (const auto configured : clock_layers) {
    if (!valid(configured))
      continue;
    auto* layer = layers[configured - 1U];
    if (layer->is_horizontal() ? configured_horizontal : configured_vertical) {
      auto& ids = layer->is_horizontal() ? horizontal_ids : vertical_ids;
      const auto id = static_cast<int32_t>(static_cast<unsigned char>(layer->get_id()));
      if (std::ranges::find(ids, id) == ids.end())
        ids.push_back(id);
    }
  }
  std::vector<MacroRouteObstructions> vertical_macros;
  std::vector<MacroRouteObstructions> horizontal_macros;
  const auto* saturated = technology && capacity_aware ? &collectSaturatedMacroBypassKeepouts(*technology, wire_width_um) : nullptr;
  for (auto* inst : _idb_design->get_instance_list()->get_instance_list()) {
    if (!isPlacedMacro(inst))
      continue;
    auto boxes_by_layer = macroRoutingMetal(*inst);
    if (saturated != nullptr) {
      if (const auto found = saturated->find(inst->get_name()); found != saturated->end()) {
        for (const auto& piece : found->second) {
          boxes_by_layer[piece.layer_id].push_back(piece.rect);
        }
      }
    }
    for (auto& [layer, boxes] : boxes_by_layer) {
      mergeCollinearObstructions(boxes, true);
      mergeCollinearObstructions(boxes, false);
    }
    if (technology)
      appendViaKeepouts(*technology, boxes_by_layer, wire_width_um, result.via_blocked);
    auto* halo = inst->get_halo();
    const bool hard_halo = halo != nullptr && !halo->is_soft();
    // Intersect the metal unions across layers with the same routing direction.
    const auto append_blocked = [&](const std::vector<int32_t>& ids, std::vector<ClockWireRect>& blocked, std::vector<MacroRouteObstructions>& macros,
                                    int32_t lower_halo, int32_t upper_halo, bool across_x) -> void {
      LayerBoxes layer_boxes;
      layer_boxes.reserve(ids.size());
      for (const auto id : ids) {
        const auto found = boxes_by_layer.find(id);
        if (found == boxes_by_layer.end()) {
          return;
        }
        auto& boxes = layer_boxes.emplace_back(found->second);
        if (const auto margin = margins.find(id); technology && margin != margins.end()) {
          const auto r = margin->second;
          for (auto& box : boxes)
            box = centerlineKeepout(box, {-r, -r, r, r}, *technology);
        }
      }
      if (layer_boxes.empty()) {
        return;
      }
      std::vector<ClockWireRect> common;
      if (layer_boxes.size() == 1) {
        common = std::move(layer_boxes.front());
      } else if (technology) {
        std::vector<std::span<const ClockWireRect>> views(layer_boxes.begin(), layer_boxes.end());
        common = IntersectClockWireBlockedLayers(views, across_x);
      } else {
        common = intersectObstructionFaces(layer_boxes);
      }
      if (common.empty()) {
        return;
      }
      blocked.insert(blocked.end(), common.begin(), common.end());
      const auto bounds = obstructionBounds(common);
      if (layer_boxes.size() == 1 || !technology) {
        layer_boxes.clear();
        layer_boxes.push_back(std::move(common));
      }
      const auto route_halo = routeHaloDistance(inst->get_route_halo(), ids, layers);
      macros.push_back({bounds, std::move(layer_boxes), std::max<int64_t>(route_halo, lower_halo), std::max<int64_t>(route_halo, upper_halo)});
    };
    append_blocked(vertical_ids, result.vertical_blocked, vertical_macros, hard_halo ? halo->get_extend_lef() : 0, hard_halo ? halo->get_extend_right() : 0,
                   false);
    append_blocked(horizontal_ids, result.horizontal_blocked, horizontal_macros, hard_halo ? halo->get_extend_bottom() : 0,
                   hard_halo ? halo->get_extend_top() : 0, true);
  }
  appendPinchedChannels(vertical_macros, true, result.vertical_blocked);
  appendPinchedChannels(horizontal_macros, false, result.horizontal_blocked);
  if (technology) {
    result.vertical_blocked = BuildClockWireBlockedSlabs(result.vertical_blocked, false);
    result.horizontal_blocked = BuildClockWireBlockedSlabs(result.horizontal_blocked, true);
    result.via_blocked = BuildClockViaBlockedSlabs(result.via_blocked);
  } else {
    for (auto* blocked : {&result.vertical_blocked, &result.horizontal_blocked, &result.via_blocked}) {
      mergeCollinearObstructions(*blocked, true, true);
      mergeCollinearObstructions(*blocked, false, true);
    }
  }
  return result;
}

auto Wrapper::queryClockPinAccess(const std::string& inst_name, const std::string& master_name, const std::string& pin_name, const Point<int>& canonical,
                                  std::optional<CellOrientation> orientation) const -> std::optional<std::vector<ClockWirePinMetal>>
{
  if (!orientation) {
    if (_idb_design == nullptr)
      return std::nullopt;
    if (master_name.empty()) {
      return copyPlacedPin(_idb_design->get_io_pin_list()->find_pin(pin_name), canonical);
    }
    auto* inst = _idb_design->get_instance_list()->find_instance(inst_name);
    if (inst == nullptr || inst->get_cell_master() == nullptr || inst->get_cell_master()->get_name() != master_name)
      return std::nullopt;
    return copyPlacedPin(inst->get_pin_by_term(pin_name), canonical);
  }
  if (_idb_layout == nullptr || _idb_layout->get_cell_master_list() == nullptr)
    return std::nullopt;
  auto* master = _idb_layout->get_cell_master_list()->find_cell_master(master_name);
  auto* term = master == nullptr ? nullptr : master->findTerm(pin_name);
  if (term == nullptr || master->get_width() == 0 || master->get_height() == 0
      || master->get_width() > static_cast<uint32_t>(std::numeric_limits<int32_t>::max())
      || master->get_height() > static_cast<uint32_t>(std::numeric_limits<int32_t>::max()))
    return std::nullopt;
  auto average = term->get_average_position();
  ClockCellGeometry geometry{.width_dbu = static_cast<int32_t>(master->get_width()),
                             .height_dbu = static_cast<int32_t>(master->get_height()),
                             .input_offset_dbu = Point<int>(average.get_x(), average.get_y()),
                             .output_offset_dbu = Point<int>(average.get_x(), average.get_y()),
                             .site_name = {},
                             .symmetry_x = master->is_symmetry_x(),
                             .symmetry_y = master->is_symmetry_y(),
                             .symmetry_r90 = master->is_symmetry_R90()};
  const auto reference = OrientClockCellGeometry(geometry, *orientation);
  if (!reference)
    return std::nullopt;
  const auto dx = static_cast<int64_t>(canonical.get_x()) - reference->input_offset_dbu.get_x();
  const auto dy = static_cast<int64_t>(canonical.get_y()) - reference->input_offset_dbu.get_y();
  std::vector<ClockWirePinMetal> result;
  for (auto* port : term->get_port_list()) {
    if (port == nullptr)
      continue;
    for (auto* shape : port->get_layer_shape()) {
      const auto layer = layerId(shape);
      if (!layer)
        continue;
      for (const auto* rect : shape->get_rect_list()) {
        if (rect == nullptr || rect->get_width() <= 0 || rect->get_height() <= 0)
          continue;
        geometry.input_offset_dbu = Point<int>(rect->get_low_x(), rect->get_low_y());
        geometry.output_offset_dbu = Point<int>(rect->get_high_x(), rect->get_high_y());
        const auto oriented = OrientClockCellGeometry(geometry, *orientation);
        if (!oriented)
          return std::nullopt;
        const auto a = oriented->input_offset_dbu;
        const auto b = oriented->output_offset_dbu;
        result.push_back({*layer,
                          {std::min(a.get_x(), b.get_x()) + dx, std::min(a.get_y(), b.get_y()) + dy, std::max(a.get_x(), b.get_x()) + dx,
                           std::max(a.get_y(), b.get_y()) + dy}});
      }
    }
  }
  return result.empty() ? std::nullopt : std::optional{std::move(result)};
}
}  // namespace icts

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
#include <omp.h>

#include <algorithm>
#include <array>
#include <bit>
#include <boost/container/small_vector.hpp>
#include <boost/polygon/polygon.hpp>
#include <cmath>
#include <cstdint>
#include <exception>
#include <iterator>
#include <limits>
#include <map>
#include <optional>
#include <ranges>
#include <span>
#include <string>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <vector>

#include "CtsDesignSource.hh"
#include "Wrapper.hh"
#include "boost/geometry/algorithms/intersects.hpp"
#include "boost/geometry/geometries/box.hpp"
#include "boost/geometry/geometries/point.hpp"
#include "boost/geometry/index/rtree.hpp"
#include "boost/geometry/strategies/strategies.hpp"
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

auto appendConnectedTrunk(std::vector<std::vector<ClockWirePinMetal>>& groups, std::vector<ClockWirePinMetal>& access) -> void
{
  // Flood only from actual terminal metal. Separate path legs and RECTs
  // require contact, while both landings of one via are connected.
  using Index = bgi::rtree<std::pair<IndexBox, size_t>, bgi::quadratic<16>>;
  std::map<int32_t, Index> layers;
  for (std::size_t index = 0; index < groups.size(); ++index)
    for (const auto& metal : groups[index])
      layers[metal.layer_id].insert({indexBox(metal.rect), index});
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
  int64_t route_halo = 0;
  std::vector<ClockWireRect> saturated_faces;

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

auto routeHaloDistance(const CtsMacroShapes& macro, const std::vector<int32_t>& ids, const std::vector<ClockWireLayer>& layers) -> int64_t
{
  if (macro.distance <= 0)
    return 0;
  // The obstruction map rules out a direction only when every usable layer is blocked.
  const bool covers_direction = std::ranges::all_of(ids, [&](int32_t id) {
    return std::ranges::any_of(layers, [&](const auto& layer) { return layer.id == id && macro.low_order <= layer.order && layer.order <= macro.high_order; });
  });
  return covers_direction ? macro.distance : 0;
}

auto appendPinchedChannels(std::vector<MacroRouteObstructions>& macros, bool vertical, std::vector<ClockWireRect>& blocked, bool placement_halo_only) -> void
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
      const auto route_reach = lower.route_halo + upper.route_halo;
      const auto full_reach = std::max(lower.route_halo, lower.upper_halo) + std::max(upper.route_halo, upper.lower_halo);
      const auto reach = placement_halo_only ? full_reach : route_reach;
      if (&lower == &upper || reach <= 0 || (placement_halo_only && full_reach <= route_reach)) {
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
          const auto gap = b.xmin - a.xmax;
          if (gap <= 0 || gap > reach || (placement_halo_only && gap <= route_reach) || overlap_low >= overlap_high)
            continue;
          // Include the already blocked faces in the shared strip. The route index uses
          // open bounds, so a gap-only rectangle would leave a seam at either face.
          blocked.push_back(across_channel({a.xmin, overlap_low, b.xmax, overlap_high}));
        }
      }
    }
  }
}

auto appendSaturatedSlits(std::span<const MacroRouteObstructions> macros, bool vertical, const ClockWireTechnology& technology, const std::vector<int32_t>& ids,
                          std::vector<ClockWireRect>& blocked) -> void
{
  std::vector<const ClockWireLayer*> layers;
  int64_t pitch = std::numeric_limits<int64_t>::max();
  for (const auto& layer : technology.layers) {
    if (layer.preferred_pitch_dbu > 0 && std::ranges::find(ids, layer.id) != ids.end()) {
      pitch = std::min<int64_t>(pitch, layer.preferred_pitch_dbu);
      layers.push_back(&layer);
    }
  }
  if (layers.empty()) {
    return;
  }
  const auto across = [vertical](const ClockWireRect& box) { return vertical ? box : ClockWireRect{box.ymin, box.xmin, box.ymax, box.xmax}; };
  using Face = std::pair<IndexBox, std::size_t>;
  std::vector<Face> faces;
  for (std::size_t macro = 0; macro < macros.size(); ++macro) {
    for (const auto& face : macros[macro].saturated_faces) {
      faces.emplace_back(indexBox(across(face)), macro);
    }
  }
  // Index the facing edges so only nearby, overlapping faces compete for a track.
  const auto near_edge = [](const Face& face) {
    auto edge = face.first;
    edge.max_corner().set<0>(edge.min_corner().get<0>());
    return edge;
  };
  std::vector<Face> edges;
  edges.reserve(faces.size());
  for (const auto& face : faces) {
    edges.emplace_back(near_edge(face), face.second);
  }
  const bgi::rtree<Face, bgi::quadratic<16>> index(edges.begin(), edges.end());
  for (const auto& [face, owner] : faces) {
    const auto low = face.max_corner().get<0>();
    const auto ymin = face.min_corner().get<1>();
    const auto ymax = face.max_corner().get<1>();
    const auto window = indexBox({low + 1, ymin, low + pitch, ymax});
    for (auto it = index.qbegin(bgi::intersects(window)); it != index.qend(); ++it) {
      const auto high = it->first.min_corner().get<0>();
      const auto bottom = std::max(ymin, it->first.min_corner().get<1>());
      const auto top = std::min(ymax, it->first.max_corner().get<1>());
      if (it->second == owner || bottom >= top || high - low >= pitch
          || std::ranges::any_of(layers, [&](const ClockWireLayer* layer) { return NearestClockTrack(*layer, vertical, low, low, high).has_value(); })) {
        continue;
      }
      // Absorb the shared faces into the open obstruction without widening its span.
      blocked.push_back(across({low - 1, bottom, high + 1, top}));
    }
  }
}

// ClockRouteObstacles treats its stored bounds as open. At an integer
// center just outside a closed physical keepout there is one DBU of room.
auto physicalCenterlineKeepout(const ClockWireRect& metal, const ClockWireRect& footprint) -> ClockWireRect
{
  return {metal.xmin - footprint.xmax - 1, metal.ymin - footprint.ymax - 1, metal.xmax - footprint.xmin + 1, metal.ymax - footprint.ymin + 1};
}

auto centerlineKeepout(const ClockWireRect& metal, const ClockWireRect& footprint, const ClockWireTechnology& technology) -> ClockWireRect
{
  const auto result = physicalCenterlineKeepout(metal, footprint);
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
  if (!_source || technology.horizontal_layer >= technology.layers.size() || technology.vertical_layer >= technology.layers.size())
    return {};
  const auto h = technology.horizontal_layer;
  const auto v = technology.vertical_layer;
  ClockRouteObstructions result;
  for (const auto& metal : _source->queryMacroObstructions(false)) {
    if (metal.layer_id != technology.layers[h].id && metal.layer_id != technology.layers[v].id)
      continue;
    const bool horizontal = metal.layer_id == technology.layers[h].id;
    const auto margin = conductorRadius(technology, horizontal ? h : v, width_um);
    auto& blocked = horizontal ? result.horizontal_blocked : result.vertical_blocked;
    blocked.push_back(centerlineKeepout(metal.rect, {-margin, -margin, margin, margin}, technology));
  }
  for (auto* blocked : {&result.horizontal_blocked, &result.vertical_blocked}) {
    mergeCollinearObstructions(*blocked, true, false);
    mergeCollinearObstructions(*blocked, false, false);
  }
  return result;
}

auto Wrapper::collectFixedMacroObstructions() const -> std::vector<ClockWirePinMetal>
{
  return _source ? _source->queryMacroObstructions(true) : std::vector<ClockWirePinMetal>{};
}

auto Wrapper::collectSpecialNetRoutingMetal() const -> const std::vector<ClockWirePinMetal>&
{
  if (!_special_net_routing_metal)
    _special_net_routing_metal.emplace(_source ? _source->querySpecialNetMetal() : std::vector<ClockWirePinMetal>{});
  return *_special_net_routing_metal;
}

auto Wrapper::collectSaturatedMacroBypassKeepouts(const ClockWireTechnology& technology, std::optional<double> wire_width_um) const
    -> const MacroBypassKeepouts&
{
  static const MacroBypassKeepouts empty;
  if (!_source || technology.dbu_per_um <= 0 || std::ranges::none_of(technology.layers, isUpperBypassLayer)) {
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
  const auto instances = _source->queryMacroShapes();
  if (!instances.empty()) {
    const auto& bounds = placedSignalNetBounds();
    auto boxes = bounds | std::views::transform(indexBox);
    const BoxIndex signal(boxes.begin(), boxes.end());
    MetalByLayer special;
    for (const auto& piece : collectSpecialNetRoutingMetal()) {
      special[piece.layer_id].push_back(piece.rect);
    }
    const auto authority = queryConfiguredSignalRoutingAuthority();
    const auto dbu_per_um = technology.dbu_per_um;
    for (const auto& inst : instances) {
      const auto& macro = inst.metal;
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
          auto& blocked = keepouts[inst.name];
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
                                         const std::unordered_set<std::string_view>* relevant_instances, const ClockWireTechnology* technology) const
    -> std::optional<std::vector<ClockWireFixedMetal>>
{
  if (!_source)
    return std::nullopt;
  auto result = _source->queryPlacedMetal(movable_core_instances, relevant_instances);
  if (result && technology) {
    for (auto& piece : *result) {
      if (!piece.pin_name.empty() || !piece.inst_name.empty())
        continue;
      // Only foreign pre-routed metal needs the base-layer spacing margin.
      // The index uses closed boxes; a gap of exactly SPACING is legal.
      auto& metal = piece.metal;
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
  }
  return result;
}

auto Wrapper::queryClockRouteObstructions(const std::vector<unsigned>& clock_layers, std::optional<double> wire_width_um,
                                          ClockMacroBypassPolicy bypass_policy) const -> ClockRouteObstructions
{
  const std::scoped_lock cache_guard(_clock_route_obstruction_mutex);
  const RouteObstructionKey key{clock_layers, wire_width_um ? std::optional{std::bit_cast<std::uint64_t>(*wire_width_um)} : std::nullopt, bypass_policy};
  ClockRouteObstructions result;
  if (!_source)
    return result;
  auto macros = _source->queryMacroShapes();
  const auto workers = static_cast<int>(queryParallelWorkerCount());
  // Compare the exact live inputs before reusing geometry after an edit.
  std::vector<int64_t> geometry;
  geometry.push_back(static_cast<int64_t>(macros.size()));
  for (const auto& inst : macros) {
    geometry.insert(geometry.end(),
                    {static_cast<int64_t>(inst.instance), static_cast<int64_t>(inst.master), inst.orientation, inst.origin.get_x(), inst.origin.get_y(),
                     inst.left, inst.bottom, inst.right, inst.top, inst.distance, inst.low_order, inst.high_order, static_cast<int64_t>(inst.metal.size())});
    for (const auto& [layer, boxes] : inst.metal) {
      geometry.insert(geometry.end(), {layer, static_cast<int64_t>(boxes.size())});
      for (const auto& box : boxes) {
        geometry.insert(geometry.end(), {box.xmin, box.ymin, box.xmax, box.ymax});
      }
    }
  }
  if (geometry == _clock_route_macro_geometry) {
    if (const auto cached = _clock_route_obstructions.find(key); cached != _clock_route_obstructions.end()) {
      return cached->second;
    }
  } else {
    _clock_route_obstructions.clear();
    if (!_clock_route_macro_geometry.empty()) {
      _clock_bypass_cache.reset();
    }
    _clock_route_macro_geometry = std::move(geometry);
  }
  if (macros.empty()) {
    return result;
  }
  const auto layers = _source->queryRoutingStack().layers;
  const auto valid = [&](unsigned configured) -> bool { return configured != 0U && configured <= layers.size(); };
  unsigned first = 0;
  for (const auto configured : clock_layers) {
    if (valid(configured) && (first == 0U || layers[configured - 1U].order < layers[first - 1U].order))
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
    const auto& layer = layers[configured - 1U];
    if (layer.horizontal ? configured_horizontal : configured_vertical) {
      auto& ids = layer.horizontal ? horizontal_ids : vertical_ids;
      const auto id = layer.id;
      if (std::ranges::find(ids, id) == ids.end())
        ids.push_back(id);
    }
  }
  std::vector<MacroRouteObstructions> vertical_macros;
  std::vector<MacroRouteObstructions> horizontal_macros;
  const auto* saturated = technology && capacity_aware ? &collectSaturatedMacroBypassKeepouts(*technology, wire_width_um) : nullptr;
  struct MacroMetal
  {
    MetalByLayer original;
    MetalByLayer merged;
  };
  using MacroKey = std::pair<uint64_t, int>;
  std::map<MacroKey, std::shared_ptr<const MacroMetal>> master_metal;
  std::mutex master_mutex;
  struct MacroResult
  {
    ClockRouteObstructions obstructions;
    std::vector<MacroRouteObstructions> vertical;
    std::vector<MacroRouteObstructions> horizontal;
    std::exception_ptr error;
  };
  const auto collect_macro = [&](std::size_t index, MacroResult& output) {
    auto& inst = macros[index];
    auto boxes_by_layer = std::move(inst.metal);
    const auto& origin = inst.origin;
    const auto translate = [](MetalByLayer& metal, int64_t x, int64_t y) {
      for (auto& [layer, boxes] : metal) {
        for (auto& box : boxes) {
          box.xmin += x;
          box.xmax += x;
          box.ymin += y;
          box.ymax += y;
        }
      }
    };
    const auto merge = [](MetalByLayer& metal) {
      for (auto& [layer, boxes] : metal) {
        mergeCollinearObstructions(boxes, true);
        mergeCollinearObstructions(boxes, false);
      }
    };
    const std::vector<ClockWirePinMetal>* added_metal = nullptr;
    if (saturated != nullptr) {
      if (const auto found = saturated->find(inst.name); found != saturated->end()) {
        added_metal = &found->second;
      }
    }
    if (added_metal == nullptr) {
      const int64_t x = origin.get_x();
      const int64_t y = origin.get_y();
      translate(boxes_by_layer, -x, -y);
      const MacroKey master{inst.master, inst.orientation};
      std::shared_ptr<const MacroMetal> prepared;
      {
        const std::scoped_lock lock(master_mutex);
        if (const auto found = master_metal.find(master); found != master_metal.end()) {
          prepared = found->second;
        }
      }
      if (prepared && prepared->original == boxes_by_layer) {
        boxes_by_layer = prepared->merged;
      } else if (!prepared) {
        auto prototype = std::make_shared<MacroMetal>();
        prototype->original = boxes_by_layer;
        merge(boxes_by_layer);
        prototype->merged = boxes_by_layer;
        const std::scoped_lock lock(master_mutex);
        master_metal.try_emplace(master, std::move(prototype));
      } else {
        // Per-instance shapes can override a master's metal.
        merge(boxes_by_layer);
      }
      translate(boxes_by_layer, x, y);
    } else {
      if (added_metal != nullptr) {
        for (const auto& piece : *added_metal) {
          boxes_by_layer[piece.layer_id].push_back(piece.rect);
        }
      }
      merge(boxes_by_layer);
    }
    if (technology)
      appendViaKeepouts(*technology, boxes_by_layer, wire_width_um, output.obstructions.via_blocked);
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
      std::vector<ClockWireRect> saturated_faces;
      if (added_metal != nullptr) {
        const auto first
            = std::ranges::find_if(*added_metal, [&](const ClockWirePinMetal& metal) { return std::ranges::find(ids, metal.layer_id) != ids.end(); });
        if (first != added_metal->end()) {
          // All saturated upper layers of this direction carry copies of the
          // same footprint. Use the smallest eligible clearance to test the
          // physical slit before rounding the obstruction to the base grid.
          const auto radius = [&] {
            int64_t minimum = std::numeric_limits<int64_t>::max();
            for (const auto id : ids) {
              const auto margin = margins.find(id);
              minimum = std::min(minimum, margin == margins.end() ? 0 : margin->second);
            }
            return minimum;
          }();
          for (const auto& metal : *added_metal) {
            if (metal.layer_id == first->layer_id) {
              saturated_faces.push_back(physicalCenterlineKeepout(metal.rect, {-radius, -radius, radius, radius}));
            }
          }
        }
      }
      if (layer_boxes.size() == 1 || !technology) {
        layer_boxes.clear();
        layer_boxes.push_back(std::move(common));
      }
      const auto route_halo = routeHaloDistance(inst, ids, layers);
      macros.push_back({bounds, std::move(layer_boxes), lower_halo, upper_halo, route_halo, std::move(saturated_faces)});
    };
    append_blocked(vertical_ids, output.obstructions.vertical_blocked, output.vertical, inst.left, inst.right, false);
    append_blocked(horizontal_ids, output.obstructions.horizontal_blocked, output.horizontal, inst.bottom, inst.top, true);
  };
  const auto append = [](auto& dst, auto& src) { dst.insert(dst.end(), std::make_move_iterator(src.begin()), std::make_move_iterator(src.end())); };
  constexpr std::size_t macro_batch_size = 128U;
  for (std::size_t first_macro = 0; first_macro < macros.size(); first_macro += macro_batch_size) {
    std::vector<MacroResult> batch(std::min(macro_batch_size, macros.size() - first_macro));
#pragma omp parallel for schedule(dynamic, 1) num_threads(workers) if (!omp_in_parallel() && workers > 1 && batch.size() > 1)
    for (std::ptrdiff_t i = 0; i < std::ssize(batch); ++i) {
      try {
        collect_macro(first_macro + i, batch[i]);
      } catch (...) {
        batch[i].error = std::current_exception();
      }
    }
    for (auto& macro : batch) {
      if (macro.error) {
        std::rethrow_exception(macro.error);
      }
      append(result.vertical_blocked, macro.obstructions.vertical_blocked);
      append(result.horizontal_blocked, macro.obstructions.horizontal_blocked);
      append(result.via_blocked, macro.obstructions.via_blocked);
      append(vertical_macros, macro.vertical);
      append(horizontal_macros, macro.horizontal);
    }
  }
  appendPinchedChannels(vertical_macros, true, result.vertical_blocked, false);
  appendPinchedChannels(horizontal_macros, false, result.horizontal_blocked, false);
  if (capacity_aware && technology) {
    appendSaturatedSlits(vertical_macros, true, *technology, vertical_ids, result.vertical_blocked);
    appendSaturatedSlits(horizontal_macros, false, *technology, horizontal_ids, result.horizontal_blocked);
  }
  const auto physical_vertical_count = result.vertical_blocked.size();
  const auto physical_horizontal_count = result.horizontal_blocked.size();
  appendPinchedChannels(vertical_macros, true, result.vertical_blocked, true);
  appendPinchedChannels(horizontal_macros, false, result.horizontal_blocked, true);
  result.has_placement_halo_pinch = result.vertical_blocked.size() > physical_vertical_count || result.horizontal_blocked.size() > physical_horizontal_count;
  const auto finalize_blocked = [&](std::vector<ClockWireRect>& rects, bool across_x) -> void {
    if (technology) {
      rects = BuildClockWireBlockedSlabs(rects, across_x);
    } else {
      mergeCollinearObstructions(rects, true, true);
      mergeCollinearObstructions(rects, false, true);
    }
  };
  if (result.has_placement_halo_pinch) {
    result.physical_vertical_blocked.assign(result.vertical_blocked.begin(),
                                            result.vertical_blocked.begin() + static_cast<std::ptrdiff_t>(physical_vertical_count));
    result.physical_horizontal_blocked.assign(result.horizontal_blocked.begin(),
                                              result.horizontal_blocked.begin() + static_cast<std::ptrdiff_t>(physical_horizontal_count));
    finalize_blocked(result.physical_vertical_blocked, false);
    finalize_blocked(result.physical_horizontal_blocked, true);
  }
  finalize_blocked(result.vertical_blocked, false);
  finalize_blocked(result.horizontal_blocked, true);
  if (technology) {
    result.via_blocked = BuildClockViaBlockedSlabs(result.via_blocked);
  } else {
    mergeCollinearObstructions(result.via_blocked, true, true);
    mergeCollinearObstructions(result.via_blocked, false, true);
  }
  return _clock_route_obstructions.try_emplace(key, std::move(result)).first->second;
}

auto Wrapper::queryClockPinAccess(const std::string& inst_name, const std::string& master_name, const std::string& pin_name, const Point<int>& canonical,
                                  std::optional<CellOrientation> orientation) const -> std::optional<std::vector<ClockWirePinMetal>>
{
  if (!_source)
    return std::nullopt;
  auto pin = _source->queryPinShapes(inst_name, master_name, pin_name, orientation.has_value());
  if (!pin || pin->metal.empty())
    return std::nullopt;
  if (!orientation) {
    const auto dx = static_cast<int64_t>(canonical.get_x()) - pin->anchor.get_x();
    const auto dy = static_cast<int64_t>(canonical.get_y()) - pin->anchor.get_y();
    for (auto& metal : pin->metal) {
      metal.rect.xmin += dx;
      metal.rect.xmax += dx;
      metal.rect.ymin += dy;
      metal.rect.ymax += dy;
    }
    if (dx == 0 && dy == 0 && !pin->trunk.empty())
      appendConnectedTrunk(pin->trunk, pin->metal);
    return std::move(pin->metal);
  }
  auto& geometry = pin->geometry;
  const auto reference = OrientClockCellGeometry(geometry, *orientation);
  if (!reference)
    return std::nullopt;
  const auto dx = static_cast<int64_t>(canonical.get_x()) - reference->input_offset_dbu.get_x();
  const auto dy = static_cast<int64_t>(canonical.get_y()) - reference->input_offset_dbu.get_y();
  std::vector<ClockWirePinMetal> result;
  for (const auto& metal : pin->metal) {
    const auto& rect = metal.rect;
    geometry.input_offset_dbu = Point<int>(static_cast<int>(rect.xmin), static_cast<int>(rect.ymin));
    geometry.output_offset_dbu = Point<int>(static_cast<int>(rect.xmax), static_cast<int>(rect.ymax));
    const auto oriented = OrientClockCellGeometry(geometry, *orientation);
    if (!oriented)
      return std::nullopt;
    const auto a = oriented->input_offset_dbu;
    const auto b = oriented->output_offset_dbu;
    result.push_back(
        {metal.layer_id,
         {std::min(a.get_x(), b.get_x()) + dx, std::min(a.get_y(), b.get_y()) + dy, std::max(a.get_x(), b.get_x()) + dx, std::max(a.get_y(), b.get_y()) + dy}});
  }
  return result.empty() ? std::nullopt : std::optional{std::move(result)};
}
}  // namespace icts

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

#include "IdbCellMaster.h"
#include "IdbDesign.h"
#include "IdbInstance.h"
#include "IdbLayer.h"
#include "IdbLayerShape.h"
#include "IdbLayout.h"
#include "IdbNet.h"
#include "IdbOrientTransform.h"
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
auto visitRoutingShape(const idb::IdbPin::PortShape& port, const auto& visit) -> bool
{
  if (const auto layer = layerId(port.shape)) {
    for (auto* rect : port.shape->get_rect_list()) {
      if (rect != nullptr) {
        const auto placed = port.transform(rect);
        if (const auto bounds = routingRect(&placed); bounds && visit(ClockWirePinMetal{*layer, *bounds})) {
          return true;
        }
      }
    }
  }
  return false;
}
auto appendRoutingShape(const idb::IdbPin::PortShape& port, const auto& append) -> void
{
  visitRoutingShape(port, [&](const ClockWirePinMetal& metal) {
    append(metal);
    return false;
  });
}
auto isPowerOrGround(idb::IdbTerm* term) -> bool
{
  return term->is_power() || term->is_ground() || term->is_pdn();
}
using MasterPinOrder = std::unordered_map<idb::IdbCellMaster*, std::vector<idb::IdbTerm*>>;
auto visitInstancePins(idb::IdbInstance& inst, MasterPinOrder& pin_orders, const auto& visit) -> void
{
  const auto& existing = inst.get_existing_pin_list()->get_pin_list();
  const auto visit_existing = [&] {
    for (auto* pin : existing) {
      if (pin != nullptr && visit(pin, nullptr)) {
        return;
      }
    }
  };
  auto* master = inst.get_cell_master();
  if (master == nullptr) {
    visit_existing();
    return;
  }
  const auto [order, inserted] = pin_orders.try_emplace(master);
  if (inserted) {
    auto terms = master->get_term_list();
    if (std::ranges::any_of(terms, isPowerOrGround)) {
      order->second = std::move(terms);
    }
  }
  const auto& terms = order->second;
  const auto term_of = [](auto* pin) { return pin == nullptr ? nullptr : pin->get_term(); };
  if (terms.empty() || (existing.size() >= terms.size() && std::ranges::equal(terms, std::span(existing).first(terms.size()), {}, std::identity{}, term_of))) {
    visit_existing();
    return;
  }
  // iDB restores master term order when it materializes the pending pins.
  // Consume the first matching existing pin for each term and leave extra pins in their original order.
  boost::container::small_vector<idb::IdbPin*, 16U> remaining(existing.begin(), existing.end());
  for (auto* term : terms) {
    const auto pin = std::ranges::find_if(remaining, [&](auto* candidate) { return candidate != nullptr && candidate->get_term() == term; });
    if (pin != remaining.end()) {
      if (visit(*pin, nullptr)) {
        return;
      }
      remaining.erase(pin);
    } else if (isPowerOrGround(term) && visit(nullptr, term)) {
      return;
    }
  }
  for (auto* pin : remaining) {
    if (pin != nullptr && visit(pin, nullptr)) {
      return;
    }
  }
}
auto visitTermShapes(idb::IdbInstance& inst, idb::IdbTerm& term, const auto& visit) -> bool
{
  const auto* master = inst.get_cell_master();
  idb::IdbPin::PortShape placed{nullptr, inst.get_coordinate(), inst.get_orient(), static_cast<int32_t>(master->get_width()),
                                static_cast<int32_t>(master->get_height())};
  for (auto* port : term.get_port_list()) {
    for (auto* shape : port->get_layer_shape()) {
      placed.shape = shape;
      if (visit(placed)) {
        return true;
      }
    }
  }
  return false;
}
auto visitPinShapes(idb::IdbInstance& inst, idb::IdbPin* pin, idb::IdbTerm* term, const auto& visit) -> bool
{
  if (pin == nullptr) {
    return visitTermShapes(inst, *term, visit);
  }
  bool done = false;
  pin->visit_port_shapes([&](const idb::IdbPin::PortShape& port) {
    if (!done) {
      done = visit(port);
    }
  });
  return done;
}
auto appendFixedMetal(const auto& wires, const auto& append) -> void
{
  for (auto* wire : wires) {
    if (!wire)
      continue;
    for (auto* segment : wire->segments()) {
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
  inst.visit_obs_shapes([&](const idb::IdbPin::PortShape& obs) { appendRoutingShape(obs, append); });
}
auto isPlacedMacro(idb::IdbInstance* inst) -> bool
{
  return inst != nullptr && inst->get_cell_master() != nullptr && !inst->get_cell_master()->is_core()
         && (inst->is_placed() || inst->is_fixed() || inst->is_cover());
}
auto macroRoutingMetal(idb::IdbInstance& inst, MasterPinOrder& pin_orders) -> MetalByLayer
{
  MetalByLayer result;
  const auto append = [&](const ClockWirePinMetal& metal) -> void { result[metal.layer_id].push_back(metal.rect); };
  inst.visit_obs_shapes([&](const idb::IdbPin::PortShape& obs) { appendRoutingShape(obs, append); });
  // A pin occupies tracks even where the macro OBS leaves an access opening.
  visitInstancePins(inst, pin_orders, [&](idb::IdbPin* pin, idb::IdbTerm* term) {
    return visitPinShapes(inst, pin, term, [&](const auto& port) {
      appendRoutingShape(port, append);
      return false;
    });
  });
  return result;
}
auto copyPlacedMetal(const Point<int>& canonical, idb::IdbCoordinate<int32_t> average, const auto& visit_shapes)
    -> std::optional<std::vector<ClockWirePinMetal>>
{
  const auto dx = static_cast<int64_t>(canonical.get_x()) - average.get_x();
  const auto dy = static_cast<int64_t>(canonical.get_y()) - average.get_y();
  std::vector<ClockWirePinMetal> result;
  visit_shapes([&](const idb::IdbPin::PortShape& port) {
    appendRoutingShape(port, [&](ClockWirePinMetal metal) {
      metal.rect.xmin += dx;
      metal.rect.xmax += dx;
      metal.rect.ymin += dy;
      metal.rect.ymax += dy;
      result.push_back(metal);
    });
  });
  return result.empty() ? std::nullopt : std::optional{std::move(result)};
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
  for (auto* wire : net.special_wires()) {
    for (auto* segment : wire->segments()) {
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
        appendRoutingShape({&bottom}, append);
        appendRoutingShape({&top}, append);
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
  if (pin == nullptr || pin->get_average_coordinate() == nullptr) {
    return std::nullopt;
  }
  auto result = copyPlacedMetal(canonical, *pin->get_average_coordinate(), [&](const auto& visit) { pin->visit_port_shapes(visit); });
  // Only the placed pin can touch the fixed trunk at its original coordinates.
  if (auto* net = pin->get_net(); result && net && net->has_special_wires() && canonical.get_x() == pin->get_average_coordinate()->get_x()
                                  && canonical.get_y() == pin->get_average_coordinate()->get_y()) {
    appendConnectedTrunk(*net, *result);
  }
  return result;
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

template <typename Across>
auto appendChannelOverlap(MacroRouteObstructions& lower, MacroRouteObstructions& upper, int64_t reach, int64_t route_reach, bool placement_halo_only,
                          const Across& across, std::vector<ClockWireRect>& blocked) -> void
{
  for (const auto& first : lower.channelBoxes()) {
    const auto a = across(first);
    for (const auto& second : upper.channelBoxes()) {
      const auto b = across(second);
      const auto overlap_low = std::max(a.ymin, b.ymin);
      const auto overlap_high = std::min(a.ymax, b.ymax);
      const auto gap = b.xmin - a.xmax;
      if (gap <= 0 || gap > reach || (placement_halo_only && gap <= route_reach) || overlap_low >= overlap_high) {
        continue;
      }
      blocked.push_back(across(ClockWireRect{a.xmin, overlap_low, b.xmax, overlap_high}));
    }
  }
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
  using IndexedMacro = std::pair<IndexBox, std::size_t>;
  std::vector<IndexedMacro> macro_boxes;
  macro_boxes.reserve(macros.size());
  for (std::size_t index = 0U; index < macros.size(); ++index) {
    macro_boxes.emplace_back(indexBox(across_channel(macros[index].bounds)), index);
  }
  const bgi::rtree<IndexedMacro, bgi::quadratic<16>> macro_index(macro_boxes.begin(), macro_boxes.end());
  for (std::size_t lower_id = 0U; lower_id < macros.size(); ++lower_id) {
    auto& lower = macros[lower_id];
    const auto lower_bounds = across_channel(lower.bounds);

    const auto max_reach = std::numeric_limits<int64_t>::max() / 4;
    const IndexBox query{IndexPoint{lower_bounds.xmin, lower_bounds.ymin}, IndexPoint{lower_bounds.xmax + std::max<int64_t>(0, max_reach), lower_bounds.ymax}};
    std::vector<std::size_t> upper_ids;
    for (auto it = macro_index.qbegin(bgi::intersects(query)); it != macro_index.qend(); ++it) {
      upper_ids.push_back(it->second);
    }
    std::ranges::sort(upper_ids);
    upper_ids.erase(std::ranges::unique(upper_ids).begin(), upper_ids.end());
    for (const auto upper_id : upper_ids) {
      if (upper_id <= lower_id) {
        continue;
      }
      auto& upper = macros[upper_id];
      const auto route_reach = lower.route_halo + upper.route_halo;
      const auto full_reach = std::max(lower.route_halo, lower.upper_halo) + std::max(upper.route_halo, upper.lower_halo);
      const auto reach = full_reach;
      if (reach <= 0 || (placement_halo_only && full_reach >= route_reach)) {
        continue;
      }
      const auto upper_bounds = across_channel(upper.bounds);
      if (lower_bounds.xmin >= upper_bounds.xmax || upper_bounds.xmin - lower_bounds.xmax > reach
          || std::max(lower_bounds.ymin, upper_bounds.ymin) >= std::min(lower_bounds.ymax, upper_bounds.ymax)) {
        continue;
      }
      appendChannelOverlap(lower, upper, reach, route_reach, placement_halo_only, across_channel, blocked);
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
    appendMacroObstructions(*inst, [&](const ClockWirePinMetal& metal) {
      if (metal.layer_id != technology.layers[h].id && metal.layer_id != technology.layers[v].id) {
        return;
      }
      const bool horizontal = metal.layer_id == technology.layers[h].id;
      const auto margin = conductorRadius(technology, horizontal ? h : v, width_um);
      auto& blocked = horizontal ? result.horizontal_blocked : result.vertical_blocked;
      blocked.push_back(centerlineKeepout(metal.rect, {-margin, -margin, margin, margin}, technology));
    });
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
    appendFixedMetal(net->get_wire_list()->get_wire_list(), append);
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
    MasterPinOrder pin_orders;
    for (auto* inst : instances->get_instance_list()) {
      if (!isPlacedMacro(inst)) {
        continue;
      }
      const auto macro = macroRoutingMetal(*inst, pin_orders);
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
                                         const std::unordered_set<std::string_view>* relevant_instances, const ClockWireTechnology* technology) const
    -> std::optional<std::vector<ClockWireFixedMetal>>
{
  if (_idb_design == nullptr || _idb_design->get_instance_list() == nullptr || _idb_design->get_io_pin_list() == nullptr)
    return std::nullopt;
  if (movable_core_instances != nullptr)
    movable_core_instances->clear();
  std::vector<ClockWireFixedMetal> result;
  MasterPinOrder pin_orders;
  for (auto* inst : _idb_design->get_instance_list()->get_instance_list()) {
    if (inst == nullptr)
      continue;
    const auto status = inst->get_status();
    if (status != idb::IdbPlacementStatus::kPlaced && status != idb::IdbPlacementStatus::kFixed && status != idb::IdbPlacementStatus::kCover)
      continue;
    const bool hard = status != idb::IdbPlacementStatus::kPlaced || inst->get_cell_master() == nullptr || !inst->get_cell_master()->is_core();
    const auto& inst_name = inst->get_name();
    if (!hard && movable_core_instances != nullptr) {
      if (relevant_instances != nullptr && !relevant_instances->contains(inst_name)) {
        continue;
      }
      visitInstancePins(*inst, pin_orders, [&](idb::IdbPin* pin, idb::IdbTerm* term) {
        if (!visitPinShapes(*inst, pin, term, [](const auto& port) { return visitRoutingShape(port, [](const auto&) { return true; }); })) {
          return false;
        }
        movable_core_instances->insert(inst_name);
        return true;
      });
      continue;
    }
    visitInstancePins(*inst, pin_orders, [&](idb::IdbPin* pin, idb::IdbTerm* term) {
      std::string name;
      return visitPinShapes(*inst, pin, term, [&](const auto& port) {
        appendRoutingShape(port, [&](const ClockWirePinMetal& metal) {
          if (name.empty()) {
            name = inst_name + '/' + (pin == nullptr ? term->get_name() : pin->get_pin_name());
          }
          // An unmaterialized PG pin has no attached net or explicit net name.
          result.push_back({name, pin == nullptr ? std::string{} : pin->get_net_name(), metal, inst_name, hard});
        });
        return false;
      });
    });
    appendMacroObstructions(*inst, [&](const ClockWirePinMetal& metal) -> void { result.push_back({{}, {}, metal, inst_name, true}); });
  }
  for (auto* pin : _idb_design->get_io_pin_list()->get_pin_list()) {
    if (pin != nullptr) {
      pin->visit_port_shapes([&](const idb::IdbPin::PortShape& port) {
        appendRoutingShape(port, [&](const ClockWirePinMetal& metal) { result.push_back({pin->get_pin_name(), pin->get_net_name(), metal, {}}); });
      });
    }
  }
  // The global macro/bypass slabs have no net identity. Only the physical
  // index can exempt a clock from its own fixed trunk on every routing layer.
  if (auto* nets = _idb_design->get_net_list()) {
    for (auto* net : nets->get_net_list()) {
      if (net && (net->has_special_wires() || !net->wires().empty())) {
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
        appendFixedMetal(net->special_wires(), add_metal);
        // Existing foreign routed nets block a candidate; the index exempts
        // the owner when its own ordinary routing is replaced.
        appendFixedMetal(net->wires(), add_metal);
      }
    }
  }
  return result;
}

struct Wrapper::ClockRouteObstructionWork
{
  using MacroKey = std::pair<const idb::IdbCellMaster*, idb::IdbOrient>;
  struct MacroMetal
  {
    MetalByLayer original;
    MetalByLayer merged;
  };
  struct MacroResult
  {
    ClockRouteObstructions obstructions;
    std::vector<MacroRouteObstructions> vertical;
    std::vector<MacroRouteObstructions> horizontal;
    std::exception_ptr error;
  };
  std::vector<unsigned> clock_layers;
  std::optional<double> wire_width_um;
  ClockMacroBypassPolicy bypass_policy = ClockMacroBypassPolicy::kCapacityAwareUpperBypass;
  RouteObstructionKey key;
  ClockRouteObstructions result;
  std::vector<idb::IdbInstance*> macros;
  std::vector<MetalByLayer> raw_metal;
  std::vector<idb::IdbLayerRouting*> layers;
  std::optional<ClockWireTechnology> technology;
  bool capacity_aware = false;
  std::vector<int32_t> vertical_ids;
  std::vector<int32_t> horizontal_ids;
  std::map<int32_t, int64_t> margins;
  const MacroBypassKeepouts* saturated = nullptr;
  std::vector<MacroRouteObstructions> vertical_macros;
  std::vector<MacroRouteObstructions> horizontal_macros;
  std::map<MacroKey, std::shared_ptr<const MacroMetal>> master_metal;
  std::mutex master_mutex;
};

namespace {

auto configureClockTechnology(Wrapper::ClockRouteObstructionWork& work, std::optional<ClockWireTechnology>& technology) -> void
{
  if (!technology) {
    return;
  }
  const auto low = std::min(technology->horizontal_layer, technology->vertical_layer);
  for (std::size_t index = 0U; index < technology->layers.size(); ++index) {
    const auto& layer = technology->layers[index];
    if (work.capacity_aware && index > low) {
      const auto& via = technology->vias[index - 1U];
      if (!via.has_value() || !std::isfinite(via->resistance_ohm)) {
        break;
      }
    }
    const bool eligible = work.capacity_aware ? layer.macro_bypass_eligible : layer.clock_configured;
    if (eligible && std::ranges::any_of(layer.tracks, [&](const auto& track) -> bool { return track.vertical != layer.horizontal; })) {
      (layer.horizontal ? work.horizontal_ids : work.vertical_ids).push_back(layer.id);
      work.margins.emplace(layer.id, conductorRadius(*technology, index, work.wire_width_um));
    }
  }
}

auto appendConfiguredClockLayers(Wrapper::ClockRouteObstructionWork& work, const auto& valid) -> void
{
  const bool configured_vertical = work.vertical_ids.empty();
  const bool configured_horizontal = work.horizontal_ids.empty();
  for (const auto configured : work.clock_layers) {
    if (!valid(configured)) {
      continue;
    }
    auto* layer = work.layers[configured - 1U];
    if (layer->is_horizontal() ? configured_horizontal : configured_vertical) {
      auto& ids = layer->is_horizontal() ? work.horizontal_ids : work.vertical_ids;
      const auto id = static_cast<int32_t>(static_cast<unsigned char>(layer->get_id()));
      if (std::ranges::find(ids, id) == ids.end()) {
        ids.push_back(id);
      }
    }
  }
}

auto configureClockRouteLayers(const Wrapper& wrapper, Wrapper::ClockRouteObstructionWork& work, idb::IdbLayout* layout) -> bool
{
  for (auto* raw : layout->get_layers()->get_routing_layers()) {
    if (auto* layer = dynamic_cast<idb::IdbLayerRouting*>(raw); layer != nullptr) {
      work.layers.push_back(layer);
    }
  }
  std::ranges::sort(work.layers, {}, &idb::IdbLayerRouting::get_order);
  const auto valid = [&](unsigned configured) -> bool { return configured != 0U && configured <= work.layers.size(); };
  unsigned first = 0U;
  for (const auto configured : work.clock_layers) {
    if (valid(configured) && (first == 0U || work.layers[configured - 1U]->get_order() < work.layers[first - 1U]->get_order())) {
      first = configured;
    }
  }
  if (first == 0U) {
    return false;
  }
  work.technology = wrapper.queryClockWireTechnology(static_cast<int>(valid(work.clock_layers.front()) ? work.clock_layers.front() : first), work.clock_layers);
  work.capacity_aware = work.bypass_policy == ClockMacroBypassPolicy::kCapacityAwareUpperBypass;
  configureClockTechnology(work, work.technology);
  appendConfiguredClockLayers(work, valid);
  return true;
}

auto appendClockRouteMacroGeometry(const Wrapper::ClockRouteObstructionWork& work, std::size_t index, std::vector<int64_t>& geometry) -> void
{
  auto* inst = work.macros[index];
  auto* origin = inst->get_coordinate();
  auto* halo = inst->get_halo();
  auto* route_halo = inst->get_route_halo();
  const bool hard = halo != nullptr && !halo->is_soft();
  const bool routed = route_halo != nullptr && route_halo->get_layer_bottom() != nullptr && route_halo->get_layer_top() != nullptr;
  const auto append_geometry = [&](auto... values) -> void { (geometry.push_back(static_cast<int64_t>(values)), ...); };
  append_geometry(std::bit_cast<std::uintptr_t>(inst), std::bit_cast<std::uintptr_t>(inst->get_cell_master()), inst->get_orient(),
                  origin != nullptr ? origin->get_x() : 0, origin != nullptr ? origin->get_y() : 0, hard ? halo->get_extend_lef() : 0,
                  hard ? halo->get_extend_bottom() : 0, hard ? halo->get_extend_right() : 0, hard ? halo->get_extend_top() : 0,
                  routed ? route_halo->get_route_distance() : 0, routed ? route_halo->get_layer_bottom()->get_order() : 0,
                  routed ? route_halo->get_layer_top()->get_order() : 0, work.raw_metal[index].size());
  for (const auto& [layer, boxes] : work.raw_metal[index]) {
    geometry.push_back(static_cast<int64_t>(layer));
    geometry.push_back(static_cast<int64_t>(boxes.size()));
    for (const auto& box : boxes) {
      geometry.insert(geometry.end(), {box.xmin, box.ymin, box.xmax, box.ymax});
    }
  }
}

auto clockRouteMacroGeometry(const Wrapper::ClockRouteObstructionWork& work) -> std::vector<int64_t>
{
  std::vector<int64_t> geometry{static_cast<int64_t>(work.macros.size())};
  for (std::size_t index = 0U; index < work.macros.size(); ++index) {
    appendClockRouteMacroGeometry(work, index, geometry);
  }
  return geometry;
}

}  // namespace

auto Wrapper::prepareClockRouteObstructionWork(ClockRouteObstructionWork& work) const -> bool
{
  if (!configureClockRouteLayers(*this, work, _idb_layout)) {
    return false;
  }
  work.saturated = work.technology && work.capacity_aware ? &collectSaturatedMacroBypassKeepouts(*work.technology, work.wire_width_um) : nullptr;
  return true;
}

auto Wrapper::isClockRouteMacro(idb::IdbInstance* inst) -> bool
{
  return isPlacedMacro(inst);
}

auto Wrapper::collectClockRouteMacroMetal(ClockRouteObstructionWork& work, std::size_t index) -> void
{
  using MasterPinOrder = std::unordered_map<idb::IdbCellMaster*, std::vector<idb::IdbTerm*>>;
  MasterPinOrder pin_orders;
  work.raw_metal[index] = macroRoutingMetal(*work.macros[index], pin_orders);
}

auto Wrapper::collectClockRouteMacroObstructions(ClockRouteObstructionWork& work) -> void
{
  (void) work;
}

auto Wrapper::finalizeClockRouteObstructions(ClockRouteObstructionWork& work) const -> ClockRouteObstructions
{
  return _clock_route_obstructions.try_emplace(work.key, std::move(work.result)).first->second;
}

auto Wrapper::queryClockRouteObstructions(const std::vector<unsigned>& clock_layers, std::optional<double> wire_width_um,
                                          ClockMacroBypassPolicy bypass_policy) const -> ClockRouteObstructions
{
  const std::scoped_lock cache_guard(_clock_route_obstruction_mutex);
  const RouteObstructionKey key{clock_layers, wire_width_um ? std::optional{std::bit_cast<std::uint64_t>(*wire_width_um)} : std::nullopt, bypass_policy};
  ClockRouteObstructions result;
  if (_idb_layout == nullptr || _idb_layout->get_layers() == nullptr || _idb_design == nullptr || _idb_design->get_instance_list() == nullptr)
    return result;
  const auto& instances = _idb_design->get_instance_list()->get_instance_list();
  std::vector<idb::IdbInstance*> macros;
  for (auto* inst : instances) {
    if (isPlacedMacro(inst)) {
      macros.push_back(inst);
    }
  }
  std::vector<MetalByLayer> raw_metal(macros.size());
  std::vector<std::exception_ptr> geometry_errors(macros.size());
  const auto workers = static_cast<int>(queryParallelWorkerCount());
#pragma omp parallel for schedule(dynamic, 1) num_threads(workers) if (!omp_in_parallel() && workers > 1 && macros.size() > 1)
  for (std::ptrdiff_t index = 0; index < std::ssize(macros); ++index) {
    try {
      MasterPinOrder pin_orders;
      raw_metal[index] = macroRoutingMetal(*macros[index], pin_orders);
    } catch (...) {
      geometry_errors[index] = std::current_exception();
    }
  }
  // iDB callers can update macro shapes and halos between queries without
  // rebinding the wrapper. Compare the exact live inputs before reuse.
  std::vector<int64_t> geometry;
  geometry.push_back(static_cast<int64_t>(macros.size()));
  for (std::size_t index = 0; index < macros.size(); ++index) {
    if (geometry_errors[index]) {
      std::rethrow_exception(geometry_errors[index]);
    }
    auto* inst = macros[index];
    auto* origin = inst->get_coordinate();
    auto* halo = inst->get_halo();
    auto* route_halo = inst->get_route_halo();
    const bool hard = halo != nullptr && !halo->is_soft();
    const bool routed = route_halo != nullptr && route_halo->get_layer_bottom() != nullptr && route_halo->get_layer_top() != nullptr;
    geometry.insert(geometry.end(), {static_cast<int64_t>(reinterpret_cast<std::uintptr_t>(inst)),
                                     static_cast<int64_t>(reinterpret_cast<std::uintptr_t>(inst->get_cell_master())), static_cast<int64_t>(inst->get_orient()),
                                     origin != nullptr ? origin->get_x() : 0, origin != nullptr ? origin->get_y() : 0, hard ? halo->get_extend_lef() : 0,
                                     hard ? halo->get_extend_bottom() : 0, hard ? halo->get_extend_right() : 0, hard ? halo->get_extend_top() : 0,
                                     routed ? route_halo->get_route_distance() : 0, routed ? route_halo->get_layer_bottom()->get_order() : 0,
                                     routed ? route_halo->get_layer_top()->get_order() : 0, static_cast<int64_t>(raw_metal[index].size())});
    for (const auto& [layer, boxes] : raw_metal[index]) {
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
  struct MacroMetal
  {
    MetalByLayer original;
    MetalByLayer merged;
  };
  using MacroKey = std::pair<const idb::IdbCellMaster*, idb::IdbOrient>;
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
    auto* inst = macros[index];
    auto boxes_by_layer = std::move(raw_metal[index]);
    auto* origin = inst->get_coordinate();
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
      if (const auto found = saturated->find(inst->get_name()); found != saturated->end()) {
        added_metal = &found->second;
      }
    }
    if (origin != nullptr && added_metal == nullptr) {
      const int64_t x = origin->get_x();
      const int64_t y = origin->get_y();
      translate(boxes_by_layer, -x, -y);
      const MacroKey master{inst->get_cell_master(), inst->get_orient()};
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
      const auto route_halo = routeHaloDistance(inst->get_route_halo(), ids, layers);
      macros.push_back({bounds, std::move(layer_boxes), lower_halo, upper_halo, route_halo, std::move(saturated_faces)});
    };
    append_blocked(vertical_ids, output.obstructions.vertical_blocked, output.vertical, hard_halo ? halo->get_extend_lef() : 0,
                   hard_halo ? halo->get_extend_right() : 0, false);
    append_blocked(horizontal_ids, output.obstructions.horizontal_blocked, output.horizontal, hard_halo ? halo->get_extend_bottom() : 0,
                   hard_halo ? halo->get_extend_top() : 0, true);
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
  const auto physical_vertical_count = result.vertical_blocked.size();
  const auto physical_horizontal_count = result.horizontal_blocked.size();
  appendPinchedChannels(vertical_macros, true, result.vertical_blocked, false);
  appendPinchedChannels(horizontal_macros, false, result.horizontal_blocked, false);
  if (capacity_aware && technology) {
    appendSaturatedSlits(vertical_macros, true, *technology, vertical_ids, result.vertical_blocked);
    appendSaturatedSlits(horizontal_macros, false, *technology, horizontal_ids, result.horizontal_blocked);
  }
  appendPinchedChannels(vertical_macros, true, result.vertical_blocked, true);
  appendPinchedChannels(horizontal_macros, false, result.horizontal_blocked, true);
  const auto placement_exceeds_route = [](const auto& entries) -> bool {
    return std::ranges::any_of(entries, [](const auto& entry) -> bool { return entry.lower_halo > entry.route_halo || entry.upper_halo > entry.route_halo; });
  };
  result.has_placement_halo_pinch = placement_exceeds_route(vertical_macros) || placement_exceeds_route(horizontal_macros);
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
  if (!orientation) {
    if (_idb_design == nullptr)
      return std::nullopt;
    if (master_name.empty()) {
      return copyPlacedPin(_idb_design->get_io_pin_list()->find_pin(pin_name), canonical);
    }
    auto* inst = _idb_design->get_instance_list()->find_instance(inst_name);
    if (inst == nullptr || inst->get_cell_master() == nullptr || inst->get_cell_master()->get_name() != master_name)
      return std::nullopt;
    if (auto* pin = inst->get_existing_pin_list()->find_pin_by_term(pin_name)) {
      return copyPlacedPin(pin, canonical);
    }
    auto* master = inst->get_cell_master();
    auto* term = master->findTerm(pin_name);
    if (term == nullptr || !isPowerOrGround(term) || (!inst->is_placed() && !inst->is_fixed() && !inst->is_cover())) {
      return std::nullopt;
    }
    auto average = term->get_average_position();
    average.set_xy(average.get_x() + inst->get_coordinate()->get_x(), average.get_y() + inst->get_coordinate()->get_y());
    idb::IdbOrientTransform transform(inst->get_orient(), inst->get_coordinate(), master->get_width(), master->get_height());
    transform.transformCoordinate(&average);
    return copyPlacedMetal(canonical, average, [&](const auto& visit) {
      visitTermShapes(*inst, *term, [&](const auto& port) {
        visit(port);
        return false;
      });
    });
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

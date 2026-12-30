// ***************************************************************************************
// Copyright (c) 2023-2025 Peng Cheng Laboratory
// Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip
//
// iEDA is licensed under Mulan PSL v2.
// You can use this software according to the terms and conditions of the Mulan PSL v2.
// You may obtain a copy of the License at:
// http://license.coscl.org.cn/MulanPSL2
//
// THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
// EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT,
// MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
// See the Mulan PSL v2 for more details.
// ***************************************************************************************
#include "PinOnlyTopology.hpp"

#include <algorithm>
#include <map>
#include <set>
#include <span>

#include "LayerShape.hpp"
#include "ProcessBinding.hpp"
#include "RoutePreprocessor.hpp"
#include "Utility.hpp"

namespace ircx {
namespace {

// Resolve LEF PORT cut rectangles through the process stack. Both landing
// layers must contain metal of this pin at the cut.
void collectPinVias(Database& database, Pin& pin, std::vector<Via>& vias)
{
  const auto& corners = database.get_corner_data_list();
  if (corners.empty()) {
    return;
  }
  auto& layers = database.get_layer_table();
  const auto& routing = database.get_layout_data().get_routing_layer_map();
  const auto& shapes = pin.get_layer_shape_list();
  for (const auto& cut : shapes) {
    const auto layer = cut.get_layer_idx();
    if (routing.contains(layer)) {
      continue;
    }
    const auto* process = findProcessVia(corners.front(), layers, layer);
    if (!process) {
      continue;
    }
    const auto& rect = cut.get_shape();
    if (gtl::xl(rect) >= gtl::xh(rect) || gtl::yl(rect) >= gtl::yh(rect)) {
      continue;
    }
    int32_t bottom = -1;
    int32_t top = -1;
    for (const auto& metal : shapes) {
      const auto index = metal.get_layer_idx();
      if (!routing.contains(index) || !gtl::contains(metal.get_shape(), rect)) {
        continue;
      }
      const auto* name = findProcessLayerName(layers, index);
      if (!name) {
        continue;
      }
      if (*name == process->get_from_layer_name()) {
        bottom = index;
      }
      if (*name == process->get_to_layer_name()) {
        top = index;
      }
    }
    if (bottom < 0 || top < 0 || bottom == top) {
      continue;
    }
    const GTLPointInt point = RCXUTIL.center(rect);
    if (std::ranges::any_of(vias, [&](Via& via) {
          return via.get_cut_layer_shape().get_layer_idx() == layer && via.get_point() == point;
        })) {
      continue;
    }
    auto& via = vias.emplace_back();
    via.set_point(point);
    via.set_via_name(layers.get_design_idx_to_name_map().at(layer));
    via.set_cut_layer_shape(cut);
    via.set_bottom_layer_shape(LayerShape(bottom, rect));
    via.set_top_layer_shape(LayerShape(top, rect));
  }
}

// True when the given long-axis end of `layer_shape` is covered by another shape
// of the same pin on the same layer that reaches further sideways, which makes
// the end a crossing rather than a free metal end.
bool isEndOnWiderSameLayerShape(Pin& pin, const LayerShape& layer_shape, bool is_horizontal, bool is_start)
{
  const GTLRectInt& rect = layer_shape.get_shape();
  const int32_t own_width = is_horizontal ? (RCXUTIL.maxY(rect) - RCXUTIL.minY(rect))
                                          : (RCXUTIL.maxX(rect) - RCXUTIL.minX(rect));
  const int32_t end_coord = is_horizontal ? (is_start ? RCXUTIL.minX(rect) : RCXUTIL.maxX(rect))
                                          : (is_start ? RCXUTIL.minY(rect) : RCXUTIL.maxY(rect));
  const int32_t own_side_low = is_horizontal ? RCXUTIL.minY(rect) : RCXUTIL.minX(rect);
  const int32_t own_side_high = is_horizontal ? RCXUTIL.maxY(rect) : RCXUTIL.maxX(rect);

  for (LayerShape& peer : pin.get_layer_shape_list()) {
    if (peer.get_layer_idx() != layer_shape.get_layer_idx()) {
      continue;
    }
    const GTLRectInt& peer_rect = peer.get_shape();
    if (RCXUTIL.minX(peer_rect) == RCXUTIL.minX(rect) && RCXUTIL.maxX(peer_rect) == RCXUTIL.maxX(rect)
        && RCXUTIL.minY(peer_rect) == RCXUTIL.minY(rect) && RCXUTIL.maxY(peer_rect) == RCXUTIL.maxY(rect)) {
      continue;
    }
    const int32_t peer_width = is_horizontal ? (RCXUTIL.maxY(peer_rect) - RCXUTIL.minY(peer_rect))
                                             : (RCXUTIL.maxX(peer_rect) - RCXUTIL.minX(peer_rect));
    if (peer_width <= own_width) {
      continue;
    }
    const int32_t side_low = is_horizontal ? RCXUTIL.minY(peer_rect) : RCXUTIL.minX(peer_rect);
    const int32_t side_high = is_horizontal ? RCXUTIL.maxY(peer_rect) : RCXUTIL.maxX(peer_rect);
    const int32_t peer_end_low = is_horizontal ? RCXUTIL.minX(peer_rect) : RCXUTIL.minY(peer_rect);
    const int32_t peer_end_high = is_horizontal ? RCXUTIL.maxX(peer_rect) : RCXUTIL.maxY(peer_rect);
    const bool is_covering_end = peer_end_low <= end_coord && end_coord <= peer_end_high;
    const bool has_transverse_overlap = side_low <= own_side_high && side_high >= own_side_low;
    const bool is_reaching_sideways = side_low < own_side_low || side_high > own_side_high;
    if (is_covering_end && has_transverse_overlap && is_reaching_sideways) {
      return true;
    }
  }
  return false;
}

// Slice a pin rectangle along its long axis. A cut can sit off-center, so each
// tap keeps both its physical point and its axial coordinate.
void appendPinMetal(int32_t net_idx, const LayerShape& metal, bool start_crossing, bool end_crossing,
                    std::span<Via> vias, std::vector<TopoEdge>& edges, std::set<EndpointPair>& pin_contacts,
                    const auto& nodeAt)
{
  const auto layer = metal.get_layer_idx();
  const auto& rect = metal.get_shape();
  const bool horizontal = RCXUTIL.isHorizontalDominant(rect);
  const auto low = horizontal ? gtl::xl(rect) : gtl::yl(rect);
  const auto high = horizontal ? gtl::xh(rect) : gtl::yh(rect);
  const auto half_width = (horizontal ? RCXUTIL.deltaY(rect) : RCXUTIL.deltaX(rect)) / 2;
  const auto endpoint = [&](int32_t axis) {
    return horizontal ? GTLPointInt(axis, RCXUTIL.centerY(rect)) : GTLPointInt(RCXUTIL.centerX(rect), axis);
  };

  std::map<int32_t, GTLPointInt> taps;
  for (Via& via : vias) {
    if (via.get_bottom_layer_shape().get_layer_idx() != layer && via.get_top_layer_shape().get_layer_idx() != layer) {
      continue;
    }
    if (!RCXUTIL.hasAreaOverlap(rect, via.get_cut_layer_shape().get_shape())) {
      continue;
    }
    const auto& point = via.get_point();
    const auto position = horizontal ? point.x() : point.y();
    if (position < low || position > high) {
      continue;
    }
    auto [tap, inserted] = taps.emplace(position, point);
    if (inserted) {
      continue;
    }

    // Side-by-side cuts share a cross-section: keep each via resistor and join
    // their landings without duplicating metal area.
    const auto a = nodeAt(tap->second);
    const auto b = nodeAt(point);
    if (a != b && pin_contacts.insert(std::minmax(a, b)).second) {
      auto& contact = edges.emplace_back(net_idx);
      contact.set_layer_idx(layer);
      contact.set_start_node_idx(a);
      contact.set_end_node_idx(b);
      contact.set_is_contact(true);
    }
    tap->second = point;
  }

  // A same-layer crossing conducts up to the center of the wider shape.
  const auto start = low + (start_crossing ? half_width : 0);
  const auto end = high - (end_crossing ? half_width : 0);
  taps.try_emplace(start, endpoint(start));
  taps.try_emplace(end, endpoint(end));

  int32_t previous = -1;
  auto lo = low;
  for (const auto& [position, point] : taps) {
    const auto node = nodeAt(point);
    if (previous >= 0) {
      const auto hi = position == taps.rbegin()->first ? high : position;
      auto& edge = edges.emplace_back(net_idx);
      edge.set_layer_idx(layer);
      edge.set_start_node_idx(previous);
      edge.set_end_node_idx(node);
      edge.set_shape(horizontal ? GTLRectInt(lo, gtl::yl(rect), hi, gtl::yh(rect))
                                : GTLRectInt(gtl::xl(rect), lo, gtl::xh(rect), hi),
                     horizontal);
      lo = hi;
    }
    previous = node;
  }
}

}  // namespace

void appendPinOnlyNetGeometry(Database& database, Net& net, NetNodeRegistry& nodes,
                              std::vector<TopoEdge>& edges, std::vector<Via>& pin_vias)
{
  const auto& routing = database.get_layout_data().get_routing_layer_map();
  std::set<EndpointPair> pin_contacts;
  for (Pin& pin : net.get_pin_list()) {
    const auto first = pin_vias.size();
    collectPinVias(database, pin, pin_vias);
    const auto cuts = std::span<Via>(pin_vias).subspan(first);

    // Bind terminals at the lower landing before visiting metal endpoints.
    for (Via& via : cuts) {
      for (const auto* face : {&via.get_bottom_layer_shape(), &via.get_top_layer_shape()}) {
        const int32_t node = nodes.ensureNode(face->get_layer_idx(), via.get_point());
        // Rebuild bounds from the local cross-section and cut footprint.
        nodes.resetShape(node);
      }
    }

    for (const auto& metal : pin.get_layer_shape_list()) {
      const auto layer = metal.get_layer_idx();
      if (!routing.contains(layer)) {
        continue;
      }
      const auto& rect = metal.get_shape();
      const bool horizontal = RCXUTIL.isHorizontalDominant(rect);
      const auto nodeAt = [&](const GTLPointInt& point) {
        const int32_t node = nodes.ensureNode(layer, point);
        const auto section = horizontal ? GTLRectInt(point.x(), gtl::yl(rect), point.x(), gtl::yh(rect))
                                        : GTLRectInt(gtl::xl(rect), point.y(), gtl::xh(rect), point.y());
        nodes.mergeShape(node, section);
        return node;
      };
      const bool start = isEndOnWiderSameLayerShape(pin, metal, horizontal, true);
      const bool end = isEndOnWiderSameLayerShape(pin, metal, horizontal, false);
      appendPinMetal(net.get_net_idx(), metal, start, end, cuts, edges, pin_contacts, nodeAt);
    }
  }
}

}  // namespace ircx

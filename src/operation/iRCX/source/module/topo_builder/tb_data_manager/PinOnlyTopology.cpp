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
#include <cstdlib>
#include <map>
#include <set>
#include <span>
#include <string_view>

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
      if (*name == process->from_layer) {
        bottom = index;
      }
      if (*name == process->to_layer) {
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

void appendSinglePinGeometry(Database& database, Net& net, Pin& pin, NetNodeRegistry& nodes,
                             std::vector<TopoEdge>& edges, std::vector<Via>& pin_vias,
                             std::set<EndpointPair>& pin_contacts)
{
  const auto& routing = database.get_layout_data().get_routing_layer_map();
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

bool rectsTouchOrOverlap(const GTLRectInt& a, const GTLRectInt& b)
{
  return gtl::xl(a) <= gtl::xh(b) && gtl::xl(b) <= gtl::xh(a) && gtl::yl(a) <= gtl::yh(b) && gtl::yl(b) <= gtl::yh(a);
}

void appendContactEdge(int32_t net_idx, int32_t layer_idx, int32_t a, int32_t b, std::vector<TopoEdge>& edges,
                       std::set<EndpointPair>& contact_endpoints)
{
  if (a < 0 || b < 0 || a == b) {
    return;
  }
  const EndpointPair pair = std::minmax(a, b);
  if (!contact_endpoints.insert(pair).second) {
    return;
  }
  auto& edge = edges.emplace_back(net_idx);
  edge.set_layer_idx(layer_idx);
  edge.set_start_node_idx(a);
  edge.set_end_node_idx(b);
  edge.set_is_contact(true);
}

struct DisjointSet
{
  std::vector<int32_t> parent;

  explicit DisjointSet(std::size_t n) : parent(n)
  {
    for (std::size_t i = 0; i < n; ++i) {
      parent[i] = static_cast<int32_t>(i);
    }
  }

  int32_t find(int32_t x)
  {
    while (parent[x] != x) {
      parent[x] = parent[parent[x]];
      x = parent[x];
    }
    return x;
  }

  bool unite(int32_t a, int32_t b)
  {
    const int32_t ra = find(a);
    const int32_t rb = find(b);
    if (ra == rb) {
      return false;
    }
    parent[rb] = ra;
    return true;
  }
};

}  // namespace

void appendPinOnlyNetGeometry(Database& database, Net& net, NetNodeRegistry& nodes,
                              std::vector<TopoEdge>& edges, std::vector<Via>& pin_vias)
{
  std::set<EndpointPair> pin_contacts;
  for (Pin& pin : net.get_pin_list()) {
    appendSinglePinGeometry(database, net, pin, nodes, edges, pin_vias, pin_contacts);
  }
}

void ensureAllPinsRepresented(Database& database, Net& net, NetNodeRegistry& nodes, std::vector<TopoNode>& node_list,
                              std::vector<TopoEdge>& edges, std::vector<Via>& pin_vias,
                              std::set<EndpointPair>& contact_endpoints)
{
  if (net.get_pin_list().empty()) {
    return;
  }
  const auto& routing = database.get_layout_data().get_routing_layer_map();

  for (Pin& pin : net.get_pin_list()) {
    const std::string& pin_name = pin.get_pin_name();
    if (pin_name.empty() || nodes.isPinConsumed(pin_name)) {
      continue;
    }

    // 1. Prefer binding to an existing node already inside a routing-layer pin shape.
    int32_t unbound_node_idx = -1;
    GTLRectInt unbound_shape;
    int32_t bound_node_idx = -1;
    int32_t bound_layer_idx = -1;
    GTLRectInt bound_shape;
    bool has_routing_shape = false;
    int32_t first_routing_layer = -1;
    GTLRectInt first_routing_shape;

    for (LayerShape& layer_shape : pin.get_layer_shape_list()) {
      const int32_t layer_idx = layer_shape.get_layer_idx();
      if (!routing.contains(layer_idx)) {
        continue;
      }
      const GTLRectInt& shape = layer_shape.get_shape();
      if (!has_routing_shape) {
        has_routing_shape = true;
        first_routing_layer = layer_idx;
        first_routing_shape = shape;
      }
      for (int32_t idx = 0; idx < static_cast<int32_t>(node_list.size()); ++idx) {
        TopoNode& node = node_list[idx];
        if (node.get_layer_idx() != layer_idx || !RCXUTIL.rectContainsPoint(shape, node.get_point())) {
          continue;
        }
        if (!node.get_is_pin_node()) {
          unbound_node_idx = idx;
          unbound_shape = shape;
          break;
        }
        if (bound_node_idx < 0) {
          bound_node_idx = idx;
          bound_layer_idx = layer_idx;
          bound_shape = shape;
        }
      }
      if (unbound_node_idx >= 0) {
        break;
      }
    }

    if (unbound_node_idx >= 0) {
      nodes.bindPinToNode(unbound_node_idx, pin_name, unbound_shape, true);
      continue;
    }
    if (bound_node_idx >= 0) {
      const int32_t pin_node_idx = nodes.addDedicatedPinNode(pin_name, bound_layer_idx, node_list[bound_node_idx].get_point(),
                                                             bound_shape, true);
      appendContactEdge(net.get_net_idx(), bound_layer_idx, bound_node_idx, pin_node_idx, edges, contact_endpoints);
      continue;
    }

    // 2. Pin has routing shapes that no route/via touched (unrouted branch or mid-segment overlap):
    //    synthesize its pin metal so its capacitance and terminal are preserved.
    if (has_routing_shape) {
      appendSinglePinGeometry(database, net, pin, nodes, edges, pin_vias, contact_endpoints);
      if (!nodes.isPinConsumed(pin_name)) {
        const GTLPointInt center = RCXUTIL.center(first_routing_shape);
        const auto existing = nodes.findNodeIdx(first_routing_layer, center);
        const int32_t pin_node_idx
            = nodes.addDedicatedPinNode(pin_name, first_routing_layer, center, first_routing_shape, true);
        if (existing.has_value()) {
          appendContactEdge(net.get_net_idx(), first_routing_layer, *existing, pin_node_idx, edges, contact_endpoints);
        }
      }
      continue;
    }

    // 3. Geometry-free / abstract pin with no routing-layer shapes: emit a fallback terminal
    //    so the logical pin and its *D_NET are never silently dropped from the SPEF.
    const GTLPointInt fallback_pt
        = pin.get_layer_shape_list().empty() ? GTLPointInt(0, 0) : RCXUTIL.center(pin.get_layer_shape_list().front().get_shape());
    const GTLRectInt fallback_shape(fallback_pt.x(), fallback_pt.y(), fallback_pt.x(), fallback_pt.y());
    nodes.addDedicatedPinNode(pin_name, -1, fallback_pt, fallback_shape, false);
  }
}

bool connectTouchingAndCheckOpenPins(Database& database, Net& net, std::vector<TopoNode>& node_list,
                                     std::vector<TopoEdge>& edges, std::set<EndpointPair>& contact_endpoints)
{
  if (net.get_pin_list().size() < 2 || node_list.size() < 2) {
    return false;
  }

  std::vector<int32_t> pin_node_indices;
  pin_node_indices.reserve(net.get_pin_list().size());
  std::map<std::string_view, int32_t> pin_name_to_node;
  for (int32_t idx = 0; idx < static_cast<int32_t>(node_list.size()); ++idx) {
    if (node_list[idx].get_is_pin_node()) {
      pin_node_indices.push_back(idx);
      pin_name_to_node.try_emplace(node_list[idx].get_pin_name(), idx);
    }
  }
  if (pin_node_indices.size() < 2) {
    return false;
  }

  DisjointSet dsu(node_list.size());
  std::set<EndpointPair> existing_edges = contact_endpoints;
  for (const TopoEdge& edge : edges) {
    const int32_t u = edge.get_start_node_idx();
    const int32_t v = edge.get_end_node_idx();
    if (u >= 0 && v >= 0 && u < static_cast<int32_t>(node_list.size()) && v < static_cast<int32_t>(node_list.size())) {
      dsu.unite(u, v);
      existing_edges.emplace(std::minmax(u, v));
    }
  }

  auto countPinComponents = [&]() {
    std::set<int32_t> roots;
    for (int32_t idx : pin_node_indices) {
      roots.insert(dsu.find(idx));
    }
    return roots.size();
  };

  if (countPinComponents() <= 1) {
    return false;
  }

  // Only reached when pins span multiple disconnected components: join any
  // physically touching/overlapping same-layer pin rectangles or pin-to-wire overlaps.
  const auto& routing = database.get_layout_data().get_routing_layer_map();
  struct PinRoutingRect
  {
    int32_t node_idx = -1;
    int32_t layer_idx = -1;
    GTLRectInt rect;
  };
  std::vector<PinRoutingRect> pin_rects;
  for (Pin& pin : net.get_pin_list()) {
    const auto it = pin_name_to_node.find(pin.get_pin_name());
    if (it == pin_name_to_node.end()) {
      continue;
    }
    for (const LayerShape& ls : pin.get_layer_shape_list()) {
      if (routing.contains(ls.get_layer_idx())) {
        pin_rects.push_back(PinRoutingRect{it->second, ls.get_layer_idx(), ls.get_shape()});
      }
    }
  }

  for (std::size_t i = 0; i < pin_rects.size(); ++i) {
    for (std::size_t j = i + 1; j < pin_rects.size(); ++j) {
      if (pin_rects[i].layer_idx != pin_rects[j].layer_idx) {
        continue;
      }
      if (dsu.find(pin_rects[i].node_idx) == dsu.find(pin_rects[j].node_idx)) {
        continue;
      }
      if (rectsTouchOrOverlap(pin_rects[i].rect, pin_rects[j].rect)) {
        appendContactEdge(net.get_net_idx(), pin_rects[i].layer_idx, pin_rects[i].node_idx, pin_rects[j].node_idx,
                          edges, existing_edges);
        contact_endpoints.emplace(std::minmax(pin_rects[i].node_idx, pin_rects[j].node_idx));
        dsu.unite(pin_rects[i].node_idx, pin_rects[j].node_idx);
      }
    }
  }

  if (countPinComponents() > 1) {
    const std::size_t initial_edge_count = edges.size();
    for (const PinRoutingRect& pr : pin_rects) {
      for (std::size_t ei = 0; ei < initial_edge_count; ++ei) {
        const TopoEdge& edge = edges[ei];
        if (!edge.get_is_wire() || edge.get_layer_idx() != pr.layer_idx) {
          continue;
        }
        const int32_t u = edge.get_start_node_idx();
        const int32_t v = edge.get_end_node_idx();
        if (u < 0 || v < 0 || dsu.find(pr.node_idx) == dsu.find(u)) {
          continue;
        }
        if (!rectsTouchOrOverlap(pr.rect, edge.get_shape())) {
          continue;
        }
        const auto& p_pt = node_list[pr.node_idx].get_point();
        const auto& u_pt = node_list[u].get_point();
        const auto& v_pt = node_list[v].get_point();
        const int64_t du = std::abs(static_cast<int64_t>(p_pt.x()) - u_pt.x()) + std::abs(static_cast<int64_t>(p_pt.y()) - u_pt.y());
        const int64_t dv = std::abs(static_cast<int64_t>(p_pt.x()) - v_pt.x()) + std::abs(static_cast<int64_t>(p_pt.y()) - v_pt.y());
        const int32_t target = du <= dv ? u : v;
        appendContactEdge(net.get_net_idx(), pr.layer_idx, pr.node_idx, target, edges, existing_edges);
        contact_endpoints.emplace(std::minmax(pr.node_idx, target));
        dsu.unite(pr.node_idx, target);
      }
    }
  }

  return countPinComponents() > 1;
}

}  // namespace ircx

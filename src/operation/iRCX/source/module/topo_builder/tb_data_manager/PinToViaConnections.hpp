// SPDX-License-Identifier: MulanPSL-2.0
#pragma once

#include <algorithm>
#include <cstdint>
#include <map>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

#include "TopoEdge.hpp"
#include "TopoNode.hpp"
#include "ViaEnclosureConnections.hpp"

namespace ircx {

// Recover constant-width metal between an existing pin terminal and the
// center of a via when the placed pin rectangle meets its enclosure. The
// existing wire edges use local indices into the supplied nodes.
inline std::vector<Segment> buildPinToViaConnections(Net& net, std::span<TopoNode> nodes, std::span<const TopoEdge> wires)
{
  using via_enclosure::Interval;
  using via_enclosure::Track;
  using via_enclosure::WidthGroups;
  namespace gtl = boost::polygon;

  if (net.get_via_list().empty() || net.get_pin_list().empty()) return {};
  std::map<Track, WidthGroups> enclosures;
  for (auto& via : net.get_via_list()) {
    via_enclosure::collectEnclosure(enclosures, via.get_point(), via.get_bottom_layer_shape());
    via_enclosure::collectEnclosure(enclosures, via.get_point(), via.get_top_layer_shape());
  }

  std::map<std::string_view, Pin*> ports;
  for (auto& pin : net.get_pin_list()) ports.emplace(pin.get_pin_name(), &pin);
  std::map<Track, std::vector<Interval>> occupied;
  for (const auto& edge : wires) {
    if (!edge.get_is_wire()) continue;
    const auto start = static_cast<std::size_t>(edge.get_start_node_idx());
    const auto end = static_cast<std::size_t>(edge.get_end_node_idx());
    if (start >= nodes.size() || end >= nodes.size()) continue;
    const auto& a = nodes[start].get_point();
    const auto& b = nodes[end].get_point();
    if (a == b) continue;
    const bool horizontal = gtl::y(a) == gtl::y(b);
    if (!horizontal && gtl::x(a) != gtl::x(b)) continue;
    const Track track{edge.get_layer_idx(), horizontal, horizontal ? gtl::y(a) : gtl::x(a)};
    if (!enclosures.contains(track)) continue;
    occupied[track].emplace_back(std::minmax(horizontal ? gtl::x(a) : gtl::y(a), horizontal ? gtl::x(b) : gtl::y(b)));
  }

  std::vector<Segment> result;
  for (auto& node : nodes) {
    if (!node.get_is_pin_node()) continue;
    const auto pin = ports.find(node.get_pin_name());
    if (pin == ports.end()) continue;
    const int32_t x = gtl::x(node.get_point()), y = gtl::y(node.get_point());
    for (const auto& shape : pin->second->get_layer_shape_list()) {
      if (shape.get_layer_idx() != node.get_layer_idx()) continue;
      const auto& rect = shape.get_shape();
      const Interval x_span{gtl::xl(rect), gtl::xh(rect)}, y_span{gtl::yl(rect), gtl::yh(rect)};
      if (x <= x_span.first || x >= x_span.second || y <= y_span.first || y >= y_span.second) continue;
      for (const bool horizontal : {false, true}) {
        const Track track{node.get_layer_idx(), horizontal, horizontal ? y : x};
        const auto vias = enclosures.find(track);
        if (vias == enclosures.end()) continue;
        const auto& transverse = horizontal ? y_span : x_span;
        const auto group = vias->second.find(transverse);
        if (group == vias->second.end()) continue;
        const auto& pin_extent = horizontal ? x_span : y_span;
        const auto anchor = horizontal ? x : y;
        std::optional<int32_t> lower, upper;
        for (const auto& [center, via_extent] : group->second) {
          if (center == anchor || via_extent.second < pin_extent.first || pin_extent.second < via_extent.first) continue;
          // Centers are sorted, so keep the innermost contact in each direction.
          if (center < anchor) {
            lower = center;
          } else {
            upper = center;
            break;
          }
        }
        for (const auto center : {lower, upper}) {
          if (!center) continue;
          const Interval bridge = std::minmax(anchor, *center);
          auto& spans = occupied[track];
          if (std::ranges::any_of(spans, [&](const Interval& span) { return span.first < bridge.second && bridge.first < span.second; }))
            continue;
          result.push_back(via_enclosure::makeBridge(track, bridge.first, bridge.second, transverse));
          spans.push_back(bridge);
        }
      }
    }
  }
  return result;
}

}  // namespace ircx

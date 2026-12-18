// SPDX-License-Identifier: MulanPSL-2.0
#include "RouteBridges.hpp"

#include <algorithm>
#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <string_view>

#include "RouteGeometry.hpp"

namespace ircx {
namespace {

using route_geom::Interval;
using route_geom::Track;
namespace gtl = boost::polygon;

using ViaCenters = std::map<int32_t, Interval>;
using WidthGroups = std::map<Interval, ViaCenters>;

struct WiderSpan
{
  bool operator()(const Interval& a, const Interval& b) const
  {
    const auto width_a = static_cast<int64_t>(a.second) - a.first;
    const auto width_b = static_cast<int64_t>(b.second) - b.first;
    return width_a == width_b ? a < b : width_a < width_b;
  }
};

struct Event
{
  int drawn_change = 0;
  std::vector<Interval> bridge_starts;
  std::vector<Interval> bridge_ends;
};

using TrackEvents = std::map<int32_t, Event>;

void collectEnclosure(std::map<Track, WidthGroups>& tracks, const GTLPointInt& center, const LayerShape& enclosure)
{
  if (enclosure.get_layer_idx() < 0) {
    return;
  }
  const auto& rect = enclosure.get_shape();
  const Interval x{gtl::xl(rect), gtl::xh(rect)};
  const Interval y{gtl::yl(rect), gtl::yh(rect)};
  const int32_t cx = gtl::x(center);
  const int32_t cy = gtl::y(center);
  if (cx <= x.first || cx >= x.second || cy <= y.first || cy >= y.second) {
    return;
  }

  for (const bool horizontal : {false, true}) {
    const auto& axial = horizontal ? x : y;
    const auto& transverse = horizontal ? y : x;
    auto& centers = tracks[{enclosure.get_layer_idx(), horizontal, horizontal ? cy : cx}][transverse];
    const auto [it, inserted] = centers.emplace(horizontal ? cx : cy, axial);
    if (!inserted) {
      it->second.first = std::min(it->second.first, axial.first);
      it->second.second = std::max(it->second.second, axial.second);
    }
  }
}

std::map<Track, WidthGroups> collectViaEnclosures(Net& net)
{
  std::map<Track, WidthGroups> tracks;
  for (auto& via : net.get_via_list()) {
    collectEnclosure(tracks, via.get_point(), via.get_bottom_layer_shape());
    collectEnclosure(tracks, via.get_point(), via.get_top_layer_shape());
  }
  return tracks;
}

void collectBridges(TrackEvents& events, const Interval& transverse, const ViaCenters& centers)
{
  std::vector<std::pair<Interval, int32_t>> enclosures;
  enclosures.reserve(centers.size());
  for (const auto& [center, axial] : centers) {
    enclosures.emplace_back(axial, center);
  }
  std::sort(enclosures.begin(), enclosures.end());

  std::vector<int32_t> connected;
  auto addConnections = [&] {
    std::sort(connected.begin(), connected.end());
    for (std::size_t i = 1; i < connected.size(); ++i) {
      events[connected[i - 1]].bridge_starts.push_back(transverse);
      events[connected[i]].bridge_ends.push_back(transverse);
    }
    connected.clear();
  };
  int32_t covered_end = 0;
  for (const auto& [axial, center] : enclosures) {
    if (!connected.empty() && axial.first > covered_end) {
      addConnections();
    }
    covered_end = connected.empty() ? axial.second : std::max(covered_end, axial.second);
    connected.push_back(center);
  }
  addConnections();
}

}  // namespace

std::vector<Segment> buildViaEnclosureConnections(Net& net)
{
  const auto tracks = collectViaEnclosures(net);

  std::map<Track, TrackEvents> bridge_tracks;
  for (const auto& [track, groups] : tracks) {
    TrackEvents events;
    for (const auto& [transverse, centers] : groups) {
      if (centers.size() > 1) {
        collectBridges(events, transverse, centers);
      }
    }
    if (!events.empty()) {
      bridge_tracks.emplace(track, std::move(events));
    }
  }
  if (bridge_tracks.empty()) {
    return {};
  }

  for (auto& segment : net.get_segment_list()) {
    const auto& start = segment.get_start_point();
    const auto& end = segment.get_end_point();
    const bool horizontal = gtl::y(start) == gtl::y(end);
    if (!horizontal && gtl::x(start) != gtl::x(end)) {
      continue;
    }
    const int32_t a = horizontal ? gtl::x(start) : gtl::y(start);
    const int32_t b = horizontal ? gtl::x(end) : gtl::y(end);
    if (a == b) {
      continue;
    }
    const auto found = bridge_tracks.find({segment.get_layer_idx(), horizontal, horizontal ? gtl::y(start) : gtl::x(start)});
    if (found == bridge_tracks.end()) {
      continue;
    }
    ++found->second[std::min(a, b)].drawn_change;
    --found->second[std::max(a, b)].drawn_change;
  }

  std::vector<Segment> result;
  for (const auto& [track, events] : bridge_tracks) {
    std::multiset<Interval, WiderSpan> active_bridges;
    int drawn = 0;
    std::optional<int32_t> previous;
    for (const auto& [coord, event] : events) {
      if (previous && drawn == 0 && !active_bridges.empty()) {
        result.push_back(route_geom::makeBridge(track, *previous, coord, *active_bridges.rbegin()));
      }
      for (const auto& span : event.bridge_ends) {
        active_bridges.erase(active_bridges.find(span));
      }
      active_bridges.insert(event.bridge_starts.begin(), event.bridge_starts.end());
      drawn += event.drawn_change;
      previous = coord;
    }
  }
  return result;
}

std::vector<Segment> buildPinToViaConnections(Net& net, std::span<TopoNode> nodes, std::span<const TopoEdge> wires)
{
  if (net.get_via_list().empty() || net.get_pin_list().empty()) {
    return {};
  }
  const auto enclosures = collectViaEnclosures(net);

  std::map<std::string_view, Pin*> ports;
  for (auto& pin : net.get_pin_list()) {
    ports.emplace(pin.get_pin_name(), &pin);
  }
  std::map<Track, std::vector<Interval>> occupied;
  for (const auto& edge : wires) {
    if (!edge.get_is_wire()) {
      continue;
    }
    const auto start = static_cast<std::size_t>(edge.get_start_node_idx());
    const auto end = static_cast<std::size_t>(edge.get_end_node_idx());
    if (start >= nodes.size() || end >= nodes.size()) {
      continue;
    }
    const auto& a = nodes[start].get_point();
    const auto& b = nodes[end].get_point();
    if (a == b) {
      continue;
    }
    const bool horizontal = gtl::y(a) == gtl::y(b);
    if (!horizontal && gtl::x(a) != gtl::x(b)) {
      continue;
    }
    const Track track{edge.get_layer_idx(), horizontal, horizontal ? gtl::y(a) : gtl::x(a)};
    if (!enclosures.contains(track)) {
      continue;
    }
    occupied[track].emplace_back(std::minmax(horizontal ? gtl::x(a) : gtl::y(a), horizontal ? gtl::x(b) : gtl::y(b)));
  }

  std::vector<Segment> result;
  for (auto& node : nodes) {
    if (!node.get_is_pin_node()) {
      continue;
    }
    const auto pin = ports.find(node.get_pin_name());
    if (pin == ports.end()) {
      continue;
    }
    const int32_t x = gtl::x(node.get_point());
    const int32_t y = gtl::y(node.get_point());
    for (const auto& shape : pin->second->get_layer_shape_list()) {
      if (shape.get_layer_idx() != node.get_layer_idx()) {
        continue;
      }
      const auto& rect = shape.get_shape();
      const Interval x_span{gtl::xl(rect), gtl::xh(rect)};
      const Interval y_span{gtl::yl(rect), gtl::yh(rect)};
      if (x <= x_span.first || x >= x_span.second || y <= y_span.first || y >= y_span.second) {
        continue;
      }
      for (const bool horizontal : {false, true}) {
        const Track track{node.get_layer_idx(), horizontal, horizontal ? y : x};
        const auto vias = enclosures.find(track);
        if (vias == enclosures.end()) {
          continue;
        }
        const auto& transverse = horizontal ? y_span : x_span;
        const auto group = vias->second.find(transverse);
        if (group == vias->second.end()) {
          continue;
        }
        const auto& pin_extent = horizontal ? x_span : y_span;
        const auto anchor = horizontal ? x : y;
        std::optional<int32_t> lower;
        std::optional<int32_t> upper;
        for (const auto& [center, via_extent] : group->second) {
          if (center == anchor || via_extent.second < pin_extent.first || pin_extent.second < via_extent.first) {
            continue;
          }
          if (center < anchor) {
            lower = center;
          } else {
            upper = center;
            break;
          }
        }
        for (const auto center : {lower, upper}) {
          if (!center) {
            continue;
          }
          const Interval bridge = std::minmax(anchor, *center);
          auto& spans = occupied[track];
          if (std::ranges::any_of(spans, [&](const Interval& span) { return span.first < bridge.second && bridge.first < span.second; })) {
            continue;
          }
          result.push_back(route_geom::makeBridge(track, bridge.first, bridge.second, transverse));
          spans.push_back(bridge);
        }
      }
    }
  }
  return result;
}

}  // namespace ircx

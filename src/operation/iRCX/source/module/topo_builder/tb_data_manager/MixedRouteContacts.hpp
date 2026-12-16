// SPDX-License-Identifier: MulanPSL-2.0
#pragma once

#include <boost/pending/disjoint_sets.hpp>
#include <map>
#include <numeric>
#include <set>

#include "Net.hpp"
#include "OffsetPinViaConnections.hpp"

namespace ircx::mixed_route {

using via_enclosure::Track;
using SplitPoints = std::map<Track, std::set<int32_t>>;
using offset_pin_via::Bounds;
using offset_pin_via::Line;

// RECT has no DEF centerline. Use the long axis, with no end extensions.
inline Segment patchSegment(Patch& patch)
{
  const auto r = offset_pin_via::bounds(patch.get_shape());
  if (r.right - r.left >= r.top - r.bottom)
    return via_enclosure::makeBridge({patch.get_layer_idx(), true, std::midpoint(r.bottom, r.top)}, r.left, r.right, {r.bottom, r.top});
  return via_enclosure::makeBridge({patch.get_layer_idx(), false, std::midpoint(r.left, r.right)}, r.bottom, r.top, {r.left, r.right});
}

struct Route
{
  int32_t layer;
  Bounds metal;
  Line axis;

  Track track() const
  {
    const bool horizontal = axis.a.y() == axis.b.y();
    return {layer, horizontal, horizontal ? axis.a.y() : axis.a.x()};
  }
};

inline GTLPointInt project(const Bounds& bounds, const GTLPointInt& p)
{
  return {std::clamp(p.x(), bounds.left, bounds.right), std::clamp(p.y(), bounds.bottom, bounds.top)};
}

// A physical contact may lie away from either centerline. Split on the
// existing axes and use electrical contacts, never extra drawn metal.
inline std::vector<Line> collectContacts(Net& net, std::vector<Segment>& segments, SplitPoints& splits)
{
  using namespace offset_pin_via;
  std::vector<Route> routes;
  routes.reserve(segments.size() + 2 * net.get_via_list().size());
  for (auto& segment : segments) {
    const auto layer = segment.get_layer_idx();
    routes.push_back({layer, bounds(segment.get_shape()), {layer, segment.get_start_point(), segment.get_end_point()}});
  }
  // A landing has a physical rectangle but one electrical node. Index every
  // rectangle so a pin can reach the via even without a wire on its layer.
  for (auto& via : net.get_via_list()) {
    via.for_each_enclosure([&](const LayerShape& landing) {
      const auto layer = landing.get_layer_idx();
      routes.push_back({layer, bounds(landing.get_shape()), {layer, via.get_point(), via.get_point()}});
    });
  }
  const auto indexes = makeIndexes(routes, [](const Route& route) { return route.metal; });
  auto visit = [&](int layer, const Bounds& shape, auto process) {
    const auto found = indexes.find(layer);
    if (found == indexes.end()) return;
    const auto query = bgi::intersects(box(shape));
    for (auto it = found->second.qbegin(query); it != found->second.qend(); ++it)
      process(routes[it->second], it->second);
  };

  std::vector<Line> contacts;
  auto connect = [&](int layer, const GTLPointInt& a, const GTLPointInt& b) {
    for (const auto& p : {a, b}) {
      splits[{layer, true, p.y()}].insert(p.x());
      splits[{layer, false, p.x()}].insert(p.y());
    }
    if (a != b) contacts.push_back({layer, a, b});
  };
  boost::disjoint_sets_with_storage<> groups(segments.size());
  std::set<size_t> parallel;
  // Query from wires and patches only. buildViaEnclosureConnections handles
  // via pairs, and repeated cuts at one location need no pairwise queries.
  for (size_t i = 0; i < segments.size(); ++i) {
    const auto& route = routes[i];
    visit(route.layer, route.metal, [&](const Route& other, size_t j) {
      if (j <= i || other.axis.hasEndpoint(route.axis.a) || other.axis.hasEndpoint(route.axis.b)) return;
      if (j >= segments.size()) {
        connect(route.layer, project(route.axis.bounds(), other.axis.a), other.axis.a);
        return;
      }
      const auto first = route.axis.bounds(), second = other.axis.bounds();
      const bool horizontal = first.bottom == first.top;
      if (horizontal == (second.bottom == second.top)
          && (horizontal ? first.left == second.left && first.right == second.right && route.metal.left == other.metal.left
                               && route.metal.right == other.metal.right
                         : first.bottom == second.bottom && first.top == second.top && route.metal.bottom == other.metal.bottom
                               && route.metal.top == other.metal.top)) {
        groups.union_set(i, j);
        parallel.insert({i, j});
        return;
      }
      const auto common = intersection(first, second);
      const GTLPointInt target(std::midpoint(common.left, common.right), std::midpoint(common.bottom, common.top));
      connect(route.layer, project(first, target), project(second, target));
    });
  }
  for (auto& pin : net.get_pin_list()) {
    for (const auto& shape : pin.get_layer_shape_list()) {
      const auto pad = bounds(shape.get_shape());
      visit(shape.get_layer_idx(), pad, [&](const Route& route, size_t) {
        if (pad.contains(route.axis.a) || pad.contains(route.axis.b)) return;
        const auto overlap = intersection(route.metal, pad);
        const GTLPointInt center(std::midpoint(overlap.left, overlap.right), std::midpoint(overlap.bottom, overlap.top));
        const auto axis = project(route.axis.bounds(), center);
        connect(route.layer, axis, project(overlap, axis));
      });
    }
  }
  // mergeParallelRoutes requires identical spans. A branch, pin or via can
  // touch just one side of the conductor, so split all its tracks together.
  std::map<size_t, std::set<int32_t>> shared;
  for (const auto i : parallel) {
    const auto track = routes[i].track();
    const auto found = splits.find(track);
    if (found == splits.end()) continue;
    const auto span = routes[i].axis.bounds();
    const auto lo = track.horizontal ? span.left : span.bottom;
    const auto hi = track.horizontal ? span.right : span.top;
    if (lo < hi)
      shared[groups.find_set(i)].insert(found->second.upper_bound(lo), found->second.lower_bound(hi));
  }
  for (const auto i : parallel) {
    const auto& points = shared[groups.find_set(i)];
    splits[routes[i].track()].insert(points.begin(), points.end());
  }
  return contacts;
}

}  // namespace ircx::mixed_route

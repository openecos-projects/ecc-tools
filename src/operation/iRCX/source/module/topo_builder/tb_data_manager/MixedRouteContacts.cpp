// SPDX-License-Identifier: MulanPSL-2.0
#include "MixedRouteContacts.hpp"

#include <algorithm>
#include <boost/geometry.hpp>
#include <boost/geometry/index/rtree.hpp>
#include <boost/pending/disjoint_sets.hpp>
#include <numeric>

namespace ircx::mixed_route {
namespace {

namespace bg = boost::geometry;
namespace bgi = boost::geometry::index;
using route_geom::Bounds;
using route_geom::bounds;
using route_geom::intersection;

using SpatialPoint = bg::model::point<int32_t, 2, bg::cs::cartesian>;
using SpatialBox = bg::model::box<SpatialPoint>;
using SpatialValue = std::pair<SpatialBox, std::size_t>;
using SpatialTree = bgi::rtree<SpatialValue, bgi::quadratic<16>>;

SpatialBox box(const Bounds& r)
{
  return {SpatialPoint(r.left, r.bottom), SpatialPoint(r.right, r.top)};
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

GTLPointInt project(const Bounds& r, const GTLPointInt& p)
{
  return {std::clamp(p.x(), r.left, r.right), std::clamp(p.y(), r.bottom, r.top)};
}

std::map<int32_t, SpatialTree> makeRouteIndexes(const std::vector<Route>& routes)
{
  std::map<int32_t, std::vector<SpatialValue>> layers;
  for (std::size_t i = 0; i < routes.size(); ++i) {
    layers[routes[i].layer].emplace_back(box(routes[i].metal), i);
  }
  std::map<int32_t, SpatialTree> indexes;
  for (const auto& [layer, values] : layers) {
    indexes.emplace(layer, SpatialTree(values.begin(), values.end()));
  }
  return indexes;
}

}  // namespace

Segment patchSegment(Patch& patch)
{
  const auto r = bounds(patch.get_shape());
  if (r.right - r.left >= r.top - r.bottom) {
    return route_geom::makeBridge({patch.get_layer_idx(), true, std::midpoint(r.bottom, r.top)}, r.left, r.right,
                                  {r.bottom, r.top});
  }
  return route_geom::makeBridge({patch.get_layer_idx(), false, std::midpoint(r.left, r.right)}, r.bottom, r.top,
                                {r.left, r.right});
}

std::vector<Line> collectContacts(Net& net, std::vector<Segment>& segments, SplitPoints& splits)
{
  std::vector<Route> routes;
  routes.reserve(segments.size() + 2 * net.get_via_list().size());
  for (auto& segment : segments) {
    const auto layer = segment.get_layer_idx();
    routes.push_back({layer, bounds(segment.get_shape()), {layer, segment.get_start_point(), segment.get_end_point()}});
  }
  for (auto& via : net.get_via_list()) {
    via.for_each_enclosure([&](const LayerShape& landing) {
      const auto layer = landing.get_layer_idx();
      routes.push_back({layer, bounds(landing.get_shape()), {layer, via.get_point(), via.get_point()}});
    });
  }

  const auto indexes = makeRouteIndexes(routes);
  auto visit = [&](int32_t layer, const Bounds& shape, auto process) {
    const auto found = indexes.find(layer);
    if (found == indexes.end()) {
      return;
    }
    const auto query = bgi::intersects(box(shape));
    for (auto it = found->second.qbegin(query); it != found->second.qend(); ++it) {
      process(routes[it->second], it->second);
    }
  };

  std::vector<Line> contacts;
  auto connect = [&](int32_t layer, const GTLPointInt& a, const GTLPointInt& b) {
    for (const auto& p : {a, b}) {
      splits[{layer, true, p.y()}].insert(p.x());
      splits[{layer, false, p.x()}].insert(p.y());
    }
    if (a != b) {
      contacts.push_back({layer, a, b});
    }
  };

  boost::disjoint_sets_with_storage<> groups(segments.size());
  std::set<std::size_t> parallel;
  for (std::size_t i = 0; i < segments.size(); ++i) {
    const auto& route = routes[i];
    visit(route.layer, route.metal, [&](const Route& other, std::size_t j) {
      if (j <= i || other.axis.hasEndpoint(route.axis.a) || other.axis.hasEndpoint(route.axis.b)) {
        return;
      }
      if (j >= segments.size()) {
        connect(route.layer, project(route.axis.bounds(), other.axis.a), other.axis.a);
        return;
      }
      const auto first = route.axis.bounds();
      const auto second = other.axis.bounds();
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
      visit(shape.get_layer_idx(), pad, [&](const Route& route, std::size_t) {
        if (pad.contains(route.axis.a) || pad.contains(route.axis.b)) {
          return;
        }
        const auto overlap = intersection(route.metal, pad);
        const GTLPointInt center(std::midpoint(overlap.left, overlap.right), std::midpoint(overlap.bottom, overlap.top));
        const auto axis = project(route.axis.bounds(), center);
        connect(route.layer, axis, project(overlap, axis));
      });
    }
  }

  std::map<std::size_t, std::set<int32_t>> shared;
  for (const auto i : parallel) {
    const auto track = routes[i].track();
    const auto found = splits.find(track);
    if (found == splits.end()) {
      continue;
    }
    const auto span = routes[i].axis.bounds();
    const auto lo = track.horizontal ? span.left : span.bottom;
    const auto hi = track.horizontal ? span.right : span.top;
    if (lo < hi) {
      shared[groups.find_set(i)].insert(found->second.upper_bound(lo), found->second.lower_bound(hi));
    }
  }
  for (const auto i : parallel) {
    const auto& points = shared[groups.find_set(i)];
    splits[routes[i].track()].insert(points.begin(), points.end());
  }
  return contacts;
}

}  // namespace ircx::mixed_route

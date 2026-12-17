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
#include "RoutePreprocessor.hpp"

#include <algorithm>
#include <tuple>

namespace ircx {

std::vector<Segment> splitRoutes(Net& net, std::vector<mixed_route::Line>& contacts)
{
  mixed_route::SplitPoints centers;
  std::vector<Segment> with_patches;
  if (net.needs_metal_contacts() && !net.get_patch_list().empty()) {
    with_patches = net.get_segment_list();
    for (auto& patch : net.get_patch_list()) {
      with_patches.push_back(mixed_route::patchSegment(patch));
    }
  }
  auto& routes = with_patches.empty() ? net.get_segment_list() : with_patches;
  for (auto& via : net.get_via_list()) {
    const auto& point = via.get_point();
    for (const auto* enclosure : {&via.get_top_layer_shape(), &via.get_bottom_layer_shape()}) {
      const auto layer = enclosure->get_layer_idx();
      const auto& shape = enclosure->get_shape();
      if (layer < 0 || point.x() <= gtl::xl(shape) || point.x() >= gtl::xh(shape) || point.y() <= gtl::yl(shape)
          || point.y() >= gtl::yh(shape)) {
        continue;
      }
      centers[{layer, true, point.y()}].insert(point.x());
      centers[{layer, false, point.x()}].insert(point.y());
    }
  }
  if (net.needs_metal_contacts()) {
    contacts = mixed_route::collectContacts(net, routes, centers);
  }
  if (centers.empty()) {
    return with_patches;
  }

  std::vector<Segment> result;
  result.reserve(routes.size());
  for (auto& segment : routes) {
    const auto& a = segment.get_start_point();
    const auto& b = segment.get_end_point();
    const bool horizontal = a.y() == b.y();
    const auto cross = horizontal ? a.y() : a.x();
    const auto start = horizontal ? a.x() : a.y();
    const auto end = horizontal ? b.x() : b.y();
    const auto [lo, hi] = std::minmax(start, end);
    const auto found = centers.find({segment.get_layer_idx(), horizontal, cross});
    if ((!horizontal && a.x() != b.x()) || lo == hi || found == centers.end()) {
      result.push_back(segment);
      continue;
    }
    const auto first = found->second.upper_bound(lo);
    const auto last = found->second.lower_bound(hi);
    const auto& rect = segment.get_shape();
    const auto extent_lo = horizontal ? gtl::xl(rect) : gtl::yl(rect);
    const auto extent_hi = horizontal ? gtl::xh(rect) : gtl::yh(rect);
    const auto side_lo = horizontal ? gtl::yl(rect) : gtl::xl(rect);
    const auto side_hi = horizontal ? gtl::yh(rect) : gtl::xh(rect);
    if (first == last || extent_lo > lo || extent_hi < hi || cross <= side_lo || cross >= side_hi) {
      result.push_back(segment);
      continue;
    }
    auto append = [&](int32_t left, int32_t right, int32_t shape_lo, int32_t shape_hi) {
      Segment leg;
      leg.set_layer_idx(segment.get_layer_idx());
      leg.set_start_point(horizontal ? GTLPointInt(left, cross) : GTLPointInt(cross, left));
      leg.set_end_point(horizontal ? GTLPointInt(right, cross) : GTLPointInt(cross, right));
      leg.set_shape(horizontal ? GTLRectInt(shape_lo, side_lo, shape_hi, side_hi)
                               : GTLRectInt(side_lo, shape_lo, side_hi, shape_hi));
      result.push_back(std::move(leg));
    };
    // Keep the original exterior bounds and cut each interior rectangle at
    // each junction. The pieces still cover exactly the drawn metal.
    auto previous = lo;
    for (auto point = first; point != last; ++point) {
      append(previous, *point, previous == lo ? extent_lo : previous, *point);
      previous = *point;
    }
    append(previous, hi, previous, extent_hi);
  }
  return result;
}

std::set<EndpointPair> mergeParallelRoutes(std::vector<TopoEdge>& edges, std::vector<TopoNode>& nodes)
{
  if (edges.size() < 2) {
    return {};
  }
  using RouteSpan = std::tuple<int32_t, bool, int32_t, int32_t, int32_t, int32_t>;
  struct Route
  {
    RouteSpan span;
    int32_t lower;
    int32_t upper;
    std::size_t edge;
  };
  std::vector<Route> routes;
  for (std::size_t i = 0; i < edges.size(); ++i) {
    const auto& edge = edges[i];
    const auto& line = edge.get_line_segment();
    const auto& start = nodes[edge.get_start_node_idx()].get_point();
    const auto& end = nodes[edge.get_end_node_idx()].get_point();
    const bool horizontal = line.get_is_horizontal();
    const auto start_axis = horizontal ? start.x() : start.y();
    const auto end_axis = horizontal ? end.x() : end.y();
    if (start_axis >= end_axis || (horizontal ? start.y() != end.y() : start.x() != end.x())) {
      continue;
    }
    const auto& rect = edge.get_shape();
    routes.push_back({{edge.get_layer_idx(), horizontal, start_axis, end_axis, line.get_lower(), line.get_upper()},
                      horizontal ? gtl::yl(rect) : gtl::xl(rect), horizontal ? gtl::yh(rect) : gtl::xh(rect), i});
  }
  std::sort(routes.begin(), routes.end(), [](const Route& a, const Route& b) {
    return std::tie(a.span, a.lower, a.upper, a.edge) < std::tie(b.span, b.lower, b.upper, b.edge);
  });

  std::vector<bool> removed(edges.size(), false);
  std::vector<TopoEdge> contacts;
  std::set<EndpointPair> contact_endpoints;
  bool merged = false;
  for (auto first = routes.begin(); first != routes.end();) {
    auto upper = first->upper;
    auto end = std::next(first);
    for (; end != routes.end() && end->span == first->span && end->lower <= upper; ++end) {
      upper = std::max(upper, end->upper);
    }
    if (end != std::next(first)) {
      auto& anchor = edges[first->edge];
      const int32_t layer_idx = std::get<0>(first->span);
      const bool horizontal = std::get<1>(first->span);
      const int32_t lower_axis = std::get<4>(first->span);
      const int32_t upper_axis = std::get<5>(first->span);
      anchor.set_shape(horizontal ? GTLRectInt(lower_axis, first->lower, upper_axis, upper)
                                  : GTLRectInt(first->lower, lower_axis, upper, upper_axis),
                       horizontal);
      auto connect = [&](int32_t a, int32_t b) {
        const EndpointPair endpoints = std::minmax(a, b);
        if (a == b || !contact_endpoints.insert(endpoints).second) {
          return;
        }
        TopoEdge contact(anchor.get_net_idx());
        contact.set_layer_idx(layer_idx);
        contact.set_start_node_idx(a);
        contact.set_end_node_idx(b);
        contact.set_is_contact(true);
        contacts.push_back(std::move(contact));
      };
      for (auto route = std::next(first); route != end; ++route) {
        const auto& edge = edges[route->edge];
        connect(anchor.get_start_node_idx(), edge.get_start_node_idx());
        connect(anchor.get_end_node_idx(), edge.get_end_node_idx());
        removed[route->edge] = true;
      }
      merged = true;
    }
    first = end;
  }
  if (!merged) {
    return {};
  }

  std::set<EndpointPair> wire_endpoints;
  std::vector<TopoEdge> result;
  result.reserve(edges.size() + contacts.size());
  for (std::size_t i = 0; i < edges.size(); ++i) {
    if (removed[i]) {
      continue;
    }
    const auto& edge = edges[i];
    wire_endpoints.emplace(std::minmax(edge.get_start_node_idx(), edge.get_end_node_idx()));
    result.push_back(std::move(edges[i]));
  }
  for (auto& contact : contacts) {
    const EndpointPair endpoints = std::minmax(contact.get_start_node_idx(), contact.get_end_node_idx());
    if (wire_endpoints.contains(endpoints)) {
      contact_endpoints.erase(endpoints);
    } else {
      result.push_back(std::move(contact));
    }
  }
  edges = std::move(result);
  return contact_endpoints;
}

}  // namespace ircx

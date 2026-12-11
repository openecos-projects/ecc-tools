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
#include "TopoBuilder.hpp"

#include <algorithm>
#include <tuple>

#include "LayerShape.hpp"
#include "OffsetPinViaConnections.hpp"
#include "PinToViaConnections.hpp"
#include "Utility.hpp"

namespace ircx {
namespace {

struct NetTopo
{
  std::vector<TopoNode> nodes;
  std::vector<TopoEdge> edges;
};

GTLRectInt getSegmentEndpointShape(Segment& segment, const GTLPointInt& point)
{
  const bool is_horizontal = RCXUTIL.isHorizontalDominant(segment.get_start_point(), segment.get_end_point());
  GTLRectInt& shape = segment.get_shape();
  if (is_horizontal) {
    return GTLRectInt(RCXUTIL.x(point), RCXUTIL.minY(shape), RCXUTIL.x(point), RCXUTIL.maxY(shape));
  }
  return GTLRectInt(RCXUTIL.minX(shape), RCXUTIL.y(point), RCXUTIL.maxX(shape), RCXUTIL.y(point));
}

void registerRouteAndViaNodes(NetNodeRegistry& nodes, std::vector<Segment>& segments, std::vector<Via>& vias)
{
  for (Segment& segment : segments) {
    nodes.ensureNode(segment.get_layer_idx(), segment.get_start_point());
    nodes.ensureNode(segment.get_layer_idx(), segment.get_end_point());
  }
  for (Via& via : vias) {
    nodes.ensureNode(via.get_top_layer_shape().get_layer_idx(), via.get_point());
    nodes.ensureNode(via.get_bottom_layer_shape().get_layer_idx(), via.get_point());
  }
}

void appendSegmentEdge(int32_t net_idx, Segment& segment, NetNodeRegistry& nodes, std::vector<TopoEdge>& edges)
{
  const int32_t layer_idx = segment.get_layer_idx();
  const auto& start = segment.get_start_point();
  const auto& end = segment.get_end_point();
  const int32_t start_node_idx = nodes.nodeIdx(layer_idx, start);
  const int32_t end_node_idx = nodes.nodeIdx(layer_idx, end);
  nodes.mergeShape(start_node_idx, getSegmentEndpointShape(segment, start));
  nodes.mergeShape(end_node_idx, getSegmentEndpointShape(segment, end));

  TopoEdge edge(net_idx);
  edge.set_layer_idx(layer_idx);
  const bool start_first = RCXUTIL.x(start) < RCXUTIL.x(end)
                           || (RCXUTIL.x(start) == RCXUTIL.x(end) && RCXUTIL.y(start) <= RCXUTIL.y(end));
  edge.set_start_node_idx(start_first ? start_node_idx : end_node_idx);
  edge.set_end_node_idx(start_first ? end_node_idx : start_node_idx);
  if (start.x() == end.x() && start.y() == end.y()) {
    edge.set_shape(segment.get_shape());
  } else {
    edge.set_shape(segment.get_shape(), RCXUTIL.isHorizontalDominant(start, end));
  }
  edges.push_back(std::move(edge));
}

void appendMixedRouteContacts(int32_t net_idx, const std::vector<mixed_route::Line>& mixed_contacts,
                              NetNodeRegistry& nodes, std::vector<TopoEdge>& edges,
                              std::set<EndpointPair>& contact_endpoints)
{
  if (mixed_contacts.empty()) {
    return;
  }
  std::set<EndpointPair> connected;
  for (const auto& edge : edges) {
    connected.emplace(std::minmax(edge.get_start_node_idx(), edge.get_end_node_idx()));
  }
  for (const auto& contact : mixed_contacts) {
    const int32_t a = nodes.ensureNode(contact.layer, contact.a);
    const int32_t b = nodes.ensureNode(contact.layer, contact.b);
    const EndpointPair endpoints = std::minmax(a, b);
    if (!connected.emplace(endpoints).second) {
      continue;
    }
    contact_endpoints.emplace(endpoints);
    auto& edge = edges.emplace_back(net_idx);
    edge.set_layer_idx(contact.layer);
    edge.set_start_node_idx(a);
    edge.set_end_node_idx(b);
    edge.set_is_contact(true);
  }
}

void appendBridgeConnections(Net& net, NetNodeRegistry& nodes, std::vector<TopoNode>& node_list,
                             std::vector<TopoEdge>& edges, const std::set<EndpointPair>& contact_endpoints)
{
  auto append_bridge = [&](Segment& bridge) {
    const int32_t a = nodes.ensureNode(bridge.get_layer_idx(), bridge.get_start_point());
    const int32_t b = nodes.ensureNode(bridge.get_layer_idx(), bridge.get_end_point());
    if (!contact_endpoints.contains(std::minmax(a, b))) {
      appendSegmentEdge(net.get_net_idx(), bridge, nodes, edges);
    }
  };
  for (Segment& bridge : buildViaEnclosureConnections(net)) {
    append_bridge(bridge);
  }
  for (Segment& bridge : buildPinToViaConnections(net, node_list, edges)) {
    append_bridge(bridge);
  }
  for (Segment& bridge : buildOffsetPinViaConnections(net, node_list, edges)) {
    append_bridge(bridge);
  }
}

void appendViaEdges(int32_t net_idx, std::vector<Via>& vias, NetNodeRegistry& nodes, std::vector<TopoEdge>& edges)
{
  for (Via& via : vias) {
    const int32_t top_layer_idx = via.get_top_layer_shape().get_layer_idx();
    const int32_t bottom_layer_idx = via.get_bottom_layer_shape().get_layer_idx();
    const int32_t top_node_idx = nodes.nodeIdx(top_layer_idx, via.get_point());
    const int32_t bottom_node_idx = nodes.nodeIdx(bottom_layer_idx, via.get_point());
    nodes.mergeShape(top_node_idx, via.get_top_layer_shape().get_shape());
    nodes.mergeShape(bottom_node_idx, via.get_bottom_layer_shape().get_shape());

    TopoEdge edge(net_idx);
    edge.set_layer_idx(via.get_cut_layer_shape().get_layer_idx());
    edge.set_start_node_idx(top_node_idx);
    edge.set_end_node_idx(bottom_node_idx);
    edge.set_shape(via.get_cut_layer_shape().get_shape());
    edge.set_via_name(via.get_via_name());
    if (via.get_cut_rects().empty()) {
      edges.push_back(std::move(edge));
    } else {
      // Cuts share both electrical nodes. Extract parallel resistors using each
      // cut's actual dimensions, including its individual etch correction.
      for (const auto& cut : via.get_cut_rects()) {
        edge.set_shape(cut);
        edges.push_back(edge);
      }
    }
  }
}

NetTopo buildNetTopo(Net& net)
{
  NetTopo net_topo;
  NetNodeRegistry nodes(net, net_topo.nodes);

  std::vector<mixed_route::Line> mixed_contacts;
  auto segmented_routes = splitRoutes(net, mixed_contacts);
  auto& segments = segmented_routes.empty() ? net.get_segment_list() : segmented_routes;
  registerRouteAndViaNodes(nodes, segments, net.get_via_list());

  const bool is_pin_only_net = segments.empty() && net.get_via_list().empty();
  std::vector<Via> pin_vias;
  if (is_pin_only_net) {
    appendPinOnlyNetGeometry(RCXDM.getDatabase(), net, nodes, net_topo.edges, pin_vias);
  }

  for (Segment& segment : segments) {
    appendSegmentEdge(net.get_net_idx(), segment, nodes, net_topo.edges);
  }
  auto contact_endpoints = is_pin_only_net ? std::set<EndpointPair>{} : mergeParallelRoutes(net_topo.edges, net_topo.nodes);
  appendMixedRouteContacts(net.get_net_idx(), mixed_contacts, nodes, net_topo.edges, contact_endpoints);
  appendBridgeConnections(net, nodes, net_topo.nodes, net_topo.edges, contact_endpoints);
  appendViaEdges(net.get_net_idx(), is_pin_only_net ? pin_vias : net.get_via_list(), nodes, net_topo.edges);
  return net_topo;
}

void buildRegularNetTopoList(TopoPool& topo_pool)
{
  LayoutData& layout_data = RCXDM.getDatabase().get_layout_data();
  std::vector<Net>& net_list = layout_data.get_net_list();
  int32_t net_num = layout_data.get_regular_net_num();

  std::vector<NetTopo> net_topo_list(net_num);
  const int32_t max_threads = RCXDM.getConfig().thread_number > 0 ? RCXDM.getConfig().thread_number : omp_get_max_threads();
  const int32_t thread_num = RCXUTIL.getThreadNum(net_num, max_threads);
#pragma omp parallel for schedule(dynamic) num_threads(thread_num)
  for (int32_t net_idx = 0; net_idx < net_num; ++net_idx) {
    net_topo_list[net_idx] = buildNetTopo(net_list[net_idx]);
  }

  int32_t node_num = 0;
  int32_t edge_num = 0;
  for (const NetTopo& net_topo : net_topo_list) {
    node_num += static_cast<int32_t>(net_topo.nodes.size());
    edge_num += static_cast<int32_t>(net_topo.edges.size());
  }

  topo_pool.reserve(net_num, node_num, edge_num);
  for (NetTopo& net_topo : net_topo_list) {
    topo_pool.add_net(std::move(net_topo.nodes), std::move(net_topo.edges));
  }

#pragma omp parallel for schedule(dynamic) num_threads(thread_num)
  for (int32_t net_idx = 0; net_idx < net_num; ++net_idx) {
    std::span<TopoEdge> edge_list = topo_pool.get_net_edge_list(net_idx);
    for (TopoEdge& edge : edge_list) {
      edge.set_start_node_idx(topo_pool.get_node_idx(net_idx, edge.get_start_node_idx()));
      edge.set_end_node_idx(topo_pool.get_node_idx(net_idx, edge.get_end_node_idx()));
    }
  }
}

void buildSpecialEdgeList(TopoPool& topo_pool)
{
  Net& special_net = RCXDM.getDatabase().get_layout_data().get_special_net();
  std::vector<TopoEdge> special_edge_list;
  special_edge_list.reserve(special_net.get_segment_list().size() + special_net.get_patch_list().size());

  for (Segment& segment : special_net.get_segment_list()) {
    TopoEdge edge;
    edge.set_layer_idx(segment.get_layer_idx());
    edge.set_shape(segment.get_shape());
    special_edge_list.push_back(std::move(edge));
  }
  for (Patch& patch : special_net.get_patch_list()) {
    TopoEdge edge;
    edge.set_layer_idx(patch.get_layer_idx());
    edge.set_shape(patch.get_shape());
    special_edge_list.push_back(std::move(edge));
  }
  topo_pool.add_special_edge_list(std::move(special_edge_list));
}

}  // namespace

namespace {
using EndpointPair = std::pair<int32_t, int32_t>;

std::vector<Segment> splitRoutesAtViaCenters(Net& net)
{
  using Track = std::tuple<int32_t, bool, int32_t>;
  std::map<Track, std::set<int32_t>> centers;
  for (auto& via : net.get_via_list()) {
    const auto& point = via.get_point();
    for (const auto* enclosure : {&via.get_top_layer_shape(), &via.get_bottom_layer_shape()}) {
      const auto layer = enclosure->get_layer_idx();
      const auto& shape = enclosure->get_shape();
      if (layer < 0 || point.x() <= gtl::xl(shape) || point.x() >= gtl::xh(shape) || point.y() <= gtl::yl(shape) || point.y() >= gtl::yh(shape)) continue;
      centers[{layer, true, point.y()}].insert(point.x());
      centers[{layer, false, point.x()}].insert(point.y());
    }
  }
  if (centers.empty()) return {};

  std::vector<Segment> result;
  result.reserve(net.get_segment_list().size());
  for (auto& segment : net.get_segment_list()) {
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
      leg.set_shape(horizontal ? GTLRectInt(shape_lo, side_lo, shape_hi, side_hi) : GTLRectInt(side_lo, shape_lo, side_hi, shape_hi));
      result.push_back(std::move(leg));
    };
    // Keep the original exterior bounds and cut each interior rectangle at
    // the actual via center. The pieces still cover exactly the drawn metal.
    auto previous = lo;
    for (auto point = first; point != last; ++point) {
      append(previous, *point, previous == lo ? extent_lo : previous, *point);
      previous = *point;
    }
    append(previous, hi, previous, extent_hi);
  }
  return result;
}

// A full-length side contact is a rectangular conductor at every point along
// the span. Keep each original endpoint for pins and vias that use it.
std::set<EndpointPair> mergeParallelRoutes(std::vector<TopoEdge>& edges, std::vector<TopoNode>& nodes)
{
  if (edges.size() < 2) return {};
  using RouteSpan = std::tuple<int32_t, bool, int32_t, int32_t, int32_t, int32_t>;
  struct Route
  {
    RouteSpan span;
    int32_t lower, upper;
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
    if (start_axis >= end_axis || (horizontal ? start.y() != end.y() : start.x() != end.x())) continue;
    const auto& rect = edge.get_shape();
    routes.push_back({{edge.get_layer_idx(), horizontal, start_axis, end_axis, line.get_lower(), line.get_upper()},
                      horizontal ? gtl::yl(rect) : gtl::xl(rect), horizontal ? gtl::yh(rect) : gtl::xh(rect), i});
  }
  std::sort(routes.begin(), routes.end(), [](const Route& a, const Route& b) {
    return std::tie(a.span, a.lower, a.upper, a.edge) < std::tie(b.span, b.lower, b.upper, b.edge);
  });

  std::vector<bool> removed(edges.size());
  std::vector<TopoEdge> contacts;
  std::set<EndpointPair> contact_endpoints;
  bool merged = false;
  for (auto first = routes.begin(); first != routes.end();) {
    auto upper = first->upper;
    auto end = std::next(first);
    for (; end != routes.end() && end->span == first->span && end->lower <= upper; ++end)
      upper = std::max(upper, end->upper);
    if (end != std::next(first)) {
      auto& anchor = edges[first->edge];
      const auto& [layer, horizontal, start_axis, end_axis, lower_axis, upper_axis] = first->span;
      anchor.set_shape(horizontal ? GTLRectInt(lower_axis, first->lower, upper_axis, upper)
                                  : GTLRectInt(first->lower, lower_axis, upper, upper_axis),
                       horizontal);
      auto connect = [&](int32_t a, int32_t b) {
        const EndpointPair endpoints = std::minmax(a, b);
        if (a == b || !contact_endpoints.insert(endpoints).second) return;
        TopoEdge contact(anchor.get_net_idx());
        contact.set_layer_idx(layer);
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
  if (!merged) return {};
  std::set<EndpointPair> wire_endpoints;
  std::vector<TopoEdge> result;
  result.reserve(edges.size() + contacts.size());
  for (std::size_t i = 0; i < edges.size(); ++i) {
    if (removed[i]) continue;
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
}  // namespace

// public

void TopoBuilder::initInst()
{
  if (_tb_instance == nullptr) {
    _tb_instance = new TopoBuilder();
  }
}

TopoBuilder& TopoBuilder::getInst()
{
  if (_tb_instance == nullptr) {
    RCXLOG.error(Loc::current(), "The instance not initialized!");
  }
  return *_tb_instance;
}

void TopoBuilder::destroyInst()
{
  if (_tb_instance != nullptr) {
    delete _tb_instance;
    _tb_instance = nullptr;
  }
}

void TopoBuilder::build()
{
  Monitor monitor;
  RCXLOG.info(Loc::current(), "Starting...");

  TopoPool topo_pool;
  buildRegularNetTopoList(topo_pool);
  buildSpecialEdgeList(topo_pool);
  RCXDM.getDatabase().get_topo_pool() = std::move(topo_pool);

  RCXLOG.info(Loc::current(), "Completed", monitor.getStatsInfo());
}

// private

TopoBuilder* TopoBuilder::_tb_instance = nullptr;

void TopoBuilder::buildRegularNetTopoList()
{
  LayoutData& layout_data = RCXDM.getDatabase().get_layout_data();
  std::vector<Net>& net_list = layout_data.get_net_list();
  int32_t net_num = layout_data.get_regular_net_num();

  std::vector<TBTopo> net_topo_list(net_num);
  int32_t thread_num = RCXUTIL.getThreadNum(net_num, omp_get_max_threads());
#pragma omp parallel for schedule(dynamic) num_threads(thread_num)
  for (int32_t net_idx = 0; net_idx < net_num; ++net_idx) {
    net_topo_list[net_idx] = buildNetTopo(net_list[net_idx]);
  }

  int32_t node_num = 0;
  int32_t edge_num = 0;
  for (TBTopo& net_topo : net_topo_list) {
    node_num += static_cast<int32_t>(net_topo.get_node_list().size());
    edge_num += static_cast<int32_t>(net_topo.get_edge_list().size());
  }

  TopoPool& topo_pool = RCXDM.getDatabase().get_topo_pool();
  topo_pool.reserve(net_num, node_num, edge_num);
  for (TBTopo& net_topo : net_topo_list) {
    topo_pool.add_net(std::move(net_topo.get_node_list()), std::move(net_topo.get_edge_list()));
  }

  for (int32_t net_idx = 0; net_idx < net_num; ++net_idx) {
    std::span<TopoEdge> edge_list = topo_pool.get_net_edge_list(net_idx);
    for (TopoEdge& edge : edge_list) {
      edge.set_start_node_idx(topo_pool.get_node_idx(net_idx, edge.get_start_node_idx()));
      edge.set_end_node_idx(topo_pool.get_node_idx(net_idx, edge.get_end_node_idx()));
    }
  }
}

TBTopo TopoBuilder::buildNetTopo(Net& net)
{
  TBTopo net_topo;
  std::vector<TopoNode>& node_list = net_topo.get_node_list();
  std::vector<TopoEdge>& edge_list = net_topo.get_edge_list();
  NetNodeRegistry nodes(net, node_list);

  auto segmented_routes = splitRoutesAtViaCenters(net);
  auto& segments = segmented_routes.empty() ? net.get_segment_list() : segmented_routes;
  for (Segment& segment : segments) {
    appendNodeIfAbsent(net, node_list, node_key_to_idx_map, consumed_pin_name_set, segment.get_layer_idx(), segment.get_start_point());
    appendNodeIfAbsent(net, node_list, node_key_to_idx_map, consumed_pin_name_set, segment.get_layer_idx(), segment.get_end_point());
  }
  for (Via& via : net.get_via_list()) {
    appendNodeIfAbsent(net, node_list, node_key_to_idx_map, consumed_pin_name_set, via.get_top_layer_shape().get_layer_idx(), via.get_point());
    appendNodeIfAbsent(net, node_list, node_key_to_idx_map, consumed_pin_name_set, via.get_bottom_layer_shape().get_layer_idx(), via.get_point());
  }

  // A pin owns metal of its own: the layer shapes it declares continue past the
  // point where routing attaches to it, and on a net without any routing that
  // metal is the whole conductor.  Seed a node per long-edge endpoint so those
  // shapes take part in the network instead of collapsing to nothing.  The
  // endpoints are pulled half a line width inwards whenever the end sits on a
  // crossing with a wider shape of the same layer, because the resistance there
  // is counted up to the crossing centre line rather than to the outer corner.
  const std::map<int32_t, RoutingLayer>& routing_layer_map = RCXDM.getDatabase().get_layout_data().get_routing_layer_map();
  // A net whose only metal is the pin shapes has nothing else describing that
  // metal, so the shapes become the conductor.  On a routed net the routing is
  // the conductor, and adding the shapes on top of it would place a second path
  // in parallel with the first.
  const bool is_pin_only_net = net.get_segment_list().empty() && net.get_via_list().empty();
  for (Pin& pin : net.get_pin_list()) {
    for (LayerShape& layer_shape : pin.get_layer_shape_list()) {
      if (!is_pin_only_net) {
        continue;
      }
      if (routing_layer_map.count(layer_shape.get_layer_idx()) == 0) {
        continue;
      }
      const GTLRectInt& rect = layer_shape.get_shape();
      const int32_t x_low = RCXUTIL.minX(rect);
      const int32_t x_high = RCXUTIL.maxX(rect);
      const int32_t y_low = RCXUTIL.minY(rect);
      const int32_t y_high = RCXUTIL.maxY(rect);
      const bool is_horizontal = (x_high - x_low) >= (y_high - y_low);
      const int32_t half_short_edge = (is_horizontal ? (y_high - y_low) : (x_high - x_low)) / 2;
      const int32_t centre_y = (y_low + y_high) / 2;
      const int32_t centre_x = (x_low + x_high) / 2;
      const bool is_start_crossing = isEndOnWiderSameLayerShape(pin, layer_shape, is_horizontal, true);
      const bool is_end_crossing = isEndOnWiderSameLayerShape(pin, layer_shape, is_horizontal, false);
      const int32_t start_inset = is_start_crossing ? half_short_edge : 0;
      const int32_t end_inset = is_end_crossing ? half_short_edge : 0;
      const GTLPointInt start_point = is_horizontal ? GTLPointInt(x_low + start_inset, centre_y) : GTLPointInt(centre_x, y_low + start_inset);
      const GTLPointInt end_point = is_horizontal ? GTLPointInt(x_high - end_inset, centre_y) : GTLPointInt(centre_x, y_high - end_inset);
      appendNodeIfAbsent(net, node_list, node_key_to_idx_map, consumed_pin_name_set, layer_shape.get_layer_idx(), start_point);
      appendNodeIfAbsent(net, node_list, node_key_to_idx_map, consumed_pin_name_set, layer_shape.get_layer_idx(), end_point);

      // The shape itself conducts between the two endpoints it just produced.
      const int32_t start_node_idx =
          node_key_to_idx_map[TBNodeKey(layer_shape.get_layer_idx(), RCXUTIL.x(start_point), RCXUTIL.y(start_point))];
      const int32_t end_node_idx = node_key_to_idx_map[TBNodeKey(layer_shape.get_layer_idx(), RCXUTIL.x(end_point), RCXUTIL.y(end_point))];
      if (start_node_idx == end_node_idx) {
        continue;
      }
      TopoEdge pin_edge(net.get_net_idx());
      pin_edge.set_layer_idx(layer_shape.get_layer_idx());
      pin_edge.set_start_node_idx(start_node_idx);
      pin_edge.set_end_node_idx(end_node_idx);
      pin_edge.set_shape(rect);
      edge_list.push_back(std::move(pin_edge));
    }
  }

  const auto nodeIndex = [&](int32_t layer, const GTLPointInt& point) {
    return node_key_to_idx_map.at(TBNodeKey(layer, RCXUTIL.x(point), RCXUTIL.y(point)));
  };
  auto append_route = [&](Segment& segment) {
    int32_t layer_idx = segment.get_layer_idx();
    int32_t start_node_idx = nodeIndex(layer_idx, segment.get_start_point());
    int32_t end_node_idx = nodeIndex(layer_idx, segment.get_end_point());
    mergeNodeShape(node_list, start_node_idx, getSegmentEndpointShape(segment, segment.get_start_point()));
    mergeNodeShape(node_list, end_node_idx, getSegmentEndpointShape(segment, segment.get_end_point()));

    TopoEdge edge(net.get_net_idx());
    edge.set_layer_idx(layer_idx);
    if (RCXUTIL.x(segment.get_start_point()) < RCXUTIL.x(segment.get_end_point())
        || (RCXUTIL.x(segment.get_start_point()) == RCXUTIL.x(segment.get_end_point())
            && RCXUTIL.y(segment.get_start_point()) <= RCXUTIL.y(segment.get_end_point()))) {
      edge.set_start_node_idx(start_node_idx);
      edge.set_end_node_idx(end_node_idx);
    } else {
      edge.set_start_node_idx(end_node_idx);
      edge.set_end_node_idx(start_node_idx);
    }
    const auto& start = segment.get_start_point();
    const auto& end = segment.get_end_point();
    if (start.x() == end.x() && start.y() == end.y()) {
      edge.set_shape(segment.get_shape());
    } else {
      edge.set_shape(segment.get_shape(), RCXUTIL.isHorizontalDominant(start, end));
    }
    edge_list.push_back(std::move(edge));
  };
  for (Segment& segment : segments) {
    append_route(segment);
  }
  const auto contact_endpoints = is_pin_only_net ? std::set<EndpointPair>{} : mergeParallelRoutes(edge_list, node_list);
  auto append_bridge = [&](Segment& bridge) {
    const auto layer = bridge.get_layer_idx();
    const auto& start = bridge.get_start_point();
    const auto& end = bridge.get_end_point();
    appendNodeIfAbsent(net, node_list, node_key_to_idx_map, consumed_pin_name_set, layer, start);
    appendNodeIfAbsent(net, node_list, node_key_to_idx_map, consumed_pin_name_set, layer, end);
    // A merged conductor already connects this pair through its contact edge.
    if (!contact_endpoints.contains(std::minmax(nodeIndex(layer, start), nodeIndex(layer, end)))) append_route(bridge);
  };
  for (Segment& bridge : buildViaEnclosureConnections(net)) {
    append_bridge(bridge);
  }
  for (Segment& bridge : buildPinToViaConnections(net, node_list, edge_list)) {
    append_bridge(bridge);
  }
  for (Segment& bridge : buildOffsetPinViaConnections(net, node_list, edge_list)) {
    append_bridge(bridge);
  }

  for (Segment& segment : segments) {
    appendSegmentEdge(net.get_net_idx(), segment, nodes, edge_list);
  }
  auto contact_endpoints = is_pin_only_net ? std::set<EndpointPair>{} : mergeParallelRoutes(edge_list, node_list);
  appendMixedRouteContacts(net.get_net_idx(), mixed_contacts, nodes, edge_list, contact_endpoints);
  appendBridgeConnections(net, nodes, node_list, edge_list, contact_endpoints);
  appendViaEdges(net.get_net_idx(), is_pin_only_net ? pin_vias : net.get_via_list(), nodes, edge_list);
  return net_topo;
}

// True when the given long-axis end of `layer_shape` is covered by another shape
// of the same pin on the same layer that reaches further sideways, which makes the
// end a crossing rather than the free end of the metal.
bool TopoBuilder::isEndOnWiderSameLayerShape(Pin& pin, const LayerShape& layer_shape, bool is_horizontal, bool is_start)
{
  const GTLRectInt& rect = layer_shape.get_shape();
  const int32_t own_span = is_horizontal ? (RCXUTIL.maxX(rect) - RCXUTIL.minX(rect)) : (RCXUTIL.maxY(rect) - RCXUTIL.minY(rect));
  const int32_t own_width = is_horizontal ? (RCXUTIL.maxY(rect) - RCXUTIL.minY(rect)) : (RCXUTIL.maxX(rect) - RCXUTIL.minX(rect));
  const int32_t end_coord =
      is_horizontal ? (is_start ? RCXUTIL.minX(rect) : RCXUTIL.maxX(rect)) : (is_start ? RCXUTIL.minY(rect) : RCXUTIL.maxY(rect));
  for (LayerShape& peer : pin.get_layer_shape_list()) {
    if (peer.get_layer_idx() != layer_shape.get_layer_idx()) {
      continue;
    }
    const GTLRectInt& peer_rect = peer.get_shape();
    if (RCXUTIL.minX(peer_rect) == RCXUTIL.minX(rect) && RCXUTIL.maxX(peer_rect) == RCXUTIL.maxX(rect) && RCXUTIL.minY(peer_rect) == RCXUTIL.minY(rect)
        && RCXUTIL.maxY(peer_rect) == RCXUTIL.maxY(rect)) {
      continue;
    }
    const int32_t peer_width = is_horizontal ? (RCXUTIL.maxY(peer_rect) - RCXUTIL.minY(peer_rect)) : (RCXUTIL.maxX(peer_rect) - RCXUTIL.minX(peer_rect));
    if (peer_width <= own_width) {
      continue;
    }
    const int32_t side_low = is_horizontal ? RCXUTIL.minY(peer_rect) : RCXUTIL.minX(peer_rect);
    const int32_t side_high = is_horizontal ? RCXUTIL.maxY(peer_rect) : RCXUTIL.maxX(peer_rect);
    const int32_t own_side_low = is_horizontal ? RCXUTIL.minY(rect) : RCXUTIL.minX(rect);
    const int32_t own_side_high = is_horizontal ? RCXUTIL.maxY(rect) : RCXUTIL.maxX(rect);
    const int32_t peer_end_low = is_horizontal ? RCXUTIL.minX(peer_rect) : RCXUTIL.minY(peer_rect);
    const int32_t peer_end_high = is_horizontal ? RCXUTIL.maxX(peer_rect) : RCXUTIL.maxY(peer_rect);
    const bool is_covering_end = peer_end_low <= end_coord && end_coord <= peer_end_high;
    const bool is_reaching_sideways = side_low < own_side_low || side_high > own_side_high;
    if (is_covering_end && is_reaching_sideways && peer_width > own_width) {
      return true;
    }
  }
  (void)own_span;
  return false;
}

void TopoBuilder::appendNodeIfAbsent(Net& net, std::vector<TopoNode>& node_list, std::map<TBNodeKey, int32_t>& node_key_to_idx_map,
                                     std::set<std::string>& consumed_pin_name_set, int32_t layer_idx, const GTLPointInt& point)
{
  TBNodeKey node_key(layer_idx, RCXUTIL.x(point), RCXUTIL.y(point));
  if (node_key_to_idx_map.count(node_key) != 0) {
    return;
  }

  TopoNode node(net.get_net_idx());
  node.set_layer_idx(layer_idx);
  node.set_point(point);

  bool is_shape_valid = false;
  for (Pin& pin : net.get_pin_list()) {
    if (consumed_pin_name_set.count(pin.get_pin_name()) != 0) {
      continue;
    }
    for (LayerShape& layer_shape : pin.get_layer_shape_list()) {
      if (layer_shape.get_layer_idx() != layer_idx) {
        continue;
      }

      GTLRectInt& pin_shape = layer_shape.get_shape();
      if (RCXUTIL.rectContainsPoint(pin_shape, point)) {
        consumed_pin_name_set.insert(pin.get_pin_name());
        node.set_pin_name(pin.get_pin_name());
        node.set_shape(pin_shape);
        node.set_is_shape_valid(true);
        is_shape_valid = true;
        break;
      }
    }
    if (is_shape_valid) {
      break;
    }
  }
  if (!is_shape_valid) {
    node.set_shape(GTLRectInt(RCXUTIL.x(point) - 1, RCXUTIL.y(point) - 1, RCXUTIL.x(point) + 1, RCXUTIL.y(point) + 1));
  }

  node_key_to_idx_map[node_key] = appendNode(node_list, std::move(node));
}

int32_t TopoBuilder::appendNode(std::vector<TopoNode>& node_list, TopoNode node)
{
  node_list.push_back(std::move(node));
  return static_cast<int32_t>(node_list.size()) - 1;
}

void TopoBuilder::mergeNodeShape(std::vector<TopoNode>& node_list, int32_t node_idx, const GTLRectInt& shape)
{
  TopoNode& node = node_list[node_idx];
  if (!node.get_is_shape_valid()) {
    node.set_shape(shape);
    node.set_is_shape_valid(true);
    return;
  }

  GTLRectInt& old_shape = node.get_shape();
  node.set_shape(RCXUTIL.getBoundingRect(old_shape, shape));
}

GTLRectInt TopoBuilder::getSegmentEndpointShape(Segment& segment, const GTLPointInt& point)
{
  bool is_horizontal = RCXUTIL.isHorizontalDominant(segment.get_start_point(), segment.get_end_point());
  GTLRectInt& shape = segment.get_shape();
  if (is_horizontal) {
    return GTLRectInt(RCXUTIL.x(point), RCXUTIL.minY(shape), RCXUTIL.x(point), RCXUTIL.maxY(shape));
  }
  return GTLRectInt(RCXUTIL.minX(shape), RCXUTIL.y(point), RCXUTIL.maxX(shape), RCXUTIL.y(point));
}

void TopoBuilder::buildSpecialEdgeList()
{
  Net& special_net = RCXDM.getDatabase().get_layout_data().get_special_net();
  std::vector<TopoEdge> special_edge_list;
  special_edge_list.reserve(special_net.get_segment_list().size() + special_net.get_patch_list().size());

  for (Segment& segment : special_net.get_segment_list()) {
    TopoEdge edge;
    edge.set_layer_idx(segment.get_layer_idx());
    edge.set_shape(segment.get_shape());
    special_edge_list.push_back(std::move(edge));
  }
  for (Patch& patch : special_net.get_patch_list()) {
    TopoEdge edge;
    edge.set_layer_idx(patch.get_layer_idx());
    edge.set_shape(patch.get_shape());
    special_edge_list.push_back(std::move(edge));
  }
  RCXDM.getDatabase().get_topo_pool().add_special_edge_list(std::move(special_edge_list));
}

}  // namespace ircx

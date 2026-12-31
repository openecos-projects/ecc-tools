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
#include <span>

#include "DataManager.hpp"
#include "Logger.hpp"
#include "MixedRouteContacts.hpp"
#include "Monitor.hpp"
#include "NetNodeRegistry.hpp"
#include "OffsetPinViaConnections.hpp"
#include "PinOnlyTopology.hpp"
#include "RouteBridges.hpp"
#include "RoutePreprocessor.hpp"
#include "Utility.hpp"

namespace ircx {
namespace {

struct NetTopo
{
  std::vector<TopoNode> nodes;
  std::vector<TopoEdge> edges;
  bool has_disconnected_pins = false;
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
  ensureAllPinsRepresented(RCXDM.getDatabase(), net, nodes, net_topo.nodes, net_topo.edges, pin_vias, contact_endpoints);
  if (!is_pin_only_net) {
    appendViaEdges(net.get_net_idx(), net.get_via_list(), nodes, net_topo.edges);
  }
  if (!pin_vias.empty()) {
    appendViaEdges(net.get_net_idx(), pin_vias, nodes, net_topo.edges);
  }
  net_topo.has_disconnected_pins
      = connectTouchingAndCheckOpenPins(RCXDM.getDatabase(), net, net_topo.nodes, net_topo.edges, contact_endpoints);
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
  int32_t disconnected_net_count = 0;
  std::string sample_disconnected_nets;
  for (int32_t net_idx = 0; net_idx < net_num; ++net_idx) {
    const NetTopo& net_topo = net_topo_list[net_idx];
    node_num += static_cast<int32_t>(net_topo.nodes.size());
    edge_num += static_cast<int32_t>(net_topo.edges.size());
    if (net_topo.has_disconnected_pins) {
      if (disconnected_net_count < 5) {
        if (!sample_disconnected_nets.empty()) {
          sample_disconnected_nets += ", ";
        }
        sample_disconnected_nets += net_list[net_idx].get_net_name();
      }
      ++disconnected_net_count;
    }
  }
  if (disconnected_net_count > 0) {
    RCXLOG.warn(Loc::current(), "Detected ", disconnected_net_count,
                " open/partially-routed net(s) with disconnected pin components (samples: ", sample_disconnected_nets,
                "); preserving all logical pins in *CONN.");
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

}  // namespace ircx

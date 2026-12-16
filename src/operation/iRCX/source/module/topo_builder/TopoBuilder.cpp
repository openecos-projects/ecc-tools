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

#include "MixedRouteContacts.hpp"
#include "OffsetPinViaConnections.hpp"
#include "PinOnlyTopology.hpp"
#include "PinToViaConnections.hpp"
#include "RoutePreprocessor.hpp"
#include "Utility.hpp"
#include "ViaEnclosureConnections.hpp"

namespace ircx {
namespace {

GTLRectInt getSegmentEndpointShape(Segment& segment, const GTLPointInt& point)
{
  const bool is_horizontal = RCXUTIL.isHorizontalDominant(segment.get_start_point(), segment.get_end_point());
  GTLRectInt& shape = segment.get_shape();
  if (is_horizontal) {
    return GTLRectInt(RCXUTIL.x(point), RCXUTIL.minY(shape), RCXUTIL.x(point), RCXUTIL.maxY(shape));
  }
  return GTLRectInt(RCXUTIL.minX(shape), RCXUTIL.y(point), RCXUTIL.maxX(shape), RCXUTIL.y(point));
}

// Tracks unique (layer, x, y) topology nodes for one net, binding each logical
// pin at most once and merging endpoint bounding shapes incrementally.
class NetNodeRegistry
{
 public:
  NetNodeRegistry(Net& net, std::vector<TopoNode>& nodes) : _net(net), _nodes(nodes) {}

  int32_t ensureNode(int32_t layer_idx, const GTLPointInt& point)
  {
    const TBNodeKey key(layer_idx, RCXUTIL.x(point), RCXUTIL.y(point));
    if (const auto it = _key_to_idx.find(key); it != _key_to_idx.end()) {
      return it->second;
    }

    TopoNode node(_net.get_net_idx());
    node.set_layer_idx(layer_idx);
    node.set_point(point);
    if (!tryBindPin(node, layer_idx, point)) {
      node.set_shape(GTLRectInt(RCXUTIL.x(point) - 1, RCXUTIL.y(point) - 1, RCXUTIL.x(point) + 1, RCXUTIL.y(point) + 1));
    }

    const int32_t idx = static_cast<int32_t>(_nodes.size());
    _nodes.push_back(std::move(node));
    _key_to_idx.emplace(key, idx);
    return idx;
  }

  int32_t nodeIdx(int32_t layer_idx, const GTLPointInt& point) const
  {
    return _key_to_idx.at(TBNodeKey(layer_idx, point.x(), point.y()));
  }

  void mergeShape(int32_t node_idx, const GTLRectInt& shape)
  {
    TopoNode& node = _nodes[node_idx];
    if (!node.get_is_shape_valid()) {
      node.set_shape(shape);
      node.set_is_shape_valid(true);
      return;
    }
    node.set_shape(RCXUTIL.getBoundingRect(node.get_shape(), shape));
  }

  void resetShape(int32_t node_idx) { _nodes[node_idx].set_is_shape_valid(false); }

  PinOnlyNodeCallbacks asPinOnlyCallbacks()
  {
    return {
        [this](int32_t layer_idx, const GTLPointInt& point) { return ensureNode(layer_idx, point); },
        [this](int32_t node_idx) { resetShape(node_idx); },
        [this](int32_t node_idx, const GTLRectInt& shape) { mergeShape(node_idx, shape); },
    };
  }

 private:
  bool tryBindPin(TopoNode& node, int32_t layer_idx, const GTLPointInt& point)
  {
    for (Pin& pin : _net.get_pin_list()) {
      if (_consumed_pins.contains(pin.get_pin_name())) {
        continue;
      }
      for (LayerShape& layer_shape : pin.get_layer_shape_list()) {
        if (layer_shape.get_layer_idx() != layer_idx) {
          continue;
        }
        GTLRectInt& pin_shape = layer_shape.get_shape();
        if (RCXUTIL.rectContainsPoint(pin_shape, point)) {
          _consumed_pins.insert(pin.get_pin_name());
          node.set_pin_name(pin.get_pin_name());
          node.set_shape(pin_shape);
          node.set_is_shape_valid(true);
          return true;
        }
      }
    }
    return false;
  }

  Net& _net;
  std::vector<TopoNode>& _nodes;
  std::map<TBNodeKey, int32_t> _key_to_idx;
  std::set<std::string> _consumed_pins;
};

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

  buildRegularNetTopoList();
  buildSpecialEdgeList();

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

  std::vector<mixed_route::Line> mixed_contacts;
  auto segmented_routes = splitRoutes(net, mixed_contacts);
  auto& segments = segmented_routes.empty() ? net.get_segment_list() : segmented_routes;
  registerRouteAndViaNodes(nodes, segments, net.get_via_list());

  const bool is_pin_only_net = segments.empty() && net.get_via_list().empty();
  std::vector<Via> pin_vias;
  if (is_pin_only_net) {
    appendPinOnlyNetGeometry(RCXDM.getDatabase(), net, nodes.asPinOnlyCallbacks(), edge_list, pin_vias);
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

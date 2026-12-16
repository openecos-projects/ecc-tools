// ***************************************************************************************
// Copyright (c) 2023-2025 Peng Cheng Laboratory
// Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip
//
// iEDA is licensed under Mulan PSL v2.
// You can use this software according to the terms and conditions of the Mulan PSL v2.
// You may obtain a copy of Mulan PSL v2 at:
// http://license.coscl.org.cn/MulanPSL2
//
// THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
// EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT,
// MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
//
// See the Mulan PSL v2 for more details.
// ***************************************************************************************
#pragma once

/**
 * @file check_connection.h
 * @author yell
 * @brief check net connectivity
 * @version 0.1
 * @date 2023-03-01
 */

#include <boost/graph/adjacency_list.hpp>
#include <boost/graph/depth_first_search.hpp>
#include <boost/graph/graph_traits.hpp>
#include <boost/graph/properties.hpp>
#include <boost/property_map/property_map.hpp>
#include <algorithm>
#include <iostream>
#include <set>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "IdbNet.h"

using namespace idb;

namespace idm {

enum class NodeType : int8_t
{
  kNone,
  kPin,
  kSegment,
  kMax
};

enum class CheckInfo : int8_t
{
  kNone,
  kConnected,
  kDisconnected,
  kHasRing,
  kMax
};

class CheckNode
{
 public:
  template <class Object>
  CheckNode(Object* object, int id, NodeType type) : _id(id), _type(type), _geometry(object)
  {
  }
  CheckNode(IdbRoutingGeometry geometry, int id) : _id(id), _type(NodeType::kSegment), _geometry(std::move(geometry)) {}
  bool is_pin() const { return _type == NodeType::kPin; }
  int get_id() const { return _id; }
  int get_graph_id() const { return _graph_id; }
  bool is_visited() const { return _graph_id != -1; }
  void set_graph_id(int graph_id) { _graph_id = graph_id; }

  bool isIntersection(const CheckNode& other) const { return !(is_pin() && other.is_pin()) && _geometry.intersects(other._geometry); }

 private:
  int _graph_id = -1;
  int _id = -1;
  NodeType _type = NodeType::kNone;
  IdbRoutingGeometry _geometry;
};

typedef boost::adjacency_list<boost::vecS, boost::vecS, boost::undirectedS> BglGraph;
typedef boost::graph_traits<BglGraph>::vertex_descriptor Vertex;
typedef boost::graph_traits<BglGraph>::edge_descriptor Edge;

class NetGraph
{
 public:
  NetGraph() {}
  ~NetGraph() = default;

  /// getter
  int get_id() { return _graph_id; }
  int get_pin_num() { return _connected_pins.size(); }
  int get_vertex_num() { return boost::num_vertices(_graph); }
  int get_edge_num() { return boost::num_edges(_graph); }
  BglGraph& get_graph() { return _graph; }
  bool has_ring()
  {
    int vertex_num = boost::num_vertices(_graph);
    int edge_num = boost::num_edges(_graph);

    return vertex_num > 0 && edge_num > 0 && vertex_num <= edge_num ? true : false;
  }

  /// setter
  void set_id(int graph_id) { _graph_id = graph_id; }

  /// operator
  void add_vertex(int vertex)
  {
    if (_vertex_map.find(vertex) == _vertex_map.end()) {
      _vertex_map.emplace(vertex, boost::add_vertex(_graph));
    }
  }
  void add_edge(int vertex_1, int vertex_2)
  {
    add_vertex(vertex_1);
    add_vertex(vertex_2);

    const auto edge = std::minmax(vertex_1, vertex_2);
    if (_edge_set.emplace(edge).second) {
      boost::add_edge(_vertex_map.at(vertex_1), _vertex_map.at(vertex_2), _graph);
    }
  }
  int num_edge() { return boost::num_edges(_graph); }

  void addConnectedPin(int pin_index) { _connected_pins.emplace(pin_index); }

 private:
  std::set<int> _connected_pins;  /// connected pin index list in this graph
  std::set<std::pair<int, int>> _edge_set;
  std::unordered_map<int, Vertex> _vertex_map;
  BglGraph _graph;
  int _graph_id = -1;
};

class CheckNet
{
 public:
  CheckNet(IdbNet* net) { wrapNet(net); }
  ~CheckNet() = default;

  CheckNet(const CheckNet&) = delete;
  CheckNet& operator=(const CheckNet&) = delete;

  CheckInfo checkNetConnection();
  CheckInfo isAllPinConnected();
  bool hasRing();

 private:
  std::string _net_name;
  std::vector<CheckNode> _node_list;
  std::vector<NetGraph> _graph_list;
  int _pin_num = -1;

  void wrapNet(IdbNet* net);
  void buildGraph();
};

}  // namespace idm

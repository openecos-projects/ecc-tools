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
#include "utility/logger/Logger.hpp"
#include "check_connection.h"

#include "IdbNet.h"
#include "IdbPins.h"
#include "IdbRegularWire.h"

namespace idm {

void CheckNet::wrapNet(IdbNet* net)
{
  if (net->is_pinless_special_net()) {
    return;
  }
  _net_name = net->get_net_name();
  _pin_num = net->get_pin_number();
  _node_list.reserve(_pin_num + net->get_segment_num());
  for (auto* pins : {net->get_instance_pin_list(), net->get_io_pins()}) {
    for (auto* pin : pins->get_pin_list()) {
      _node_list.emplace_back(pin, _node_list.size(), NodeType::kPin);
    }
  }
  for (auto& geometry : net->get_routing_nodes()) {
    _node_list.emplace_back(std::move(geometry), _node_list.size());
  }
}

void CheckNet::buildGraph()
{
  // Visit iteratively so a long routed chain does not exhaust the call stack.
  std::vector<int> queue;
  for (auto& start : _node_list) {
    if (start.is_visited()) {
      continue;
    }
    auto& graph = _graph_list.emplace_back();
    graph.set_id(_graph_list.size() - 1);
    start.set_graph_id(graph.get_id());
    queue.clear();
    queue.push_back(start.get_id());
    for (size_t i = 0; i < queue.size(); ++i) {
      auto& node = _node_list[queue[i]];
      graph.add_vertex(node.get_id());
      if (node.is_pin()) {
        graph.addConnectedPin(node.get_id());
      }
      for (auto& other : _node_list) {
        if (&node == &other || (other.is_visited() && other.get_graph_id() != graph.get_id()) || !node.isIntersection(other)) {
          continue;
        }
        if (!other.is_visited()) {
          other.set_graph_id(graph.get_id());
          queue.push_back(other.get_id());
        }
        // Include non-tree edges as well, so hasRing() sees the complete graph.
        graph.add_edge(node.get_id(), other.get_id());
      }
    }
  }
}

CheckInfo CheckNet::checkNetConnection()
{
  if (_pin_num < 0) {
    return CheckInfo::kNone;
  }
  if (_pin_num < 2 || _node_list.size() == static_cast<size_t>(_pin_num)) {
    return CheckInfo::kDisconnected;
  }

  buildGraph();

  hasRing();

  return isAllPinConnected();
}

CheckInfo CheckNet::isAllPinConnected()
{
  for (auto& net_graph : _graph_list) {
    if (_pin_num >= 0 && _pin_num == net_graph.get_pin_num()) {
      // ECCLOG.info(ecc::Loc::current(), "[CheckNet Info] Net ", _net_name, " is connected.");
      return CheckInfo::kConnected;
    }
  }

  ECCLOG.warn(ecc::Loc::current(), "[CheckNet Error] Net ", _net_name, " is disconnected.");
  return CheckInfo::kDisconnected;
}

bool CheckNet::hasRing()
{
  for (auto& net_graph : _graph_list) {
    if (net_graph.has_ring()) {
      ECCLOG.warn(ecc::Loc::current(), "[CheckNet Error] Net ", _net_name, " has ring.", " vertex_num = ", net_graph.get_vertex_num(), " edge_num = ", net_graph.get_edge_num());
      return true;
    }
  }

  //   ECCLOG.info(ecc::Loc::current(), "[CheckNet Info] Net ", _net_name, " has no ring.");
  return false;
}

}  // namespace idm

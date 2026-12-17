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
#pragma once

#include <compare>
#include <cstdint>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "Net.hpp"
#include "TopoNode.hpp"
#include "Utility.hpp"

namespace ircx {

// Tracks unique (layer, x, y) topology nodes for one net, binding each logical
// pin at most once and merging endpoint bounding shapes incrementally.
class NetNodeRegistry
{
 public:
  NetNodeRegistry(Net& net, std::vector<TopoNode>& nodes) : _net(net), _nodes(nodes) {}

  int32_t ensureNode(int32_t layer_idx, const GTLPointInt& point)
  {
    const NodeKey key{layer_idx, RCXUTIL.x(point), RCXUTIL.y(point)};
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
    return _key_to_idx.at(NodeKey{layer_idx, point.x(), point.y()});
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

  struct NodeKey
  {
    int32_t layer_idx = -1;
    int32_t x = -1;
    int32_t y = -1;
    auto operator<=>(const NodeKey&) const = default;
  };

  Net& _net;
  std::vector<TopoNode>& _nodes;
  std::map<NodeKey, int32_t> _key_to_idx;
  std::set<std::string> _consumed_pins;
};

}  // namespace ircx

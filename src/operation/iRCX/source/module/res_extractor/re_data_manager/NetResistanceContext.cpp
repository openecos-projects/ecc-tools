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
// See the Mulan PSL v2 for more details.
// ***************************************************************************************
#include "NetResistanceContext.hpp"

#include "Pin.hpp"
#include "Utility.hpp"

namespace ircx {
namespace {

uint64_t makeNodeLayerKey(int32_t node_idx, int32_t layer_idx)
{
  return (static_cast<uint64_t>(static_cast<uint32_t>(node_idx)) << 32)
         | static_cast<uint64_t>(static_cast<uint32_t>(layer_idx));
}

}  // namespace

NetResistanceContext::NetResistanceContext(Database& database, int32_t net_idx, std::span<TopoEdge> edges)
    : _topo_pool(database.get_topo_pool())
{
  auto& net_list = database.get_layout_data().get_net_list();
  if (net_idx >= 0 && net_idx < static_cast<int32_t>(net_list.size())) {
    _net_vias = &net_list[net_idx].get_via_list();
    for (Pin& pin : net_list[net_idx].get_pin_list()) {
      if (pin.get_is_port()) {
        continue;
      }
      for (LayerShape& ls : pin.get_layer_shape_list()) {
        _stdcell_pins_by_layer[ls.get_layer_idx()].push_back(ls.get_shape());
      }
    }
  }

  if (edges.size() <= 1 && _stdcell_pins_by_layer.empty()) {
    return;
  }

  auto add_orient = [&](int32_t node_idx, int32_t layer_idx, bool is_horizontal) {
    uint16_t& packed = _node_layer_orient_counts[makeNodeLayerKey(node_idx, layer_idx)];
    if (is_horizontal) {
      if ((packed & 0xFFu) < 255u) {
        ++packed;
      }
    } else {
      if (((packed >> 8u) & 0xFFu) < 255u) {
        packed = static_cast<uint16_t>(packed + 0x100u);
      }
    }
  };

  _node_layer_orient_counts.reserve(edges.size() * 2);
  _node_has_via.reserve(edges.size());
  _node_total_degree.reserve(edges.size() * 2);
  for (TopoEdge& edge : edges) {
    ++_node_total_degree[edge.get_start_node_idx()];
    ++_node_total_degree[edge.get_end_node_idx()];
    if (edge.get_is_contact()) {
      continue;
    }
    if (edge.get_is_via()) {
      _node_has_via[edge.get_start_node_idx()] = 1u;
      _node_has_via[edge.get_end_node_idx()] = 1u;
      continue;
    }
    const bool is_horizontal = edge.get_line_segment().get_is_horizontal();
    add_orient(edge.get_start_node_idx(), edge.get_layer_idx(), is_horizontal);
    add_orient(edge.get_end_node_idx(), edge.get_layer_idx(), is_horizontal);
  }
}

std::span<const GTLRectInt> NetResistanceContext::stdcellPinsOnLayer(int32_t layer_idx) const
{
  const auto it = _stdcell_pins_by_layer.find(layer_idx);
  if (it == _stdcell_pins_by_layer.end()) {
    return {};
  }
  return it->second;
}

uint16_t NetResistanceContext::orientCounts(int32_t node_idx, int32_t layer_idx) const
{
  const auto it = _node_layer_orient_counts.find(makeNodeLayerKey(node_idx, layer_idx));
  return it == _node_layer_orient_counts.end() ? 0u : it->second;
}

bool NetResistanceContext::hasLongitudinalViaPad(int32_t node_idx, int32_t layer_idx, bool is_horizontal, int32_t width_dbu) const
{
  if (_net_vias == nullptr || _net_vias->empty()) {
    return true;
  }
  GTLPointInt& pt = _topo_pool.get_node(node_idx).get_point();
  const int32_t px = RCXUTIL.x(pt);
  const int32_t py = RCXUTIL.y(pt);
  bool matched_any_via = false;
  for (Via& via : *_net_vias) {
    if (RCXUTIL.x(via.get_point()) != px || RCXUTIL.y(via.get_point()) != py) {
      continue;
    }
    for (LayerShape* enc : {&via.get_bottom_layer_shape(), &via.get_top_layer_shape()}) {
      if (enc->get_layer_idx() != layer_idx) {
        continue;
      }
      matched_any_via = true;
      GTLRectInt& rect = enc->get_shape();
      const int32_t span = is_horizontal ? (RCXUTIL.maxX(rect) - RCXUTIL.minX(rect))
                                         : (RCXUTIL.maxY(rect) - RCXUTIL.minY(rect));
      if (span > width_dbu + 4) {
        return true;
      }
    }
  }
  return !matched_any_via;
}

WireEndpoints NetResistanceContext::wireEndpoints(const TopoEdge& edge) const
{
  WireEndpoints result;
  const int32_t layer_idx = edge.get_layer_idx();
  const bool is_horizontal = edge.get_line_segment().get_is_horizontal();
  const int32_t start_node = edge.get_start_node_idx();
  const int32_t end_node = edge.get_end_node_idx();

  const uint16_t start_packed = orientCounts(start_node, layer_idx);
  const uint16_t end_packed = orientCounts(end_node, layer_idx);

  if (!_node_has_via.empty()) {
    const uint8_t start_same = is_horizontal ? static_cast<uint8_t>(start_packed & 0xFFu)
                                             : static_cast<uint8_t>((start_packed >> 8u) & 0xFFu);
    const uint8_t end_same = is_horizontal ? static_cast<uint8_t>(end_packed & 0xFFu)
                                           : static_cast<uint8_t>((end_packed >> 8u) & 0xFFu);
    result.start.has_via_landing = _node_has_via.contains(start_node) && start_same <= 1u
                                   && hasLongitudinalViaPad(start_node, layer_idx, is_horizontal, edge.get_width());
    result.end.has_via_landing = _node_has_via.contains(end_node) && end_same <= 1u
                                 && hasLongitudinalViaPad(end_node, layer_idx, is_horizontal, edge.get_width());
  }

  if (_stdcell_pins_by_layer.contains(layer_idx)) {
    result.start.has_perp_wire = is_horizontal ? (((start_packed >> 8u) & 0xFFu) > 0u) : ((start_packed & 0xFFu) > 0u);
    result.end.has_perp_wire = is_horizontal ? (((end_packed >> 8u) & 0xFFu) > 0u) : ((end_packed & 0xFFu) > 0u);
    const auto start_deg = _node_total_degree.find(start_node);
    const auto end_deg = _node_total_degree.find(end_node);
    result.start.is_terminal = (start_deg == _node_total_degree.end() ? 0 : start_deg->second) <= 1;
    result.end.is_terminal = (end_deg == _node_total_degree.end() ? 0 : end_deg->second) <= 1;
  }

  return result;
}

}  // namespace ircx

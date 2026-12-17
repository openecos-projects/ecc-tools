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
#include "SPEFModelBuilder.hpp"

#include <cstdlib>
#include <limits>
#include <map>

#include "SPEFSanitizer.hpp"
#include "Utility.hpp"

namespace ircx {
namespace {

void findNearestNodePair(TopoPool& topo_pool, TopoEdge& self_edge, TopoEdge& other_edge,
                         int32_t& self_node_idx, int32_t& other_node_idx)
{
  const int32_t self_nodes[2] = {self_edge.get_start_node_idx(), self_edge.get_end_node_idx()};
  const int32_t other_nodes[2] = {other_edge.get_start_node_idx(), other_edge.get_end_node_idx()};
  int64_t min_distance = std::numeric_limits<int64_t>::max();
  for (int32_t s = 0; s < 2; ++s) {
    for (int32_t o = 0; o < 2; ++o) {
      const auto& p1 = topo_pool.get_node(self_nodes[s]).get_point();
      const auto& p2 = topo_pool.get_node(other_nodes[o]).get_point();
      const int64_t dx = std::llabs(static_cast<int64_t>(RCXUTIL.x(p1)) - static_cast<int64_t>(RCXUTIL.x(p2)));
      const int64_t dy = std::llabs(static_cast<int64_t>(RCXUTIL.y(p1)) - static_cast<int64_t>(RCXUTIL.y(p2)));
      const int64_t distance = dx + dy;
      if (distance < min_distance) {
        min_distance = distance;
        self_node_idx = self_nodes[s];
        other_node_idx = other_nodes[o];
      }
    }
  }
}

}  // namespace

std::size_t findSPEFPinDelimiter(std::string_view name)
{
  for (std::size_t idx = 0; idx < name.size(); ++idx) {
    if (name[idx] == '\\' && idx + 1 < name.size()) {
      ++idx;
    } else if (name[idx] == ':') {
      return idx;
    }
  }
  return std::string_view::npos;
}

Direction findNetPinDirection(Net& net, const std::string& pin_name)
{
  for (Pin& pin : net.get_pin_list()) {
    if (pin.get_pin_name() == pin_name) {
      return pin.get_direction();
    }
  }
  return Direction::kNone;
}

std::string formatNodeSPEFName(Database& database, const SPEFNameMap& name_map, TopoNode& node)
{
  if (node.get_is_pin_node()) {
    const auto& pin_name = node.get_pin_name();
    const auto delimiter_pos = findSPEFPinDelimiter(pin_name);
    if (delimiter_pos == std::string_view::npos) {
      if (const auto port_idx = name_map.findPortIdx(pin_name)) {
        return RCXUTIL.getString("*", *port_idx);
      }
      return escapeSPEFName(pin_name);
    }

    const std::string instance_name = pin_name.substr(0, delimiter_pos);
    const std::string_view pin_suffix = std::string_view(pin_name).substr(delimiter_pos + 1);
    if (const auto instance_idx = name_map.findInstanceIdx(instance_name)) {
      return RCXUTIL.getString("*", *instance_idx, ":", escapeSPEFName(pin_suffix));
    }
    return RCXUTIL.getString(escapeSPEFName(instance_name), ":", escapeSPEFName(pin_suffix));
  }

  Net& node_net = database.get_layout_data().get_net_list()[node.get_net_idx()];
  if (const auto net_idx = name_map.findNetIdx(node_net.get_net_name())) {
    return RCXUTIL.getString("*", *net_idx, ":", node.get_node_idx() + 1);
  }
  return RCXUTIL.getString(escapeSPEFName(node_net.get_net_name()), ":", node.get_node_idx() + 1);
}

SPEFNameMap buildSPEFNameMap(Database& database)
{
  SPEFNameMap name_map;
  auto& context = database.get_spef_name_data();
  auto& layout = database.get_layout_data();

  for (const auto& name : context.get_net_name_list()) {
    name_map.addNet(name);
  }
  for (int32_t net_idx = 0; net_idx < layout.get_regular_net_num(); ++net_idx) {
    name_map.addNet(layout.get_net_list()[net_idx].get_net_name());
  }

  const auto& port_names = context.get_port_name_list();
  const auto& port_directions = context.get_port_direction_list();
  for (std::size_t index = 0; index < port_names.size(); ++index) {
    const Direction direction = index < port_directions.size() ? port_directions[index] : Direction::kNone;
    name_map.addPort(port_names[index], direction);
  }

  for (const auto& name : context.get_instance_name_list()) {
    name_map.addInstance(name);
  }

  // Backfill any topology-only instances or ports absent from spef_name_data.
  for (int32_t net_idx = 0; net_idx < layout.get_regular_net_num(); ++net_idx) {
    auto& net = layout.get_net_list()[net_idx];
    for (auto& node : database.get_topo_pool().get_net_node_list(net_idx)) {
      if (!node.get_is_pin_node()) {
        continue;
      }
      const auto& pin_name = node.get_pin_name();
      const auto delimiter = findSPEFPinDelimiter(pin_name);
      if (delimiter != std::string_view::npos) {
        name_map.addInstance(pin_name.substr(0, delimiter));
      } else if (!name_map.hasPort(pin_name)) {
        name_map.addPort(pin_name, findNetPinDirection(net, pin_name));
      }
    }
  }
  return name_map;
}

SPEFCornerModel buildSPEFCornerModel(Database& database, int32_t corner_idx, bool report_geometry)
{
  SPEFCornerModel model;
  TopoPool& topo_pool = database.get_topo_pool();
  const int32_t net_num = database.get_layout_data().get_regular_net_num();
  const int32_t edge_pool_size = static_cast<int32_t>(topo_pool.get_edge_pool().size());
  model.net_coupling_refs.assign(net_num, {});

  for (const auto& [coupling_key, coupling_list] : database.get_rc_data().get_merged_coupling_capacitance_map()) {
    if (corner_idx >= static_cast<int32_t>(coupling_list.size())) {
      continue;
    }
    const double cap = coupling_list[corner_idx];
    if (cap <= 0.0) {
      continue;
    }
    const int32_t first_edge_idx = coupling_key.get_first_edge_idx();
    const int32_t second_edge_idx = coupling_key.get_second_edge_idx();
    if (first_edge_idx < 0 || second_edge_idx < 0 || first_edge_idx >= edge_pool_size || second_edge_idx >= edge_pool_size) {
      continue;
    }

    TopoEdge& first_edge = topo_pool.get_edge(first_edge_idx);
    TopoEdge& second_edge = topo_pool.get_edge(second_edge_idx);
    if (first_edge.get_net_idx() < 0 || second_edge.get_net_idx() < 0 || first_edge.get_net_idx() >= net_num
        || second_edge.get_net_idx() >= net_num) {
      continue;
    }

    model.net_coupling_refs[first_edge.get_net_idx()].push_back(SPEFCouplingRef{first_edge_idx, second_edge_idx, cap});
    if (first_edge.get_net_idx() != second_edge.get_net_idx()) {
      model.net_coupling_refs[second_edge.get_net_idx()].push_back(SPEFCouplingRef{second_edge_idx, first_edge_idx, cap});
    }
  }

  if (report_geometry) {
    LayerTable& layer_table = database.get_layer_table();
    std::map<int32_t, std::string> sorted_layers;
    for (const auto& [design_idx, design_name] : layer_table.get_design_idx_to_name_map()) {
      sorted_layers[design_idx] = design_name;
    }
    const auto& process_map = layer_table.get_design_name_to_process_name_map();
    for (const auto& [design_idx, design_name] : sorted_layers) {
      if (design_idx != 0 && !process_map.contains(design_name)) {
        continue;
      }
      SPEFReportLayer layer;
      layer.report_layer_idx = static_cast<int32_t>(model.report_layers.size());
      layer.design_layer_idx = design_idx;
      layer.design_layer_name = design_name;
      if (design_idx != 0) {
        layer.process_layer_name = process_map.at(design_name);
      }
      model.design_to_report_layer[design_idx] = layer.report_layer_idx;
      model.report_layers.push_back(std::move(layer));
    }
  }
  return model;
}

NetCapacitanceSummary collectNetCapacitances(Database& database, const SPEFCornerModel& model,
                                             const SPEFNameMap& name_map, int32_t corner_idx, int32_t net_idx,
                                             std::span<TopoNode> node_list, std::span<TopoEdge> edge_list)
{
  TopoPool& topo_pool = database.get_topo_pool();
  const int32_t node_offset = topo_pool.get_net_node_range(net_idx).get_offset();

  NetCapacitanceSummary summary;
  summary.ground.assign(node_list.size(), 0.0);
  const auto& ground_list = database.get_rc_data().get_corner_net_ground_capacitance_list(CornerNetIdx(corner_idx, net_idx));
  for (int32_t edge_idx = 0; edge_idx < static_cast<int32_t>(edge_list.size()); ++edge_idx) {
    const TopoEdge& edge = edge_list[edge_idx];
    if (edge.get_is_contact() || ground_list[edge_idx] <= 0.0) {
      continue;
    }
    const double half_cap = ground_list[edge_idx] / 2.0;
    summary.ground[edge.get_start_node_idx() - node_offset] += half_cap;
    summary.ground[edge.get_end_node_idx() - node_offset] += half_cap;
  }

  for (const SPEFCouplingRef& ref : model.net_coupling_refs[net_idx]) {
    TopoEdge& self_edge = topo_pool.get_edge(ref.self_edge_idx);
    TopoEdge& other_edge = topo_pool.get_edge(ref.other_edge_idx);
    if (self_edge.get_start_node_idx() == -1 || self_edge.get_end_node_idx() == -1
        || other_edge.get_start_node_idx() == -1 || other_edge.get_end_node_idx() == -1) {
      continue;
    }
    int32_t self_node_idx = -1;
    int32_t other_node_idx = -1;
    findNearestNodePair(topo_pool, self_edge, other_edge, self_node_idx, other_node_idx);
    TopoNode& other_node = topo_pool.get_node(other_node_idx);
    summary.coupling[SPEFNodeCouplingKey{self_node_idx - node_offset, formatNodeSPEFName(database, name_map, other_node)}]
        += ref.coupling_capacitance;
  }

  for (double ground_cap : summary.ground) {
    summary.total += ground_cap;
  }
  for (const auto& [key, coupling_cap] : summary.coupling) {
    summary.total += coupling_cap;
  }
  return summary;
}

}  // namespace ircx

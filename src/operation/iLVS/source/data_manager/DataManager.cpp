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
#include "DataManager.hpp"

#include <tuple>

#include "DisjointSet.hpp"
#include "Logger.hpp"
#include "Monitor.hpp"
#include "Utility.hpp"

namespace ilvs {

namespace {

struct PhysicalGraphBuildNode
{
  const Shape& shape;
  int32_t net_id;
  int32_t routing_shape_idx;
  int32_t owner_id;
  bool unconnected;
  bool passive;
};

struct PhysicalGraphBuildData
{
  std::vector<PhysicalGraphBuildNode> graph_node_list;
  std::vector<std::pair<int32_t, int32_t>> via_node_pair_list;
  std::vector<std::pair<int32_t, int32_t>> same_terminal_node_pair_list;
};

struct RawShortOverlap
{
  int32_t first_net_id = -1;
  int32_t second_net_id = -1;
  int32_t obs_instance_id = -1;
  Shape rect;
};

Shape makeOverlapShape(int32_t layer_idx, int32_t ll_x, int32_t ll_y, int32_t ur_x, int32_t ur_y)
{
  Shape shape;
  shape.set_layer_idx(layer_idx);
  shape.set_ll_x(ll_x);
  shape.set_ll_y(ll_y);
  shape.set_ur_x(ur_x);
  shape.set_ur_y(ur_y);
  return shape;
}

void recordCrossNetOverlap(int32_t layer_idx, const PhysicalGraphBuildNode& first_node, const PhysicalGraphBuildNode& second_node,
                           std::vector<RawShortOverlap>& sink)
{
  int32_t first_net_id = first_node.net_id;
  int32_t second_net_id = second_node.net_id;
  if (first_node.passive || second_node.passive || first_net_id == second_net_id || first_net_id < 0 || second_net_id < 0) {
    return;
  }
  if (first_node.unconnected && second_node.unconnected) {
    return;
  }
  int32_t owner = -1;
  if (first_node.unconnected || second_node.unconnected) {
    owner = first_node.unconnected ? first_node.owner_id : second_node.owner_id;
    first_net_id = first_node.unconnected ? second_net_id : first_net_id;
    second_net_id = -1;
  } else if (first_net_id > second_net_id) {
    std::swap(first_net_id, second_net_id);
  }
  const Shape& a = first_node.shape;
  const Shape& b = second_node.shape;
  int32_t ll_x = std::max(a.get_ll_x(), b.get_ll_x()), ll_y = std::max(a.get_ll_y(), b.get_ll_y());
  int32_t ur_x = std::min(a.get_ur_x(), b.get_ur_x()), ur_y = std::min(a.get_ur_y(), b.get_ur_y());
  if (ll_x <= ur_x && ll_y <= ur_y) {
    sink.push_back({first_net_id, second_net_id, owner, makeOverlapShape(layer_idx, ll_x, ll_y, ur_x, ur_y)});
  }
}

std::vector<ShortMarker> clusterShortMarkers(std::vector<std::vector<RawShortOverlap>>& layer_raw_overlaps)
{
  auto shape_key = [](const Shape& s) { return std::make_tuple(s.get_ll_x(), s.get_ll_y(), s.get_ur_x(), s.get_ur_y()); };
  std::vector<ShortMarker> markers;
  for (auto& overlaps : layer_raw_overlaps) {
    if (overlaps.empty()) {
      continue;
    }
    std::sort(overlaps.begin(), overlaps.end(), [&](const RawShortOverlap& a, const RawShortOverlap& b) {
      return std::make_tuple(a.first_net_id, a.second_net_id, a.obs_instance_id, shape_key(a.rect))
             < std::make_tuple(b.first_net_id, b.second_net_id, b.obs_instance_id, shape_key(b.rect));
    });
    for (size_t group_begin = 0, group_end = 0; group_begin < overlaps.size(); group_begin = group_end) {
      const RawShortOverlap& head = overlaps[group_begin];
      for (group_end = group_begin + 1; group_end < overlaps.size(); ++group_end) {
        const RawShortOverlap& cur = overlaps[group_end];
        if (cur.first_net_id != head.first_net_id || cur.second_net_id != head.second_net_id || cur.obs_instance_id != head.obs_instance_id) {
          break;
        }
      }
      int32_t group_size = static_cast<int32_t>(group_end - group_begin);
      if (group_size == 1) {
        markers.push_back({head.first_net_id, head.second_net_id, head.obs_instance_id, head.rect});
        continue;
      }
      DisjointSet dsu(group_size);
      std::vector<int32_t> active;
      for (int32_t idx = 0; idx < group_size; ++idx) {
        const Shape& cur = overlaps[group_begin + idx].rect;
        active.erase(
            std::remove_if(active.begin(), active.end(), [&](int32_t prev_idx) { return overlaps[group_begin + prev_idx].rect.get_ur_x() < cur.get_ll_x(); }),
            active.end());
        for (int32_t prev_idx : active) {
          const Shape& prev = overlaps[group_begin + prev_idx].rect;
          if (prev.get_ll_y() <= cur.get_ur_y() && cur.get_ll_y() <= prev.get_ur_y()) {
            dsu.unite(prev_idx, idx);
          }
        }
        active.push_back(idx);
      }
      std::vector<int32_t> root_marker_idx(group_size, -1);
      for (int32_t idx = 0; idx < group_size; ++idx) {
        int32_t root = dsu.find(idx);
        const Shape& cur = overlaps[group_begin + idx].rect;
        if (root_marker_idx[root] < 0) {
          root_marker_idx[root] = static_cast<int32_t>(markers.size());
          markers.push_back({head.first_net_id, head.second_net_id, head.obs_instance_id, cur});
        } else {
          Shape& b = markers[root_marker_idx[root]].bounds;
          b.set_ll_x(std::min(b.get_ll_x(), cur.get_ll_x()));
          b.set_ll_y(std::min(b.get_ll_y(), cur.get_ll_y()));
          b.set_ur_x(std::max(b.get_ur_x(), cur.get_ur_x()));
          b.set_ur_y(std::max(b.get_ur_y(), cur.get_ur_y()));
        }
      }
    }
    std::vector<RawShortOverlap>().swap(overlaps);
  }
  std::sort(markers.begin(), markers.end(), [&](const ShortMarker& a, const ShortMarker& b) {
    return std::make_tuple(a.bounds.get_layer_idx(), a.first_net_id, a.second_net_id, a.obs_instance_id, shape_key(a.bounds))
           < std::make_tuple(b.bounds.get_layer_idx(), b.first_net_id, b.second_net_id, b.obs_instance_id, shape_key(b.bounds));
  });
  return markers;
}

void buildPhysicalGraphNode(PhysicalGraph& physical_graph, PhysicalGraphBuildData& physical_graph_build_data, int32_t net_id,
                            const NetRoutingGraph& routing_graph, std::vector<const std::pair<const std::string, std::vector<int32_t>>*>& multi_shape_terminals)
{
  const std::vector<RoutingShape>& routing_shape_list = routing_graph.get_routing_shape_list();
  const int32_t conductor_owner = routing_graph.get_conductor_owner();
  const bool unconnected = routing_graph.get_unconnected_pin_owner() >= 0;
  int32_t node_offset = static_cast<int32_t>(physical_graph_build_data.graph_node_list.size());
  int32_t shape_num = static_cast<int32_t>(routing_shape_list.size());
  physical_graph.getOrCreateNetRoutingShapeComponentIdList(net_id).assign(routing_shape_list.size(), -1);
  for (int32_t routing_shape_idx = 0; routing_shape_idx < shape_num; routing_shape_idx++) {
    const RoutingShape& routing_shape = routing_shape_list[routing_shape_idx];
    physical_graph_build_data.graph_node_list.push_back(
        {routing_shape.get_shape(), net_id, routing_shape_idx, conductor_owner, unconnected, routing_graph.is_passive_overlay()});
  }
  for (const auto& [bottom_shape_idx, top_shape_idx] : routing_graph.get_via_shape_idx_pair_list()) {
    if (bottom_shape_idx >= 0 && bottom_shape_idx < shape_num && top_shape_idx >= 0 && top_shape_idx < shape_num) {
      physical_graph_build_data.via_node_pair_list.emplace_back(node_offset + bottom_shape_idx, node_offset + top_shape_idx);
    }
  }
  multi_shape_terminals.clear();
  for (const auto& terminal : routing_graph.get_terminal_shape_idx_map()) {
    if (!routing_graph.is_internal_conductor()) {
      const int32_t owner = physical_graph.findTerminalOwner(terminal.first);
      if (owner >= 0) {
        for (int32_t idx : terminal.second) {
          if (idx >= 0 && idx < shape_num) {
            physical_graph_build_data.graph_node_list[node_offset + idx].owner_id = owner;
          }
        }
      }
    }
    if (terminal.second.size() >= 2) {
      multi_shape_terminals.push_back(&terminal);
    }
  }
  // Match the previous ordered terminal-map traversal so component IDs stay stable.
  std::sort(multi_shape_terminals.begin(), multi_shape_terminals.end(), [](const auto* first, const auto* second) { return first->first < second->first; });
  auto append_terminal_pairs = [&](const std::vector<int32_t>& shape_idx_list) {
    int32_t first_valid_node_idx = -1;
    for (int32_t shape_idx : shape_idx_list) {
      if (shape_idx < 0 || shape_idx >= shape_num) {
        continue;
      }
      int32_t node_idx = node_offset + shape_idx;
      if (first_valid_node_idx < 0) {
        first_valid_node_idx = node_idx;
      } else {
        physical_graph_build_data.same_terminal_node_pair_list.emplace_back(first_valid_node_idx, node_idx);
      }
    }
  };
  for (const auto* terminal : multi_shape_terminals) {
    routing_graph.visitPorts(terminal->first, terminal->second, append_terminal_pairs);
  }
}

// Shapes of one layer, binned into horizontal strips that can be searched independently.
struct LayerContactShapes
{
  std::vector<int32_t> node_idx_list;
  std::vector<const ObstacleShape*> obstacle_list;
  int32_t strip_num = 1;
  int64_t strip_height = 1;
  int32_t ll_y = 0;
  std::vector<int32_t> strip_begin_list;
  std::vector<int32_t> strip_entry_list;  // index in node_idx_list, or in obstacle_list after the nodes

  int32_t getStripIdx(int32_t y) const
  {
    return static_cast<int32_t>(std::clamp<int64_t>((static_cast<int64_t>(y) - ll_y) / strip_height, 0, strip_num - 1));
  }
};

struct StripContacts
{
  std::vector<std::pair<int32_t, int32_t>> node_pair_list;
  std::vector<std::pair<int32_t, int32_t>> pg_node_pair_list;  // contacts within one PG net
  std::vector<std::pair<int32_t, int32_t>> overlay_landings;  // overlay node, external node
  std::vector<RawShortOverlap> raw_overlap_list;
};

void splitIntoStrips(const std::vector<PhysicalGraphBuildNode>& graph_node_list, LayerContactShapes& layer_shapes)
{
  constexpr int64_t kStripShapeNum = 512;
  const int32_t node_num = static_cast<int32_t>(layer_shapes.node_idx_list.size());
  auto get_shape = [&](int32_t entry) -> const Shape& {
    return entry < node_num ? graph_node_list[layer_shapes.node_idx_list[entry]].shape
                            : layer_shapes.obstacle_list[entry - node_num]->shape;
  };
  int32_t ll_x = INT32_MAX, ll_y = INT32_MAX, ur_x = INT32_MIN, ur_y = INT32_MIN;
  for (int32_t entry = 0; entry < node_num; entry++) {
    const Shape& shape = get_shape(entry);
    ll_x = std::min(ll_x, shape.get_ll_x());
    ll_y = std::min(ll_y, shape.get_ll_y());
    ur_x = std::max(ur_x, shape.get_ur_x());
    ur_y = std::max(ur_y, shape.get_ur_y());
  }
  std::erase_if(layer_shapes.obstacle_list, [&](const ObstacleShape* obstacle) {
    const Shape& shape = obstacle->shape;
    return shape.get_ll_x() > ur_x || shape.get_ur_x() < ll_x || shape.get_ll_y() > ur_y || shape.get_ur_y() < ll_y;
  });
  const int32_t entry_num = node_num + static_cast<int32_t>(layer_shapes.obstacle_list.size());
  int64_t height_sum = 0;
  for (int32_t entry = 0; entry < entry_num; entry++) {
    const Shape& shape = get_shape(entry);
    height_sum += static_cast<int64_t>(shape.get_ur_y()) - shape.get_ll_y();
  }
  // Strips are at least as high as the average shape, which bounds the number of repeated entries.
  const int64_t layer_height = static_cast<int64_t>(ur_y) - ll_y + 1;
  const int64_t average_height = std::max<int64_t>(1, height_sum / entry_num);
  layer_shapes.ll_y = ll_y;
  layer_shapes.strip_num = static_cast<int32_t>(std::max<int64_t>(1, std::min(entry_num / kStripShapeNum, layer_height / average_height)));
  layer_shapes.strip_height = (layer_height + layer_shapes.strip_num - 1) / layer_shapes.strip_num;

  std::vector<int32_t>& strip_begin_list = layer_shapes.strip_begin_list;
  strip_begin_list.assign(layer_shapes.strip_num + 1, 0);
  auto for_each_strip = [&](int32_t entry, auto visit) {
    const Shape& shape = get_shape(entry);
    const int32_t last = layer_shapes.getStripIdx(shape.get_ur_y());
    for (int32_t strip_idx = layer_shapes.getStripIdx(shape.get_ll_y()); strip_idx <= last; strip_idx++) {
      visit(strip_idx);
    }
  };
  for (int32_t entry = 0; entry < entry_num; entry++) {
    for_each_strip(entry, [&](int32_t strip_idx) { strip_begin_list[strip_idx + 1]++; });
  }
  std::partial_sum(strip_begin_list.begin(), strip_begin_list.end(), strip_begin_list.begin());
  layer_shapes.strip_entry_list.resize(strip_begin_list.back());
  std::vector<int32_t> cursor_list(strip_begin_list.begin(), strip_begin_list.end() - 1);
  for (int32_t entry = 0; entry < entry_num; entry++) {
    for_each_strip(entry, [&](int32_t strip_idx) { layer_shapes.strip_entry_list[cursor_list[strip_idx]++] = entry; });
  }
}

void findStripContacts(int32_t layer_idx, const LayerContactShapes& layer_shapes, int32_t strip_idx,
                       const std::vector<PhysicalGraphBuildNode>& graph_node_list, const std::vector<int32_t>& pg_net_node_offset_list,
                       StripContacts& contacts)
{
  struct Entry
  {
    int32_t ll_x;
    int32_t ur_x;
    int32_t ll_y;
    int32_t ur_y;
    int32_t node_idx;  // -1 for an obstacle
    const ObstacleShape* obstacle;
  };
  const int32_t node_num = static_cast<int32_t>(layer_shapes.node_idx_list.size());
  const int32_t begin = layer_shapes.strip_begin_list[strip_idx];
  const int32_t end = layer_shapes.strip_begin_list[strip_idx + 1];
  std::vector<Entry> entry_list;
  entry_list.reserve(end - begin);
  for (int32_t i = begin; i < end; i++) {
    const int32_t entry = layer_shapes.strip_entry_list[i];
    const bool is_node = entry < node_num;
    const int32_t node_idx = is_node ? layer_shapes.node_idx_list[entry] : -1;
    const ObstacleShape* obstacle = is_node ? nullptr : layer_shapes.obstacle_list[entry - node_num];
    const Shape& shape = is_node ? graph_node_list[node_idx].shape : obstacle->shape;
    entry_list.push_back({shape.get_ll_x(), shape.get_ur_x(), shape.get_ll_y(), shape.get_ur_y(), node_idx, obstacle});
  }
  std::sort(entry_list.begin(), entry_list.end(), [](const Entry& a, const Entry& b) { return a.ll_x < b.ll_x; });

  // Keep each overlay landing for marker placement. Other contacts only need a spanning forest.
  const int32_t entry_num = static_cast<int32_t>(entry_list.size());
  DisjointSet strip_graph(entry_num);
  DisjointSet strip_pg_graph(entry_num);
  for (int32_t first_idx = 0; first_idx < entry_num; first_idx++) {
    const Entry& first = entry_list[first_idx];
    for (int32_t second_idx = first_idx + 1; second_idx < entry_num && entry_list[second_idx].ll_x <= first.ur_x; second_idx++) {
      const Entry& second = entry_list[second_idx];
      if (first.ll_y > second.ur_y || second.ll_y > first.ur_y) {
        continue;
      }
      // Shapes can share several strips. The one where their overlap starts owns the pair.
      if (layer_shapes.getStripIdx(std::max(first.ll_y, second.ll_y)) != strip_idx) {
        continue;
      }
      if (first.obstacle || second.obstacle) {
        if (first.obstacle && second.obstacle) {
          continue;
        }
        const ObstacleShape* obstacle = first.obstacle ? first.obstacle : second.obstacle;
        const PhysicalGraphBuildNode& node = graph_node_list[first.obstacle ? second.node_idx : first.node_idx];
        if (node.unconnected || node.passive || (node.owner_id >= 0 && node.owner_id == obstacle->obs_instance_id)) {
          continue;
        }
        const int32_t ll_x = std::max(first.ll_x, second.ll_x), ll_y = std::max(first.ll_y, second.ll_y);
        const int32_t ur_x = std::min(first.ur_x, second.ur_x), ur_y = std::min(first.ur_y, second.ur_y);
        if (ll_x < ur_x && ll_y < ur_y) {
          contacts.raw_overlap_list.push_back(
              {node.net_id, -1, obstacle->obs_instance_id, makeOverlapShape(layer_idx, ll_x, ll_y, ur_x, ur_y)});
        }
        continue;
      }
      // Cross-net contacts must join the component so short detection can see both nets.
      const PhysicalGraphBuildNode& first_node = graph_node_list[first.node_idx];
      const PhysicalGraphBuildNode& second_node = graph_node_list[second.node_idx];
      if ((first_node.unconnected || second_node.unconnected) && first_node.net_id != second_node.net_id && first_node.owner_id == second_node.owner_id) {
        continue;
      }
      recordCrossNetOverlap(layer_idx, first_node, second_node, contacts.raw_overlap_list);
      const bool joined = strip_graph.unite(first_idx, second_idx);
      if (first_node.passive != second_node.passive) {
        contacts.overlay_landings.emplace_back(first_node.passive ? first.node_idx : second.node_idx,
                                               first_node.passive ? second.node_idx : first.node_idx);
      } else if (joined || first_node.passive) {
        contacts.node_pair_list.emplace_back(first.node_idx, second.node_idx);
      }
      const bool same_pg_net = first_node.net_id == second_node.net_id && pg_net_node_offset_list[first_node.net_id] >= 0;
      if (same_pg_net && strip_pg_graph.unite(first_idx, second_idx)) {
        contacts.pg_node_pair_list.emplace_back(first.node_idx, second.node_idx);
      }
    }
  }
}

struct OverlayContact
{
  int32_t overlay_idx;
  int32_t other_idx;
  int32_t layer_work_idx;
};

void joinOverlayContacts(const std::vector<PhysicalGraphBuildNode>& nodes, const std::vector<OverlayContact>& contacts, DisjointSet& graph,
                         std::vector<std::vector<RawShortOverlap>>& overlaps)
{
  // Group by the floating metal stack before joining it to any net. Two openings on one
  // master can be independent, and a supply mesh can touch many unrelated stacks.
  std::map<int32_t, std::map<int32_t, OverlayContact>> landings;
  std::map<int32_t, std::map<int32_t, OverlayContact>> unconnected_landings;
  for (const auto& contact : contacts) {
    const auto& other = nodes[contact.other_idx];
    const int32_t root = graph.find(contact.overlay_idx);
    if (other.unconnected) {
      if (other.owner_id >= 0) {
        unconnected_landings[root].try_emplace(other.owner_id, contact);
      }
    } else {
      landings[root].try_emplace(other.net_id, contact);
    }
  }
  for (const auto& contact : contacts) {
    graph.unite(contact.overlay_idx, contact.other_idx);
  }

  auto emit = [&](const OverlayContact& contact, int32_t first_net, int32_t second_net, int32_t owner) {
    const Shape& a = nodes[contact.overlay_idx].shape;
    const Shape& b = nodes[contact.other_idx].shape;
    const int32_t ll_x = std::max(a.get_ll_x(), b.get_ll_x());
    const int32_t ll_y = std::max(a.get_ll_y(), b.get_ll_y());
    const int32_t ur_x = std::min(a.get_ur_x(), b.get_ur_x());
    const int32_t ur_y = std::min(a.get_ur_y(), b.get_ur_y());
    if (ll_x <= ur_x && ll_y <= ur_y) {
      overlaps[contact.layer_work_idx].push_back({first_net, second_net, owner, makeOverlapShape(a.get_layer_idx(), ll_x, ll_y, ur_x, ur_y)});
    }
  };

  // The reporter counts physical markers. Locate each bridged pair at a real landing.
  for (const auto& [root, nets] : landings) {
    for (auto second = nets.begin(); second != nets.end(); ++second) {
      for (auto first = nets.begin(); first != second; ++first) {
        emit(second->second, first->first, second->first, -1);
      }
    }
    if (auto iter = unconnected_landings.find(root); iter != unconnected_landings.end()) {
      for (const auto& [net_id, net_contact] : nets) {
        (void) net_contact;
        for (const auto& [owner_id, unconnected_contact] : iter->second) {
          emit(unconnected_contact, net_id, -1, owner_id);
        }
      }
    }
  }
}

void buildPhysicalGraphComponent(PhysicalGraph& physical_graph, const PhysicalGraphBuildData& physical_graph_build_data, int32_t thread_number)
{
  Monitor monitor;
  LVSLOG.info(Loc::current(), "Starting...");

  const std::vector<PhysicalGraphBuildNode>& graph_node_list = physical_graph_build_data.graph_node_list;
  const std::vector<std::pair<int32_t, int32_t>>& via_node_pair_list = physical_graph_build_data.via_node_pair_list;

  DisjointSet graph(static_cast<int32_t>(graph_node_list.size()));
  // Retain PG geometry even when its component is not shorted.
  std::vector<uint8_t> keep_net_shape_list(physical_graph.get_net_routing_graph_list().size(), 0);
  for (const std::string& net_name : physical_graph.get_power_net_name_set()) {
    int32_t net_id = physical_graph.getNetId(net_name);
    if (net_id >= 0) {
      keep_net_shape_list[net_id] = 1;
    }
  }
  for (const std::string& net_name : physical_graph.get_ground_net_name_set()) {
    int32_t net_id = physical_graph.getNetId(net_name);
    if (net_id >= 0) {
      keep_net_shape_list[net_id] = 1;
    }
  }
  // Pack PG shapes by net so the extra DSU only allocates storage for PG geometry.
  std::vector<int32_t> pg_net_node_offset_list(keep_net_shape_list.size(), -1);
  std::vector<int32_t> pg_net_id_list;
  size_t pg_terminal_num = 0;
  int32_t pg_node_num = 0;
  for (int32_t net_id = 0; net_id < static_cast<int32_t>(keep_net_shape_list.size()); net_id++) {
    if (keep_net_shape_list[net_id]) {
      pg_net_node_offset_list[net_id] = pg_node_num;
      pg_net_id_list.push_back(net_id);
      const NetRoutingGraph& routing_graph = *physical_graph.getNetRoutingGraph(net_id);
      pg_terminal_num += routing_graph.get_terminal_shape_idx_map().size();
      int32_t shape_num = static_cast<int32_t>(routing_graph.get_routing_shape_list().size());
      physical_graph.getOrCreatePGNetRoutingShapeComponentIdList(net_id).assign(shape_num, -1);
      pg_node_num += shape_num;
    }
  }
  DisjointSet pg_graph(pg_node_num);
  auto unite_pg = [&](int32_t first_node_idx, int32_t second_node_idx) {
    const PhysicalGraphBuildNode& first_node = graph_node_list[first_node_idx];
    const PhysicalGraphBuildNode& second_node = graph_node_list[second_node_idx];
    int32_t net_id = first_node.net_id;
    int32_t offset = pg_net_node_offset_list[net_id];
    if (offset >= 0 && net_id == second_node.net_id) {
      pg_graph.unite(offset + first_node.routing_shape_idx, offset + second_node.routing_shape_idx);
    }
  };
  LVSLOG.info(Loc::current(), "Building same-layer routing connectivity...");
  std::map<int32_t, LayerContactShapes> layer_shapes_map;
  for (int32_t node_idx = 0; node_idx < static_cast<int32_t>(graph_node_list.size()); node_idx++) {
    layer_shapes_map[graph_node_list[node_idx].shape.get_layer_idx()].node_idx_list.push_back(node_idx);
  }
  for (const ObstacleShape& obstacle : physical_graph.get_obstacle_shape_list()) {
    if (auto iter = layer_shapes_map.find(obstacle.shape.get_layer_idx()); iter != layer_shapes_map.end()) {
      iter->second.obstacle_list.push_back(&obstacle);
    }
  }
  std::vector<std::pair<int32_t, LayerContactShapes*>> layer_work_list;
  layer_work_list.reserve(layer_shapes_map.size());
  for (auto& [layer_idx, layer_shapes] : layer_shapes_map) {
    LVSLOG.info(Loc::current(), "Building layer ", layer_idx, " routing connectivity: shape_num=", layer_shapes.node_idx_list.size(), ".");
    layer_work_list.emplace_back(layer_idx, &layer_shapes);
  }
  const int32_t thread_num = std::max(thread_number, 1);
#pragma omp parallel for schedule(dynamic) num_threads(thread_num)
  for (size_t layer_work_idx = 0; layer_work_idx < layer_work_list.size(); layer_work_idx++) {
    splitIntoStrips(graph_node_list, *layer_work_list[layer_work_idx].second);
  }
  std::vector<std::pair<int32_t, int32_t>> strip_work_list;  // layer work index, strip index
  for (size_t layer_work_idx = 0; layer_work_idx < layer_work_list.size(); layer_work_idx++) {
    for (int32_t strip_idx = 0; strip_idx < layer_work_list[layer_work_idx].second->strip_num; strip_idx++) {
      strip_work_list.emplace_back(static_cast<int32_t>(layer_work_idx), strip_idx);
    }
  }
  std::vector<StripContacts> strip_contacts_list(strip_work_list.size());
#pragma omp parallel for schedule(dynamic) num_threads(thread_num)
  for (size_t work_idx = 0; work_idx < strip_work_list.size(); work_idx++) {
    const auto& [layer_work_idx, strip_idx] = strip_work_list[work_idx];
    const auto& [layer_idx, layer_shapes] = layer_work_list[layer_work_idx];
    findStripContacts(layer_idx, *layer_shapes, strip_idx, graph_node_list, pg_net_node_offset_list, strip_contacts_list[work_idx]);
  }
  std::vector<std::vector<RawShortOverlap>> layer_raw_overlap_list(layer_work_list.size());
  std::vector<OverlayContact> overlay_contacts;
  for (size_t work_idx = 0; work_idx < strip_work_list.size(); work_idx++) {
    StripContacts& contacts = strip_contacts_list[work_idx];
    for (const auto& [first_node_idx, second_node_idx] : contacts.node_pair_list) {
      graph.unite(first_node_idx, second_node_idx);
    }
    for (const auto& [overlay_idx, other_idx] : contacts.overlay_landings) {
      overlay_contacts.push_back({overlay_idx, other_idx, strip_work_list[work_idx].first});
    }
    for (const auto& [first_node_idx, second_node_idx] : contacts.pg_node_pair_list) {
      unite_pg(first_node_idx, second_node_idx);
    }
    std::vector<RawShortOverlap>& raw_overlap_list = layer_raw_overlap_list[strip_work_list[work_idx].first];
    raw_overlap_list.insert(raw_overlap_list.end(), contacts.raw_overlap_list.begin(), contacts.raw_overlap_list.end());
  }

  LVSLOG.info(Loc::current(), "Building via connectivity...");
  for (auto& [bottom_node_idx, top_node_idx] : via_node_pair_list) {
    graph.unite(bottom_node_idx, top_node_idx);
    unite_pg(bottom_node_idx, top_node_idx);
  }

  LVSLOG.info(Loc::current(), "Building terminal connectivity...");
  for (const auto& [first_node_idx, second_node_idx] : physical_graph_build_data.same_terminal_node_pair_list) {
    graph.unite(first_node_idx, second_node_idx);
    unite_pg(first_node_idx, second_node_idx);
  }

  joinOverlayContacts(graph_node_list, overlay_contacts, graph, layer_raw_overlap_list);
  physical_graph.get_short_marker_list() = clusterShortMarkers(layer_raw_overlap_list);

  LVSLOG.info(Loc::current(), "Collecting physical graph components...");
  std::vector<int32_t> root_component_id_list(graph_node_list.size(), -1);
  int32_t component_id = 0;
  std::vector<int32_t> component_first_net_id_list;
  // Number components by their first node, which does not depend on the order of the unions.
  for (int32_t node_idx = 0; node_idx < static_cast<int32_t>(graph_node_list.size()); node_idx++) {
    int32_t& root_component_id = root_component_id_list[graph.find(node_idx)];
    if (root_component_id < 0) {
      root_component_id = component_id++;
      component_first_net_id_list.push_back(-1);
    }
    if (!graph_node_list[node_idx].unconnected && !graph_node_list[node_idx].passive && component_first_net_id_list[root_component_id] < 0) {
      component_first_net_id_list[root_component_id] = graph_node_list[node_idx].net_id;
    }
  }
  std::unordered_map<int32_t, std::vector<int32_t>>& component_net_id_map = physical_graph.get_component_net_id_map();
  std::unordered_map<int32_t, std::vector<PhysicalShapeRef>>& component_shape_ref_map = physical_graph.get_component_shape_ref_map();
  std::vector<int32_t>& short_component_id_list = physical_graph.get_short_component_id_list();
  std::vector<uint8_t> component_keep_shape_list(component_id, 0);

  LVSLOG.info(Loc::current(), "Uploading physical graph components...");
  int32_t current_net_id = -1;
  std::vector<int32_t>* current_component_id_list = nullptr;
  for (int32_t node_idx = 0; node_idx < static_cast<int32_t>(graph_node_list.size()); node_idx++) {
    const PhysicalGraphBuildNode& graph_node = graph_node_list[node_idx];
    int32_t node_component_id = root_component_id_list[graph.find(node_idx)];
    int32_t net_id = graph_node.net_id;
    const int32_t first_net_id = component_first_net_id_list[node_component_id];
    if (!graph_node.passive && first_net_id >= 0 && first_net_id != net_id) {
      auto [component_iter, inserted] = component_net_id_map.try_emplace(node_component_id);
      std::vector<int32_t>& component_net_ids = component_iter->second;
      if (inserted) {
        component_net_ids.push_back(first_net_id);
        short_component_id_list.push_back(node_component_id);
        component_keep_shape_list[node_component_id] = 1;
      }
      if (!graph_node.unconnected && component_net_ids.back() != net_id) {
        component_net_ids.push_back(net_id);
      }
    }

    if (keep_net_shape_list[net_id]) {
      component_keep_shape_list[node_component_id] = 1;
    }

    if (net_id != current_net_id) {
      current_net_id = net_id;
      current_component_id_list = physical_graph.getNetRoutingShapeComponentIdList(net_id);
    }
    if (current_component_id_list == nullptr) {
      continue;
    }
    int32_t routing_shape_idx = graph_node.routing_shape_idx;
    if (routing_shape_idx >= 0 && routing_shape_idx < static_cast<int32_t>(current_component_id_list->size())) {
      (*current_component_id_list)[routing_shape_idx] = node_component_id;
    }
  }
  std::sort(short_component_id_list.begin(), short_component_id_list.end());
  for (int32_t node_idx = 0; node_idx < static_cast<int32_t>(graph_node_list.size()); node_idx++) {
    const PhysicalGraphBuildNode& graph_node = graph_node_list[node_idx];
    int32_t node_component_id = root_component_id_list[graph.find(node_idx)];
    if (component_keep_shape_list[node_component_id]) {
      component_shape_ref_map[node_component_id].push_back({graph_node.net_id, graph_node.routing_shape_idx});
    }
  }
  physical_graph.deferTerminalComponentMapBuild();
  physical_graph.reservePGTerminalComponentMap(pg_terminal_num);
  std::vector<int32_t> pg_root_component_id_list(pg_node_num, -1);
  for (int32_t net_id : pg_net_id_list) {
    int32_t offset = pg_net_node_offset_list[net_id];
    std::vector<int32_t>& component_ids = physical_graph.getOrCreatePGNetRoutingShapeComponentIdList(net_id);
    for (int32_t shape_idx = 0; shape_idx < static_cast<int32_t>(component_ids.size()); shape_idx++) {
      int32_t& root_component_id = pg_root_component_id_list[pg_graph.find(offset + shape_idx)];
      if (root_component_id < 0) {
        root_component_id = offset + shape_idx;
      }
      component_ids[shape_idx] = root_component_id;
    }
    for (const auto& [terminal_name, shape_idx_list] : physical_graph.getNetRoutingGraph(net_id)->get_terminal_shape_idx_map()) {
      int32_t shape_idx = NetRoutingGraph::getFirstValidShapeIdx(shape_idx_list, component_ids.size());
      if (shape_idx >= 0) {
        physical_graph.setPGTerminalComponentId(terminal_name, component_ids[shape_idx]);
      }
    }
  }

  LVSLOG.info(Loc::current(), "Completed", monitor.getStatsInfo());
}

}  // namespace

// public

// Reconcile before extracting net-local PG components, and also for callers
// that install the two design views directly before the entity comparison.
void Database::reconcileSupplies()
{
  auto& graph = _def_data.get_physical_graph();
  auto promote = [](DesignData& view, const std::string& name, ConnectType type, PhysicalGraph* physical) {
    auto net = view.get_net_map().find(name);
    if (net == view.get_net_map().end() || net->second.has_explicit_non_pg_use()) {
      return;
    }
    const auto& terminals = net->second.get_terminal_name_list();
    auto& types = view.get_terminal_connect_type_map();
    auto& bindings = view.get_pg_terminal_net_map();
    for (const auto& terminal : terminals) {
      if (auto binding = bindings.find(terminal); binding != bindings.end() && binding->second != name) {
        return;
      }
      auto it = types.find(terminal);
      if (it != types.end() && it->second != ConnectType::kNone) {
        if (it->second != type) {
          return;
        }
      } else if (!Utility::isIOName(terminal) && !view.get_passive_pad_terminal_name_set().contains(terminal)) {
        return;
      }
    }
    if (terminals.empty()) {
      return;
    }
    const bool power = type == ConnectType::kPower;
    if (physical) {
      (power ? physical->get_power_net_name_set() : physical->get_ground_net_name_set()).insert(name);
    }
    for (const auto& terminal : terminals) {
      types[terminal] = type;
      bindings[terminal] = name;
      if (physical && !Utility::isIOName(terminal)) {
        (power ? physical->get_power_instance_pin_net_map() : physical->get_ground_instance_pin_net_map())[terminal] = name;
        if (view.get_passive_pad_terminal_name_set().contains(terminal)) {
          physical->get_io_supply_terminal_set().insert(terminal);
        }
      }
    }
    view.get_pg_net_type_map()[name] = type;
    view.get_net_map().erase(net);
  };
  for (const auto& name : graph.get_power_net_name_set()) {
    promote(_netlist_data, name, ConnectType::kPower, nullptr);
  }
  for (const auto& name : graph.get_ground_net_name_set()) {
    promote(_netlist_data, name, ConnectType::kGround, nullptr);
  }
  for (const auto& [name, type] : _netlist_data.get_pg_net_type_map()) {
    promote(_def_data, name, type, &graph);
  }
}

void DataManager::initInst()
{
  if (_dm_instance == nullptr) {
    _dm_instance = new DataManager();
  }
}

DataManager& DataManager::getInst()
{
  if (_dm_instance == nullptr) {
    LVSLOG.error(Loc::current(), "The instance not initialized!");
  }
  return *_dm_instance;
}

void DataManager::destroyInst()
{
  if (_dm_instance != nullptr) {
    delete _dm_instance;
    _dm_instance = nullptr;
  }
}

// function

void DataManager::build(Config config, Database database)
{
  Monitor monitor;
  LVSLOG.info(Loc::current(), "Starting...");

  _config = std::move(config);
  _database = std::move(database);
  buildConfig();
  buildDatabase();
  printConfig();
  printDatabase();

  LVSLOG.info(Loc::current(), "Completed", monitor.getStatsInfo());
}

void DataManager::destroyLVS()
{
  Monitor monitor;
  LVSLOG.info(Loc::current(), "Starting...");

  _database.reset();

  LVSLOG.info(Loc::current(), "Completed", monitor.getStatsInfo());
}

// private

DataManager* DataManager::_dm_instance = nullptr;

void DataManager::buildConfig()
{
  /////////////////////////////////////////////
  // **********       LVS        ********** //
  _config.temp_directory_path = std::filesystem::absolute(_config.temp_directory_path);
  _config.temp_directory_path += "/";
  _config.log_file_path = _config.temp_directory_path + "lvs.log";
  // **********   DataManager    ********** //
  _config.dm_temp_directory_path = _config.temp_directory_path + "data_manager/";
  // **********  EntityChecker   ********** //
  _config.ec_temp_directory_path = _config.temp_directory_path + "entity_checker/";
  // **********  RoutingChecker  ********** //
  _config.rc_temp_directory_path = _config.temp_directory_path + "routing_checker/";
  // **********    PDNChecker    ********** //
  _config.pc_temp_directory_path = _config.temp_directory_path + "pdn_checker/";
  // **********   LVSReporter    ********** //
  _config.lr_temp_directory_path = _config.temp_directory_path + "lvs_reporter/";
  /////////////////////////////////////////////
  // **********       LVS        ********** //
  for (const auto& directory : {_config.temp_directory_path, _config.dm_temp_directory_path, _config.ec_temp_directory_path, _config.rc_temp_directory_path,
                                _config.pc_temp_directory_path, _config.lr_temp_directory_path}) {
    std::filesystem::create_directories(directory);
  }
  // Remove JSON first because its presence signals that the reports are complete.
  for (const auto& file : {_config.lr_temp_directory_path + "ilvs.json", _config.lr_temp_directory_path + "ilvs.rpt",
                           _config.lr_temp_directory_path + "ilvs.gdisplay", _config.log_file_path}) {
    LVSUTIL.removeOutputFile(file);
    LVSUTIL.removeOutputFile(file + ".tmp");
  }
  // GeometryDisplayWriter names its temporary files ilvs.gdisplay.tmp.<pid>.<sequence>.
  constexpr std::string_view display_temp_prefix = "ilvs.gdisplay.tmp.";
  for (const auto& entry : std::filesystem::directory_iterator(_config.lr_temp_directory_path)) {
    const auto filename = entry.path().filename().string();
    std::string_view suffix(filename);
    if (!suffix.starts_with(display_temp_prefix) || std::filesystem::is_directory(entry.symlink_status())) {
      continue;
    }
    suffix.remove_prefix(display_temp_prefix.size());
    const auto dot = suffix.find('.');
    if (dot != std::string_view::npos && dot > 0 && dot + 1 < suffix.size() && suffix.find_first_not_of("0123456789") == dot
        && suffix.find_first_not_of("0123456789", dot + 1) == std::string_view::npos) {
      LVSUTIL.removeOutputFile(entry.path());
    }
  }
  /////////////////////////////////////////////
  LVSLOG.openLogFileStream(_config.log_file_path);
}

void DataManager::buildDatabase()
{
  Monitor monitor;
  LVSLOG.info(Loc::current(), "Starting...");

  buildNetlistData();
  buildDefData();

  LVSLOG.info(Loc::current(), "Completed", monitor.getStatsInfo());
}

void DataManager::buildNetlistData()
{
  Monitor monitor;
  LVSLOG.info(Loc::current(), "Starting...");

  _database.get_netlist_data().normalize();

  LVSLOG.info(Loc::current(), "Completed", monitor.getStatsInfo());
}

void DataManager::buildDefData()
{
  Monitor monitor;
  LVSLOG.info(Loc::current(), "Starting...");

  _database.get_def_data().normalize();
  buildPhysicalGraph();

  LVSLOG.info(Loc::current(), "Completed", monitor.getStatsInfo());
}

void DataManager::buildPhysicalGraph()
{
  Monitor monitor;
  LVSLOG.info(Loc::current(), "Starting...");

  PhysicalGraph& physical_graph = _database.get_def_data().get_physical_graph();
  _database.reconcileSupplies();
  physical_graph.resetDerivedData();

  PhysicalGraphBuildData physical_graph_build_data;
  const std::vector<NetRoutingGraph>& routing_graph_list = physical_graph.get_net_routing_graph_list();
  size_t routing_shape_num = 0;
  size_t via_pair_num = 0;
  for (const NetRoutingGraph& routing_graph : routing_graph_list) {
    routing_shape_num += routing_graph.get_routing_shape_list().size();
    via_pair_num += routing_graph.get_via_shape_idx_pair_list().size();
  }
  physical_graph_build_data.graph_node_list.reserve(routing_shape_num);
  physical_graph_build_data.via_node_pair_list.reserve(via_pair_num);
  physical_graph.reserveNetRoutingShapeComponentIdLists(routing_graph_list.size());
  std::vector<const std::pair<const std::string, std::vector<int32_t>>*> multi_shape_terminals;
  for (int32_t net_id = 0; net_id < static_cast<int32_t>(routing_graph_list.size()); net_id++) {
    const NetRoutingGraph& routing_graph = routing_graph_list[net_id];
    // Signal pins must participate even on nets without wires: foreign routing can short to them.
    buildPhysicalGraphNode(physical_graph, physical_graph_build_data, net_id, routing_graph, multi_shape_terminals);
  }
  buildPhysicalGraphComponent(physical_graph, physical_graph_build_data, _config.thread_number);

  LVSLOG.info(Loc::current(), "Completed", monitor.getStatsInfo());
}

void DataManager::printConfig()
{
  LVSLOG.info(Loc::current(), LVSUTIL.getSpaceByTabNum(0), "LVS_CONFIG_INPUT");
  LVSLOG.info(Loc::current(), LVSUTIL.getSpaceByTabNum(1), "temp_directory_path");
  LVSLOG.info(Loc::current(), LVSUTIL.getSpaceByTabNum(2), _config.temp_directory_path);
  LVSLOG.info(Loc::current(), LVSUTIL.getSpaceByTabNum(1), "thread_number");
  LVSLOG.info(Loc::current(), LVSUTIL.getSpaceByTabNum(2), _config.thread_number);
  LVSLOG.info(Loc::current(), LVSUTIL.getSpaceByTabNum(0), "LVS_CONFIG_BUILD");
  LVSLOG.info(Loc::current(), LVSUTIL.getSpaceByTabNum(1), "log_file_path");
  LVSLOG.info(Loc::current(), LVSUTIL.getSpaceByTabNum(2), _config.log_file_path);
  LVSLOG.info(Loc::current(), LVSUTIL.getSpaceByTabNum(1), "DataManager");
  LVSLOG.info(Loc::current(), LVSUTIL.getSpaceByTabNum(2), "dm_temp_directory_path");
  LVSLOG.info(Loc::current(), LVSUTIL.getSpaceByTabNum(3), _config.dm_temp_directory_path);
  LVSLOG.info(Loc::current(), LVSUTIL.getSpaceByTabNum(1), "EntityChecker");
  LVSLOG.info(Loc::current(), LVSUTIL.getSpaceByTabNum(2), "ec_temp_directory_path");
  LVSLOG.info(Loc::current(), LVSUTIL.getSpaceByTabNum(3), _config.ec_temp_directory_path);
  LVSLOG.info(Loc::current(), LVSUTIL.getSpaceByTabNum(1), "RoutingChecker");
  LVSLOG.info(Loc::current(), LVSUTIL.getSpaceByTabNum(2), "rc_temp_directory_path");
  LVSLOG.info(Loc::current(), LVSUTIL.getSpaceByTabNum(3), _config.rc_temp_directory_path);
  LVSLOG.info(Loc::current(), LVSUTIL.getSpaceByTabNum(1), "PDNChecker");
  LVSLOG.info(Loc::current(), LVSUTIL.getSpaceByTabNum(2), "pc_temp_directory_path");
  LVSLOG.info(Loc::current(), LVSUTIL.getSpaceByTabNum(3), _config.pc_temp_directory_path);
  LVSLOG.info(Loc::current(), LVSUTIL.getSpaceByTabNum(1), "LVSReporter");
  LVSLOG.info(Loc::current(), LVSUTIL.getSpaceByTabNum(2), "lr_temp_directory_path");
  LVSLOG.info(Loc::current(), LVSUTIL.getSpaceByTabNum(3), _config.lr_temp_directory_path);
}

void DataManager::printDatabase()
{
  LVSLOG.info(Loc::current(), "LVS_DATABASE");
  LVSLOG.info(Loc::current(), LVSUTIL.getSpaceByTabNum(1), "netlist_design_name");
  LVSLOG.info(Loc::current(), LVSUTIL.getSpaceByTabNum(2), _database.get_netlist_data().get_design_name());
  LVSLOG.info(Loc::current(), LVSUTIL.getSpaceByTabNum(1), "def_design_name");
  LVSLOG.info(Loc::current(), LVSUTIL.getSpaceByTabNum(2), _database.get_def_data().get_design_name());
}

}  // namespace ilvs

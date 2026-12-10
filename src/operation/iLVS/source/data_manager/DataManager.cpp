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
  int32_t first_net_id = first_node.get_net_id();
  int32_t second_net_id = second_node.get_net_id();
  if (first_net_id == second_net_id || first_net_id < 0 || second_net_id < 0) {
    return;
  }
  if (first_net_id > second_net_id) {
    std::swap(first_net_id, second_net_id);
  }
  const Shape& a = first_node.get_shape();
  const Shape& b = second_node.get_shape();
  int32_t ll_x = std::max(a.get_ll_x(), b.get_ll_x()), ll_y = std::max(a.get_ll_y(), b.get_ll_y());
  int32_t ur_x = std::min(a.get_ur_x(), b.get_ur_x()), ur_y = std::min(a.get_ur_y(), b.get_ur_y());
  if (ll_x <= ur_x && ll_y <= ur_y) {
    sink.push_back({first_net_id, second_net_id, -1, makeOverlapShape(layer_idx, ll_x, ll_y, ur_x, ur_y)});
  }
}

std::vector<ShortMarker> clusterShortMarkers(std::vector<std::vector<RawShortOverlap>>& layer_raw_overlaps)
{
  std::vector<RawShortOverlap> all_overlaps;
  for (auto& overlaps : layer_raw_overlaps) {
    all_overlaps.insert(all_overlaps.end(), overlaps.begin(), overlaps.end());
    overlaps.clear();
  }
  if (all_overlaps.empty()) {
    return {};
  }
  auto shape_key = [](const Shape& s) { return std::make_tuple(s.get_ll_x(), s.get_ll_y(), s.get_ur_x(), s.get_ur_y()); };
  std::sort(all_overlaps.begin(), all_overlaps.end(), [&](const RawShortOverlap& a, const RawShortOverlap& b) {
    return std::make_tuple(a.rect.get_layer_idx(), a.first_net_id, a.second_net_id, a.obs_instance_id, shape_key(a.rect))
           < std::make_tuple(b.rect.get_layer_idx(), b.first_net_id, b.second_net_id, b.obs_instance_id, shape_key(b.rect));
  });

  std::vector<ShortMarker> markers;
  for (size_t group_begin = 0, group_end = 0; group_begin < all_overlaps.size(); group_begin = group_end) {
    const RawShortOverlap& head = all_overlaps[group_begin];
    for (group_end = group_begin + 1; group_end < all_overlaps.size(); ++group_end) {
      const RawShortOverlap& cur = all_overlaps[group_end];
      if (cur.rect.get_layer_idx() != head.rect.get_layer_idx() || cur.first_net_id != head.first_net_id
          || cur.second_net_id != head.second_net_id || cur.obs_instance_id != head.obs_instance_id) {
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
      const Shape& cur = all_overlaps[group_begin + idx].rect;
      active.erase(std::remove_if(active.begin(), active.end(),
                                  [&](int32_t prev_idx) { return all_overlaps[group_begin + prev_idx].rect.get_ur_x() < cur.get_ll_x(); }),
                   active.end());
      for (int32_t prev_idx : active) {
        const Shape& prev = all_overlaps[group_begin + prev_idx].rect;
        if (prev.get_ll_y() <= cur.get_ur_y() && cur.get_ll_y() <= prev.get_ur_y()) {
          dsu.unite(prev_idx, idx);
        }
      }
      active.push_back(idx);
    }
    std::vector<int32_t> root_marker_idx(group_size, -1);
    for (int32_t idx = 0; idx < group_size; ++idx) {
      int32_t root = dsu.find(idx);
      const Shape& cur = all_overlaps[group_begin + idx].rect;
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
  std::sort(markers.begin(), markers.end(), [&](const ShortMarker& a, const ShortMarker& b) {
    return std::make_tuple(a.bounds.get_layer_idx(), a.first_net_id, a.second_net_id, a.obs_instance_id, shape_key(a.bounds))
           < std::make_tuple(b.bounds.get_layer_idx(), b.first_net_id, b.second_net_id, b.obs_instance_id, shape_key(b.bounds));
  });
  return markers;
}

}  // namespace

// public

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

struct PhysicalGraphBuildNode
{
  int32_t net_id;
  const Shape& shape;
  bool is_terminal;
  int32_t routing_shape_idx;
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
  if (first_net_id == second_net_id || first_net_id < 0 || second_net_id < 0) {
    return;
  }
  if (first_net_id > second_net_id) {
    std::swap(first_net_id, second_net_id);
  }
  const Shape& a = first_node.shape;
  const Shape& b = second_node.shape;
  int32_t ll_x = std::max(a.get_ll_x(), b.get_ll_x()), ll_y = std::max(a.get_ll_y(), b.get_ll_y());
  int32_t ur_x = std::min(a.get_ur_x(), b.get_ur_x()), ur_y = std::min(a.get_ur_y(), b.get_ur_y());
  if (ll_x <= ur_x && ll_y <= ur_y) {
    sink.push_back({first_net_id, second_net_id, -1, makeOverlapShape(layer_idx, ll_x, ll_y, ur_x, ur_y)});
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

BGRectInt convertToBGRectInt(const Shape& shape)
{
  return BGRectInt(BGPointInt(shape.get_ll_x(), shape.get_ll_y()), BGPointInt(shape.get_ur_x(), shape.get_ur_y()));
}

void buildPhysicalGraphNode(PhysicalGraph& physical_graph, PhysicalGraphBuildData& physical_graph_build_data, int32_t net_id,
                            const NetRoutingGraph& routing_graph, std::vector<const std::pair<const std::string, std::vector<int32_t>>*>& multi_shape_terminals)
{
  const std::vector<RoutingShape>& routing_shape_list = routing_graph.get_routing_shape_list();
  int32_t terminal_routing_shape_num = routing_graph.get_terminal_routing_shape_num();
  int32_t node_offset = static_cast<int32_t>(physical_graph_build_data.graph_node_list.size());
  int32_t shape_num = static_cast<int32_t>(routing_shape_list.size());
  physical_graph.getOrCreateNetRoutingShapeComponentIdList(net_id).assign(routing_shape_list.size(), -1);
  for (int32_t routing_shape_idx = 0; routing_shape_idx < shape_num; routing_shape_idx++) {
    bool is_terminal = routing_shape_idx < terminal_routing_shape_num;
    const RoutingShape& routing_shape = routing_shape_list[routing_shape_idx];
    physical_graph_build_data.graph_node_list.push_back({net_id, routing_shape.get_shape(), is_terminal, routing_shape_idx});
  }
  for (const auto& [bottom_shape_idx, top_shape_idx] : routing_graph.get_via_shape_idx_pair_list()) {
    if (bottom_shape_idx >= 0 && bottom_shape_idx < shape_num && top_shape_idx >= 0 && top_shape_idx < shape_num) {
      physical_graph_build_data.via_node_pair_list.emplace_back(node_offset + bottom_shape_idx, node_offset + top_shape_idx);
    }
  }
  multi_shape_terminals.clear();
  for (const auto& terminal : routing_graph.get_terminal_shape_idx_map()) {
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
    append_terminal_pairs(terminal->second);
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
  std::map<int32_t, std::vector<int32_t>> layer_node_idx_map;
  for (int32_t node_idx = 0; node_idx < static_cast<int32_t>(graph_node_list.size()); node_idx++) {
    layer_node_idx_map[graph_node_list[node_idx].shape.get_layer_idx()].push_back(node_idx);
  }

  LVSLOG.info(Loc::current(), "Building same-layer routing connectivity...");
  std::vector<std::pair<int32_t, std::vector<int32_t>*>> layer_work_list;
  layer_work_list.reserve(layer_node_idx_map.size());
  for (auto& [layer_idx, node_idx_list] : layer_node_idx_map) {
    LVSLOG.info(Loc::current(), "Building layer ", layer_idx, " routing connectivity: shape_num=", node_idx_list.size(), ".");
    layer_work_list.emplace_back(layer_idx, &node_idx_list);
  }
  constexpr int32_t kMaxLayerThreadNum = 3;
  int32_t layer_thread_num
      = std::max<int32_t>(1, std::min<int32_t>({kMaxLayerThreadNum, std::max(thread_number, 1), static_cast<int32_t>(layer_work_list.size())}));
  std::vector<std::vector<std::pair<int32_t, int32_t>>> layer_terminal_abutment_list(layer_work_list.size());
  std::vector<std::vector<RawShortOverlap>> layer_raw_overlap_list(layer_work_list.size());
  std::unordered_map<int32_t, std::vector<const ObstacleShape*>> layer_obstacle_map;
  for (const ObstacleShape& obstacle : physical_graph.get_obstacle_shape_list()) {
    layer_obstacle_map[obstacle.shape.get_layer_idx()].push_back(&obstacle);
  }

  // Same-layer sets are disjoint until via connectivity is added, so their DSU writes do not overlap.
#pragma omp parallel for schedule(dynamic) num_threads(layer_thread_num)
  for (int32_t layer_work_idx = 0; layer_work_idx < static_cast<int32_t>(layer_work_list.size()); layer_work_idx++) {
    int32_t layer_idx = layer_work_list[layer_work_idx].first;
    std::vector<int32_t>& node_idx_list = *layer_work_list[layer_work_idx].second;
    std::vector<std::pair<BGRectInt, int32_t>> bg_rect_node_pair_list;
    bg_rect_node_pair_list.reserve(node_idx_list.size());
    for (int32_t node_idx : node_idx_list) {
      const PhysicalGraphBuildNode& graph_node = graph_node_list[node_idx];
      // Index every pin RECT so direct pin contacts participate in physical connectivity.
      bg_rect_node_pair_list.emplace_back(convertToBGRectInt(graph_node.shape), node_idx);
    }
    bgi::rtree<std::pair<BGRectInt, int32_t>, bgi::quadratic<16>> bg_rtree(bg_rect_node_pair_list);
    // Keep terminal contacts deferred until all same-layer scans have finished.
    std::vector<std::pair<int32_t, int32_t>>& terminal_abutment_list = layer_terminal_abutment_list[layer_work_idx];
    std::vector<RawShortOverlap>& raw_overlap_list = layer_raw_overlap_list[layer_work_idx];

#pragma omp critical(ilvs_physical_graph_log)
    LVSLOG.info(Loc::current(), "Querying layer ", layer_idx, " routing connectivity.");
    for (int32_t node_idx : node_idx_list) {
      const Shape& node_shape = graph_node_list[node_idx].shape;
      for (bgi::rtree<std::pair<BGRectInt, int32_t>, bgi::quadratic<16>>::const_query_iterator query_iter
           = bg_rtree.qbegin(bgi::intersects(convertToBGRectInt(node_shape)));
           query_iter != bg_rtree.qend(); ++query_iter) {
        const std::pair<BGRectInt, int32_t>& candidate_rect_node_pair = *query_iter;
        int32_t active_node_idx = candidate_rect_node_pair.second;
        if (active_node_idx >= node_idx) {
          continue;
        }
        // Cross-net contacts must join the component so short detection can see both nets.
        bool terminal_abutment = graph_node_list[node_idx].is_terminal && graph_node_list[active_node_idx].is_terminal;
        const Shape& active_shape = graph_node_list[active_node_idx].shape;
        if (active_shape.get_ll_x() <= node_shape.get_ur_x() && node_shape.get_ll_x() <= active_shape.get_ur_x()
            && active_shape.get_ll_y() <= node_shape.get_ur_y() && node_shape.get_ll_y() <= active_shape.get_ur_y()) {
          recordCrossNetOverlap(layer_idx, graph_node_list[active_node_idx], graph_node_list[node_idx], raw_overlap_list);
          if (terminal_abutment) {
            terminal_abutment_list.emplace_back(active_node_idx, node_idx);
          } else {
            graph.unite(active_node_idx, node_idx);
            unite_pg(active_node_idx, node_idx);
          }
        }
      }
    }
    if (auto obs_iter = layer_obstacle_map.find(layer_idx); obs_iter != layer_obstacle_map.end()) {
      for (const ObstacleShape* obstacle : obs_iter->second) {
        const Shape& obs_shape = obstacle->shape;
        for (auto query_iter = bg_rtree.qbegin(bgi::intersects(convertToBGRectInt(obs_shape))); query_iter != bg_rtree.qend();
             ++query_iter) {
          const PhysicalGraphBuildNode& node = graph_node_list[query_iter->second];
          if (node.get_is_terminal() || node.get_net_id() < 0) {
            continue;
          }
          const Shape& s = node.get_shape();
          int32_t ll_x = std::max(obs_shape.get_ll_x(), s.get_ll_x()), ll_y = std::max(obs_shape.get_ll_y(), s.get_ll_y());
          int32_t ur_x = std::min(obs_shape.get_ur_x(), s.get_ur_x()), ur_y = std::min(obs_shape.get_ur_y(), s.get_ur_y());
          if (ll_x < ur_x && ll_y < ur_y) {
            raw_overlap_list.push_back({node.get_net_id(), -1, obstacle->obs_instance_id, makeOverlapShape(layer_idx, ll_x, ll_y, ur_x, ur_y)});
          }
        }
      }
    }
#pragma omp critical(ilvs_physical_graph_log)
    LVSLOG.info(Loc::current(), "Completed layer ", layer_idx, " routing connectivity.");
  }
  physical_graph.get_short_marker_list() = clusterShortMarkers(layer_raw_overlap_list);

  LVSLOG.info(Loc::current(), "Building terminal abutment...");
  for (std::vector<std::pair<int32_t, int32_t>>& terminal_abutment_list : layer_terminal_abutment_list) {
    for (auto& [first_node_idx, second_node_idx] : terminal_abutment_list) {
      graph.unite(first_node_idx, second_node_idx);
      unite_pg(first_node_idx, second_node_idx);
    }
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

  LVSLOG.info(Loc::current(), "Collecting physical graph components...");
  std::vector<int32_t> root_component_id_list(graph_node_list.size(), -1);
  int32_t component_id = 0;
  for (int32_t node_idx = 0; node_idx < static_cast<int32_t>(graph_node_list.size()); node_idx++) {
    if (graph.find(node_idx) == node_idx) {
      root_component_id_list[node_idx] = component_id++;
    }
  }
  std::unordered_map<int32_t, std::vector<int32_t>>& component_net_id_map = physical_graph.get_component_net_id_map();
  std::unordered_map<int32_t, std::vector<PhysicalShapeRef>>& component_shape_ref_map = physical_graph.get_component_shape_ref_map();
  std::vector<int32_t>& short_component_id_list = physical_graph.get_short_component_id_list();
  std::vector<int32_t> component_first_net_id_list(component_id, -1);
  std::vector<uint8_t> component_keep_shape_list(component_id, 0);

  LVSLOG.info(Loc::current(), "Uploading physical graph components...");
  int32_t current_net_id = -1;
  std::vector<int32_t>* current_component_id_list = nullptr;
  for (int32_t node_idx = 0; node_idx < static_cast<int32_t>(graph_node_list.size()); node_idx++) {
    const PhysicalGraphBuildNode& graph_node = graph_node_list[node_idx];
    int32_t node_component_id = root_component_id_list[graph.find(node_idx)];
    int32_t net_id = graph_node.net_id;
    int32_t& first_net_id = component_first_net_id_list[node_component_id];
    if (first_net_id == -1) {
      first_net_id = net_id;
    } else if (first_net_id != net_id) {
      auto [component_iter, inserted] = component_net_id_map.try_emplace(node_component_id);
      std::vector<int32_t>& component_net_ids = component_iter->second;
      if (inserted) {
        component_net_ids.push_back(first_net_id);
        short_component_id_list.push_back(node_component_id);
        component_keep_shape_list[node_component_id] = 1;
      }
      if (component_net_ids.back() != net_id) {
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
  for (int32_t net_id : pg_net_id_list) {
    int32_t offset = pg_net_node_offset_list[net_id];
    std::vector<int32_t>& component_ids = physical_graph.getOrCreatePGNetRoutingShapeComponentIdList(net_id);
    for (int32_t shape_idx = 0; shape_idx < static_cast<int32_t>(component_ids.size()); shape_idx++) {
      component_ids[shape_idx] = pg_graph.find(offset + shape_idx);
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

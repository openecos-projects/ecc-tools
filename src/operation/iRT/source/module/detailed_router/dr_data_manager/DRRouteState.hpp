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

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <set>
#include <vector>

#include "DRBoxGraph.hpp"
#include "DRTask.hpp"
#include "Segment.hpp"
#include "ViaMasterIdx.hpp"

namespace irt {

struct DREndTarget
{
  int32_t x = 0;
  int32_t y = 0;
  int32_t z = 0;
  uint32_t id = kInvalidDRNodeId;
  double delta = 0;
};

// Reverse-search labels scoped to the current reverse epoch.
struct DRReverseSearch
{
  struct Label
  {
    double dist;
    uint32_t epoch;
    uint32_t settled;
  };
  struct Item
  {
    double dist;
    uint32_t id;
    bool operator<(const Item& other) const { return dist > other.dist; }
  };
  std::vector<Label> labels;
  std::vector<Item> heap;
  uint32_t epoch = 0;

  void begin(uint32_t nodes, size_t targets, uint32_t budget)
  {
    if (labels.size() < nodes)
      labels.resize(nodes);
    if (++epoch == 0) {
      std::ranges::fill(labels, Label{});
      epoch = 1;
    }
    heap.clear();
    heap.reserve(targets + 5ULL * std::min(nodes, budget));
  }

  void relax(uint32_t id, double dist)
  {
    auto& label = labels[id];
    if (label.epoch == epoch && label.dist <= dist)
      return;
    label = {dist, epoch, 0};
    heap.push_back({dist, id});
    std::push_heap(heap.begin(), heap.end());
  }

  void pop()
  {
    std::pop_heap(heap.begin(), heap.end());
    heap.pop_back();
  }
};

struct DRAPViaConstraint
{
  uint32_t node_id = kInvalidDRNodeId;
  ViaMasterIdx via_master_idx;
};

class DRRouteState
{
 public:
  DRTask* get_curr_route_task() { return _curr_route_task; }
  std::vector<std::vector<uint32_t>>& get_start_node_list_list() { return _start_node_list_list; }
  std::vector<std::vector<uint32_t>>& get_end_node_list_list() { return _end_node_list_list; }
  std::vector<uint32_t>& get_path_node_list() { return _path_node_list; }
  std::vector<Segment<LayerCoord>>& get_routing_segment_list() { return _routing_segment_list; }
  DRReverseSearch& get_reverse_search() { return _reverse_search; }
  std::vector<DREndTarget>& get_active_targets() { return _active_targets; }
  const std::vector<DREndTarget>& get_active_targets() const { return _active_targets; }
  void set_curr_route_task(DRTask* curr_route_task) { _curr_route_task = curr_route_task; }

  bool hasTAGuide() const { return _has_ta_guide; }
  uint64_t getTAGuideTaskMask() const { return _ta_guide_task_mask; }
  const uint64_t* getTAGuideData() const { return _ta_guide_layer_mask.data(); }
  int32_t getTAGuideGCellYSize() const { return _ta_guide_gcell_y_size; }
  size_t getTAGuideSize() const { return _ta_guide_layer_mask.size(); }
  void initTAGuide(int32_t gcell_x_size, int32_t gcell_y_size)
  {
    _ta_guide_layer_mask.resize(static_cast<size_t>(gcell_x_size) * gcell_y_size, 0);
    for (const auto& [flat_idx, mask] : _curr_route_task->get_ta_gcell_layer_mask_list()) {
      _ta_guide_layer_mask[flat_idx] = mask;
    }
    _ta_guide_gcell_y_size = gcell_y_size;
    _ta_guide_task_mask = _curr_route_task->get_ta_layer_mask();
    _has_ta_guide = true;
  }

  DRPathOpenQueue& get_open_queue() { return _open_queue; }
  uint32_t get_path_head_node_id() const { return _path_head_node_id; }
  int32_t get_end_node_list_idx() const { return _end_node_list_idx; }
  void set_path_head_node_id(uint32_t id) { _path_head_node_id = id; }
  void set_end_node_list_idx(int32_t idx) { _end_node_list_idx = idx; }

  void resetPath()
  {
    _open_queue.clear();
    _path_head_node_id = kInvalidDRNodeId;
    _end_node_list_idx = -1;
  }

  void clearActiveEndMarks(DRBoxGraph& graph)
  {
    for (uint32_t id : _active_end_node_ids) {
      graph.edges()[id].end_group_idx = -1;
    }
    _active_end_node_ids.clear();
    _active_targets.clear();
  }

  void syncActiveEnds(DRBoxGraph& graph)
  {
    clearActiveEndMarks(graph);
    for (size_t group_idx = 0; group_idx < _end_node_list_list.size(); ++group_idx) {
      for (uint32_t id : _end_node_list_list[group_idx]) {
        int16_t& mark = graph.edges()[id].end_group_idx;
        if (mark < 0) {
          _active_end_node_ids.push_back(id);
          mark = static_cast<int16_t>(std::min(group_idx, static_cast<size_t>(kWideEndGroupIdx)));
        }
        int32_t z, x, y;
        graph.decodeId(id, z, x, y);
        _active_targets.push_back({graph.xCoord(z, x), graph.yCoord(z, y), z, id});
      }
    }
  }

  int32_t getActiveEndGroup(uint32_t id, int16_t group_idx) const
  {
    int32_t idx = group_idx;
    if (group_idx == kWideEndGroupIdx) {
      while (std::ranges::find(_end_node_list_list[idx], id) == _end_node_list_list[idx].end()) {
        ++idx;
      }
    }
    return idx;
  }

  void markVisitedDirection(DRBoxGraph& graph, uint32_t id)
  {
    DRNodeEdgeState& edge = graph.edges()[id];
    if (edge.direction_mask != 0) {
      trackDirection(id, edge);
      edge.flags |= kVisitedDirection;
    }
  }

  void markDirtyDirection(DRBoxGraph& graph, uint32_t id, uint8_t mask)
  {
    graph.edges()[id].direction_mask |= mask;
    markVisitedDirection(graph, id);
  }

  void setDirtyDirection(DRBoxGraph& graph, uint32_t id, const std::set<Direction>& direction_set)
  {
    DRNodeEdgeState& edge = graph.edges()[id];
    uint8_t mask = 0;
    for (Direction direction : direction_set) {
      mask |= DRNode::getDirectionMask(direction);
    }
    if (mask != 0) {
      trackDirection(id, edge);
    }
    edge.direction_mask = mask;
  }

  const ViaMasterIdx* findAPViaConstraint(uint32_t id) const
  {
    const auto iter = std::ranges::find(_ap_via_constraints, id, &DRAPViaConstraint::node_id);
    return iter == _ap_via_constraints.end() ? nullptr : &iter->via_master_idx;
  }

  void addAPViaConstraint(DRBoxGraph& graph, uint32_t id, const ViaMasterIdx& via_master_idx)
  {
    _ap_via_constraints.push_back({id, via_master_idx});
    graph.edges()[id].flags |= kDRFlagHasAPVia;
  }

  void resetTask(DRBoxGraph& graph)
  {
    if (_has_ta_guide && _curr_route_task != nullptr) {
      for (const auto& entry : _curr_route_task->get_ta_gcell_layer_mask_list()) {
        _ta_guide_layer_mask[entry.first] = 0;
      }
    }
    _has_ta_guide = false;
    _ta_guide_task_mask = 0;
    _ta_guide_gcell_y_size = 0;
    for (uint32_t id : _dirty_direction_node_ids) {
      DRNodeEdgeState& edge = graph.edges()[id];
      // Clear directions only on nodes the task opened.
      if ((edge.flags & kVisitedDirection) != 0) {
        edge.direction_mask = 0;
      }
      edge.flags &= static_cast<uint8_t>(~(kTrackedDirection | kVisitedDirection));
    }
    _dirty_direction_node_ids.clear();
    clearActiveEndMarks(graph);
    for (const DRAPViaConstraint& constraint : _ap_via_constraints) {
      graph.edges()[constraint.node_id].flags &= static_cast<uint8_t>(~kDRFlagHasAPVia);
    }
    _ap_via_constraints.clear();
    _start_node_list_list.clear();
    _end_node_list_list.clear();
    _path_node_list.clear();
    _routing_segment_list.clear();
    _curr_route_task = nullptr;
    graph.nextEpoch();
  }

  void resetFailedTask(DRBoxGraph& graph)
  {
    for (const auto* groups : {&_start_node_list_list, &_end_node_list_list}) {
      for (const auto& group : *groups) {
        for (uint32_t id : group) {
          graph.edges()[id].direction_mask = 0;
        }
      }
    }
    resetPath();
    resetTask(graph);
  }
  void release()
  {
    _open_queue.release();
    *this = DRRouteState();
  }

 private:
  static constexpr int16_t kWideEndGroupIdx = std::numeric_limits<int16_t>::max();
  static constexpr uint8_t kTrackedDirection = 1U << 1;
  static constexpr uint8_t kVisitedDirection = 1U << 2;

  void trackDirection(uint32_t id, DRNodeEdgeState& edge)
  {
    if ((edge.flags & kTrackedDirection) == 0) {
      _dirty_direction_node_ids.push_back(id);
      edge.flags |= kTrackedDirection;
    }
  }

  DRTask* _curr_route_task = nullptr;
  std::vector<std::vector<uint32_t>> _start_node_list_list;
  std::vector<std::vector<uint32_t>> _end_node_list_list;
  std::vector<uint32_t> _path_node_list;
  std::vector<uint32_t> _dirty_direction_node_ids;
  std::vector<uint32_t> _active_end_node_ids;
  std::vector<DREndTarget> _active_targets;
  std::vector<DRAPViaConstraint> _ap_via_constraints;
  std::vector<Segment<LayerCoord>> _routing_segment_list;
  uint64_t _ta_guide_task_mask = 0;
  int32_t _ta_guide_gcell_y_size = 0;
  bool _has_ta_guide = false;
  std::vector<uint64_t> _ta_guide_layer_mask;
  DRPathOpenQueue _open_queue;
  DRReverseSearch _reverse_search;
  uint32_t _path_head_node_id = kInvalidDRNodeId;
  int32_t _end_node_list_idx = -1;
};

}  // namespace irt

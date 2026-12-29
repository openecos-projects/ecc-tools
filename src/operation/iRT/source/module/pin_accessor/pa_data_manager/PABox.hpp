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
#include <array>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <unordered_map>
#include <utility>
#include <vector>

#include "AccessPoint.hpp"
#include "LayerCoord.hpp"
#include "LayerRect.hpp"
#include "PABoxId.hpp"
#include "PABoxResult.hpp"
#include "PAIterParam.hpp"
#include "PANode.hpp"
#include "PAPatchState.hpp"
#include "PARouteState.hpp"
#include "PAShadow.hpp"
#include "PATask.hpp"
#include "ScaleAxis.hpp"
#include "Violation.hpp"

namespace irt {

class PANodeNetOverflowPool;

struct PALayerWindow
{
  int32_t min = 0;
  int32_t max = -1;

  bool contains(int32_t layer) const { return min <= layer && layer <= max; }
};

template <typename T>
struct PAOwnedPinEntry
{
  int32_t net_idx = -1;
  int32_t pin_idx = -1;
  std::vector<T> items;

  auto key() const { return std::pair(net_idx, pin_idx); }
};

template <typename T>
class PAOwnedPinMap
{
 public:
  using Entry = PAOwnedPinEntry<T>;

  void appendSorted(int32_t net_idx, int32_t pin_idx, std::vector<T>&& items)
  {
    assert(_entries.empty() || _entries.back().key() < std::make_pair(net_idx, pin_idx));
    _entries.push_back({net_idx, pin_idx, std::move(items)});
  }

  template <typename TaskResult, typename GetItems>
  void extractTasks(const std::vector<PATask>& tasks, std::vector<TaskResult>& task_results, GetItems get_items)
  {
    const auto task_key = [](const PATask& t) { return std::pair(t.get_net_idx(), t.get_pa_pin()->get_pin_idx()); };
    auto task = tasks.begin();
    auto remaining = _entries.begin();
    for (auto entry = _entries.begin(); entry != _entries.end(); ++entry) {
      while (task != tasks.end() && task_key(*task) < entry->key()) {
        ++task;
      }
      if (task != tasks.end() && task_key(*task) == entry->key()) {
        get_items(task_results[task->get_task_idx()]) = std::move(entry->items);
        ++task;
      } else {
        if (remaining != entry) {
          *remaining = std::move(*entry);
        }
        ++remaining;
      }
    }
    _entries.erase(remaining, _entries.end());
  }

  void upsertBatch(std::vector<Entry>&& batch)
  {
    if (batch.empty()) {
      return;
    }
    const auto less = [](const Entry& a, const Entry& b) { return a.key() < b.key(); };
    if (!std::is_sorted(batch.begin(), batch.end(), less)) {
      std::stable_sort(batch.begin(), batch.end(), less);
    }
    if (_entries.empty()) {
      _entries.swap(batch);
    } else {
      const size_t middle = _entries.size();
      _entries.reserve(middle + batch.size());
      for (auto& entry : batch) {
        _entries.push_back(std::move(entry));
      }
      std::inplace_merge(_entries.begin(), _entries.begin() + middle, _entries.end(), less);
    }
    auto out = _entries.begin();
    for (auto it = _entries.begin(); it != _entries.end(); ++it) {
      if (auto next = it + 1; next == _entries.end() || it->key() != next->key()) {
        if (out != it) {
          *out = std::move(*it);
        }
        ++out;
      }
    }
    _entries.erase(out, _entries.end());
  }

  auto begin() { return _entries.begin(); }
  auto end() { return _entries.end(); }
  auto begin() const { return _entries.begin(); }
  auto end() const { return _entries.end(); }
  size_t size() const { return _entries.size(); }
  void release() { std::vector<Entry>().swap(_entries); }

 private:
  std::vector<Entry> _entries;
};

struct PAFixedShape
{
  int32_t net_idx = -1;
  EXTLayerRect* rect = nullptr;
  bool is_routing = false;

  bool operator==(const PAFixedShape&) const = default;
};

class PAFixedGeometry
{
 public:
  using RectRTree = bgi::rtree<std::pair<BGRectInt, size_t>, bgi::quadratic<16>>;
  // getter
  const std::vector<PAFixedShape>& get_shape_list() const
  {
    if (!_built) {
      RTLOG.error(Loc::current(), "The fixed PA geometry has not been built!");
    }
    return _shape_list;
  }
  const std::vector<int32_t>& get_net_idx_list() const { return _net_idx_list; }
  const std::vector<size_t>* getNetShapeIdxList(int32_t net_idx) const
  {
    auto iter = _net_shape_idx_map.find(net_idx);
    return iter == _net_shape_idx_map.end() ? nullptr : &iter->second;
  }
  // function
  void build(std::vector<PAFixedShape> shapes);
  void swapShapes(std::vector<PAFixedShape>& shapes) { _shape_list.swap(shapes); }
  void ensureIndex(bool include_cut);
  void appendLayerHits(bool is_routing, int32_t layer_idx, const PlanarRect& region, std::vector<size_t>& hits) const;
  std::vector<size_t> query(const std::vector<LayerRect>& region_list, bool include_cut,
                            const std::vector<std::vector<int32_t>>* routing_adjacent_cuts = nullptr) const;

 private:
  bool _built = false;
  // Original, unexpanded geometry in source order. Rectangles remain owned by DataManager.
  std::vector<PAFixedShape> _shape_list;
  std::vector<int32_t> _net_idx_list;
  std::unordered_map<int32_t, std::vector<size_t>> _net_shape_idx_map;
  bool _routing_index_built = false;
  bool _cut_index_built = false;
  std::map<int32_t, RectRTree> _routing_rect_rtree_map;
  std::map<int32_t, RectRTree> _cut_rect_rtree_map;
};

struct PAEnvironmentProjection
{
  struct Route
  {
    int32_t net_idx;
    int32_t pin_idx;
    Segment<LayerCoord>* segment;
    size_t first_range;
    size_t end_range;
  };

  struct Patch
  {
    int32_t net_idx;
    int32_t pin_idx;
    EXTLayerRect* patch;
    PlanarRect range;
  };

  std::vector<Route> routes;
  std::vector<PlanarRect> route_ranges;
  std::vector<Patch> patches;
};

class PABox
{
 public:
  PABox() = default;
  PABox(PABox&&) = default;
  PABox& operator=(PABox&&) = default;
  // getter
  EXTPlanarRect& get_box_rect() { return _box_rect; }
  PABoxId& get_pa_box_id() { return _pa_box_id; }
  PAIterParam* get_pa_iter_param() { return _pa_iter_param; }
  bool get_initial_routing() const { return _initial_routing; }
  bool get_stage_active() const { return _stage_active; }
  std::optional<PlanarRect>& get_environment_index_rect() { return _environment_index_rect; }
  std::unique_ptr<PAEnvironmentProjection>& get_environment_projection() { return _environment_projection; }
  bool get_dirty() const { return _dirty; }
  bool has_missing_owner_entries() const { return _missing_owner_entries; }
  bool has_boundary_recovery() const { return _has_boundary_recovery; }
  PALayerWindow& get_active_layers() { return _active_layers; }
  bool hasRoutingNodes(int32_t layer_idx) const
  {
    return _active_layers.contains(layer_idx) && !_layer_node_map[layer_idx].empty();
  }
  PAFixedGeometry& get_fixed_geometry() { return _fixed_geometry; }
  std::map<int32_t, std::set<AccessPoint*, CmpAccessPoint>>& get_net_access_point_map() { return _net_access_point_map; }
  std::map<int32_t, std::map<int32_t, std::set<Segment<LayerCoord>*>>>& get_net_pin_env_result_map() { return _net_pin_env_result_map; }
  PAOwnedPinMap<Segment<LayerCoord>>& get_own_results() { return _own_results; }
  const PAOwnedPinMap<Segment<LayerCoord>>& get_own_results() const { return _own_results; }
  std::map<int32_t, std::map<int32_t, std::set<EXTLayerRect*>>>& get_net_pin_env_patch_map() { return _net_pin_env_patch_map; }
  PAOwnedPinMap<EXTLayerRect>& get_own_patches() { return _own_patches; }
  const PAOwnedPinMap<EXTLayerRect>& get_own_patches() const { return _own_patches; }
  std::vector<Violation>& get_route_violation_list() { return _route_violation_list; }
  std::vector<PATask>& get_pa_task_list() { return _pa_task_list; }
  std::vector<int32_t>& get_task_order_list() { return _task_order_list; }
  ScaleAxis& get_box_track_axis() { return _box_track_axis; }
  std::vector<GridMap<PANode>>& get_layer_node_map() { return _layer_node_map; }
  std::vector<PAShadow>& get_layer_shadow_map() { return _layer_shadow_map; }
  std::vector<std::pair<std::vector<int32_t>, std::vector<int32_t>>>& get_layer_axis_list() { return _layer_axis_list; }
  PABoxResult& get_curr_result() { return _curr_result; }
  PABoxResult& get_best_result() { return _best_result; }
  PARouteState& get_route_state() { return _route_state; }
  PAPatchState& get_patch_state() { return _patch_state; }
  // setter
  void set_box_rect(const EXTPlanarRect& box_rect) { _box_rect = box_rect; }
  void set_pa_box_id(const PABoxId& pa_box_id) { _pa_box_id = pa_box_id; }
  void set_pa_iter_param(PAIterParam* pa_iter_param) { _pa_iter_param = pa_iter_param; }
  void set_initial_routing(const bool initial_routing) { _initial_routing = initial_routing; }
  void set_stage_active(bool stage_active) { _stage_active = stage_active; }
  void set_missing_owner_entries() { _missing_owner_entries = true; }
  void set_has_boundary_recovery() { _has_boundary_recovery = true; }
  void set_dirty(const bool dirty) { _dirty = dirty; }

  void attachNodeStorage(PANode* base, ptrdiff_t ny, ptrdiff_t nodes_per_layer, size_t node_count, PANodeNetOverflowPool& overflow_pool);
  void detachNodeStorage();

  PANode* getNeighborNode(const PANode& node, Orientation orientation) const
  {
    return node.hasNeighbor(orientation) ? const_cast<PANode*>(&node) + _neighbor_strides[PANode::getOrientationIdx(orientation)] : nullptr;
  }

  void addFixedRectNet(PANode& node, Orientation orientation, int32_t net_idx)
  {
    const size_t orient_idx = PANode::getOrientationIdx(orientation);
    int32_t& state = node._fixed_rect_net_state[orient_idx];
    if (state == PANode::kNoOrientNetIdx) {
      state = net_idx;
    } else if (state != net_idx) {
      addFixedOverflow(node, orient_idx, net_idx);
    }
  }

  void delFixedRectNet(PANode& node, Orientation orientation, int32_t net_idx)
  {
    const size_t orient_idx = PANode::getOrientationIdx(orientation);
    int32_t& state = node._fixed_rect_net_state[orient_idx];
    if (state == net_idx) {
      state = PANode::kNoOrientNetIdx;
    } else if (state == PANode::kManyOrientNetIdx) {
      delFixedOverflow(node, orient_idx, net_idx);
    }
  }

  void addRoutedRectNet(PANode& node, Orientation orientation, int32_t net_idx)
  {
    const size_t orient_idx = PANode::getOrientationIdx(orientation);
    int32_t& state = node._routed_rect_net_state[orient_idx];
    uint16_t& count = node._routed_rect_single_count[orient_idx];
    if (state == PANode::kNoOrientNetIdx) {
      state = net_idx;
      count = 1;
    } else if (state == net_idx && count != 0 && count < std::numeric_limits<uint16_t>::max()) {
      ++count;
    } else {
      addRoutedOverflow(node, orient_idx, net_idx);
    }
  }

  void delRoutedRectNet(PANode& node, Orientation orientation, int32_t net_idx)
  {
    const size_t orient_idx = PANode::getOrientationIdx(orientation);
    int32_t& state = node._routed_rect_net_state[orient_idx];
    uint16_t& count = node._routed_rect_single_count[orient_idx];
    if (state == net_idx && count != 0) {
      if (--count == 0) {
        state = PANode::kNoOrientNetIdx;
      }
    } else {
      delRoutedOverflow(node, orient_idx, net_idx);
    }
  }

  std::vector<std::pair<Orientation, int32_t>> getOrientFixedRectSet(const PANode& node) const;
  std::vector<std::pair<std::pair<Orientation, int32_t>, uint64_t>> getOrientRoutedRectMap(const PANode& node) const;

 private:
  uint32_t getNodeId(const PANode& node) const { return static_cast<uint32_t>(&node - _node_storage_base); }
  void addFixedOverflow(PANode& node, size_t orient_idx, int32_t net_idx);
  void delFixedOverflow(PANode& node, size_t orient_idx, int32_t net_idx);
  void addRoutedOverflow(PANode& node, size_t orient_idx, int32_t net_idx);
  void delRoutedOverflow(PANode& node, size_t orient_idx, int32_t net_idx);

  PANode* _node_storage_base = nullptr;
  std::array<ptrdiff_t, 6> _neighbor_strides{};
  PANodeNetOverflowPool* _node_net_overflow_pool = nullptr;
  EXTPlanarRect _box_rect;
  PABoxId _pa_box_id;
  PAIterParam* _pa_iter_param = nullptr;
  bool _initial_routing = true;
  bool _dirty = false;
  bool _stage_active = false;
  bool _missing_owner_entries = false;
  bool _has_boundary_recovery = false;
  std::optional<PlanarRect> _environment_index_rect;
  std::unique_ptr<PAEnvironmentProjection> _environment_projection;
  PALayerWindow _active_layers;
  PAFixedGeometry _fixed_geometry;
  std::map<int32_t, std::set<AccessPoint*, CmpAccessPoint>> _net_access_point_map;
  // Borrowed, read-only during box solving: neighbors plus untasked local owner results.
  // Owning vectors are frozen until the stage barrier. Active task results are never borrowed here.
  std::map<int32_t, std::map<int32_t, std::set<Segment<LayerCoord>*>>> _net_pin_env_result_map;
  std::map<int32_t, std::map<int32_t, std::set<EXTLayerRect*>>> _net_pin_env_patch_map;
  // Persistent between stages; tasked pins move to curr_result on import and back on publication.
  PAOwnedPinMap<Segment<LayerCoord>> _own_results;
  PAOwnedPinMap<EXTLayerRect> _own_patches;
  std::vector<Violation> _route_violation_list;
  // Indexed by task_idx; storage is frozen before routing publishes task pointers.
  std::vector<PATask> _pa_task_list;
  std::vector<int32_t> _task_order_list;
  ScaleAxis _box_track_axis;
  std::vector<GridMap<PANode>> _layer_node_map;
  std::vector<PAShadow> _layer_shadow_map;
  std::vector<std::pair<std::vector<int32_t>, std::vector<int32_t>>> _layer_axis_list;

  PABoxResult _curr_result;
  PABoxResult _best_result;
  PARouteState _route_state;
  PAPatchState _patch_state;
};

}  // namespace irt

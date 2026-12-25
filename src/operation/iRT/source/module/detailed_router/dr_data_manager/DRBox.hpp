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
#include <atomic>
#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <utility>
#include <vector>

#include "../../../../../../database/interaction/RT_DRC/RuleRegionFilter.hpp"
#include "../../../../../../database/interaction/RT_DRC/ids.hpp"
#include "AccessPoint.hpp"
#include "DRBoxGraph.hpp"
#include "DRBoxId.hpp"
#include "DRBoxResult.hpp"
#include "DRFixedGeometry.hpp"
#include "DRIterParam.hpp"
#include "DRPatchState.hpp"
#include "DRRouteState.hpp"
#include "DRShapeIndex.hpp"
#include "DRTask.hpp"
#include "LayerCoord.hpp"
#include "LayerRect.hpp"
#include "PlanarRect.hpp"
#include "ScaleAxis.hpp"
#include "Violation.hpp"

namespace idrc {
class RVModel;
}

namespace irt {

class DRPendingAccessGuard;
struct DRWindowRefinement;

struct DRBoxDRCCache
{
  using ShapesByNet = std::map<int32_t, std::vector<ids::Shape>>;

  bool initialized = false;
  uint64_t env_cache_key = 0;
  std::vector<ids::Shape> env_ids_shapes;
  std::vector<size_t> fixed_to_env_slot;
  ShapesByNet env_result_ids_by_net;
  ShapesByNet env_patch_ids_by_net;
  std::vector<ids::Shape> env_result_ids_shapes;
  size_t env_segment_shape_count = 0;
  std::vector<ids::Shape> result_ids_buffer;
  std::set<int32_t> checked_net_set;

  ShapesByNet own_result_ids_by_net;
  ShapesByNet own_patch_ids_by_net;
  std::set<int32_t> dirty_own_nets;
  bool own_all_dirty = true;

  using BoundsByNet = std::map<int32_t, PlanarRect>;
  struct ResultBounds
  {
    BoundsByNet env_segments;
    BoundsByNet own_segments;
    BoundsByNet env_patches;
    BoundsByNet own_patches;
  };
  std::optional<ResultBounds> result_bounds;

  static PlanarRect getBounds(const std::vector<ids::Shape>& shapes)
  {
    PlanarRect bounds(INT32_MAX, INT32_MAX, INT32_MIN, INT32_MIN);
    for (const ids::Shape& shape : shapes) {
      ids::extendRegionBounds(bounds, PlanarRect(shape.ll_x, shape.ll_y, shape.ur_x, shape.ur_y));
    }
    return bounds;
  }

  void initResultBounds()
  {
    auto& bounds = result_bounds.emplace();
    const auto fill = [](const ShapesByNet& table, BoundsByNet& target) {
      for (const auto& [net, shapes] : table) {
        target.emplace_hint(target.end(), net, getBounds(shapes));
      }
    };
    fill(env_result_ids_by_net, bounds.env_segments);
    fill(own_result_ids_by_net, bounds.own_segments);
    fill(env_patch_ids_by_net, bounds.env_patches);
    fill(own_patch_ids_by_net, bounds.own_patches);
  }

  template <typename Visit>
  void visitResultShapeLists(Visit visit, const ResultBounds* bounds = nullptr) const
  {
    // Emit segments before patches and visit nets in ascending index order with environment shapes first.
    const auto visit_by_net = [&](const ShapesByNet& env, const ShapesByNet& own, const BoundsByNet* env_bounds, const BoundsByNet* own_bounds) {
      auto env_it = env.begin();
      auto own_it = own.begin();
      while (env_it != env.end() || own_it != own.end()) {
        if (own_it == own.end() || (env_it != env.end() && env_it->first <= own_it->first)) {
          visit(env_it->second, env_bounds ? &env_bounds->at(env_it->first) : nullptr);
          ++env_it;
        } else {
          visit(own_it->second, own_bounds ? &own_bounds->at(own_it->first) : nullptr);
          ++own_it;
        }
      }
    };
    visit_by_net(env_result_ids_by_net, own_result_ids_by_net, bounds ? &bounds->env_segments : nullptr, bounds ? &bounds->own_segments : nullptr);
    visit_by_net(env_patch_ids_by_net, own_patch_ids_by_net, bounds ? &bounds->env_patches : nullptr, bounds ? &bounds->own_patches : nullptr);
  }

  void flattenEnvironmentResults()
  {
    env_result_ids_shapes.clear();
    const auto append = [&](const auto& table) {
      for (const auto& [net, shapes] : table) {
        env_result_ids_shapes.insert(env_result_ids_shapes.end(), shapes.begin(), shapes.end());
      }
    };
    append(env_result_ids_by_net);
    env_segment_shape_count = env_result_ids_shapes.size();
    append(env_patch_ids_by_net);
  }

  const std::vector<ids::Shape>& buildResultShapeList()
  {
    auto& shapes = result_ids_buffer;
    shapes.clear();
    size_t shape_count = env_result_ids_shapes.size();
    for (const auto* table : {&own_result_ids_by_net, &own_patch_ids_by_net}) {
      for (const auto& [net, group] : *table) {
        shape_count += group.size();
      }
    }
    if (shape_count > shapes.capacity()) {
      shapes.reserve(std::max(shape_count, shapes.capacity() + shapes.capacity() / 2));
    }
    const auto merge = [&](auto env, auto end, const ShapesByNet& own) {
      for (const auto& [net, group] : own) {
        if (!group.empty()) {
          const auto next = std::upper_bound(env, end, net, [](int32_t net_idx, const auto& shape) { return net_idx < shape.net_idx; });
          shapes.insert(shapes.end(), env, next);
          shapes.insert(shapes.end(), group.begin(), group.end());
          env = next;
        }
      }
      shapes.insert(shapes.end(), env, end);
    };
    const auto split = env_result_ids_shapes.begin() + env_segment_shape_count;
    merge(env_result_ids_shapes.begin(), split, own_result_ids_by_net);
    merge(split, env_result_ids_shapes.end(), own_patch_ids_by_net);
    return shapes;
  }
};

class DRBox
{
 public:
  DRBox() = default;
  ~DRBox() = default;
  // getter
  DRWindowRefinement* get_refinement() const { return _refinement; }
  void set_refinement(DRWindowRefinement* refinement) { _refinement = refinement; }
  DRBoxResult& get_curr_result() { return _curr_result; }
  const DRBoxResult& get_curr_result() const { return _curr_result; }
  DRBoxResult& get_best_result() { return _best_result; }
  EXTPlanarRect& get_box_rect() { return _box_rect; }
  DRBoxId& get_dr_box_id() { return _dr_box_id; }
  DRIterParam* get_dr_iter_param() { return _dr_iter_param; }
  const DRIterParam* get_dr_iter_param() const { return _dr_iter_param; }
  bool get_initial_routing() const { return _initial_routing; }
  bool get_dirty() const { return _dirty; }
  int getInnerThreadBudget() const
  {
    const int total_threads = std::max(1, omp_get_max_threads());
    if (_active_box_counter) {
      const int active = std::max(1, _active_box_counter->load(std::memory_order_relaxed));
      return active <= 8 ? std::min(8, std::max(1, total_threads / active)) : 1;
    }
    return omp_in_parallel() ? 1 : std::min(8, total_threads);
  }

  bool get_repair_strict_obstacles() const { return _repair_strict_obstacles; }
  bool get_repair_joint_initial() const { return _repair_joint_initial; }
  const PlanarRect& get_evacuation_core_rect() const { return _evacuation_core_rect; }
  double get_evacuation_core_penalty() const { return _evacuation_core_penalty; }
  uint64_t get_evacuation_layer_mask() const { return _evacuation_layer_mask; }
  const std::set<int32_t>& get_repair_extra_joint_nets() const { return _repair_extra_joint_nets; }
  ids::RVClusterCache& get_drc_cluster_cache() { return _drc_cluster_cache; }
  DRBoxDRCCache& get_drc_cache() { return _drc_cache; }
  DRFixedGeometry& get_fixed_geometry() { return _fixed_geometry; }
  std::map<int32_t, std::set<AccessPoint*, CmpAccessPoint>>& get_net_access_point_map() { return _net_access_point_map; }
  std::map<int32_t, std::vector<Segment<LayerCoord>*>>& get_net_env_result_map() { return _net_env_result_map; }
  std::map<int32_t, std::vector<EXTLayerRect*>>& get_net_env_patch_map() { return _net_env_patch_map; }
  std::map<int32_t, std::map<int32_t, std::vector<Segment<LayerCoord>>>>& get_net_component_result_map() { return _net_component_result_map; }
  std::map<int32_t, int32_t>& get_net_routed_times_map() { return _net_routed_times_map; }
  std::vector<DRTask>& get_dr_task_list() { return _dr_task_list; }
  std::vector<int32_t>& get_task_order_list() { return _task_order_list; }
  DRBoxGraph& get_box_graph() { return _box_graph; }
  const DRBoxGraph& get_box_graph() const { return _box_graph; }
  int32_t get_gcell_x_size() const { return _gcell_x_size; }
  int32_t get_gcell_y_size() const { return _gcell_y_size; }
  std::vector<uint64_t>& get_higher_same_dir_layer_mask() { return _higher_same_dir_layer_mask; }
  uint64_t get_guide_demotion_layer_mask() const { return _guide_demotion_layer_mask; }
  double get_guide_demotion_weight() const { return _guide_demotion_weight; }
  double get_congested_lift_weight() const { return _congested_lift_weight; }
  std::vector<uint64_t>& get_congested_lift_gcell_mask() { return _congested_lift_gcell_mask; }
  const std::vector<uint64_t>& get_congested_lift_gcell_mask() const { return _congested_lift_gcell_mask; }
  DRShapeIndex& get_env_shape_index() { return _env_shape_index; }
  DRShapeIndex& get_routed_shape_index() { return _routed_shape_index; }
  DRPendingAccessGuard* get_pending_access() const { return _pending_access; }

  // setter
  void set_pending_access(DRPendingAccessGuard* pending_access) { _pending_access = pending_access; }
  void set_box_rect(const EXTPlanarRect& box_rect) { _box_rect = box_rect; }
  void set_dr_box_id(const DRBoxId& dr_box_id) { _dr_box_id = dr_box_id; }
  void set_dr_iter_param(DRIterParam* dr_iter_param) { _dr_iter_param = dr_iter_param; }
  void set_initial_routing(const bool initial_routing) { _initial_routing = initial_routing; }
  void set_dirty(const bool dirty) { _dirty = dirty; }
  void set_active_box_counter(const std::atomic<int32_t>* counter) { _active_box_counter = counter; }
  void set_repair_strict_obstacles(bool enabled) { _repair_strict_obstacles = enabled; }
  void set_repair_joint_initial(bool enabled) { _repair_joint_initial = enabled; }
  void set_evacuation_core(const PlanarRect& rect, double penalty, uint64_t layer_mask)
  {
    _evacuation_core_rect = rect;
    _evacuation_core_penalty = penalty;
    _evacuation_layer_mask = layer_mask;
  }
  void clear_evacuation_core()
  {
    _evacuation_core_penalty = 0.0;
    _evacuation_layer_mask = 0;
  }
  void set_repair_extra_joint_nets(std::set<int32_t> nets) { _repair_extra_joint_nets = std::move(nets); }
  void clear_repair_extra_joint_nets() { _repair_extra_joint_nets.clear(); }
  void set_net_access_point_map(const std::map<int32_t, std::set<AccessPoint*, CmpAccessPoint>>& net_access_point_map)
  {
    _net_access_point_map = net_access_point_map;
  }
  void set_net_env_result_map(const std::map<int32_t, std::vector<Segment<LayerCoord>*>>& net_env_result_map)
  {
    invalidateDRCCache();
    _net_env_result_map = net_env_result_map;
  }
  void set_net_env_patch_map(const std::map<int32_t, std::vector<EXTLayerRect*>>& net_env_patch_map)
  {
    invalidateDRCCache();
    _net_env_patch_map = net_env_patch_map;
  }
  void set_gcell_size(int32_t gcell_x_size, int32_t gcell_y_size)
  {
    _gcell_x_size = gcell_x_size;
    _gcell_y_size = gcell_y_size;
  }
  void set_guide_demotion_layer_mask(uint64_t mask) { _guide_demotion_layer_mask = mask; }
  void set_guide_demotion_weight(double weight) { _guide_demotion_weight = weight; }
  void set_congested_lift_weight(double weight) { _congested_lift_weight = weight; }
  void clear_congested_layer_guidance()
  {
    _guide_demotion_layer_mask = 0;
    _guide_demotion_weight = 1.5;
    _congested_lift_weight = 0.0;
    _congested_lift_gcell_mask.clear();
  }
  // function
  void markDRCCacheNetDirty(int32_t net_idx)
  {
    if (_drc_cache.initialized && !_drc_cache.own_all_dirty) {
      _drc_cache.dirty_own_nets.insert(net_idx);
    }
  }
  void invalidateDRCCacheOwn()
  {
    _drc_cache.own_all_dirty = true;
    _drc_cache.dirty_own_nets.clear();
  }
  void clearDRCCache()
  {
    _drc_cache = DRBoxDRCCache();
    _drc_cluster_cache.reset();
  }
  void invalidateDRCCache()
  {
    if (_drc_cache.env_cache_key || _drc_cache.initialized || _drc_cluster_cache) {
      clearDRCCache();
    }
  }
  uint64_t getHigherSameDirLayerMask(int32_t layer_idx) const
  {
    return layer_idx >= 0 && static_cast<size_t>(layer_idx) < _higher_same_dir_layer_mask.size() ? _higher_same_dir_layer_mask[layer_idx] : 0;
  }
  DRRouteState& get_route_state() { return _route_state; }
  DRPatchState& get_patch_state() { return _patch_state; }

 private:
  // Borrowed from the active refinement pass while its windows are routed.
  DRWindowRefinement* _refinement = nullptr;
  DRBoxResult _curr_result;
  DRBoxResult _best_result;
  EXTPlanarRect _box_rect;
  DRBoxId _dr_box_id;
  DRIterParam* _dr_iter_param = nullptr;
  bool _initial_routing = true;
  bool _dirty = false;
  const std::atomic<int32_t>* _active_box_counter = nullptr;
  bool _repair_strict_obstacles = false;
  bool _repair_joint_initial = false;
  PlanarRect _evacuation_core_rect;
  double _evacuation_core_penalty = 0.0;
  uint64_t _evacuation_layer_mask = 0;
  std::set<int32_t> _repair_extra_joint_nets;
  // Environment references are borrowed from RTDM and inactive boxes for one schedule.
  DRFixedGeometry _fixed_geometry;
  ids::RVClusterCache _drc_cluster_cache;
  DRBoxDRCCache _drc_cache;
  std::map<int32_t, std::set<AccessPoint*, CmpAccessPoint>> _net_access_point_map;
  std::map<int32_t, std::vector<Segment<LayerCoord>*>> _net_env_result_map;
  std::map<int32_t, std::vector<EXTLayerRect*>> _net_env_patch_map;
  // Task, graph and best-result workspace is released by freeDRBox.
  std::map<int32_t, std::map<int32_t, std::vector<Segment<LayerCoord>>>> _net_component_result_map;
  std::map<int32_t, int32_t> _net_routed_times_map;
  std::vector<DRTask> _dr_task_list;
  std::vector<int32_t> _task_order_list;
  DRBoxGraph _box_graph;
  int32_t _gcell_x_size = 0;
  int32_t _gcell_y_size = 0;
  std::vector<uint64_t> _higher_same_dir_layer_mask;
  uint64_t _guide_demotion_layer_mask = 0;
  double _guide_demotion_weight = 1.5;
  double _congested_lift_weight = 0.0;
  std::vector<uint64_t> _congested_lift_gcell_mask;
  DRShapeIndex _env_shape_index;
  DRShapeIndex _routed_shape_index;
  DRPendingAccessGuard* _pending_access = nullptr;
  DRRouteState _route_state;
  DRPatchState _patch_state;
};

}  // namespace irt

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
#include <bit>
#include <cassert>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <utility>
#include <vector>

#include "CutSpacingGeometry.hpp"
#include "DRNode.hpp"
#include "LayerCoord.hpp"
#include "Logger.hpp"
#include "PlanarCoord.hpp"
#include "RTHeader.hpp"
#include "Utility.hpp"

namespace irt {

inline constexpr uint32_t kInvalidDRNodeId = std::numeric_limits<uint32_t>::max();
inline constexpr int32_t kDRNoNetIdx = std::numeric_limits<int32_t>::min();
inline constexpr int32_t kDRManyNetIdx = kDRNoNetIdx + 1;
inline constexpr uint8_t kDRFlagHasAPVia = 1U << 0;
inline constexpr int32_t kDRMaxViolationAccum = 6;

struct DRCutSpacingTarget
{
  int32_t below_routing_layer_idx = -1;
  int32_t above_routing_layer_idx = -1;
  CutSpacingRules rules;
  std::vector<PlanarRect> cuts;
};

inline std::span<const std::pair<int32_t, int32_t>> pruneRoutingSpacingPairs(std::span<const std::pair<int32_t, int32_t>> pairs)
{
  if (pairs.size() == 2) {
    if (pairs[0].first <= pairs[1].first && pairs[0].second <= pairs[1].second) {
      return pairs.last(1);
    }
    if (pairs[1].first <= pairs[0].first && pairs[1].second <= pairs[0].second) {
      return pairs.first(1);
    }
  }
  return pairs;
}

struct DRLayerSearchParam
{
  bool prefer_horizontal = false;
  bool routing_hv = false;
  bool is_pin_access_layer = false;
  bool prefer_vertical = false;
  int32_t track_pitch = 0;
  int32_t max_tracked_non_prefer_len = 0;
  int32_t target_self_wire_len = 0;
  int32_t non_prefer_clamp = 0;
  uint64_t higher_same_dir_mask = 0;
};

struct DRLayerGrid
{
  uint32_t base = 0;
  int32_t nx = 0, ny = 0;
  std::vector<int32_t> x_coords, y_coords;
  std::vector<int32_t> dx_step, dy_step;
  std::vector<int16_t> x_local_gcell, y_local_gcell;
  std::vector<uint8_t> x_on_track, y_on_track;
  DRLayerSearchParam param;

  uint32_t nodeId(int32_t x, int32_t y) const { return base + uint32_t(x) * uint32_t(ny) + uint32_t(y); }
};

struct DRViaHardObsSide
{
  bool valid = false;
  int32_t min_r = 0;
  int32_t max_l = 0;
  int32_t min_t = 0;
  int32_t max_b = 0;
};

struct DRViaHardObsBounds
{
  DRViaHardObsSide lower;
  DRViaHardObsSide upper;
};

struct DRViaEnclosure
{
  int32_t half_x;
  int32_t half_y;
  int32_t prl_spacing;
};

struct DRViaEnclosures
{
  DRViaEnclosure below;
  DRViaEnclosure above;
};

struct DRLayerInterface
{
  std::optional<DRViaEnclosures> enclosures;
  DRViaHardObsBounds hard_obs_bounds;
  std::vector<int32_t> up_x, up_y, down_x, down_y;
  std::vector<int32_t> common_x, common_y;
  std::vector<int32_t> lower_x, lower_y, upper_x, upper_y;
  bool uniform = false;

  DRLayerInterface(const DRLayerGrid& lower, const DRLayerGrid& upper)
  {
    const auto intersect = [](const auto& a, const auto& b, auto& up, auto& down, auto& common, auto& lo, auto& hi) {
      up.assign(a.size(), -1);
      down.assign(b.size(), -1);
      for (size_t i = 0, j = 0; i < a.size() && j < b.size();) {
        if (a[i] < b[j]) {
          ++i;
        } else if (a[i] > b[j]) {
          ++j;
        } else {
          common.push_back(a[i]);
          down[j] = static_cast<int32_t>(i);
          up[i] = static_cast<int32_t>(j);
          lo.push_back(down[j]);
          hi.push_back(up[i]);
          ++i;
          ++j;
        }
      }
    };
    intersect(lower.x_coords, upper.x_coords, up_x, down_x, common_x, lower_x, upper_x);
    intersect(lower.y_coords, upper.y_coords, up_y, down_y, common_y, lower_y, upper_y);
    uniform = lower.x_coords == upper.x_coords && lower.y_coords == upper.y_coords;
  }
};

// Exact distances in the relaxed graph with no obstacles, turn or history penalties.
class DRLayerHeuristic
{
 public:
  double estimate(int32_t z, int32_t target, double dx, double dy) const
  {
    if (dx == 0 && dy == 0)
      return _via * std::abs(z - target);
    const auto& options = _table[static_cast<size_t>(z) * _nz + target];
    if (!options.count)
      return _min_wire * (dx + dy) + _via * std::abs(z - target);
    double best = options.values[0].cost(dx, dy);
    for (int i = 1; i < options.count; ++i) {
      best = std::min(best, options.values[i].cost(dx, dy));
    }
    return best;
  }

 private:
  friend class DRBoxGraph;
  void prepare(std::span<const DRLayerGrid> layers, double prefer, double non_prefer, double via);

  struct Option
  {
    double cx, cy, via;
    double cost(double dx, double dy) const { return cx * dx + cy * dy + via; }
    bool dominates(const Option& other) const { return cx <= other.cx && cy <= other.cy && via <= other.via; }
  };
  struct Options
  {
    std::array<Option, 4> values;
    int count = 0;
    void add(Option option)
    {
      for (int i = 0; i < count; ++i) {
        if (values[i].dominates(option))
          return;
      }
      for (int i = count - 1; i >= 0; --i) {
        if (option.dominates(values[i]))
          values[i] = values[--count];
      }
      values[count++] = option;
    }
  };
  std::vector<Options> _table;
  size_t _nz = 0;
  std::array<double, 3> _rates{};
  double _via = 0, _min_wire = 0;
};

struct alignas(64) DRNodeEdgeState
{
  int32_t fixed_net[6];
  int32_t routed_net[6];
  uint8_t violation_cnt[6];
  uint8_t neighbor_mask = 0;
  uint8_t neighbor_num = 0;
  uint8_t direction_mask = 0;
  uint8_t flags = 0;
  int16_t end_group_idx = -1;
  uint32_t packed_xyz = 0;
};
static_assert(sizeof(DRNodeEdgeState) == 64, "DRNodeEdgeState must fit in one 64B cache line");

struct alignas(32) DRNodeSearchState
{
  double known_cost = 0.0;
  double estimated_cost = 0.0;
  uint32_t parent_id = kInvalidDRNodeId;
  uint32_t epoch = 0;
  int32_t non_prefer_len = 0;
  int16_t parent_via_idx = -1;
  uint8_t state_pdir = 0;  // Low two bits are DRNodeState, followed by the planar parent direction.
  uint8_t _pad = 0;
};
static_assert(sizeof(DRNodeSearchState) == 32, "DRNodeSearchState must be 32 bytes");

struct DRHeapItem
{
  double total_cost = 0.0;
  double estimated_cost = 0.0;
  uint32_t node_id = kInvalidDRNodeId;
  uint8_t neighbor_num = 0;
};

// Heap layout and in-place updates can affect the pop order of equal keys.
class DRPathOpenQueue
{
 public:
  bool empty() const { return _heap.empty(); }
  void clear() { _heap.clear(); }
  void release()
  {
    std::vector<DRHeapItem>().swap(_heap);
    std::vector<uint32_t>().swap(_positions);
  }

  void prepareNodeIds(uint32_t node_count) { _positions.resize(node_count); }

  void push(const DRHeapItem& item)
  {
    const size_t idx = _heap.size();
    _heap.emplace_back();
    siftUp(idx, item);
  }

  // The caller tracks open membership via the search epoch and node state.
  void update(const DRHeapItem& item)
  {
    const size_t idx = _positions[item.node_id];
    if (siftUp(idx, item) == idx) {
      siftDown(idx, item);
    }
  }

  DRHeapItem popNonEmpty()
  {
    const DRHeapItem result = _heap.front();
    const DRHeapItem tail = _heap.back();
    _heap.pop_back();
    if (_heap.empty()) {
      return result;
    }
    siftDown(0, tail);
    return result;
  }

 private:
  static bool higherPriority(const DRHeapItem& a, const DRHeapItem& b)
  {
    if (std::abs(a.total_cost - b.total_cost) < RT_ERROR) {
      if (std::abs(a.estimated_cost - b.estimated_cost) < RT_ERROR) {
        return a.neighbor_num > b.neighbor_num;
      }
      return a.estimated_cost < b.estimated_cost;
    }
    return a.total_cost < b.total_cost;
  }

  size_t siftUp(size_t idx, const DRHeapItem& item)
  {
    DRHeapItem* const heap = _heap.data();
    uint32_t* const pos = _positions.data();
    while (idx > 0) {
      const size_t parent = (idx - 1) / 2;
      const DRHeapItem parent_item = heap[parent];
      if (!higherPriority(item, parent_item)) {
        break;
      }
      heap[idx] = parent_item;
      pos[parent_item.node_id] = static_cast<uint32_t>(idx);
      idx = parent;
    }
    heap[idx] = item;
    pos[item.node_id] = static_cast<uint32_t>(idx);
    return idx;
  }

  void siftDown(size_t idx, const DRHeapItem& item)
  {
    DRHeapItem* const heap = _heap.data();
    uint32_t* const pos = _positions.data();
    const size_t size = _heap.size();
    for (size_t left = 2 * idx + 1; left < size; left = 2 * idx + 1) {
      const size_t right = left + 1;
      size_t best = left;
      DRHeapItem best_item = heap[left];
      if (right < size && higherPriority(heap[right], best_item)) {
        best = right;
        best_item = heap[right];
      }
      if (!higherPriority(best_item, item)) {
        break;
      }
      heap[idx] = best_item;
      pos[best_item.node_id] = static_cast<uint32_t>(idx);
      idx = best;
    }
    heap[idx] = item;
    pos[item.node_id] = static_cast<uint32_t>(idx);
  }

  std::vector<DRHeapItem> _heap;
  std::vector<uint32_t> _positions;
};

class DRBoxGraph
{
  friend struct DRBoxGraphTestAccess;

 public:
  static constexpr int32_t kDx[6] = {1, -1, 0, 0, 0, 0};
  static constexpr int32_t kDy[6] = {0, 0, -1, 1, 0, 0};
  static constexpr int32_t kDz[6] = {0, 0, 0, 0, 1, -1};

  void init(std::vector<DRLayerGrid> layers, int inner_threads = 1, std::span<const uint8_t> valid_via_interface = {})
  {
    constexpr uint64_t max_dim = std::numeric_limits<int32_t>::max();
    if (layers.size() > max_dim)
      RTLOG.error(Loc::current(), "Too many DR layers!");
    _nz = static_cast<int32_t>(layers.size());
    _layers = std::move(layers);
    _interfaces.clear();
    if (_nz > 1)
      _interfaces.reserve(_nz - 1);
    _heuristic = {};
    _uniform_grid = true;
    _use_packed_xyz = _nz <= 64;
    _total_nodes = 0;
    _layer_stride = 0;
    _strides = {};
    const auto init_steps = [](const auto& coords, auto& steps) {
      steps.clear();
      for (size_t i = 1; i < coords.size(); ++i) {
        const int64_t step = int64_t{coords[i]} - coords[i - 1];
        if (step <= 0 || step > std::numeric_limits<int32_t>::max())
          RTLOG.error(Loc::current(), "Invalid DR axis step!");
        steps.push_back(static_cast<int32_t>(step));
      }
    };
    for (int32_t z = 0; z < _nz; ++z) {
      auto& grid = _layers[z];
      if (grid.x_coords.size() > max_dim || grid.y_coords.size() > max_dim)
        RTLOG.error(Loc::current(), "DR axis too large!");
      grid.nx = static_cast<int32_t>(grid.x_coords.size());
      grid.ny = static_cast<int32_t>(grid.y_coords.size());
      const uint64_t count = uint64_t(grid.nx) * grid.ny;
      if (count > max_dim || _total_nodes + count >= kInvalidDRNodeId) {
        RTLOG.error(Loc::current(), "DR box graph exceeds flat node ID or stride capacity!");
      }
      grid.base = _total_nodes;
      _total_nodes += static_cast<uint32_t>(count);
      _use_packed_xyz &= grid.nx <= 8192 && grid.ny <= 8192;
      init_steps(grid.x_coords, grid.dx_step);
      init_steps(grid.y_coords, grid.dy_step);
      grid.x_on_track.resize(grid.nx);
      grid.y_on_track.resize(grid.ny);
      grid.x_local_gcell.resize(grid.nx, -1);
      grid.y_local_gcell.resize(grid.ny, -1);
      if (z > 0) {
        _uniform_grid &= _interfaces.emplace_back(_layers[z - 1], grid).uniform;
      }
    }
    if (_uniform_grid && _nz > 0) {
      _layer_stride = _total_nodes / _nz;
      const int32_t ny = _layers.front().ny;
      _strides = {ny, -ny, -1, 1, static_cast<int32_t>(_layer_stride), -static_cast<int32_t>(_layer_stride)};
    }
    _search.assign(_total_nodes, DRNodeSearchState{});
    _routed_single_count.resize(_total_nodes);
    _fixed_many_head.clear();
    _fixed_many_pool.clear();
    _fixed_many_free = kInvalidDRNodeId;
    _routed_many_pool.clear();
    _routed_many_free = kInvalidDRNodeId;
    _search_epoch = 0;

    DRNodeEdgeState empty_edge{};
    std::fill_n(empty_edge.fixed_net, 6, kDRNoNetIdx);
    std::fill_n(empty_edge.routed_net, 6, kDRNoNetIdx);
    _edges.assign(_total_nodes, empty_edge);
    _hard_obs_mask.assign(_total_nodes, 0);
    const auto has_via
        = [&](int32_t below) { return valid_via_interface.empty() || (size_t(below) < valid_via_interface.size() && valid_via_interface[below]); };
    const auto init_layer = [&](int32_t z) {
      const auto& grid = _layers[z];
      const auto* up = z + 1 < _nz && has_via(z) ? &_interfaces[z] : nullptr;
      const auto* down = z > 0 && has_via(z - 1) ? &_interfaces[z - 1] : nullptr;
      for (int32_t x = 0; x < grid.nx; ++x) {
        const unsigned horizontal = (x + 1 < grid.nx ? 1U : 0U) | (x > 0 ? 2U : 0U);
        const bool above = up && up->up_x[x] >= 0;
        const bool below = down && down->down_x[x] >= 0;
        uint32_t id = grid.nodeId(x, 0);
        const uint32_t packed_zx = (uint32_t(z) << 26) | (uint32_t(x) << 13);
        for (int32_t y = 0; y < grid.ny; ++y) {
          auto& edge = _edges[id++];
          if (_use_packed_xyz)
            edge.packed_xyz = packed_zx | uint32_t(y);
          unsigned mask = grid.param.routing_hv ? horizontal | (y > 0 ? 4U : 0U) | (y + 1 < grid.ny ? 8U : 0U) : 0U;
          if (above && up->up_y[y] >= 0)
            mask |= 1U << 4;
          if (below && down->down_y[y] >= 0)
            mask |= 1U << 5;
          edge.neighbor_mask = static_cast<uint8_t>(mask);
          edge.neighbor_num = static_cast<uint8_t>(std::popcount(mask));
        }
      }
    };
    const int layer_threads = std::min(inner_threads, _nz);
    if (_total_nodes >= 65536 && layer_threads > 1) {
#pragma omp parallel for schedule(static) num_threads(layer_threads)
      for (int32_t z = 0; z < _nz; ++z) {
        init_layer(z);
      }
    } else {
      for (int32_t z = 0; z < _nz; ++z) {
        init_layer(z);
      }
    }
  }

  const DRViaHardObsBounds& viaHardObsBounds(int32_t below) const { return _interfaces[below].hard_obs_bounds; }
  void setViaGeometry(int32_t below, const DRViaEnclosures& enclosures, const DRViaHardObsBounds& bounds)
  {
    _interfaces[below].enclosures = enclosures;
    _interfaces[below].hard_obs_bounds = bounds;
  }

  uint32_t nextEpoch()
  {
    if (++_search_epoch == 0) {
      for (DRNodeSearchState& state : _search) {
        state.epoch = 0;
      }
      _search_epoch = 1;
    }
    return _search_epoch;
  }

  static constexpr uint8_t orientationIndex(Orientation orientation) { return static_cast<uint8_t>(orientation) - 1; }
  const DRLayerGrid& layer(int32_t z) const { return _layers[z]; }
  const DRLayerInterface& interface(int32_t below) const { return _interfaces[below]; }
  bool isUniformGrid() const { return _uniform_grid; }
  uint32_t nodeId(int32_t z, int32_t x, int32_t y) const { return layer(z).nodeId(x, y); }
  uint32_t findNodeId(int32_t z, int32_t px, int32_t py) const
  {
    if (z < 0 || z >= _nz)
      return kInvalidDRNodeId;
    const auto& grid = layer(z);
    const auto x = std::ranges::lower_bound(grid.x_coords, px);
    if (x == grid.x_coords.end() || *x != px)
      return kInvalidDRNodeId;
    const auto y = std::ranges::lower_bound(grid.y_coords, py);
    if (y == grid.y_coords.end() || *y != py)
      return kInvalidDRNodeId;
    return grid.nodeId(static_cast<int32_t>(x - grid.x_coords.begin()), static_cast<int32_t>(y - grid.y_coords.begin()));
  }
  void decodeId(uint32_t id, int32_t& z, int32_t& x, int32_t& y) const
  {
    if (_uniform_grid) {
      z = static_cast<int32_t>(id / _layer_stride);
    } else {
      z = 0;
      while (z + 1 < _nz && _layers[z + 1].base <= id)
        ++z;
    }
    const auto& grid = layer(z);
    const uint32_t planar = id - grid.base;
    x = static_cast<int32_t>(planar / uint32_t(grid.ny));
    y = static_cast<int32_t>(planar % uint32_t(grid.ny));
  }
  void decodeEdge(const DRNodeEdgeState& edge, uint32_t id, int32_t& z, int32_t& x, int32_t& y) const
  {
    if (_use_packed_xyz) {
      const uint32_t packed = edge.packed_xyz;
      z = static_cast<int32_t>(packed >> 26);
      x = static_cast<int32_t>((packed >> 13) & 0x1FFFU);
      y = static_cast<int32_t>(packed & 0x1FFFU);
    } else {
      decodeId(id, z, x, y);
    }
  }

  bool hasNeighbor(uint32_t id, uint8_t o) const { return (_edges[id].neighbor_mask & (1U << o)) != 0; }
  // The caller has already tested the orientation bit in the source mask.
  template <bool uniform_grid>
  uint32_t neighbor(uint32_t id, int32_t z, int32_t x, int32_t y, uint8_t o, int32_t& zv, int32_t& xv, int32_t& yv) const
  {
    zv = z + kDz[o];
    xv = x + kDx[o];
    yv = y + kDy[o];
    if constexpr (uniform_grid) {
      return id + static_cast<uint32_t>(_strides[o]);
    }
    if (o < 4)
      return id + kDx[o] * layer(z).ny + kDy[o];
    const auto& iface = interface(std::min(z, zv));
    if (!iface.uniform) {
      xv = o == 4 ? iface.up_x[x] : iface.down_x[x];
      yv = o == 4 ? iface.up_y[y] : iface.down_y[y];
    }
    return nodeId(zv, xv, yv);
  }
  uint32_t neighborId(uint32_t id, uint8_t o) const
  {
    if (!hasNeighbor(id, o))
      return kInvalidDRNodeId;
    if (_uniform_grid)
      return id + static_cast<uint32_t>(_strides[o]);
    int32_t z, x, y, zv, xv, yv;
    decodeEdge(_edges[id], id, z, x, y);
    return neighbor<false>(id, z, x, y, o, zv, xv, yv);
  }
  LayerCoord getCoord(uint32_t id) const
  {
    int32_t z, x, y;
    decodeId(id, z, x, y);
    return LayerCoord(xCoord(z, x), yCoord(z, y), z);
  }
  PlanarCoord getPlanarCoord(uint32_t id) const { return getCoord(id).get_planar_coord(); }

  int32_t nz() const { return _nz; }
  const DRLayerHeuristic& heuristic(double prefer, double non_prefer, double via)
  {
    _heuristic.prepare(_layers, prefer, non_prefer, via);
    return _heuristic;
  }
  uint32_t size() const { return _total_nodes; }
  int32_t xCoord(int32_t z, int32_t x) const { return layer(z).x_coords[x]; }
  int32_t yCoord(int32_t z, int32_t y) const { return layer(z).y_coords[y]; }
  bool xOnTrack(int32_t z, int32_t x) const { return layer(z).x_on_track[x] != 0; }
  bool yOnTrack(int32_t z, int32_t y) const { return layer(z).y_on_track[y] != 0; }
  bool isLayerPreferOnTrack(int32_t z, int32_t x, int32_t y) const
  {
    const DRLayerSearchParam& param = layer(z).param;
    if (param.prefer_horizontal) {
      return yOnTrack(z, y);
    }
    if (param.prefer_vertical) {
      return xOnTrack(z, x);
    }
    return xOnTrack(z, x) && yOnTrack(z, y);
  }
  bool isViaOnTrack(int32_t zu, int32_t xu, int32_t yu, int32_t zv, int32_t xv, int32_t yv) const
  {
    return isLayerPreferOnTrack(zu, xu, yu) && isLayerPreferOnTrack(zv, xv, yv);
  }
  void setCutSpacingTable(std::vector<std::vector<DRCutSpacingTarget>> table) { _cut_spacing_table = std::move(table); }
  const std::vector<DRCutSpacingTarget>& cutSpacingTargets(int32_t cut_layer_idx) const { return _cut_spacing_table[cut_layer_idx]; }
  const DRLayerSearchParam& layerParam(int32_t z) const { return layer(z).param; }
  std::vector<DRNodeEdgeState>& edges() { return _edges; }
  const std::vector<DRNodeEdgeState>& edges() const { return _edges; }
  std::vector<DRNodeSearchState>& search() { return _search; }
  const std::vector<DRNodeSearchState>& search() const { return _search; }

  const uint8_t* hardObsMask() const { return _hard_obs_mask.data(); }
  void addHardObsEdge(uint32_t id, uint8_t o) { _hard_obs_mask[id] |= 1U << o; }
  void delHardObsEdge(uint32_t id, uint8_t o) { _hard_obs_mask[id] &= ~(1U << o); }
  bool hasHardObs(uint32_t id, uint8_t o) const { return (_hard_obs_mask[id] & (1U << o)) != 0; }

  void addFixedRectNet(uint32_t id, uint8_t o, int32_t net_idx)
  {
    int32_t& net = _edges[id].fixed_net[o];
    if (net == net_idx) {
      return;
    }
    if (net == kDRNoNetIdx) {
      net = net_idx;
    } else if (net != kDRManyNetIdx) {
      if (_fixed_many_head.empty()) {
        std::array<uint32_t, 6> empty_heads;
        empty_heads.fill(kInvalidDRNodeId);
        _fixed_many_head.assign(_total_nodes, empty_heads);
      }
      _fixed_many_head[id][o] = pushManyPair(_fixed_many_pool, _fixed_many_free, {net, kInvalidDRNodeId}, {net_idx, kInvalidDRNodeId});
      net = kDRManyNetIdx;
    } else {
      uint32_t slot = _fixed_many_head[id][o];
      while (_fixed_many_pool[slot].net_idx != net_idx) {
        const uint32_t next = _fixed_many_pool[slot].next;
        if (next == kInvalidDRNodeId) {
          const uint32_t appended = pushManyNode(_fixed_many_pool, _fixed_many_free, {net_idx, kInvalidDRNodeId});
          _fixed_many_pool[slot].next = appended;
          return;
        }
        slot = next;
      }
    }
  }
  void delFixedRectNet(uint32_t id, uint8_t o, int32_t net_idx)
  {
    int32_t& net = _edges[id].fixed_net[o];
    if (net == net_idx) {
      net = kDRNoNetIdx;
      return;
    }
    if (net == kDRManyNetIdx) {
      uint32_t& head = _fixed_many_head[id][o];
      for (uint32_t* link = &head; *link != kInvalidDRNodeId; link = &_fixed_many_pool[*link].next) {
        auto& member = _fixed_many_pool[*link];
        if (member.net_idx != net_idx) {
          continue;
        }
        uint32_t* tail_link = link;
        while (_fixed_many_pool[*tail_link].next != kInvalidDRNodeId) {
          tail_link = &_fixed_many_pool[*tail_link].next;
        }
        const uint32_t tail = *tail_link;
        member.net_idx = _fixed_many_pool[tail].net_idx;
        *tail_link = kInvalidDRNodeId;
        recycleManyNode(_fixed_many_pool, _fixed_many_free, tail);
        if (_fixed_many_pool[head].next == kInvalidDRNodeId) {
          net = _fixed_many_pool[head].net_idx;
          recycleManyNode(_fixed_many_pool, _fixed_many_free, head);
          head = kInvalidDRNodeId;
        }
        return;
      }
    }
  }
  bool hasFixedRectOrient(uint32_t id, uint8_t o) const { return _edges[id].fixed_net[o] != kDRNoNetIdx; }

  void addRoutedRectNet(uint32_t id, uint8_t o, int32_t net_idx)
  {
    int32_t& net = _edges[id].routed_net[o];
    int32_t& count = _routed_single_count[id][o];
    if (net == net_idx) {
      ++count;
    } else if (net == kDRNoNetIdx) {
      net = net_idx;
      count = 1;
    } else if (net != kDRManyNetIdx) {
      const uint32_t head = pushManyPair(_routed_many_pool, _routed_many_free, {net, count, kInvalidDRNodeId}, {net_idx, 1, kInvalidDRNodeId});
      count = std::bit_cast<int32_t>(head);
      net = kDRManyNetIdx;
    } else {
      const uint32_t head = std::bit_cast<uint32_t>(count);
      for (uint32_t slot = head; slot != kInvalidDRNodeId; slot = _routed_many_pool[slot].next) {
        if (_routed_many_pool[slot].net_idx == net_idx) {
          ++_routed_many_pool[slot].count;
          return;
        }
      }
      count = std::bit_cast<int32_t>(pushManyNode(_routed_many_pool, _routed_many_free, {net_idx, 1, head}));
    }
  }
  void delRoutedRectNet(uint32_t id, uint8_t o, int32_t net_idx)
  {
    int32_t& net = _edges[id].routed_net[o];
    int32_t& count = _routed_single_count[id][o];
    if (net == net_idx) {
      if (--count == 0) {
        net = kDRNoNetIdx;
      }
      return;
    }
    if (net == kDRManyNetIdx) {
      uint32_t head = std::bit_cast<uint32_t>(count);
      for (uint32_t* link = &head; *link != kInvalidDRNodeId; link = &_routed_many_pool[*link].next) {
        const uint32_t slot = *link;
        auto& member = _routed_many_pool[slot];
        if (member.net_idx != net_idx) {
          continue;
        }
        if (--member.count == 0) {
          *link = member.next;
          recycleManyNode(_routed_many_pool, _routed_many_free, slot);
          const auto& remaining = _routed_many_pool[head];
          if (remaining.next == kInvalidDRNodeId) {
            net = remaining.net_idx;
            count = remaining.count;
            recycleManyNode(_routed_many_pool, _routed_many_free, head);
          } else {
            count = std::bit_cast<int32_t>(head);
          }
        }
        return;
      }
    }
    RTLOG.error(Loc::current(), "Missing routed DR node contribution for net ", net_idx, " orientation ", static_cast<int32_t>(o) + 1);
  }

  void addViolationNumber(uint32_t id, uint8_t o)
  {
    uint8_t& count = _edges[id].violation_cnt[o];
    if (count < std::numeric_limits<uint8_t>::max()) {
      ++count;
    }
  }
  int32_t getViolationNumber(uint32_t id, uint8_t o) const { return _edges[id].violation_cnt[o]; }
  bool hasViolation(uint32_t id) const
  {
    return std::ranges::any_of(_edges[id].violation_cnt, [](uint8_t count) { return count != 0; });
  }
  DRNode::OrientNetList getOrientFixedRectList(uint32_t id) const
  {
    DRNode::OrientNetList result;
    for (uint8_t o = 0; o < 6; ++o) {
      const Orientation orientation = DRNode::kOrientationList[o];
      const int32_t net = _edges[id].fixed_net[o];
      if (net == kDRManyNetIdx) {
        for (uint32_t slot = _fixed_many_head[id][o]; slot != kInvalidDRNodeId; slot = _fixed_many_pool[slot].next) {
          result.emplace_back(orientation, _fixed_many_pool[slot].net_idx);
        }
      } else if (net != kDRNoNetIdx) {
        result.emplace_back(orientation, net);
      }
    }
    return result;
  }
  DRNode::OrientNetList getOrientRoutedRectList(uint32_t id) const
  {
    DRNode::OrientNetList result;
    for (uint8_t o = 0; o < 6; ++o) {
      const Orientation orientation = DRNode::kOrientationList[o];
      const int32_t net = _edges[id].routed_net[o];
      if (net == kDRManyNetIdx) {
        for (uint32_t slot = std::bit_cast<uint32_t>(_routed_single_count[id][o]); slot != kInvalidDRNodeId; slot = _routed_many_pool[slot].next) {
          result.emplace_back(orientation, _routed_many_pool[slot].net_idx);
        }
      } else if (net != kDRNoNetIdx) {
        result.emplace_back(orientation, net);
      }
    }
    return result;
  }
  DRNodeState getNodeState(uint32_t id) const
  {
    const DRNodeSearchState& state = _search[id];
    return state.epoch == _search_epoch ? static_cast<DRNodeState>(state.state_pdir & 0x3U) : DRNodeState::kNone;
  }

  void release() { *this = DRBoxGraph{}; }

 private:
  struct RoutedManyNode
  {
    int32_t net_idx;
    int32_t count;
    uint32_t next;
  };
  struct FixedManyNode
  {
    int32_t net_idx;
    uint32_t next;
  };

  template <typename Node>
  static uint32_t pushManyNode(std::vector<Node>& pool, uint32_t& free, Node node)
  {
    if (free != kInvalidDRNodeId) {
      const uint32_t slot = free;
      free = pool[slot].next;
      pool[slot] = node;
      return slot;
    }
    if (pool.size() == kInvalidDRNodeId) {
      RTLOG.error(Loc::current(), "DR box graph exceeds many-net pool capacity!");
    }
    const uint32_t slot = static_cast<uint32_t>(pool.size());
    pool.push_back(node);
    return slot;
  }

  template <typename Node>
  static void recycleManyNode(std::vector<Node>& pool, uint32_t& free, uint32_t slot)
  {
    pool[slot].next = free;
    free = slot;
  }

  template <typename Node>
  static uint32_t pushManyPair(std::vector<Node>& pool, uint32_t& free, Node first, Node second)
  {
    const uint32_t tail = pushManyNode(pool, free, second);
    first.next = tail;
    try {
      return pushManyNode(pool, free, first);
    } catch (...) {
      recycleManyNode(pool, free, tail);
      throw;
    }
  }

  int32_t _nz = 0;
  DRLayerHeuristic _heuristic;
  bool _uniform_grid = true;
  uint32_t _layer_stride = 0;
  uint32_t _total_nodes = 0;
  uint32_t _search_epoch = 0;
  bool _use_packed_xyz = false;
  std::array<int32_t, 6> _strides{};
  std::vector<DRLayerGrid> _layers;
  std::vector<DRLayerInterface> _interfaces;
  std::vector<std::vector<DRCutSpacingTarget>> _cut_spacing_table;
  std::vector<DRNodeEdgeState> _edges;
  // Bits 0..3: planar edges (E/W/S/N); bits 4..5: via edges (kAbove/kBelow).
  std::vector<uint8_t> _hard_obs_mask;
  std::vector<DRNodeSearchState> _search;
  // Routed counts hold the pool head bits while the edge is in the many-net state.
  std::vector<std::array<int32_t, 6>> _routed_single_count;
  std::vector<RoutedManyNode> _routed_many_pool;
  uint32_t _routed_many_free = kInvalidDRNodeId;
  std::vector<std::array<uint32_t, 6>> _fixed_many_head;
  std::vector<FixedManyNode> _fixed_many_pool;
  uint32_t _fixed_many_free = kInvalidDRNodeId;
};

}

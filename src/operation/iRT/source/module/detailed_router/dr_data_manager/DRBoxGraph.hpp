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
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <span>
#include <utility>
#include <vector>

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
  int32_t enlarged_x_size = 0;
  int32_t enlarged_y_size = 0;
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

inline void pruneCutSpacingTargets(std::vector<DRCutSpacingTarget>& targets)
{
  for (size_t i = 0; i < targets.size();) {
    const auto& target = targets[i];
    bool dominated = false;
    for (size_t j = 0; j < targets.size(); ++j) {
      const auto& other = targets[j];
      if (target.below_routing_layer_idx == other.below_routing_layer_idx && target.above_routing_layer_idx == other.above_routing_layer_idx
          && target.enlarged_x_size <= other.enlarged_x_size && target.enlarged_y_size <= other.enlarged_y_size
          && (j < i || target.enlarged_x_size < other.enlarged_x_size || target.enlarged_y_size < other.enlarged_y_size)) {
        dominated = true;
        break;
      }
    }
    if (dominated) {
      targets.erase(targets.begin() + i);
    } else {
      ++i;
    }
  }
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

  void init(std::vector<int32_t> x_coords, std::vector<int32_t> y_coords, std::vector<int16_t> x_local_gcell, std::vector<int16_t> y_local_gcell,
            std::vector<uint8_t> layer_x_on_track, std::vector<uint8_t> layer_y_on_track, std::vector<DRLayerSearchParam> layer_params, int inner_threads = 1)
  {
    constexpr uint64_t max_dim = std::numeric_limits<int32_t>::max();
    if (x_coords.size() > max_dim || y_coords.size() > max_dim || layer_params.size() > max_dim) {
      RTLOG.error(Loc::current(), "DR box graph dimension exceeds int32_t capacity!");
    }
    const uint64_t layer_stride = static_cast<uint64_t>(x_coords.size()) * y_coords.size();
    if (layer_stride > max_dim || layer_stride * layer_params.size() >= kInvalidDRNodeId) {
      RTLOG.error(Loc::current(), "DR box graph exceeds flat node ID or stride capacity!");
    }

    _nx = static_cast<int32_t>(x_coords.size());
    _ny = static_cast<int32_t>(y_coords.size());
    _nz = static_cast<int32_t>(layer_params.size());
    _use_packed_xyz = _nz <= 64 && _nx <= 8192 && _ny <= 8192;
    _layer_stride = static_cast<uint32_t>(layer_stride);
    _total_nodes = _layer_stride * static_cast<uint32_t>(_nz);
    _strides = {_ny, -_ny, -1, 1, static_cast<int32_t>(_layer_stride), -static_cast<int32_t>(_layer_stride)};
    _x_coords = std::move(x_coords);
    _y_coords = std::move(y_coords);
    const auto init_steps = [](const std::vector<int32_t>& coords, std::vector<int32_t>& steps) {
      steps.clear();
      if (!coords.empty()) {
        steps.reserve(coords.size() - 1);
        for (size_t i = 1; i < coords.size(); ++i) {
          steps.push_back(coords[i] - coords[i - 1]);
        }
      }
    };
    init_steps(_x_coords, _dx_step);
    init_steps(_y_coords, _dy_step);
    _x_local_gcell = std::move(x_local_gcell);
    _y_local_gcell = std::move(y_local_gcell);
    _layer_x_on_track = std::move(layer_x_on_track);
    _layer_y_on_track = std::move(layer_y_on_track);
    _layer_params = std::move(layer_params);
    _layer_enclosure_half_span.clear();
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
    const auto init_layer = [&](int32_t z) {
      const bool planar = _layer_params[z].routing_hv;
      const unsigned interior_mask = (planar ? 0xFU : 0U) | (z + 1 < _nz ? 1U << 4 : 0U) | (z > 0 ? 1U << 5 : 0U);
      const int interior_num = std::popcount(interior_mask);
      for (int32_t x = 0; x < _nx; ++x) {
        const bool no_east = x == _nx - 1;
        const bool no_west = x == 0;
        const unsigned row_mask = interior_mask & ~((static_cast<unsigned>(no_east) << 0) | (static_cast<unsigned>(no_west) << 1));
        const int row_num = interior_num - (planar ? no_east + no_west : 0);
        uint32_t id = nodeId(z, x, 0);
        const uint32_t packed_zx = (static_cast<uint32_t>(z) << 26) | (static_cast<uint32_t>(x) << 13);
        for (int32_t y = 0; y < _ny; ++y) {
          DRNodeEdgeState& edge = _edges[id++];
          if (_use_packed_xyz) {
            edge.packed_xyz = packed_zx | static_cast<uint32_t>(y);
          }
          const bool no_south = y == 0;
          const bool no_north = y == _ny - 1;
          edge.neighbor_mask = static_cast<uint8_t>(row_mask & ~((static_cast<unsigned>(no_south) << 2) | (static_cast<unsigned>(no_north) << 3)));
          edge.neighbor_num = static_cast<uint8_t>(row_num - (planar ? no_south + no_north : 0));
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

  std::vector<std::pair<int32_t, int32_t>>& layerEnclosureHalfSpans() { return _layer_enclosure_half_span; }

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
  uint32_t nodeId(int32_t z, int32_t x, int32_t y) const
  {
    return static_cast<uint32_t>(z) * _layer_stride + static_cast<uint32_t>(x) * static_cast<uint32_t>(_ny) + static_cast<uint32_t>(y);
  }
  void decodeId(uint32_t id, int32_t& z, int32_t& x, int32_t& y) const
  {
    z = static_cast<int32_t>(id / _layer_stride);
    const uint32_t planar_id = id - static_cast<uint32_t>(z) * _layer_stride;
    x = static_cast<int32_t>(planar_id / static_cast<uint32_t>(_ny));
    y = static_cast<int32_t>(planar_id - static_cast<uint32_t>(x) * static_cast<uint32_t>(_ny));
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
  uint32_t neighborId(uint32_t id, uint8_t o) const
  {
    // Unsigned arithmetic supports node IDs above INT32_MAX.
    return hasNeighbor(id, o) ? id + static_cast<uint32_t>(_strides[o]) : kInvalidDRNodeId;
  }
  LayerCoord getCoord(uint32_t id) const
  {
    int32_t z;
    int32_t x;
    int32_t y;
    decodeId(id, z, x, y);
    return LayerCoord(_x_coords[x], _y_coords[y], z);
  }
  PlanarCoord getPlanarCoord(uint32_t id) const
  {
    const uint32_t planar_id = id % _layer_stride;
    return PlanarCoord(_x_coords[planar_id / static_cast<uint32_t>(_ny)], _y_coords[planar_id % static_cast<uint32_t>(_ny)]);
  }

  int32_t nx() const { return _nx; }
  int32_t ny() const { return _ny; }
  int32_t nz() const { return _nz; }
  uint32_t size() const { return _total_nodes; }
  int32_t xCoord(int32_t x) const { return _x_coords[x]; }
  int32_t yCoord(int32_t y) const { return _y_coords[y]; }
  const std::vector<int32_t>& xCoords() const { return _x_coords; }
  const std::vector<int32_t>& yCoords() const { return _y_coords; }
  const std::vector<int32_t>& dxSteps() const { return _dx_step; }
  const std::vector<int32_t>& dySteps() const { return _dy_step; }
  PlanarRect getTrackGrid(const PlanarRect& rect) const { return Utility::getTrackGrid(rect, _x_coords, _y_coords); }
  int16_t xLocalGCell(int32_t x) const { return _x_local_gcell[x]; }
  int16_t yLocalGCell(int32_t y) const { return _y_local_gcell[y]; }
  bool xOnTrack(int32_t z, int32_t x) const { return _layer_x_on_track[static_cast<size_t>(z) * _nx + x] != 0; }
  bool yOnTrack(int32_t z, int32_t y) const { return _layer_y_on_track[static_cast<size_t>(z) * _ny + y] != 0; }
  bool isLayerPreferOnTrack(int32_t z, int32_t x, int32_t y) const
  {
    const DRLayerSearchParam& param = _layer_params[z];
    if (param.prefer_horizontal) {
      return yOnTrack(z, y);
    }
    if (param.prefer_vertical) {
      return xOnTrack(z, x);
    }
    return xOnTrack(z, x) && yOnTrack(z, y);
  }
  bool isViaOnTrack(int32_t zu, int32_t zv, int32_t x, int32_t y) const
  {
    return isLayerPreferOnTrack(zu, x, y) && isLayerPreferOnTrack(zv, x, y);
  }
  const std::array<int32_t, 6>& strides() const { return _strides; }
  void setCutSpacingTable(std::vector<std::vector<DRCutSpacingTarget>> table) { _cut_spacing_table = std::move(table); }
  const std::vector<DRCutSpacingTarget>& cutSpacingTargets(int32_t cut_layer_idx) const { return _cut_spacing_table[cut_layer_idx]; }
  const DRLayerSearchParam& layerParam(int32_t z) const { return _layer_params[z]; }
  std::vector<DRNodeEdgeState>& edges() { return _edges; }
  const std::vector<DRNodeEdgeState>& edges() const { return _edges; }
  std::vector<DRNodeSearchState>& search() { return _search; }
  const std::vector<DRNodeSearchState>& search() const { return _search; }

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
  int32_t _nx = 0;
  int32_t _ny = 0;
  uint32_t _layer_stride = 0;
  uint32_t _total_nodes = 0;
  uint32_t _search_epoch = 0;
  bool _use_packed_xyz = false;
  std::array<int32_t, 6> _strides{};
  std::vector<int32_t> _x_coords;
  std::vector<int32_t> _y_coords;
  std::vector<int32_t> _dx_step;
  std::vector<int32_t> _dy_step;
  std::vector<int16_t> _x_local_gcell;
  std::vector<int16_t> _y_local_gcell;
  std::vector<uint8_t> _layer_x_on_track;
  std::vector<uint8_t> _layer_y_on_track;
  std::vector<DRLayerSearchParam> _layer_params;
  std::vector<std::pair<int32_t, int32_t>> _layer_enclosure_half_span;
  std::vector<std::vector<DRCutSpacingTarget>> _cut_spacing_table;
  std::vector<DRNodeEdgeState> _edges;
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

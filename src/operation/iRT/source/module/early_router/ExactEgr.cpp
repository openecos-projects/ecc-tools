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
#include "ExactEgr.hpp"

#include <omp.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <numeric>
#include <queue>
#include <stdexcept>
#include <tuple>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#include "../global_router/GRParams.hpp"
#include "FixedRouting.h"
#include "flute.h"
#include "idm.h"

namespace irt {

// Keep default cost constants aligned with GRParams.
static_assert(ExactEgrConfig::kDefaultUnitWireCost == GRParams::kDefaultUnitWireCost);
static_assert(ExactEgrConfig::kDefaultCostWeight == GRParams::kDefaultInitialCostWeight);
static_assert(ExactEgrConfig::kDefaultCongestionHotspotRatio == GRParams::kDefaultCongestionHotspotRatio);
static_assert(ExactEgrConfig::kDefaultViaBaseCost == GRParams::kDefaultViaBaseCost);
static_assert(static_cast<double>(ExactEgrConfig::kDefaultViaDemandUnits) / static_cast<double>(kExactEgrTrackUnit) == GRParams::kDefaultViaDemand);
static_assert(ExactEgrConfig::kDefaultLayerBalanceWeight == GRParams::kDefaultLayerBalanceWeight);
static_assert(ExactEgrConfig::kDefaultLayerBalanceStartUtil == GRParams::kDefaultLayerBalanceStartUtil);
static_assert(ExactEgrConfig::kDefaultLayerBalanceFullUtil == GRParams::kDefaultLayerBalanceFullUtil);
static_assert(ExactEgrConfig::kDefaultClockLayerBalanceWeight == GRParams::kDefaultClockLayerBalanceWeight);
static_assert(ExactEgrConfig::kDefaultClockUpperTargetUtil == GRParams::kDefaultClockUpperTargetUtil);
static_assert(ExactEgrConfig::kDefaultClockBalanceMinGcells == GRParams::kDefaultClockBalanceMinGcells);

namespace {

constexpr uint8_t kEdgeHardMacroBlocked = 1u << 0;
constexpr uint8_t kEdgeMacroPinExempt = 1u << 1;
constexpr double kInfCost = 1e15;
constexpr double kHardBlockCost = 1e7;

inline int32_t clampInt(int32_t v, int32_t lo, int32_t hi)
{
  return v < lo ? lo : (v > hi ? hi : v);
}

int32_t coordToGCell(const std::vector<int32_t>& edges, int32_t coord)
{
  const int32_t n = static_cast<int32_t>(edges.size()) - 1;
  if (n <= 1 || coord <= edges.front()) {
    return 0;
  }
  if (coord >= edges.back()) {
    return n - 1;
  }
  const auto it = std::upper_bound(edges.begin(), edges.end(), coord);
  return clampInt(static_cast<int32_t>(it - edges.begin()) - 1, 0, n - 1);
}

std::vector<int32_t> buildAxisEdges(int32_t die_lo, int32_t die_hi, int32_t anchor, int32_t step)
{
  if (die_hi <= die_lo || step <= 0) {
    throw std::invalid_argument("ExactEgr: invalid die bounds or GCell step");
  }
  anchor = clampInt(anchor, die_lo, die_hi);
  std::vector<int32_t> left_pts;
  for (int64_t x = anchor; x > die_lo; x -= step) {
    left_pts.push_back(static_cast<int32_t>(x));
  }
  std::reverse(left_pts.begin(), left_pts.end());

  std::vector<int32_t> edges;
  edges.reserve(left_pts.size() + static_cast<size_t>((die_hi - anchor) / step) + 4);
  edges.push_back(die_lo);
  for (int32_t x : left_pts) {
    if (x > edges.back() && x < die_hi) {
      edges.push_back(x);
    }
  }
  for (int64_t x = static_cast<int64_t>(anchor) + step; x < die_hi; x += step) {
    if (x > edges.back()) {
      edges.push_back(static_cast<int32_t>(x));
    }
  }
  if (edges.back() < die_hi) {
    edges.push_back(die_hi);
  }
  // Merge thin edge slivers (< 0.5 * step) into neighboring GCells.
  const int32_t min_sliver = step / 2;
  if (edges.size() >= 3 && (edges[1] - edges[0]) < min_sliver) {
    edges.erase(edges.begin() + 1);
  }
  if (edges.size() >= 3 && (edges.back() - edges[edges.size() - 2]) < min_sliver) {
    edges.erase(edges.end() - 2);
  }
  if (edges.size() < 2) {
    edges = {die_lo, die_hi};
  }
  return edges;
}

std::vector<int32_t> collectLayerTracks(const ExactEgrLayerSpec& layer, int32_t perp_lo, int32_t perp_hi)
{
  std::vector<int32_t> tracks;
  for (const auto& tg : layer.track_grids) {
    if (tg.horizontal != layer.horizontal || tg.pitch <= 0 || tg.count <= 0) {
      continue;
    }
    tracks.reserve(tracks.size() + static_cast<size_t>(tg.count));
    for (int32_t i = 0; i < tg.count; ++i) {
      const int64_t coord = static_cast<int64_t>(tg.start) + static_cast<int64_t>(i) * tg.pitch;
      if (coord >= perp_lo && coord <= perp_hi) {
        tracks.push_back(static_cast<int32_t>(coord));
      }
    }
  }
  if (tracks.empty() && layer.pitch > 0) {
    const int64_t pitch = layer.pitch;
    int64_t start = layer.track_offset;
    if (start < perp_lo) {
      start += ((perp_lo - start + pitch - 1) / pitch) * pitch;
    } else if (start > perp_lo) {
      start -= ((start - perp_lo) / pitch) * pitch;
      if (start < perp_lo) {
        start += pitch;
      }
    }
    const int64_t est = (perp_hi - start) / pitch + 2;
    if (est > 0 && est < 10000000) {
      tracks.reserve(static_cast<size_t>(est));
    }
    for (int64_t coord = start; coord <= perp_hi; coord += pitch) {
      tracks.push_back(static_cast<int32_t>(coord));
    }
  }
  std::sort(tracks.begin(), tracks.end());
  tracks.erase(std::unique(tracks.begin(), tracks.end()), tracks.end());
  return tracks;
}

struct Dsu
{
  std::vector<int32_t> parent;
  std::vector<uint8_t> rank;
  Dsu() = default;
  explicit Dsu(int32_t n) { reset(n); }
  void reset(int32_t n)
  {
    parent.resize(static_cast<size_t>(n));
    rank.assign(static_cast<size_t>(n), 0);
    std::iota(parent.begin(), parent.end(), 0);
  }
  int32_t find(int32_t x)
  {
    while (parent[x] != x) {
      parent[x] = parent[parent[x]];
      x = parent[x];
    }
    return x;
  }
  bool unite(int32_t a, int32_t b)
  {
    a = find(a);
    b = find(b);
    if (a == b) {
      return false;
    }
    if (rank[a] < rank[b]) {
      std::swap(a, b);
    }
    parent[b] = a;
    if (rank[a] == rank[b]) {
      ++rank[a];
    }
    return true;
  }
};

// Build an exact L1 MST in O(K log K) via four planar octant sweeps and Kruskal.
void buildExactL1Mst(const std::vector<std::pair<int32_t, int32_t>>& pts, std::vector<std::pair<int32_t, int32_t>>& out_edges)
{
  out_edges.clear();
  const int32_t k = static_cast<int32_t>(pts.size());
  if (k <= 1) {
    return;
  }
  if (k == 2) {
    out_edges.emplace_back(0, 1);
    return;
  }

  struct MstEdge2D
  {
    int32_t u = 0;
    int32_t v = 0;
    int64_t weight = 0;
  };
  std::vector<MstEdge2D> candidates;
  candidates.reserve(static_cast<size_t>(k) * 4);

  std::vector<int32_t> order(static_cast<size_t>(k));
  std::vector<int64_t> tx(static_cast<size_t>(k));
  std::vector<int64_t> ty(static_cast<size_t>(k));
  std::vector<int64_t> comp_y(static_cast<size_t>(k));
  std::vector<int32_t> y_rank(static_cast<size_t>(k));

  struct BitNode
  {
    int64_t best_val = std::numeric_limits<int64_t>::max();
    int32_t idx = -1;
  };
  std::vector<BitNode> bit;

  // Four planar transforms cover all 8 octants (each undirected sweep covers octant r and r+4).
  for (int32_t rot = 0; rot < 4; ++rot) {
    comp_y.resize(static_cast<size_t>(k));
    for (int32_t i = 0; i < k; ++i) {
      const int64_t x = pts[i].first;
      const int64_t y = pts[i].second;
      switch (rot) {
        case 0:
          tx[i] = x;
          ty[i] = y;
          break;
        case 1:
          tx[i] = y;
          ty[i] = x;
          break;
        case 2:
          tx[i] = -x;
          ty[i] = y;
          break;
        default:
          tx[i] = y;
          ty[i] = -x;
          break;
      }
      comp_y[i] = ty[i];
      order[i] = i;
    }
    std::sort(comp_y.begin(), comp_y.end());
    comp_y.erase(std::unique(comp_y.begin(), comp_y.end()), comp_y.end());
    const int32_t m = static_cast<int32_t>(comp_y.size());
    for (int32_t i = 0; i < k; ++i) {
      y_rank[i] = static_cast<int32_t>(std::lower_bound(comp_y.begin(), comp_y.end(), ty[i]) - comp_y.begin()) + 1;
    }

    // Octant Q1: qx - qy >= px - py and qy >= py, minimize qx + qy.
    std::sort(order.begin(), order.end(), [&](int32_t a, int32_t b) {
      const int64_t da = tx[a] - ty[a];
      const int64_t db = tx[b] - ty[b];
      if (da != db) {
        return da > db;
      }
      if (ty[a] != ty[b]) {
        return ty[a] > ty[b];
      }
      return a > b;
    });

    bit.assign(static_cast<size_t>(m) + 1, BitNode{});
    // Suffix minimum on [rank..m] implemented via reversed Fenwick tree index (m - rank + 1).
    for (int32_t idx : order) {
      const int32_t rev_r = m - y_rank[idx] + 1;
      int64_t best_val = std::numeric_limits<int64_t>::max();
      int32_t best_j = -1;
      for (int32_t p = rev_r; p > 0; p -= (p & -p)) {
        const auto& node = bit[p];
        if (node.idx >= 0 && (node.best_val < best_val || (node.best_val == best_val && node.idx < best_j))) {
          best_val = node.best_val;
          best_j = node.idx;
        }
      }
      if (best_j >= 0) {
        const int32_t u = std::min(idx, best_j);
        const int32_t v = std::max(idx, best_j);
        const int64_t w = std::abs(static_cast<int64_t>(pts[u].first) - pts[v].first) + std::abs(static_cast<int64_t>(pts[u].second) - pts[v].second);
        candidates.push_back({u, v, w});
      }
      const int64_t sum_val = tx[idx] + ty[idx];
      for (int32_t p = rev_r; p <= m; p += (p & -p)) {
        auto& node = bit[p];
        if (node.idx < 0 || sum_val < node.best_val || (sum_val == node.best_val && idx < node.idx)) {
          node.best_val = sum_val;
          node.idx = idx;
        }
      }
    }
  }

  std::sort(candidates.begin(), candidates.end(), [](const MstEdge2D& a, const MstEdge2D& b) {
    if (a.weight != b.weight) {
      return a.weight < b.weight;
    }
    if (a.u != b.u) {
      return a.u < b.u;
    }
    return a.v < b.v;
  });

  Dsu dsu(k);
  out_edges.reserve(static_cast<size_t>(k) - 1);
  for (const auto& e : candidates) {
    if (dsu.unite(e.u, e.v)) {
      out_edges.emplace_back(e.u, e.v);
      if (static_cast<int32_t>(out_edges.size()) == k - 1) {
        break;
      }
    }
  }
}

inline double computeCongestionCost(double usable_tracks, double usage_tracks, double demand_tracks, double hotspot_ratio)
{
  const double total = usage_tracks + demand_tracks;
  if (usable_tracks <= 1e-6 || total > usable_tracks) {
    const double ovfl = std::min(24.0, total - std::max(usable_tracks, 0.0) + 1.0);
    const double ovfl2 = ovfl * ovfl;
    return ovfl2 * ovfl2 * ovfl2;
  }
  const double u = total / usable_tracks;
  const double u2 = u * u;
  double cost = u2 * u2;
  if (u >= hotspot_ratio) {
    const double hr = (u - hotspot_ratio) / std::max(1e-6, 1.0 - hotspot_ratio);
    cost += 2.0 * hr * hr;
  }
  return cost;
}

struct ExactGrid3D
{
  int32_t bottom_active_pitch_dbu = 0;
  int64_t max_jog_dbu = 0;
  ExactEgrGridInfo info;
  std::vector<int32_t> x_centers;
  std::vector<int32_t> y_centers;
  int32_t num_active_layers = 0;
  std::vector<bool> active_horizontal;
  std::vector<uint32_t> layer_edge_offset;  // Size num_active_layers + 1
  std::vector<int32_t> layer_dim_x;         // H: nx - 1, V: nx
  std::vector<int32_t> layer_dim_y;         // H: ny,     V: ny - 1

  // Flat 1D edge arrays in kExactEgrTrackUnit units.
  std::vector<uint16_t> raw_supply;
  std::vector<uint16_t> static_blocked;
  std::vector<uint16_t> cell_blocked;
  std::vector<int16_t> usage;
  std::vector<uint8_t> edge_flags;

  std::vector<int32_t> active_h_layers;
  std::vector<int32_t> active_v_layers;

  // Optional O(1) macro-escape lookup tables allocated when hard macro walls exist.
  bool has_hard_macro = false;
  std::vector<int16_t> v_open_left;
  std::vector<int16_t> v_open_right;
  std::vector<int16_t> h_open_down;
  std::vector<int16_t> h_open_up;

  inline uint32_t edgeCount() const { return layer_edge_offset.empty() ? 0u : layer_edge_offset.back(); }

  inline bool hasEdge(int32_t active_layer, int32_t x, int32_t y) const
  {
    if (active_layer < 0 || active_layer >= num_active_layers) {
      return false;
    }
    return x >= 0 && x < layer_dim_x[active_layer] && y >= 0 && y < layer_dim_y[active_layer];
  }

  inline uint32_t edgeIdx(int32_t active_layer, int32_t x, int32_t y) const
  {
    if (active_horizontal[active_layer]) {
      return layer_edge_offset[active_layer] + static_cast<uint32_t>(y) * static_cast<uint32_t>(layer_dim_x[active_layer]) + static_cast<uint32_t>(x);
    }
    return layer_edge_offset[active_layer] + static_cast<uint32_t>(x) * static_cast<uint32_t>(layer_dim_y[active_layer]) + static_cast<uint32_t>(y);
  }

  inline int32_t usableUnits(uint32_t idx) const
  {
    const int32_t raw = static_cast<int32_t>(raw_supply[idx]);
    const int32_t blocked = static_cast<int32_t>(static_blocked[idx]) + static_cast<int32_t>(cell_blocked[idx]);
    return raw > blocked ? (raw - blocked) : 0;
  }
};

struct SelfUsageDelta
{
  // Sorted (edge_idx, delta_units) entries for read-only trial self-ripup compensation.
  std::vector<std::pair<uint32_t, int16_t>> entries;

  int32_t deltaFor(uint32_t edge_idx) const
  {
    if (entries.empty()) {
      return 0;
    }
    auto it = std::lower_bound(entries.begin(), entries.end(), std::make_pair(edge_idx, int16_t{INT16_MIN}));
    if (it != entries.end() && it->first == edge_idx) {
      return it->second;
    }
    return 0;
  }
};

template <typename Fn>
void visitRouteUsage(const ExactGrid3D& grid, const ExactEgrGridSeg* segs, int32_t num_segs, const ExactEgrGridVia* vias, int32_t num_vias,
                     int16_t wire_demand_units, int16_t via_demand_units, Fn&& fn)
{
  auto emit = [&](uint32_t idx, int16_t units, bool horiz, int32_t ex, int32_t ey) {
    if constexpr (std::is_invocable_v<Fn, uint32_t, int16_t>) {
      fn(idx, units);
    } else {
      fn(idx, units, horiz, ex, ey);
    }
  };
  if (wire_demand_units > 0) {
    for (int32_t i = 0; i < num_segs; ++i) {
      const auto& s = segs[i];
      if (s.active_layer < 0 || s.active_layer >= grid.num_active_layers) {
        continue;
      }
      if (s.is_horizontal) {
        const int32_t x_lo = std::min<int32_t>(s.gx1, s.gx2);
        const int32_t x_hi = std::max<int32_t>(s.gx1, s.gx2);
        const int32_t gy = static_cast<int32_t>(s.gy1);
        for (int32_t x = x_lo; x < x_hi; ++x) {
          if (grid.hasEdge(s.active_layer, x, gy)) {
            emit(grid.edgeIdx(s.active_layer, x, gy), wire_demand_units, true, x, gy);
          }
        }
      } else {
        const int32_t y_lo = std::min<int32_t>(s.gy1, s.gy2);
        const int32_t y_hi = std::max<int32_t>(s.gy1, s.gy2);
        const int32_t gx = static_cast<int32_t>(s.gx1);
        for (int32_t y = y_lo; y < y_hi; ++y) {
          if (grid.hasEdge(s.active_layer, gx, y)) {
            emit(grid.edgeIdx(s.active_layer, gx, y), wire_demand_units, false, gx, y);
          }
        }
      }
    }
  }
  if (via_demand_units > 0) {
    for (int32_t i = 0; i < num_vias; ++i) {
      const auto& v = vias[i];
      const int32_t gx = static_cast<int32_t>(v.gx);
      const int32_t gy = static_cast<int32_t>(v.gy);
      const int32_t a = static_cast<int32_t>(v.active_layer);
      if (a < 0 || a >= grid.num_active_layers) {
        continue;
      }
      if (grid.active_horizontal[a]) {
        // Charge incident preferred-direction edge on pass-through layer only.
        if (grid.hasEdge(a, gx, gy)) {
          emit(grid.edgeIdx(a, gx, gy), via_demand_units, true, gx, gy);
        } else if (grid.hasEdge(a, gx - 1, gy)) {
          emit(grid.edgeIdx(a, gx - 1, gy), via_demand_units, true, gx - 1, gy);
        }
      } else {
        if (grid.hasEdge(a, gx, gy)) {
          emit(grid.edgeIdx(a, gx, gy), via_demand_units, false, gx, gy);
        } else if (grid.hasEdge(a, gx, gy - 1)) {
          emit(grid.edgeIdx(a, gx, gy - 1), via_demand_units, false, gx, gy - 1);
        }
      }
    }
  }
}

struct ArenaPin
{
  uint32_t name_off = 0;
  uint16_t name_len = 0;
  int16_t gx = 0;
  int16_t gy = 0;
  int8_t physical_layer = 0;
  int8_t access_layer = 0;
  uint8_t is_driver = 0;
  uint8_t pad = 0;
  int32_t x_dbu = 0;
  int32_t y_dbu = 0;
  int32_t vertex_idx = -1;
};

struct NetMeta
{
  int32_t net_id = -1;
  uint32_t name_off = 0;
  uint16_t name_len = 0;
  ExactEgrNetStatus status = ExactEgrNetStatus::kUnrouted;
  uint8_t flags
      = 0;  // bit0: clock, bit1: excluded, bit2: giant, bit3: fixed_preroute, bit4: in_dynamic, bit5: deleted, bit6: partial_preroute, bit7: protected_preroute
  uint8_t track_demand_units = static_cast<uint8_t>(kExactEgrTrackUnit);
  int8_t min_active_layer = 0;
  int8_t max_active_layer = 0;
  float criticality = 0.0f;
  uint64_t dirty_epoch = 0;

  // Arena slices (valid when !in_dynamic && !deleted).
  uint32_t v_off = 0;
  uint32_t v_cnt = 0;
  uint32_t e_off = 0;
  uint32_t e_cnt = 0;
  uint32_t p_off = 0;
  uint32_t p_cnt = 0;
  uint32_t s_off = 0;
  uint32_t s_cnt = 0;
  uint32_t via_off = 0;
  uint32_t via_cnt = 0;

  bool isClock() const { return (flags & (1u << 0)) != 0; }
  bool isExcluded() const { return (flags & (1u << 1)) != 0; }
  bool isGiant() const { return (flags & (1u << 2)) != 0; }
  bool hasFixedPreroute() const { return (flags & (1u << 3)) != 0; }
  bool inDynamic() const { return (flags & (1u << 4)) != 0; }
  bool isDeleted() const { return (flags & (1u << 5)) != 0; }
  bool isPartialPreroute() const { return (flags & (1u << 6)) != 0; }
  bool isProtectedPreroute() const { return (flags & (1u << 7)) != 0; }

  void setBit(uint8_t b, bool v)
  {
    if (v) {
      flags |= b;
    } else {
      flags &= static_cast<uint8_t>(~b);
    }
  }
};

struct Plan2DEdgeKey
{
  uint8_t horizontal = 0;
  int32_t x = 0;
  int32_t y = 0;
  bool operator==(const Plan2DEdgeKey& o) const { return horizontal == o.horizontal && x == o.x && y == o.y; }
  bool operator<(const Plan2DEdgeKey& o) const
  {
    if (horizontal != o.horizontal) {
      return horizontal < o.horizontal;
    }
    if (x != o.x) {
      return x < o.x;
    }
    return y < o.y;
  }
};

struct CleanTree2D
{
  std::vector<std::pair<int32_t, int32_t>> nodes;
  struct Edge
  {
    int32_t u = 0;
    int32_t v = 0;
    bool horizontal = false;
  };
  std::vector<Edge> edges;
  std::vector<int32_t> pin_to_node;
  int32_t root = 0;
};

struct AStarState
{
  double f;
  double g;
  int32_t u;
  bool operator>(const AStarState& o) const
  {
    if (f != o.f) {
      return f > o.f;
    }
    if (g != o.g) {
      return g > o.g;
    }
    return u > o.u;
  }
};

using LocalPoint = std::pair<int32_t, int32_t>;

// Match coordToGCell: a lower edge belongs to this cell, the final cell includes the die edge.
int32_t cellLo(const std::vector<int32_t>& edges, int32_t g)
{
  return edges[g];
}

int32_t cellHi(const std::vector<int32_t>& edges, int32_t g)
{
  const int32_t hi = edges[g + 1];
  return g + 2 < static_cast<int32_t>(edges.size()) && int64_t{hi} - edges[g] >= 2 ? hi - 1 : hi;
}

LocalPoint nearestTap(const ExactEgrBBox& box, int32_t x, int32_t y)
{
  return {clampInt(x, box.xl, box.xh), clampInt(y, box.yl, box.yh)};
}

ExactEgrBBox pinCell(const ExactEgrPinSpec& p, const ExactEgrGridInfo& grid)
{
  const auto gx = coordToGCell(grid.x_edges, p.x_dbu), gy = coordToGCell(grid.y_edges, p.y_dbu);
  return {cellLo(grid.x_edges, gx), cellLo(grid.y_edges, gy), cellHi(grid.x_edges, gx), cellHi(grid.y_edges, gy)};
}

bool clipAccessBox(ExactEgrBBox& b, const ExactEgrBBox& cell)
{
  b.xl = std::max(b.xl, cell.xl);
  b.yl = std::max(b.yl, cell.yl);
  b.xh = std::min(b.xh, cell.xh);
  b.yh = std::min(b.yh, cell.yh);
  return b.xl <= b.xh && b.yl <= b.yh;
}

// The midpoint fixes the grid assignment even in a gap between ports.
// Rank only real rectangles reachable inside that cell, using uncut area for ties.
void selectAccessBox(ExactEgrPinSpec& pin, const std::vector<ExactEgrLayerRect>& rects, const ExactEgrGridInfo& grid)
{
  const auto cell = pinCell(pin, grid);
  std::tuple<int64_t, uint64_t, int32_t, int32_t, int32_t, int32_t> best{};
  for (const auto& r : rects) {
    ExactEgrBBox b{r.xl, r.yl, r.xh, r.yh};
    if (r.layer != pin.physical_layer || !clipAccessBox(b, cell)) {
      continue;
    }
    const auto [x, y] = nearestTap(b, pin.x_dbu, pin.y_dbu);
    const int64_t distance = std::abs(int64_t{x} - pin.x_dbu) + std::abs(int64_t{y} - pin.y_dbu);
    const uint64_t area = static_cast<uint64_t>(int64_t{r.xh} - r.xl) * static_cast<uint64_t>(int64_t{r.yh} - r.yl);
    const auto rank = std::tuple{distance, UINT64_MAX - area, r.xl, r.yl, r.xh, r.yh};
    if (!pin.has_access_box || rank < best) {
      best = rank;
      pin.access_box = b;
      pin.has_access_box = true;
    }
  }
}

void prepareAccessBoxes(std::vector<ExactEgrPinSpec>& pins, const ExactEgrGridInfo& grid)
{
  for (auto& p : pins) {
    if (!p.has_access_box && !p.shapes.empty()) {
      selectAccessBox(p, p.shapes, grid);
    }
    if (p.has_access_box) {
      p.has_access_box = clipAccessBox(p.access_box, pinCell(p, grid));
    }
    if (p.has_access_box) {
      // Defer snapping until after grid supply and fixed geometry analysis.
      std::tie(p.x_dbu, p.y_dbu) = nearestTap(p.access_box, p.x_dbu, p.y_dbu);
    }
  }
}

struct LocalSpan
{
  int32_t lo = INT32_MAX, hi = INT32_MIN;
  void include(int32_t layer)
  {
    lo = std::min(lo, layer);
    hi = std::max(hi, layer);
  }
  int32_t extra(int32_t layer) const { return std::abs(layer - clampInt(layer, lo, hi)); }
};

// One stack per planar junction. Its span depends only on incident wires, never on pin layers.
struct FittedTree
{
  struct Junction
  {
    LocalPoint xy;
    int32_t lo = INT32_MAX;
    int32_t hi = INT32_MIN;
    int32_t base = -1;
    int32_t vertex(int32_t layer) const { return base + (layer - lo); }
  };
  struct Wire
  {
    int32_t u, v, layer;
  };
  std::vector<Junction> nodes;
  std::vector<Wire> wires;
  std::vector<int32_t> pin_nodes;

  int32_t addNode(LocalPoint xy)
  {
    nodes.push_back({xy});
    return static_cast<int32_t>(nodes.size()) - 1;
  }

  void connect(int32_t u, int32_t v, int32_t layer)
  {
    wires.push_back({u, v, layer});
    for (int32_t i : {u, v}) {
      nodes[i].lo = std::min(nodes[i].lo, layer);
      nodes[i].hi = std::max(nodes[i].hi, layer);
    }
  }
};

struct PinProjection
{
  int32_t edge, axial, normal, pin;
};

struct RoutingScratch
{
  struct TreeUnitEdge
  {
    int32_t u;
    int32_t v;
    uint8_t hz;
  };
  struct CleanDfsFrame
  {
    int32_t cur_pt;
    int32_t prev_pt;
    int32_t anchor_clean;
    uint8_t dir_horiz;
    int32_t run_len;
  };

  std::vector<std::pair<int32_t, int32_t>> pin_gcells;
  std::vector<std::pair<int32_t, int32_t>> uniq_gcells;
  std::vector<std::pair<int32_t, int32_t>> topo_nodes;
  std::vector<std::pair<int32_t, int32_t>> flute_uniq_nodes;
  std::vector<std::pair<int32_t, int32_t>> topo_edges;
  std::vector<int> flute_x;
  std::vector<int> flute_y;
  Dsu dsu;

  std::vector<Plan2DEdgeKey> routed_2d;
  std::vector<Plan2DEdgeKey> astar_edges;
  std::vector<double> astar_dist;
  std::vector<int32_t> astar_parent;
  std::vector<uint32_t> astar_seen;
  std::vector<uint32_t> astar_closed;
  std::vector<AStarState> astar_heap;
  uint32_t astar_stamp = 0;

  CleanTree2D clean2d;
  std::vector<Plan2DEdgeKey> c2d_steps;
  std::vector<std::pair<int32_t, int32_t>> c2d_coords;
  std::vector<uint8_t> c2d_is_pin;
  std::vector<int32_t> c2d_pin_pt_id;
  std::vector<TreeUnitEdge> c2d_tree_edges;
  std::vector<int32_t> c2d_deg;
  std::vector<int32_t> c2d_adj_head;
  std::vector<std::pair<int32_t, uint8_t>> c2d_adj_flat;
  std::vector<int32_t> c2d_adj_cur;
  std::vector<uint8_t> c2d_alive;
  std::vector<int32_t> c2d_q;
  std::vector<uint8_t> c2d_keep;
  std::vector<int32_t> c2d_pt_to_clean;
  std::vector<CleanDfsFrame> c2d_stack;

  std::vector<int32_t> edge_layers;
  std::vector<int32_t> dp_deg;
  std::vector<int32_t> dp_adj_head;
  std::vector<std::pair<int32_t, int32_t>> dp_adj_flat;
  std::vector<int32_t> dp_adj_cur;
  std::vector<int32_t> dp_order;
  std::vector<int32_t> dp_parent;
  std::vector<int32_t> dp_ch_head;
  std::vector<std::pair<int32_t, int32_t>> dp_ch_flat;
  std::vector<int32_t> dp_ch_cur;
  std::vector<int32_t> dp_node_pin_min;
  std::vector<int32_t> dp_node_pin_max;
  std::vector<int32_t> dp_allow_h;
  std::vector<int32_t> dp_allow_v;
  std::vector<std::pair<int32_t, int32_t>> dp_spans;
  std::vector<double> dp_table;
  std::vector<double> dp_leaf_cost;
  std::vector<double> dp_edge_layer_cost;
  std::vector<int32_t> dp_edge_child_best_span;
  std::vector<double> dp_via_side_cost;
  std::vector<int32_t> dp_chosen_span;

  std::vector<int32_t> em_nx_dbu;
  std::vector<int32_t> em_ny_dbu;
  std::vector<int32_t> em_pin_head;
  std::vector<int32_t> em_pin_flat;
  std::vector<int32_t> em_pin_cur;
  std::vector<int32_t> em_h_head;
  std::vector<int32_t> em_v_head;
  std::vector<int32_t> em_deg;
  std::vector<int32_t> em_single_edge;
  std::vector<int32_t> em_h_flat;
  std::vector<int32_t> em_v_flat;
  std::vector<int32_t> em_h_cur;
  std::vector<int32_t> em_v_cur;
  std::vector<uint8_t> em_vis;
  std::vector<int32_t> em_comp;
  std::vector<int32_t> em_vals;
  std::vector<int32_t> em_node_lo_a;
  std::vector<int32_t> em_node_hi_a;
  std::vector<uint32_t> em_node_wire_mask;
  FittedTree fitted;
  std::vector<PinProjection> projections;
  std::vector<LocalPoint> local_points;
  std::vector<LocalPoint> local_taps;
  std::vector<LocalSpan> local_spans;
  std::vector<int32_t> local_ids;
};

struct NetRouteInput
{
  int32_t net_id = -1;
  std::string name;
  bool is_clock = false;
  bool is_excluded = false;
  bool is_fanout_excluded = false;
  bool has_fixed_preroute = false;
  bool is_complete_preroute = false;
  bool is_partial_preroute = false;
  bool is_protected_preroute = false;
  bool has_approximate_fixed_geometry = false;
  bool has_unsupported_fixed_geometry = false;
  bool skip_pin_names = false;
  uint8_t track_demand_units = static_cast<uint8_t>(kExactEgrTrackUnit);
  int8_t min_active_layer = 0;
  int8_t max_active_layer = 0;
  float criticality = 0.0f;
  std::vector<ExactEgrPinSpec> pins;
};

// Evaluate default 2D edge cost across all active layers for unit track demand.
inline double evalDefault2DStepCost(const ExactGrid3D& grid, const ExactEgrConfig& cfg, bool horizontal, int32_t x, int32_t y, bool& out_hard_blocked)
{
  const auto& layer_list = horizontal ? grid.active_h_layers : grid.active_v_layers;
  int32_t total_usable = 0;
  int32_t total_usage = 0;
  bool any_layer_in_range = false;
  bool all_hard_macro = true;
  bool any_exempt = false;
  for (int32_t a : layer_list) {
    if (!grid.hasEdge(a, x, y)) {
      continue;
    }
    any_layer_in_range = true;
    const uint32_t idx = grid.edgeIdx(a, x, y);
    const uint8_t fl = grid.edge_flags[idx];
    const bool exempt = (fl & kEdgeMacroPinExempt) != 0;
    const bool hard = (fl & kEdgeHardMacroBlocked) != 0 && !exempt;
    if (exempt) {
      any_exempt = true;
    }
    if (!hard) {
      all_hard_macro = false;
    }
    int32_t u_cap = grid.usableUnits(idx);
    if (u_cap == 0 && exempt && grid.raw_supply[idx] > 0) {
      u_cap = kExactEgrTrackUnit;
    }
    total_usable += u_cap;
    total_usage += static_cast<int32_t>(grid.usage[idx]);
  }
  if (!any_layer_in_range) {
    out_hard_blocked = true;
    return 0.0;
  }
  const bool hard_blocked = all_hard_macro && !any_exempt && total_usable == 0;
  out_hard_blocked = hard_blocked;
  if (hard_blocked) {
    return 0.0;
  }
  const double usable_t = static_cast<double>(total_usable) / static_cast<double>(kExactEgrTrackUnit);
  const double usage_t = static_cast<double>(total_usage) / static_cast<double>(kExactEgrTrackUnit);
  return cfg.unit_wire_cost + cfg.cost_weight * computeCongestionCost(usable_t, usage_t, 1.0, cfg.congestion_hotspot_ratio);
}

// Incremental 2-level sum-tree cache for default 2D edge costs.
struct Grid2DCostCache
{
  int32_t h_nx = 0;
  int32_t h_ny = 0;
  int32_t h_b1_len = 0;
  int32_t h_b2_len = 0;
  int32_t v_nx = 0;
  int32_t v_ny = 0;
  int32_t v_b1_len = 0;
  int32_t v_b2_len = 0;
  bool has_blk_mask = false;
  bool has_any_blocked_edge = false;

  std::vector<double> h_cost;
  std::vector<uint8_t> h_hard;
  std::vector<double> h_b1_cost;
  std::vector<uint8_t> h_b1_hard;
  std::vector<double> h_b2_cost;
  std::vector<uint16_t> h_b2_hard;
  std::vector<uint16_t> h_blk_mask;

  std::vector<double> v_cost;
  std::vector<uint8_t> v_hard;
  std::vector<double> v_b1_cost;
  std::vector<uint8_t> v_b1_hard;
  std::vector<double> v_b2_cost;
  std::vector<uint16_t> v_b2_hard;
  std::vector<uint16_t> v_blk_mask;

  // Hierarchical 16-bit dirty bitmasks for parallel cache refresh.
  std::vector<uint16_t> h_b1_dirty_mask;
  std::vector<uint16_t> h_b2_dirty_mask;
  std::vector<uint16_t> v_b1_dirty_mask;
  std::vector<uint16_t> v_b2_dirty_mask;

  void init(const ExactGrid3D& grid, const ExactEgrConfig& cfg, int32_t num_threads)
  {
    h_nx = std::max(0, grid.info.nx - 1);
    h_ny = std::max(0, grid.info.ny);
    h_b1_len = (h_nx + 15) >> 4;
    h_b2_len = (h_b1_len + 15) >> 4;

    v_nx = std::max(0, grid.info.nx);
    v_ny = std::max(0, grid.info.ny - 1);
    v_b1_len = (v_ny + 15) >> 4;
    v_b2_len = (v_b1_len + 15) >> 4;

    const size_t h_sz = static_cast<size_t>(h_nx) * static_cast<size_t>(h_ny);
    const size_t h_b1_sz = static_cast<size_t>(h_b1_len) * static_cast<size_t>(h_ny);
    const size_t h_b2_sz = static_cast<size_t>(h_b2_len) * static_cast<size_t>(h_ny);
    const size_t v_sz = static_cast<size_t>(v_nx) * static_cast<size_t>(v_ny);
    const size_t v_b1_sz = static_cast<size_t>(v_b1_len) * static_cast<size_t>(v_nx);
    const size_t v_b2_sz = static_cast<size_t>(v_b2_len) * static_cast<size_t>(v_nx);

    has_blk_mask = (grid.num_active_layers <= 16);
    has_any_blocked_edge = false;

    h_cost.resize(h_sz);
    h_hard.resize(h_sz);
    h_b1_cost.resize(h_b1_sz);
    h_b1_hard.resize(h_b1_sz);
    h_b2_cost.resize(h_b2_sz);
    h_b2_hard.resize(h_b2_sz);
    if (has_blk_mask) {
      h_blk_mask.resize(h_sz);
    }

    v_cost.resize(v_sz);
    v_hard.resize(v_sz);
    v_b1_cost.resize(v_b1_sz);
    v_b1_hard.resize(v_b1_sz);
    v_b2_cost.resize(v_b2_sz);
    v_b2_hard.resize(v_b2_sz);
    if (has_blk_mask) {
      v_blk_mask.resize(v_sz);
    }

    h_b1_dirty_mask.assign(h_b1_sz, 0);
    h_b2_dirty_mask.assign(h_b2_sz, 0);
    v_b1_dirty_mask.assign(v_b1_sz, 0);
    v_b2_dirty_mask.assign(v_b2_sz, 0);

    int32_t any_blk = 0;
    const int32_t th = (h_sz + v_sz >= 16384 && num_threads > 1) ? num_threads : 1;
#pragma omp parallel num_threads(th) reduction(| : any_blk) if (th > 1)
    {
      if (h_nx > 0 && h_ny > 0) {
#pragma omp for schedule(static)
        for (int32_t y = 0; y < h_ny; ++y) {
          double* c0 = h_cost.data() + static_cast<size_t>(y) * h_nx;
          uint8_t* h0 = h_hard.data() + static_cast<size_t>(y) * h_nx;
          uint16_t* bm = has_blk_mask ? (h_blk_mask.data() + static_cast<size_t>(y) * h_nx) : nullptr;
          for (int32_t x = 0; x < h_nx; ++x) {
            bool hb = false;
            c0[x] = evalDefault2DStepCost(grid, cfg, true, x, y, hb);
            h0[x] = hb ? 1 : 0;
            if (bm != nullptr) {
              uint16_t mask = 0;
              for (int32_t a : grid.active_h_layers) {
                if (!grid.hasEdge(a, x, y) || grid.usableUnits(grid.edgeIdx(a, x, y)) == 0) {
                  mask = static_cast<uint16_t>(mask | (1u << static_cast<uint32_t>(a)));
                }
              }
              bm[x] = mask;
              if (mask != 0) {
                any_blk = 1;
              }
            }
          }
          double* c1 = h_b1_cost.data() + static_cast<size_t>(y) * h_b1_len;
          uint8_t* h1 = h_b1_hard.data() + static_cast<size_t>(y) * h_b1_len;
          for (int32_t b1 = 0; b1 < h_b1_len; ++b1) {
            const int32_t beg = b1 << 4;
            const int32_t end = std::min(h_nx, beg + 16);
            double s = 0.0;
            uint8_t hc = 0;
            for (int32_t x = beg; x < end; ++x) {
              s += c0[x];
              hc = static_cast<uint8_t>(hc + h0[x]);
            }
            c1[b1] = s;
            h1[b1] = hc;
          }
          double* c2 = h_b2_cost.data() + static_cast<size_t>(y) * h_b2_len;
          uint16_t* h2 = h_b2_hard.data() + static_cast<size_t>(y) * h_b2_len;
          for (int32_t b2 = 0; b2 < h_b2_len; ++b2) {
            const int32_t beg = b2 << 4;
            const int32_t end = std::min(h_b1_len, beg + 16);
            double s = 0.0;
            uint16_t hc = 0;
            for (int32_t b1 = beg; b1 < end; ++b1) {
              s += c1[b1];
              hc = static_cast<uint16_t>(hc + h1[b1]);
            }
            c2[b2] = s;
            h2[b2] = hc;
          }
        }
      }
      if (v_nx > 0 && v_ny > 0) {
#pragma omp for schedule(static)
        for (int32_t x = 0; x < v_nx; ++x) {
          double* c0 = v_cost.data() + static_cast<size_t>(x) * v_ny;
          uint8_t* h0 = v_hard.data() + static_cast<size_t>(x) * v_ny;
          uint16_t* bm = has_blk_mask ? (v_blk_mask.data() + static_cast<size_t>(x) * v_ny) : nullptr;
          for (int32_t y = 0; y < v_ny; ++y) {
            bool hb = false;
            c0[y] = evalDefault2DStepCost(grid, cfg, false, x, y, hb);
            h0[y] = hb ? 1 : 0;
            if (bm != nullptr) {
              uint16_t mask = 0;
              for (int32_t a : grid.active_v_layers) {
                if (!grid.hasEdge(a, x, y) || grid.usableUnits(grid.edgeIdx(a, x, y)) == 0) {
                  mask = static_cast<uint16_t>(mask | (1u << static_cast<uint32_t>(a)));
                }
              }
              bm[y] = mask;
              if (mask != 0) {
                any_blk = 1;
              }
            }
          }
          double* c1 = v_b1_cost.data() + static_cast<size_t>(x) * v_b1_len;
          uint8_t* h1 = v_b1_hard.data() + static_cast<size_t>(x) * v_b1_len;
          for (int32_t b1 = 0; b1 < v_b1_len; ++b1) {
            const int32_t beg = b1 << 4;
            const int32_t end = std::min(v_ny, beg + 16);
            double s = 0.0;
            uint8_t hc = 0;
            for (int32_t y = beg; y < end; ++y) {
              s += c0[y];
              hc = static_cast<uint8_t>(hc + h0[y]);
            }
            c1[b1] = s;
            h1[b1] = hc;
          }
          double* c2 = v_b2_cost.data() + static_cast<size_t>(x) * v_b2_len;
          uint16_t* h2 = v_b2_hard.data() + static_cast<size_t>(x) * v_b2_len;
          for (int32_t b2 = 0; b2 < v_b2_len; ++b2) {
            const int32_t beg = b2 << 4;
            const int32_t end = std::min(v_b1_len, beg + 16);
            double s = 0.0;
            uint16_t hc = 0;
            for (int32_t b1 = beg; b1 < end; ++b1) {
              s += c1[b1];
              hc = static_cast<uint16_t>(hc + h1[b1]);
            }
            c2[b2] = s;
            h2[b2] = hc;
          }
        }
      }
    }
    has_any_blocked_edge = (!has_blk_mask) || (any_blk != 0);
  }

  inline uint32_t blockMask(bool horizontal, int32_t x, int32_t y) const
  {
    if (horizontal) {
      if (x < 0 || x >= h_nx || y < 0 || y >= h_ny) {
        return 0u;
      }
      return h_blk_mask[static_cast<size_t>(y) * static_cast<size_t>(h_nx) + static_cast<size_t>(x)];
    }
    if (x < 0 || x >= v_nx || y < 0 || y >= v_ny) {
      return 0u;
    }
    return v_blk_mask[static_cast<size_t>(x) * static_cast<size_t>(v_ny) + static_cast<size_t>(y)];
  }

  inline void markDirtyAtomic(bool horiz, int32_t x, int32_t y, std::vector<uint32_t>& tls_hb2, std::vector<uint32_t>& tls_vb2)
  {
    if (horiz) {
      if (x < 0 || x >= h_nx || y < 0 || y >= h_ny) {
        return;
      }
      const uint32_t b1 = static_cast<uint32_t>(y) * static_cast<uint32_t>(h_b1_len) + static_cast<uint32_t>(x >> 4);
      const uint16_t bit1 = static_cast<uint16_t>(1u << (x & 15));
      if ((__atomic_load_n(&h_b1_dirty_mask[b1], __ATOMIC_RELAXED) & bit1) == 0) {
        __atomic_fetch_or(&h_b1_dirty_mask[b1], bit1, __ATOMIC_RELAXED);
      }
      const uint32_t b2 = static_cast<uint32_t>(y) * static_cast<uint32_t>(h_b2_len) + static_cast<uint32_t>(x >> 8);
      const uint16_t bit2 = static_cast<uint16_t>(1u << ((x >> 4) & 15));
      if ((__atomic_load_n(&h_b2_dirty_mask[b2], __ATOMIC_RELAXED) & bit2) == 0) {
        if (__atomic_fetch_or(&h_b2_dirty_mask[b2], bit2, __ATOMIC_RELAXED) == 0) {
          tls_hb2.push_back(b2);
        }
      }
    } else {
      if (x < 0 || x >= v_nx || y < 0 || y >= v_ny) {
        return;
      }
      const uint32_t b1 = static_cast<uint32_t>(x) * static_cast<uint32_t>(v_b1_len) + static_cast<uint32_t>(y >> 4);
      const uint16_t bit1 = static_cast<uint16_t>(1u << (y & 15));
      if ((__atomic_load_n(&v_b1_dirty_mask[b1], __ATOMIC_RELAXED) & bit1) == 0) {
        __atomic_fetch_or(&v_b1_dirty_mask[b1], bit1, __ATOMIC_RELAXED);
      }
      const uint32_t b2 = static_cast<uint32_t>(x) * static_cast<uint32_t>(v_b2_len) + static_cast<uint32_t>(y >> 8);
      const uint16_t bit2 = static_cast<uint16_t>(1u << ((y >> 4) & 15));
      if ((__atomic_load_n(&v_b2_dirty_mask[b2], __ATOMIC_RELAXED) & bit2) == 0) {
        if (__atomic_fetch_or(&v_b2_dirty_mask[b2], bit2, __ATOMIC_RELAXED) == 0) {
          tls_vb2.push_back(b2);
        }
      }
    }
  }

  // Refresh dirty cache entries in thread-disjoint super-blocks.
  void flushThreadDirty(const ExactGrid3D& grid, const ExactEgrConfig& cfg, std::vector<uint32_t>& tls_hb2, std::vector<uint32_t>& tls_vb2)
  {
    for (uint32_t b2_idx : tls_hb2) {
      uint16_t m2 = h_b2_dirty_mask[b2_idx];
      h_b2_dirty_mask[b2_idx] = 0;
      const int32_t y = static_cast<int32_t>(b2_idx / static_cast<uint32_t>(h_b2_len));
      const int32_t bx2 = static_cast<int32_t>(b2_idx - static_cast<uint32_t>(y) * static_cast<uint32_t>(h_b2_len));
      double* c0 = h_cost.data() + static_cast<size_t>(y) * h_nx;
      uint8_t* h0 = h_hard.data() + static_cast<size_t>(y) * h_nx;
      double* c1 = h_b1_cost.data() + static_cast<size_t>(y) * h_b1_len;
      uint8_t* h1 = h_b1_hard.data() + static_cast<size_t>(y) * h_b1_len;
      while (m2 != 0) {
        const int32_t k = std::countr_zero(m2);
        m2 = static_cast<uint16_t>(m2 & (m2 - 1));
        const int32_t bx1 = (bx2 << 4) + k;
        const uint32_t b1_idx = static_cast<uint32_t>(y) * static_cast<uint32_t>(h_b1_len) + static_cast<uint32_t>(bx1);
        uint16_t m1 = h_b1_dirty_mask[b1_idx];
        h_b1_dirty_mask[b1_idx] = 0;
        const int32_t beg = bx1 << 4;
        const int32_t end = std::min(h_nx, beg + 16);
        while (m1 != 0) {
          const int32_t j = std::countr_zero(m1);
          m1 = static_cast<uint16_t>(m1 & (m1 - 1));
          const int32_t x = beg + j;
          bool hb = false;
          c0[x] = evalDefault2DStepCost(grid, cfg, true, x, y, hb);
          h0[x] = hb ? 1 : 0;
        }
        double s1 = 0.0;
        uint8_t hc1 = 0;
        for (int32_t x = beg; x < end; ++x) {
          s1 += c0[x];
          hc1 = static_cast<uint8_t>(hc1 + h0[x]);
        }
        c1[bx1] = s1;
        h1[bx1] = hc1;
      }
      const int32_t b1_beg = bx2 << 4;
      const int32_t b1_end = std::min(h_b1_len, b1_beg + 16);
      double s2 = 0.0;
      uint16_t hc2 = 0;
      for (int32_t bx1 = b1_beg; bx1 < b1_end; ++bx1) {
        s2 += c1[bx1];
        hc2 = static_cast<uint16_t>(hc2 + h1[bx1]);
      }
      h_b2_cost[b2_idx] = s2;
      h_b2_hard[b2_idx] = hc2;
    }
    tls_hb2.clear();

    for (uint32_t b2_idx : tls_vb2) {
      uint16_t m2 = v_b2_dirty_mask[b2_idx];
      v_b2_dirty_mask[b2_idx] = 0;
      const int32_t x = static_cast<int32_t>(b2_idx / static_cast<uint32_t>(v_b2_len));
      const int32_t by2 = static_cast<int32_t>(b2_idx - static_cast<uint32_t>(x) * static_cast<uint32_t>(v_b2_len));
      double* c0 = v_cost.data() + static_cast<size_t>(x) * v_ny;
      uint8_t* h0 = v_hard.data() + static_cast<size_t>(x) * v_ny;
      double* c1 = v_b1_cost.data() + static_cast<size_t>(x) * v_b1_len;
      uint8_t* h1 = v_b1_hard.data() + static_cast<size_t>(x) * v_b1_len;
      while (m2 != 0) {
        const int32_t k = std::countr_zero(m2);
        m2 = static_cast<uint16_t>(m2 & (m2 - 1));
        const int32_t by1 = (by2 << 4) + k;
        const uint32_t b1_idx = static_cast<uint32_t>(x) * static_cast<uint32_t>(v_b1_len) + static_cast<uint32_t>(by1);
        uint16_t m1 = v_b1_dirty_mask[b1_idx];
        v_b1_dirty_mask[b1_idx] = 0;
        const int32_t beg = by1 << 4;
        const int32_t end = std::min(v_ny, beg + 16);
        while (m1 != 0) {
          const int32_t j = std::countr_zero(m1);
          m1 = static_cast<uint16_t>(m1 & (m1 - 1));
          const int32_t y = beg + j;
          bool hb = false;
          c0[y] = evalDefault2DStepCost(grid, cfg, false, x, y, hb);
          h0[y] = hb ? 1 : 0;
        }
        double s1 = 0.0;
        uint8_t hc1 = 0;
        for (int32_t y = beg; y < end; ++y) {
          s1 += c0[y];
          hc1 = static_cast<uint8_t>(hc1 + h0[y]);
        }
        c1[by1] = s1;
        h1[by1] = hc1;
      }
      const int32_t b1_beg = by2 << 4;
      const int32_t b1_end = std::min(v_b1_len, b1_beg + 16);
      double s2 = 0.0;
      uint16_t hc2 = 0;
      for (int32_t by1 = b1_beg; by1 < b1_end; ++by1) {
        s2 += c1[by1];
        hc2 = static_cast<uint16_t>(hc2 + h1[by1]);
      }
      v_b2_cost[b2_idx] = s2;
      v_b2_hard[b2_idx] = hc2;
    }
    tls_vb2.clear();
  }

  inline double stepCost(bool horizontal, int32_t x, int32_t y, bool* out_hard_blocked = nullptr) const
  {
    if (horizontal) {
      if (x < 0 || x >= h_nx || y < 0 || y >= h_ny) {
        if (out_hard_blocked) {
          *out_hard_blocked = true;
        }
        return kHardBlockCost;
      }
      const size_t idx = static_cast<size_t>(y) * static_cast<size_t>(h_nx) + static_cast<size_t>(x);
      const bool hb = (h_hard[idx] != 0);
      if (out_hard_blocked) {
        *out_hard_blocked = hb;
      }
      return hb ? kHardBlockCost : h_cost[idx];
    }
    if (x < 0 || x >= v_nx || y < 0 || y >= v_ny) {
      if (out_hard_blocked) {
        *out_hard_blocked = true;
      }
      return kHardBlockCost;
    }
    const size_t idx = static_cast<size_t>(x) * static_cast<size_t>(v_ny) + static_cast<size_t>(y);
    const bool hb = (v_hard[idx] != 0);
    if (out_hard_blocked) {
      *out_hard_blocked = hb;
    }
    return hb ? kHardBlockCost : v_cost[idx];
  }

  inline double straightCost(bool horizontal, int32_t fixed_coord, int32_t c1, int32_t c2, bool* out_any_hard = nullptr) const
  {
    const int32_t lo = std::min(c1, c2);
    const int32_t hi = std::max(c1, c2);
    if (lo >= hi) {
      if (out_any_hard) {
        *out_any_hard = false;
      }
      return 0.0;
    }
    const int32_t len = horizontal ? h_nx : v_ny;
    const int32_t fixed_lim = horizontal ? h_ny : v_nx;
    if (fixed_coord < 0 || fixed_coord >= fixed_lim || lo < 0 || hi > len) {
      double total = 0.0;
      bool any_hard = false;
      for (int32_t c = lo; c < hi; ++c) {
        bool hb = false;
        total += horizontal ? stepCost(true, c, fixed_coord, &hb) : stepCost(false, fixed_coord, c, &hb);
        if (hb) {
          any_hard = true;
        }
      }
      if (out_any_hard) {
        *out_any_hard = any_hard;
      }
      return total;
    }
    const double* c0 = (horizontal ? h_cost.data() : v_cost.data()) + static_cast<size_t>(fixed_coord) * static_cast<size_t>(len);
    const uint8_t* h0 = (horizontal ? h_hard.data() : v_hard.data()) + static_cast<size_t>(fixed_coord) * static_cast<size_t>(len);
    double sum = 0.0;
    int32_t hard_cnt = 0;
    if (hi - lo <= 32) {
      for (int32_t c = lo; c < hi; ++c) {
        sum += c0[c];
        hard_cnt += h0[c];
      }
    } else {
      const int32_t b1_len = horizontal ? h_b1_len : v_b1_len;
      const double* c1_arr = (horizontal ? h_b1_cost.data() : v_b1_cost.data()) + static_cast<size_t>(fixed_coord) * static_cast<size_t>(b1_len);
      const uint8_t* h1_arr = (horizontal ? h_b1_hard.data() : v_b1_hard.data()) + static_cast<size_t>(fixed_coord) * static_cast<size_t>(b1_len);
      const int32_t lo_b1 = (lo + 15) >> 4;
      const int32_t lo_aligned = lo_b1 << 4;
      for (int32_t c = lo; c < lo_aligned; ++c) {
        sum += c0[c];
        hard_cnt += h0[c];
      }
      const int32_t hi_b1 = hi >> 4;
      const int32_t hi_aligned = hi_b1 << 4;
      if (hi_b1 - lo_b1 <= 32) {
        for (int32_t b = lo_b1; b < hi_b1; ++b) {
          sum += c1_arr[b];
          hard_cnt += h1_arr[b];
        }
      } else {
        const int32_t b2_len = horizontal ? h_b2_len : v_b2_len;
        const double* c2_arr = (horizontal ? h_b2_cost.data() : v_b2_cost.data()) + static_cast<size_t>(fixed_coord) * static_cast<size_t>(b2_len);
        const uint16_t* h2_arr = (horizontal ? h_b2_hard.data() : v_b2_hard.data()) + static_cast<size_t>(fixed_coord) * static_cast<size_t>(b2_len);
        const int32_t lo_b2 = (lo_b1 + 15) >> 4;
        const int32_t lo_b1_aligned = lo_b2 << 4;
        for (int32_t b = lo_b1; b < lo_b1_aligned; ++b) {
          sum += c1_arr[b];
          hard_cnt += h1_arr[b];
        }
        const int32_t hi_b2 = hi_b1 >> 4;
        const int32_t hi_b1_aligned = hi_b2 << 4;
        for (int32_t b2 = lo_b2; b2 < hi_b2; ++b2) {
          sum += c2_arr[b2];
          hard_cnt += h2_arr[b2];
        }
        for (int32_t b = hi_b1_aligned; b < hi_b1; ++b) {
          sum += c1_arr[b];
          hard_cnt += h1_arr[b];
        }
      }
      for (int32_t c = hi_aligned; c < hi; ++c) {
        sum += c0[c];
        hard_cnt += h0[c];
      }
    }
    if (out_any_hard) {
      *out_any_hard = (hard_cnt > 0);
    }
    return sum + static_cast<double>(hard_cnt) * kHardBlockCost;
  }
};

struct Grid2DCostEvaluator
{
  const ExactGrid3D& grid;
  const ExactEgrConfig& cfg;
  const SelfUsageDelta* self_minus = nullptr;
  int32_t min_active_layer = 0;
  int32_t max_active_layer = 0;
  double demand_tracks = 1.0;
  const Grid2DCostCache* cache = nullptr;

  double stepCost(bool horizontal, int32_t x, int32_t y, bool* out_hard_blocked = nullptr) const
  {
    if (cache != nullptr) {
      return cache->stepCost(horizontal, x, y, out_hard_blocked);
    }
    const auto& layer_list = horizontal ? grid.active_h_layers : grid.active_v_layers;
    int32_t total_usable = 0;
    int32_t total_usage = 0;
    bool any_layer_in_range = false;
    bool all_hard_macro = true;
    bool any_exempt = false;
    for (int32_t a : layer_list) {
      if (a < min_active_layer || a > max_active_layer) {
        continue;
      }
      if (!grid.hasEdge(a, x, y)) {
        continue;
      }
      any_layer_in_range = true;
      const uint32_t idx = grid.edgeIdx(a, x, y);
      const uint8_t fl = grid.edge_flags[idx];
      const bool exempt = (fl & kEdgeMacroPinExempt) != 0;
      const bool hard = (fl & kEdgeHardMacroBlocked) != 0 && !exempt;
      if (exempt) {
        any_exempt = true;
      }
      if (!hard) {
        all_hard_macro = false;
      }
      int32_t u_cap = grid.usableUnits(idx);
      if (u_cap == 0 && exempt && grid.raw_supply[idx] > 0) {
        u_cap = kExactEgrTrackUnit;
      }
      int32_t u_use = static_cast<int32_t>(grid.usage[idx]);
      if (self_minus != nullptr) {
        u_use = std::max(0, u_use - self_minus->deltaFor(idx));
      }
      total_usable += u_cap;
      total_usage += u_use;
    }
    if (!any_layer_in_range) {
      if (out_hard_blocked) {
        *out_hard_blocked = true;
      }
      return kHardBlockCost;
    }
    const bool hard_blocked = all_hard_macro && !any_exempt && total_usable == 0;
    if (out_hard_blocked) {
      *out_hard_blocked = hard_blocked;
    }
    if (hard_blocked) {
      return kHardBlockCost;
    }
    const double usable_t = static_cast<double>(total_usable) / static_cast<double>(kExactEgrTrackUnit);
    const double usage_t = static_cast<double>(total_usage) / static_cast<double>(kExactEgrTrackUnit);
    return cfg.unit_wire_cost + cfg.cost_weight * computeCongestionCost(usable_t, usage_t, demand_tracks, cfg.congestion_hotspot_ratio);
  }

  double straightCost(bool horizontal, int32_t fixed_coord, int32_t c1, int32_t c2, bool* out_any_hard = nullptr) const
  {
    if (cache != nullptr) {
      return cache->straightCost(horizontal, fixed_coord, c1, c2, out_any_hard);
    }
    const int32_t lo = std::min(c1, c2);
    const int32_t hi = std::max(c1, c2);
    double total = 0.0;
    bool any_hard = false;
    for (int32_t c = lo; c < hi; ++c) {
      bool hb = false;
      total += horizontal ? stepCost(true, c, fixed_coord, &hb) : stepCost(false, fixed_coord, c, &hb);
      if (hb) {
        any_hard = true;
      }
    }
    if (out_any_hard) {
      *out_any_hard = any_hard;
    }
    return total;
  }
};

void appendStraight2D(bool horizontal, int32_t fixed_coord, int32_t c1, int32_t c2, std::vector<Plan2DEdgeKey>& out)
{
  const int32_t lo = std::min(c1, c2);
  const int32_t hi = std::max(c1, c2);
  for (int32_t c = lo; c < hi; ++c) {
    if (horizontal) {
      out.push_back({1, c, fixed_coord});
    } else {
      out.push_back({0, fixed_coord, c});
    }
  }
}

bool routeLocal2DAStar(const Grid2DCostEvaluator& eval, int32_t x1, int32_t y1, int32_t x2, int32_t y2, int32_t margin, RoutingScratch& scratch,
                       std::vector<Plan2DEdgeKey>& out_path)
{
  const int32_t nx = eval.grid.info.nx;
  const int32_t ny = eval.grid.info.ny;
  const int32_t bx_lo = std::max(0, std::min(x1, x2) - margin);
  const int32_t bx_hi = std::min(nx - 1, std::max(x1, x2) + margin);
  const int32_t by_lo = std::max(0, std::min(y1, y2) - margin);
  const int32_t by_hi = std::min(ny - 1, std::max(y1, y2) + margin);
  const int32_t w = bx_hi - bx_lo + 1;
  const int32_t h = by_hi - by_lo + 1;
  if (w <= 0 || h <= 0 || static_cast<int64_t>(w) * h > 200000) {
    return false;
  }
  auto nid = [&](int32_t x, int32_t y) -> int32_t { return (y - by_lo) * w + (x - bx_lo); };
  const int32_t start = nid(x1, y1);
  const int32_t goal = nid(x2, y2);
  const size_t total_nodes = static_cast<size_t>(w) * static_cast<size_t>(h);

  if (scratch.astar_seen.size() < total_nodes) {
    scratch.astar_dist.resize(total_nodes);
    scratch.astar_parent.resize(total_nodes);
    scratch.astar_seen.resize(total_nodes, 0);
    scratch.astar_closed.resize(total_nodes, 0);
  }
  if (++scratch.astar_stamp == 0) {
    std::fill(scratch.astar_seen.begin(), scratch.astar_seen.end(), 0);
    std::fill(scratch.astar_closed.begin(), scratch.astar_closed.end(), 0);
    scratch.astar_stamp = 1;
  }
  const uint32_t stamp = scratch.astar_stamp;

  auto& heap = scratch.astar_heap;
  heap.clear();
  scratch.astar_seen[start] = stamp;
  scratch.astar_dist[start] = 0.0;
  scratch.astar_parent[start] = -1;
  const auto heap_cmp = std::greater<AStarState>{};
  heap.push_back({eval.cfg.unit_wire_cost * (std::abs(x2 - x1) + std::abs(y2 - y1)), 0.0, start});

  static constexpr int32_t kDx[4] = {1, -1, 0, 0};
  static constexpr int32_t kDy[4] = {0, 0, 1, -1};
  constexpr int32_t kMaxAStarExpansions = 4096;
  int32_t expansions = 0;
  bool reached = false;
  while (!heap.empty()) {
    std::pop_heap(heap.begin(), heap.end(), heap_cmp);
    const AStarState cur = heap.back();
    heap.pop_back();
    if (scratch.astar_closed[cur.u] == stamp) {
      continue;
    }
    scratch.astar_closed[cur.u] = stamp;
    if (cur.u == goal) {
      reached = true;
      break;
    }
    if (++expansions > kMaxAStarExpansions) {
      return false;
    }
    const int32_t cx = bx_lo + (cur.u % w);
    const int32_t cy = by_lo + (cur.u / w);
    for (int32_t d = 0; d < 4; ++d) {
      const int32_t nx_c = cx + kDx[d];
      const int32_t ny_c = cy + kDy[d];
      if (nx_c < bx_lo || nx_c > bx_hi || ny_c < by_lo || ny_c > by_hi) {
        continue;
      }
      const int32_t v = nid(nx_c, ny_c);
      if (scratch.astar_closed[v] == stamp) {
        continue;
      }
      const bool horiz = (d < 2);
      const int32_t ex = horiz ? std::min(cx, nx_c) : cx;
      const int32_t ey = horiz ? cy : std::min(cy, ny_c);
      const double ec = eval.stepCost(horiz, ex, ey);
      const double ng = cur.g + ec;
      if (scratch.astar_seen[v] != stamp || ng + 1e-12 < scratch.astar_dist[v]) {
        scratch.astar_seen[v] = stamp;
        scratch.astar_dist[v] = ng;
        scratch.astar_parent[v] = cur.u;
        const double h_est = eval.cfg.unit_wire_cost * (std::abs(x2 - nx_c) + std::abs(y2 - ny_c));
        heap.push_back({ng + h_est, ng, v});
        std::push_heap(heap.begin(), heap.end(), heap_cmp);
      }
    }
  }
  if (!reached || scratch.astar_parent[goal] < 0) {
    return false;
  }
  out_path.clear();
  for (int32_t cur = goal; cur != start; cur = scratch.astar_parent[cur]) {
    const int32_t p = scratch.astar_parent[cur];
    const int32_t cx = bx_lo + (cur % w);
    const int32_t cy = by_lo + (cur / w);
    const int32_t px = bx_lo + (p % w);
    const int32_t py = by_lo + (p / w);
    if (cy == py) {
      out_path.push_back({1, std::min(cx, px), cy});
    } else {
      out_path.push_back({0, cx, std::min(cy, py)});
    }
  }
  return true;
}

struct SimplePath2D
{
  struct Leg
  {
    int32_t x0 = 0;
    int32_t y0 = 0;
    int32_t x1 = 0;
    int32_t y1 = 0;
    bool horizontal = false;
  };
  Leg legs[3];
  int32_t n_legs = 0;
  bool valid = false;

  inline void addLeg(int32_t x0, int32_t y0, int32_t x1, int32_t y1, bool horiz)
  {
    if (x0 != x1 || y0 != y1) {
      legs[n_legs++] = {x0, y0, x1, y1, horiz};
    }
  }
};

// Per-thread cache of initial FLUTE topologies reused during rip-up and reroute.
struct FluteTopoCache
{
  static constexpr uint64_t kEmpty = UINT64_MAX;
  std::vector<uint64_t> handle;
  std::vector<std::vector<uint16_t>> tls_buf;
  int32_t max_nx = 0;
  int32_t max_ny = 0;

  void init(int32_t num_slots, int32_t num_threads, int32_t nx, int32_t ny)
  {
    max_nx = nx;
    max_ny = ny;
    handle.assign(static_cast<size_t>(num_slots), kEmpty);
    tls_buf.assign(static_cast<size_t>(std::max(1, num_threads)), {});
  }

  bool tryLoad(int32_t net_id, std::vector<std::pair<int32_t, int32_t>>& out_nodes, std::vector<std::pair<int32_t, int32_t>>& out_edges) const
  {
    if (net_id < 0 || net_id >= static_cast<int32_t>(handle.size())) {
      return false;
    }
    const uint64_t h = handle[static_cast<size_t>(net_id)];
    if (h == kEmpty) {
      return false;
    }
    const size_t tid = static_cast<size_t>(h >> 40);
    size_t off = static_cast<size_t>(h & ((1ull << 40) - 1ull));
    const auto& buf = tls_buf[tid];
    const uint16_t nn = buf[off++];
    const uint16_t ne = buf[off++];
    out_nodes.resize(nn);
    for (uint16_t i = 0; i < nn; ++i) {
      out_nodes[i] = {static_cast<int32_t>(buf[off]), static_cast<int32_t>(buf[off + 1])};
      off += 2;
    }
    out_edges.resize(ne);
    for (uint16_t i = 0; i < ne; ++i) {
      const uint16_t pk = buf[off++];
      out_edges[i] = {static_cast<int32_t>(pk >> 8), static_cast<int32_t>(pk & 0xffu)};
    }
    return true;
  }

  void store(int32_t net_id, int32_t tid, const std::vector<std::pair<int32_t, int32_t>>& nodes, const std::vector<std::pair<int32_t, int32_t>>& edges)
  {
    if (net_id < 0 || net_id >= static_cast<int32_t>(handle.size()) || max_nx > 65535 || max_ny > 65535) {
      return;
    }
    if (nodes.size() > 255 || edges.size() > 255) {
      return;
    }
    auto& buf = tls_buf[static_cast<size_t>(tid)];
    const size_t off = buf.size();
    buf.push_back(static_cast<uint16_t>(nodes.size()));
    buf.push_back(static_cast<uint16_t>(edges.size()));
    for (const auto& [x, y] : nodes) {
      buf.push_back(static_cast<uint16_t>(x));
      buf.push_back(static_cast<uint16_t>(y));
    }
    for (const auto& [u, v] : edges) {
      buf.push_back(static_cast<uint16_t>((static_cast<uint32_t>(u) << 8) | static_cast<uint32_t>(v)));
    }
    handle[static_cast<size_t>(net_id)] = (static_cast<uint64_t>(tid) << 40) | static_cast<uint64_t>(off);
  }
};

void routeTwoPin2D(const Grid2DCostEvaluator& eval, int32_t x1, int32_t y1, int32_t x2, int32_t y2, bool allow_outbox_detour, bool allow_macro_astar,
                   RoutingScratch& scratch, std::vector<Plan2DEdgeKey>& out_edges, SimplePath2D* out_simple = nullptr)
{
  if (x1 == x2 && y1 == y2) {
    if (out_simple != nullptr) {
      out_simple->n_legs = 0;
      out_simple->valid = true;
    }
    return;
  }
  const int32_t nx = eval.grid.info.nx;
  const int32_t ny = eval.grid.info.ny;
  const int32_t manhattan = std::abs(x2 - x1) + std::abs(y2 - y1);
  const int32_t max_len = manhattan + std::max<int32_t>(2, static_cast<int32_t>(std::floor(eval.cfg.max_detour_length_ratio * manhattan)));
  const int32_t max_off = std::max(0, eval.cfg.max_detour_offset);
  const double bend_pen = 0.5 * eval.cfg.via_base_cost;

  enum class Kind
  {
    kStraightH,
    kStraightV,
    kL_HV,
    kL_VH,
    kZ_H,
    kZ_V,
    kU_H,
    kU_V
  };
  Kind best_kind = Kind::kStraightH;
  int32_t best_param = 0;
  double best_cost = kInfCost;
  bool best_hard = true;

  auto consider = [&](Kind k, int32_t param, double cost, bool hard) {
    if (cost + 1e-12 < best_cost) {
      best_cost = cost;
      best_kind = k;
      best_param = param;
      best_hard = hard;
    }
  };

  const bool can_lb_prune
      = eval.cfg.unit_wire_cost >= 0.0 && eval.cfg.cost_weight >= 0.0 && eval.cfg.via_base_cost >= 0.0 && kHardBlockCost >= eval.cfg.unit_wire_cost;

  if (y1 == y2) {
    bool h_hard = false;
    const double c0 = eval.straightCost(true, y1, x1, x2, &h_hard);
    consider(Kind::kStraightH, y1, c0, h_hard);
    if ((allow_outbox_detour || h_hard) && max_off > 0) {
      for (int32_t d = 1; d <= max_off; ++d) {
        if (manhattan + 2 * d > max_len && !h_hard) {
          break;
        }
        if (can_lb_prune && !best_hard && eval.cfg.unit_wire_cost * static_cast<double>(manhattan + 2 * d) + 2.0 * bend_pen + 1e-12 >= best_cost) {
          break;
        }
        for (int32_t sy : {y1 - d, y1 + d}) {
          if (sy < 0 || sy >= ny) {
            continue;
          }
          bool hb1 = false, hb2 = false, hb3 = false;
          const double c = eval.straightCost(false, x1, y1, sy, &hb1) + eval.straightCost(true, sy, x1, x2, &hb2) + eval.straightCost(false, x2, sy, y2, &hb3)
                           + 2.0 * bend_pen;
          consider(Kind::kU_H, sy, c, hb1 || hb2 || hb3);
        }
      }
    }
  } else if (x1 == x2) {
    bool v_hard = false;
    const double c0 = eval.straightCost(false, x1, y1, y2, &v_hard);
    consider(Kind::kStraightV, x1, c0, v_hard);
    if ((allow_outbox_detour || v_hard) && max_off > 0) {
      for (int32_t d = 1; d <= max_off; ++d) {
        if (manhattan + 2 * d > max_len && !v_hard) {
          break;
        }
        if (can_lb_prune && !best_hard && eval.cfg.unit_wire_cost * static_cast<double>(manhattan + 2 * d) + 2.0 * bend_pen + 1e-12 >= best_cost) {
          break;
        }
        for (int32_t sx : {x1 - d, x1 + d}) {
          if (sx < 0 || sx >= nx) {
            continue;
          }
          bool hb1 = false, hb2 = false, hb3 = false;
          const double c = eval.straightCost(true, y1, x1, sx, &hb1) + eval.straightCost(false, sx, y1, y2, &hb2) + eval.straightCost(true, y2, sx, x2, &hb3)
                           + 2.0 * bend_pen;
          consider(Kind::kU_V, sx, c, hb1 || hb2 || hb3);
        }
      }
    }
  } else {
    {
      bool hb1 = false, hb2 = false;
      const double c = eval.straightCost(true, y1, x1, x2, &hb1) + eval.straightCost(false, x2, y1, y2, &hb2) + bend_pen;
      consider(Kind::kL_HV, 0, c, hb1 || hb2);
    }
    {
      bool hb1 = false, hb2 = false;
      const double c = eval.straightCost(false, x1, y1, y2, &hb1) + eval.straightCost(true, y2, x1, x2, &hb2) + bend_pen;
      consider(Kind::kL_VH, 0, c, hb1 || hb2);
    }
    // Evaluate bounded in-box Z-shapes (up to 16 split points per axis).
    const int32_t x_lo = std::min(x1, x2);
    const int32_t x_hi = std::max(x1, x2);
    const int32_t y_lo = std::min(y1, y2);
    const int32_t y_hi = std::max(y1, y2);
    const bool z_can_improve = !can_lb_prune || best_hard || (eval.cfg.unit_wire_cost * static_cast<double>(manhattan) + 2.0 * bend_pen + 1e-12 < best_cost);
    if (z_can_improve && x_hi - x_lo >= 2) {
      const int32_t span = x_hi - x_lo - 1;
      const int32_t stride = std::max(1, (span + 15) / 16);
      for (int32_t sx = x_lo + 1; sx < x_hi; sx += stride) {
        bool hb1 = false, hb2 = false, hb3 = false;
        const double c = eval.straightCost(true, y1, x1, sx, &hb1) + eval.straightCost(false, sx, y1, y2, &hb2) + eval.straightCost(true, y2, sx, x2, &hb3)
                         + 2.0 * bend_pen;
        consider(Kind::kZ_H, sx, c, hb1 || hb2 || hb3);
      }
    }
    if (z_can_improve && y_hi - y_lo >= 2) {
      const int32_t span = y_hi - y_lo - 1;
      const int32_t stride = std::max(1, (span + 15) / 16);
      for (int32_t sy = y_lo + 1; sy < y_hi; sy += stride) {
        bool hb1 = false, hb2 = false, hb3 = false;
        const double c = eval.straightCost(false, x1, y1, sy, &hb1) + eval.straightCost(true, sy, x1, x2, &hb2) + eval.straightCost(false, x2, sy, y2, &hb3)
                         + 2.0 * bend_pen;
        consider(Kind::kZ_V, sy, c, hb1 || hb2 || hb3);
      }
    }
    // Evaluate bounded out-of-box U-detours when requested or when in-box paths are macro-blocked.
    if ((allow_outbox_detour || best_hard) && max_off > 0) {
      for (int32_t d = 1; d <= max_off; ++d) {
        if (manhattan + 2 * d > max_len && !best_hard) {
          break;
        }
        if (can_lb_prune && !best_hard && eval.cfg.unit_wire_cost * static_cast<double>(manhattan + 2 * d) + 2.0 * bend_pen + 1e-12 >= best_cost) {
          break;
        }
        for (int32_t sy : {y_lo - d, y_hi + d}) {
          if (sy < 0 || sy >= ny) {
            continue;
          }
          bool hb1 = false, hb2 = false, hb3 = false;
          const double c = eval.straightCost(false, x1, y1, sy, &hb1) + eval.straightCost(true, sy, x1, x2, &hb2) + eval.straightCost(false, x2, sy, y2, &hb3)
                           + 2.0 * bend_pen;
          consider(Kind::kU_H, sy, c, hb1 || hb2 || hb3);
        }
        for (int32_t sx : {x_lo - d, x_hi + d}) {
          if (sx < 0 || sx >= nx) {
            continue;
          }
          bool hb1 = false, hb2 = false, hb3 = false;
          const double c = eval.straightCost(true, y1, x1, sx, &hb1) + eval.straightCost(false, sx, y1, y2, &hb2) + eval.straightCost(true, y2, sx, x2, &hb3)
                           + 2.0 * bend_pen;
          consider(Kind::kU_V, sx, c, hb1 || hb2 || hb3);
        }
      }
    }
  }

  // Jump around hard macro walls using precomputed macro-free corridors.
  if (best_hard && eval.grid.has_hard_macro) {
    const int32_t xm = (x1 + x2) / 2;
    const int32_t ym = (y1 + y2) / 2;
    auto probeVCol = [&](int32_t sx) {
      if (sx < 0 || sx >= nx) {
        return;
      }
      bool hb1 = false, hb2 = false, hb3 = false;
      const double c
          = eval.straightCost(true, y1, x1, sx, &hb1) + eval.straightCost(false, sx, y1, y2, &hb2) + eval.straightCost(true, y2, sx, x2, &hb3) + 2.0 * bend_pen;
      consider(Kind::kU_V, sx, c, hb1 || hb2 || hb3);
    };
    auto probeHRow = [&](int32_t sy) {
      if (sy < 0 || sy >= ny) {
        return;
      }
      bool hb1 = false, hb2 = false, hb3 = false;
      const double c = eval.straightCost(false, x1, y1, sy, &hb1) + eval.straightCost(true, sy, x1, x2, &hb2) + eval.straightCost(false, x2, sy, y2, &hb3)
                       + 2.0 * bend_pen;
      consider(Kind::kU_H, sy, c, hb1 || hb2 || hb3);
    };

    if (y1 != y2 && !eval.grid.v_open_left.empty()) {
      const int32_t y_probes[3] = {clampInt(ym, 0, ny - 2), clampInt(std::min(y1, y2), 0, ny - 2), clampInt(std::max(y1, y2) - 1, 0, ny - 2)};
      const int32_t x_probes[3] = {x1, x2, xm};
      int32_t seen_cols[24];
      int32_t n_seen = 0;
      auto tryCol = [&](int32_t sx) {
        if (sx < 0 || sx >= nx) {
          return;
        }
        for (int32_t i = 0; i < n_seen; ++i) {
          if (seen_cols[i] == sx) {
            return;
          }
        }
        if (n_seen < 24) {
          seen_cols[n_seen++] = sx;
          probeVCol(sx);
        }
      };
      for (int32_t yp : y_probes) {
        for (int32_t xp : x_probes) {
          const int32_t xl = eval.grid.v_open_left[static_cast<size_t>(yp) * nx + xp];
          const int32_t xr = eval.grid.v_open_right[static_cast<size_t>(yp) * nx + xp];
          if (xl >= 0) {
            for (int32_t k = 0; k < 4; ++k) {
              tryCol(xl - k);
            }
          }
          if (xr >= 0) {
            for (int32_t k = 0; k < 4; ++k) {
              tryCol(xr + k);
            }
          }
        }
      }
    }
    if (x1 != x2 && !eval.grid.h_open_down.empty()) {
      const int32_t x_probes[3] = {clampInt(xm, 0, nx - 2), clampInt(std::min(x1, x2), 0, nx - 2), clampInt(std::max(x1, x2) - 1, 0, nx - 2)};
      const int32_t y_probes[3] = {y1, y2, ym};
      int32_t seen_rows[24];
      int32_t n_seen = 0;
      auto tryRow = [&](int32_t sy) {
        if (sy < 0 || sy >= ny) {
          return;
        }
        for (int32_t i = 0; i < n_seen; ++i) {
          if (seen_rows[i] == sy) {
            return;
          }
        }
        if (n_seen < 24) {
          seen_rows[n_seen++] = sy;
          probeHRow(sy);
        }
      };
      for (int32_t xp : x_probes) {
        for (int32_t yp : y_probes) {
          const int32_t yd = eval.grid.h_open_down[static_cast<size_t>(yp) * nx + xp];
          const int32_t yu = eval.grid.h_open_up[static_cast<size_t>(yp) * nx + xp];
          if (yd >= 0) {
            for (int32_t k = 0; k < 4; ++k) {
              tryRow(yd - k);
            }
          }
          if (yu >= 0) {
            for (int32_t k = 0; k < 4; ++k) {
              tryRow(yu + k);
            }
          }
        }
      }
    }
  }

  // Bounded local 2D A* fallback when pattern detours remain blocked.
  if (best_hard && allow_macro_astar) {
    scratch.astar_edges.clear();
    if (routeLocal2DAStar(eval, x1, y1, x2, y2, std::max(max_off, eval.cfg.macro_astar_margin), scratch, scratch.astar_edges)) {
      if (out_simple != nullptr) {
        out_simple->valid = false;
      }
      out_edges.insert(out_edges.end(), scratch.astar_edges.begin(), scratch.astar_edges.end());
      return;
    }
  }

  if (out_simple != nullptr) {
    out_simple->n_legs = 0;
    out_simple->valid = true;
    switch (best_kind) {
      case Kind::kStraightH:
        out_simple->addLeg(x1, y1, x2, y1, true);
        break;
      case Kind::kStraightV:
        out_simple->addLeg(x1, y1, x1, y2, false);
        break;
      case Kind::kL_HV:
        out_simple->addLeg(x1, y1, x2, y1, true);
        out_simple->addLeg(x2, y1, x2, y2, false);
        break;
      case Kind::kL_VH:
        out_simple->addLeg(x1, y1, x1, y2, false);
        out_simple->addLeg(x1, y2, x2, y2, true);
        break;
      case Kind::kZ_H:
      case Kind::kU_V:
        out_simple->addLeg(x1, y1, best_param, y1, true);
        out_simple->addLeg(best_param, y1, best_param, y2, false);
        out_simple->addLeg(best_param, y2, x2, y2, true);
        break;
      case Kind::kZ_V:
      case Kind::kU_H:
        out_simple->addLeg(x1, y1, x1, best_param, false);
        out_simple->addLeg(x1, best_param, x2, best_param, true);
        out_simple->addLeg(x2, best_param, x2, y2, false);
        break;
    }
    return;
  }

  switch (best_kind) {
    case Kind::kStraightH:
      appendStraight2D(true, y1, x1, x2, out_edges);
      break;
    case Kind::kStraightV:
      appendStraight2D(false, x1, y1, y2, out_edges);
      break;
    case Kind::kL_HV:
      appendStraight2D(true, y1, x1, x2, out_edges);
      appendStraight2D(false, x2, y1, y2, out_edges);
      break;
    case Kind::kL_VH:
      appendStraight2D(false, x1, y1, y2, out_edges);
      appendStraight2D(true, y2, x1, x2, out_edges);
      break;
    case Kind::kZ_H:
    case Kind::kU_V:
      appendStraight2D(true, y1, x1, best_param, out_edges);
      appendStraight2D(false, best_param, y1, y2, out_edges);
      appendStraight2D(true, y2, best_param, x2, out_edges);
      break;
    case Kind::kZ_V:
    case Kind::kU_H:
      appendStraight2D(false, x1, y1, best_param, out_edges);
      appendStraight2D(true, best_param, x1, x2, out_edges);
      appendStraight2D(false, x2, best_param, y2, out_edges);
      break;
  }
}

inline uint32_t compute2DEdgeBlockMask(const ExactGrid3D& grid, const Grid2DCostCache* cost_cache, bool use_cache_blk, int32_t min_active_layer,
                                       int32_t max_active_layer, bool horizontal, int32_t ex, int32_t ey)
{
  if (use_cache_blk) {
    return cost_cache->blockMask(horizontal, ex, ey);
  }
  uint32_t mask = 0;
  const auto& layer_list = horizontal ? grid.active_h_layers : grid.active_v_layers;
  for (int32_t a : layer_list) {
    if (a < min_active_layer || a > max_active_layer || a >= 32) {
      continue;
    }
    if (!grid.hasEdge(a, ex, ey) || grid.usableUnits(grid.edgeIdx(a, ex, ey)) == 0) {
      mask |= (1u << static_cast<uint32_t>(a));
    }
  }
  return mask;
}

// Build CleanTree2D directly from a 2-GCell simple path.
void buildCleanTreeFromSimple2Pin(const ExactGrid3D& grid, const ExactEgrConfig& cfg, SimplePath2D path,
                                  const std::vector<std::pair<int32_t, int32_t>>& pin_gcells, int32_t driver_pin_idx, int32_t min_active_layer,
                                  int32_t max_active_layer, const Grid2DCostCache* cost_cache, CleanTree2D& result)
{
  result.nodes.clear();
  result.edges.clear();
  result.root = 0;
  const int32_t num_pins = static_cast<int32_t>(pin_gcells.size());
  result.pin_to_node.assign(static_cast<size_t>(num_pins), 0);

  const int32_t root_pin = (driver_pin_idx >= 0 && driver_pin_idx < num_pins) ? driver_pin_idx : 0;
  const std::pair<int32_t, int32_t> root_coord = pin_gcells[root_pin];
  if (path.n_legs == 0) {
    result.nodes.push_back(root_coord);
    return;
  }
  if (path.legs[0].x0 != root_coord.first || path.legs[0].y0 != root_coord.second) {
    for (int32_t i = 0; i < path.n_legs / 2; ++i) {
      std::swap(path.legs[i], path.legs[path.n_legs - 1 - i]);
    }
    for (int32_t i = 0; i < path.n_legs; ++i) {
      std::swap(path.legs[i].x0, path.legs[i].x1);
      std::swap(path.legs[i].y0, path.legs[i].y1);
    }
  }

  const bool use_cache_blk = (cost_cache != nullptr && cost_cache->has_blk_mask && min_active_layer == 0 && max_active_layer == grid.num_active_layers - 1);
  const bool need_blk_check = !(use_cache_blk && !cost_cache->has_any_blocked_edge);

  const int32_t max_seg = std::max(2, cfg.max_straight_split_gcells);
  result.nodes.push_back(root_coord);
  int32_t anchor = 0;
  for (int32_t li = 0; li < path.n_legs; ++li) {
    const auto& leg = path.legs[li];
    const int32_t len = leg.horizontal ? std::abs(leg.x1 - leg.x0) : std::abs(leg.y1 - leg.y0);
    if (!need_blk_check && len <= max_seg) {
      const int32_t next_id = static_cast<int32_t>(result.nodes.size());
      result.nodes.emplace_back(leg.x1, leg.y1);
      result.edges.push_back({anchor, next_id, leg.horizontal});
      anchor = next_id;
      continue;
    }
    const int32_t dx = leg.horizontal ? (leg.x1 > leg.x0 ? 1 : -1) : 0;
    const int32_t dy = leg.horizontal ? 0 : (leg.y1 > leg.y0 ? 1 : -1);
    auto stepMask = [&](int32_t k) -> uint32_t {
      const int32_t ex = leg.horizontal ? (leg.x0 + (dx > 0 ? k : -(k + 1))) : leg.x0;
      const int32_t ey = leg.horizontal ? leg.y0 : (leg.y0 + (dy > 0 ? k : -(k + 1)));
      return compute2DEdgeBlockMask(grid, cost_cache, use_cache_blk, min_active_layer, max_active_layer, leg.horizontal, ex, ey);
    };
    uint32_t prev_mask = need_blk_check ? stepMask(0) : 0u;
    int32_t run_len = 0;
    for (int32_t s = 1; s <= len; ++s) {
      ++run_len;
      bool split = (s == len) || (run_len >= max_seg);
      uint32_t next_mask = prev_mask;
      if (need_blk_check && s < len) {
        next_mask = stepMask(s);
        if (next_mask != prev_mask) {
          split = true;
        }
      }
      if (split) {
        const int32_t next_id = static_cast<int32_t>(result.nodes.size());
        result.nodes.emplace_back(leg.x0 + s * dx, leg.y0 + s * dy);
        result.edges.push_back({anchor, next_id, leg.horizontal});
        anchor = next_id;
        run_len = 0;
      }
      prev_mask = next_mask;
    }
  }

  const int32_t end_node = anchor;
  for (int32_t p = 0; p < num_pins; ++p) {
    result.pin_to_node[p] = (pin_gcells[p] == root_coord) ? 0 : end_node;
  }
}

// Collapse 2D grid steps into an acyclic, pruned, collinear-merged 2D tree.
void collapseToClean2DTree(const ExactGrid3D& grid, const ExactEgrConfig& cfg, const std::vector<Plan2DEdgeKey>& raw_steps,
                           const std::vector<std::pair<int32_t, int32_t>>& pin_gcells, int32_t driver_pin_idx, int32_t min_active_layer,
                           int32_t max_active_layer, RoutingScratch& scratch, CleanTree2D& result, const Grid2DCostCache* cost_cache = nullptr)
{
  result.nodes.clear();
  result.edges.clear();
  result.root = 0;
  const int32_t num_pins = static_cast<int32_t>(pin_gcells.size());
  result.pin_to_node.assign(static_cast<size_t>(num_pins), 0);

  auto& steps = scratch.c2d_steps;
  steps.assign(raw_steps.begin(), raw_steps.end());
  std::sort(steps.begin(), steps.end());
  steps.erase(std::unique(steps.begin(), steps.end()), steps.end());

  auto& coords = scratch.c2d_coords;
  coords.assign(pin_gcells.begin(), pin_gcells.end());
  coords.reserve(coords.size() + steps.size() * 2);
  for (const auto& s : steps) {
    coords.emplace_back(s.x, s.y);
    if (s.horizontal) {
      coords.emplace_back(s.x + 1, s.y);
    } else {
      coords.emplace_back(s.x, s.y + 1);
    }
  }
  std::sort(coords.begin(), coords.end());
  coords.erase(std::unique(coords.begin(), coords.end()), coords.end());

  const int32_t n_pts = static_cast<int32_t>(coords.size());
  auto coordId = [&](int32_t gx, int32_t gy) -> int32_t {
    const auto it = std::lower_bound(coords.begin(), coords.end(), std::make_pair(gx, gy));
    return static_cast<int32_t>(it - coords.begin());
  };

  auto& is_pin_pt = scratch.c2d_is_pin;
  auto& pin_pt_id = scratch.c2d_pin_pt_id;
  is_pin_pt.assign(static_cast<size_t>(n_pts), 0);
  pin_pt_id.resize(static_cast<size_t>(num_pins));
  for (int32_t p = 0; p < num_pins; ++p) {
    const int32_t id = coordId(pin_gcells[p].first, pin_gcells[p].second);
    pin_pt_id[p] = id;
    is_pin_pt[id] = 1;
  }

  auto& dsu = scratch.dsu;
  dsu.reset(n_pts);
  auto& tree_edges = scratch.c2d_tree_edges;
  tree_edges.clear();
  tree_edges.reserve(static_cast<size_t>(n_pts));
  auto& deg = scratch.c2d_deg;
  deg.assign(static_cast<size_t>(n_pts), 0);
  for (const auto& s : steps) {
    const int32_t u = coordId(s.x, s.y);
    const int32_t v = s.horizontal ? coordId(s.x + 1, s.y) : coordId(s.x, s.y + 1);
    if (dsu.unite(u, v)) {
      tree_edges.push_back({u, v, s.horizontal});
      ++deg[u];
      ++deg[v];
    }
  }

  // Reconnect any disconnected pin with an L-shaped fallback.
  int32_t root_pt = (driver_pin_idx >= 0 && driver_pin_idx < num_pins) ? pin_pt_id[driver_pin_idx] : pin_pt_id[0];
  for (int32_t p = 0; p < num_pins; ++p) {
    const int32_t u = pin_pt_id[p];
    if (dsu.find(u) != dsu.find(root_pt)) {
      const int32_t cx = coords[u].first;
      const int32_t cy = coords[u].second;
      const int32_t tx = coords[root_pt].first;
      const int32_t ty = coords[root_pt].second;
      std::vector<Plan2DEdgeKey> merged = steps;
      appendStraight2D(true, cy, cx, tx, merged);
      appendStraight2D(false, tx, cy, ty, merged);
      collapseToClean2DTree(grid, cfg, merged, pin_gcells, driver_pin_idx, min_active_layer, max_active_layer, scratch, result, cost_cache);
      return;
    }
  }

  auto& adj_head = scratch.c2d_adj_head;
  adj_head.resize(static_cast<size_t>(n_pts) + 1);
  adj_head[0] = 0;
  for (int32_t i = 0; i < n_pts; ++i) {
    adj_head[i + 1] = adj_head[i] + deg[i];
  }
  auto& adj_flat = scratch.c2d_adj_flat;
  adj_flat.resize(static_cast<size_t>(adj_head[n_pts]));
  auto& adj_cur = scratch.c2d_adj_cur;
  adj_cur.assign(adj_head.begin(), adj_head.begin() + n_pts);
  for (const auto& te : tree_edges) {
    adj_flat[adj_cur[te.u]++] = {te.v, te.hz};
    adj_flat[adj_cur[te.v]++] = {te.u, te.hz};
  }

  auto& alive = scratch.c2d_alive;
  alive.assign(static_cast<size_t>(n_pts), 1);
  auto& q = scratch.c2d_q;
  q.clear();
  q.reserve(static_cast<size_t>(n_pts));
  for (int32_t i = 0; i < n_pts; ++i) {
    if (deg[i] <= 1 && !is_pin_pt[i]) {
      q.push_back(i);
    }
  }
  for (size_t head = 0; head < q.size(); ++head) {
    const int32_t u = q[head];
    if (!alive[u] || is_pin_pt[u]) {
      continue;
    }
    alive[u] = 0;
    for (int32_t ei = adj_head[u]; ei < adj_head[u + 1]; ++ei) {
      const int32_t v = adj_flat[ei].first;
      if (alive[v] && --deg[v] == 1 && !is_pin_pt[v]) {
        q.push_back(v);
      }
    }
  }

  const bool use_cache_blk = (cost_cache != nullptr && cost_cache->has_blk_mask && min_active_layer == 0 && max_active_layer == grid.num_active_layers - 1);
  const bool need_blk_check = !(use_cache_blk && !cost_cache->has_any_blocked_edge);
  auto blockMask = [&](int32_t u, int32_t v, bool horizontal) -> uint32_t {
    return compute2DEdgeBlockMask(grid, cost_cache, use_cache_blk, min_active_layer, max_active_layer, horizontal, std::min(coords[u].first, coords[v].first),
                                  std::min(coords[u].second, coords[v].second));
  };

  // Keep pins, bends/Steiner points, and blockage-transition nodes.
  auto& keep = scratch.c2d_keep;
  keep.assign(static_cast<size_t>(n_pts), 0);
  for (int32_t i = 0; i < n_pts; ++i) {
    if (!alive[i]) {
      continue;
    }
    if (is_pin_pt[i]) {
      keep[i] = 1;
      continue;
    }
    std::pair<int32_t, uint8_t> nbrs[2];
    int32_t cnt = 0;
    for (int32_t ei = adj_head[i]; ei < adj_head[i + 1]; ++ei) {
      const auto& nb = adj_flat[ei];
      if (alive[nb.first]) {
        if (cnt < 2) {
          nbrs[cnt] = nb;
        }
        ++cnt;
      }
    }
    if (cnt != 2 || nbrs[0].second != nbrs[1].second) {
      keep[i] = 1;
    } else if (need_blk_check && blockMask(i, nbrs[0].first, nbrs[0].second != 0) != blockMask(i, nbrs[1].first, nbrs[1].second != 0)) {
      keep[i] = 1;
    }
  }

  // Split long straight runs at max_straight_split_gcells to permit mid-span layer changes.
  const int32_t max_seg = std::max(2, cfg.max_straight_split_gcells);
  auto& pt_to_clean = scratch.c2d_pt_to_clean;
  pt_to_clean.assign(static_cast<size_t>(n_pts), -1);
  auto ensureCleanNode = [&](int32_t pt) -> int32_t {
    if (pt_to_clean[pt] < 0) {
      pt_to_clean[pt] = static_cast<int32_t>(result.nodes.size());
      result.nodes.push_back(coords[pt]);
    }
    return pt_to_clean[pt];
  };

  keep[root_pt] = 1;
  result.root = ensureCleanNode(root_pt);

  auto& stack = scratch.c2d_stack;
  stack.clear();
  stack.reserve(static_cast<size_t>(n_pts));
  for (int32_t ei = adj_head[root_pt]; ei < adj_head[root_pt + 1]; ++ei) {
    const auto& [nb, hz] = adj_flat[ei];
    if (alive[nb]) {
      stack.push_back({nb, root_pt, result.root, hz, 1});
    }
  }
  while (!stack.empty()) {
    const RoutingScratch::CleanDfsFrame f = stack.back();
    stack.pop_back();
    const int32_t u = f.cur_pt;
    if (keep[u] || f.run_len >= max_seg) {
      const int32_t cu = ensureCleanNode(u);
      result.edges.push_back({f.anchor_clean, cu, f.dir_horiz != 0});
      for (int32_t ei = adj_head[u]; ei < adj_head[u + 1]; ++ei) {
        const auto& [nb, hz] = adj_flat[ei];
        if (alive[nb] && nb != f.prev_pt) {
          stack.push_back({nb, u, cu, hz, 1});
        }
      }
    } else {
      for (int32_t ei = adj_head[u]; ei < adj_head[u + 1]; ++ei) {
        const auto& [nb, hz] = adj_flat[ei];
        if (alive[nb] && nb != f.prev_pt) {
          stack.push_back({nb, u, f.anchor_clean, f.dir_horiz, f.run_len + 1});
        }
      }
    }
  }

  for (int32_t p = 0; p < num_pins; ++p) {
    result.pin_to_node[p] = ensureCleanNode(pin_pt_id[p]);
  }
}

inline double layerBalancePenalty3DFromSelf(const ExactGrid3D& grid, const ExactEgrConfig& cfg, const SelfUsageDelta* self_minus, int32_t active_layer,
                                            int32_t ex, int32_t ey, int32_t max_active_layer, double demand_tracks, bool need_clock, double self_usable_t,
                                            double self_usage_t, const std::vector<int32_t>& sib_layers)
{
  const double self_u = std::clamp((self_usage_t + demand_tracks) / self_usable_t, 0.0, 1.25);
  if (self_u <= cfg.layer_balance_start_util && !need_clock) {
    return 0.0;
  }

  bool has_upper = false;
  double min_upper_u = kInfCost;
  for (int32_t a : sib_layers) {
    if (a <= active_layer || a > max_active_layer) {
      continue;
    }
    if (!grid.hasEdge(a, ex, ey)) {
      continue;
    }
    const uint32_t idx = grid.edgeIdx(a, ex, ey);
    const int32_t u_cap = grid.usableUnits(idx);
    if (u_cap <= 0) {
      continue;
    }
    int32_t u_use = static_cast<int32_t>(grid.usage[idx]);
    if (self_minus != nullptr) {
      u_use = std::max(0, u_use - self_minus->deltaFor(idx));
    }
    const double u_eff
        = std::clamp((static_cast<double>(u_use) / kExactEgrTrackUnit + demand_tracks) / (static_cast<double>(u_cap) / kExactEgrTrackUnit), 0.0, 1.25);
    has_upper = true;
    min_upper_u = std::min(min_upper_u, u_eff);
  }
  if (!has_upper) {
    return 0.0;
  }
  double penalty = 0.0;
  if (self_u > cfg.layer_balance_start_util) {
    double eff_self_u = self_u;
    if (active_layer > 0) {
      const int32_t below = active_layer - 1;
      int32_t raw_b = 0;
      int32_t usable_b = 0;
      if (grid.hasEdge(below, ex, ey)) {
        const uint32_t bidx = grid.edgeIdx(below, ex, ey);
        raw_b = grid.raw_supply[bidx];
        usable_b = grid.usableUnits(bidx);
      }
      if (raw_b > 0) {
        const double below_block = std::clamp(1.0 - static_cast<double>(usable_b) / static_cast<double>(raw_b), 0.0, 1.0);
        if (below_block > 0.35) {
          const double headroom = std::clamp((0.85 - min_upper_u) / 0.35, 0.0, 1.0);
          eff_self_u = std::min(1.35, self_u + 0.50 * (below_block - 0.35) * headroom);
        }
      }
    }
    const double excess = std::max(0.0, eff_self_u - min_upper_u);
    const double span = std::max(1e-6, cfg.layer_balance_full_util - cfg.layer_balance_start_util);
    const double load_gate = std::clamp((self_u - cfg.layer_balance_start_util) / span, 0.0, 2.5);
    penalty += cfg.layer_balance_weight * load_gate * excess;
  }
  if (need_clock) {
    const double headroom = std::max(0.0, cfg.clock_upper_target_util - min_upper_u);
    penalty += cfg.clock_layer_balance_weight * headroom;
  }
  return penalty;
}

double segmentCost3D(const ExactGrid3D& grid, const ExactEgrConfig& cfg, const SelfUsageDelta* self_minus, int32_t active_layer,
                     const std::pair<int32_t, int32_t>& a_pt, const std::pair<int32_t, int32_t>& b_pt, bool horizontal, int32_t max_active_layer,
                     double demand_tracks, bool is_clock, float criticality)
{
  const int32_t lo = horizontal ? std::min(a_pt.first, b_pt.first) : std::min(a_pt.second, b_pt.second);
  const int32_t hi = horizontal ? std::max(a_pt.first, b_pt.first) : std::max(a_pt.second, b_pt.second);
  const int32_t fixed_c = horizontal ? a_pt.second : a_pt.first;
  const int32_t seg_gcells = hi - lo;
  if (seg_gcells <= 0) {
    return 0.0;
  }
  if (active_layer < 0 || active_layer >= grid.num_active_layers) {
    return kHardBlockCost;
  }
  const int32_t dim_x = grid.layer_dim_x[active_layer];
  const int32_t dim_y = grid.layer_dim_y[active_layer];
  if (horizontal ? (fixed_c < 0 || fixed_c >= dim_y || lo < 0 || hi > dim_x) : (fixed_c < 0 || fixed_c >= dim_x || lo < 0 || hi > dim_y)) {
    return kHardBlockCost;
  }

  const double pref_bias = (active_layer < static_cast<int32_t>(cfg.layer_pref.size())) ? cfg.layer_pref[active_layer] : 0.0;
  const double crit_bonus = (criticality > 0.0f && cfg.criticality_upper_layer_bonus > 0.0 && grid.num_active_layers > 1)
                                ? (-cfg.criticality_upper_layer_bonus * static_cast<double>(criticality) * static_cast<double>(active_layer)
                                   / static_cast<double>(grid.num_active_layers - 1))
                                : 0.0;
  const double base_wire = std::max(0.05, cfg.unit_wire_cost + pref_bias + crit_bonus);
  const bool layer_horiz = grid.active_horizontal[active_layer];
  const auto& sib_layers = layer_horiz ? grid.active_h_layers : grid.active_v_layers;
  const bool can_balance = cfg.enable_layer_balance && active_layer < max_active_layer && !sib_layers.empty() && sib_layers.back() > active_layer;
  const bool need_clock = (is_clock && seg_gcells >= cfg.clock_balance_min_gcells);
  const bool stride1 = (layer_horiz == horizontal);
  uint32_t idx = horizontal ? grid.edgeIdx(active_layer, lo, fixed_c) : grid.edgeIdx(active_layer, fixed_c, lo);
  constexpr double kInvTrackUnit = 1.0 / static_cast<double>(kExactEgrTrackUnit);

  double total = 0.0;
  for (int32_t c = lo; c < hi; ++c) {
    const int32_t ex = horizontal ? c : fixed_c;
    const int32_t ey = horizontal ? fixed_c : c;
    if (!stride1) {
      idx = grid.edgeIdx(active_layer, ex, ey);
    }
    const uint8_t fl = grid.edge_flags[idx];
    const bool exempt = (fl & kEdgeMacroPinExempt) != 0;
    const int32_t raw_u_cap = grid.usableUnits(idx);
    int32_t u_cap = raw_u_cap;
    if (u_cap == 0 && exempt && grid.raw_supply[idx] > 0) {
      u_cap = kExactEgrTrackUnit;
    }
    if (u_cap <= 0) {
      total += ((fl & kEdgeHardMacroBlocked) != 0 && !exempt) ? kHardBlockCost : (cfg.cost_weight * 1e4);
      if (stride1) {
        ++idx;
      }
      continue;
    }
    int32_t u_use = static_cast<int32_t>(grid.usage[idx]);
    if (self_minus != nullptr) {
      u_use = std::max(0, u_use - self_minus->deltaFor(idx));
    }
    const double usable_t = static_cast<double>(u_cap) * kInvTrackUnit;
    const double usage_t = static_cast<double>(u_use) * kInvTrackUnit;
    const double cong = computeCongestionCost(usable_t, usage_t, demand_tracks, cfg.congestion_hotspot_ratio);
    double lb = 0.0;
    if (can_balance && raw_u_cap > 0) {
      lb = layerBalancePenalty3DFromSelf(grid, cfg, self_minus, active_layer, ex, ey, max_active_layer, demand_tracks, need_clock, usable_t, usage_t,
                                         sib_layers);
    }
    total += base_wire + cfg.cost_weight * cong + lb;
    if (stride1) {
      ++idx;
    }
  }
  return total;
}

// Assign active routing layers to CleanTree2D edges via iterative node-shared-via Tree DP.
void assignLayersTreeDP(const ExactGrid3D& grid, const ExactEgrConfig& cfg, const SelfUsageDelta* self_minus, const CleanTree2D& tree,
                        const std::vector<ExactEgrPinSpec>& pins, int32_t min_active_layer, int32_t max_active_layer, double demand_tracks, bool is_clock,
                        float criticality, RoutingScratch& scratch, std::vector<int32_t>& assigned)
{
  const int32_t m = static_cast<int32_t>(tree.nodes.size());
  const int32_t num_edges = static_cast<int32_t>(tree.edges.size());
  assigned.assign(static_cast<size_t>(num_edges), min_active_layer);
  if (num_edges == 0) {
    return;
  }

  const int32_t bot_full = grid.info.bottom_active_layer;
  auto& node_pin_min = scratch.dp_node_pin_min;
  auto& node_pin_max = scratch.dp_node_pin_max;
  node_pin_min.assign(static_cast<size_t>(m), INT32_MAX);
  node_pin_max.assign(static_cast<size_t>(m), INT32_MIN);
  for (size_t p = 0; p < pins.size(); ++p) {
    const int32_t u = tree.pin_to_node[p];
    const int32_t pl = static_cast<int32_t>(pins[p].physical_layer);
    node_pin_min[u] = std::min(node_pin_min[u], pl);
    node_pin_max[u] = std::max(node_pin_max[u], pl);
  }

  auto& allow_h = scratch.dp_allow_h;
  auto& allow_v = scratch.dp_allow_v;
  allow_h.clear();
  allow_v.clear();
  for (int32_t a = min_active_layer; a <= max_active_layer; ++a) {
    if (grid.active_horizontal[a]) {
      allow_h.push_back(a);
    } else {
      allow_v.push_back(a);
    }
  }
  if (allow_h.empty()) {
    allow_h.push_back(min_active_layer);
  }
  if (allow_v.empty()) {
    allow_v.push_back(min_active_layer);
  }

  const int32_t layer_cnt = max_active_layer - min_active_layer + 1;
  const double via_demand_tracks = static_cast<double>(cfg.via_demand_units) / static_cast<double>(kExactEgrTrackUnit);
  const int32_t act_base_full = bot_full + min_active_layer;
  auto& via_side_cost = scratch.dp_via_side_cost;
  via_side_cost.resize(static_cast<size_t>(layer_cnt));
  uint64_t via_side_ready_mask = 0;

  auto computeOneViaSideCost = [&](int32_t u, int32_t rel) -> double {
    const int32_t gx = tree.nodes[u].first;
    const int32_t gy = tree.nodes[u].second;
    const int32_t a = min_active_layer + rel;
    const bool horiz = grid.active_horizontal[a];
    double side_c = 0.0;
    const std::array<std::pair<int32_t, int32_t>, 2> adj
        = horiz ? std::array<std::pair<int32_t, int32_t>, 2>{{{gx - 1, gy}, {gx, gy}}} : std::array<std::pair<int32_t, int32_t>, 2>{{{gx, gy - 1}, {gx, gy}}};
    for (const auto& [ex, ey] : adj) {
      if (!grid.hasEdge(a, ex, ey)) {
        continue;
      }
      const uint32_t idx = grid.edgeIdx(a, ex, ey);
      const int32_t u_cap = grid.usableUnits(idx);
      if (u_cap <= 0) {
        continue;
      }
      int32_t u_use = static_cast<int32_t>(grid.usage[idx]);
      if (self_minus != nullptr) {
        u_use = std::max(0, u_use - self_minus->deltaFor(idx));
      }
      const double usable_t = static_cast<double>(u_cap) / static_cast<double>(kExactEgrTrackUnit);
      const double usage_t = static_cast<double>(u_use) / static_cast<double>(kExactEgrTrackUnit);
      side_c += via_demand_tracks * cfg.unit_wire_cost
                + cfg.cost_weight * computeCongestionCost(usable_t, usage_t, via_demand_tracks, cfg.congestion_hotspot_ratio);
    }
    return side_c;
  };

  auto viaStackCost = [&](int32_t u, int32_t lo_rel, int32_t hi_rel) -> double {
    int32_t full_lo = act_base_full + lo_rel;
    int32_t full_hi = act_base_full + hi_rel;
    const bool has_pin = (node_pin_min[u] != INT32_MAX);
    if (has_pin) {
      full_lo = std::min(full_lo, node_pin_min[u]);
      full_hi = std::max(full_hi, node_pin_max[u]);
    }
    const int32_t n_vias = std::max(0, full_hi - full_lo);
    double cost = cfg.via_base_cost * static_cast<double>(n_vias);
    if (via_demand_tracks > 0.0 && n_vias > 0) {
      for (int32_t cut_below = full_lo; cut_below < full_hi; ++cut_below) {
        for (int32_t side : {cut_below, cut_below + 1}) {
          if (has_pin && side >= node_pin_min[u] && side <= node_pin_max[u]) {
            continue;
          }
          const int32_t rel = side - act_base_full;
          if (rel >= 0 && rel < layer_cnt) {
            if (layer_cnt <= 64) {
              const uint64_t bit = 1ull << static_cast<uint32_t>(rel);
              if ((via_side_ready_mask & bit) == 0) {
                via_side_cost[static_cast<size_t>(rel)] = computeOneViaSideCost(u, rel);
                via_side_ready_mask |= bit;
              }
            }
            cost += via_side_cost[static_cast<size_t>(rel)];
          }
        }
      }
    }
    return cost;
  };

  const bool nonneg_via = (cfg.via_base_cost >= 0.0 && cfg.via_demand_units >= 0 && cfg.unit_wire_cost >= 0.0 && cfg.cost_weight >= 0.0);

  // Fast path for single-edge 2-node trees when via costs are non-negative.
  if (num_edges == 1 && m == 2 && nonneg_via && layer_cnt <= 64) {
    const auto& e = tree.edges[0];
    const auto& allow = e.horizontal ? allow_h : allow_v;
    double u_via[64];
    double v_via[64];
    via_side_ready_mask = 0;
    for (int32_t a : allow) {
      const int32_t rel = a - min_active_layer;
      u_via[rel] = viaStackCost(e.u, rel, rel);
    }
    via_side_ready_mask = 0;
    for (int32_t a : allow) {
      const int32_t rel = a - min_active_layer;
      v_via[rel] = viaStackCost(e.v, rel, rel);
    }
    double best_c = kInfCost;
    int32_t best_a = allow.front();
    for (int32_t a : allow) {
      const int32_t rel = a - min_active_layer;
      const double sc
          = segmentCost3D(grid, cfg, self_minus, a, tree.nodes[e.u], tree.nodes[e.v], e.horizontal, max_active_layer, demand_tracks, is_clock, criticality);
      const double tot = u_via[rel] + v_via[rel] + sc;
      if (tot + 1e-12 < best_c) {
        best_c = tot;
        best_a = a;
      }
    }
    assigned[0] = best_a;
    return;
  }

  auto& deg = scratch.dp_deg;
  deg.assign(static_cast<size_t>(m), 0);
  for (int32_t ei = 0; ei < num_edges; ++ei) {
    ++deg[tree.edges[ei].u];
    ++deg[tree.edges[ei].v];
  }
  auto& adj_head = scratch.dp_adj_head;
  adj_head.resize(static_cast<size_t>(m) + 1);
  adj_head[0] = 0;
  for (int32_t i = 0; i < m; ++i) {
    adj_head[i + 1] = adj_head[i] + deg[i];
  }
  auto& adj_flat = scratch.dp_adj_flat;
  adj_flat.resize(static_cast<size_t>(adj_head[m]));
  auto& adj_cur = scratch.dp_adj_cur;
  adj_cur.assign(adj_head.begin(), adj_head.begin() + m);
  for (int32_t ei = 0; ei < num_edges; ++ei) {
    adj_flat[adj_cur[tree.edges[ei].u]++] = {tree.edges[ei].v, ei};
    adj_flat[adj_cur[tree.edges[ei].v]++] = {tree.edges[ei].u, ei};
  }
  auto& order = scratch.dp_order;
  order.clear();
  order.reserve(static_cast<size_t>(m));
  auto& parent = scratch.dp_parent;
  parent.assign(static_cast<size_t>(m), -1);
  auto& ch_head = scratch.dp_ch_head;
  ch_head.assign(static_cast<size_t>(m) + 1, 0);
  order.push_back(tree.root);
  for (size_t head = 0; head < order.size(); ++head) {
    const int32_t u = order[head];
    for (int32_t k = adj_head[u]; k < adj_head[u + 1]; ++k) {
      const auto [v, ei] = adj_flat[k];
      if (v == parent[u]) {
        continue;
      }
      parent[v] = u;
      ++ch_head[u + 1];
      order.push_back(v);
    }
  }
  for (int32_t i = 0; i < m; ++i) {
    ch_head[i + 1] += ch_head[i];
  }
  auto& ch_flat = scratch.dp_ch_flat;
  ch_flat.resize(static_cast<size_t>(ch_head[m]));
  auto& ch_cur = scratch.dp_ch_cur;
  ch_cur.assign(ch_head.begin(), ch_head.begin() + m);
  for (int32_t oi = 0; oi < m; ++oi) {
    const int32_t u = order[oi];
    for (int32_t k = adj_head[u]; k < adj_head[u + 1]; ++k) {
      const auto [v, ei] = adj_flat[k];
      if (v != parent[u]) {
        ch_flat[ch_cur[u]++] = {v, ei};
      }
    }
  }

  auto& spans = scratch.dp_spans;
  spans.clear();
  spans.reserve(static_cast<size_t>(layer_cnt * (layer_cnt + 1) / 2));
  for (int32_t lo = 0; lo < layer_cnt; ++lo) {
    for (int32_t hi = lo; hi < layer_cnt; ++hi) {
      spans.emplace_back(lo, hi);
    }
  }
  const int32_t num_spans = static_cast<int32_t>(spans.size());

  // Flat DP tables indexed by (node, span) and (edge, relative_layer).
  auto& dp = scratch.dp_table;
  auto& leaf_cost = scratch.dp_leaf_cost;
  auto& edge_layer_cost = scratch.dp_edge_layer_cost;
  auto& edge_child_best_span = scratch.dp_edge_child_best_span;
  dp.assign(static_cast<size_t>(m) * static_cast<size_t>(num_spans), kInfCost);
  if (nonneg_via) {
    leaf_cost.resize(static_cast<size_t>(m) * static_cast<size_t>(layer_cnt));
  }
  edge_layer_cost.assign(static_cast<size_t>(num_edges) * static_cast<size_t>(layer_cnt), kInfCost);
  edge_child_best_span.assign(static_cast<size_t>(num_edges) * static_cast<size_t>(layer_cnt), -1);

  for (int32_t oi = m - 1; oi >= 0; --oi) {
    const int32_t u = order[oi];
    via_side_ready_mask = 0;
    if (via_demand_tracks > 0.0 && layer_cnt > 64) {
      for (int32_t rel = 0; rel < layer_cnt; ++rel) {
        via_side_cost[static_cast<size_t>(rel)] = computeOneViaSideCost(u, rel);
      }
    }
    const bool is_leaf = (ch_head[u] == ch_head[u + 1]);
    if (is_leaf && nonneg_via && u != tree.root) {
      for (int32_t rel = 0; rel < layer_cnt; ++rel) {
        leaf_cost[static_cast<size_t>(u) * layer_cnt + rel] = viaStackCost(u, rel, rel);
      }
      continue;
    }
    for (int32_t ck = ch_head[u]; ck < ch_head[u + 1]; ++ck) {
      const auto [c, ei] = ch_flat[ck];
      const auto& e = tree.edges[ei];
      const auto& allow = e.horizontal ? allow_h : allow_v;
      const bool child_is_leaf = (ch_head[c] == ch_head[c + 1]);
      for (int32_t a : allow) {
        const int32_t rel = a - min_active_layer;
        const double sc
            = segmentCost3D(grid, cfg, self_minus, a, tree.nodes[e.u], tree.nodes[e.v], e.horizontal, max_active_layer, demand_tracks, is_clock, criticality);
        double best_sub = kInfCost;
        int32_t best_cs = -1;
        if (child_is_leaf && nonneg_via) {
          best_sub = leaf_cost[static_cast<size_t>(c) * layer_cnt + rel];
          best_cs = 0;
        } else {
          for (int32_t s = 0; s < num_spans; ++s) {
            if (spans[s].first <= rel && rel <= spans[s].second) {
              const double val = dp[static_cast<size_t>(c) * num_spans + s];
              if (val + 1e-12 < best_sub) {
                best_sub = val;
                best_cs = s;
              }
            }
          }
        }
        edge_layer_cost[static_cast<size_t>(ei) * layer_cnt + rel] = sc + best_sub;
        edge_child_best_span[static_cast<size_t>(ei) * layer_cnt + rel] = best_cs;
      }
    }

    for (int32_t s = 0; s < num_spans; ++s) {
      const int32_t lo = spans[s].first;
      const int32_t hi = spans[s].second;
      double total = viaStackCost(u, lo, hi);
      bool feasible = true;
      for (int32_t ck = ch_head[u]; ck < ch_head[u + 1]; ++ck) {
        const int32_t ei = ch_flat[ck].second;
        const auto& allow = tree.edges[ei].horizontal ? allow_h : allow_v;
        double best_c = kInfCost;
        for (int32_t a : allow) {
          const int32_t rel = a - min_active_layer;
          if (rel >= lo && rel <= hi) {
            best_c = std::min(best_c, edge_layer_cost[static_cast<size_t>(ei) * layer_cnt + rel]);
          }
        }
        if (best_c >= kInfCost * 0.5) {
          feasible = false;
          break;
        }
        total += best_c;
      }
      if (feasible) {
        dp[static_cast<size_t>(u) * num_spans + s] = total;
      }
    }
  }

  auto& chosen_span = scratch.dp_chosen_span;
  chosen_span.assign(static_cast<size_t>(m), 0);
  {
    double best_r = kInfCost;
    int32_t best_s = 0;
    for (int32_t s = 0; s < num_spans; ++s) {
      const double v = dp[static_cast<size_t>(tree.root) * num_spans + s];
      if (v + 1e-12 < best_r) {
        best_r = v;
        best_s = s;
      }
    }
    chosen_span[tree.root] = best_s;
  }
  for (int32_t oi = 0; oi < m; ++oi) {
    const int32_t u = order[oi];
    if (ch_head[u] == ch_head[u + 1]) {
      continue;
    }
    const int32_t lo = spans[chosen_span[u]].first;
    const int32_t hi = spans[chosen_span[u]].second;
    for (int32_t ck = ch_head[u]; ck < ch_head[u + 1]; ++ck) {
      const auto [c, ei] = ch_flat[ck];
      const auto& allow = tree.edges[ei].horizontal ? allow_h : allow_v;
      double best_c = kInfCost;
      int32_t best_rel = allow.front() - min_active_layer;
      for (int32_t a : allow) {
        const int32_t rel = a - min_active_layer;
        if (rel >= lo && rel <= hi) {
          const double val = edge_layer_cost[static_cast<size_t>(ei) * layer_cnt + rel];
          if (val + 1e-12 < best_c) {
            best_c = val;
            best_rel = rel;
          }
        }
      }
      assigned[ei] = min_active_layer + best_rel;
      const int32_t cs = edge_child_best_span[static_cast<size_t>(ei) * layer_cnt + best_rel];
      chosen_span[c] = cs >= 0 ? cs : 0;
    }
  }
}

struct LocalLayers
{
  int32_t horizontal, vertical;
  int64_t max_jog_dbu;
};

LocalLayers localLayers(const ExactGrid3D& grid, const NetRouteInput& in)
{
  const int32_t a0 = in.min_active_layer;
  int32_t a1 = a0;
  for (int32_t a = a0 + 1; a <= in.max_active_layer; ++a) {
    if (grid.active_horizontal[a] != grid.active_horizontal[a0]) {
      a1 = a;
      break;
    }
  }
  const int32_t l0 = grid.info.bottom_active_layer + a0;
  const int32_t l1 = grid.info.bottom_active_layer + a1;
  const int64_t max_jog_dbu = a0 == 0 && l1 > l0 ? grid.max_jog_dbu : 0;
  return grid.active_horizontal[a0] ? LocalLayers{l0, l1, max_jog_dbu} : LocalLayers{l1, l0, max_jog_dbu};
}

// Append an orthogonal MST on sorted, unique terminals. Reuse the trunk junction when rooted.
// On return ids maps each input terminal to its junction, including any shared bends.
void appendLocalTree(const std::vector<LocalPoint>& uniq_xy, const std::vector<LocalSpan>& spans, LocalLayers layers, FittedTree& fitted,
                     std::vector<int32_t>& ids, int32_t root = -1)
{
  auto junction = [&](LocalPoint xy) { return root >= 0 && fitted.nodes[root].xy == xy ? root : fitted.addNode(xy); };
  // The bend stack is identical in both orientations. At each end the
  // additional cuts are the distance to its existing pin and trunk span.
  auto horizontalFirst = [&](int32_t u, int32_t v) {
    auto cost = [&](int32_t a, int32_t b) {
      int32_t trunk = 0;
      if (root >= 0) {
        const auto& r = fitted.nodes[root];
        if (uniq_xy[u] == r.xy || uniq_xy[v] == r.xy) {
          const int32_t leg = uniq_xy[u] == r.xy ? a : b;
          trunk = std::abs(leg - clampInt(leg, r.lo, r.hi));
        }
      }
      return std::pair{spans[u].extra(a) + spans[v].extra(b), trunk};
    };
    return cost(layers.horizontal, layers.vertical) <= cost(layers.vertical, layers.horizontal);
  };
  ids.resize(uniq_xy.size());
  if (uniq_xy.size() == 2) {
    ids[0] = junction(uniq_xy[0]);
    ids[1] = junction(uniq_xy[1]);
    const auto [x, y] = uniq_xy[0];
    const auto [X, Y] = uniq_xy[1];
    if (x == X || y == Y) {
      fitted.connect(ids[0], ids[1], x == X ? layers.vertical : layers.horizontal);
    } else {
      const bool h = horizontalFirst(0, 1);
      const int32_t bend = fitted.addNode(h ? LocalPoint{X, y} : LocalPoint{x, Y});
      fitted.connect(ids[0], bend, h ? layers.horizontal : layers.vertical);
      fitted.connect(bend, ids[1], h ? layers.vertical : layers.horizontal);
    }
    return;
  }

  std::vector<std::pair<int32_t, int32_t>> mst_edges;
  buildExactL1Mst(uniq_xy, mst_edges);

  std::vector<std::pair<int32_t, int32_t>> verts = uniq_xy;
  struct RawSeg
  {
    std::pair<int32_t, int32_t> a;
    std::pair<int32_t, int32_t> b;
  };
  std::vector<RawSeg> raw_segs;
  raw_segs.reserve(mst_edges.size() * 2);
  for (const auto& [u, v] : mst_edges) {
    const auto a = uniq_xy[u];
    const auto b = uniq_xy[v];
    if (a.first == b.first || a.second == b.second) {
      raw_segs.push_back({a, b});
    } else {
      const bool rooted = root >= 0 && (a == fitted.nodes[root].xy || b == fitted.nodes[root].xy);
      const LocalPoint bend = !rooted || horizontalFirst(u, v) ? LocalPoint{b.first, a.second} : LocalPoint{a.first, b.second};
      verts.push_back(bend);
      raw_segs.push_back({a, bend});
      raw_segs.push_back({bend, b});
    }
  }
  std::sort(verts.begin(), verts.end());
  verts.erase(std::unique(verts.begin(), verts.end()), verts.end());
  auto vid = [&](const std::pair<int32_t, int32_t>& pt) -> int32_t {
    return static_cast<int32_t>(std::lower_bound(verts.begin(), verts.end(), pt) - verts.begin());
  };

  // Split collinear overlaps at intermediate vertices to keep the graph acyclic.
  std::vector<std::pair<int32_t, int32_t>> unit_edges;
  for (const auto& s : raw_segs) {
    if (s.a == s.b) {
      continue;
    }
    std::vector<int32_t> on_seg;
    if (s.a.second == s.b.second) {
      const int32_t xlo = std::min(s.a.first, s.b.first);
      const int32_t xhi = std::max(s.a.first, s.b.first);
      for (int32_t i = 0; i < static_cast<int32_t>(verts.size()); ++i) {
        if (verts[i].second == s.a.second && verts[i].first >= xlo && verts[i].first <= xhi) {
          on_seg.push_back(i);
        }
      }
      std::sort(on_seg.begin(), on_seg.end(), [&](int32_t i, int32_t j) { return verts[i].first < verts[j].first; });
    } else {
      const int32_t ylo = std::min(s.a.second, s.b.second);
      const int32_t yhi = std::max(s.a.second, s.b.second);
      for (int32_t i = 0; i < static_cast<int32_t>(verts.size()); ++i) {
        if (verts[i].first == s.a.first && verts[i].second >= ylo && verts[i].second <= yhi) {
          on_seg.push_back(i);
        }
      }
      std::sort(on_seg.begin(), on_seg.end(), [&](int32_t i, int32_t j) { return verts[i].second < verts[j].second; });
    }
    for (size_t k = 1; k < on_seg.size(); ++k) {
      const int32_t u = std::min(on_seg[k - 1], on_seg[k]);
      const int32_t v = std::max(on_seg[k - 1], on_seg[k]);
      if (u != v) {
        unit_edges.emplace_back(u, v);
      }
    }
  }
  std::sort(unit_edges.begin(), unit_edges.end());
  unit_edges.erase(std::unique(unit_edges.begin(), unit_edges.end()), unit_edges.end());

  Dsu dsu(static_cast<int32_t>(verts.size()));
  std::vector<std::pair<int32_t, int32_t>> tree_edges;
  for (const auto& [u, v] : unit_edges) {
    if (dsu.unite(u, v)) {
      tree_edges.emplace_back(u, v);
    }
  }
  std::vector<uint8_t> is_pin_v(verts.size(), 0);
  for (const auto& xy : uniq_xy) {
    is_pin_v[vid(xy)] = 1;
  }
  std::vector<std::vector<int32_t>> adj(verts.size());
  for (const auto& [u, v] : tree_edges) {
    adj[u].push_back(v);
    adj[v].push_back(u);
  }
  std::vector<int32_t> deg(verts.size(), 0);
  std::vector<uint8_t> alive(verts.size(), 1);
  std::vector<int32_t> q;
  for (size_t i = 0; i < verts.size(); ++i) {
    deg[i] = static_cast<int32_t>(adj[i].size());
    if (deg[i] <= 1 && !is_pin_v[i]) {
      q.push_back(static_cast<int32_t>(i));
    }
  }
  for (size_t h = 0; h < q.size(); ++h) {
    const int32_t u = q[h];
    if (!alive[u] || is_pin_v[u]) {
      continue;
    }
    alive[u] = 0;
    for (int32_t v : adj[u]) {
      if (alive[v] && --deg[v] == 1 && !is_pin_v[v]) {
        q.push_back(v);
      }
    }
  }

  std::vector<int32_t> nodes(verts.size(), -1);
  for (size_t i = 0; i < verts.size(); ++i) {
    if (alive[i]) {
      nodes[i] = junction(verts[i]);
    }
  }
  for (const auto& [u, v] : tree_edges) {
    if (alive[u] && alive[v]) {
      fitted.connect(nodes[u], nodes[v], verts[u].second == verts[v].second ? layers.horizontal : layers.vertical);
    }
  }
  for (size_t i = 0; i < uniq_xy.size(); ++i) {
    ids[i] = nodes[vid(uniq_xy[i])];
  }
}

// Only the wires just appended by the local MST are candidates. Terminal
// spans include all coincident pins and, at a reused root, its trunk stack.
void fitLocalTree(const std::vector<LocalPoint>& points, const std::vector<LocalSpan>& spans, LocalLayers layers, FittedTree& fitted, std::vector<int32_t>& ids,
                  int32_t root = -1)
{
  const int32_t bottom = std::min(layers.horizontal, layers.vertical);
  const int32_t upper = std::max(layers.horizontal, layers.vertical);
  const size_t first_wire = fitted.wires.size();
  const size_t first_node = fitted.nodes.size();
  const bool bottom_root = root < 0 || (fitted.nodes[root].lo == bottom && fitted.nodes[root].hi == bottom);
  appendLocalTree(points, spans, layers, fitted, ids, root);
  if (layers.max_jog_dbu <= 0 || !bottom_root) {
    return;
  }

  // Index only the new junctions plus the optional reused root. Count the
  // original upper-layer degree before modifying any wire in a chain.
  struct Endpoint
  {
    int32_t upper_degree = 0;
    bool low_pin = false;
    bool high_pin = false;
  };
  const size_t count = fitted.nodes.size() - first_node;
  std::vector<Endpoint> endpoints(count + (root >= 0));
  auto endpoint = [&](int32_t id) -> Endpoint& { return endpoints[id == root ? count : static_cast<size_t>(id) - first_node]; };
  for (size_t i = 0; i < ids.size(); ++i) {
    auto& end = endpoint(ids[i]);
    end.low_pin = spans[i].lo <= bottom;
    end.high_pin = spans[i].hi > bottom;
  }
  for (size_t i = first_wire; i < fitted.wires.size(); ++i) {
    const auto& wire = fitted.wires[i];
    if (wire.layer == upper) {
      ++endpoint(wire.u).upper_degree;
      ++endpoint(wire.v).upper_degree;
    }
  }
  auto eligible = [&](int32_t id) {
    const auto& end = endpoint(id);
    return end.upper_degree == 1 && !end.high_pin && (end.low_pin || fitted.nodes[id].lo == bottom);
  };
  for (size_t i = first_wire; i < fitted.wires.size(); ++i) {
    auto& wire = fitted.wires[i];
    if (wire.layer != upper || !eligible(wire.u) || !eligible(wire.v)) {
      continue;
    }
    auto& a = fitted.nodes[wire.u];
    auto& b = fitted.nodes[wire.v];
    const int64_t length = std::abs(int64_t{a.xy.first} - b.xy.first) + std::abs(int64_t{a.xy.second} - b.xy.second);
    if (length <= layers.max_jog_dbu) {
      wire.layer = bottom;
      // This was the only upper leg at either end. All other incident
      // wires, including any trunk at the root, are on the bottom layer.
      a.lo = a.hi = bottom;
      b.lo = b.hi = bottom;
    }
  }
}

void emitJunctions(FittedTree& fitted, ExactEgrNetRoute& out)
{
  size_t count = 0;
  for (const auto& node : fitted.nodes) {
    count += node.hi - node.lo + 1;
  }
  out.vertices.reserve(count);
  out.edges.reserve(count - 1);
  for (auto& node : fitted.nodes) {
    node.base = static_cast<int32_t>(out.vertices.size());
    for (int32_t l = node.lo; l <= node.hi; ++l) {
      out.vertices.push_back({node.xy.first, node.xy.second, static_cast<int8_t>(l)});
      if (l > node.lo) {
        out.edges.push_back({node.vertex(l - 1), node.vertex(l), 1});
      }
    }
  }
  for (const auto& [u, v, layer] : fitted.wires) {
    out.edges.push_back({fitted.nodes[u].vertex(layer), fitted.nodes[v].vertex(layer), 0});
  }
}

void attachPin(const NetRouteInput& in, int32_t p, int32_t max_layer, int16_t gx, int16_t gy, const FittedTree::Junction& node, ExactEgrNetRoute& out)
{
  const auto& ps = in.pins[p];
  const int8_t pl = static_cast<int8_t>(clampInt(ps.physical_layer, 0, max_layer));
  const int8_t access = static_cast<int8_t>(clampInt(pl, node.lo, node.hi));
  out.pins.push_back({in.skip_pin_names ? std::string{} : ps.name, node.xy.first, node.xy.second, gx, gy, pl, access, node.vertex(access), ps.is_driver});
}

void emitSingleGCellRoute(const ExactGrid3D& grid, const NetRouteInput& in, ExactEgrNetRoute& out)
{
  out.vertices.clear();
  out.edges.clear();
  out.pins.clear();
  out.grid_segs.clear();
  out.grid_vias.clear();

  const int32_t num_pins = static_cast<int32_t>(in.pins.size());
  if (num_pins == 0) {
    out.status = ExactEgrNetStatus::kExcluded;
    return;
  }
  const int16_t gx = static_cast<int16_t>(coordToGCell(grid.info.x_edges, in.pins[0].x_dbu));
  const int16_t gy = static_cast<int16_t>(coordToGCell(grid.info.y_edges, in.pins[0].y_dbu));

  // Intersect the cell-clipped copper independently on each axis. Even if
  // the boxes are disjoint in X, they may admit a single horizontal run.
  ExactEgrBBox common{INT32_MIN, INT32_MIN, INT32_MAX, INT32_MAX};
  int64_t sx = 0, sy = 0;
  for (const auto& p : in.pins) {
    sx += p.x_dbu;
    sy += p.y_dbu;
    const auto box = p.has_access_box ? p.access_box : ExactEgrBBox{p.x_dbu, p.y_dbu, p.x_dbu, p.y_dbu};
    common.xl = std::max(common.xl, box.xl);
    common.yl = std::max(common.yl, box.yl);
    common.xh = std::min(common.xh, box.xh);
    common.yh = std::min(common.yh, box.yh);
  }
  auto target = [&](int64_t sum, int32_t lo, int32_t hi) {
    // Preserve the two-box midpoint rule, including disjoint intervals.
    if (num_pins == 2 && in.pins[0].has_access_box && in.pins[1].has_access_box) {
      return static_cast<int32_t>((int64_t{lo} + hi) / 2);
    }
    const auto center = static_cast<int32_t>(sum / num_pins);
    return lo <= hi ? clampInt(center, lo, hi) : center;
  };
  const int32_t x = target(sx, common.xl, common.xh), y = target(sy, common.yl, common.yh);
  auto tap = [&](const ExactEgrPinSpec& p) { return p.has_access_box ? nearestTap(p.access_box, x, y) : LocalPoint{p.x_dbu, p.y_dbu}; };
  std::vector<LocalPoint> uniq_xy;
  uniq_xy.reserve(static_cast<size_t>(num_pins));
  for (const auto& p : in.pins) {
    uniq_xy.push_back(tap(p));
  }
  std::sort(uniq_xy.begin(), uniq_xy.end());
  uniq_xy.erase(std::unique(uniq_xy.begin(), uniq_xy.end()), uniq_xy.end());

  if (uniq_xy.size() <= 1) {
    // Coincident pins: emit kCoincident with one vertex per distinct physical layer.
    out.status = ExactEgrNetStatus::kCoincident;
    std::vector<int8_t> layers;
    layers.reserve(static_cast<size_t>(num_pins));
    for (const auto& p : in.pins) {
      layers.push_back(static_cast<int8_t>(clampInt(p.physical_layer, 0, static_cast<int32_t>(grid.info.all_layer_names.size()) - 1)));
    }
    std::sort(layers.begin(), layers.end());
    layers.erase(std::unique(layers.begin(), layers.end()), layers.end());
    for (int8_t l : layers) {
      out.vertices.push_back({uniq_xy[0].first, uniq_xy[0].second, l});
    }
    out.pins.reserve(static_cast<size_t>(num_pins));
    for (const auto& p : in.pins) {
      const int8_t pl = static_cast<int8_t>(clampInt(p.physical_layer, 0, static_cast<int32_t>(grid.info.all_layer_names.size()) - 1));
      const int32_t vi = static_cast<int32_t>(std::lower_bound(layers.begin(), layers.end(), pl) - layers.begin());
      out.pins.push_back({in.skip_pin_names ? std::string{} : p.name, uniq_xy.front().first, uniq_xy.front().second, gx, gy, pl, pl, vi, p.is_driver});
    }
    return;
  }

  // Single-GCell distinct pins: build and prune an orthogonal tree before assigning layers.
  out.status = ExactEgrNetStatus::kRouted;

  FittedTree fitted;
  std::vector<int32_t> ids;
  std::vector<LocalSpan> spans(uniq_xy.size());
  auto terminal = [&](const ExactEgrPinSpec& p) { return std::lower_bound(uniq_xy.begin(), uniq_xy.end(), tap(p)) - uniq_xy.begin(); };
  for (const auto& p : in.pins)
    spans[terminal(p)].include(p.physical_layer);
  fitLocalTree(uniq_xy, spans, localLayers(grid, in), fitted, ids);
  emitJunctions(fitted, out);
  out.pins.reserve(in.pins.size());
  for (int32_t p = 0; p < num_pins; ++p) {
    const auto& ps = in.pins[p];
    const auto i = terminal(ps);
    attachPin(in, p, static_cast<int32_t>(grid.info.all_layer_names.size()) - 1, gx, gy, fitted.nodes[ids[i]], out);
  }
}

void emitFitted3DRoute(const ExactGrid3D& grid, const CleanTree2D& tree, const std::vector<int32_t>& edge_active_layers, const NetRouteInput& in,
                       RoutingScratch& scratch, ExactEgrNetRoute& out)
{
  out.vertices.clear();
  out.edges.clear();
  out.pins.clear();
  out.grid_segs.clear();
  out.grid_vias.clear();
  out.status = ExactEgrNetStatus::kRouted;

  const int32_t m = static_cast<int32_t>(tree.nodes.size());
  const int32_t num_edges = static_cast<int32_t>(tree.edges.size());
  const int32_t bot_full = grid.info.bottom_active_layer;

  auto& nx_dbu = scratch.em_nx_dbu;
  auto& ny_dbu = scratch.em_ny_dbu;
  nx_dbu.resize(static_cast<size_t>(m));
  ny_dbu.resize(static_cast<size_t>(m));
  for (int32_t u = 0; u < m; ++u) {
    nx_dbu[u] = clampInt(grid.x_centers[tree.nodes[u].first], cellLo(grid.info.x_edges, tree.nodes[u].first), cellHi(grid.info.x_edges, tree.nodes[u].first));
    ny_dbu[u]
        = clampInt(grid.y_centers[tree.nodes[u].second], cellLo(grid.info.y_edges, tree.nodes[u].second), cellHi(grid.info.y_edges, tree.nodes[u].second));
  }

  const int32_t num_pins = static_cast<int32_t>(in.pins.size());
  auto& pin_head = scratch.em_pin_head;
  pin_head.assign(static_cast<size_t>(m) + 1, 0);
  for (int32_t p = 0; p < num_pins; ++p) {
    ++pin_head[tree.pin_to_node[p] + 1];
  }
  for (int32_t u = 0; u < m; ++u) {
    pin_head[u + 1] += pin_head[u];
  }
  auto& pin_flat = scratch.em_pin_flat;
  pin_flat.resize(static_cast<size_t>(pin_head[m]));
  auto& pin_cur = scratch.em_pin_cur;
  pin_cur.assign(pin_head.begin(), pin_head.begin() + m);
  for (int32_t p = 0; p < num_pins; ++p) {
    pin_flat[pin_cur[tree.pin_to_node[p]]++] = p;
  }

  auto& h_head = scratch.em_h_head;
  auto& v_head = scratch.em_v_head;
  auto& deg = scratch.em_deg;
  auto& single_edge = scratch.em_single_edge;
  h_head.assign(static_cast<size_t>(m) + 1, 0);
  v_head.assign(static_cast<size_t>(m) + 1, 0);
  deg.assign(static_cast<size_t>(m), 0);
  single_edge.assign(static_cast<size_t>(m), -1);
  for (int32_t ei = 0; ei < num_edges; ++ei) {
    const auto& e = tree.edges[ei];
    ++deg[e.u];
    ++deg[e.v];
    single_edge[e.u] = ei;
    single_edge[e.v] = ei;
    if (e.horizontal) {
      ++h_head[e.u + 1];
      ++h_head[e.v + 1];
    } else {
      ++v_head[e.u + 1];
      ++v_head[e.v + 1];
    }
  }
  for (int32_t u = 0; u < m; ++u) {
    h_head[u + 1] += h_head[u];
    v_head[u + 1] += v_head[u];
  }
  auto& h_flat = scratch.em_h_flat;
  auto& v_flat = scratch.em_v_flat;
  auto& h_cur = scratch.em_h_cur;
  auto& v_cur = scratch.em_v_cur;
  h_flat.resize(static_cast<size_t>(h_head[m]));
  v_flat.resize(static_cast<size_t>(v_head[m]));
  h_cur.assign(h_head.begin(), h_head.begin() + m);
  v_cur.assign(v_head.begin(), v_head.begin() + m);
  for (int32_t ei = 0; ei < num_edges; ++ei) {
    const auto& e = tree.edges[ei];
    if (e.horizontal) {
      h_flat[h_cur[e.u]++] = ei;
      h_flat[h_cur[e.v]++] = ei;
    } else {
      v_flat[v_cur[e.u]++] = ei;
      v_flat[v_cur[e.v]++] = ei;
    }
  }

  // Snap straight trunks along their normal axis to the median pin coordinate within each GCell.
  auto& vis = scratch.em_vis;
  auto& comp = scratch.em_comp;
  auto& vals = scratch.em_vals;
  vis.assign(static_cast<size_t>(m), 0);
  auto medianOf = [](std::vector<int32_t>& vec) -> int32_t {
    if (vec.empty()) {
      return 0;
    }
    const size_t mid = vec.size() / 2;
    std::nth_element(vec.begin(), vec.begin() + static_cast<std::ptrdiff_t>(mid), vec.end());
    return vec[mid];
  };
  for (int32_t u = 0; u < m; ++u) {
    if (vis[u] || h_head[u] == h_head[u + 1]) {
      continue;
    }
    comp.clear();
    vals.clear();
    comp.push_back(u);
    vis[u] = 1;
    for (size_t h = 0; h < comp.size(); ++h) {
      const int32_t cur = comp[h];
      for (int32_t pi = pin_head[cur]; pi < pin_head[cur + 1]; ++pi) {
        vals.push_back(in.pins[pin_flat[pi]].y_dbu);
      }
      for (int32_t hi = h_head[cur]; hi < h_head[cur + 1]; ++hi) {
        const auto& e = tree.edges[h_flat[hi]];
        const int32_t nb = e.u == cur ? e.v : e.u;
        if (!vis[nb]) {
          vis[nb] = 1;
          comp.push_back(nb);
        }
      }
    }
    if (!vals.empty()) {
      const int32_t gy = tree.nodes[u].second;
      const int32_t snapped_y = clampInt(medianOf(vals), cellLo(grid.info.y_edges, gy), cellHi(grid.info.y_edges, gy));
      for (int32_t cur : comp) {
        ny_dbu[cur] = snapped_y;
      }
    }
  }
  std::fill(vis.begin(), vis.end(), 0);
  for (int32_t u = 0; u < m; ++u) {
    if (vis[u] || v_head[u] == v_head[u + 1]) {
      continue;
    }
    comp.clear();
    vals.clear();
    comp.push_back(u);
    vis[u] = 1;
    for (size_t h = 0; h < comp.size(); ++h) {
      const int32_t cur = comp[h];
      for (int32_t pi = pin_head[cur]; pi < pin_head[cur + 1]; ++pi) {
        vals.push_back(in.pins[pin_flat[pi]].x_dbu);
      }
      for (int32_t vi = v_head[cur]; vi < v_head[cur + 1]; ++vi) {
        const auto& e = tree.edges[v_flat[vi]];
        const int32_t nb = e.u == cur ? e.v : e.u;
        if (!vis[nb]) {
          vis[nb] = 1;
          comp.push_back(nb);
        }
      }
    }
    if (!vals.empty()) {
      const int32_t gx = tree.nodes[u].first;
      const int32_t snapped_x = clampInt(medianOf(vals), cellLo(grid.info.x_edges, gx), cellHi(grid.info.x_edges, gx));
      for (int32_t cur : comp) {
        nx_dbu[cur] = snapped_x;
      }
    }
  }

  // Project leaf endpoints axially to real pin coordinates inside their GCells.
  for (int32_t u = 0; u < m; ++u) {
    if (deg[u] != 1 || pin_head[u] == pin_head[u + 1] || single_edge[u] < 0) {
      continue;
    }
    const auto& e = tree.edges[single_edge[u]];
    vals.clear();
    if (e.horizontal) {
      for (int32_t pi = pin_head[u]; pi < pin_head[u + 1]; ++pi) {
        vals.push_back(in.pins[pin_flat[pi]].x_dbu);
      }
      const int32_t gx = tree.nodes[u].first;
      nx_dbu[u] = clampInt(medianOf(vals), cellLo(grid.info.x_edges, gx), cellHi(grid.info.x_edges, gx));
    } else {
      for (int32_t pi = pin_head[u]; pi < pin_head[u + 1]; ++pi) {
        vals.push_back(in.pins[pin_flat[pi]].y_dbu);
      }
      const int32_t gy = tree.nodes[u].second;
      ny_dbu[u] = clampInt(medianOf(vals), cellLo(grid.info.y_edges, gy), cellHi(grid.info.y_edges, gy));
    }
  }

  auto& node_lo_a = scratch.em_node_lo_a;
  auto& node_hi_a = scratch.em_node_hi_a;
  auto& node_wire_mask = scratch.em_node_wire_mask;
  node_lo_a.assign(static_cast<size_t>(m), INT32_MAX);
  node_hi_a.assign(static_cast<size_t>(m), INT32_MIN);
  node_wire_mask.assign(static_cast<size_t>(m), 0u);
  out.grid_segs.reserve(static_cast<size_t>(num_edges));
  for (int32_t ei = 0; ei < num_edges; ++ei) {
    const auto& e = tree.edges[ei];
    const int32_t a = edge_active_layers[ei];
    node_lo_a[e.u] = std::min(node_lo_a[e.u], a);
    node_hi_a[e.u] = std::max(node_hi_a[e.u], a);
    node_lo_a[e.v] = std::min(node_lo_a[e.v], a);
    node_hi_a[e.v] = std::max(node_hi_a[e.v], a);
    if (a >= 0 && a < 32) {
      node_wire_mask[e.u] |= (1u << static_cast<uint32_t>(a));
      node_wire_mask[e.v] |= (1u << static_cast<uint32_t>(a));
    }
    out.grid_segs.push_back({static_cast<uint16_t>(tree.nodes[e.u].first), static_cast<uint16_t>(tree.nodes[e.u].second),
                             static_cast<uint16_t>(tree.nodes[e.v].first), static_cast<uint16_t>(tree.nodes[e.v].second), static_cast<int8_t>(a),
                             static_cast<uint8_t>(e.horizontal ? 1 : 0)});
  }

  // Compute pass-through demand from the original trunk alone, before any local wires.
  auto& fitted = scratch.fitted;
  fitted.nodes.clear();
  fitted.wires.clear();
  fitted.nodes.reserve(tree.nodes.size() + in.pins.size());
  fitted.wires.reserve(tree.edges.size() + in.pins.size());
  fitted.pin_nodes.resize(in.pins.size());
  for (int32_t u = 0; u < m; ++u) {
    fitted.addNode({nx_dbu[u], ny_dbu[u]});
    if (node_lo_a[u] == INT32_MAX) {
      fitted.nodes[u].lo = fitted.nodes[u].hi = bot_full + in.min_active_layer;
      continue;
    }
    fitted.nodes[u].lo = bot_full + node_lo_a[u];
    fitted.nodes[u].hi = bot_full + node_hi_a[u];
    for (int32_t a = node_lo_a[u] + 1; a < node_hi_a[u]; ++a) {
      if (a >= 32 || (node_wire_mask[u] & (1u << static_cast<uint32_t>(a))) == 0) {
        out.grid_vias.push_back({static_cast<uint16_t>(tree.nodes[u].first), static_cast<uint16_t>(tree.nodes[u].second), static_cast<int8_t>(a)});
      }
    }
  }

  const auto layers = localLayers(grid, in);
  auto& projections = scratch.projections;
  projections.clear();
  auto& local = scratch.local_points;
  auto& ids = scratch.local_ids;
  for (int32_t u = 0; u < m; ++u) {
    const auto [vx, vy] = fitted.nodes[u].xy;
    local.clear();
    auto& taps = scratch.local_taps;
    taps.clear();
    LocalSpan root_span{fitted.nodes[u].lo, fitted.nodes[u].hi};
    int32_t local_end = pin_head[u];
    for (int32_t i = pin_head[u]; i < pin_head[u + 1]; ++i) {
      const int32_t p = pin_flat[i];
      const auto& ps = in.pins[p];
      const auto box = ps.has_access_box ? ps.access_box : ExactEgrBBox{ps.x_dbu, ps.y_dbu, ps.x_dbu, ps.y_dbu};
      const auto [px, py] = nearestTap(box, vx, vy);
      if (px == vx && py == vy) {
        root_span.include(ps.physical_layer);
        fitted.pin_nodes[p] = u;
        continue;
      }
      std::tuple<int64_t, bool, int32_t, int32_t> best{INT64_MAX, true, INT32_MAX, -1};
      int32_t best_axis = 0;
      auto consider = [&](int32_t ei) {
        const auto& e = tree.edges[ei];
        // If copper already reaches the junction along this axis, clamping
        // to the open interval would force a split. Still try the other axis.
        if (e.horizontal ? px == vx : py == vy) {
          return;
        }
        const int32_t w = e.u == u ? e.v : e.u;
        const int32_t start = e.horizontal ? vx : vy;
        const int32_t end = e.horizontal ? nx_dbu[w] : ny_dbu[w];
        const int32_t lo = std::max(e.horizontal ? box.xl : box.yl, std::min(start, end) + 1);
        const int32_t hi = std::min(e.horizontal ? box.xh : box.yh, std::max(start, end) - 1);
        if (lo > hi) {
          return;
        }
        const int64_t distance = std::abs(e.horizontal ? int64_t{py} - vy : int64_t{px} - vx);
        const int32_t stub = e.horizontal ? layers.vertical : layers.horizontal;
        const auto score = std::make_tuple(distance, stub > bot_full + edge_active_layers[ei], stub, ei);
        if (score < best) {
          best = score;
          best_axis = clampInt(e.horizontal ? ps.x_dbu : ps.y_dbu, lo, hi);
        }
      };
      for (int32_t j = h_head[u]; j < h_head[u + 1]; ++j) {
        consider(h_flat[j]);
      }
      for (int32_t j = v_head[u]; j < v_head[u + 1]; ++j) {
        consider(v_flat[j]);
      }
      const int32_t ei = std::get<3>(best);
      if (ei >= 0) {
        const bool h = tree.edges[ei].horizontal;
        projections.push_back({ei, best_axis, h ? py : px, p});
      } else {
        pin_flat[local_end++] = p;
        taps.emplace_back(px, py);
        local.emplace_back(px, py);
      }
    }
    if (!local.empty()) {
      // Non-projecting terminals lie in the closed half-plane opposite each incident
      // trunk ray. Their rectilinear bounding box therefore excludes all open rays
      // and their perpendicular stubs. Only the root is shared with the trunk.
      local.emplace_back(vx, vy);
      std::sort(local.begin(), local.end());
      local.erase(std::unique(local.begin(), local.end()), local.end());
      auto& spans = scratch.local_spans;
      spans.assign(local.size(), {});
      auto terminal = [&](LocalPoint xy) { return static_cast<int32_t>(std::lower_bound(local.begin(), local.end(), xy) - local.begin()); };
      spans[terminal({vx, vy})] = root_span;
      for (int32_t i = pin_head[u]; i < local_end; ++i) {
        const int32_t p = pin_flat[i];
        const int32_t index = terminal(taps[i - pin_head[u]]);
        spans[index].include(in.pins[p].physical_layer);
        fitted.pin_nodes[p] = index;
      }
      fitLocalTree(local, spans, layers, fitted, ids, u);
      for (int32_t i = pin_head[u]; i < local_end; ++i) {
        auto& node = fitted.pin_nodes[pin_flat[i]];
        node = ids[node];
      }
    }
  }

  // Group both endpoints' projections together. Each distinct foot splits the trunk
  // once, and each side of its normal is a single chain, even for coincident pins.
  std::sort(projections.begin(), projections.end(),
            [](const PinProjection& a, const PinProjection& b) { return std::tie(a.edge, a.axial, a.normal) < std::tie(b.edge, b.axial, b.normal); });
  size_t i = 0;
  for (int32_t ei = 0; ei < num_edges; ++ei) {
    const auto& e = tree.edges[ei];
    const int32_t trunk = bot_full + edge_active_layers[ei];
    const int32_t stub = e.horizontal ? layers.vertical : layers.horizontal;
    const int32_t normal = e.horizontal ? ny_dbu[e.u] : nx_dbu[e.u];
    int32_t prev = e.u, end = e.v;
    if (i < projections.size() && projections[i].edge == ei && (e.horizontal ? nx_dbu[prev] > nx_dbu[end] : ny_dbu[prev] > ny_dbu[end])) {
      std::swap(prev, end);
    }
    while (i < projections.size() && projections[i].edge == ei) {
      const int32_t axis = projections[i].axial;
      const int32_t foot = fitted.addNode(e.horizontal ? LocalPoint{axis, normal} : LocalPoint{normal, axis});
      fitted.connect(prev, foot, trunk);
      prev = foot;
      const size_t first = i;
      while (i < projections.size() && projections[i].edge == ei && projections[i].axial == axis) {
        ++i;
      }
      size_t mid = first;
      while (mid < i && projections[mid].normal < normal) {
        ++mid;
      }
      // A shared side is one stub. Never shorten a longer run by moving
      // individual links, or let a distant pin on the other side veto it.
      bool high_at_foot = false;
      for (size_t j = mid; j < i && projections[j].normal == normal; ++j) {
        high_at_foot |= in.pins[projections[j].pin].physical_layer > bot_full;
      }
      auto sideLayer = [&](size_t begin, size_t end) {
        if (layers.max_jog_dbu <= 0 || trunk != bot_full || stub <= bot_full || high_at_foot) {
          return stub;
        }
        for (size_t j = begin; j < end; ++j) {
          const auto& tap = projections[j];
          if (in.pins[tap.pin].physical_layer > bot_full || std::abs(int64_t{tap.normal} - normal) > layers.max_jog_dbu) {
            return stub;
          }
        }
        return bot_full;
      };
      auto extend = [&](size_t k, int32_t last, int32_t layer) {
        const auto& projection = projections[k];
        const LocalPoint xy = e.horizontal ? LocalPoint{axis, projection.normal} : LocalPoint{projection.normal, axis};
        if (fitted.nodes[last].xy != xy) {
          const int32_t next = fitted.addNode(xy);
          fitted.connect(last, next, layer);
          last = next;
        }
        fitted.pin_nodes[projection.pin] = last;
        return last;
      };
      const int32_t negative_layer = sideLayer(first, mid);
      const int32_t positive_layer = sideLayer(mid, i);
      int32_t last = foot;
      for (size_t k = mid; k > first; --k) {
        last = extend(k - 1, last, negative_layer);
      }
      last = foot;
      for (size_t k = mid; k < i; ++k) {
        last = extend(k, last, positive_layer);
      }
    }
    fitted.connect(prev, end, trunk);
  }
  emitJunctions(fitted, out);
  out.pins.reserve(in.pins.size());
  for (int32_t p = 0; p < num_pins; ++p) {
    const auto [gx, gy] = tree.nodes[tree.pin_to_node[p]];
    attachPin(in, p, static_cast<int32_t>(grid.info.all_layer_names.size()) - 1, static_cast<int16_t>(gx), static_cast<int16_t>(gy),
              fitted.nodes[fitted.pin_nodes[p]], out);
  }
}

// Route a single net from 2D topology through 3D layer assignment and coordinate fitting.
ExactEgrNetRoute routeSingleNet(const ExactGrid3D& grid, const ExactEgrConfig& cfg, const NetRouteInput& in, const SelfUsageDelta* self_minus,
                                bool allow_outbox_detour, bool allow_macro_astar, RoutingScratch& scratch, const Grid2DCostCache* cost_cache = nullptr,
                                FluteTopoCache* topo_cache = nullptr, int32_t topo_tid = 0, bool store_topo = false)
{
  ExactEgrNetRoute out;
  out.net_id = in.net_id;
  if (!in.skip_pin_names) {
    out.name = in.name;
  }
  out.is_clock = in.is_clock;
  out.track_demand_units = in.track_demand_units;

  if (in.is_excluded || in.pins.empty()) {
    out.status = ExactEgrNetStatus::kExcluded;
    return out;
  }
  if (in.is_clock && (!cfg.route_clock_nets || in.has_fixed_preroute)) {
    out.status = ExactEgrNetStatus::kExcluded;
    return out;
  }

  const int32_t num_pins = static_cast<int32_t>(in.pins.size());
  auto& pin_gcells = scratch.pin_gcells;
  pin_gcells.resize(static_cast<size_t>(num_pins));
  int32_t driver_pin_idx = -1;
  scratch.uniq_gcells.clear();
  scratch.uniq_gcells.reserve(static_cast<size_t>(num_pins));
  for (int32_t p = 0; p < num_pins; ++p) {
    const int32_t gx = coordToGCell(grid.info.x_edges, in.pins[p].x_dbu);
    const int32_t gy = coordToGCell(grid.info.y_edges, in.pins[p].y_dbu);
    pin_gcells[p] = {gx, gy};
    scratch.uniq_gcells.emplace_back(gx, gy);
    if (in.pins[p].is_driver && driver_pin_idx < 0) {
      driver_pin_idx = p;
    }
  }
  std::sort(scratch.uniq_gcells.begin(), scratch.uniq_gcells.end());
  scratch.uniq_gcells.erase(std::unique(scratch.uniq_gcells.begin(), scratch.uniq_gcells.end()), scratch.uniq_gcells.end());

  const int32_t num_uniq = static_cast<int32_t>(scratch.uniq_gcells.size());
  if (num_uniq <= 1) {
    emitSingleGCellRoute(grid, in, out);
    return out;
  }

  out.is_giant = (num_uniq > cfg.giant_net_threshold);

  // Build 2D topology: exact median for 3 pins, FLUTE up to giant_net_threshold, L1 MST above.
  scratch.topo_nodes = scratch.uniq_gcells;
  scratch.topo_edges.clear();
  if (num_uniq == 2) {
    scratch.topo_edges.emplace_back(0, 1);
  } else if (num_uniq == 3) {
    int32_t xs[3] = {scratch.uniq_gcells[0].first, scratch.uniq_gcells[1].first, scratch.uniq_gcells[2].first};
    int32_t ys[3] = {scratch.uniq_gcells[0].second, scratch.uniq_gcells[1].second, scratch.uniq_gcells[2].second};
    std::sort(xs, xs + 3);
    std::sort(ys, ys + 3);
    const std::pair<int32_t, int32_t> steiner{xs[1], ys[1]};
    int32_t sid = -1;
    for (int32_t i = 0; i < 3; ++i) {
      if (scratch.topo_nodes[i] == steiner) {
        sid = i;
        break;
      }
    }
    if (sid < 0) {
      sid = 3;
      scratch.topo_nodes.push_back(steiner);
    }
    for (int32_t i = 0; i < 3; ++i) {
      if (i != sid) {
        scratch.topo_edges.emplace_back(i, sid);
      }
    }
  } else if (!out.is_giant) {
    if (topo_cache == nullptr || store_topo || !topo_cache->tryLoad(in.net_id, scratch.topo_nodes, scratch.topo_edges)) {
      scratch.flute_x.resize(static_cast<size_t>(num_uniq));
      scratch.flute_y.resize(static_cast<size_t>(num_uniq));
      for (int32_t i = 0; i < num_uniq; ++i) {
        scratch.flute_x[i] = static_cast<int>(scratch.uniq_gcells[i].first);
        scratch.flute_y[i] = static_cast<int>(scratch.uniq_gcells[i].second);
      }
      struct FluteGuard
      {
        Flute::Tree tree;
        ~FluteGuard() { Flute::free_tree(tree); }
      } fg{Flute::flute(num_uniq, scratch.flute_x.data(), scratch.flute_y.data(), clampInt(cfg.flute_accuracy, 1, 18))};
      const int32_t n_br = 2 * fg.tree.deg - 2;
      scratch.flute_uniq_nodes.clear();
      scratch.flute_uniq_nodes.reserve(static_cast<size_t>(n_br) + scratch.uniq_gcells.size());
      for (int32_t i = 0; i < n_br; ++i) {
        const int32_t bx = clampInt(fg.tree.branch[i].x, 0, grid.info.nx - 1);
        const int32_t by = clampInt(fg.tree.branch[i].y, 0, grid.info.ny - 1);
        scratch.flute_uniq_nodes.emplace_back(bx, by);
      }
      scratch.flute_uniq_nodes.insert(scratch.flute_uniq_nodes.end(), scratch.uniq_gcells.begin(), scratch.uniq_gcells.end());
      std::sort(scratch.flute_uniq_nodes.begin(), scratch.flute_uniq_nodes.end());
      scratch.flute_uniq_nodes.erase(std::unique(scratch.flute_uniq_nodes.begin(), scratch.flute_uniq_nodes.end()), scratch.flute_uniq_nodes.end());
      auto nid = [&](int32_t x, int32_t y) -> int32_t {
        return static_cast<int32_t>(std::lower_bound(scratch.flute_uniq_nodes.begin(), scratch.flute_uniq_nodes.end(), std::make_pair(x, y))
                                    - scratch.flute_uniq_nodes.begin());
      };
      scratch.dsu.reset(static_cast<int32_t>(scratch.flute_uniq_nodes.size()));
      for (int32_t i = 0; i < n_br; ++i) {
        const auto& b = fg.tree.branch[i];
        const auto& nb = fg.tree.branch[b.n];
        const int32_t u = nid(clampInt(b.x, 0, grid.info.nx - 1), clampInt(b.y, 0, grid.info.ny - 1));
        const int32_t v = nid(clampInt(nb.x, 0, grid.info.nx - 1), clampInt(nb.y, 0, grid.info.ny - 1));
        if (u != v && scratch.dsu.unite(u, v)) {
          scratch.topo_edges.emplace_back(u, v);
        }
      }
      scratch.topo_nodes.swap(scratch.flute_uniq_nodes);
      if (topo_cache != nullptr && store_topo) {
        topo_cache->store(in.net_id, topo_tid, scratch.topo_nodes, scratch.topo_edges);
      }
    }
  } else {
    buildExactL1Mst(scratch.uniq_gcells, scratch.topo_edges);
  }

  const double demand_tracks = static_cast<double>(in.track_demand_units) / static_cast<double>(kExactEgrTrackUnit);
  const bool can_use_cache = (cost_cache != nullptr && self_minus == nullptr && in.min_active_layer == 0 && in.max_active_layer == grid.num_active_layers - 1
                              && in.track_demand_units == static_cast<uint8_t>(kExactEgrTrackUnit));
  Grid2DCostEvaluator eval{grid, cfg, self_minus, in.min_active_layer, in.max_active_layer, demand_tracks, can_use_cache ? cost_cache : nullptr};
  const bool edge_outbox = allow_outbox_detour && !out.is_giant;

  if (num_uniq == 2 && scratch.topo_edges.size() == 1) {
    const auto a = scratch.topo_nodes[0];
    const auto b = scratch.topo_nodes[1];
    SimplePath2D simple;
    scratch.routed_2d.clear();
    routeTwoPin2D(eval, a.first, a.second, b.first, b.second, edge_outbox, allow_macro_astar, scratch, scratch.routed_2d, &simple);
    if (simple.valid) {
      buildCleanTreeFromSimple2Pin(grid, cfg, simple, pin_gcells, driver_pin_idx, in.min_active_layer, in.max_active_layer,
                                   can_use_cache ? cost_cache : nullptr, scratch.clean2d);
    } else {
      collapseToClean2DTree(grid, cfg, scratch.routed_2d, pin_gcells, driver_pin_idx, in.min_active_layer, in.max_active_layer, scratch, scratch.clean2d,
                            can_use_cache ? cost_cache : nullptr);
    }
  } else {
    auto& routed_2d = scratch.routed_2d;
    routed_2d.clear();
    routed_2d.reserve(scratch.topo_edges.size() * 8);
    for (const auto& [u, v] : scratch.topo_edges) {
      const auto a = scratch.topo_nodes[u];
      const auto b = scratch.topo_nodes[v];
      routeTwoPin2D(eval, a.first, a.second, b.first, b.second, edge_outbox, allow_macro_astar, scratch, routed_2d);
    }
    collapseToClean2DTree(grid, cfg, routed_2d, pin_gcells, driver_pin_idx, in.min_active_layer, in.max_active_layer, scratch, scratch.clean2d,
                          can_use_cache ? cost_cache : nullptr);
  }

  assignLayersTreeDP(grid, cfg, self_minus, scratch.clean2d, in.pins, in.min_active_layer, in.max_active_layer, demand_tracks, in.is_clock, in.criticality,
                     scratch, scratch.edge_layers);

  emitFitted3DRoute(grid, scratch.clean2d, scratch.edge_layers, in, scratch, out);
  return out;
}

struct Coord3D
{
  int32_t x = 0;
  int32_t y = 0;
  int8_t layer = 0;

  bool operator==(const Coord3D& o) const { return x == o.x && y == o.y && layer == o.layer; }
  bool operator<(const Coord3D& o) const { return std::tie(layer, x, y) < std::tie(o.layer, o.x, o.y); }

  struct Hash
  {
    size_t operator()(const Coord3D& c) const noexcept
    {
      const uint64_t h1 = static_cast<uint64_t>(static_cast<uint32_t>(c.x)) * 0x9e3779b97f4a7c15ULL;
      const uint64_t h2 = static_cast<uint64_t>(static_cast<uint32_t>(c.y)) * 0xbf58476d1ce4e5b9ULL;
      const uint64_t h3 = static_cast<uint64_t>(static_cast<uint8_t>(c.layer)) * 0x94d049bb133111ebULL;
      uint64_t h = h1 ^ (h2 + 0x9e3779b97f4a7c15ULL + (h1 << 6) + (h1 >> 2)) ^ h3;
      h ^= h >> 30;
      h *= 0xbf58476d1ce4e5b9ULL;
      h ^= h >> 27;
      return static_cast<size_t>(h);
    }
  };
};

struct RawEdge3D
{
  Coord3D a;
  Coord3D b;
  int8_t kind = 0;  // 0 = wire, 1 = adjacent-layer via
  bool is_fixed = false;
};

struct NormalizedTree3D
{
  std::vector<ExactEgrRouteVertex> vertices;
  std::vector<ExactEgrRouteEdge> edges;
  std::vector<uint8_t> edge_is_fixed;
  std::unordered_map<Coord3D, int32_t, Coord3D::Hash> coord_to_vid;
  bool valid = false;
};

void appendOrthogonalWire3D(std::vector<RawEdge3D>& edges, Coord3D a, Coord3D b, bool is_fixed)
{
  if (a == b) {
    return;
  }
  if (a.layer != b.layer) {
    const int32_t lo = std::min<int32_t>(a.layer, b.layer);
    const int32_t hi = std::max<int32_t>(a.layer, b.layer);
    for (int32_t l = lo; l < hi; ++l) {
      edges.push_back({{a.x, a.y, static_cast<int8_t>(l)}, {a.x, a.y, static_cast<int8_t>(l + 1)}, 1, is_fixed});
    }
    a.layer = b.layer;
  }
  if (a.x != b.x && a.y != b.y) {
    const Coord3D corner{b.x, a.y, a.layer};
    edges.push_back({a, corner, 0, is_fixed});
    edges.push_back({corner, b, 0, is_fixed});
  } else if (a.x != b.x || a.y != b.y) {
    edges.push_back({a, b, 0, is_fixed});
  }
}

// Collapse a 3D rectilinear graph into a connected acyclic tree with unique coordinates.
// Prefer fixed edges over dynamic edges when breaking cycles, prune non-required leaves, and merge
// collinear degree-2 wire vertices of matching fixed/dynamic provenance.
NormalizedTree3D normalize3DGraphToTree(const std::vector<Coord3D>& required_coords, const std::vector<RawEdge3D>& raw_edges)
{
  NormalizedTree3D out;
  std::vector<Coord3D> all_coords = required_coords;
  all_coords.reserve(required_coords.size() + raw_edges.size() * 2);
  for (const auto& e : raw_edges) {
    all_coords.push_back(e.a);
    all_coords.push_back(e.b);
  }
  if (all_coords.empty()) {
    return out;
  }
  std::sort(all_coords.begin(), all_coords.end());
  all_coords.erase(std::unique(all_coords.begin(), all_coords.end()), all_coords.end());

  std::unordered_map<Coord3D, int32_t, Coord3D::Hash> base_id;
  base_id.reserve(all_coords.size() * 2 + 8);
  for (int32_t i = 0; i < static_cast<int32_t>(all_coords.size()); ++i) {
    base_id.emplace(all_coords[i], i);
  }

  // Split collinear overlapping wires at every incident vertex.
  struct LineKey
  {
    int8_t layer = 0;
    int32_t coord = 0;
    bool operator==(const LineKey& o) const { return layer == o.layer && coord == o.coord; }
  };
  struct LineKeyHash
  {
    size_t operator()(const LineKey& k) const noexcept
    {
      return static_cast<size_t>((static_cast<uint64_t>(static_cast<uint8_t>(k.layer)) << 33)
                                 ^ (static_cast<uint64_t>(static_cast<uint32_t>(k.coord)) * 0x9e3779b97f4a7c15ULL));
    }
  };
  std::unordered_map<LineKey, std::vector<std::pair<int32_t, int32_t>>, LineKeyHash> h_pts;
  std::unordered_map<LineKey, std::vector<std::pair<int32_t, int32_t>>, LineKeyHash> v_pts;
  for (int32_t i = 0; i < static_cast<int32_t>(all_coords.size()); ++i) {
    const auto& c = all_coords[i];
    h_pts[{c.layer, c.y}].emplace_back(c.x, i);
    v_pts[{c.layer, c.x}].emplace_back(c.y, i);
  }
  for (auto& [_, vec] : h_pts) {
    std::sort(vec.begin(), vec.end());
  }
  for (auto& [_, vec] : v_pts) {
    std::sort(vec.begin(), vec.end());
  }

  struct AtomicEdge
  {
    int32_t u = 0;
    int32_t v = 0;
    int8_t kind = 0;
    bool is_fixed = false;
    int64_t len = 0;
  };
  std::unordered_map<uint64_t, AtomicEdge> atomic_map;
  atomic_map.reserve(raw_edges.size() * 2 + 16);
  auto addAtomic = [&](int32_t a, int32_t b, int8_t kind, bool is_fixed) {
    if (a == b) {
      return;
    }
    const int32_t u = std::min(a, b);
    const int32_t v = std::max(a, b);
    const uint64_t key = (static_cast<uint64_t>(static_cast<uint32_t>(u)) << 32) | static_cast<uint32_t>(v);
    auto it = atomic_map.find(key);
    if (it != atomic_map.end()) {
      it->second.is_fixed = it->second.is_fixed || is_fixed;
      return;
    }
    const auto& cu = all_coords[u];
    const auto& cv = all_coords[v];
    const int64_t len = (kind == 0) ? (std::abs(static_cast<int64_t>(cu.x) - cv.x) + std::abs(static_cast<int64_t>(cu.y) - cv.y)) : 1;
    atomic_map.emplace(key, AtomicEdge{u, v, kind, is_fixed, len});
  };

  for (const auto& e : raw_edges) {
    if (e.a == e.b) {
      continue;
    }
    if (e.kind == 1) {
      if (e.a.x == e.b.x && e.a.y == e.b.y && std::abs(static_cast<int32_t>(e.a.layer) - static_cast<int32_t>(e.b.layer)) == 1) {
        addAtomic(base_id.at(e.a), base_id.at(e.b), 1, e.is_fixed);
      }
      continue;
    }
    if (e.a.layer != e.b.layer) {
      continue;
    }
    if (e.a.y == e.b.y) {
      const int32_t lo = std::min(e.a.x, e.b.x);
      const int32_t hi = std::max(e.a.x, e.b.x);
      const auto& pts = h_pts.at({e.a.layer, e.a.y});
      auto it = std::lower_bound(pts.begin(), pts.end(), std::make_pair(lo, -1));
      int32_t prev_id = -1;
      for (; it != pts.end() && it->first <= hi; ++it) {
        if (prev_id >= 0) {
          addAtomic(prev_id, it->second, 0, e.is_fixed);
        }
        prev_id = it->second;
      }
    } else if (e.a.x == e.b.x) {
      const int32_t lo = std::min(e.a.y, e.b.y);
      const int32_t hi = std::max(e.a.y, e.b.y);
      const auto& pts = v_pts.at({e.a.layer, e.a.x});
      auto it = std::lower_bound(pts.begin(), pts.end(), std::make_pair(lo, -1));
      int32_t prev_id = -1;
      for (; it != pts.end() && it->first <= hi; ++it) {
        if (prev_id >= 0) {
          addAtomic(prev_id, it->second, 0, e.is_fixed);
        }
        prev_id = it->second;
      }
    }
  }

  std::vector<AtomicEdge> candidates;
  candidates.reserve(atomic_map.size());
  for (const auto& [_, ae] : atomic_map) {
    candidates.push_back(ae);
  }
  std::sort(candidates.begin(), candidates.end(), [](const AtomicEdge& a, const AtomicEdge& b) {
    const int32_t fa = a.is_fixed ? 0 : 1;
    const int32_t fb = b.is_fixed ? 0 : 1;
    if (fa != fb) {
      return fa < fb;
    }
    if (a.kind != b.kind) {
      return a.kind < b.kind;
    }
    if (a.len != b.len) {
      return a.len < b.len;
    }
    if (a.u != b.u) {
      return a.u < b.u;
    }
    return a.v < b.v;
  });

  const int32_t nv = static_cast<int32_t>(all_coords.size());
  Dsu dsu(nv);
  struct AdjItem
  {
    int32_t to = 0;
    int8_t kind = 0;
    bool is_fixed = false;
  };
  std::vector<std::vector<AdjItem>> adj(static_cast<size_t>(nv));
  for (const auto& ae : candidates) {
    if (dsu.unite(ae.u, ae.v)) {
      adj[ae.u].push_back({ae.v, ae.kind, ae.is_fixed});
      adj[ae.v].push_back({ae.u, ae.kind, ae.is_fixed});
    }
  }

  std::vector<uint8_t> is_req(static_cast<size_t>(nv), 0);
  int32_t first_req = -1;
  for (const auto& c : required_coords) {
    const int32_t id = base_id.at(c);
    is_req[id] = 1;
    if (first_req < 0) {
      first_req = id;
    }
  }
  if (first_req < 0) {
    return out;
  }
  const int32_t req_root = dsu.find(first_req);
  for (int32_t i = 0; i < nv; ++i) {
    if (is_req[i] && dsu.find(i) != req_root) {
      return out;  // Disconnected required vertices.
    }
  }

  // Keep only the required component and prune non-required leaves.
  std::vector<uint8_t> alive(static_cast<size_t>(nv), 0);
  std::vector<int32_t> deg(static_cast<size_t>(nv), 0);
  std::vector<int32_t> q;
  for (int32_t i = 0; i < nv; ++i) {
    if (dsu.find(i) == req_root) {
      alive[i] = 1;
      deg[i] = static_cast<int32_t>(adj[i].size());
      if (deg[i] <= 1 && !is_req[i]) {
        q.push_back(i);
      }
    }
  }
  for (size_t head = 0; head < q.size(); ++head) {
    const int32_t u = q[head];
    if (!alive[u] || is_req[u]) {
      continue;
    }
    alive[u] = 0;
    for (const auto& nb : adj[u]) {
      if (alive[nb.to] && --deg[nb.to] == 1 && !is_req[nb.to]) {
        q.push_back(nb.to);
      }
    }
  }

  // Contract collinear degree-2 non-required wire vertices when both incident edges share layer, axis, and provenance.
  for (int32_t i = 0; i < nv; ++i) {
    if (!alive[i]) {
      adj[i].clear();
      continue;
    }
    std::erase_if(adj[i], [&](const AdjItem& item) { return !alive[item.to]; });
  }
  for (int32_t u = 0; u < nv; ++u) {
    if (!alive[u] || is_req[u] || adj[u].size() != 2) {
      continue;
    }
    const AdjItem a = adj[u][0];
    const AdjItem b = adj[u][1];
    if (a.kind != 0 || b.kind != 0 || a.is_fixed != b.is_fixed || a.to == b.to) {
      continue;
    }
    const auto& cu = all_coords[u];
    const auto& ca = all_coords[a.to];
    const auto& cb = all_coords[b.to];
    const bool same_h = (ca.layer == cu.layer && cb.layer == cu.layer && ca.y == cu.y && cb.y == cu.y);
    const bool same_v = (ca.layer == cu.layer && cb.layer == cu.layer && ca.x == cu.x && cb.x == cu.x);
    if (!same_h && !same_v) {
      continue;
    }
    alive[u] = 0;
    adj[u].clear();
    for (auto& item : adj[a.to]) {
      if (item.to == u) {
        item.to = b.to;
        break;
      }
    }
    for (auto& item : adj[b.to]) {
      if (item.to == u) {
        item.to = a.to;
        break;
      }
    }
  }

  std::vector<int32_t> remap(static_cast<size_t>(nv), -1);
  for (int32_t i = 0; i < nv; ++i) {
    if (alive[i]) {
      remap[i] = static_cast<int32_t>(out.vertices.size());
      out.vertices.push_back({all_coords[i].x, all_coords[i].y, all_coords[i].layer});
      out.coord_to_vid.emplace(all_coords[i], remap[i]);
    }
  }
  for (int32_t u = 0; u < nv; ++u) {
    if (!alive[u]) {
      continue;
    }
    for (const auto& nb : adj[u]) {
      if (alive[nb.to] && u < nb.to) {
        out.edges.push_back({remap[u], remap[nb.to], nb.kind});
        out.edge_is_fixed.push_back(nb.is_fixed ? 1 : 0);
      }
    }
  }
  out.valid = !out.vertices.empty() && (out.edges.size() + 1 == out.vertices.size());
  return out;
}

// Validate native tree invariants and coordinate-merged acyclicity with pin access via stacks expanded.
bool validateRouteAndExpandedTree(const ExactEgrNetRoute& route, int32_t num_all_layers)
{
  const int32_t nv = static_cast<int32_t>(route.vertices.size());
  const int32_t ne = static_cast<int32_t>(route.edges.size());
  if (nv <= 0 || ne + 1 != nv || route.pins.empty()) {
    return false;
  }
  Dsu native_dsu(nv);
  for (const auto& e : route.edges) {
    if (e.from < 0 || e.from >= nv || e.to < 0 || e.to >= nv || e.from == e.to) {
      return false;
    }
    const auto& u = route.vertices[e.from];
    const auto& v = route.vertices[e.to];
    if (u.layer < 0 || u.layer >= num_all_layers || v.layer < 0 || v.layer >= num_all_layers) {
      return false;
    }
    if (e.kind == 0) {
      if (u.layer != v.layer || (u.x_dbu != v.x_dbu && u.y_dbu != v.y_dbu) || (u.x_dbu == v.x_dbu && u.y_dbu == v.y_dbu)) {
        return false;
      }
    } else if (e.kind == 1) {
      if (u.x_dbu != v.x_dbu || u.y_dbu != v.y_dbu || std::abs(static_cast<int32_t>(u.layer) - static_cast<int32_t>(v.layer)) != 1) {
        return false;
      }
    } else {
      return false;
    }
    if (!native_dsu.unite(e.from, e.to)) {
      return false;
    }
  }
  const int32_t root0 = native_dsu.find(0);
  for (int32_t i = 1; i < nv; ++i) {
    if (native_dsu.find(i) != root0) {
      return false;
    }
  }
  for (const auto& p : route.pins) {
    if (p.vertex_idx < 0 || p.vertex_idx >= nv) {
      return false;
    }
  }

  // Validate coordinate-merged graph with per-pin physical-to-access via stacks expanded.
  std::unordered_map<Coord3D, int32_t, Coord3D::Hash> exp_nodes;
  exp_nodes.reserve(static_cast<size_t>(nv) * 2 + route.pins.size() * 2 + 8);
  auto getExpandedNode = [&](int32_t x, int32_t y, int8_t l) -> int32_t {
    const Coord3D c{x, y, l};
    auto it = exp_nodes.find(c);
    if (it != exp_nodes.end()) {
      return it->second;
    }
    const int32_t id = static_cast<int32_t>(exp_nodes.size());
    exp_nodes.emplace(c, id);
    return id;
  };
  for (const auto& v : route.vertices) {
    getExpandedNode(v.x_dbu, v.y_dbu, v.layer);
  }
  std::vector<std::pair<int32_t, int32_t>> exp_edges;
  exp_edges.reserve(static_cast<size_t>(ne) + route.pins.size() * 2);
  auto addExpandedEdge = [&](int32_t a, int32_t b) {
    if (a != b) {
      exp_edges.emplace_back(std::min(a, b), std::max(a, b));
    }
  };
  for (const auto& e : route.edges) {
    const auto& u = route.vertices[e.from];
    const auto& v = route.vertices[e.to];
    addExpandedEdge(getExpandedNode(u.x_dbu, u.y_dbu, u.layer), getExpandedNode(v.x_dbu, v.y_dbu, v.layer));
  }
  std::vector<int32_t> exp_pin_nodes;
  exp_pin_nodes.reserve(route.pins.size());
  for (const auto& p : route.pins) {
    const auto& av = route.vertices[p.vertex_idx];
    const int8_t phys_l = static_cast<int8_t>(clampInt(p.physical_layer, 0, num_all_layers - 1));
    const int32_t lo = std::min<int32_t>(phys_l, av.layer);
    const int32_t hi = std::max<int32_t>(phys_l, av.layer);
    for (int32_t l = lo; l < hi; ++l) {
      addExpandedEdge(getExpandedNode(av.x_dbu, av.y_dbu, static_cast<int8_t>(l)), getExpandedNode(av.x_dbu, av.y_dbu, static_cast<int8_t>(l + 1)));
    }
    exp_pin_nodes.push_back(getExpandedNode(av.x_dbu, av.y_dbu, phys_l));
  }
  std::sort(exp_edges.begin(), exp_edges.end());
  exp_edges.erase(std::unique(exp_edges.begin(), exp_edges.end()), exp_edges.end());

  const int32_t exp_nv = static_cast<int32_t>(exp_nodes.size());
  if (exp_nv <= 0 || static_cast<int32_t>(exp_edges.size()) + 1 != exp_nv) {
    return false;
  }
  Dsu exp_dsu(exp_nv);
  for (const auto& [u, v] : exp_edges) {
    if (!exp_dsu.unite(u, v)) {
      return false;
    }
  }
  const int32_t exp_root = exp_dsu.find(exp_pin_nodes.front());
  for (int32_t i = 0; i < exp_nv; ++i) {
    if (exp_dsu.find(i) != exp_root) {
      return false;
    }
  }
  return true;
}

struct PartialPrerouteModel
{
  struct PinAnchor
  {
    int32_t pin_idx = -1;
    int32_t x_dbu = 0;
    int32_t y_dbu = 0;
    int8_t layer = 0;
  };
  struct Tap
  {
    int32_t comp_idx = 0;
    int32_t x_dbu = 0;
    int32_t y_dbu = 0;
    int8_t layer = 0;
  };
  struct GapSubproblem
  {
    std::vector<int32_t> ext_pin_indices;
    std::vector<int32_t> tap_indices;
  };
  struct Breakdown
  {
    bool used_partial_model = false;
    int64_t fixed_wl_dbu = 0;
    int64_t gap_wl_dbu = 0;
    int64_t fixed_vias = 0;
    int64_t gap_vias = 0;
  };

  std::vector<ExactEgrRouteVertex> fixed_vertices;
  std::vector<ExactEgrRouteEdge> fixed_edges;
  std::vector<PinAnchor> fixed_pins;
  std::vector<Tap> selected_taps;
  std::vector<GapSubproblem> subproblems;
};

enum class PrerouteAnalysisOutcome : uint8_t
{
  kNone = 0,
  kComplete = 1,
  kPartial = 2,
  kUnsupported = 3,
};

PrerouteAnalysisOutcome analyzePartialPreroute(const ExactGrid3D& grid, const ExactEgrNetSpec& ns, int8_t min_active_layer, int8_t max_active_layer,
                                               std::shared_ptr<const PartialPrerouteModel>& out_model, bool& out_approximate)
{
  out_model.reset();
  out_approximate = ns.has_approximate_fixed_geometry;
  if (ns.has_unsupported_fixed_geometry) {
    return PrerouteAnalysisOutcome::kUnsupported;
  }
  if (ns.fixed_metal_rects.empty() && ns.fixed_vias.empty()) {
    return PrerouteAnalysisOutcome::kNone;
  }
  const int32_t num_all_layers = static_cast<int32_t>(grid.info.all_layer_names.size());
  const int32_t num_pins = static_cast<int32_t>(ns.pins.size());
  if (num_pins < 2 || num_all_layers <= 0) {
    return PrerouteAnalysisOutcome::kNone;
  }

  // Accept only single-cut adjacent-layer fixed vias.
  for (const auto& fv : ns.fixed_vias) {
    if (fv.bottom_layer < 0 || fv.top_layer >= num_all_layers || fv.top_layer != fv.bottom_layer + 1) {
      return PrerouteAnalysisOutcome::kUnsupported;
    }
  }

  const int32_t num_metal = static_cast<int32_t>(ns.fixed_metal_rects.size());
  const int32_t num_vias = static_cast<int32_t>(ns.fixed_vias.size());
  const int32_t num_fixed_conds = num_metal + num_vias;

  struct LayerBox
  {
    int8_t layer = 0;
    int32_t xl = 0;
    int32_t yl = 0;
    int32_t xh = 0;
    int32_t yh = 0;
    bool is_pin = false;
    int32_t id = 0;  // pin_idx if is_pin, else fixed conductor index.
  };

  std::vector<LayerBox> boxes;
  boxes.reserve(static_cast<size_t>(num_metal) + static_cast<size_t>(num_vias) * 2 + static_cast<size_t>(num_pins) * 2);
  for (int32_t i = 0; i < num_metal; ++i) {
    const auto& r = ns.fixed_metal_rects[i];
    if (r.layer < 0 || r.layer >= num_all_layers) {
      continue;
    }
    const int32_t xl = std::min(r.xl, r.xh);
    const int32_t xh = std::max(r.xl, r.xh);
    const int32_t yl = std::min(r.yl, r.yh);
    const int32_t yh = std::max(r.yl, r.yh);
    boxes.push_back({r.layer, xl, yl, xh, yh, false, i});
  }
  for (int32_t j = 0; j < num_vias; ++j) {
    const auto& fv = ns.fixed_vias[j];
    const int32_t cid = num_metal + j;
    const ExactEgrBBox bb = fv.has_boxes ? fv.bottom_box : ExactEgrBBox{fv.x_dbu, fv.y_dbu, fv.x_dbu, fv.y_dbu};
    const ExactEgrBBox tb = fv.has_boxes ? fv.top_box : ExactEgrBBox{fv.x_dbu, fv.y_dbu, fv.x_dbu, fv.y_dbu};
    boxes.push_back({fv.bottom_layer, std::min(bb.xl, bb.xh), std::min(bb.yl, bb.yh), std::max(bb.xl, bb.xh), std::max(bb.yl, bb.yh), false, cid});
    boxes.push_back({fv.top_layer, std::min(tb.xl, tb.xh), std::min(tb.yl, tb.yh), std::max(tb.xl, tb.xh), std::max(tb.yl, tb.yh), false, cid});
  }
  for (int32_t p = 0; p < num_pins; ++p) {
    const auto& pin = ns.pins[p];
    bool added_shape = false;
    for (const auto& s : pin.shapes) {
      if (s.layer < 0 || s.layer >= num_all_layers) {
        continue;
      }
      boxes.push_back({s.layer, std::min(s.xl, s.xh), std::min(s.yl, s.yh), std::max(s.xl, s.xh), std::max(s.yl, s.yh), true, p});
      added_shape = true;
    }
    if (!added_shape) {
      const int8_t pl = static_cast<int8_t>(clampInt(pin.physical_layer, 0, num_all_layers - 1));
      boxes.push_back({pl, pin.x_dbu, pin.y_dbu, pin.x_dbu, pin.y_dbu, true, p});
    }
  }

  std::sort(boxes.begin(), boxes.end(), [](const LayerBox& a, const LayerBox& b) {
    return std::tie(a.layer, a.xl, a.xh, a.yl, a.yh, a.is_pin, a.id) < std::tie(b.layer, b.xl, b.xh, b.yl, b.yh, b.is_pin, b.id);
  });

  struct ContactEdge
  {
    int32_t c1 = 0;
    int32_t c2 = 0;
    int8_t layer = 0;
    int32_t cx = 0;
    int32_t cy = 0;
  };
  struct PinContact
  {
    int32_t pin_idx = 0;
    int32_t cond_id = 0;
    int8_t layer = 0;
    int32_t cx = 0;
    int32_t cy = 0;
  };
  std::vector<ContactEdge> copper_edges;
  std::vector<PinContact> pin_contacts;
  Dsu elec_dsu(num_pins + num_fixed_conds);

  for (size_t i = 0; i < boxes.size(); ++i) {
    const auto& a = boxes[i];
    for (size_t j = i + 1; j < boxes.size(); ++j) {
      const auto& b = boxes[j];
      if (a.layer != b.layer || a.xh < b.xl) {
        break;
      }
      if (a.is_pin && b.is_pin) {
        continue;
      }
      if (a.yh < b.yl || b.yh < a.yl) {
        continue;
      }
      const int32_t ox1 = std::max(a.xl, b.xl);
      const int32_t ox2 = std::min(a.xh, b.xh);
      const int32_t oy1 = std::max(a.yl, b.yl);
      const int32_t oy2 = std::min(a.yh, b.yh);
      const int32_t cx = static_cast<int32_t>((static_cast<int64_t>(ox1) + ox2) / 2);
      const int32_t cy = static_cast<int32_t>((static_cast<int64_t>(oy1) + oy2) / 2);
      if (!a.is_pin && !b.is_pin) {
        if (a.id != b.id) {
          copper_edges.push_back({std::min(a.id, b.id), std::max(a.id, b.id), a.layer, cx, cy});
          elec_dsu.unite(num_pins + a.id, num_pins + b.id);
        }
      } else {
        const int32_t pin_id = a.is_pin ? a.id : b.id;
        const int32_t cond_id = a.is_pin ? b.id : a.id;
        pin_contacts.push_back({pin_id, cond_id, a.layer, cx, cy});
        elec_dsu.unite(pin_id, num_pins + cond_id);
      }
    }
  }

  bool all_connected = true;
  const int32_t r0 = elec_dsu.find(0);
  for (int32_t p = 1; p < num_pins; ++p) {
    if (elec_dsu.find(p) != r0) {
      all_connected = false;
      break;
    }
  }
  if (all_connected) {
    return PrerouteAnalysisOutcome::kComplete;
  }

  // Partition pins into bare external pins and fixed components contacting at least one pin.
  if (pin_contacts.empty()) {
    // Floating fixed copper touching no pin falls back to standard routing.
    return PrerouteAnalysisOutcome::kNone;
  }
  std::sort(pin_contacts.begin(), pin_contacts.end(), [](const PinContact& a, const PinContact& b) {
    return std::tie(a.pin_idx, a.layer, a.cx, a.cy, a.cond_id) < std::tie(b.pin_idx, b.layer, b.cx, b.cy, b.cond_id);
  });

  std::unordered_map<int32_t, int32_t> elec_root_to_fcomp;
  std::vector<int32_t> ext_pins;
  std::vector<std::vector<int32_t>> fcomp_pins;
  std::vector<std::vector<int32_t>> fcomp_conds;
  std::vector<uint8_t> pin_has_fixed(static_cast<size_t>(num_pins), 0);
  std::vector<PinContact> primary_pin_contact(static_cast<size_t>(num_pins));

  for (const auto& pc : pin_contacts) {
    if (!pin_has_fixed[pc.pin_idx]) {
      pin_has_fixed[pc.pin_idx] = 1;
      primary_pin_contact[pc.pin_idx] = pc;
    }
  }
  for (int32_t p = 0; p < num_pins; ++p) {
    if (!pin_has_fixed[p]) {
      ext_pins.push_back(p);
      continue;
    }
    const int32_t er = elec_dsu.find(p);
    auto it = elec_root_to_fcomp.find(er);
    int32_t fc = -1;
    if (it == elec_root_to_fcomp.end()) {
      fc = static_cast<int32_t>(fcomp_pins.size());
      elec_root_to_fcomp.emplace(er, fc);
      fcomp_pins.emplace_back();
      fcomp_conds.emplace_back();
    } else {
      fc = it->second;
    }
    fcomp_pins[fc].push_back(p);
  }
  for (int32_t c = 0; c < num_fixed_conds; ++c) {
    auto it = elec_root_to_fcomp.find(elec_dsu.find(num_pins + c));
    if (it != elec_root_to_fcomp.end()) {
      fcomp_conds[it->second].push_back(c);
    }
  }
  const int32_t num_ext = static_cast<int32_t>(ext_pins.size());
  const int32_t num_fcomps = static_cast<int32_t>(fcomp_pins.size());
  if (num_fcomps == 0 || (num_ext + num_fcomps) <= 1) {
    return PrerouteAnalysisOutcome::kNone;
  }

  const int32_t bot_full = grid.info.bottom_active_layer + min_active_layer;
  const int32_t top_full = grid.info.bottom_active_layer + max_active_layer;
  auto tapLayerRank = [&](int8_t layer) -> std::pair<int32_t, int32_t> {
    const int32_t l = static_cast<int32_t>(layer);
    if (l >= bot_full && l <= top_full) {
      // Inside the active layer range, prefer the highest landing layer at identical (x, y).
      return {0, -l};
    }
    const int32_t dist = (l < bot_full) ? (bot_full - l) : (l - top_full);
    return {dist, (l < bot_full) ? -l : l};
  };

  struct CandTap
  {
    int32_t comp_idx = 0;
    int32_t cond_id = 0;
    int32_t x_dbu = 0;
    int32_t y_dbu = 0;
    int8_t layer = 0;
  };
  std::vector<CandTap> all_cands;
  for (int32_t fc = 0; fc < num_fcomps; ++fc) {
    // Deduplicate candidate taps per (x, y) by preferred routing layer.
    std::unordered_map<uint64_t, CandTap> xy_best;
    auto pushCand = [&](int32_t cond_id, int32_t x, int32_t y, int8_t layer) {
      const uint64_t key = (static_cast<uint64_t>(static_cast<uint32_t>(x)) << 32) | static_cast<uint32_t>(y);
      auto it = xy_best.find(key);
      if (it == xy_best.end()) {
        xy_best.emplace(key, CandTap{fc, cond_id, x, y, layer});
      } else if (tapLayerRank(layer) < tapLayerRank(it->second.layer)
                 || (tapLayerRank(layer) == tapLayerRank(it->second.layer) && cond_id < it->second.cond_id)) {
        it->second = CandTap{fc, cond_id, x, y, layer};
      }
    };

    for (int32_t p : fcomp_pins[fc]) {
      const auto& pc = primary_pin_contact[p];
      pushCand(pc.cond_id, pc.cx, pc.cy, pc.layer);
    }
    for (int32_t c : fcomp_conds[fc]) {
      if (c < num_metal) {
        const auto& r = ns.fixed_metal_rects[c];
        if (r.layer < 0 || r.layer >= num_all_layers) {
          continue;
        }
        const int32_t xl = std::min(r.xl, r.xh);
        const int32_t xh = std::max(r.xl, r.xh);
        const int32_t yl = std::min(r.yl, r.yh);
        const int32_t yh = std::max(r.yl, r.yh);
        const int32_t mx = static_cast<int32_t>((static_cast<int64_t>(xl) + xh) / 2);
        const int32_t my = static_cast<int32_t>((static_cast<int64_t>(yl) + yh) / 2);
        pushCand(c, mx, my, r.layer);
        if (xh - xl >= yh - yl) {
          pushCand(c, xl, my, r.layer);
          pushCand(c, xh, my, r.layer);
          const int32_t gx0 = coordToGCell(grid.info.x_edges, xl);
          const int32_t gx1 = coordToGCell(grid.info.x_edges, xh);
          const int32_t step = std::max(1, (gx1 - gx0 + 1) / 64);
          for (int32_t gx = gx0; gx <= gx1; gx += step) {
            const int32_t sx = clampInt(grid.x_centers[gx], xl, xh);
            pushCand(c, sx, my, r.layer);
          }
        } else {
          pushCand(c, mx, yl, r.layer);
          pushCand(c, mx, yh, r.layer);
          const int32_t gy0 = coordToGCell(grid.info.y_edges, yl);
          const int32_t gy1 = coordToGCell(grid.info.y_edges, yh);
          const int32_t step = std::max(1, (gy1 - gy0 + 1) / 64);
          for (int32_t gy = gy0; gy <= gy1; gy += step) {
            const int32_t sy = clampInt(grid.y_centers[gy], yl, yh);
            pushCand(c, mx, sy, r.layer);
          }
        }
      } else {
        const auto& fv = ns.fixed_vias[c - num_metal];
        pushCand(c, fv.x_dbu, fv.y_dbu, fv.bottom_layer);
        pushCand(c, fv.x_dbu, fv.y_dbu, fv.top_layer);
      }
    }
    std::vector<CandTap> fc_cands;
    fc_cands.reserve(xy_best.size());
    for (const auto& [_, ct] : xy_best) {
      fc_cands.push_back(ct);
    }
    std::sort(fc_cands.begin(), fc_cands.end(), [](const CandTap& a, const CandTap& b) {
      return std::tie(a.x_dbu, a.y_dbu, a.layer, a.cond_id) < std::tie(b.x_dbu, b.y_dbu, b.layer, b.cond_id);
    });
    all_cands.insert(all_cands.end(), fc_cands.begin(), fc_cands.end());
  }

  // Build an exact O(|Q| log |Q|) quotient MST over external pins and candidate taps.
  struct QPoint
  {
    int32_t x = 0;
    int32_t y = 0;
    int32_t qcomp = 0;  // < num_ext: external pin; >= num_ext: fixed component.
    int32_t ref = 0;    // ext_pins index or all_cands index.
  };
  std::vector<QPoint> qpts;
  qpts.reserve(static_cast<size_t>(num_ext) + all_cands.size());
  std::vector<std::pair<int32_t, int32_t>> l1_pts;
  l1_pts.reserve(static_cast<size_t>(num_ext) + all_cands.size());
  for (int32_t ei = 0; ei < num_ext; ++ei) {
    const auto& pin = ns.pins[ext_pins[ei]];
    qpts.push_back({pin.x_dbu, pin.y_dbu, ei, ei});
    l1_pts.emplace_back(pin.x_dbu, pin.y_dbu);
  }
  for (int32_t ci = 0; ci < static_cast<int32_t>(all_cands.size()); ++ci) {
    const auto& ct = all_cands[ci];
    qpts.push_back({ct.x_dbu, ct.y_dbu, num_ext + ct.comp_idx, ci});
    l1_pts.emplace_back(ct.x_dbu, ct.y_dbu);
  }

  std::vector<std::pair<int32_t, int32_t>> mst_edges;
  buildExactL1Mst(l1_pts, mst_edges);

  struct QEdge
  {
    int64_t dist = 0;
    int32_t u = 0;
    int32_t v = 0;
  };
  std::vector<QEdge> qedges;
  qedges.reserve(mst_edges.size());
  for (const auto& [u, v] : mst_edges) {
    const int64_t d = std::abs(static_cast<int64_t>(qpts[u].x) - qpts[v].x) + std::abs(static_cast<int64_t>(qpts[u].y) - qpts[v].y);
    qedges.push_back({d, std::min(u, v), std::max(u, v)});
  }
  std::sort(qedges.begin(), qedges.end(), [](const QEdge& a, const QEdge& b) { return std::tie(a.dist, a.u, a.v) < std::tie(b.dist, b.u, b.v); });

  Dsu qdsu(num_ext + num_fcomps);
  std::vector<std::pair<int32_t, int32_t>> bridge_edges;
  bridge_edges.reserve(static_cast<size_t>(num_ext + num_fcomps - 1));
  for (const auto& qe : qedges) {
    const int32_t cu = qpts[qe.u].qcomp;
    const int32_t cv = qpts[qe.v].qcomp;
    if (qdsu.unite(cu, cv)) {
      bridge_edges.emplace_back(qe.u, qe.v);
    }
  }
  if (static_cast<int32_t>(bridge_edges.size()) != (num_ext + num_fcomps - 1)) {
    return PrerouteAnalysisOutcome::kUnsupported;
  }

  // Split the quotient tree at fixed components into independent gap subproblems.
  auto model = std::make_shared<PartialPrerouteModel>();
  std::unordered_map<int32_t, int32_t> cand_to_selected_tap;
  auto getSelectedTapIdx = [&](int32_t cand_idx) -> int32_t {
    auto it = cand_to_selected_tap.find(cand_idx);
    if (it != cand_to_selected_tap.end()) {
      return it->second;
    }
    const int32_t tid = static_cast<int32_t>(model->selected_taps.size());
    const auto& ct = all_cands[cand_idx];
    model->selected_taps.push_back({ct.comp_idx, ct.x_dbu, ct.y_dbu, ct.layer});
    cand_to_selected_tap.emplace(cand_idx, tid);
    return tid;
  };

  std::vector<std::vector<int32_t>> ext_adj(static_cast<size_t>(num_ext));
  std::vector<std::vector<int32_t>> ext_incident_taps(static_cast<size_t>(num_ext));
  for (const auto& [u, v] : bridge_edges) {
    const int32_t cu = qpts[u].qcomp;
    const int32_t cv = qpts[v].qcomp;
    if (cu < num_ext && cv < num_ext) {
      ext_adj[cu].push_back(cv);
      ext_adj[cv].push_back(cu);
    } else if (cu >= num_ext && cv >= num_ext) {
      // Direct fixed-to-fixed bridge forms a 2-tap gap subproblem.
      PartialPrerouteModel::GapSubproblem sub;
      sub.tap_indices.push_back(getSelectedTapIdx(qpts[u].ref));
      sub.tap_indices.push_back(getSelectedTapIdx(qpts[v].ref));
      model->subproblems.push_back(std::move(sub));
    } else {
      const int32_t ext_i = (cu < num_ext) ? cu : cv;
      const int32_t cand_i = (cu < num_ext) ? qpts[v].ref : qpts[u].ref;
      ext_incident_taps[ext_i].push_back(getSelectedTapIdx(cand_i));
    }
  }
  std::vector<uint8_t> ext_vis(static_cast<size_t>(num_ext), 0);
  for (int32_t ei = 0; ei < num_ext; ++ei) {
    if (ext_vis[ei]) {
      continue;
    }
    PartialPrerouteModel::GapSubproblem sub;
    std::vector<int32_t> bfs{ei};
    ext_vis[ei] = 1;
    for (size_t h = 0; h < bfs.size(); ++h) {
      const int32_t cur = bfs[h];
      sub.ext_pin_indices.push_back(ext_pins[cur]);
      for (int32_t tid : ext_incident_taps[cur]) {
        sub.tap_indices.push_back(tid);
      }
      for (int32_t nb : ext_adj[cur]) {
        if (!ext_vis[nb]) {
          ext_vis[nb] = 1;
          bfs.push_back(nb);
        }
      }
    }
    std::sort(sub.ext_pin_indices.begin(), sub.ext_pin_indices.end());
    std::sort(sub.tap_indices.begin(), sub.tap_indices.end());
    model->subproblems.push_back(std::move(sub));
  }

  std::vector<std::vector<std::pair<int32_t, Coord3D>>> fcomp_tap_attachments(static_cast<size_t>(num_fcomps));
  for (const auto& [cand_idx, _] : cand_to_selected_tap) {
    const auto& ct = all_cands[cand_idx];
    fcomp_tap_attachments[ct.comp_idx].push_back({ct.cond_id, {ct.x_dbu, ct.y_dbu, ct.layer}});
  }

  std::vector<std::vector<ContactEdge>> fcomp_copper_edges(static_cast<size_t>(num_fcomps));
  for (const auto& ce : copper_edges) {
    auto it = elec_root_to_fcomp.find(elec_dsu.find(num_pins + ce.c1));
    if (it != elec_root_to_fcomp.end()) {
      fcomp_copper_edges[it->second].push_back(ce);
    }
  }

  bool any_approx = ns.has_approximate_fixed_geometry;
  for (int32_t fc = 0; fc < num_fcomps; ++fc) {
    std::unordered_map<int32_t, std::vector<Coord3D>> cond_pts;
    std::vector<Coord3D> req_coords;

    std::unordered_map<int32_t, std::vector<PinContact>> pin_all_contacts;
    for (const auto& pc : pin_contacts) {
      if (elec_dsu.find(pc.pin_idx) == elec_dsu.find(fcomp_pins[fc].front())) {
        pin_all_contacts[pc.pin_idx].push_back(pc);
      }
    }
    for (int32_t p : fcomp_pins[fc]) {
      const auto& pc = primary_pin_contact[p];
      const Coord3D anchor{pc.cx, pc.cy, pc.layer};
      model->fixed_pins.push_back({p, pc.cx, pc.cy, pc.layer});
      cond_pts[pc.cond_id].push_back(anchor);
      req_coords.push_back(anchor);
    }
    for (const auto& [cid, coord] : fcomp_tap_attachments[fc]) {
      cond_pts[cid].push_back(coord);
      req_coords.push_back(coord);
    }

    const auto& conds = fcomp_conds[fc];
    std::unordered_map<int32_t, int32_t> cid_to_local;
    cid_to_local.reserve(conds.size() * 2 + 4);
    for (int32_t i = 0; i < static_cast<int32_t>(conds.size()); ++i) {
      cid_to_local.emplace(conds[i], i);
    }
    const int32_t n_loc = static_cast<int32_t>(conds.size());
    Dsu loc_dsu(n_loc);
    auto& cedges = fcomp_copper_edges[fc];
    std::sort(cedges.begin(), cedges.end(),
              [](const ContactEdge& a, const ContactEdge& b) { return std::tie(a.layer, a.cx, a.cy, a.c1, a.c2) < std::tie(b.layer, b.cx, b.cy, b.c1, b.c2); });
    std::vector<ContactEdge> span_edges;
    std::unordered_map<Coord3D, int32_t, Coord3D::Hash> pt_to_id;
    std::vector<std::pair<int32_t, int32_t>> bip_incidences;
    bip_incidences.reserve(cedges.size() * 2);
    for (const auto& ce : cedges) {
      const int32_t u = cid_to_local.at(ce.c1);
      const int32_t v = cid_to_local.at(ce.c2);
      if (loc_dsu.unite(u, v)) {
        span_edges.push_back(ce);
      }
      const Coord3D pt{ce.cx, ce.cy, ce.layer};
      auto [it, inserted] = pt_to_id.emplace(pt, static_cast<int32_t>(pt_to_id.size()));
      const int32_t pid = it->second;
      bip_incidences.emplace_back(u, pid);
      bip_incidences.emplace_back(v, pid);
    }
    // Detect multi-point copper loops via conductor-vs-contact bipartite connectivity.
    std::sort(bip_incidences.begin(), bip_incidences.end());
    bip_incidences.erase(std::unique(bip_incidences.begin(), bip_incidences.end()), bip_incidences.end());
    Dsu bip_dsu(n_loc + static_cast<int32_t>(pt_to_id.size()));
    for (const auto& [u, pid] : bip_incidences) {
      if (!bip_dsu.unite(u, n_loc + pid)) {
        any_approx = true;
      }
    }

    // Bridge disjoint copper islands connected through a multi-port pin.
    std::vector<RawEdge3D> raw_fixed;
    for (int32_t p : fcomp_pins[fc]) {
      const auto& plist = pin_all_contacts[p];
      if (plist.size() <= 1) {
        continue;
      }
      const auto& p0 = primary_pin_contact[p];
      const int32_t u0 = cid_to_local.at(p0.cond_id);
      for (const auto& pc : plist) {
        const int32_t u1 = cid_to_local.at(pc.cond_id);
        if (loc_dsu.unite(u0, u1)) {
          any_approx = true;
          const Coord3D a0{p0.cx, p0.cy, p0.layer};
          const Coord3D a1{pc.cx, pc.cy, pc.layer};
          cond_pts[pc.cond_id].push_back(a1);
          appendOrthogonalWire3D(raw_fixed, a0, a1, true);
        }
      }
    }

    std::vector<std::vector<int32_t>> c_adj(static_cast<size_t>(n_loc));
    std::vector<uint8_t> c_req(static_cast<size_t>(n_loc), 0);
    for (const auto& [cid, pts] : cond_pts) {
      if (!pts.empty()) {
        c_req[cid_to_local.at(cid)] = 1;
      }
    }
    for (int32_t ei = 0; ei < static_cast<int32_t>(span_edges.size()); ++ei) {
      const int32_t u = cid_to_local.at(span_edges[ei].c1);
      const int32_t v = cid_to_local.at(span_edges[ei].c2);
      c_adj[u].push_back(v);
      c_adj[v].push_back(u);
    }
    std::vector<int32_t> c_deg(static_cast<size_t>(n_loc), 0);
    std::vector<uint8_t> c_alive(static_cast<size_t>(n_loc), 1);
    std::vector<int32_t> cq;
    for (int32_t i = 0; i < n_loc; ++i) {
      c_deg[i] = static_cast<int32_t>(c_adj[i].size());
      if (c_deg[i] <= 1 && !c_req[i]) {
        cq.push_back(i);
      }
    }
    for (size_t h = 0; h < cq.size(); ++h) {
      const int32_t u = cq[h];
      if (!c_alive[u] || c_req[u]) {
        continue;
      }
      c_alive[u] = 0;
      for (int32_t v : c_adj[u]) {
        if (c_alive[v] && --c_deg[v] == 1 && !c_req[v]) {
          cq.push_back(v);
        }
      }
    }

    for (const auto& ce : span_edges) {
      if (c_alive[cid_to_local.at(ce.c1)] && c_alive[cid_to_local.at(ce.c2)]) {
        const Coord3D cp{ce.cx, ce.cy, ce.layer};
        cond_pts[ce.c1].push_back(cp);
        cond_pts[ce.c2].push_back(cp);
      }
    }

    for (int32_t i = 0; i < n_loc; ++i) {
      if (!c_alive[i]) {
        continue;
      }
      const int32_t c = conds[i];
      auto it = cond_pts.find(c);
      if (it == cond_pts.end() || it->second.empty()) {
        continue;
      }
      auto& pts = it->second;
      std::sort(pts.begin(), pts.end());
      pts.erase(std::unique(pts.begin(), pts.end()), pts.end());
      if (c < num_metal) {
        if (pts.size() >= 2) {
          std::vector<std::pair<int32_t, int32_t>> xy_pts;
          xy_pts.reserve(pts.size());
          for (const auto& pt : pts) {
            xy_pts.emplace_back(pt.x, pt.y);
          }
          std::vector<std::pair<int32_t, int32_t>> l_edges;
          buildExactL1Mst(xy_pts, l_edges);
          for (const auto& [u, v] : l_edges) {
            appendOrthogonalWire3D(raw_fixed, pts[u], pts[v], true);
          }
        }
      } else {
        const auto& fv = ns.fixed_vias[c - num_metal];
        const Coord3D vbot{fv.x_dbu, fv.y_dbu, fv.bottom_layer};
        const Coord3D vtop{fv.x_dbu, fv.y_dbu, fv.top_layer};
        raw_fixed.push_back({vbot, vtop, 1, true});
        for (const auto& pt : pts) {
          if (pt.layer == fv.bottom_layer) {
            appendOrthogonalWire3D(raw_fixed, pt, vbot, true);
          } else if (pt.layer == fv.top_layer) {
            appendOrthogonalWire3D(raw_fixed, pt, vtop, true);
          }
        }
      }
    }

    const NormalizedTree3D skel = normalize3DGraphToTree(req_coords, raw_fixed);
    if (!skel.valid) {
      return PrerouteAnalysisOutcome::kUnsupported;
    }
    const int32_t v_base = static_cast<int32_t>(model->fixed_vertices.size());
    model->fixed_vertices.insert(model->fixed_vertices.end(), skel.vertices.begin(), skel.vertices.end());
    for (const auto& e : skel.edges) {
      model->fixed_edges.push_back({v_base + e.from, v_base + e.to, e.kind});
    }
  }

  out_approximate = any_approx;
  out_model = std::move(model);
  return PrerouteAnalysisOutcome::kPartial;
}

// Route a net preserving fixed preroute geometry, or fall back to standard single-net routing.
ExactEgrNetRoute routeNetWithFixedModel(const ExactGrid3D& grid, const ExactEgrConfig& cfg, const NetRouteInput& in, const PartialPrerouteModel* fixed_model,
                                        const SelfUsageDelta* self_minus, bool allow_outbox_detour, bool allow_macro_astar, RoutingScratch& scratch,
                                        const Grid2DCostCache* cost_cache = nullptr, FluteTopoCache* topo_cache = nullptr, int32_t topo_tid = 0,
                                        bool store_topo = false, PartialPrerouteModel::Breakdown* out_breakdown = nullptr)
{
  if (out_breakdown != nullptr) {
    *out_breakdown = PartialPrerouteModel::Breakdown{};
  }
  if (fixed_model == nullptr) {
    return routeSingleNet(grid, cfg, in, self_minus, allow_outbox_detour, allow_macro_astar, scratch, cost_cache, topo_cache, topo_tid, store_topo);
  }

  ExactEgrNetRoute out;
  out.net_id = in.net_id;
  if (!in.skip_pin_names) {
    out.name = in.name;
  }
  out.is_clock = in.is_clock;
  out.track_demand_units = in.track_demand_units;

  if (in.is_excluded || in.pins.empty()) {
    out.status = ExactEgrNetStatus::kExcluded;
    return out;
  }

  const int32_t num_all_layers = static_cast<int32_t>(grid.info.all_layer_names.size());
  const int32_t bot_full = grid.info.bottom_active_layer;

  std::vector<RawEdge3D> merged_edges;
  merged_edges.reserve(fixed_model->fixed_edges.size() * 2 + 32);
  for (const auto& fe : fixed_model->fixed_edges) {
    const auto& va = fixed_model->fixed_vertices[fe.from];
    const auto& vb = fixed_model->fixed_vertices[fe.to];
    merged_edges.push_back({{va.x_dbu, va.y_dbu, va.layer}, {vb.x_dbu, vb.y_dbu, vb.layer}, fe.kind, true});
  }

  struct FinalPinPlacement
  {
    bool set = false;
    int32_t x_dbu = 0;
    int32_t y_dbu = 0;
    int8_t physical_layer = 0;
    int8_t access_layer = 0;
    Coord3D attach_coord;
  };
  const int32_t num_pins = static_cast<int32_t>(in.pins.size());
  std::vector<FinalPinPlacement> pin_places(static_cast<size_t>(num_pins));
  std::vector<Coord3D> req_coords;
  req_coords.reserve(static_cast<size_t>(num_pins) + fixed_model->selected_taps.size());

  for (const auto& fp : fixed_model->fixed_pins) {
    if (fp.pin_idx >= 0 && fp.pin_idx < num_pins) {
      const Coord3D c{fp.x_dbu, fp.y_dbu, fp.layer};
      pin_places[fp.pin_idx] = {true, fp.x_dbu, fp.y_dbu, fp.layer, fp.layer, c};
      req_coords.push_back(c);
    }
  }

  bool any_giant = false;
  for (const auto& sub : fixed_model->subproblems) {
    NetRouteInput sub_in;
    sub_in.net_id = in.net_id;
    sub_in.is_clock = in.is_clock;
    sub_in.is_excluded = false;
    sub_in.has_fixed_preroute = false;
    sub_in.skip_pin_names = true;
    sub_in.track_demand_units = in.track_demand_units;
    sub_in.min_active_layer = in.min_active_layer;
    sub_in.max_active_layer = in.max_active_layer;
    sub_in.criticality = in.criticality;
    sub_in.pins.reserve(sub.ext_pin_indices.size() + sub.tap_indices.size());
    for (int32_t pi : sub.ext_pin_indices) {
      sub_in.pins.push_back(in.pins[pi]);
    }
    const size_t tap_pin_offset = sub_in.pins.size();
    for (int32_t tid : sub.tap_indices) {
      const auto& tap = fixed_model->selected_taps[tid];
      ExactEgrPinSpec tp;
      tp.x_dbu = tap.x_dbu;
      tp.y_dbu = tap.y_dbu;
      tp.physical_layer = tap.layer;
      sub_in.pins.push_back(std::move(tp));
    }

    // Disable topology cache across subproblems to avoid net_id key collisions.
    ExactEgrNetRoute sub_r = routeSingleNet(grid, cfg, sub_in, self_minus, allow_outbox_detour, allow_macro_astar, scratch, cost_cache,
                                            /*topo_cache=*/nullptr, 0, /*store_topo=*/false);
    if ((sub_r.status != ExactEgrNetStatus::kRouted && sub_r.status != ExactEgrNetStatus::kCoincident) || sub_r.pins.size() != sub_in.pins.size()) {
      return routeSingleNet(grid, cfg, in, self_minus, allow_outbox_detour, allow_macro_astar, scratch, cost_cache, nullptr, 0, false);
    }
    any_giant = any_giant || sub_r.is_giant;

    for (const auto& e : sub_r.edges) {
      const auto& va = sub_r.vertices[e.from];
      const auto& vb = sub_r.vertices[e.to];
      merged_edges.push_back({{va.x_dbu, va.y_dbu, va.layer}, {vb.x_dbu, vb.y_dbu, vb.layer}, e.kind, false});
    }
    for (size_t i = 0; i < sub.ext_pin_indices.size(); ++i) {
      const int32_t pi = sub.ext_pin_indices[i];
      const auto& rp = sub_r.pins[i];
      const auto& av = sub_r.vertices[rp.vertex_idx];
      const Coord3D c{av.x_dbu, av.y_dbu, av.layer};
      pin_places[pi] = {true, rp.x_dbu, rp.y_dbu, rp.physical_layer, rp.access_layer, c};
      req_coords.push_back(c);
    }
    // Connect fixed tap coordinate to the routed gap access vertex.
    for (size_t k = 0; k < sub.tap_indices.size(); ++k) {
      const auto& tap = fixed_model->selected_taps[sub.tap_indices[k]];
      const auto& tp = sub_r.pins[tap_pin_offset + k];
      const auto& gv = sub_r.vertices[tp.vertex_idx];
      const Coord3D tap_c{tap.x_dbu, tap.y_dbu, tap.layer};
      const Coord3D gap_c{gv.x_dbu, gv.y_dbu, gv.layer};
      appendOrthogonalWire3D(merged_edges, tap_c, gap_c, false);
    }
  }

  // Materialize an external pin's access via stack explicitly when it collides with existing merged coordinates.
  std::unordered_set<Coord3D, Coord3D::Hash> used_coords;
  used_coords.reserve(merged_edges.size() * 2 + req_coords.size() + 8);
  for (const auto& c : req_coords) {
    used_coords.insert(c);
  }
  for (const auto& e : merged_edges) {
    used_coords.insert(e.a);
    used_coords.insert(e.b);
  }
  for (int32_t pi = 0; pi < num_pins; ++pi) {
    auto& pp = pin_places[pi];
    if (!pp.set || pp.physical_layer == pp.attach_coord.layer) {
      continue;
    }
    const int32_t lo = std::min<int32_t>(pp.physical_layer, pp.attach_coord.layer);
    const int32_t hi = std::max<int32_t>(pp.physical_layer, pp.attach_coord.layer);
    bool collides = false;
    for (int32_t l = lo; l <= hi; ++l) {
      if (l != pp.attach_coord.layer && used_coords.contains({pp.attach_coord.x, pp.attach_coord.y, static_cast<int8_t>(l)})) {
        collides = true;
        break;
      }
    }
    if (collides) {
      const Coord3D phys_c{pp.attach_coord.x, pp.attach_coord.y, pp.physical_layer};
      appendOrthogonalWire3D(merged_edges, phys_c, pp.attach_coord, false);
      pp.access_layer = pp.physical_layer;
      pp.attach_coord = phys_c;
      req_coords.push_back(phys_c);
    }
  }

  const NormalizedTree3D norm = normalize3DGraphToTree(req_coords, merged_edges);
  if (!norm.valid) {
    return routeSingleNet(grid, cfg, in, self_minus, allow_outbox_detour, allow_macro_astar, scratch, cost_cache, nullptr, 0, false);
  }

  out.status = ExactEgrNetStatus::kRouted;
  out.is_giant = any_giant;
  out.vertices = norm.vertices;
  out.edges = norm.edges;
  out.pins.reserve(static_cast<size_t>(num_pins));
  for (int32_t pi = 0; pi < num_pins; ++pi) {
    if (!pin_places[pi].set) {
      return routeSingleNet(grid, cfg, in, self_minus, allow_outbox_detour, allow_macro_astar, scratch, cost_cache, nullptr, 0, false);
    }
    const auto& pp = pin_places[pi];
    auto it = norm.coord_to_vid.find(pp.attach_coord);
    if (it == norm.coord_to_vid.end()) {
      return routeSingleNet(grid, cfg, in, self_minus, allow_outbox_detour, allow_macro_astar, scratch, cost_cache, nullptr, 0, false);
    }
    const int16_t gx = static_cast<int16_t>(coordToGCell(grid.info.x_edges, pp.x_dbu));
    const int16_t gy = static_cast<int16_t>(coordToGCell(grid.info.y_edges, pp.y_dbu));
    out.pins.push_back({in.skip_pin_names ? std::string{} : in.pins[pi].name, pp.x_dbu, pp.y_dbu, gx, gy, pp.physical_layer, pp.access_layer, it->second,
                        in.pins[pi].is_driver});
  }

  if (!validateRouteAndExpandedTree(out, num_all_layers)) {
    return routeSingleNet(grid, cfg, in, self_minus, allow_outbox_detour, allow_macro_astar, scratch, cost_cache, nullptr, 0, false);
  }

  // Derive gap-only grid usage segments/vias and fixed-vs-gap wirelength/via breakdown.
  PartialPrerouteModel::Breakdown bd;
  const int32_t nv = static_cast<int32_t>(out.vertices.size());
  std::vector<uint8_t> dyn_wire_incident(static_cast<size_t>(nv), 0);
  std::vector<uint8_t> dyn_via_deg(static_cast<size_t>(nv), 0);
  for (size_t ei = 0; ei < out.edges.size(); ++ei) {
    const auto& e = out.edges[ei];
    const auto& va = out.vertices[e.from];
    const auto& vb = out.vertices[e.to];
    const bool is_fixed = (norm.edge_is_fixed[ei] != 0);
    if (e.kind == 0) {
      const int64_t len = std::abs(static_cast<int64_t>(va.x_dbu) - vb.x_dbu) + std::abs(static_cast<int64_t>(va.y_dbu) - vb.y_dbu);
      if (is_fixed) {
        bd.fixed_wl_dbu += len;
      } else {
        bd.gap_wl_dbu += len;
        dyn_wire_incident[e.from] = 1;
        dyn_wire_incident[e.to] = 1;
        const int32_t a = static_cast<int32_t>(va.layer) - bot_full;
        if (a >= 0 && a < grid.num_active_layers) {
          const int32_t gx1 = coordToGCell(grid.info.x_edges, va.x_dbu);
          const int32_t gy1 = coordToGCell(grid.info.y_edges, va.y_dbu);
          const int32_t gx2 = coordToGCell(grid.info.x_edges, vb.x_dbu);
          const int32_t gy2 = coordToGCell(grid.info.y_edges, vb.y_dbu);
          if (gx1 != gx2 && gy1 == gy2 && grid.active_horizontal[a]) {
            out.grid_segs.push_back({static_cast<uint16_t>(std::min(gx1, gx2)), static_cast<uint16_t>(gy1), static_cast<uint16_t>(std::max(gx1, gx2)),
                                     static_cast<uint16_t>(gy1), static_cast<int8_t>(a), 1});
          } else if (gy1 != gy2 && gx1 == gx2 && !grid.active_horizontal[a]) {
            out.grid_segs.push_back({static_cast<uint16_t>(gx1), static_cast<uint16_t>(std::min(gy1, gy2)), static_cast<uint16_t>(gx1),
                                     static_cast<uint16_t>(std::max(gy1, gy2)), static_cast<int8_t>(a), 0});
          }
        }
      }
    } else if (e.kind == 1) {
      if (is_fixed) {
        ++bd.fixed_vias;
      } else {
        ++bd.gap_vias;
        ++dyn_via_deg[e.from];
        ++dyn_via_deg[e.to];
      }
    }
  }
  for (int32_t v = 0; v < nv; ++v) {
    if (dyn_via_deg[v] >= 2 && !dyn_wire_incident[v]) {
      const int32_t a = static_cast<int32_t>(out.vertices[v].layer) - bot_full;
      if (a >= 0 && a < grid.num_active_layers) {
        const uint16_t gx = static_cast<uint16_t>(coordToGCell(grid.info.x_edges, out.vertices[v].x_dbu));
        const uint16_t gy = static_cast<uint16_t>(coordToGCell(grid.info.y_edges, out.vertices[v].y_dbu));
        out.grid_vias.push_back({gx, gy, static_cast<int8_t>(a)});
      }
    }
  }
  if (out_breakdown != nullptr) {
    bd.used_partial_model = true;
    *out_breakdown = bd;
  }
  return out;
}

void resolveActiveLayerRange(const std::vector<ExactEgrLayerSpec>& layers, const ExactEgrConfig& cfg, int32_t& out_bot_layer, int32_t& out_top_layer)
{
  const int32_t num_all = static_cast<int32_t>(layers.size());
  auto findLayer = [&](const std::string& name, int32_t fallback) -> int32_t {
    if (name.empty()) {
      return fallback;
    }
    for (int32_t i = 0; i < num_all; ++i) {
      if (layers[i].name == name) {
        return i;
      }
    }
    throw std::invalid_argument("ExactEgr: unknown routing layer '" + name + "'");
  };
  out_bot_layer = findLayer(cfg.bottom_routing_layer, (cfg.skip_bottom_layer && num_all >= 2) ? 1 : 0);
  out_top_layer = findLayer(cfg.top_routing_layer, num_all - 1);
  if (out_bot_layer < 0 || out_top_layer >= num_all || out_bot_layer > out_top_layer) {
    throw std::invalid_argument("ExactEgr: invalid active routing layer range");
  }
}

void buildCellEdges(const ExactEgrDesignSpec& spec, const ExactEgrConfig& cfg, int32_t bot_layer, int32_t top_layer, ExactEgrGridInfo& info)
{
  // Align GCell step and origin to bottom active vertical/horizontal track pitches.
  int32_t bot_v_pitch = 0, bot_v_start = 0;
  int32_t bot_h_pitch = 0, bot_h_start = 0;
  for (int32_t l = bot_layer; l <= top_layer; ++l) {
    const auto& ls = spec.layers[l];
    if (!ls.horizontal && bot_v_pitch <= 0 && ls.pitch > 0) {
      bot_v_pitch = ls.pitch;
      bot_v_start = ls.track_offset;
      for (const auto& tg : ls.track_grids) {
        if (!tg.horizontal && tg.pitch > 0) {
          bot_v_pitch = tg.pitch;
          bot_v_start = tg.start;
          break;
        }
      }
    }
    if (ls.horizontal && bot_h_pitch <= 0 && ls.pitch > 0) {
      bot_h_pitch = ls.pitch;
      bot_h_start = ls.track_offset;
      for (const auto& tg : ls.track_grids) {
        if (tg.horizontal && tg.pitch > 0) {
          bot_h_pitch = tg.pitch;
          bot_h_start = tg.start;
          break;
        }
      }
    }
  }
  if (bot_v_pitch <= 0) {
    bot_v_pitch = bot_h_pitch > 0 ? bot_h_pitch : std::max(1, spec.layers[bot_layer].pitch);
  }
  if (bot_h_pitch <= 0) {
    bot_h_pitch = bot_v_pitch > 0 ? bot_v_pitch : std::max(1, spec.layers[bot_layer].pitch);
  }

  const int32_t target_step = cfg.gcell_row_mult * spec.row_height;
  const int32_t step_x
      = std::max(bot_v_pitch, static_cast<int32_t>(std::max<int64_t>(1, std::llround(static_cast<double>(target_step) / bot_v_pitch))) * bot_v_pitch);
  const int32_t step_y
      = std::max(bot_h_pitch, static_cast<int32_t>(std::max<int64_t>(1, std::llround(static_cast<double>(target_step) / bot_h_pitch))) * bot_h_pitch);
  auto snapOriginToHalfPitchGap = [](int32_t row_ll, int32_t track_start, int32_t pitch) -> int32_t {
    if (pitch <= 0) {
      return row_ll;
    }
    const double half = 0.5 * static_cast<double>(pitch);
    const double k = std::round((static_cast<double>(row_ll) - static_cast<double>(track_start) - half) / static_cast<double>(pitch));
    return static_cast<int32_t>(std::llround(static_cast<double>(track_start) + k * static_cast<double>(pitch) + half));
  };
  const int32_t anchor_x = snapOriginToHalfPitchGap(spec.row_ll_x, bot_v_start, bot_v_pitch);
  const int32_t anchor_y = snapOriginToHalfPitchGap(spec.row_ll_y, bot_h_start, bot_h_pitch);

  info.x_edges = buildAxisEdges(spec.die.xl, spec.die.xh, anchor_x, step_x);
  info.y_edges = buildAxisEdges(spec.die.yl, spec.die.yh, anchor_y, step_y);
}

ExactEgrDesignSpec readDesignSpecFromIdb(const ExactEgrConfig& cfg)
{
  auto* layout = dmInst->get_idb_layout();
  auto* design = dmInst->get_idb_design();
  if (layout == nullptr || design == nullptr) {
    throw std::invalid_argument("ExactEgr::fromIdb requires a loaded LEF and DEF in iDB");
  }
  auto* die = layout->get_die();
  if (die == nullptr) {
    throw std::invalid_argument("ExactEgr::fromIdb requires valid die bounds");
  }
  auto* rows = layout->get_rows();
  if (rows == nullptr || rows->get_row_list().empty() || rows->get_row_height() <= 0) {
    throw std::invalid_argument("ExactEgr::fromIdb requires valid standard-cell ROW definitions");
  }

  ExactEgrDesignSpec spec;
  spec.micron_dbu = (design->get_units() != nullptr && design->get_units()->get_micron_dbu() > 0) ? design->get_units()->get_micron_dbu() : 1000;
  spec.die = {die->get_llx(), die->get_lly(), die->get_urx(), die->get_ury()};
  spec.row_height = rows->get_row_height();
  int32_t min_row_x = INT32_MAX;
  int32_t min_row_y = INT32_MAX;
  for (auto* row : rows->get_row_list()) {
    if (row != nullptr && row->get_original_coordinate() != nullptr) {
      min_row_x = std::min(min_row_x, row->get_original_coordinate()->get_x());
      min_row_y = std::min(min_row_y, row->get_original_coordinate()->get_y());
    }
  }
  spec.row_ll_x = (min_row_x == INT32_MAX) ? spec.die.xl : min_row_x;
  spec.row_ll_y = (min_row_y == INT32_MAX) ? spec.die.yl : min_row_y;

  if (layout->get_layers() == nullptr) {
    throw std::invalid_argument("ExactEgr::fromIdb requires routing layers");
  }
  std::vector<idb::IdbLayerRouting*> routing_layers;
  for (auto* layer : layout->get_layers()->get_layers()) {
    if (layer != nullptr && layer->is_routing()) {
      routing_layers.push_back(static_cast<idb::IdbLayerRouting*>(layer));
    }
  }
  std::stable_sort(routing_layers.begin(), routing_layers.end(),
                   [](idb::IdbLayerRouting* a, idb::IdbLayerRouting* b) { return a->get_order() < b->get_order(); });

  std::vector<std::pair<idb::IdbLayer*, int32_t>> layer_vec;
  layer_vec.reserve(routing_layers.size());
  for (auto* rl : routing_layers) {
    ExactEgrLayerSpec ls;
    ls.name = rl->get_name();
    ls.horizontal = rl->is_horizontal();
    ls.min_width = std::max(0, rl->get_min_width());
    int32_t spacing = 0;
    auto table = rl->get_spacing_table();
    auto parallel = (table != nullptr && table->is_parallel()) ? table->get_parallel() : nullptr;
    if (parallel != nullptr && !parallel->get_spacing_table().empty() && !parallel->get_spacing_table()[0].empty()) {
      const auto& prl_list = parallel->get_parallel_length_list();
      const size_t n_cols = parallel->get_spacing_table()[0].size();
      size_t prl_col = 0;
      for (size_t c = 0; c < prl_list.size() && c < n_cols; ++c) {
        if (prl_list[c] >= 0) {
          prl_col = c;
          break;
        }
      }
      spacing = parallel->get_spacing_table()[0][prl_col];
    } else if (rl->get_spacing_list() != nullptr) {
      spacing = rl->get_spacing_list()->get_spacing(rl->get_min_width());
    }
    ls.spacing = std::max(0, spacing);
    int32_t pitch = rl->get_pitch_prefer();
    if (pitch <= 0) {
      pitch = ls.horizontal ? rl->get_pitch_y() : rl->get_pitch_x();
    }
    if (pitch <= 0) {
      pitch = ls.horizontal ? rl->get_pitch_x() : rl->get_pitch_y();
    }
    if (pitch <= 0) {
      pitch = std::max(1, ls.min_width + ls.spacing);
    }
    ls.pitch = pitch;
    ls.track_offset = ls.horizontal ? rl->get_offset_y() : rl->get_offset_x();
    layer_vec.emplace_back(rl, static_cast<int32_t>(spec.layers.size()));
    spec.layers.push_back(std::move(ls));
  }
  if (spec.layers.empty()) {
    throw std::invalid_argument("ExactEgr::fromIdb found zero routing layers");
  }

  auto findLayerId = [&](idb::IdbLayer* layer) -> int32_t {
    for (const auto& [ptr, id] : layer_vec) {
      if (ptr == layer) {
        return id;
      }
    }
    return -1;
  };

  if (auto* tg_list = layout->get_track_grid_list()) {
    for (auto* tg : tg_list->get_track_grid_list()) {
      if (tg == nullptr || tg->get_track() == nullptr) {
        continue;
      }
      auto* tr = tg->get_track();
      const bool horiz = tr->is_track_horizontal();
      const int32_t start = static_cast<int32_t>(tr->get_start());
      const int32_t pitch = static_cast<int32_t>(tr->get_pitch());
      const int32_t count = static_cast<int32_t>(tg->get_track_num());
      for (auto* layer : tg->get_layer_list()) {
        const int32_t id = findLayerId(layer);
        if (id >= 0) {
          spec.layers[id].track_grids.push_back({horiz, start, pitch, count});
        }
      }
    }
  }

  int32_t bot_layer = 0;
  int32_t top_layer = 0;
  resolveActiveLayerRange(spec.layers, cfg, bot_layer, top_layer);
  ExactEgrGridInfo pin_grid;
  buildCellEdges(spec, cfg, bot_layer, top_layer, pin_grid);
  auto isActiveLayer = [&](idb::IdbLayer* layer) -> bool {
    const int32_t id = findLayerId(layer);
    return id >= bot_layer && id <= top_layer;
  };

  auto pushRectTo = [&](std::vector<ExactEgrObstacleSpec>& dst, idb::IdbLayer* layer, const idb::IdbRect* rect, ExactEgrObstacleClass cls) {
    if (rect == nullptr || rect->get_high_x() <= rect->get_low_x() || rect->get_high_y() <= rect->get_low_y()) {
      return;
    }
    const int32_t id = findLayerId(layer);
    if (id >= bot_layer && id <= top_layer) {
      dst.push_back({id, rect->get_low_x(), rect->get_low_y(), rect->get_high_x(), rect->get_high_y(), cls});
    }
  };
  auto pushShape = [&](idb::IdbLayerShape* shape, ExactEgrObstacleClass cls) {
    if (shape == nullptr) {
      return;
    }
    const int32_t id = findLayerId(shape->get_layer());
    if (id < bot_layer || id > top_layer) {
      return;
    }
    for (auto* rect : shape->get_rect_list()) {
      if (rect != nullptr && rect->get_high_x() > rect->get_low_x() && rect->get_high_y() > rect->get_low_y()) {
        spec.static_obstacles.push_back({id, rect->get_low_x(), rect->get_low_y(), rect->get_high_x(), rect->get_high_y(), cls});
      }
    }
  };
  auto pushVia = [&](idb::IdbVia* via, ExactEgrObstacleClass cls) {
    if (via == nullptr || via->peek_instance() == nullptr) {
      return;
    }
    auto top_shape = via->get_top_layer_shape();
    auto bot_shape = via->get_bottom_layer_shape();
    pushShape(&top_shape, cls);
    pushShape(&bot_shape, cls);
  };
  auto pushWireListGeometry = [&](std::vector<ExactEgrObstacleSpec>& dst, auto* wires, ExactEgrObstacleClass cls) -> bool {
    if (wires == nullptr) {
      return false;
    }
    bool added = false;
    for (auto* wire : wires->get_wire_list()) {
      if (wire == nullptr) {
        continue;
      }
      for (auto* seg : wire->get_segment_list()) {
        if (seg == nullptr) {
          continue;
        }
        const idb::IdbRoutingGeometry geometry(seg);
        for (const auto& [layer, rect] : geometry.rectangles()) {
          added = true;
          pushRectTo(dst, layer, &rect, cls);
        }
      }
    }
    return added;
  };
  auto isPhysicalPin = [](idb::IdbPin* pin) -> bool { return pin != nullptr && pin->get_term() != nullptr && pin->get_term()->get_port_number() > 0; };
  auto hasAtLeastTwoPhysicalPins = [&](idb::IdbNet* net) -> bool {
    int32_t count = 0;
    for (auto* pl : {net->get_instance_pin_list(), net->get_io_pins()}) {
      if (pl == nullptr) {
        continue;
      }
      for (auto* pin : pl->get_pin_list()) {
        if (!isPhysicalPin(pin)) {
          continue;
        }
        if (++count >= 2) {
          return true;
        }
      }
    }
    return false;
  };
  std::unordered_map<idb::IdbNet*, bool> two_phys_pin_cache;
  auto hasAtLeastTwoPhysicalPinsCached = [&](idb::IdbNet* net) -> bool {
    if (net == nullptr) {
      return false;
    }
    auto [it, inserted] = two_phys_pin_cache.emplace(net, false);
    if (inserted) {
      it->second = hasAtLeastTwoPhysicalPins(net);
    }
    return it->second;
  };
  auto isIoPadDirectNet = [](idb::IdbNet* net) -> bool {
    if (net == nullptr || !net->has_io_pins() || net->get_io_pins() == nullptr || net->get_io_pins()->get_pin_num() != 1
        || net->get_instance_list() == nullptr) {
      return false;
    }
    const auto& insts = net->get_instance_list()->get_instance_list();
    if (insts.size() != 1 || insts.front() == nullptr) {
      return false;
    }
    auto* master = insts.front()->get_cell_master();
    return master != nullptr && master->is_pad();
  };
  auto isPreservedFixedNet = [](idb::IdbNet* net) -> bool {
    return net != nullptr && net->get_wire_list() != nullptr && net->get_io_pins() != nullptr && net->get_instance_pin_list() != nullptr
           && preserveFixedRouting(*net);
  };
  std::unordered_map<idb::IdbNet*, bool> preserved_net_cache;
  auto isPreservedFixedCached = [&](idb::IdbNet* net) -> bool {
    if (net == nullptr || net->get_wire_list() == nullptr || !net->get_wire_list()->has_fixed_wire()) {
      return false;
    }
    auto [it, inserted] = preserved_net_cache.emplace(net, false);
    if (inserted) {
      it->second = isPreservedFixedNet(net);
    }
    return it->second;
  };
  auto pushInactivePin = [&](idb::IdbPin* pin, ExactEgrObstacleClass cls) {
    if (pin == nullptr) {
      return;
    }
    auto* net = pin->get_net();
    if (net != nullptr && !net->is_pdn() && !isIoPadDirectNet(net) && !isPreservedFixedCached(net) && hasAtLeastTwoPhysicalPinsCached(net)) {
      return;
    }
    for (auto* shape : pin->get_port_box_list()) {
      pushShape(shape, cls);
    }
    for (auto* via : pin->get_via_list()) {
      pushVia(via, cls);
    }
  };

  // Special net obstacles (PG stripes, rails, vias, polygons).
  if (auto* special_nets = design->get_special_net_list()) {
    for (auto* net : special_nets->get_net_list()) {
      if (net != nullptr) {
        pushWireListGeometry(spec.static_obstacles, net->get_wire_list(), ExactEgrObstacleClass::kPdn);
      }
    }
  }

  // Stationary macro/cell OBS and inactive pin obstacles.
  // Cache per-master active-layer geometry to skip non-active fixed cells in O(1).
  struct MasterActiveFlags
  {
    bool has_active_obs = true;
    bool has_active_pin = true;
  };
  std::unordered_map<idb::IdbCellMaster*, MasterActiveFlags> master_active_cache;
  idb::IdbCellMaster* last_master = nullptr;
  MasterActiveFlags last_master_flags{true, true};
  auto queryMasterActive = [&](idb::IdbCellMaster* master) -> MasterActiveFlags {
    if (master == nullptr) {
      return {true, true};
    }
    if (master == last_master) {
      return last_master_flags;
    }
    auto it = master_active_cache.find(master);
    if (it != master_active_cache.end()) {
      last_master = master;
      last_master_flags = it->second;
      return it->second;
    }
    MasterActiveFlags fl{false, false};
    for (auto* obs : master->get_obs_list()) {
      if (obs == nullptr) {
        continue;
      }
      for (auto* obs_layer : obs->get_obs_layer_list()) {
        if (obs_layer != nullptr && obs_layer->get_shape() != nullptr && isActiveLayer(obs_layer->get_shape()->get_layer())) {
          fl.has_active_obs = true;
          break;
        }
      }
      if (fl.has_active_obs) {
        break;
      }
    }
    for (auto* term : master->get_term_list()) {
      if (term == nullptr) {
        continue;
      }
      for (auto* port : term->get_port_list()) {
        if (port == nullptr) {
          continue;
        }
        if (!port->get_via_list().empty()) {
          fl.has_active_pin = true;
          break;
        }
        for (auto* shape : port->get_layer_shape()) {
          if (shape != nullptr && isActiveLayer(shape->get_layer())) {
            fl.has_active_pin = true;
            break;
          }
        }
        if (fl.has_active_pin) {
          break;
        }
      }
      if (fl.has_active_pin) {
        break;
      }
    }
    master_active_cache.emplace(master, fl);
    last_master = master;
    last_master_flags = fl;
    return fl;
  };

  if (auto* inst_list = design->get_instance_list()) {
    for (auto* inst : inst_list->get_instance_list()) {
      if (inst == nullptr) {
        continue;
      }
      auto* master = inst->get_cell_master();
      const bool is_macro = master != nullptr && master->is_block();
      const bool is_io_cell = master != nullptr && master->is_io_cell();
      const bool is_static = inst->is_fixed() || inst->is_cover() || (inst->is_placed() && (is_macro || is_io_cell));
      if (is_static) {
        const MasterActiveFlags fl = queryMasterActive(master);
        if (!fl.has_active_obs && !fl.has_active_pin) {
          continue;
        }
        const auto cls = is_macro ? ExactEgrObstacleClass::kMacroObs : ExactEgrObstacleClass::kBlockage;
        if (fl.has_active_obs) {
          for (auto* shape : inst->get_obs_box_list()) {
            pushShape(shape, cls);
          }
        }
        if (fl.has_active_pin) {
          if (auto* pin_list = inst->get_pin_list()) {
            for (auto* pin : pin_list->get_pin_list()) {
              pushInactivePin(pin, cls);
            }
          }
        }
      }
    }
  }
  if (auto* io_pins = design->get_io_pin_list()) {
    for (auto* pin : io_pins->get_pin_list()) {
      pushInactivePin(pin, ExactEgrObstacleClass::kBlockage);
    }
  }

  // DEF routing blockages.
  if (auto* blockages = design->get_blockage_list()) {
    for (auto* blockage : blockages->get_blockage_list()) {
      if (blockage != nullptr && blockage->is_routing_blockage()) {
        auto* rb = static_cast<idb::IdbRoutingBlockage*>(blockage);
        for (auto* rect : rb->get_rect_list()) {
          pushRectTo(spec.static_obstacles, rb->get_layer(), rect, ExactEgrObstacleClass::kBlockage);
        }
      }
    }
  }

  // Extract pin physical layer and center coordinate from port shapes and pin vias.
  auto extractPinGeom = [&](idb::IdbPin* pin, ExactEgrPinSpec& ps, std::vector<ExactEgrLayerRect>& rects) -> bool {
    rects.clear();
    auto& out_x = ps.x_dbu;
    auto& out_y = ps.y_dbu;
    auto& out_layer = ps.physical_layer;
    if (!isPhysicalPin(pin)) {
      return false;
    }
    int32_t best_layer = -1;
    int32_t llx = INT32_MAX;
    int32_t lly = INT32_MAX;
    int32_t urx = INT32_MIN;
    int32_t ury = INT32_MIN;
    auto accumulateShape = [&](idb::IdbLayerShape* shape) {
      if (shape == nullptr) {
        return;
      }
      const int32_t lid = findLayerId(shape->get_layer());
      if (lid < 0) {
        return;
      }
      if (isBetterPinRoutingLayer(lid, best_layer, bot_layer, top_layer)) {
        best_layer = lid;
        rects.clear();
        llx = INT32_MAX;
        lly = INT32_MAX;
        urx = INT32_MIN;
        ury = INT32_MIN;
      }
      if (lid == best_layer) {
        for (auto* rect : shape->get_rect_list()) {
          if (rect == nullptr) {
            continue;
          }
          rects.push_back({static_cast<int8_t>(lid), rect->get_low_x(), rect->get_low_y(), rect->get_high_x(), rect->get_high_y()});
          llx = std::min(llx, rect->get_low_x());
          lly = std::min(lly, rect->get_low_y());
          urx = std::max(urx, rect->get_high_x());
          ury = std::max(ury, rect->get_high_y());
        }
      }
    };
    for (auto* shape : pin->get_port_box_list()) {
      accumulateShape(shape);
    }
    for (auto* via : pin->get_via_list()) {
      if (via == nullptr || via->peek_instance() == nullptr) {
        continue;
      }
      auto top_shape = via->get_top_layer_shape();
      auto bot_shape = via->get_bottom_layer_shape();
      accumulateShape(&top_shape);
      accumulateShape(&bot_shape);
    }
    if (best_layer >= 0 && llx <= urx && lly <= ury) {
      out_x = static_cast<int32_t>((static_cast<int64_t>(llx) + urx) / 2);
      out_y = static_cast<int32_t>((static_cast<int64_t>(lly) + ury) / 2);
      out_layer = static_cast<int8_t>(best_layer);
      selectAccessBox(ps, rects, pin_grid);
      return true;
    }
    if (auto* coord = pin->get_average_coordinate()) {
      out_x = coord->get_x();
      out_y = coord->get_y();
      out_layer = (best_layer >= 0) ? static_cast<int8_t>(best_layer) : 0;
      return true;
    }
    return false;
  };

  // Thread-safe read-only driver pin lookup.
  auto findDrivingPin = [](idb::IdbNet* net) -> idb::IdbPin* {
    auto* inst_pins = net->get_instance_pin_list();
    auto* io_pins = net->get_io_pins();
    if (inst_pins != nullptr) {
      for (auto* pin : inst_pins->get_pin_list()) {
        if (pin != nullptr && pin->get_term() != nullptr
            && (pin->get_term()->get_direction() == idb::IdbConnectDirection::kOutput
                || pin->get_term()->get_direction() == idb::IdbConnectDirection::kOutputTriState)) {
          return pin;
        }
      }
    }
    if (io_pins != nullptr) {
      for (auto* io_pin : io_pins->get_pin_list()) {
        if (io_pin != nullptr && io_pin->get_term() != nullptr && io_pin->get_term()->get_direction() == idb::IdbConnectDirection::kInput) {
          return io_pin;
        }
      }
      for (auto* io_pin : io_pins->get_pin_list()) {
        if (io_pin != nullptr && io_pin->get_term() != nullptr && io_pin->get_term()->get_direction() == idb::IdbConnectDirection::kInOut) {
          return io_pin;
        }
      }
      if (!io_pins->get_pin_list().empty()) {
        return io_pins->get_pin_list().front();
      }
    }
    if (inst_pins != nullptr && !inst_pins->get_pin_list().empty()) {
      return inst_pins->get_pin_list().front();
    }
    return nullptr;
  };

  // Signal netlist and FIXED/COVER/SPECIAL (or preserved ROUTED) preroute obstacles.
  if (auto* net_list = design->get_net_list()) {
    const auto& nets = net_list->get_net_list();
    std::vector<idb::IdbNet*> valid_nets;
    valid_nets.reserve(nets.size());
    for (auto* net : nets) {
      if (net == nullptr) {
        continue;
      }
      if (net->is_pdn()) {
        pushWireListGeometry(spec.static_obstacles, net->get_special_wire_list(), ExactEgrObstacleClass::kPdn);
        pushWireListGeometry(spec.static_obstacles, net->get_wire_list(), ExactEgrObstacleClass::kPdn);
        continue;
      }
      valid_nets.push_back(net);
    }
    const int32_t n_valid = static_cast<int32_t>(valid_nets.size());
    spec.nets.resize(static_cast<size_t>(n_valid));

    const int32_t idb_threads = cfg.num_threads > 0 ? cfg.num_threads : std::max(1, omp_get_max_threads());
    const int32_t use_threads = (n_valid > 4096 && idb_threads > 1) ? idb_threads : 1;
    std::vector<std::vector<ExactEgrObstacleSpec>> tls_obs(static_cast<size_t>(use_threads));

#pragma omp parallel num_threads(use_threads) if (use_threads > 1)
    {
      const int32_t tid = (use_threads > 1) ? omp_get_thread_num() : 0;
      auto& local_obs = tls_obs[static_cast<size_t>(tid)];
      std::vector<ExactEgrLayerRect> rects;
#pragma omp for schedule(static)
      for (int32_t i = 0; i < n_valid; ++i) {
        auto* net = valid_nets[i];
        bool has_fixed_wire = false;
        const bool has_special_wire = pushWireListGeometry(local_obs, net->get_special_wire_list(), ExactEgrObstacleClass::kPreroute);
        bool has_routed_preroute = false;
        const bool io_pad_direct = isIoPadDirectNet(net);
        const bool preserve_fixed = isPreservedFixedNet(net);
        const bool single_or_empty = !hasAtLeastTwoPhysicalPins(net);
        const bool skip_routed_net = io_pad_direct || preserve_fixed || single_or_empty || (net->is_clock() && !cfg.route_clock_nets);
        if (auto* wl = net->get_wire_list()) {
          visitFixedGeometry(*net, [&](idb::IdbLayer* layer, const idb::IdbRect& rect, size_t) {
            has_fixed_wire = true;
            if (layer != nullptr && layer->is_routing()) {
              pushRectTo(local_obs, layer, &rect, ExactEgrObstacleClass::kPreroute);
            }
          });
          if (cfg.respect_routed_wires || skip_routed_net) {
            for (auto* wire : wl->get_wire_list()) {
              if (wire == nullptr || wire->get_wire_statement() != idb::IdbWiringStatement::kRouted) {
                continue;
              }
              for (auto* seg : wire->get_segment_list()) {
                if (seg == nullptr) {
                  continue;
                }
                const idb::IdbRoutingGeometry geometry(seg);
                for (const auto& [layer, rect] : geometry.rectangles()) {
                  has_routed_preroute = true;
                  pushRectTo(local_obs, layer, &rect, ExactEgrObstacleClass::kPreroute);
                }
              }
            }
          }
        }

        auto& ns = spec.nets[static_cast<size_t>(i)];
        ns.net_id = i;
        ns.name = net->get_net_name();
        ns.is_clock = net->is_clock();
        ns.has_fixed_preroute = has_fixed_wire || has_special_wire || has_routed_preroute;
        ns.is_fixed_routed = preserve_fixed || io_pad_direct;
        ns.is_complete_preroute = preserve_fixed && !net->is_clock() && !io_pad_direct && fixedGeometryConnectsPins(*net);
        const bool need_partial_geom = !ns.is_clock && !ns.is_fixed_routed && !single_or_empty && (has_fixed_wire || has_special_wire);

        if (need_partial_geom) {
          auto addFixedMetalRect = [&](idb::IdbLayer* layer, const idb::IdbRect& rect) {
            const int32_t lid = findLayerId(layer);
            if (lid >= 0) {
              ns.fixed_metal_rects.push_back({static_cast<int8_t>(lid), rect.get_low_x(), rect.get_low_y(), rect.get_high_x(), rect.get_high_y()});
            }
          };
          auto addFixedVia = [&](idb::IdbVia* via) {
            if (via == nullptr || via->peek_instance() == nullptr) {
              ns.has_unsupported_fixed_geometry = true;
              return;
            }
            auto top_shape = via->get_top_layer_shape();
            auto bot_shape = via->get_bottom_layer_shape();
            auto cut_shape = via->get_cut_layer_shape();
            int32_t top_lid = findLayerId(top_shape.get_layer());
            int32_t bot_lid = findLayerId(bot_shape.get_layer());
            if (top_lid < 0 || bot_lid < 0 || top_lid == bot_lid) {
              ns.has_unsupported_fixed_geometry = true;
              return;
            }
            idb::IdbRect top_bb = top_shape.get_bounding_box();
            idb::IdbRect bot_bb = bot_shape.get_bounding_box();
            if (bot_lid > top_lid) {
              std::swap(bot_lid, top_lid);
              std::swap(bot_bb, top_bb);
            }
            if (top_lid - bot_lid != 1) {
              ns.has_unsupported_fixed_geometry = true;
              return;
            }
            if (cut_shape.get_rect_list().size() > 1) {
              ns.has_approximate_fixed_geometry = true;
            }
            int32_t vx = static_cast<int32_t>((static_cast<int64_t>(bot_bb.get_low_x()) + bot_bb.get_high_x()) / 2);
            int32_t vy = static_cast<int32_t>((static_cast<int64_t>(bot_bb.get_low_y()) + bot_bb.get_high_y()) / 2);
            if (auto* coord = via->get_coordinate()) {
              vx = coord->get_x();
              vy = coord->get_y();
            }
            ExactEgrFixedVia fv;
            fv.x_dbu = vx;
            fv.y_dbu = vy;
            fv.bottom_layer = static_cast<int8_t>(bot_lid);
            fv.top_layer = static_cast<int8_t>(top_lid);
            fv.bottom_box = {bot_bb.get_low_x(), bot_bb.get_low_y(), bot_bb.get_high_x(), bot_bb.get_high_y()};
            fv.top_box = {top_bb.get_low_x(), top_bb.get_low_y(), top_bb.get_high_x(), top_bb.get_high_y()};
            fv.has_boxes = true;
            ns.fixed_vias.push_back(fv);
          };

          if (auto* wl = net->get_wire_list()) {
            for (auto* wire : wl->get_wire_list()) {
              if (wire == nullptr || !wire->is_fixed()) {
                continue;
              }
              for (auto* seg : wire->get_segment_list()) {
                if (seg == nullptr) {
                  continue;
                }
                const auto& pts = seg->get_point_list();
                for (size_t k = 1; k < pts.size(); ++k) {
                  if (pts[k - 1] != nullptr && pts[k] != nullptr && pts[k - 1]->get_x() != pts[k]->get_x() && pts[k - 1]->get_y() != pts[k]->get_y()) {
                    ns.has_unsupported_fixed_geometry = true;
                  }
                }
                if (auto* layer = dynamic_cast<idb::IdbLayerRouting*>(seg->get_layer())) {
                  if (seg->is_rect() && seg->get_delta_rect()) {
                    addFixedMetalRect(layer, seg->get_segment_rect());
                  }
                  seg->for_each_wire_rect([&](size_t, const idb::IdbRect& rect) { addFixedMetalRect(layer, rect); });
                }
                for (auto* via : seg->get_via_list()) {
                  addFixedVia(via);
                }
              }
            }
          }
          if (auto* swl = net->get_special_wire_list()) {
            for (auto* wire : swl->get_wire_list()) {
              if (wire == nullptr) {
                continue;
              }
              for (auto* seg : wire->get_segment_list()) {
                if (seg == nullptr) {
                  continue;
                }
                if (seg->is_polygon()) {
                  const auto& poly = seg->get_polygon();
                  bool ortho = poly.size() >= 4;
                  size_t distinct = 0;
                  if (!poly.empty()) {
                    const auto* prev = &poly.back();
                    for (const auto& pt : poly) {
                      if (prev->get_x() != pt.get_x() && prev->get_y() != pt.get_y()) {
                        ortho = false;
                      }
                      if (!(pt == *prev)) {
                        ++distinct;
                      }
                      prev = &pt;
                    }
                  }
                  if (!ortho || distinct < 4) {
                    ns.has_unsupported_fixed_geometry = true;
                  }
                } else {
                  const auto& pts = seg->get_point_list();
                  for (size_t k = 1; k < pts.size(); ++k) {
                    if (pts[k - 1] != nullptr && pts[k] != nullptr && pts[k - 1]->get_x() != pts[k]->get_x() && pts[k - 1]->get_y() != pts[k]->get_y()) {
                      ns.has_unsupported_fixed_geometry = true;
                    }
                  }
                }
                if (auto* layer = dynamic_cast<idb::IdbLayerRouting*>(seg->get_layer())) {
                  for (const auto& rect : seg->get_metal_rects()) {
                    addFixedMetalRect(layer, rect);
                  }
                }
                for (auto* via : seg->get_via_list()) {
                  addFixedVia(via);
                }
              }
            }
          }
        }

        auto appendPinCopperShapes = [&](idb::IdbPin* pin, std::vector<ExactEgrLayerRect>& dst) {
          auto pushPinShape = [&](idb::IdbLayerShape* shape) {
            if (shape == nullptr) {
              return;
            }
            const int32_t lid = findLayerId(shape->get_layer());
            if (lid < 0) {
              return;
            }
            for (auto* rect : shape->get_rect_list()) {
              if (rect != nullptr) {
                dst.push_back({static_cast<int8_t>(lid), rect->get_low_x(), rect->get_low_y(), rect->get_high_x(), rect->get_high_y()});
              }
            }
          };
          for (auto* shape : pin->get_port_box_list()) {
            pushPinShape(shape);
          }
          for (auto* via : pin->get_via_list()) {
            if (via == nullptr || via->peek_instance() == nullptr) {
              continue;
            }
            auto top_shape = via->get_top_layer_shape();
            auto bot_shape = via->get_bottom_layer_shape();
            pushPinShape(&top_shape);
            pushPinShape(&bot_shape);
          }
        };

        idb::IdbPin* drv = findDrivingPin(net);

        auto* inst_pins = net->get_instance_pin_list();
        auto* io_pins = net->get_io_pins();
        const size_t est_pins = (inst_pins != nullptr ? inst_pins->get_pin_list().size() : 0) + (io_pins != nullptr ? io_pins->get_pin_list().size() : 0);
        const bool cap_signal_fanout = (!ns.is_clock && cfg.max_routable_signal_fanout > 0);
        const size_t max_pins_extract =
            cap_signal_fanout ? (static_cast<size_t>(cfg.max_routable_signal_fanout) + 1u) : std::numeric_limits<size_t>::max();
        ns.pins.reserve(std::min(est_pins, max_pins_extract));

        if (inst_pins != nullptr) {
          for (auto* pin : inst_pins->get_pin_list()) {
            if (pin == nullptr) {
              continue;
            }
            auto* inst = pin->get_instance();
            if (inst == nullptr) {
              continue;
            }
            ExactEgrPinSpec ps;
            if (!extractPinGeom(pin, ps, rects)) {
              continue;
            }
            const auto& iname = inst->get_name();
            const auto& pname = pin->get_pin_name();
            ps.name.reserve(iname.size() + 1 + pname.size());
            ps.name.append(iname);
            ps.name.push_back(':');
            ps.name.append(pname);
            ps.is_driver = (pin == drv);
            auto* master = inst->get_cell_master();
            ps.is_macro_pin = (master != nullptr && master->is_block());
            ps.is_io_pin = false;
            if (need_partial_geom) {
              appendPinCopperShapes(pin, ps.shapes);
            }
            ns.pins.push_back(std::move(ps));
            if (ns.pins.size() >= max_pins_extract) {
              break;
            }
          }
        }
        if (io_pins != nullptr && ns.pins.size() < max_pins_extract) {
          for (auto* pin : io_pins->get_pin_list()) {
            if (pin == nullptr) {
              continue;
            }
            ExactEgrPinSpec ps;
            if (!extractPinGeom(pin, ps, rects)) {
              continue;
            }
            ps.name = pin->get_pin_name();
            ps.is_driver = (pin == drv);
            ps.is_macro_pin = false;
            ps.is_io_pin = true;
            if (need_partial_geom) {
              appendPinCopperShapes(pin, ps.shapes);
            }
            ns.pins.push_back(std::move(ps));
            if (ns.pins.size() >= max_pins_extract) {
              break;
            }
          }
        }
      }
    }

    size_t extra_obs = 0;
    for (const auto& lo : tls_obs) {
      extra_obs += lo.size();
    }
    if (extra_obs > 0) {
      spec.static_obstacles.reserve(spec.static_obstacles.size() + extra_obs);
      for (const auto& lo : tls_obs) {
        spec.static_obstacles.insert(spec.static_obstacles.end(), lo.begin(), lo.end());
      }
    }
  }

  return spec;
}

}  // namespace

struct ExactEgrSession::Impl
{
  static inline uint64_t splitMix64(uint64_t x)
  {
    x += 0x9e3779b97f4a7c15ULL;
    x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ULL;
    x = (x ^ (x >> 27)) * 0x94d049bb133111ebULL;
    return x ^ (x >> 31);
  }

  static inline uint64_t usageEdgeZobrist(uint32_t idx, int16_t u)
  {
    if (u == 0) {
      return 0ULL;
    }
    return splitMix64((static_cast<uint64_t>(idx) << 16) ^ static_cast<uint64_t>(static_cast<uint16_t>(u)) ^ 0xa5a5a5a55a5a5a5aULL);
  }

  ExactEgrConfig cfg;
  ExactGrid3D grid;
  Flute::LutLease flute_lease;
  int32_t num_threads = 1;
  double init_ms = 0.0;
  uint64_t epoch = 0;
  uint64_t usage_hash = 0;
  int64_t total_overflow_units = 0;
  uint64_t epoch_dirty_log_base_epoch = 1;
  std::vector<std::pair<uint64_t, int32_t>> epoch_dirty_log;
  uint64_t grid_generation = 0;

  // Pending net specs consumed and cleared by buildInitial.
  std::vector<ExactEgrNetSpec> pending_nets;
  bool built = false;

  std::vector<NetMeta> metas;
  std::unordered_map<std::string, int32_t> name_to_net_id;
  bool name_index_built = false;
  std::string string_pool;
  std::vector<ExactEgrRouteVertex> arena_vertices;
  std::vector<ExactEgrRouteEdge> arena_edges;
  std::vector<ArenaPin> arena_pins;
  std::vector<ExactEgrGridSeg> arena_segs;
  std::vector<ExactEgrGridVia> arena_vias;
  std::unordered_map<int32_t, ExactEgrNetRoute> dynamic_routes;
  std::unordered_map<int32_t, std::shared_ptr<const PartialPrerouteModel>> sparse_fixed_models;
  bool has_protected_preroute_nets = false;

  const PartialPrerouteModel* getFixedModel(int32_t net_id) const
  {
    if (sparse_fixed_models.empty()) {
      return nullptr;
    }
    auto it = sparse_fixed_models.find(net_id);
    return (it != sparse_fixed_models.end()) ? it->second.get() : nullptr;
  }

  void ensureNameIndex()
  {
    if (name_index_built) {
      return;
    }
    name_to_net_id.clear();
    name_to_net_id.reserve(metas.size() * 2 + 16);
    for (int32_t id = 0; id < static_cast<int32_t>(metas.size()); ++id) {
      const auto& m = metas[id];
      if (m.name_len > 0) {
        name_to_net_id[readString(m.name_off, m.name_len)] = id;
      }
    }
    name_index_built = true;
  }

  std::string readString(uint32_t off, uint16_t len) const
  {
    if (len == 0 || off + len > string_pool.size()) {
      return {};
    }
    return string_pool.substr(off, len);
  }

  void recordDirtyNet(int32_t net_id, uint64_t ep)
  {
    if (net_id < 0 || net_id >= static_cast<int32_t>(metas.size())) {
      return;
    }
    metas[net_id].dirty_epoch = ep;
    epoch_dirty_log.emplace_back(ep, net_id);
    if (epoch_dirty_log.size() > std::max<size_t>(4096, metas.size() * 4)) {
      epoch_dirty_log.clear();
      epoch_dirty_log.reserve(metas.size());
      for (int32_t id = 0; id < static_cast<int32_t>(metas.size()); ++id) {
        if (metas[id].dirty_epoch > epoch_dirty_log_base_epoch) {
          epoch_dirty_log.emplace_back(metas[id].dirty_epoch, id);
        }
      }
      std::sort(epoch_dirty_log.begin(), epoch_dirty_log.end());
    }
  }

  void applyUsageDelta(const ExactEgrGridSeg* segs, int32_t n_segs, const ExactEgrGridVia* vias, int32_t n_vias, int16_t wire_units, int16_t sign)
  {
    visitRouteUsage(grid, segs, n_segs, vias, n_vias, wire_units, cfg.via_demand_units, [&](uint32_t idx, int16_t units) {
      const int16_t prev = grid.usage[idx];
      const int32_t updated = static_cast<int32_t>(prev) + static_cast<int32_t>(sign) * static_cast<int32_t>(units);
      const int16_t next = static_cast<int16_t>(clampInt(updated, 0, INT16_MAX));
      if (next != prev) {
        grid.usage[idx] = next;
        usage_hash ^= usageEdgeZobrist(idx, prev) ^ usageEdgeZobrist(idx, next);
        const int32_t usable = grid.usableUnits(idx);
        const int32_t old_ov = prev > usable ? (static_cast<int32_t>(prev) - usable) : 0;
        const int32_t new_ov = next > usable ? (static_cast<int32_t>(next) - usable) : 0;
        total_overflow_units += static_cast<int64_t>(new_ov - old_ov);
      }
    });
  }

  void applyUsageDeltaAtomic(const ExactEgrGridSeg* segs, int32_t n_segs, const ExactEgrGridVia* vias, int32_t n_vias, int16_t wire_units, int16_t sign,
                             Grid2DCostCache& cost_cache, std::vector<uint32_t>& tls_hb2, std::vector<uint32_t>& tls_vb2)
  {
    visitRouteUsage(grid, segs, n_segs, vias, n_vias, wire_units, cfg.via_demand_units, [&](uint32_t idx, int16_t units, bool horiz, int32_t ex, int32_t ey) {
      const int32_t delta = static_cast<int32_t>(sign) * static_cast<int32_t>(units);
      int16_t prev = __atomic_load_n(&grid.usage[idx], __ATOMIC_RELAXED);
      for (;;) {
        const int16_t next = static_cast<int16_t>(clampInt(static_cast<int32_t>(prev) + delta, 0, INT16_MAX));
        if (next == prev) {
          return;
        }
        if (__atomic_compare_exchange_n(&grid.usage[idx], &prev, next, true, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
          const uint64_t h_delta = usageEdgeZobrist(idx, prev) ^ usageEdgeZobrist(idx, next);
          __atomic_fetch_xor(&usage_hash, h_delta, __ATOMIC_RELAXED);
          const int32_t usable = grid.usableUnits(idx);
          const int32_t old_ov = prev > usable ? (static_cast<int32_t>(prev) - usable) : 0;
          const int32_t new_ov = next > usable ? (static_cast<int32_t>(next) - usable) : 0;
          const int64_t ov_delta = static_cast<int64_t>(new_ov - old_ov);
          if (ov_delta != 0) {
            __atomic_fetch_add(&total_overflow_units, ov_delta, __ATOMIC_RELAXED);
          }
          cost_cache.markDirtyAtomic(horiz, ex, ey, tls_hb2, tls_vb2);
          return;
        }
      }
    });
  }

  template <typename Fn>
  void visitNetUsage(int32_t net_id, Fn&& fn) const
  {
    if (net_id < 0 || net_id >= static_cast<int32_t>(metas.size())) {
      return;
    }
    const auto& meta = metas[net_id];
    if (meta.isDeleted() || meta.status != ExactEgrNetStatus::kRouted) {
      return;
    }
    const int16_t wu = static_cast<int16_t>(meta.track_demand_units);
    if (meta.inDynamic()) {
      auto it = dynamic_routes.find(net_id);
      if (it != dynamic_routes.end()) {
        const auto& r = it->second;
        visitRouteUsage(grid, r.grid_segs.data(), static_cast<int32_t>(r.grid_segs.size()), r.grid_vias.data(), static_cast<int32_t>(r.grid_vias.size()), wu,
                        cfg.via_demand_units, std::forward<Fn>(fn));
      }
    } else {
      visitRouteUsage(grid, arena_segs.data() + meta.s_off, static_cast<int32_t>(meta.s_cnt), arena_vias.data() + meta.via_off,
                      static_cast<int32_t>(meta.via_cnt), wu, cfg.via_demand_units, std::forward<Fn>(fn));
    }
  }

  void applyNetUsage(int32_t net_id, int16_t sign)
  {
    visitNetUsage(net_id, [&](uint32_t idx, int16_t units) {
      const int16_t prev = grid.usage[idx];
      const int32_t updated = static_cast<int32_t>(prev) + static_cast<int32_t>(sign) * static_cast<int32_t>(units);
      const int16_t next = static_cast<int16_t>(clampInt(updated, 0, INT16_MAX));
      if (next != prev) {
        grid.usage[idx] = next;
        usage_hash ^= usageEdgeZobrist(idx, prev) ^ usageEdgeZobrist(idx, next);
        const int32_t usable = grid.usableUnits(idx);
        const int32_t old_ov = prev > usable ? (static_cast<int32_t>(prev) - usable) : 0;
        const int32_t new_ov = next > usable ? (static_cast<int32_t>(next) - usable) : 0;
        total_overflow_units += static_cast<int64_t>(new_ov - old_ov);
      }
    });
  }

  SelfUsageDelta buildSelfUsageDelta(int32_t net_id) const
  {
    SelfUsageDelta delta;
    visitNetUsage(net_id, [&](uint32_t idx, int16_t units) { delta.entries.emplace_back(idx, units); });
    std::sort(delta.entries.begin(), delta.entries.end());
    std::vector<std::pair<uint32_t, int16_t>> merged;
    merged.reserve(delta.entries.size());
    for (const auto& kv : delta.entries) {
      if (!merged.empty() && merged.back().first == kv.first) {
        merged.back().second = static_cast<int16_t>(merged.back().second + kv.second);
      } else {
        merged.push_back(kv);
      }
    }
    delta.entries = std::move(merged);
    return delta;
  }

  void applyCellBox(const ExactEgrBBox& box, int16_t blockage_units, int16_t sign)
  {
    if (blockage_units <= 0 || grid.num_active_layers <= 0) {
      return;
    }
    const int32_t gx_lo = coordToGCell(grid.info.x_edges, box.xl);
    const int32_t gx_hi = coordToGCell(grid.info.x_edges, box.xh);
    const int32_t gy_lo = coordToGCell(grid.info.y_edges, box.yl);
    const int32_t gy_hi = coordToGCell(grid.info.y_edges, box.yh);
    const int32_t a = 0;
    auto updateCellBlocked = [&](uint32_t idx) {
      const int32_t old_usable = grid.usableUnits(idx);
      const int32_t v = static_cast<int32_t>(grid.cell_blocked[idx]) + static_cast<int32_t>(sign) * static_cast<int32_t>(blockage_units);
      grid.cell_blocked[idx] = static_cast<uint16_t>(clampInt(v, 0, UINT16_MAX));
      const int32_t new_usable = grid.usableUnits(idx);
      if (new_usable != old_usable) {
        const int32_t u = static_cast<int32_t>(grid.usage[idx]);
        const int32_t old_ov = u > old_usable ? (u - old_usable) : 0;
        const int32_t new_ov = u > new_usable ? (u - new_usable) : 0;
        total_overflow_units += static_cast<int64_t>(new_ov - old_ov);
      }
    };
    if (grid.active_horizontal[a]) {
      for (int32_t gy = gy_lo; gy <= gy_hi; ++gy) {
        for (int32_t gx = gx_lo; gx <= gx_hi; ++gx) {
          if (grid.hasEdge(a, gx, gy)) {
            updateCellBlocked(grid.edgeIdx(a, gx, gy));
          }
        }
      }
    } else {
      for (int32_t gx = gx_lo; gx <= gx_hi; ++gx) {
        for (int32_t gy = gy_lo; gy <= gy_hi; ++gy) {
          if (grid.hasEdge(a, gx, gy)) {
            updateCellBlocked(grid.edgeIdx(a, gx, gy));
          }
        }
      }
    }
  }

  void initFromSpecImpl(const ExactEgrDesignSpec& spec, const ExactEgrConfig& input_cfg, std::vector<ExactEgrNetSpec>* movable_nets = nullptr)
  {
    ++grid_generation;
    const double t0 = omp_get_wtime();
    cfg = input_cfg;
    if (cfg.gcell_row_mult < 1) {
      throw std::invalid_argument("ExactEgr: gcell_row_mult must be >= 1");
    }
    if (spec.row_height <= 0) {
      throw std::invalid_argument("ExactEgr: row_height must be > 0");
    }
    if (spec.layers.empty()) {
      throw std::invalid_argument("ExactEgr: design spec must contain routing layers");
    }
    num_threads = cfg.num_threads > 0 ? cfg.num_threads : std::max(1, omp_get_max_threads());

    int32_t bot_layer = 0;
    int32_t top_layer = 0;
    resolveActiveLayerRange(spec.layers, cfg, bot_layer, top_layer);

    grid.info.micron_dbu = spec.micron_dbu > 0 ? spec.micron_dbu : 1000;
    grid.info.row_height = spec.row_height;
    grid.info.gcell_row_mult = cfg.gcell_row_mult;
    grid.info.bottom_active_layer = bot_layer;
    const auto& bottom = spec.layers[bot_layer];
    grid.bottom_active_pitch_dbu = bottom.pitch;
    for (const auto& track : bottom.track_grids) {
      if (track.horizontal == bottom.horizontal && track.count > 0 && track.pitch > 0) {
        grid.bottom_active_pitch_dbu = track.pitch;
        break;
      }
    }
    grid.max_jog_dbu = 0;
    if (cfg.max_bottom_layer_wrong_way_pitches > 0.0 && grid.bottom_active_pitch_dbu > 0) {
      const double limit = std::floor(cfg.max_bottom_layer_wrong_way_pitches * static_cast<double>(grid.bottom_active_pitch_dbu) + 1e-9);
      // Saturate before conversion even for an unbounded user-supplied limit.
      grid.max_jog_dbu = limit >= static_cast<double>(INT64_MAX) ? INT64_MAX : static_cast<int64_t>(limit);
    }
    grid.info.top_active_layer = top_layer;
    grid.info.all_layer_names.clear();
    grid.info.all_layer_horizontal.clear();
    for (const auto& ls : spec.layers) {
      grid.info.all_layer_names.push_back(ls.name);
      grid.info.all_layer_horizontal.push_back(ls.horizontal);
    }
    grid.num_active_layers = top_layer - bot_layer + 1;
    grid.active_horizontal.resize(static_cast<size_t>(grid.num_active_layers));
    grid.active_h_layers.clear();
    grid.active_v_layers.clear();
    for (int32_t a = 0; a < grid.num_active_layers; ++a) {
      const bool horiz = spec.layers[bot_layer + a].horizontal;
      grid.active_horizontal[a] = horiz;
      if (horiz) {
        grid.active_h_layers.push_back(a);
      } else {
        grid.active_v_layers.push_back(a);
      }
    }

    buildCellEdges(spec, cfg, bot_layer, top_layer, grid.info);
    grid.info.nx = static_cast<int32_t>(grid.info.x_edges.size()) - 1;
    grid.info.ny = static_cast<int32_t>(grid.info.y_edges.size()) - 1;
    grid.x_centers.resize(static_cast<size_t>(grid.info.nx));
    grid.y_centers.resize(static_cast<size_t>(grid.info.ny));
    for (int32_t x = 0; x < grid.info.nx; ++x) {
      grid.x_centers[x] = static_cast<int32_t>((static_cast<int64_t>(grid.info.x_edges[x]) + grid.info.x_edges[x + 1]) / 2);
    }
    for (int32_t y = 0; y < grid.info.ny; ++y) {
      grid.y_centers[y] = static_cast<int32_t>((static_cast<int64_t>(grid.info.y_edges[y]) + grid.info.y_edges[y + 1]) / 2);
    }

    grid.layer_dim_x.resize(static_cast<size_t>(grid.num_active_layers));
    grid.layer_dim_y.resize(static_cast<size_t>(grid.num_active_layers));
    grid.layer_edge_offset.resize(static_cast<size_t>(grid.num_active_layers) + 1, 0);
    for (int32_t a = 0; a < grid.num_active_layers; ++a) {
      if (grid.active_horizontal[a]) {
        grid.layer_dim_x[a] = std::max(0, grid.info.nx - 1);
        grid.layer_dim_y[a] = grid.info.ny;
      } else {
        grid.layer_dim_x[a] = grid.info.nx;
        grid.layer_dim_y[a] = std::max(0, grid.info.ny - 1);
      }
      const uint64_t cnt = static_cast<uint64_t>(grid.layer_dim_x[a]) * static_cast<uint64_t>(grid.layer_dim_y[a]);
      if (grid.layer_edge_offset[a] + cnt > UINT32_MAX) {
        throw std::length_error("ExactEgr: 3D edge count exceeds 32-bit index space");
      }
      grid.layer_edge_offset[a + 1] = grid.layer_edge_offset[a] + static_cast<uint32_t>(cnt);
    }
    const size_t total_edges = static_cast<size_t>(grid.edgeCount());
    grid.raw_supply.assign(total_edges, 0);
    grid.static_blocked.assign(total_edges, 0);
    grid.cell_blocked.assign(total_edges, 0);
    grid.usage.assign(total_edges, 0);
    usage_hash = 0;
    total_overflow_units = 0;
    grid.edge_flags.assign(total_edges, 0);

    std::vector<std::vector<const ExactEgrObstacleSpec*>> obs_by_layer(static_cast<size_t>(grid.num_active_layers));
    for (const auto& obs : spec.static_obstacles) {
      const int32_t a = obs.layer - bot_layer;
      if (a >= 0 && a < grid.num_active_layers && obs.xh > obs.xl && obs.yh > obs.yl) {
        obs_by_layer[a].push_back(&obs);
      }
    }

    // Count per-layer tracks and project static obstacle union into static_blocked.
    for (int32_t a = 0; a < grid.num_active_layers; ++a) {
      const auto& ls = spec.layers[bot_layer + a];
      const bool horiz = grid.active_horizontal[a];
      const int32_t perp_lo = horiz ? spec.die.yl : spec.die.xl;
      const int32_t perp_hi = horiz ? spec.die.yh : spec.die.xh;
      const std::vector<int32_t> tracks = collectLayerTracks(ls, perp_lo, perp_hi);
      const auto& perp_edges = horiz ? grid.info.y_edges : grid.info.x_edges;
      const auto& para_centers = horiz ? grid.x_centers : grid.y_centers;
      const int32_t n_perp = horiz ? grid.info.ny : grid.info.nx;
      const int32_t n_para_edges = horiz ? grid.layer_dim_x[a] : grid.layer_dim_y[a];
      const int32_t inflate = (ls.min_width + 1) / 2 + ls.spacing;

      std::vector<int32_t> t_beg(static_cast<size_t>(n_perp), 0);
      std::vector<int32_t> t_end(static_cast<size_t>(n_perp), 0);
      for (int32_t p = 0; p < n_perp; ++p) {
        const int32_t clo = perp_edges[p];
        const int32_t chi = perp_edges[p + 1];
        const auto it0 = std::lower_bound(tracks.begin(), tracks.end(), clo);
        const auto it1 = (p + 1 == n_perp) ? std::upper_bound(tracks.begin(), tracks.end(), chi) : std::lower_bound(tracks.begin(), tracks.end(), chi);
        t_beg[p] = static_cast<int32_t>(it0 - tracks.begin());
        t_end[p] = static_cast<int32_t>(it1 - tracks.begin());
        const uint16_t sup_u = static_cast<uint16_t>(std::min<int32_t>(UINT16_MAX, (t_end[p] - t_beg[p]) * kExactEgrTrackUnit));
        for (int32_t e = 0; e < n_para_edges; ++e) {
          const uint32_t idx = horiz ? grid.edgeIdx(a, e, p) : grid.edgeIdx(a, p, e);
          grid.raw_supply[idx] = sup_u;
        }
      }

      // Bucket obstacles by perpendicular GCell slice.
      std::vector<std::vector<const ExactEgrObstacleSpec*>> buckets(static_cast<size_t>(n_perp));
      for (const auto* obs : obs_by_layer[a]) {
        const int32_t plo = (horiz ? obs->yl : obs->xl) - inflate;
        const int32_t phi = (horiz ? obs->yh : obs->xh) + inflate;
        const int32_t p0 = coordToGCell(perp_edges, plo);
        const int32_t p1 = coordToGCell(perp_edges, phi);
        for (int32_t p = p0; p <= p1; ++p) {
          buckets[p].push_back(obs);
        }
      }

      const int32_t obs_threads = (n_perp >= 64 && num_threads > 1) ? num_threads : 1;
#pragma omp parallel num_threads(obs_threads) if (obs_threads > 1)
      {
        std::vector<uint64_t> blocked_mask(static_cast<size_t>(n_para_edges), 0);
        std::vector<uint64_t> macro_mask(static_cast<size_t>(n_para_edges), 0);
#pragma omp for schedule(dynamic, 16)
        for (int32_t p = 0; p < n_perp; ++p) {
          const int32_t n_tr = t_end[p] - t_beg[p];
          if (n_tr <= 0 || buckets[p].empty() || n_para_edges <= 0) {
            continue;
          }
          auto resolveObsSpan = [&](const ExactEgrObstacleSpec* obs, int32_t& b0, int32_t& b1, int32_t& e0, int32_t& e1, int32_t& alo, int32_t& ahi) -> bool {
            const int32_t plo = (horiz ? obs->yl : obs->xl) - inflate;
            const int32_t phi = (horiz ? obs->yh : obs->xh) + inflate;
            const auto beg_it = tracks.begin() + t_beg[p];
            const auto end_it = tracks.begin() + t_end[p];
            const auto it0 = std::upper_bound(beg_it, end_it, plo);
            const auto it1 = std::lower_bound(beg_it, end_it, phi);
            if (it0 >= it1) {
              return false;
            }
            b0 = static_cast<int32_t>(it0 - beg_it);
            b1 = static_cast<int32_t>(it1 - beg_it);
            alo = horiz ? obs->xl : obs->yl;
            ahi = horiz ? obs->xh : obs->yh;
            e0 = clampInt(static_cast<int32_t>(std::upper_bound(para_centers.begin(), para_centers.end(), alo) - para_centers.begin()) - 1, 0,
                          n_para_edges - 1);
            e1 = clampInt(static_cast<int32_t>(std::lower_bound(para_centers.begin(), para_centers.end(), ahi) - para_centers.begin()) - 1, 0,
                          n_para_edges - 1);
            return ahi > para_centers[e0] && alo < para_centers[e1 + 1];
          };
          if (n_tr <= 64) {
            std::fill(blocked_mask.begin(), blocked_mask.end(), 0ull);
            std::fill(macro_mask.begin(), macro_mask.end(), 0ull);
            for (const auto* obs : buckets[p]) {
              int32_t b0 = 0, b1 = 0, e0 = 0, e1 = 0, alo = 0, ahi = 0;
              if (!resolveObsSpan(obs, b0, b1, e0, e1, alo, ahi)) {
                continue;
              }
              const int32_t cnt = b1 - b0;
              const uint64_t bits = (cnt >= 64) ? ~0ull : (((1ull << cnt) - 1ull) << b0);
              const bool is_macro = (obs->obs_class == ExactEgrObstacleClass::kMacroObs);
              for (int32_t e = e0; e <= e1; ++e) {
                if (ahi > para_centers[e] && alo < para_centers[e + 1]) {
                  blocked_mask[e] |= bits;
                  if (is_macro) {
                    macro_mask[e] |= bits;
                  }
                }
              }
            }
            for (int32_t e = 0; e < n_para_edges; ++e) {
              if (blocked_mask[e] == 0) {
                continue;
              }
              const uint32_t idx = horiz ? grid.edgeIdx(a, e, p) : grid.edgeIdx(a, p, e);
              const int32_t b_cnt = std::popcount(blocked_mask[e]);
              grid.static_blocked[idx] = static_cast<uint16_t>(std::min<int32_t>(grid.raw_supply[idx], b_cnt * kExactEgrTrackUnit));
              if (std::popcount(macro_mask[e]) >= n_tr) {
                grid.edge_flags[idx] |= kEdgeHardMacroBlocked;
              }
            }
          } else {
            // Wide-GCell fallback (> 64 tracks per GCell).
            std::vector<std::vector<uint8_t>> edge_tr(static_cast<size_t>(n_para_edges));
            std::vector<std::vector<uint8_t>> edge_mac(static_cast<size_t>(n_para_edges));
            for (const auto* obs : buckets[p]) {
              int32_t b0 = 0, b1 = 0, e0 = 0, e1 = 0, alo = 0, ahi = 0;
              if (!resolveObsSpan(obs, b0, b1, e0, e1, alo, ahi)) {
                continue;
              }
              const bool is_macro = (obs->obs_class == ExactEgrObstacleClass::kMacroObs);
              for (int32_t e = e0; e <= e1; ++e) {
                if (ahi > para_centers[e] && alo < para_centers[e + 1]) {
                  if (edge_tr[e].empty()) {
                    edge_tr[e].assign(static_cast<size_t>(n_tr), 0);
                    edge_mac[e].assign(static_cast<size_t>(n_tr), 0);
                  }
                  for (int32_t b = b0; b < b1; ++b) {
                    edge_tr[e][b] = 1;
                    if (is_macro) {
                      edge_mac[e][b] = 1;
                    }
                  }
                }
              }
            }
            for (int32_t e = 0; e < n_para_edges; ++e) {
              if (edge_tr[e].empty()) {
                continue;
              }
              int32_t b_cnt = 0;
              int32_t m_cnt = 0;
              for (int32_t b = 0; b < n_tr; ++b) {
                b_cnt += edge_tr[e][b];
                m_cnt += edge_mac[e][b];
              }
              const uint32_t idx = horiz ? grid.edgeIdx(a, e, p) : grid.edgeIdx(a, p, e);
              grid.static_blocked[idx] = static_cast<uint16_t>(std::min<int32_t>(grid.raw_supply[idx], b_cnt * kExactEgrTrackUnit));
              if (m_cnt >= n_tr) {
                grid.edge_flags[idx] |= kEdgeHardMacroBlocked;
              }
            }
          }
        }
      }

      // Project below-active pin landings onto the bottom active layer (capped to preserve local escape tracks).
      if (a == 0 && cfg.enable_pin_access_blockage && bot_layer > 0 && n_para_edges > 0) {
        std::vector<std::vector<std::pair<int32_t, int32_t>>> pin_buckets(static_cast<size_t>(n_perp));
        for (const auto& net : spec.nets) {
          if (net.is_fixed_routed || net.pins.size() < 2
              || (!net.is_clock && cfg.max_routable_signal_fanout > 0
                  && static_cast<int32_t>(net.pins.size()) > cfg.max_routable_signal_fanout)) {
            continue;
          }
          for (const auto& pin : net.pins) {
            if (pin.physical_layer >= bot_layer || pin.is_macro_pin) {
              continue;
            }
            const int32_t p_perp = horiz ? pin.y_dbu : pin.x_dbu;
            const int32_t p_para = horiz ? pin.x_dbu : pin.y_dbu;
            const int32_t p_idx = coordToGCell(perp_edges, p_perp);
            pin_buckets[p_idx].emplace_back(p_perp, p_para);
          }
        }
#pragma omp parallel num_threads(obs_threads) if (obs_threads > 1)
        {
          std::vector<uint64_t> pin_mask(static_cast<size_t>(n_para_edges), 0);
#pragma omp for schedule(dynamic, 16)
          for (int32_t p = 0; p < n_perp; ++p) {
            const int32_t n_tr = t_end[p] - t_beg[p];
            if (n_tr <= 0 || pin_buckets[p].empty()) {
              continue;
            }
            const auto beg_it = tracks.begin() + t_beg[p];
            const auto end_it = tracks.begin() + t_end[p];
            auto applyPinCount = [&](int32_t e, int32_t pin_tr) {
              if (pin_tr <= 0) {
                return;
              }
              const uint32_t idx = horiz ? grid.edgeIdx(a, e, p) : grid.edgeIdx(a, p, e);
              if ((grid.edge_flags[idx] & kEdgeHardMacroBlocked) != 0) {
                return;
              }
              const int32_t raw_u = static_cast<int32_t>(grid.raw_supply[idx]);
              const int32_t stat_u = static_cast<int32_t>(grid.static_blocked[idx]);
              const int32_t usable_u = raw_u - stat_u;
              if (usable_u <= 2 * kExactEgrTrackUnit) {
                return;
              }
              // Retain at least max(2 tracks, 35% of usable tracks) on non-macro edges.
              const int32_t min_keep_u = std::min(usable_u, std::max<int32_t>(2 * kExactEgrTrackUnit, (usable_u * 35 + 99) / 100));
              const int32_t max_add_u = std::max(0, usable_u - min_keep_u);
              const int32_t add_u = std::min(pin_tr * kExactEgrTrackUnit, max_add_u);
              if (add_u > 0) {
                grid.static_blocked[idx] = static_cast<uint16_t>(stat_u + add_u);
              }
            };
            auto nearestTrackAndEdge = [&](int32_t p_perp, int32_t p_para, int32_t& out_b, int32_t& out_e) {
              const auto it = std::lower_bound(beg_it, end_it, p_perp);
              if (it == end_it) {
                out_b = n_tr - 1;
              } else if (it == beg_it) {
                out_b = 0;
              } else {
                const auto prev_it = it - 1;
                out_b = ((*it - p_perp) < (p_perp - *prev_it)) ? static_cast<int32_t>(it - beg_it) : static_cast<int32_t>(prev_it - beg_it);
              }
              out_e = clampInt(static_cast<int32_t>(std::upper_bound(para_centers.begin(), para_centers.end(), p_para) - para_centers.begin()) - 1, 0,
                               n_para_edges - 1);
            };
            if (n_tr <= 64) {
              std::fill(pin_mask.begin(), pin_mask.end(), 0ull);
              for (const auto& [p_perp, p_para] : pin_buckets[p]) {
                int32_t b = 0;
                int32_t e = 0;
                nearestTrackAndEdge(p_perp, p_para, b, e);
                pin_mask[e] |= (1ull << static_cast<uint32_t>(b));
              }
              for (int32_t e = 0; e < n_para_edges; ++e) {
                applyPinCount(e, std::popcount(pin_mask[e]));
              }
            } else {
              std::vector<std::vector<uint8_t>> edge_tr(static_cast<size_t>(n_para_edges));
              for (const auto& [p_perp, p_para] : pin_buckets[p]) {
                int32_t b = 0;
                int32_t e = 0;
                nearestTrackAndEdge(p_perp, p_para, b, e);
                if (edge_tr[e].empty()) {
                  edge_tr[e].assign(static_cast<size_t>(n_tr), 0);
                }
                edge_tr[e][b] = 1;
              }
              for (int32_t e = 0; e < n_para_edges; ++e) {
                if (edge_tr[e].empty()) {
                  continue;
                }
                int32_t pin_tr = 0;
                for (uint8_t v : edge_tr[e]) {
                  pin_tr += v;
                }
                applyPinCount(e, pin_tr);
              }
            }
          }
        }
      }

      // Apply global supply scale and optional bottom-layer reserve.
      const double scale = std::clamp(cfg.global_supply_scale, 0.1, 1.0);
      const double extra_res = (a == 0 && cfg.bottom_layer_reserve_ratio > 0.0) ? cfg.bottom_layer_reserve_ratio : 0.0;
      if (scale < 0.999 || extra_res > 0.0) {
        const uint32_t off0 = grid.layer_edge_offset[a];
        const uint32_t off1 = grid.layer_edge_offset[a + 1];
        for (uint32_t idx = off0; idx < off1; ++idx) {
          const int32_t usable = static_cast<int32_t>(grid.raw_supply[idx]) - static_cast<int32_t>(grid.static_blocked[idx]);
          if (usable > kExactEgrTrackUnit) {
            const int32_t target
                = std::max<int32_t>(kExactEgrTrackUnit, static_cast<int32_t>(std::floor(static_cast<double>(usable) * scale * (1.0 - extra_res))));
            const int32_t add_b = usable - target;
            if (add_b > 0) {
              grid.static_blocked[idx] = static_cast<uint16_t>(grid.static_blocked[idx] + add_b);
            }
          }
        }
      }
    }

    for (const auto& c : spec.cells) {
      if (c.blockage_units > 0) {
        applyCellBox({c.xl, c.yl, c.xh, c.yh}, c.blockage_units, +1);
      }
    }

    for (const auto& net : spec.nets) {
      for (const auto& p : net.pins) {
        if (!p.is_macro_pin) {
          continue;
        }
        const int32_t gx = coordToGCell(grid.info.x_edges, p.x_dbu);
        const int32_t gy = coordToGCell(grid.info.y_edges, p.y_dbu);
        const int32_t pin_a = clampInt(static_cast<int32_t>(p.physical_layer) - bot_layer, 0, grid.num_active_layers - 1);
        const int32_t hi_a = std::min(grid.num_active_layers - 1, std::max(1, pin_a + 1));
        for (int32_t a = 0; a <= hi_a; ++a) {
          if (grid.active_horizontal[a]) {
            if (grid.hasEdge(a, gx, gy)) {
              grid.edge_flags[grid.edgeIdx(a, gx, gy)] |= kEdgeMacroPinExempt;
            }
            if (grid.hasEdge(a, gx - 1, gy)) {
              grid.edge_flags[grid.edgeIdx(a, gx - 1, gy)] |= kEdgeMacroPinExempt;
            }
          } else {
            if (grid.hasEdge(a, gx, gy)) {
              grid.edge_flags[grid.edgeIdx(a, gx, gy)] |= kEdgeMacroPinExempt;
            }
            if (grid.hasEdge(a, gx, gy - 1)) {
              grid.edge_flags[grid.edgeIdx(a, gx, gy - 1)] |= kEdgeMacroPinExempt;
            }
          }
        }
      }
    }

    // Build macro-escape lookup tables when hard-macro-blocked edges exist.
    grid.has_hard_macro = false;
    for (uint8_t fl : grid.edge_flags) {
      if ((fl & kEdgeHardMacroBlocked) != 0) {
        grid.has_hard_macro = true;
        break;
      }
    }
    if (grid.has_hard_macro && grid.info.nx > 0 && grid.info.ny > 0 && grid.info.nx <= INT16_MAX && grid.info.ny <= INT16_MAX) {
      const int32_t nx = grid.info.nx;
      const int32_t ny = grid.info.ny;
      const size_t cells_sz = static_cast<size_t>(nx) * static_cast<size_t>(ny);
      auto isDirHard = [&](bool horiz, int32_t x, int32_t y) -> bool {
        const auto& layers = horiz ? grid.active_h_layers : grid.active_v_layers;
        if (layers.empty()) {
          return true;
        }
        bool any_layer = false;
        for (int32_t a : layers) {
          if (!grid.hasEdge(a, x, y)) {
            continue;
          }
          any_layer = true;
          const uint32_t idx = grid.edgeIdx(a, x, y);
          const uint8_t fl = grid.edge_flags[idx];
          const bool exempt = (fl & kEdgeMacroPinExempt) != 0;
          const bool hard = (fl & kEdgeHardMacroBlocked) != 0 && !exempt && grid.usableUnits(idx) == 0;
          if (!hard) {
            return false;
          }
        }
        return any_layer;
      };
      if (ny >= 2) {
        grid.v_open_left.assign(cells_sz, -1);
        grid.v_open_right.assign(cells_sz, -1);
        for (int32_t y = 0; y < ny - 1; ++y) {
          int16_t last = -1;
          for (int32_t x = 0; x < nx; ++x) {
            if (!isDirHard(false, x, y)) {
              last = static_cast<int16_t>(x);
            }
            grid.v_open_left[static_cast<size_t>(y) * nx + x] = last;
          }
          last = -1;
          for (int32_t x = nx - 1; x >= 0; --x) {
            if (!isDirHard(false, x, y)) {
              last = static_cast<int16_t>(x);
            }
            grid.v_open_right[static_cast<size_t>(y) * nx + x] = last;
          }
        }
      }
      if (nx >= 2) {
        grid.h_open_down.assign(cells_sz, -1);
        grid.h_open_up.assign(cells_sz, -1);
        for (int32_t x = 0; x < nx - 1; ++x) {
          int16_t last = -1;
          for (int32_t y = 0; y < ny; ++y) {
            if (!isDirHard(true, x, y)) {
              last = static_cast<int16_t>(y);
            }
            grid.h_open_down[static_cast<size_t>(y) * nx + x] = last;
          }
          last = -1;
          for (int32_t y = ny - 1; y >= 0; --y) {
            if (!isDirHard(true, x, y)) {
              last = static_cast<int16_t>(y);
            }
            grid.h_open_up[static_cast<size_t>(y) * nx + x] = last;
          }
        }
      }
    }

    if (movable_nets != nullptr) {
      pending_nets = std::move(*movable_nets);
    } else {
      pending_nets = spec.nets;
    }
    for (int32_t i = 0; i < static_cast<int32_t>(pending_nets.size()); ++i) {
      if (pending_nets[i].net_id < 0) {
        pending_nets[i].net_id = i;
      }
    }
    init_ms = (omp_get_wtime() - t0) * 1000.0;
  }

  NetRouteInput makeWorkInput(ExactEgrNetSpec&& ns, const std::unordered_set<int32_t>& excl_ids, const std::unordered_set<std::string>& excl_names,
                              const ExactEgrBuildOptions& opts, std::shared_ptr<const PartialPrerouteModel>* out_fixed_model = nullptr) const
  {
    NetRouteInput in;
    in.net_id = ns.net_id;
    in.name = std::move(ns.name);
    in.is_clock = ns.is_clock;
    in.has_fixed_preroute = ns.has_fixed_preroute;
    in.is_complete_preroute = ns.is_complete_preroute;
    const bool exceeds_signal_fanout =
        (!in.is_clock && cfg.max_routable_signal_fanout > 0 && static_cast<int32_t>(ns.pins.size()) > cfg.max_routable_signal_fanout);
    in.is_fanout_excluded = exceeds_signal_fanout;
    in.is_excluded = ns.is_fixed_routed || ns.is_complete_preroute || exceeds_signal_fanout || excl_ids.contains(ns.net_id)
                     || (!in.name.empty() && excl_names.contains(in.name));
    in.is_protected_preroute = ns.is_fixed_routed || ns.is_complete_preroute || (ns.is_clock && ns.has_fixed_preroute);
    in.track_demand_units = ns.track_demand_units > 0 ? ns.track_demand_units : static_cast<uint8_t>(kExactEgrTrackUnit);
    if (auto it = opts.net_track_demand_units.find(ns.net_id); it != opts.net_track_demand_units.end() && it->second > 0) {
      in.track_demand_units = it->second;
    }
    const int32_t bot_full = grid.info.bottom_active_layer;
    const int32_t max_a = grid.num_active_layers - 1;
    int32_t min_l = (ns.min_layer >= 0) ? (ns.min_layer - bot_full) : 0;
    int32_t max_l = (ns.max_layer >= 0) ? (ns.max_layer - bot_full) : max_a;
    if (auto it = opts.net_min_layer.find(ns.net_id); it != opts.net_min_layer.end() && it->second >= 0) {
      min_l = it->second - bot_full;
    }
    if (auto it = opts.net_max_layer.find(ns.net_id); it != opts.net_max_layer.end() && it->second >= 0) {
      max_l = it->second - bot_full;
    }
    min_l = clampInt(min_l, 0, max_a);
    max_l = clampInt(max_l, min_l, max_a);
    in.min_active_layer = static_cast<int8_t>(min_l);
    in.max_active_layer = static_cast<int8_t>(max_l);
    in.criticality = ns.criticality;
    if (auto it = opts.net_criticality.find(ns.net_id); it != opts.net_criticality.end()) {
      in.criticality = it->second;
    }
    if (!in.is_excluded && !in.is_clock && ns.pins.size() >= 2
        && (!ns.fixed_metal_rects.empty() || !ns.fixed_vias.empty() || ns.has_unsupported_fixed_geometry)) {
      std::shared_ptr<const PartialPrerouteModel> model;
      bool approx = false;
      const PrerouteAnalysisOutcome outcome = analyzePartialPreroute(grid, ns, in.min_active_layer, in.max_active_layer, model, approx);
      if (outcome == PrerouteAnalysisOutcome::kComplete) {
        in.is_excluded = true;
        in.is_complete_preroute = true;
        in.is_protected_preroute = true;
      } else if (outcome == PrerouteAnalysisOutcome::kPartial && model != nullptr) {
        in.is_partial_preroute = true;
        in.is_protected_preroute = true;
        in.has_approximate_fixed_geometry = approx;
        if (out_fixed_model != nullptr) {
          *out_fixed_model = std::move(model);
        }
      } else if (outcome == PrerouteAnalysisOutcome::kUnsupported) {
        in.has_unsupported_fixed_geometry = true;
        in.is_protected_preroute = true;
      }
    }
    if (!exceeds_signal_fanout) {
      in.pins = std::move(ns.pins);
      prepareAccessBoxes(in.pins, grid.info);
    }
    return in;
  }

  NetRouteInput makeWorkInputFromUpdate(const ExactEgrNetUpdate& upd) const
  {
    NetRouteInput in;
    in.net_id = upd.net_id;
    in.name = upd.name;
    in.is_clock = upd.is_clock;
    const bool exceeds_signal_fanout =
        (!in.is_clock && cfg.max_routable_signal_fanout > 0 && static_cast<int32_t>(upd.pins.size()) > cfg.max_routable_signal_fanout);
    in.is_fanout_excluded = exceeds_signal_fanout;
    in.is_excluded = upd.is_excluded || exceeds_signal_fanout;
    in.track_demand_units = upd.track_demand_units > 0 ? upd.track_demand_units : static_cast<uint8_t>(kExactEgrTrackUnit);
    const int32_t bot_full = grid.info.bottom_active_layer;
    const int32_t max_a = grid.num_active_layers - 1;
    int32_t min_l = (upd.min_layer >= 0) ? (upd.min_layer - bot_full) : 0;
    int32_t max_l = (upd.max_layer >= 0) ? (upd.max_layer - bot_full) : max_a;
    min_l = clampInt(min_l, 0, max_a);
    max_l = clampInt(max_l, min_l, max_a);
    in.min_active_layer = static_cast<int8_t>(min_l);
    in.max_active_layer = static_cast<int8_t>(max_l);
    in.criticality = upd.criticality;
    if (!in.is_excluded) {
      in.pins = upd.pins;
      prepareAccessBoxes(in.pins, grid.info);
    }
    return in;
  }

  int64_t routeOverflowUnits(const ExactEgrNetRoute& r) const
  {
    if (r.status != ExactEgrNetStatus::kRouted || r.grid_segs.empty()) {
      return 0;
    }
    int64_t ovfl = 0;
    for (const auto& s : r.grid_segs) {
      if (s.active_layer < 0 || s.active_layer >= grid.num_active_layers) {
        continue;
      }
      if (s.is_horizontal) {
        const int32_t x_lo = std::min<int32_t>(s.gx1, s.gx2);
        const int32_t x_hi = std::max<int32_t>(s.gx1, s.gx2);
        for (int32_t x = x_lo; x < x_hi; ++x) {
          if (grid.hasEdge(s.active_layer, x, s.gy1)) {
            const uint32_t idx = grid.edgeIdx(s.active_layer, x, s.gy1);
            const int32_t diff = static_cast<int32_t>(grid.usage[idx]) - grid.usableUnits(idx);
            if (diff > 0) {
              ovfl += diff;
            }
          }
        }
      } else {
        const int32_t y_lo = std::min<int32_t>(s.gy1, s.gy2);
        const int32_t y_hi = std::max<int32_t>(s.gy1, s.gy2);
        for (int32_t y = y_lo; y < y_hi; ++y) {
          if (grid.hasEdge(s.active_layer, s.gx1, y)) {
            const uint32_t idx = grid.edgeIdx(s.active_layer, s.gx1, y);
            const int32_t diff = static_cast<int32_t>(grid.usage[idx]) - grid.usableUnits(idx);
            if (diff > 0) {
              ovfl += diff;
            }
          }
        }
      }
    }
    return ovfl;
  }

  // Fast path when updated pins remain in identical GCells and layers with unchanged net attributes.
  bool trySameGCellFastPath(int32_t net_id, const NetRouteInput& in, uint64_t new_epoch)
  {
    if (net_id < 0 || net_id >= static_cast<int32_t>(metas.size())) {
      return false;
    }
    auto& meta = metas[net_id];
    if (meta.isDeleted() || meta.isProtectedPreroute() || meta.status != ExactEgrNetStatus::kRouted || meta.isClock() != in.is_clock
        || meta.isExcluded() != in.is_excluded || meta.track_demand_units != in.track_demand_units || meta.min_active_layer != in.min_active_layer
        || meta.max_active_layer != in.max_active_layer) {
      return false;
    }
    const int32_t old_p_cnt = meta.inDynamic() ? static_cast<int32_t>(dynamic_routes[net_id].pins.size()) : static_cast<int32_t>(meta.p_cnt);
    if (old_p_cnt != static_cast<int32_t>(in.pins.size()) || old_p_cnt == 0) {
      return false;
    }

    const int32_t max_full_layer = static_cast<int32_t>(grid.info.all_layer_names.size()) - 1;
    const auto* dyn_pins = meta.inDynamic() ? &dynamic_routes[net_id].pins : nullptr;
    for (int32_t i = 0; i < old_p_cnt; ++i) {
      const int16_t gx = static_cast<int16_t>(coordToGCell(grid.info.x_edges, in.pins[i].x_dbu));
      const int16_t gy = static_cast<int16_t>(coordToGCell(grid.info.y_edges, in.pins[i].y_dbu));
      const int8_t pl = static_cast<int8_t>(clampInt(in.pins[i].physical_layer, 0, max_full_layer));
      if (dyn_pins != nullptr) {
        const auto& op = (*dyn_pins)[i];
        if (op.gx != gx || op.gy != gy || op.physical_layer != pl || op.is_driver != in.pins[i].is_driver || op.name != in.pins[i].name) {
          return false;
        }
      } else {
        const auto& op = arena_pins[meta.p_off + static_cast<uint32_t>(i)];
        if (op.gx != gx || op.gy != gy || op.physical_layer != pl || (op.is_driver != 0) != in.pins[i].is_driver
            || readString(op.name_off, op.name_len) != in.pins[i].name) {
          return false;
        }
      }
    }

    // Materialize Arena route into dynamic_routes before updating pin coordinates in place.
    ExactEgrNetRoute& route = [&]() -> ExactEgrNetRoute& {
      if (!meta.inDynamic()) {
        ExactEgrNetRoute r;
        r.net_id = net_id;
        r.name = readString(meta.name_off, meta.name_len);
        r.status = meta.status;
        r.is_clock = meta.isClock();
        r.is_giant = meta.isGiant();
        r.track_demand_units = meta.track_demand_units;
        r.vertices.assign(arena_vertices.begin() + meta.v_off, arena_vertices.begin() + meta.v_off + meta.v_cnt);
        r.edges.assign(arena_edges.begin() + meta.e_off, arena_edges.begin() + meta.e_off + meta.e_cnt);
        r.grid_segs.assign(arena_segs.begin() + meta.s_off, arena_segs.begin() + meta.s_off + meta.s_cnt);
        r.grid_vias.assign(arena_vias.begin() + meta.via_off, arena_vias.begin() + meta.via_off + meta.via_cnt);
        r.pins.reserve(meta.p_cnt);
        for (uint32_t i = 0; i < meta.p_cnt; ++i) {
          const auto& ap = arena_pins[meta.p_off + i];
          r.pins.push_back(
              {readString(ap.name_off, ap.name_len), ap.x_dbu, ap.y_dbu, ap.gx, ap.gy, ap.physical_layer, ap.access_layer, ap.vertex_idx, ap.is_driver != 0});
        }
        auto [it, _] = dynamic_routes.emplace(net_id, std::move(r));
        meta.setBit(1u << 4, true);
        return it->second;
      }
      return dynamic_routes[net_id];
    }();

    if (route.grid_segs.empty()) {
      // Single-GCell net: rebuild intra-GCell tree with updated coordinates.
      emitSingleGCellRoute(grid, in, route);
    } else {
      // Cross-GCell net: refit trunk/leaf vertices and local projections from the invariant
      // GCell topology (zero grid usage change, exact 3D geometry parity with fresh routing).
      bool any_coord_changed = false;
      for (int32_t i = 0; i < old_p_cnt; ++i) {
        if (route.pins[i].x_dbu != in.pins[i].x_dbu || route.pins[i].y_dbu != in.pins[i].y_dbu || in.pins[i].has_access_box) {
          any_coord_changed = true;
          break;
        }
      }
      if (any_coord_changed) {
        CleanTree2D tree;
        std::unordered_map<uint64_t, int32_t> node_map;
        node_map.reserve(route.grid_segs.size() * 2 + 8);
        auto getNode = [&](int32_t gx, int32_t gy) -> int32_t {
          const uint64_t key = (static_cast<uint64_t>(static_cast<uint32_t>(gx)) << 32) | static_cast<uint32_t>(gy);
          auto [it, inserted] = node_map.emplace(key, static_cast<int32_t>(tree.nodes.size()));
          if (inserted) {
            tree.nodes.emplace_back(gx, gy);
          }
          return it->second;
        };
        std::vector<int32_t> edge_layers;
        edge_layers.reserve(route.grid_segs.size());
        tree.edges.reserve(route.grid_segs.size());
        for (const auto& s : route.grid_segs) {
          const int32_t u = getNode(static_cast<int32_t>(s.gx1), static_cast<int32_t>(s.gy1));
          const int32_t v = getNode(static_cast<int32_t>(s.gx2), static_cast<int32_t>(s.gy2));
          tree.edges.push_back({u, v, s.is_horizontal != 0});
          edge_layers.push_back(static_cast<int32_t>(s.active_layer));
        }
        tree.pin_to_node.assign(static_cast<size_t>(old_p_cnt), -1);
        bool all_pins_mapped = true;
        for (int32_t i = 0; i < old_p_cnt; ++i) {
          const int32_t gx = coordToGCell(grid.info.x_edges, in.pins[i].x_dbu);
          const int32_t gy = coordToGCell(grid.info.y_edges, in.pins[i].y_dbu);
          const uint64_t key = (static_cast<uint64_t>(static_cast<uint32_t>(gx)) << 32) | static_cast<uint32_t>(gy);
          auto it = node_map.find(key);
          if (it == node_map.end()) {
            all_pins_mapped = false;
            break;
          }
          tree.pin_to_node[static_cast<size_t>(i)] = it->second;
        }
        if (!all_pins_mapped) {
          return false;
        }
        ExactEgrNetRoute refitted;
        refitted.net_id = route.net_id;
        refitted.name = route.name;
        refitted.is_clock = route.is_clock;
        refitted.is_giant = route.is_giant;
        refitted.track_demand_units = route.track_demand_units;
        RoutingScratch scratch;
        emitFitted3DRoute(grid, tree, edge_layers, in, scratch, refitted);
        // Guardrail: only accept fast-path refit if emitted GCell segments & pass-through vias
        // match the existing usage footprint exactly (zero usage drift).
        auto sameGridSegs = [](const std::vector<ExactEgrGridSeg>& a, const std::vector<ExactEgrGridSeg>& b) {
          if (a.size() != b.size()) return false;
          for (size_t k = 0; k < a.size(); ++k) {
            if (a[k].gx1 != b[k].gx1 || a[k].gy1 != b[k].gy1 || a[k].gx2 != b[k].gx2 || a[k].gy2 != b[k].gy2 || a[k].active_layer != b[k].active_layer
                || a[k].is_horizontal != b[k].is_horizontal) {
              return false;
            }
          }
          return true;
        };
        auto sameGridVias = [](std::vector<ExactEgrGridVia> a, std::vector<ExactEgrGridVia> b) {
          if (a.size() != b.size())
            return false;
          auto cmp
              = [](const ExactEgrGridVia& x, const ExactEgrGridVia& y) { return std::tie(x.gx, x.gy, x.active_layer) < std::tie(y.gx, y.gy, y.active_layer); };
          std::sort(a.begin(), a.end(), cmp);
          std::sort(b.begin(), b.end(), cmp);
          for (size_t k = 0; k < a.size(); ++k) {
            if (a[k].gx != b[k].gx || a[k].gy != b[k].gy || a[k].active_layer != b[k].active_layer) {
              return false;
            }
          }
          return true;
        };
        if (!sameGridSegs(route.grid_segs, refitted.grid_segs) || !sameGridVias(route.grid_vias, refitted.grid_vias)) {
          return false;
        }
        refitted.grid_vias = std::move(route.grid_vias);
        route = std::move(refitted);
      }
    }
    route.dirty_epoch = new_epoch;
    recordDirtyNet(net_id, new_epoch);
    meta.criticality = in.criticality;
    return true;
  }

  ExactEgrSummary buildInitialImpl(const ExactEgrBuildOptions& opts)
  {
    ++grid_generation;
    const double t_build0 = omp_get_wtime();
    std::fill(grid.usage.begin(), grid.usage.end(), 0);
    usage_hash = 0;
    total_overflow_units = 0;
    epoch_dirty_log.clear();
    epoch_dirty_log_base_epoch = 1;
    arena_vertices.clear();
    arena_edges.clear();
    arena_pins.clear();
    arena_segs.clear();
    arena_vias.clear();
    string_pool.clear();
    dynamic_routes.clear();
    sparse_fixed_models.clear();
    has_protected_preroute_nets = false;
    std::unordered_map<std::string, int32_t>().swap(name_to_net_id);
    name_index_built = false;
    epoch = 1;

    std::unordered_set<int32_t> excl_ids(opts.excluded_net_ids.begin(), opts.excluded_net_ids.end());
    std::unordered_set<std::string> excl_names(opts.excluded_net_names.begin(), opts.excluded_net_names.end());

    int32_t max_id = -1;
    bool dense_identity = true;
    const int32_t n_pending = static_cast<int32_t>(pending_nets.size());
    for (int32_t i = 0; i < n_pending; ++i) {
      const int32_t nid = pending_nets[i].net_id;
      max_id = std::max(max_id, nid);
      if (nid != i) {
        dense_identity = false;
      }
    }
    const int32_t num_slots = std::max<int32_t>(n_pending, max_id + 1);
    std::vector<NetRouteInput> work(static_cast<size_t>(num_slots));
    std::vector<std::shared_ptr<const PartialPrerouteModel>> analyzed_models(static_cast<size_t>(num_slots));
    std::vector<uint8_t> present(static_cast<size_t>(num_slots), 0);
    if (dense_identity && n_pending > 4096 && num_threads > 1) {
#pragma omp parallel for num_threads(num_threads) schedule(static)
      for (int32_t i = 0; i < n_pending; ++i) {
        work[i] = makeWorkInput(std::move(pending_nets[i]), excl_ids, excl_names, opts, &analyzed_models[i]);
        work[i].skip_pin_names = true;
        present[i] = 1;
      }
    } else {
      for (auto& ns : pending_nets) {
        const int32_t nid = ns.net_id;
        work[nid] = makeWorkInput(std::move(ns), excl_ids, excl_names, opts, &analyzed_models[nid]);
        work[nid].skip_pin_names = true;
        present[nid] = 1;
      }
    }
    for (int32_t id = 0; id < num_slots; ++id) {
      if (analyzed_models[id] != nullptr) {
        sparse_fixed_models.emplace(id, std::move(analyzed_models[id]));
      }
    }
    analyzed_models.clear();
    std::vector<ExactEgrNetSpec>().swap(pending_nets);

    int32_t high_fanout_warn_cnt = 0;
    int32_t fanout_excluded_cnt = 0;
    int32_t max_signal_fanout = 0;
    std::vector<int32_t> clock_order;
    std::vector<int32_t> normal_order;
    std::vector<int32_t> giant_order;
    normal_order.reserve(static_cast<size_t>(num_slots));
    for (int32_t id = 0; id < num_slots; ++id) {
      if (!present[id]) {
        continue;
      }
      const auto& in = work[id];
      if (in.is_fanout_excluded) {
        ++fanout_excluded_cnt;
      }
      if (in.is_excluded || in.pins.empty()) {
        continue;
      }
      if (in.is_clock) {
        if (cfg.route_clock_nets && !in.has_fixed_preroute) {
          clock_order.push_back(id);
        }
        continue;
      }
      const int32_t deg = static_cast<int32_t>(in.pins.size());
      max_signal_fanout = std::max(max_signal_fanout, deg);
      if (deg > cfg.giant_net_threshold) {
        ++high_fanout_warn_cnt;
        giant_order.push_back(id);
      } else {
        normal_order.push_back(id);
      }
    }
    if (fanout_excluded_cnt > 0) {
      std::fprintf(stderr,
                   "[ExactEgr] Excluded %d non-clock signal net(s) with fanout > %d from 3D routing "
                   "(deferred until high-fanout synthesis).\n",
                   fanout_excluded_cnt, cfg.max_routable_signal_fanout);
    }
    if (high_fanout_warn_cnt > 0) {
      std::fprintf(stderr,
                   "[ExactEgr WARNING] Detected %d non-clock signal net(s) with fanout > %d (max_fanout=%d); routing via O(K log K) L1 MST "
                   "(use excluded_net_ids/names to explicitly exclude non-routable broadcast nets).\n",
                   high_fanout_warn_cnt, cfg.giant_net_threshold, max_signal_fanout);
    }

    std::vector<ExactEgrNetRoute> routes(static_cast<size_t>(num_slots));
    std::vector<PartialPrerouteModel::Breakdown> partial_breakdowns(sparse_fixed_models.empty() ? 0 : static_cast<size_t>(num_slots));
    for (int32_t id = 0; id < num_slots; ++id) {
      routes[id].net_id = id;
      routes[id].is_clock = work[id].is_clock;
      routes[id].status = ExactEgrNetStatus::kExcluded;
    }

    // Incremental 2D edge-cost cache and optional FLUTE topology cache.
    Grid2DCostCache cost_cache;
    cost_cache.init(grid, cfg, num_threads);
    FluteTopoCache topo_cache;
    const bool use_topo_cache = (cfg.reroute_rounds > 0 && grid.info.nx <= 65535 && grid.info.ny <= 65535);
    if (use_topo_cache) {
      topo_cache.init(num_slots, num_threads, grid.info.nx, grid.info.ny);
    }

    // Deterministic wave-parallel routing: wave boundaries depend only on net count.
    auto runWaveBatch = [&](const std::vector<int32_t>& ids, int32_t wave_sz, bool allow_outbox, bool allow_macro_astar, bool ripup_existing, bool store_topo) {
      const int32_t total = static_cast<int32_t>(ids.size());
      if (total <= 0) {
        return;
      }
      wave_sz = std::max(1, wave_sz);
      FluteTopoCache* tc_ptr = use_topo_cache ? &topo_cache : nullptr;
      if (total <= cfg.parallel_min_nets || num_threads <= 1) {
        RoutingScratch scratch;
        std::vector<uint32_t> tls_hb2;
        std::vector<uint32_t> tls_vb2;
        for (int32_t beg = 0; beg < total; beg += wave_sz) {
          const int32_t end = std::min(total, beg + wave_sz);
          const int32_t cnt = end - beg;
          if (ripup_existing) {
            for (int32_t k = beg; k < end; ++k) {
              auto& old_r = routes[ids[k]];
              if (old_r.status == ExactEgrNetStatus::kRouted) {
                applyUsageDeltaAtomic(old_r.grid_segs.data(), static_cast<int32_t>(old_r.grid_segs.size()), old_r.grid_vias.data(),
                                      static_cast<int32_t>(old_r.grid_vias.size()), static_cast<int16_t>(old_r.track_demand_units), -1, cost_cache, tls_hb2,
                                      tls_vb2);
              }
              old_r = ExactEgrNetRoute{};
            }
          }
          if (!tls_hb2.empty() || !tls_vb2.empty()) {
            cost_cache.flushThreadDirty(grid, cfg, tls_hb2, tls_vb2);
          }
          for (int32_t i = 0; i < cnt; ++i) {
            const int32_t nid = ids[beg + i];
            PartialPrerouteModel::Breakdown* bd = partial_breakdowns.empty() ? nullptr : &partial_breakdowns[nid];
            routes[nid] = routeNetWithFixedModel(grid, cfg, work[nid], getFixedModel(nid), nullptr, allow_outbox, allow_macro_astar, scratch, &cost_cache,
                                                 tc_ptr, 0, store_topo, bd);
          }
          for (int32_t i = 0; i < cnt; ++i) {
            const int32_t nid = ids[beg + i];
            if (routes[nid].status == ExactEgrNetStatus::kRouted) {
              applyUsageDeltaAtomic(routes[nid].grid_segs.data(), static_cast<int32_t>(routes[nid].grid_segs.size()), routes[nid].grid_vias.data(),
                                    static_cast<int32_t>(routes[nid].grid_vias.size()), static_cast<int16_t>(routes[nid].track_demand_units), +1, cost_cache,
                                    tls_hb2, tls_vb2);
            }
          }
        }
        if (!tls_hb2.empty() || !tls_vb2.empty()) {
          cost_cache.flushThreadDirty(grid, cfg, tls_hb2, tls_vb2);
        }
        return;
      }

#pragma omp parallel num_threads(num_threads)
      {
        const int32_t tid = omp_get_thread_num();
        RoutingScratch scratch;
        std::vector<uint32_t> tls_hb2;
        std::vector<uint32_t> tls_vb2;
        for (int32_t beg = 0; beg < total; beg += wave_sz) {
          const int32_t end = std::min(total, beg + wave_sz);
          const int32_t cnt = end - beg;
          if (ripup_existing) {
#pragma omp for schedule(static)
            for (int32_t i = 0; i < cnt; ++i) {
              auto& old_r = routes[ids[beg + i]];
              if (old_r.status == ExactEgrNetStatus::kRouted) {
                applyUsageDeltaAtomic(old_r.grid_segs.data(), static_cast<int32_t>(old_r.grid_segs.size()), old_r.grid_vias.data(),
                                      static_cast<int32_t>(old_r.grid_vias.size()), static_cast<int16_t>(old_r.track_demand_units), -1, cost_cache, tls_hb2,
                                      tls_vb2);
              }
              old_r = ExactEgrNetRoute{};
            }
            // Flush pending cache updates before routing the current wave.
            cost_cache.flushThreadDirty(grid, cfg, tls_hb2, tls_vb2);
#pragma omp barrier
          }
          if (allow_outbox) {
#pragma omp for schedule(dynamic, 4)
            for (int32_t i = 0; i < cnt; ++i) {
              const int32_t nid = ids[beg + i];
              PartialPrerouteModel::Breakdown* bd = partial_breakdowns.empty() ? nullptr : &partial_breakdowns[nid];
              routes[nid] = routeNetWithFixedModel(grid, cfg, work[nid], getFixedModel(nid), nullptr, true, allow_macro_astar, scratch, &cost_cache, tc_ptr,
                                                   tid, store_topo, bd);
            }
          } else {
#pragma omp for schedule(dynamic, 16)
            for (int32_t i = 0; i < cnt; ++i) {
              const int32_t nid = ids[beg + i];
              PartialPrerouteModel::Breakdown* bd = partial_breakdowns.empty() ? nullptr : &partial_breakdowns[nid];
              routes[nid] = routeNetWithFixedModel(grid, cfg, work[nid], getFixedModel(nid), nullptr, false, allow_macro_astar, scratch, &cost_cache, tc_ptr,
                                                   tid, store_topo, bd);
            }
          }
#pragma omp for schedule(static)
          for (int32_t i = 0; i < cnt; ++i) {
            const int32_t nid = ids[beg + i];
            if (routes[nid].status == ExactEgrNetStatus::kRouted) {
              applyUsageDeltaAtomic(routes[nid].grid_segs.data(), static_cast<int32_t>(routes[nid].grid_segs.size()), routes[nid].grid_vias.data(),
                                    static_cast<int32_t>(routes[nid].grid_vias.size()), static_cast<int16_t>(routes[nid].track_demand_units), +1, cost_cache,
                                    tls_hb2, tls_vb2);
            }
          }
          if (!ripup_existing) {
            cost_cache.flushThreadDirty(grid, cfg, tls_hb2, tls_vb2);
#pragma omp barrier
          }
        }
        if (ripup_existing) {
          cost_cache.flushThreadDirty(grid, cfg, tls_hb2, tls_vb2);
#pragma omp barrier
        }
      }
    };

    const double t_stage_a = omp_get_wtime();
    // Route unrouted clock nets first.
    if (!clock_order.empty()) {
      const int32_t cw = clampInt(static_cast<int32_t>(clock_order.size()) / 8, 64, std::max(64, cfg.wave_batch_size));
      runWaveBatch(clock_order, cw, /*allow_outbox=*/false, /*allow_macro_astar=*/true, /*ripup_existing=*/false, /*store_topo=*/true);
    }
    // Route normal signal nets in canonical net_id order.
    {
      const int32_t nw = clampInt(static_cast<int32_t>(normal_order.size()) / 16, 256, std::max(256, cfg.wave_batch_size));
      runWaveBatch(normal_order, nw, /*allow_outbox=*/false, /*allow_macro_astar=*/true, /*ripup_existing=*/false, /*store_topo=*/true);
    }
    // Route high-fanout signal nets separately.
    if (!giant_order.empty()) {
      runWaveBatch(giant_order, 16, /*allow_outbox=*/false, /*allow_macro_astar=*/true, /*ripup_existing=*/false, /*store_topo=*/false);
    }
    const double t_stage_b = omp_get_wtime();

    // Bounded rip-up and reroute on overflowing clock and normal nets.
    const std::vector<int32_t>* rrr_lists[2] = {&clock_order, &normal_order};
    for (int32_t r = 0; r < cfg.reroute_rounds; ++r) {
      std::vector<std::pair<int64_t, int32_t>> ovfl_nets;
      const size_t total_scan = clock_order.size() + normal_order.size();
      if (total_scan > 4096 && num_threads > 1) {
        std::vector<std::vector<std::pair<int64_t, int32_t>>> tls_ov(static_cast<size_t>(num_threads));
#pragma omp parallel num_threads(num_threads)
        {
          auto& loc = tls_ov[static_cast<size_t>(omp_get_thread_num())];
          for (const auto* list : rrr_lists) {
            const int32_t n = static_cast<int32_t>(list->size());
#pragma omp for schedule(static)
            for (int32_t i = 0; i < n; ++i) {
              const int32_t nid = (*list)[i];
              const int64_t ov = routeOverflowUnits(routes[nid]);
              if (ov > 0) {
                loc.emplace_back(ov, nid);
              }
            }
          }
        }
        size_t tot_ov = 0;
        for (const auto& loc : tls_ov) {
          tot_ov += loc.size();
        }
        ovfl_nets.reserve(tot_ov);
        for (const auto& loc : tls_ov) {
          ovfl_nets.insert(ovfl_nets.end(), loc.begin(), loc.end());
        }
      } else {
        for (const auto* list : rrr_lists) {
          for (int32_t nid : *list) {
            const int64_t ov = routeOverflowUnits(routes[nid]);
            if (ov > 0) {
              ovfl_nets.emplace_back(ov, nid);
            }
          }
        }
      }
      if (ovfl_nets.empty()) {
        break;
      }
      std::sort(ovfl_nets.begin(), ovfl_nets.end(), [&](const auto& a, const auto& b) {
        if (a.first != b.first) {
          return a.first > b.first;
        }
        if (work[a.second].is_clock != work[b.second].is_clock) {
          return work[a.second].is_clock > work[b.second].is_clock;
        }
        if (work[a.second].criticality != work[b.second].criticality) {
          return work[a.second].criticality > work[b.second].criticality;
        }
        return a.second < b.second;
      });
      const int32_t total = static_cast<int32_t>(ovfl_nets.size());
      const int32_t rrr_wave = clampInt(total / 12, 128, 1024);
      const int32_t num_waves = (total + rrr_wave - 1) / rrr_wave;
      // Interleave overflowing nets round-robin across waves to avoid hotspot oscillation.
      std::vector<int32_t> reroute_ids;
      reroute_ids.reserve(static_cast<size_t>(total));
      for (int32_t w = 0; w < num_waves; ++w) {
        for (int32_t idx = w; idx < total; idx += num_waves) {
          reroute_ids.push_back(ovfl_nets[idx].second);
        }
      }
      runWaveBatch(reroute_ids, rrr_wave, /*allow_outbox=*/true, /*allow_macro_astar=*/true, /*ripup_existing=*/true, /*store_topo=*/false);
    }
    cost_cache = Grid2DCostCache{};
    topo_cache = FluteTopoCache{};
    const double t_pack0 = omp_get_wtime();

    // Pack routed nets into the compact Arena using deterministic chunk prefix sums.
    metas.assign(static_cast<size_t>(num_slots), NetMeta{});
    const int32_t n_chunks = (num_slots > 4096 && num_threads > 1) ? std::min(num_threads, num_slots) : 1;
    std::vector<int32_t> chunk_beg(static_cast<size_t>(n_chunks) + 1, 0);
    for (int32_t c = 0; c <= n_chunks; ++c) {
      chunk_beg[c] = static_cast<int32_t>((static_cast<int64_t>(num_slots) * c) / n_chunks);
    }

    struct ChunkOffsets
    {
      size_t v = 0;
      size_t e = 0;
      size_t p = 0;
      size_t s = 0;
      size_t via = 0;
      size_t str = 0;
    };
    std::vector<ChunkOffsets> chunk_cnt(static_cast<size_t>(n_chunks));
#pragma omp parallel for num_threads(n_chunks) schedule(static) if (n_chunks > 1)
    for (int32_t c = 0; c < n_chunks; ++c) {
      ChunkOffsets cnt;
      for (int32_t id = chunk_beg[c]; id < chunk_beg[c + 1]; ++id) {
        if (!present[id]) {
          continue;
        }
        const auto& r = routes[id];
        const auto& in = work[id];
        cnt.v += r.vertices.size();
        cnt.e += r.edges.size();
        cnt.p += r.pins.size();
        cnt.s += r.grid_segs.size();
        cnt.via += r.grid_vias.size();
        cnt.str += std::min<size_t>(in.name.size(), UINT16_MAX);
        for (size_t pi = 0; pi < r.pins.size(); ++pi) {
          const std::string& pname = (pi < in.pins.size()) ? in.pins[pi].name : r.pins[pi].name;
          cnt.str += std::min<size_t>(pname.size(), UINT16_MAX);
        }
      }
      chunk_cnt[c] = cnt;
    }

    std::vector<ChunkOffsets> chunk_base(static_cast<size_t>(n_chunks) + 1);
    for (int32_t c = 0; c < n_chunks; ++c) {
      chunk_base[c + 1].v = chunk_base[c].v + chunk_cnt[c].v;
      chunk_base[c + 1].e = chunk_base[c].e + chunk_cnt[c].e;
      chunk_base[c + 1].p = chunk_base[c].p + chunk_cnt[c].p;
      chunk_base[c + 1].s = chunk_base[c].s + chunk_cnt[c].s;
      chunk_base[c + 1].via = chunk_base[c].via + chunk_cnt[c].via;
      chunk_base[c + 1].str = chunk_base[c].str + chunk_cnt[c].str;
    }
    const ChunkOffsets& tot = chunk_base[n_chunks];
    arena_vertices.resize(tot.v);
    arena_edges.resize(tot.e);
    arena_pins.resize(tot.p);
    arena_segs.resize(tot.s);
    arena_vias.resize(tot.via);
    string_pool.resize(tot.str);

    ExactEgrSummary summary;
    summary.nx = grid.info.nx;
    summary.ny = grid.info.ny;
    summary.num_all_layers = static_cast<int32_t>(grid.info.all_layer_names.size());
    summary.num_active_layers = grid.num_active_layers;
    summary.bottom_active_layer = grid.info.bottom_active_layer;
    summary.top_active_layer = grid.info.top_active_layer;
    summary.high_fanout_warning_nets = high_fanout_warn_cnt;
    summary.max_signal_fanout = max_signal_fanout;
    summary.layer_wirelength_um.assign(static_cast<size_t>(summary.num_all_layers), 0.0);
    summary.cut_via_counts.assign(static_cast<size_t>(std::max(0, summary.num_all_layers - 1)), 0);
    summary.access_cut_via_counts.assign(static_cast<size_t>(std::max(0, summary.num_all_layers - 1)), 0);
    const double inv_dbu = 1.0 / static_cast<double>(grid.info.micron_dbu);

    struct LocalSummary
    {
      int32_t total_nets = 0;
      int32_t excluded_nets = 0;
      int32_t clock_nets_prerouted = 0;
      int32_t routed_nets = 0;
      int32_t single_gcell_nets = 0;
      int32_t clock_nets_routed = 0;
      int32_t giant_signal_nets = 0;
      int32_t overflow_nets = 0;
      int64_t total_vias = 0;
      int64_t pin_access_vias = 0;
      int64_t total_wl_dbu = 0;
      int32_t complete_preroute_nets = 0;
      int32_t partial_preroute_nets = 0;
      int64_t partial_fixed_wl_dbu = 0;
      int64_t partial_gap_wl_dbu = 0;
      int64_t partial_fixed_vias = 0;
      int64_t partial_gap_vias = 0;
      int32_t approx_fixed_geom_nets = 0;
      int32_t unsupported_fixed_geom_nets = 0;
      bool any_protected_preroute = false;
      std::vector<int64_t> layer_wl_dbu;
      std::vector<int64_t> cut_vias;
      std::vector<int64_t> acc_cut_vias;
    };
    std::vector<LocalSummary> local_sums(static_cast<size_t>(n_chunks));
    const int32_t num_all_layers = summary.num_all_layers;
    const int32_t num_cuts = std::max(0, num_all_layers - 1);

#pragma omp parallel for num_threads(n_chunks) schedule(static) if (n_chunks > 1)
    for (int32_t c = 0; c < n_chunks; ++c) {
      auto& ls = local_sums[c];
      ls.layer_wl_dbu.assign(static_cast<size_t>(num_all_layers), 0);
      ls.cut_vias.assign(static_cast<size_t>(num_cuts), 0);
      ls.acc_cut_vias.assign(static_cast<size_t>(num_cuts), 0);

      size_t cur_v = chunk_base[c].v;
      size_t cur_e = chunk_base[c].e;
      size_t cur_p = chunk_base[c].p;
      size_t cur_s = chunk_base[c].s;
      size_t cur_via = chunk_base[c].via;
      size_t cur_str = chunk_base[c].str;
      char* str_dst = string_pool.data();
      std::vector<uint32_t> seen_acc_mask;

      auto writeStr = [&](const std::string& s, uint16_t& out_len) -> uint32_t {
        const uint32_t off = static_cast<uint32_t>(cur_str);
        const size_t clamped = std::min<size_t>(s.size(), UINT16_MAX);
        if (clamped > 0) {
          std::memcpy(str_dst + cur_str, s.data(), clamped);
          cur_str += clamped;
        }
        out_len = static_cast<uint16_t>(clamped);
        return off;
      };

      for (int32_t id = chunk_beg[c]; id < chunk_beg[c + 1]; ++id) {
        auto& meta = metas[id];
        meta.net_id = id;
        if (!present[id]) {
          meta.setBit(1u << 5, true);
          meta.status = ExactEgrNetStatus::kExcluded;
          continue;
        }
        ++ls.total_nets;
        auto& in = work[id];
        auto& r = routes[id];
        meta.name_off = writeStr(in.name, meta.name_len);
        meta.status = r.status;
        meta.setBit(1u << 0, in.is_clock);
        meta.setBit(1u << 1, in.is_excluded);
        meta.setBit(1u << 2, r.is_giant);
        meta.setBit(1u << 3, in.has_fixed_preroute);
        meta.setBit(1u << 6, in.is_partial_preroute);
        meta.setBit(1u << 7, in.is_protected_preroute);
        if (in.is_protected_preroute) {
          ls.any_protected_preroute = true;
        }
        meta.track_demand_units = in.track_demand_units;
        meta.min_active_layer = in.min_active_layer;
        meta.max_active_layer = in.max_active_layer;
        meta.criticality = in.criticality;
        meta.dirty_epoch = epoch;

        meta.v_off = static_cast<uint32_t>(cur_v);
        meta.v_cnt = static_cast<uint32_t>(r.vertices.size());
        if (meta.v_cnt > 0) {
          std::memcpy(arena_vertices.data() + cur_v, r.vertices.data(), meta.v_cnt * sizeof(ExactEgrRouteVertex));
          cur_v += meta.v_cnt;
        }

        meta.e_off = static_cast<uint32_t>(cur_e);
        meta.e_cnt = static_cast<uint32_t>(r.edges.size());
        if (meta.e_cnt > 0) {
          std::memcpy(arena_edges.data() + cur_e, r.edges.data(), meta.e_cnt * sizeof(ExactEgrRouteEdge));
          cur_e += meta.e_cnt;
        }

        meta.p_off = static_cast<uint32_t>(cur_p);
        meta.p_cnt = static_cast<uint32_t>(r.pins.size());
        for (size_t pi = 0; pi < r.pins.size(); ++pi) {
          const auto& p = r.pins[pi];
          ArenaPin ap;
          const std::string& pname = (pi < in.pins.size()) ? in.pins[pi].name : p.name;
          ap.name_off = writeStr(pname, ap.name_len);
          ap.gx = p.gx;
          ap.gy = p.gy;
          ap.physical_layer = p.physical_layer;
          ap.access_layer = p.access_layer;
          ap.is_driver = p.is_driver ? 1 : 0;
          ap.x_dbu = p.x_dbu;
          ap.y_dbu = p.y_dbu;
          ap.vertex_idx = p.vertex_idx;
          arena_pins[cur_p++] = ap;
        }

        meta.s_off = static_cast<uint32_t>(cur_s);
        meta.s_cnt = static_cast<uint32_t>(r.grid_segs.size());
        if (meta.s_cnt > 0) {
          std::memcpy(arena_segs.data() + cur_s, r.grid_segs.data(), meta.s_cnt * sizeof(ExactEgrGridSeg));
          cur_s += meta.s_cnt;
        }

        meta.via_off = static_cast<uint32_t>(cur_via);
        meta.via_cnt = static_cast<uint32_t>(r.grid_vias.size());
        if (meta.via_cnt > 0) {
          std::memcpy(arena_vias.data() + cur_via, r.grid_vias.data(), meta.via_cnt * sizeof(ExactEgrGridVia));
          cur_via += meta.via_cnt;
        }

        if (in.is_complete_preroute) {
          ++ls.complete_preroute_nets;
        }
        if (in.has_unsupported_fixed_geometry) {
          ++ls.unsupported_fixed_geom_nets;
        }
        if (r.status == ExactEgrNetStatus::kExcluded) {
          ++ls.excluded_nets;
          if (in.is_clock && in.has_fixed_preroute) {
            ++ls.clock_nets_prerouted;
          }
        } else {
          ++ls.routed_nets;
          if (r.grid_segs.empty() && !in.is_partial_preroute) {
            ++ls.single_gcell_nets;
          }
          if (in.is_partial_preroute && !partial_breakdowns.empty() && partial_breakdowns[id].used_partial_model) {
            ++ls.partial_preroute_nets;
            if (in.has_approximate_fixed_geometry) {
              ++ls.approx_fixed_geom_nets;
            }
            const auto& bd = partial_breakdowns[id];
            ls.partial_fixed_wl_dbu += bd.fixed_wl_dbu;
            ls.partial_gap_wl_dbu += bd.gap_wl_dbu;
            ls.partial_fixed_vias += bd.fixed_vias;
            ls.partial_gap_vias += bd.gap_vias;
          }
          if (in.is_clock) {
            ++ls.clock_nets_routed;
          }
          if (r.is_giant) {
            ++ls.giant_signal_nets;
          }
          if (routeOverflowUnits(r) > 0) {
            ++ls.overflow_nets;
          }
          for (const auto& e : r.edges) {
            const auto& va = r.vertices[e.from];
            const auto& vb = r.vertices[e.to];
            if (e.kind == 0) {
              const int64_t len_dbu = std::abs(static_cast<int64_t>(va.x_dbu) - static_cast<int64_t>(vb.x_dbu))
                                      + std::abs(static_cast<int64_t>(va.y_dbu) - static_cast<int64_t>(vb.y_dbu));
              ls.total_wl_dbu += len_dbu;
              if (va.layer >= 0 && va.layer < num_all_layers) {
                ls.layer_wl_dbu[va.layer] += len_dbu;
              }
            } else if (e.kind == 1) {
              ++ls.total_vias;
              const int32_t cut = std::min(va.layer, vb.layer);
              if (cut >= 0 && cut < num_cuts) {
                ++ls.cut_vias[cut];
              }
            }
          }
          // Below-active access cuts are per-pin; active-layer stack cuts are deduplicated per 3D vertex.
          if (!r.vertices.empty()) {
            seen_acc_mask.assign(r.vertices.size(), 0u);
          } else {
            seen_acc_mask.clear();
          }
          for (const auto& p : r.pins) {
            const int32_t lo = std::min<int32_t>(p.physical_layer, p.access_layer);
            const int32_t hi = std::max<int32_t>(p.physical_layer, p.access_layer);
            for (int32_t cut = lo; cut < hi; ++cut) {
              if (cut >= grid.info.bottom_active_layer && p.vertex_idx >= 0 && p.vertex_idx < static_cast<int32_t>(seen_acc_mask.size()) && cut < 32) {
                const uint32_t bit = 1u << static_cast<uint32_t>(cut);
                if ((seen_acc_mask[p.vertex_idx] & bit) != 0) {
                  continue;
                }
                seen_acc_mask[p.vertex_idx] |= bit;
              }
              ++ls.pin_access_vias;
              if (cut >= 0 && cut < num_cuts) {
                ++ls.acc_cut_vias[cut];
              }
            }
          }
        }
        r = ExactEgrNetRoute{};
        in = NetRouteInput{};
      }
    }

    int64_t total_wl_dbu = 0;
    int64_t partial_fixed_wl_dbu = 0;
    int64_t partial_gap_wl_dbu = 0;
    std::vector<int64_t> layer_wl_dbu(static_cast<size_t>(num_all_layers), 0);
    for (const auto& ls : local_sums) {
      summary.total_nets += ls.total_nets;
      summary.excluded_nets += ls.excluded_nets;
      summary.clock_nets_prerouted += ls.clock_nets_prerouted;
      summary.routed_nets += ls.routed_nets;
      summary.single_gcell_nets += ls.single_gcell_nets;
      summary.clock_nets_routed += ls.clock_nets_routed;
      summary.giant_signal_nets += ls.giant_signal_nets;
      summary.overflow_nets += ls.overflow_nets;
      summary.total_vias += ls.total_vias;
      summary.pin_access_vias += ls.pin_access_vias;
      total_wl_dbu += ls.total_wl_dbu;
      summary.complete_preroute_nets += ls.complete_preroute_nets;
      summary.partial_preroute_nets += ls.partial_preroute_nets;
      partial_fixed_wl_dbu += ls.partial_fixed_wl_dbu;
      partial_gap_wl_dbu += ls.partial_gap_wl_dbu;
      summary.partial_fixed_tree_vias += ls.partial_fixed_vias;
      summary.partial_gap_vias += ls.partial_gap_vias;
      summary.approximate_fixed_geometry_nets += ls.approx_fixed_geom_nets;
      summary.unsupported_fixed_geometry_nets += ls.unsupported_fixed_geom_nets;
      if (ls.any_protected_preroute) {
        has_protected_preroute_nets = true;
      }
      for (int32_t l = 0; l < num_all_layers; ++l) {
        layer_wl_dbu[l] += ls.layer_wl_dbu[l];
      }
      for (int32_t k = 0; k < num_cuts; ++k) {
        summary.cut_via_counts[k] += ls.cut_vias[k];
        summary.access_cut_via_counts[k] += ls.acc_cut_vias[k];
      }
    }
    summary.total_wirelength_um = static_cast<double>(total_wl_dbu) * inv_dbu;
    summary.partial_fixed_tree_wl_um = static_cast<double>(partial_fixed_wl_dbu) * inv_dbu;
    summary.partial_gap_wl_um = static_cast<double>(partial_gap_wl_dbu) * inv_dbu;
    for (int32_t l = 0; l < num_all_layers; ++l) {
      summary.layer_wirelength_um[l] = static_cast<double>(layer_wl_dbu[l]) * inv_dbu;
    }

    built = true;

    const uint32_t n_edges = grid.edgeCount();
    int64_t ovfl_edges = 0;
    int64_t ovfl_units_sum = 0;
    double max_util = 0.0;
#pragma omp parallel for num_threads(num_threads) schedule(static) reduction(+ : ovfl_edges, ovfl_units_sum) \
    reduction(max : max_util) if (n_edges > 65536 && num_threads > 1)
    for (uint32_t idx = 0; idx < n_edges; ++idx) {
      const int32_t u_cap = grid.usableUnits(idx);
      const int32_t u_use = static_cast<int32_t>(grid.usage[idx]);
      if (u_use > u_cap) {
        ++ovfl_edges;
        ovfl_units_sum += static_cast<int64_t>(u_use - u_cap);
      }
      if (u_cap > 0) {
        max_util = std::max(max_util, static_cast<double>(u_use) / static_cast<double>(u_cap));
      } else if (u_use > 0) {
        max_util = std::max(max_util, static_cast<double>(u_use) / static_cast<double>(kExactEgrTrackUnit));
      }
    }
    summary.overflow_edges = ovfl_edges;
    summary.total_overflow_tracks = static_cast<double>(ovfl_units_sum) / static_cast<double>(kExactEgrTrackUnit);
    summary.max_edge_util = max_util;

    const double t_end = omp_get_wtime();
    summary.init_ms = init_ms;
    summary.build_ms = (t_end - t_build0) * 1000.0;
    summary.route2d_ms = (t_stage_b - t_stage_a) * 1000.0;
    summary.layer3d_ms = (t_pack0 - t_stage_b) * 1000.0;
    summary.geom_ms = (t_end - t_pack0) * 1000.0;
    return summary;
  }

  ExactEgrApplyStats applyChangesImpl(const std::vector<int32_t>& remove_net_ids, const std::vector<ExactEgrNetUpdate>& upsert_nets,
                                      const std::vector<ExactEgrCellDelta>* cell_deltas)
  {
    const double t0 = omp_get_wtime();
    if (!built) {
      buildInitialImpl({});
    }
    // Pre-validate atomically before mutating state: reject edits targeting protected preroute nets.
    if (has_protected_preroute_nets) {
      for (int32_t nid : remove_net_ids) {
        if (nid >= 0 && nid < static_cast<int32_t>(metas.size()) && !metas[nid].isDeleted() && metas[nid].isProtectedPreroute()) {
          throw std::invalid_argument("ExactEgrSession::applyChanges: cannot remove prerouted net '" + readString(metas[nid].name_off, metas[nid].name_len)
                                      + "' (net_id=" + std::to_string(nid) + "); rebuild session from updated design");
        }
      }
      for (const auto& upd : upsert_nets) {
        int32_t nid = upd.net_id;
        if (nid < 0 && !upd.name.empty()) {
          ensureNameIndex();
          auto it = name_to_net_id.find(upd.name);
          if (it != name_to_net_id.end()) {
            nid = it->second;
          }
        }
        if (nid >= 0 && nid < static_cast<int32_t>(metas.size()) && !metas[nid].isDeleted() && metas[nid].isProtectedPreroute()) {
          throw std::invalid_argument("ExactEgrSession::applyChanges: cannot modify prerouted net '" + readString(metas[nid].name_off, metas[nid].name_len)
                                      + "' (net_id=" + std::to_string(nid) + "); rebuild session from updated design");
        }
      }
    }
    ++grid_generation;
    ++epoch;
    ExactEgrApplyStats stats;
    stats.new_epoch = epoch;

    if (cell_deltas != nullptr) {
      for (const auto& cd : *cell_deltas) {
        if (cd.has_old && cd.old_blockage_units > 0) {
          applyCellBox(cd.old_box, cd.old_blockage_units, -1);
        }
        if (cd.has_new && cd.new_blockage_units > 0) {
          applyCellBox(cd.new_box, cd.new_blockage_units, +1);
        }
        ++stats.cell_deltas_applied;
      }
    }

    std::vector<int32_t> sorted_remove = remove_net_ids;
    std::sort(sorted_remove.begin(), sorted_remove.end());
    sorted_remove.erase(std::unique(sorted_remove.begin(), sorted_remove.end()), sorted_remove.end());
    for (int32_t nid : sorted_remove) {
      if (nid < 0 || nid >= static_cast<int32_t>(metas.size()) || metas[nid].isDeleted()) {
        continue;
      }
      applyNetUsage(nid, -1);
      dynamic_routes.erase(nid);
      metas[nid].setBit(1u << 4, false);
      metas[nid].setBit(1u << 5, true);
      metas[nid].status = ExactEgrNetStatus::kExcluded;
      recordDirtyNet(nid, epoch);
      ++stats.removed_nets;
    }

    // Deduplicate upserts (last wins) and separate same-GCell fast path from full reroutes.
    std::unordered_map<int32_t, const ExactEgrNetUpdate*> dedup_upserts;
    dedup_upserts.reserve(upsert_nets.size() * 2 + 16);
    int32_t next_auto_id = static_cast<int32_t>(metas.size());
    std::vector<std::pair<int32_t, const ExactEgrNetUpdate*>> ordered_upserts;
    ordered_upserts.reserve(upsert_nets.size());
    for (const auto& upd : upsert_nets) {
      int32_t nid = upd.net_id;
      if (nid < 0) {
        if (!upd.name.empty()) {
          ensureNameIndex();
          auto it = name_to_net_id.find(upd.name);
          if (it != name_to_net_id.end()) {
            nid = it->second;
          }
        }
        if (nid < 0) {
          nid = next_auto_id++;
        }
      }
      dedup_upserts[nid] = &upd;
    }
    for (const auto& kv : dedup_upserts) {
      ordered_upserts.push_back(kv);
    }
    std::sort(ordered_upserts.begin(), ordered_upserts.end(), [](const auto& a, const auto& b) { return a.first < b.first; });

    if (!ordered_upserts.empty()) {
      const int32_t max_new_id = ordered_upserts.back().first;
      if (max_new_id >= static_cast<int32_t>(metas.size())) {
        const int32_t old_sz = static_cast<int32_t>(metas.size());
        metas.resize(static_cast<size_t>(max_new_id) + 1);
        for (int32_t i = old_sz; i <= max_new_id; ++i) {
          metas[i].net_id = i;
          metas[i].setBit(1u << 5, true);
          metas[i].status = ExactEgrNetStatus::kExcluded;
        }
      }
    }

    std::vector<NetRouteInput> to_reroute;
    to_reroute.reserve(ordered_upserts.size());
    for (const auto& [nid, upd_ptr] : ordered_upserts) {
      NetRouteInput in = makeWorkInputFromUpdate(*upd_ptr);
      in.net_id = nid;
      if (in.name.empty() && !metas[nid].isDeleted()) {
        in.name = readString(metas[nid].name_off, metas[nid].name_len);
      }
      ++stats.upserted_nets;
      if (trySameGCellFastPath(nid, in, epoch)) {
        ++stats.same_gcell_fastpath_hits;
        continue;
      }
      if (!metas[nid].isDeleted()) {
        applyNetUsage(nid, -1);
      }
      to_reroute.push_back(std::move(in));
    }

    // Sort reroutes deterministically: clocks, normal nets, then high-fanout nets by net_id.
    std::sort(to_reroute.begin(), to_reroute.end(), [&](const NetRouteInput& a, const NetRouteInput& b) {
      if (a.is_clock != b.is_clock) {
        return a.is_clock > b.is_clock;
      }
      const bool ga = static_cast<int32_t>(a.pins.size()) > cfg.giant_net_threshold;
      const bool gb = static_cast<int32_t>(b.pins.size()) > cfg.giant_net_threshold;
      if (ga != gb) {
        return ga < gb;
      }
      return a.net_id < b.net_id;
    });

    const int32_t n_dirty = static_cast<int32_t>(to_reroute.size());
    stats.rerouted_nets = n_dirty;
    stats.used_parallel = (n_dirty > cfg.parallel_min_nets && num_threads > 1);

    auto commitDynamicRoute = [&](const NetRouteInput& in, ExactEgrNetRoute&& r) {
      const int32_t nid = in.net_id;
      auto& meta = metas[nid];
      meta.net_id = nid;
      if (meta.name_len == 0 && !in.name.empty()) {
        meta.name_off = static_cast<uint32_t>(string_pool.size());
        const size_t clamped = std::min<size_t>(in.name.size(), UINT16_MAX);
        string_pool.append(in.name.data(), clamped);
        meta.name_len = static_cast<uint16_t>(clamped);
      }
      if (name_index_built && !in.name.empty()) {
        name_to_net_id[in.name] = nid;
      }
      meta.status = r.status;
      meta.setBit(1u << 0, in.is_clock);
      meta.setBit(1u << 1, in.is_excluded);
      meta.setBit(1u << 2, r.is_giant);
      meta.setBit(1u << 3, in.has_fixed_preroute);
      meta.setBit(1u << 4, true);
      meta.setBit(1u << 5, false);
      meta.track_demand_units = in.track_demand_units;
      meta.min_active_layer = in.min_active_layer;
      meta.max_active_layer = in.max_active_layer;
      meta.criticality = in.criticality;
      recordDirtyNet(nid, epoch);
      r.dirty_epoch = epoch;
      if (r.status == ExactEgrNetStatus::kRouted) {
        applyUsageDelta(r.grid_segs.data(), static_cast<int32_t>(r.grid_segs.size()), r.grid_vias.data(), static_cast<int32_t>(r.grid_vias.size()),
                        static_cast<int16_t>(r.track_demand_units), +1);
      }
      dynamic_routes[nid] = std::move(r);
    };

    if (n_dirty <= cfg.parallel_min_nets) {
      // Small batch: sequential immediate commit.
      RoutingScratch scratch;
      for (int32_t i = 0; i < n_dirty; ++i) {
        ExactEgrNetRoute r = routeSingleNet(grid, cfg, to_reroute[i], nullptr, /*allow_outbox=*/true, /*allow_macro_astar=*/true, scratch);
        commitDynamicRoute(to_reroute[i], std::move(r));
      }
    } else {
      // Large batch: deterministic fixed-wave parallel routing and commit.
      const int32_t wave_sz = std::max(64, std::min(cfg.wave_batch_size, 512));
      for (int32_t beg = 0; beg < n_dirty; beg += wave_sz) {
        const int32_t end = std::min(n_dirty, beg + wave_sz);
        const int32_t cnt = end - beg;
        std::vector<ExactEgrNetRoute> wave_out(static_cast<size_t>(cnt));
        if (num_threads <= 1) {
          RoutingScratch scratch;
          for (int32_t i = 0; i < cnt; ++i) {
            wave_out[i] = routeSingleNet(grid, cfg, to_reroute[beg + i], nullptr, /*allow_outbox=*/true, /*allow_macro_astar=*/true, scratch);
          }
        } else {
#pragma omp parallel num_threads(num_threads)
          {
            RoutingScratch scratch;
#pragma omp for schedule(dynamic, 16)
            for (int32_t i = 0; i < cnt; ++i) {
              wave_out[i] = routeSingleNet(grid, cfg, to_reroute[beg + i], nullptr, /*allow_outbox=*/true, /*allow_macro_astar=*/true, scratch);
            }
          }
        }
        for (int32_t i = 0; i < cnt; ++i) {
          commitDynamicRoute(to_reroute[beg + i], std::move(wave_out[i]));
        }
      }
    }

    stats.elapsed_ms = (omp_get_wtime() - t0) * 1000.0;
    return stats;
  }

  std::vector<ExactEgrNetRoute> trialRouteNetsImpl(const std::vector<ExactEgrNetUpdate>& candidates) const
  {
    if (has_protected_preroute_nets) {
      for (const auto& cand : candidates) {
        int32_t nid = cand.net_id;
        if (nid < 0 && !cand.name.empty()) {
          if (name_index_built) {
            auto it = name_to_net_id.find(cand.name);
            if (it != name_to_net_id.end()) {
              nid = it->second;
            }
          } else {
            for (int32_t i = 0; i < static_cast<int32_t>(metas.size()); ++i) {
              if (!metas[i].isDeleted() && metas[i].isProtectedPreroute() && readString(metas[i].name_off, metas[i].name_len) == cand.name) {
                nid = i;
                break;
              }
            }
          }
        }
        if (nid >= 0 && nid < static_cast<int32_t>(metas.size()) && !metas[nid].isDeleted() && metas[nid].isProtectedPreroute()) {
          throw std::invalid_argument("ExactEgrSession::trialRouteNets: cannot trial-route prerouted net '"
                                      + readString(metas[nid].name_off, metas[nid].name_len) + "' (net_id=" + std::to_string(nid) + ")");
        }
      }
    }
    std::vector<ExactEgrNetRoute> results(candidates.size());
    RoutingScratch scratch;
    for (size_t i = 0; i < candidates.size(); ++i) {
      NetRouteInput in = makeWorkInputFromUpdate(candidates[i]);
      SelfUsageDelta self_minus;
      const SelfUsageDelta* sm_ptr = nullptr;
      if (in.net_id >= 0 && in.net_id < static_cast<int32_t>(metas.size()) && !metas[in.net_id].isDeleted()) {
        self_minus = buildSelfUsageDelta(in.net_id);
        sm_ptr = &self_minus;
      }
      results[i] = routeSingleNet(grid, cfg, in, sm_ptr, /*allow_outbox=*/true, /*allow_macro_astar=*/true, scratch);
      results[i].dirty_epoch = epoch;
    }
    return results;
  }

  ExactEgrNetRouteView getNetRouteImpl(int32_t net_id) const
  {
    ExactEgrNetRouteView view;
    if (net_id < 0 || net_id >= static_cast<int32_t>(metas.size())) {
      return view;
    }
    const auto& meta = metas[net_id];
    view.net_id = meta.net_id;
    view.name = readString(meta.name_off, meta.name_len);
    view.status = meta.isDeleted() ? ExactEgrNetStatus::kExcluded : meta.status;
    view.is_clock = meta.isClock();
    view.is_giant = meta.isGiant();
    view.dirty_epoch = meta.dirty_epoch;
    if (meta.isDeleted()) {
      return view;
    }
    if (meta.inDynamic()) {
      auto it = dynamic_routes.find(net_id);
      if (it == dynamic_routes.end()) {
        return view;
      }
      const auto& r = it->second;
      view.vertices = r.vertices.data();
      view.num_vertices = static_cast<int32_t>(r.vertices.size());
      view.edges = r.edges.data();
      view.num_edges = static_cast<int32_t>(r.edges.size());
      view.pins = r.pins;
      return view;
    }
    view.vertices = meta.v_cnt > 0 ? (arena_vertices.data() + meta.v_off) : nullptr;
    view.num_vertices = static_cast<int32_t>(meta.v_cnt);
    view.edges = meta.e_cnt > 0 ? (arena_edges.data() + meta.e_off) : nullptr;
    view.num_edges = static_cast<int32_t>(meta.e_cnt);
    view.pins.reserve(meta.p_cnt);
    for (uint32_t i = 0; i < meta.p_cnt; ++i) {
      const auto& ap = arena_pins[meta.p_off + i];
      view.pins.push_back(
          {readString(ap.name_off, ap.name_len), ap.x_dbu, ap.y_dbu, ap.gx, ap.gy, ap.physical_layer, ap.access_layer, ap.vertex_idx, ap.is_driver != 0});
    }
    return view;
  }

  ExactEgrCongestionView queryCongestionImpl(const ExactEgrBBox* roi) const
  {
    ExactEgrCongestionView out;
    out.nx = grid.info.nx;
    out.ny = grid.info.ny;
    const int32_t gx_lo = roi ? coordToGCell(grid.info.x_edges, roi->xl) : 0;
    const int32_t gx_hi = roi ? coordToGCell(grid.info.x_edges, roi->xh) : (grid.info.nx - 1);
    const int32_t gy_lo = roi ? coordToGCell(grid.info.y_edges, roi->yl) : 0;
    const int32_t gy_hi = roi ? coordToGCell(grid.info.y_edges, roi->yh) : (grid.info.ny - 1);

    out.layers.resize(static_cast<size_t>(grid.num_active_layers));
    for (int32_t a = 0; a < grid.num_active_layers; ++a) {
      auto& lv = out.layers[a];
      lv.full_layer_idx = grid.info.bottom_active_layer + a;
      lv.layer_name = grid.info.all_layer_names[lv.full_layer_idx];
      lv.horizontal = grid.active_horizontal[a];
      const int32_t ex0 = clampInt(gx_lo, 0, std::max(0, grid.layer_dim_x[a] - 1));
      const int32_t ex1 = clampInt(gx_hi, ex0, std::max(0, grid.layer_dim_x[a] - 1));
      const int32_t ey0 = clampInt(gy_lo, 0, std::max(0, grid.layer_dim_y[a] - 1));
      const int32_t ey1 = clampInt(gy_hi, ey0, std::max(0, grid.layer_dim_y[a] - 1));
      if (grid.layer_dim_x[a] == 0 || grid.layer_dim_y[a] == 0) {
        continue;
      }
      lv.dim_x = ex1 - ex0 + 1;
      lv.dim_y = ey1 - ey0 + 1;
      const size_t n = static_cast<size_t>(lv.dim_x) * static_cast<size_t>(lv.dim_y);
      lv.util.resize(n);
      lv.overflow_tracks.resize(n);
      lv.usable_tracks.resize(n);
      lv.usage_tracks.resize(n);
      for (int32_t y = ey0; y <= ey1; ++y) {
        for (int32_t x = ex0; x <= ex1; ++x) {
          const uint32_t idx = grid.edgeIdx(a, x, y);
          const double usable_t = static_cast<double>(grid.usableUnits(idx)) / static_cast<double>(kExactEgrTrackUnit);
          const double usage_t = static_cast<double>(grid.usage[idx]) / static_cast<double>(kExactEgrTrackUnit);
          const double ovfl_t = std::max(0.0, usage_t - usable_t);
          const double util = usable_t > 1e-6 ? (usage_t / usable_t) : (usage_t > 0.0 ? usage_t : 0.0);
          const size_t pos = static_cast<size_t>(y - ey0) * static_cast<size_t>(lv.dim_x) + static_cast<size_t>(x - ex0);
          lv.util[pos] = static_cast<float>(util);
          lv.overflow_tracks[pos] = static_cast<float>(ovfl_t);
          lv.usable_tracks[pos] = static_cast<float>(usable_t);
          lv.usage_tracks[pos] = static_cast<float>(usage_t);
          if (ovfl_t > 0.0) {
            ++out.overflow_edges;
            out.total_overflow_tracks += ovfl_t;
          }
          out.max_util = std::max(out.max_util, util);
        }
      }
    }
    return out;
  }

  ExactEgrRepairStats repairLocalOverflowImpl(const ExactEgrBBox& roi, int32_t max_nets,
                                              std::vector<ExactEgrNetRoute>* pre_repair_routes_out = nullptr)
  {
    const double t0 = omp_get_wtime();
    ExactEgrRepairStats stats;
    if (!built || max_nets <= 0) {
      stats.new_epoch = epoch;
      return stats;
    }
    const int32_t gx_lo = coordToGCell(grid.info.x_edges, roi.xl);
    const int32_t gx_hi = coordToGCell(grid.info.x_edges, roi.xh);
    const int32_t gy_lo = coordToGCell(grid.info.y_edges, roi.yl);
    const int32_t gy_hi = coordToGCell(grid.info.y_edges, roi.yh);

    auto roiOverflow = [&]() -> double {
      double tot = 0.0;
      for (int32_t a = 0; a < grid.num_active_layers; ++a) {
        const int32_t ex0 = clampInt(gx_lo, 0, std::max(0, grid.layer_dim_x[a] - 1));
        const int32_t ex1 = clampInt(gx_hi, ex0, std::max(0, grid.layer_dim_x[a] - 1));
        const int32_t ey0 = clampInt(gy_lo, 0, std::max(0, grid.layer_dim_y[a] - 1));
        const int32_t ey1 = clampInt(gy_hi, ey0, std::max(0, grid.layer_dim_y[a] - 1));
        if (grid.layer_dim_x[a] == 0 || grid.layer_dim_y[a] == 0) {
          continue;
        }
        for (int32_t y = ey0; y <= ey1; ++y) {
          for (int32_t x = ex0; x <= ex1; ++x) {
            const uint32_t idx = grid.edgeIdx(a, x, y);
            const int32_t diff = static_cast<int32_t>(grid.usage[idx]) - grid.usableUnits(idx);
            if (diff > 0) {
              tot += static_cast<double>(diff) / static_cast<double>(kExactEgrTrackUnit);
            }
          }
        }
      }
      return tot;
    };

    stats.overflow_before = roiOverflow();
    if (stats.overflow_before <= 0.0) {
      stats.overflow_after = 0.0;
      stats.new_epoch = epoch;
      stats.elapsed_ms = (omp_get_wtime() - t0) * 1000.0;
      return stats;
    }

    std::vector<std::pair<int64_t, int32_t>> cands;
    for (int32_t nid = 0; nid < static_cast<int32_t>(metas.size()); ++nid) {
      const auto& meta = metas[nid];
      if (meta.isDeleted() || meta.status != ExactEgrNetStatus::kRouted || meta.isGiant()) {
        continue;
      }
      const ExactEgrGridSeg* segs = nullptr;
      int32_t n_segs = 0;
      if (meta.inDynamic()) {
        auto it = dynamic_routes.find(nid);
        if (it == dynamic_routes.end()) {
          continue;
        }
        segs = it->second.grid_segs.data();
        n_segs = static_cast<int32_t>(it->second.grid_segs.size());
      } else {
        segs = arena_segs.data() + meta.s_off;
        n_segs = static_cast<int32_t>(meta.s_cnt);
      }
      int64_t roi_ov = 0;
      for (int32_t i = 0; i < n_segs; ++i) {
        const auto& s = segs[i];
        const int32_t x0 = std::min<int32_t>(s.gx1, s.gx2);
        const int32_t x1 = std::max<int32_t>(s.gx1, s.gx2);
        const int32_t y0 = std::min<int32_t>(s.gy1, s.gy2);
        const int32_t y1 = std::max<int32_t>(s.gy1, s.gy2);
        if (x1 < gx_lo || x0 > gx_hi || y1 < gy_lo || y0 > gy_hi) {
          continue;
        }
        if (s.is_horizontal) {
          for (int32_t x = std::max(x0, gx_lo); x < std::min(x1, gx_hi + 1); ++x) {
            if (grid.hasEdge(s.active_layer, x, y0)) {
              const uint32_t idx = grid.edgeIdx(s.active_layer, x, y0);
              const int32_t d = static_cast<int32_t>(grid.usage[idx]) - grid.usableUnits(idx);
              if (d > 0) {
                roi_ov += d;
              }
            }
          }
        } else {
          for (int32_t y = std::max(y0, gy_lo); y < std::min(y1, gy_hi + 1); ++y) {
            if (grid.hasEdge(s.active_layer, x0, y)) {
              const uint32_t idx = grid.edgeIdx(s.active_layer, x0, y);
              const int32_t d = static_cast<int32_t>(grid.usage[idx]) - grid.usableUnits(idx);
              if (d > 0) {
                roi_ov += d;
              }
            }
          }
        }
      }
      if (roi_ov > 0) {
        cands.emplace_back(roi_ov, nid);
      }
    }
    stats.candidate_nets = static_cast<int32_t>(cands.size());
    if (cands.empty()) {
      stats.overflow_after = stats.overflow_before;
      stats.new_epoch = epoch;
      stats.elapsed_ms = (omp_get_wtime() - t0) * 1000.0;
      return stats;
    }
    std::sort(cands.begin(), cands.end(), [](const auto& a, const auto& b) { return a.first != b.first ? a.first > b.first : a.second < b.second; });
    if (static_cast<int32_t>(cands.size()) > max_nets) {
      cands.resize(static_cast<size_t>(max_nets));
    }

    ++grid_generation;
    ++epoch;
    stats.new_epoch = epoch;
    RoutingScratch scratch;
    for (const auto& [_, nid] : cands) {
      const auto view = getNetRouteImpl(nid);
      auto& meta = metas[nid];
      NetRouteInput in;
      in.net_id = nid;
      in.name = view.name;
      in.is_clock = meta.isClock();
      in.is_excluded = meta.isExcluded();
      in.has_fixed_preroute = meta.hasFixedPreroute();
      in.is_partial_preroute = meta.isPartialPreroute();
      in.is_protected_preroute = meta.isProtectedPreroute();
      in.track_demand_units = meta.track_demand_units;
      in.min_active_layer = meta.min_active_layer;
      in.max_active_layer = meta.max_active_layer;
      in.criticality = meta.criticality;
      in.pins.reserve(view.pins.size());
      for (const auto& rp : view.pins) {
        in.pins.push_back({rp.name, rp.x_dbu, rp.y_dbu, rp.physical_layer, rp.is_driver, false, false, {}});
      }
      if (pre_repair_routes_out != nullptr) {
        pre_repair_routes_out->push_back(exportNetRouteImpl(nid));
      }
      applyNetUsage(nid, -1);
      ExactEgrNetRoute nr = routeNetWithFixedModel(grid, cfg, in, getFixedModel(nid), nullptr, /*allow_outbox=*/true, /*allow_macro_astar=*/true, scratch);
      nr.dirty_epoch = epoch;
      meta.status = nr.status;
      meta.setBit(1u << 4, true);
      recordDirtyNet(nid, epoch);
      if (nr.status == ExactEgrNetStatus::kRouted) {
        applyUsageDelta(nr.grid_segs.data(), static_cast<int32_t>(nr.grid_segs.size()), nr.grid_vias.data(), static_cast<int32_t>(nr.grid_vias.size()),
                        static_cast<int16_t>(nr.track_demand_units), +1);
      }
      dynamic_routes[nid] = std::move(nr);
      ++stats.rerouted_nets;
    }
    stats.overflow_after = roiOverflow();
    stats.elapsed_ms = (omp_get_wtime() - t0) * 1000.0;
    return stats;
  }

  bool verifyUsageZeroDriftImpl(int64_t* max_abs_diff, int32_t* negative_edges) const
  {
    std::vector<int32_t> recomputed(grid.edgeCount(), 0);
    for (int32_t nid = 0; nid < static_cast<int32_t>(metas.size()); ++nid) {
      visitNetUsage(nid, [&](uint32_t idx, int16_t units) { recomputed[idx] += units; });
    }
    int64_t max_diff = 0;
    int32_t neg = 0;
    for (uint32_t i = 0; i < grid.edgeCount(); ++i) {
      if (grid.usage[i] < 0) {
        ++neg;
      }
      const int32_t expected = clampInt(recomputed[i], 0, INT16_MAX);
      const int64_t d = std::abs(static_cast<int64_t>(grid.usage[i]) - static_cast<int64_t>(expected));
      max_diff = std::max(max_diff, d);
    }
    if (max_abs_diff) {
      *max_abs_diff = max_diff;
    }
    if (negative_edges) {
      *negative_edges = neg;
    }
    return max_diff == 0 && neg == 0;
  }

  ExactEgrNetRoute exportNetRouteImpl(int32_t net_id) const
  {
    ExactEgrNetRoute out;
    out.net_id = net_id;
    if (net_id < 0 || net_id >= static_cast<int32_t>(metas.size())) {
      out.status = ExactEgrNetStatus::kExcluded;
      return out;
    }
    const auto& meta = metas[net_id];
    out.name = readString(meta.name_off, meta.name_len);
    out.status = meta.isDeleted() ? ExactEgrNetStatus::kExcluded : meta.status;
    out.is_clock = meta.isClock();
    out.is_giant = meta.isGiant();
    out.track_demand_units = meta.track_demand_units;
    out.dirty_epoch = meta.dirty_epoch;
    if (meta.isDeleted()) {
      return out;
    }
    if (meta.inDynamic()) {
      auto it = dynamic_routes.find(net_id);
      if (it != dynamic_routes.end()) {
        out = it->second;
      }
      return out;
    }
    out.vertices.assign(arena_vertices.begin() + meta.v_off, arena_vertices.begin() + meta.v_off + meta.v_cnt);
    out.edges.assign(arena_edges.begin() + meta.e_off, arena_edges.begin() + meta.e_off + meta.e_cnt);
    out.pins.reserve(meta.p_cnt);
    for (uint32_t i = 0; i < meta.p_cnt; ++i) {
      const auto& ap = arena_pins[meta.p_off + i];
      out.pins.push_back(
          {readString(ap.name_off, ap.name_len), ap.x_dbu, ap.y_dbu, ap.gx, ap.gy, ap.physical_layer, ap.access_layer, ap.vertex_idx, ap.is_driver != 0});
    }
    out.grid_segs.assign(arena_segs.begin() + meta.s_off, arena_segs.begin() + meta.s_off + meta.s_cnt);
    out.grid_vias.assign(arena_vias.begin() + meta.via_off, arena_vias.begin() + meta.via_off + meta.via_cnt);
    return out;
  }

  bool restoreNetRoutesImpl(const std::vector<ExactEgrNetRoute>& saved_routes, const std::vector<int32_t>& remove_net_ids)
  {
    if (!built) {
      return false;
    }
    ++grid_generation;
    ++epoch;
    for (int32_t nid : remove_net_ids) {
      if (nid < 0 || nid >= static_cast<int32_t>(metas.size()) || metas[nid].isDeleted()) {
        continue;
      }
      applyNetUsage(nid, -1);
      dynamic_routes.erase(nid);
      metas[nid].setBit(1u << 4, false);
      metas[nid].setBit(1u << 5, true);
      metas[nid].status = ExactEgrNetStatus::kExcluded;
      recordDirtyNet(nid, epoch);
    }
    for (const auto& saved : saved_routes) {
      const int32_t nid = saved.net_id;
      if (nid < 0 || nid >= static_cast<int32_t>(metas.size())) {
        continue;
      }
      auto& meta = metas[nid];
      if (!meta.isDeleted()) {
        applyNetUsage(nid, -1);
      }
      if (saved.status == ExactEgrNetStatus::kExcluded) {
        dynamic_routes.erase(nid);
        meta.setBit(1u << 4, false);
        meta.setBit(1u << 5, true);
        meta.status = ExactEgrNetStatus::kExcluded;
        recordDirtyNet(nid, epoch);
        continue;
      }
      meta.setBit(1u << 0, saved.is_clock);
      meta.setBit(1u << 2, saved.is_giant);
      meta.setBit(1u << 4, true);
      meta.setBit(1u << 5, false);
      meta.status = saved.status;
      meta.track_demand_units = saved.track_demand_units;
      recordDirtyNet(nid, epoch);
      dynamic_routes[nid] = saved;
      applyNetUsage(nid, +1);
    }
    return true;
  }

  double totalOverflowTracksImpl() const
  {
    return static_cast<double>(total_overflow_units) / static_cast<double>(kExactEgrTrackUnit);
  }

  float cellOverflowAtImpl(int32_t x_dbu, int32_t y_dbu) const
  {
    if (grid.num_active_layers <= 0 || grid.info.nx <= 0 || grid.info.ny <= 0) {
      return 0.0f;
    }
    const int32_t gx = coordToGCell(grid.info.x_edges, x_dbu);
    const int32_t gy = coordToGCell(grid.info.y_edges, y_dbu);
    double ovfl_units = 0.0;
    auto addEdge = [&](int32_t a, int32_t ex, int32_t ey) {
      if (!grid.hasEdge(a, ex, ey)) {
        return;
      }
      const uint32_t idx = grid.edgeIdx(a, ex, ey);
      const int32_t usable = static_cast<int32_t>(grid.usableUnits(idx));
      const int32_t usage = static_cast<int32_t>(grid.usage[idx]);
      if (usage > usable) {
        ovfl_units += static_cast<double>(usage - usable);
      }
    };
    for (int32_t a = 0; a < grid.num_active_layers; ++a) {
      if (grid.active_horizontal[a]) {
        if (gx > 0) addEdge(a, gx - 1, gy);
        addEdge(a, gx, gy);
      } else {
        if (gy > 0) addEdge(a, gx, gy - 1);
        addEdge(a, gx, gy);
      }
    }
    return static_cast<float>(ovfl_units / static_cast<double>(kExactEgrTrackUnit));
  }

  uint64_t usageChecksumImpl() const
  {
    return usage_hash ^ splitMix64(static_cast<uint64_t>(grid.usage.size()) ^ 0x1469598103934665ULL);
  }
};

struct ExactEgrUtilizationSampler::Impl
{
  const ExactEgrSession::Impl* session = nullptr;
  uint64_t captured_generation = 0;
  SelfUsageDelta self_delta;

  double edgeUtil(int32_t active_layer, int32_t x, int32_t y, bool raw) const noexcept
  {
    const auto& grid = session->grid;
    const uint32_t idx = grid.edgeIdx(active_layer, x, y);
    const int32_t demand = std::max(0, grid.usage[idx] - self_delta.deltaFor(idx));
    const int32_t supply = raw ? grid.raw_supply[idx] : grid.usableUnits(idx);
    if (supply == 0) {
      return demand > 0 ? 1.0 : 0.0;
    }
    return std::min(1.0, static_cast<double>(demand) / supply);
  }

  double sampleSignal(int32_t full_layer_idx, int32_t gx, int32_t gy, bool raw) const noexcept
  {
    const auto& grid = session->grid;
    const int32_t a = full_layer_idx - grid.info.bottom_active_layer;
    if (a < 0 || a >= grid.num_active_layers) {
      return 0.0;
    }
    double sum = 0.0;
    int32_t cnt = 0;
    const bool horizontal = grid.active_horizontal[a];
    auto add = [&](int32_t x, int32_t y) {
      if (grid.hasEdge(a, x, y)) {
        sum += edgeUtil(a, x, y, raw);
        ++cnt;
      }
    };
    add(gx - (horizontal ? 1 : 0), gy - (horizontal ? 0 : 1));
    add(gx, gy);
    return cnt > 0 ? (sum / static_cast<double>(cnt)) : 0.0;
  }

  ieda::routing::Utilization sampleGCell(int32_t full_layer_idx, int32_t gx, int32_t gy) const noexcept
  {
    return {
        sampleSignal(full_layer_idx, gx, gy, false),
        sampleSignal(full_layer_idx - 1, gx, gy, true),
        sampleSignal(full_layer_idx + 1, gx, gy, true),
    };
  }

  void traverse(int32_t layer, int32_t x1, int32_t y1, int32_t x2, int32_t y2, auto&& visit) const
  {
    if (session->grid_generation != captured_generation) {
      throw std::logic_error("ExactEgrUtilizationSampler: grid changed since sampler creation");
    }
    const auto& info = session->grid.info;
    if (layer < 0 || layer >= static_cast<int32_t>(info.all_layer_names.size())) {
      throw std::out_of_range("ExactEgrUtilizationSampler: full_layer_idx out of range");
    }
    const bool horizontal = y1 == y2;
    if (!horizontal && x1 != x2) {
      throw std::invalid_argument("ExactEgrUtilizationSampler: non-Manhattan segment is not supported");
    }

    const auto& axis = horizontal ? info.x_edges : info.y_edges;
    const auto& perp = horizontal ? info.y_edges : info.x_edges;
    const int32_t fixed = horizontal ? y1 : x1;
    const int32_t start = horizontal ? x1 : y1;
    const int32_t end = horizontal ? x2 : y2;
    const int32_t lo = std::max(axis.front(), std::min(start, end));
    const int32_t hi = std::min(axis.back(), std::max(start, end));
    if (fixed < perp.front() || fixed > perp.back() || lo > hi) {
      return;
    }

    const int32_t row = coordToGCell(perp, fixed);
    const int32_t first = coordToGCell(axis, lo);
    if (start == end) {
      visit(0.0, sampleGCell(layer, first, row));
      return;
    }
    const double inv_dbu = 1.0 / info.micron_dbu;
    for (int32_t i = first; axis[i] < hi; ++i) {
      const int64_t overlap = static_cast<int64_t>(std::min(hi, axis[i + 1])) - std::max(lo, axis[i]);
      if (overlap > 0) {
        visit(overlap * inv_dbu, sampleGCell(layer, horizontal ? i : row, horizontal ? row : i));
      }
    }
  }
};

ExactEgrUtilizationSampler::ExactEgrUtilizationSampler(std::unique_ptr<Impl> impl) noexcept : _impl(std::move(impl))
{
}
ExactEgrUtilizationSampler::~ExactEgrUtilizationSampler() = default;
ExactEgrUtilizationSampler::ExactEgrUtilizationSampler(ExactEgrUtilizationSampler&&) noexcept = default;
ExactEgrUtilizationSampler& ExactEgrUtilizationSampler::operator=(ExactEgrUtilizationSampler&&) noexcept = default;

void ExactEgrUtilizationSampler::visitSegmentRaw(int32_t full_layer_idx, int32_t x1_dbu, int32_t y1_dbu, int32_t x2_dbu, int32_t y2_dbu,
                                                 void (*cb)(void*, double, ieda::routing::Utilization), void* ctx) const
{
  _impl->traverse(full_layer_idx, x1_dbu, y1_dbu, x2_dbu, y2_dbu, [&](double len_um, ieda::routing::Utilization u) {
    if (len_um > 0.0) {
      cb(ctx, len_um, u);
    }
  });
}

ieda::routing::Utilization ExactEgrUtilizationSampler::sampleSegment(int32_t full_layer_idx, int32_t x1_dbu, int32_t y1_dbu, int32_t x2_dbu,
                                                                     int32_t y2_dbu) const
{
  double total_len = 0.0;
  ieda::routing::Utilization acc{};
  _impl->traverse(full_layer_idx, x1_dbu, y1_dbu, x2_dbu, y2_dbu, [&](double len_um, ieda::routing::Utilization u) {
    if (len_um == 0.0) {
      acc = u;
      return;
    }
    total_len += len_um;
    acc.same += len_um * u.same;
    acc.below += len_um * u.below;
    acc.above += len_um * u.above;
  });
  if (total_len == 0.0) {
    return acc;
  }
  const double inv_len = 1.0 / total_len;
  return {acc.same * inv_len, acc.below * inv_len, acc.above * inv_len};
}

ExactEgrSession::ExactEgrSession() : _impl(std::make_unique<Impl>())
{
}
ExactEgrSession::~ExactEgrSession() = default;
ExactEgrSession::ExactEgrSession(ExactEgrSession&&) noexcept = default;
ExactEgrSession& ExactEgrSession::operator=(ExactEgrSession&&) noexcept = default;

ExactEgrDesignSpec ExactEgrSession::extractSpecFromIdb(const ExactEgrConfig& cfg)
{
  return readDesignSpecFromIdb(cfg);
}

std::unique_ptr<ExactEgrSession> ExactEgrSession::fromIdb(const ExactEgrConfig& cfg)
{
  ExactEgrDesignSpec spec = readDesignSpecFromIdb(cfg);
  auto session = std::make_unique<ExactEgrSession>();
  session->_impl->initFromSpecImpl(spec, cfg, &spec.nets);
  return session;
}

std::unique_ptr<ExactEgrSession> ExactEgrSession::fromSpec(const ExactEgrDesignSpec& spec, const ExactEgrConfig& cfg)
{
  auto session = std::make_unique<ExactEgrSession>();
  session->_impl->initFromSpecImpl(spec, cfg);
  return session;
}

ExactEgrSummary ExactEgrSession::buildInitial(const ExactEgrBuildOptions& opts)
{
  return _impl->buildInitialImpl(opts);
}

ExactEgrApplyStats ExactEgrSession::applyChanges(const std::vector<int32_t>& remove_net_ids, const std::vector<ExactEgrNetUpdate>& upsert_nets,
                                                 const std::vector<ExactEgrCellDelta>* cell_deltas)
{
  return _impl->applyChangesImpl(remove_net_ids, upsert_nets, cell_deltas);
}

std::vector<ExactEgrNetRoute> ExactEgrSession::trialRouteNets(const std::vector<ExactEgrNetUpdate>& candidates) const
{
  return _impl->trialRouteNetsImpl(candidates);
}

ExactEgrNetRouteView ExactEgrSession::getNetRoute(int32_t net_id) const
{
  return _impl->getNetRouteImpl(net_id);
}

std::vector<int32_t> ExactEgrSession::dirtyNetIds(uint64_t since_epoch) const
{
  std::vector<int32_t> out;
  if (since_epoch < _impl->epoch_dirty_log_base_epoch) {
    for (int32_t id = 0; id < static_cast<int32_t>(_impl->metas.size()); ++id) {
      if (_impl->metas[id].dirty_epoch > since_epoch) {
        out.push_back(id);
      }
    }
    return out;
  }
  const auto& log = _impl->epoch_dirty_log;
  for (auto it = log.rbegin(); it != log.rend(); ++it) {
    if (it->first <= since_epoch) {
      break;
    }
    const int32_t id = it->second;
    if (id >= 0 && id < static_cast<int32_t>(_impl->metas.size()) && _impl->metas[id].dirty_epoch > since_epoch) {
      out.push_back(id);
    }
  }
  std::sort(out.begin(), out.end());
  out.erase(std::unique(out.begin(), out.end()), out.end());
  return out;
}

uint64_t ExactEgrSession::currentEpoch() const
{
  return _impl->epoch;
}

int32_t ExactEgrSession::numNets() const
{
  return static_cast<int32_t>(_impl->metas.size());
}

const ExactEgrGridInfo& ExactEgrSession::gridInfo() const
{
  return _impl->grid.info;
}

ExactEgrCongestionView ExactEgrSession::queryCongestion(const ExactEgrBBox* roi) const
{
  return _impl->queryCongestionImpl(roi);
}

ExactEgrUtilizationSampler ExactEgrSession::makeUtilizationSampler(int32_t exclude_net_id) const
{
  auto sampler_impl = std::make_unique<ExactEgrUtilizationSampler::Impl>();
  sampler_impl->session = _impl.get();
  sampler_impl->captured_generation = _impl->grid_generation;
  if (exclude_net_id >= 0) {
    sampler_impl->self_delta = _impl->buildSelfUsageDelta(exclude_net_id);
  }
  return ExactEgrUtilizationSampler(std::move(sampler_impl));
}

ieda::routing::Utilization ExactEgrSession::sampleSegmentUtilization(int32_t full_layer_idx, int32_t x1_dbu, int32_t y1_dbu, int32_t x2_dbu, int32_t y2_dbu,
                                                                     int32_t exclude_net_id) const
{
  return makeUtilizationSampler(exclude_net_id).sampleSegment(full_layer_idx, x1_dbu, y1_dbu, x2_dbu, y2_dbu);
}

ExactEgrRepairStats ExactEgrSession::repairLocalOverflow(const ExactEgrBBox& roi, int32_t max_nets,
                                                         std::vector<ExactEgrNetRoute>* pre_repair_routes_out)
{
  return _impl->repairLocalOverflowImpl(roi, max_nets, pre_repair_routes_out);
}

bool ExactEgrSession::verifyUsageZeroDrift(int64_t* max_abs_diff, int32_t* negative_edges) const
{
  return _impl->verifyUsageZeroDriftImpl(max_abs_diff, negative_edges);
}

std::vector<int16_t> ExactEgrSession::usageSnapshot() const
{
  return _impl->grid.usage;
}

ExactEgrNetRoute ExactEgrSession::exportNetRoute(int32_t net_id) const
{
  return _impl->exportNetRouteImpl(net_id);
}

bool ExactEgrSession::restoreNetRoutes(const std::vector<ExactEgrNetRoute>& saved_routes,
                                       const std::vector<int32_t>& remove_net_ids)
{
  return _impl->restoreNetRoutesImpl(saved_routes, remove_net_ids);
}

double ExactEgrSession::totalOverflowTracks() const
{
  return _impl->totalOverflowTracksImpl();
}

float ExactEgrSession::cellOverflowAt(int32_t x_dbu, int32_t y_dbu) const
{
  return _impl->cellOverflowAtImpl(x_dbu, y_dbu);
}

uint64_t ExactEgrSession::usageChecksum() const
{
  return _impl->usageChecksumImpl();
}

}  // namespace irt

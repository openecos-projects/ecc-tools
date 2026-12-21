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
#include "FastEgr.hpp"

#include <omp.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstring>
#include <exception>
#include <limits>
#include <numeric>
#include <stdexcept>
#include <tuple>
#include <unordered_map>

#include "FixedRouting.h"
#include "IdbOrientTransform.h"
#include "flute.h"
#include "idm.h"

namespace irt {

// ======================== FastEgrGrid ========================

FastEgrGrid::FastEgrGrid(FastEgrGridSpec spec, double pitch_x, double pitch_y) : _uniform(spec.uniform_mode && spec.nx > 0 && spec.ny > 0)
{
  auto buildAxisEdges = [&](double lo, double hi, int32_t count_hint, double pitch) {
    if (!std::isfinite(lo) || !std::isfinite(hi) || !(hi > lo) || !std::isfinite(hi - lo)) {
      throw std::invalid_argument("Invalid grid bounds");
    }
    const double step = pitch * spec.track_gcell_pitch_num;
    if (!_uniform && (!std::isfinite(pitch) || !(pitch > 0.0) || spec.track_gcell_pitch_num <= 0 || !std::isfinite(step) || !(step > 0.0))) {
      throw std::invalid_argument("Invalid grid pitch");
    }
    const double raw_count = _uniform ? static_cast<double>(count_hint) : std::ceil((hi - lo) / step);
    if (!(raw_count >= 1.0 && raw_count < INT32_MAX)) {
      throw std::invalid_argument("Invalid grid size");
    }
    int32_t count = static_cast<int32_t>(raw_count);
    if (!_uniform) {
      while (count > 1 && lo + step * (count - 1) >= hi) {
        --count;
      }
    }
    std::vector<double> edges(count + 1);
    for (int32_t i = 0; i < count; ++i) {
      edges[i] = lo + (_uniform ? (hi - lo) * i / count : step * i);
    }
    edges[count] = hi;
    for (int32_t i = 1; i <= count; ++i) {
      if (!(edges[i] > edges[i - 1])) {
        throw std::invalid_argument("Degenerate grid bin");
      }
    }
    return edges;
  };
  x_edges = buildAxisEdges(spec.xl, spec.xh, spec.nx, pitch_x);
  y_edges = buildAxisEdges(spec.yl, spec.yh, spec.ny, pitch_y);
  nx = static_cast<int32_t>(x_edges.size()) - 1;
  ny = static_cast<int32_t>(y_edges.size()) - 1;
  if (static_cast<int64_t>(nx + 1) * (ny + 1) > INT32_MAX / 2) {
    throw std::invalid_argument("Grid too large");
  }
}

namespace {

int32_t coordToBin(const std::vector<double>& edges, double value, bool uniform)
{
  if (std::isnan(value)) {
    throw std::invalid_argument("NaN grid coordinate");
  }
  if (value <= edges.front()) {
    return 0;
  }
  if (value >= edges.back()) {
    return static_cast<int32_t>(edges.size()) - 2;
  }
  if (!uniform) {
    return static_cast<int32_t>(std::upper_bound(edges.begin(), edges.end(), value) - edges.begin()) - 1;
  }
  const int32_t max_bin = static_cast<int32_t>(edges.size()) - 2;
  const int32_t idx = std::clamp(static_cast<int32_t>((value - edges.front()) / (edges.back() - edges.front()) * (edges.size() - 1)), 0, max_bin);
  return std::clamp(idx + (value >= edges[idx + 1]) - (value < edges[idx]), 0, max_bin);
}

using Rect = FastEgrStaticObsRect;

void padForClearance(Rect& rect, const FastEgrStaticLayerSpec& layer)
{
  const double along = layer.spacing * 0.5;
  const double across = layer.min_width > 0 ? layer.spacing + 0.5 * layer.min_width : along;
  const double dx = layer.horizontal ? along : across;
  const double dy = layer.horizontal ? across : along;
  rect.xl -= dx;
  rect.xh += dx;
  rect.yl -= dy;
  rect.yh += dy;
}

struct SweepEvent
{
  double x;
  double y1;
  double y2;
  int32_t delta;
};

// Coordinate-compressed Y intervals. Counts cover a whole subtree; lengths measure their union.
struct IntervalCoverage
{
  const std::vector<double>& y;
  std::vector<int32_t> count;
  std::vector<double> length;

  explicit IntervalCoverage(const std::vector<double>& coords) : y(coords), count(4 * y.size()), length(count.size()) {}

  void update(int32_t node, int32_t l, int32_t r, int32_t a, int32_t b, int32_t delta)
  {
    if (a <= l && r <= b) {
      count[node] += delta;
    } else {
      const int32_t mid = (l + r) / 2;
      if (a < mid) {
        update(2 * node, l, mid, a, b, delta);
      }
      if (b > mid) {
        update(2 * node + 1, mid, r, a, b, delta);
      }
    }
    if (count[node] > 0) {
      length[node] = y[r] - y[l];
    } else if (r - l == 1) {
      length[node] = 0.0;
    } else {
      length[node] = length[node * 2] + length[node * 2 + 1];
    }
  }
};

constexpr uint8_t kClippedMacro = 1;
constexpr uint8_t kClippedCrossesLo = 2;
constexpr uint8_t kClippedCrossesHi = 4;

struct ClippedObs
{
  double xl = 0.0;
  double yl = 0.0;
  double xh = 0.0;
  double yh = 0.0;
  uint8_t flags = 0;
};

template <class Box>
double unionArea(const std::vector<Box>& rects)
{
  if (rects.empty()) {
    return 0.0;
  }
  if (rects.size() == 1) {
    const Box& rect = rects.front();
    return (rect.xh - rect.xl) * (rect.yh - rect.yl);
  }
  std::vector<SweepEvent> events;
  std::vector<double> ys;
  events.reserve(rects.size() * 2);
  ys.reserve(rects.size() * 2);
  for (const Box& rect : rects) {
    events.push_back({rect.xl, rect.yl, rect.yh, 1});
    events.push_back({rect.xh, rect.yl, rect.yh, -1});
    ys.push_back(rect.yl);
    ys.push_back(rect.yh);
  }
  std::sort(ys.begin(), ys.end());
  ys.erase(std::unique(ys.begin(), ys.end()), ys.end());
  std::sort(events.begin(), events.end(), [](const SweepEvent& a, const SweepEvent& b) { return a.x < b.x; });
  IntervalCoverage tree(ys);
  double total_area = 0.0;
  double prev_x = events.front().x;
  for (const SweepEvent& event : events) {
    total_area += (event.x - prev_x) * tree.length[1];
    prev_x = event.x;
    const int32_t y1_idx = static_cast<int32_t>(std::lower_bound(ys.begin(), ys.end(), event.y1) - ys.begin());
    const int32_t y2_idx = static_cast<int32_t>(std::lower_bound(ys.begin(), ys.end(), event.y2) - ys.begin());
    tree.update(1, 0, static_cast<int32_t>(ys.size()) - 1, y1_idx, y2_idx, event.delta);
  }
  return total_area;
}

double unionMacroSpan(const std::vector<ClippedObs>& rects, bool horizontal)
{
  std::vector<std::pair<double, double>> intervals;
  for (const ClippedObs& rect : rects) {
    if ((rect.flags & kClippedMacro) != 0) {
      intervals.emplace_back(horizontal ? rect.yl : rect.xl, horizontal ? rect.yh : rect.xh);
    }
  }
  std::sort(intervals.begin(), intervals.end());
  double curr_end = -std::numeric_limits<double>::infinity();
  double total_length = 0.0;
  for (const auto& [lo, hi] : intervals) {
    total_length += std::max(0.0, hi - std::max(lo, curr_end));
    curr_end = std::max(curr_end, hi);
  }
  return total_length;
}

// Count preferred-direction track centers in [bin_lo, bin_hi) (or [bin_lo, bin_hi]
// for the top/rightmost bin) that are not strictly inside any padded hard-macro span.
int64_t countUnblockedMacroTracks(const std::vector<ClippedObs>& rects, bool horizontal, double bin_lo, double bin_hi, bool is_last_bin, double origin,
                                  double pitch)
{
  const double eps = 1e-9 * pitch;
  const int64_t k_min = static_cast<int64_t>(std::ceil((bin_lo - origin - eps) / pitch));
  const int64_t k_max
      = is_last_bin ? static_cast<int64_t>(std::floor((bin_hi - origin + eps) / pitch)) : static_cast<int64_t>(std::ceil((bin_hi - origin - eps) / pitch)) - 1;
  if (k_min > k_max) {
    return 0;
  }
  std::vector<std::pair<int64_t, int64_t>> blocked_ranges;
  for (const ClippedObs& rect : rects) {
    if ((rect.flags & kClippedMacro) == 0) {
      continue;
    }
    const double lo = horizontal ? rect.yl : rect.xl;
    const double hi = horizontal ? rect.yh : rect.xh;
    const int64_t b_lo = (rect.flags & kClippedCrossesLo) != 0 ? k_min : std::max(k_min, static_cast<int64_t>(std::floor((lo - origin + eps) / pitch)) + 1);
    const int64_t b_hi = (rect.flags & kClippedCrossesHi) != 0 ? k_max : std::min(k_max, static_cast<int64_t>(std::ceil((hi - origin - eps) / pitch)) - 1);
    if (b_lo <= b_hi) {
      blocked_ranges.emplace_back(b_lo, b_hi);
    }
  }
  if (blocked_ranges.empty()) {
    return k_max - k_min + 1;
  }
  std::sort(blocked_ranges.begin(), blocked_ranges.end());
  int64_t blocked = 0;
  int64_t cur_end = k_min - 1;
  for (const auto& [lo_k, hi_k] : blocked_ranges) {
    const int64_t s = std::max(lo_k, cur_end + 1);
    if (hi_k >= s) {
      blocked += hi_k - s + 1;
      cur_end = hi_k;
    }
  }
  return (k_max - k_min + 1) - blocked;
}

// FLUTE takes integer coordinates. Map distinct floating-point pin coordinates to
// ordered integers, then recover Steiner coordinates on the original Hanan grid.
struct FluteAxisCodec
{
  std::vector<float> positions;
  std::vector<int32_t> codes;

  void sortUnique()
  {
    std::sort(positions.begin(), positions.end());
    positions.erase(std::unique(positions.begin(), positions.end()), positions.end());
  }

  void encode(double scale)
  {
    codes.clear();
    for (float value : positions) {
      const int32_t encoded = static_cast<int32_t>(std::lround((static_cast<double>(value) - positions.front()) * scale));
      codes.push_back(codes.empty() ? encoded : std::max(codes.back() + 1, encoded));
    }
  }

  int32_t code(float value) const { return codes[std::lower_bound(positions.begin(), positions.end(), value) - positions.begin()]; }

  float value(int32_t encoded) const { return positions[std::lower_bound(codes.begin(), codes.end(), encoded) - codes.begin()]; }
};

constexpr int32_t kFastEgrFluteMaxDegree = 100;

struct L1MstScratch
{
  struct CandidateEdge
  {
    int32_t u = 0;
    int32_t v = 0;
    double weight = 0.0;
  };
  struct BitNode
  {
    double best_val = std::numeric_limits<double>::infinity();
    int32_t idx = -1;
  };
  std::vector<CandidateEdge> candidates;
  std::vector<int32_t> order;
  std::vector<double> tx;
  std::vector<double> ty;
  std::vector<double> comp_y;
  std::vector<int32_t> y_rank;
  std::vector<BitNode> bit;
  std::vector<int32_t> parent;
  std::vector<uint8_t> rank;
  std::vector<std::pair<int32_t, int32_t>> edges;
};

// Build an exact L1 MST in O(K log K) via four planar octant sweeps and Kruskal.
void buildExactL1Mst2D(const std::vector<std::tuple<float, float, int32_t>>& points, L1MstScratch& scratch)
{
  scratch.edges.clear();
  const int32_t k = static_cast<int32_t>(points.size());
  if (k <= 1) {
    return;
  }
  if (k == 2) {
    scratch.edges.emplace_back(0, 1);
    return;
  }

  scratch.candidates.clear();
  scratch.candidates.reserve(static_cast<size_t>(k) * 4);
  scratch.order.resize(static_cast<size_t>(k));
  scratch.tx.resize(static_cast<size_t>(k));
  scratch.ty.resize(static_cast<size_t>(k));
  scratch.y_rank.resize(static_cast<size_t>(k));

  for (int32_t rot = 0; rot < 4; ++rot) {
    scratch.comp_y.resize(static_cast<size_t>(k));
    for (int32_t i = 0; i < k; ++i) {
      const double x = static_cast<double>(std::get<0>(points[i]));
      const double y = static_cast<double>(std::get<1>(points[i]));
      switch (rot) {
        case 0:
          scratch.tx[i] = x;
          scratch.ty[i] = y;
          break;
        case 1:
          scratch.tx[i] = y;
          scratch.ty[i] = x;
          break;
        case 2:
          scratch.tx[i] = -x;
          scratch.ty[i] = y;
          break;
        default:
          scratch.tx[i] = y;
          scratch.ty[i] = -x;
          break;
      }
      scratch.comp_y[i] = scratch.ty[i];
      scratch.order[i] = i;
    }
    std::sort(scratch.comp_y.begin(), scratch.comp_y.end());
    scratch.comp_y.erase(std::unique(scratch.comp_y.begin(), scratch.comp_y.end()), scratch.comp_y.end());
    const int32_t m = static_cast<int32_t>(scratch.comp_y.size());
    for (int32_t i = 0; i < k; ++i) {
      scratch.y_rank[i] = static_cast<int32_t>(std::lower_bound(scratch.comp_y.begin(), scratch.comp_y.end(), scratch.ty[i]) - scratch.comp_y.begin()) + 1;
    }

    std::sort(scratch.order.begin(), scratch.order.end(), [&](int32_t a, int32_t b) {
      const double da = scratch.tx[a] - scratch.ty[a];
      const double db = scratch.tx[b] - scratch.ty[b];
      if (da != db) {
        return da > db;
      }
      if (scratch.ty[a] != scratch.ty[b]) {
        return scratch.ty[a] > scratch.ty[b];
      }
      return a > b;
    });

    scratch.bit.assign(static_cast<size_t>(m) + 1, L1MstScratch::BitNode{});
    for (int32_t idx : scratch.order) {
      const int32_t rev_r = m - scratch.y_rank[idx] + 1;
      double best_val = std::numeric_limits<double>::infinity();
      int32_t best_j = -1;
      for (int32_t p = rev_r; p > 0; p -= (p & -p)) {
        const auto& node = scratch.bit[p];
        if (node.idx >= 0 && (node.best_val < best_val || (node.best_val == best_val && node.idx < best_j))) {
          best_val = node.best_val;
          best_j = node.idx;
        }
      }
      if (best_j >= 0) {
        const int32_t u = std::min(idx, best_j);
        const int32_t v = std::max(idx, best_j);
        const double w = std::abs(static_cast<double>(std::get<0>(points[u])) - static_cast<double>(std::get<0>(points[v])))
                         + std::abs(static_cast<double>(std::get<1>(points[u])) - static_cast<double>(std::get<1>(points[v])));
        scratch.candidates.push_back({u, v, w});
      }
      const double sum_val = scratch.tx[idx] + scratch.ty[idx];
      for (int32_t p = rev_r; p <= m; p += (p & -p)) {
        auto& node = scratch.bit[p];
        if (node.idx < 0 || sum_val < node.best_val || (sum_val == node.best_val && idx < node.idx)) {
          node.best_val = sum_val;
          node.idx = idx;
        }
      }
    }
  }

  std::sort(scratch.candidates.begin(), scratch.candidates.end(), [](const L1MstScratch::CandidateEdge& a, const L1MstScratch::CandidateEdge& b) {
    if (a.weight != b.weight) {
      return a.weight < b.weight;
    }
    if (a.u != b.u) {
      return a.u < b.u;
    }
    return a.v < b.v;
  });

  scratch.parent.resize(static_cast<size_t>(k));
  scratch.rank.assign(static_cast<size_t>(k), 0);
  for (int32_t i = 0; i < k; ++i) {
    scratch.parent[i] = i;
  }
  auto findRoot = [&](int32_t x) {
    while (scratch.parent[x] != x) {
      scratch.parent[x] = scratch.parent[scratch.parent[x]];
      x = scratch.parent[x];
    }
    return x;
  };

  scratch.edges.reserve(static_cast<size_t>(k - 1));
  for (const auto& edge : scratch.candidates) {
    int32_t ru = findRoot(edge.u);
    int32_t rv = findRoot(edge.v);
    if (ru == rv) {
      continue;
    }
    if (scratch.rank[ru] < scratch.rank[rv]) {
      std::swap(ru, rv);
    }
    scratch.parent[rv] = ru;
    if (scratch.rank[ru] == scratch.rank[rv]) {
      ++scratch.rank[ru];
    }
    scratch.edges.emplace_back(edge.u, edge.v);
    if (static_cast<int32_t>(scratch.edges.size()) == k - 1) {
      break;
    }
  }
}

void buildFluteTrees(FastEgrResult& result, const int32_t* offsets, const int32_t* pin_ids, int32_t num_nets, const std::vector<uint8_t>& ignored_nets,
                     int32_t accuracy, int32_t num_threads)
{
  num_threads = std::max(1, num_threads);
  Flute::LutLease lease;
  if (num_nets <= 0) {
    return;
  }
  const int32_t num_blocks = static_cast<int32_t>(std::min<int64_t>(num_nets, 4LL * num_threads));
  struct BlockChunk
  {
    std::vector<float> steiner_x;
    std::vector<float> steiner_y;
    std::vector<int32_t> edge_from;
    std::vector<int32_t> edge_to;
    std::vector<int32_t> edge_net_id;
  };
  std::vector<BlockChunk> chunks(num_blocks);
  std::exception_ptr failure;
  const float* base_x = result.steiner_x.data();
  const float* base_y = result.steiner_y.data();
#pragma omp parallel num_threads(num_threads)
  {
    using Vertex = std::tuple<float, float, int32_t>;
    std::vector<Vertex> points;
    FluteAxisCodec axis_x;
    FluteAxisCodec axis_y;
    std::vector<int32_t> xs;
    std::vector<int32_t> ys;
    std::vector<int32_t> vertex_ids;
    L1MstScratch mst_scratch;
    points.reserve(32);
    axis_x.positions.reserve(32);
    axis_y.positions.reserve(32);
    xs.reserve(32);
    ys.reserve(32);
    vertex_ids.reserve(64);
#pragma omp for schedule(dynamic, 1)
    for (int32_t block_id = 0; block_id < num_blocks; ++block_id) {
      try {
        BlockChunk& chunk = chunks[block_id];
        const int32_t net_begin = static_cast<int32_t>(static_cast<int64_t>(num_nets) * block_id / num_blocks);
        const int32_t net_end = static_cast<int32_t>(static_cast<int64_t>(num_nets) * (block_id + 1) / num_blocks);
        const int32_t est_nets = net_end - net_begin;
        chunk.edge_from.reserve(static_cast<size_t>(est_nets) * 2);
        chunk.edge_to.reserve(static_cast<size_t>(est_nets) * 2);
        chunk.edge_net_id.reserve(static_cast<size_t>(est_nets) * 2);
        chunk.steiner_x.reserve(est_nets / 2);
        chunk.steiner_y.reserve(est_nets / 2);

        auto addVertex = [&](float x, float y) {
          if (chunk.steiner_x.size() >= INT32_MAX) {
            throw std::length_error("Too many Steiner vertices");
          }
          chunk.steiner_x.push_back(x);
          chunk.steiner_y.push_back(y);
          return -static_cast<int32_t>(chunk.steiner_x.size());
        };

        for (int32_t net_idx = net_begin; net_idx < net_end; ++net_idx) {
          const int32_t first = offsets[net_idx];
          const int32_t last = offsets[net_idx + 1];
          const int32_t deg = last - first;
          if (deg < 2 || (!ignored_nets.empty() && ignored_nets[net_idx])) {
            continue;
          }
          auto addEdge = [&](int32_t u, int32_t v) {
            if (u != v) {
              chunk.edge_from.push_back(u);
              chunk.edge_to.push_back(v);
              chunk.edge_net_id.push_back(net_idx);
            }
          };

          // 3-pin Steiner point: median coordinates with y-ordered branches.
          auto emitThreePin = [&](const Vertex& a, const Vertex& b, const Vertex& c) {
            const Vertex* p[3] = {&a, &b, &c};
            const Vertex* by_y[3];
            for (int32_t i = 0; i < 2; ++i) {
              int32_t min_idx = i;
              float min_y = std::get<1>(*p[i]);
              for (int32_t j = i + 1; j < 3; ++j) {
                if (min_y > std::get<1>(*p[j])) {
                  min_y = std::get<1>(*p[j]);
                  min_idx = j;
                }
              }
              by_y[i] = p[min_idx];
              p[min_idx] = p[i];
            }
            by_y[2] = p[2];
            const float mx = std::get<0>(b);
            const float my = std::get<1>(*by_y[1]);
            int32_t mid_id = -1;
            bool matched_pin = false;
            for (int32_t k = 0; k < 3; ++k) {
              if (std::get<0>(*by_y[k]) == mx && std::get<1>(*by_y[k]) == my) {
                mid_id = std::get<2>(*by_y[k]);
                matched_pin = true;
                break;
              }
            }
            if (!matched_pin) {
              mid_id = addVertex(mx, my);
            }
            for (int32_t k = 0; k < 3; ++k) {
              const int32_t pid = std::get<2>(*by_y[k]);
              if (pid != mid_id) {
                addEdge(pid, mid_id);
              }
            }
          };

          if (deg == 2) {
            const int32_t p0 = pin_ids ? pin_ids[first] : first;
            const int32_t p1 = pin_ids ? pin_ids[first + 1] : first + 1;
            const float x0 = base_x[p0];
            const float y0 = base_y[p0];
            const float x1 = base_x[p1];
            const float y1 = base_y[p1];
            if (x0 != x1 || y0 != y1) {
              if (std::tie(x0, y0, p0) < std::tie(x1, y1, p1)) {
                addEdge(p0, p1);
              } else {
                addEdge(p1, p0);
              }
            }
            continue;
          }

          if (deg == 3) {
            const int32_t i0 = pin_ids ? pin_ids[first] : first;
            const int32_t i1 = pin_ids ? pin_ids[first + 1] : first + 1;
            const int32_t i2 = pin_ids ? pin_ids[first + 2] : first + 2;
            Vertex v0{base_x[i0], base_y[i0], i0};
            Vertex v1{base_x[i1], base_y[i1], i1};
            Vertex v2{base_x[i2], base_y[i2], i2};
            if (v1 < v0) {
              std::swap(v0, v1);
            }
            if (v2 < v1) {
              std::swap(v1, v2);
              if (v1 < v0) {
                std::swap(v0, v1);
              }
            }
            Vertex uniq[3];
            int32_t n_uniq = 0;
            uniq[n_uniq++] = v0;
            if (std::get<0>(v1) != std::get<0>(uniq[n_uniq - 1]) || std::get<1>(v1) != std::get<1>(uniq[n_uniq - 1])) {
              uniq[n_uniq++] = v1;
            }
            if (std::get<0>(v2) != std::get<0>(uniq[n_uniq - 1]) || std::get<1>(v2) != std::get<1>(uniq[n_uniq - 1])) {
              uniq[n_uniq++] = v2;
            }
            if (n_uniq == 2) {
              addEdge(std::get<2>(uniq[0]), std::get<2>(uniq[1]));
            } else if (n_uniq == 3) {
              emitThreePin(uniq[0], uniq[1], uniq[2]);
            }
            continue;
          }

          points.clear();
          for (int32_t i = first; i < last; ++i) {
            const int32_t pin_idx = pin_ids ? pin_ids[i] : i;
            points.emplace_back(base_x[pin_idx], base_y[pin_idx], pin_idx);
          }
          std::sort(points.begin(), points.end());
          points.erase(std::unique(points.begin(), points.end(),
                                   [](const Vertex& a, const Vertex& b) { return std::get<0>(a) == std::get<0>(b) && std::get<1>(a) == std::get<1>(b); }),
                       points.end());
          if (points.size() < 2) {
            continue;
          }
          if (points.size() == 2) {
            addEdge(std::get<2>(points[0]), std::get<2>(points[1]));
            continue;
          }
          if (points.size() == 3) {
            emitThreePin(points[0], points[1], points[2]);
            continue;
          }
          if (static_cast<int32_t>(points.size()) > kFastEgrFluteMaxDegree) {
            buildExactL1Mst2D(points, mst_scratch);
            for (const auto& [u, v] : mst_scratch.edges) {
              addEdge(std::get<2>(points[u]), std::get<2>(points[v]));
            }
            continue;
          }
          axis_x.positions.clear();
          axis_y.positions.clear();
          for (const auto& [px, py, pin_idx] : points) {
            axis_x.positions.push_back(px);
            axis_y.positions.push_back(py);
          }
          axis_x.sortUnique();
          axis_y.sortUnique();
          double extent = std::max(static_cast<double>(axis_x.positions.back()) - axis_x.positions.front(),
                                   static_cast<double>(axis_y.positions.back()) - axis_y.positions.front());
          extent = std::max(extent, 1e-9);
          const double scale = std::min(1024.0, std::numeric_limits<int32_t>::max() / (16.0 * static_cast<double>(points.size()) * extent));
          axis_x.encode(scale);
          axis_y.encode(scale);
          xs.clear();
          ys.clear();
          for (const auto& [px, py, pin_idx] : points) {
            xs.push_back(axis_x.code(px));
            ys.push_back(axis_y.code(py));
          }
          struct TreeOwner
          {
            Flute::Tree tree;
            ~TreeOwner() { Flute::free_tree(tree); }
          } owner{Flute::flute(static_cast<int32_t>(xs.size()), xs.data(), ys.data(), accuracy)};
          const Flute::Tree tree = owner.tree;
          vertex_ids.resize(2 * tree.deg - 2);
          for (size_t i = 0; i < vertex_ids.size(); ++i) {
            const float px = axis_x.value(tree.branch[i].x);
            const float py = axis_y.value(tree.branch[i].y);
            auto it = std::lower_bound(points.begin(), points.end(), Vertex{px, py, INT32_MIN});
            if (it != points.end() && std::get<0>(*it) == px && std::get<1>(*it) == py) {
              vertex_ids[i] = std::get<2>(*it);
            } else {
              vertex_ids[i] = addVertex(px, py);
              points.insert(it, {px, py, vertex_ids[i]});
            }
          }
          for (size_t i = 0; i < vertex_ids.size(); ++i) {
            const auto b = tree.branch[i];
            const auto v = tree.branch[b.n];
            if (b.x != v.x || b.y != v.y) {
              addEdge(vertex_ids[i], vertex_ids[b.n]);
            }
          }
        }
      } catch (...) {
#pragma omp critical
        {
          if (!failure) {
            failure = std::current_exception();
          }
        }
      }
    }
  }
  if (failure) {
    std::rethrow_exception(failure);
  }
  const size_t base_vertices = result.steiner_x.size();
  std::vector<size_t> vertex_offsets(size_t(num_blocks) + 1, base_vertices);
  std::vector<size_t> edge_offsets(size_t(num_blocks) + 1, 0);
  for (int32_t b = 0; b < num_blocks; ++b) {
    vertex_offsets[b + 1] = vertex_offsets[b] + chunks[b].steiner_x.size();
    edge_offsets[b + 1] = edge_offsets[b] + chunks[b].edge_from.size();
  }
  const size_t total_vertices = vertex_offsets.back();
  const size_t total_edges = edge_offsets.back();
  if (total_vertices > INT32_MAX || total_edges > INT32_MAX) {
    throw std::length_error("FastEGR topology exceeds 32-bit indices");
  }
  result.steiner_x.resize(total_vertices);
  result.steiner_y.resize(total_vertices);
  result.edge_from.resize(total_edges);
  result.edge_to.resize(total_edges);
  result.edge_net_id.resize(total_edges);
#pragma omp parallel for num_threads(num_threads)
  for (int32_t b = 0; b < num_blocks; ++b) {
    BlockChunk& chunk = chunks[b];
    const int32_t v_base = static_cast<int32_t>(vertex_offsets[b]);
    const size_t e_base = edge_offsets[b];
    const size_t n_edges = chunk.edge_from.size();
    const size_t n_verts = chunk.steiner_x.size();
    if (n_verts > 0) {
      std::copy_n(chunk.steiner_x.data(), n_verts, result.steiner_x.data() + v_base);
      std::copy_n(chunk.steiner_y.data(), n_verts, result.steiner_y.data() + v_base);
    }
    if (n_edges > 0) {
      int32_t* dst_from = result.edge_from.data() + e_base;
      int32_t* dst_to = result.edge_to.data() + e_base;
      const int32_t* src_from = chunk.edge_from.data();
      const int32_t* src_to = chunk.edge_to.data();
      for (size_t i = 0; i < n_edges; ++i) {
        dst_from[i] = src_from[i] < 0 ? v_base - 1 - src_from[i] : src_from[i];
        dst_to[i] = src_to[i] < 0 ? v_base - 1 - src_to[i] : src_to[i];
      }
      std::copy_n(chunk.edge_net_id.data(), n_edges, result.edge_net_id.data() + e_base);
    }
    chunk = BlockChunk{};
  }
}

}  // namespace

int32_t FastEgrGrid::xToBin(double x) const
{
  return coordToBin(x_edges, x, _uniform);
}

int32_t FastEgrGrid::yToBin(double y) const
{
  return coordToBin(y_edges, y, _uniform);
}

FastEgrSpan FastEgrGrid::span(bool horizontal, double a, double b, int32_t line) const
{
  const auto& axis = horizontal ? x_edges : y_edges;
  return span(horizontal, a, b, line, coordToBin(axis, a, _uniform), coordToBin(axis, b, _uniform));
}

FastEgrSpan FastEgrGrid::span(bool horizontal, double a, double b, int32_t line, int32_t bin_a, int32_t bin_b) const
{
  const auto& edges = horizontal ? x_edges : y_edges;
  const double lo = std::clamp(std::min(a, b), edges.front(), edges.back());
  const double hi = std::clamp(std::max(a, b), edges.front(), edges.back());
  const int32_t left_bin = std::min(bin_a, bin_b);
  const int32_t right_bin = std::max(bin_a, bin_b);
  const int32_t stride = horizontal ? ny : 1;
  const int32_t start = horizontal ? line : line * ny;
  return {
      start + left_bin * stride,
      start + right_bin * stride,
      stride,
      (std::min(hi, edges[left_bin + 1]) - lo) / (edges[left_bin + 1] - edges[left_bin]),
      (hi - edges[right_bin]) / (edges[right_bin + 1] - edges[right_bin]),
  };
}

// ======================== FastEgrSupplyBuilder & IDB ========================

FastEgrSupply FastEgrSupplyBuilder::buildFromSynthetic(const FastEgrGrid& grid, const std::vector<FastEgrStaticLayerSpec>& layers,
                                                       const std::vector<FastEgrStaticObsRect>& obstacles, int32_t num_threads)
{
  num_threads = std::max(1, num_threads);
  FastEgrSupply supply;
  const int32_t num_bins = grid.nx * grid.ny;
  for (auto* arr : {&supply.raw_capacity_h, &supply.raw_capacity_v, &supply.fix_usage_h, &supply.fix_usage_v}) {
    arr->resize(num_bins);
  }
  supply.macro_block_h.resize(num_bins);
  supply.macro_block_v.resize(num_bins);
  supply.layers.resize(layers.size());
  supply.bottom_layer_pitch = layers.empty() ? 0.0 : layers.front().pitch;
  supply.bottom_layer_horizontal = !layers.empty() && layers.front().horizontal;

  std::vector<double> free_h(num_bins);
  std::vector<double> free_v(num_bins);
  std::vector<std::vector<const Rect*>> by_layer(layers.size());
  for (const Rect& rect : obstacles) {
    if (!std::isfinite(rect.xl) || !std::isfinite(rect.yl) || !std::isfinite(rect.xh) || !std::isfinite(rect.yh)) {
      throw std::invalid_argument("Nonfinite obstacle rectangle");
    }
    by_layer.at(rect.layer).push_back(&rect);
  }
  for (size_t layer_idx = 0; layer_idx < layers.size(); ++layer_idx) {
    const auto [horizontal, pitch, spacing, min_width, track_origin, has_track_origin] = layers[layer_idx];
    if (!std::isfinite(pitch) || !(pitch > 0.0) || !std::isfinite(spacing) || !(spacing >= 0.0) || !std::isfinite(min_width) || !(min_width >= 0.0)
        || (has_track_origin && !std::isfinite(track_origin))) {
      throw std::invalid_argument("Invalid layer pitch/spacing");
    }
    auto& layer_supply = supply.layers[layer_idx];
    layer_supply.spec = layers[layer_idx];
    layer_supply.raw_cap.resize(num_bins);
    layer_supply.fix_usage.resize(num_bins);
    std::vector<std::vector<ClippedObs>> clipped(num_bins);
    for (const Rect* ptr : by_layer[layer_idx]) {
      Rect rect = *ptr;
      if (!(rect.xl < rect.xh && rect.yl < rect.yh)) {
        continue;
      }
      padForClearance(rect, layers[layer_idx]);
      if (rect.xh <= grid.x_edges.front() || rect.xl >= grid.x_edges.back() || rect.yh <= grid.y_edges.front() || rect.yl >= grid.y_edges.back()) {
        continue;
      }
      for (int32_t x = grid.xToBin(rect.xl); x <= grid.xToBin(rect.xh); ++x) {
        for (int32_t y = grid.yToBin(rect.yl); y <= grid.yToBin(rect.yh); ++y) {
          const double xl = std::max(grid.x_edges[x], rect.xl);
          const double yl = std::max(grid.y_edges[y], rect.yl);
          const double xh = std::min(grid.x_edges[x + 1], rect.xh);
          const double yh = std::min(grid.y_edges[y + 1], rect.yh);
          if (xl < xh && yl < yh) {
            uint8_t flags = rect.is_hard_macro ? kClippedMacro : 0;
            if (rect.is_hard_macro) {
              const bool crosses_lo = horizontal ? (rect.yl < grid.y_edges[y]) : (rect.xl < grid.x_edges[x]);
              const bool crosses_hi = horizontal ? (rect.yh > grid.y_edges[y + 1]) : (rect.xh > grid.x_edges[x + 1]);
              if (crosses_lo) {
                flags |= kClippedCrossesLo;
              }
              if (crosses_hi) {
                flags |= kClippedCrossesHi;
              }
            }
            clipped[x * grid.ny + y].push_back({xl, yl, xh, yh, flags});
          }
        }
      }
    }
    std::exception_ptr failure;
#pragma omp parallel for num_threads(num_threads)
    for (int32_t bin_idx = 0; bin_idx < num_bins; ++bin_idx) {
      try {
        const int32_t x = bin_idx / grid.ny;
        const int32_t y = bin_idx % grid.ny;
        const double width = grid.x_edges[x + 1] - grid.x_edges[x];
        const double height = grid.y_edges[y + 1] - grid.y_edges[y];
        const double perp = horizontal ? height : width;
        const double cap = perp / pitch;
        const double area_blocked = std::clamp(unionArea(clipped[bin_idx]) / (width * height), 0.0, 1.0);
        const double macro = std::clamp(unionMacroSpan(clipped[bin_idx], horizontal) / perp, 0.0, 1.0);
        const double through_blocked = std::clamp(std::max(macro, area_blocked), 0.0, 1.0);
        double layer_free = (1.0 - through_blocked) * cap;
        if (has_track_origin && macro > 0.0) {
          const int64_t free_tracks = countUnblockedMacroTracks(clipped[bin_idx], horizontal, horizontal ? grid.y_edges[y] : grid.x_edges[x],
                                                                horizontal ? grid.y_edges[y + 1] : grid.x_edges[x + 1],
                                                                horizontal ? (y + 1 == grid.ny) : (x + 1 == grid.nx), track_origin, pitch);
          layer_free = std::min(layer_free, static_cast<double>(free_tracks));
        }
        layer_supply.raw_cap[bin_idx] = cap;
        layer_supply.fix_usage[bin_idx] = cap * area_blocked;
        (horizontal ? supply.raw_capacity_h : supply.raw_capacity_v)[bin_idx] += cap;
        (horizontal ? supply.fix_usage_h : supply.fix_usage_v)[bin_idx] += cap * area_blocked;
        (horizontal ? free_h : free_v)[bin_idx] += layer_free;
        (horizontal ? supply.macro_block_h : supply.macro_block_v)[bin_idx] |= static_cast<uint8_t>(macro > 0.0);
      } catch (...) {
#pragma omp critical
        {
          if (!failure) {
            failure = std::current_exception();
          }
        }
      }
    }
    if (failure) {
      std::rethrow_exception(failure);
    }
  }
  for (int32_t bin_idx = 0; bin_idx < num_bins; ++bin_idx) {
    supply.fix_usage_h[bin_idx] = std::min(supply.fix_usage_h[bin_idx], supply.raw_capacity_h[bin_idx]);
    supply.fix_usage_v[bin_idx] = std::min(supply.fix_usage_v[bin_idx], supply.raw_capacity_v[bin_idx]);
    supply.macro_block_h[bin_idx] &= static_cast<uint8_t>(free_h[bin_idx] < 0.5);
    supply.macro_block_v[bin_idx] &= static_cast<uint8_t>(free_v[bin_idx] < 0.5);
  }
  return supply;
}

void FastEgrSupplyBuilder::readIdb(FastEgrInitConfig& config, std::vector<FastEgrStaticLayerSpec>& layers, std::vector<FastEgrStaticObsRect>& rects,
                                   FastEgrNetlist& netlist)
{
  // IDB may lazily populate shared pin, via and obstruction geometry.
  static std::mutex idb_mutex;
  std::lock_guard lock(idb_mutex);
  auto* layout = dmInst->get_idb_layout();
  auto* design = dmInst->get_idb_design();
  if (layout == nullptr || design == nullptr) {
    throw std::invalid_argument("FastEGR requires a loaded LEF and DEF");
  }
  FastEgrGridSpec& grid = config.grid_spec;
  auto* die = layout->get_die();
  if (!grid.uniform_mode || grid.nx <= 0 || grid.ny <= 0 || (grid.xh == grid.xl && grid.yh == grid.yl)) {
    if (die == nullptr) {
      throw std::invalid_argument("FastEGR requires die bounds for this grid");
    }
    grid.xl = die->get_llx();
    grid.yl = die->get_lly();
    grid.xh = die->get_urx();
    grid.yh = die->get_ury();
  }
  std::vector<idb::IdbLayerRouting*> routing_layers;
  if (layout->get_layers() == nullptr) {
    throw std::invalid_argument("FastEGR requires routing layers");
  }
  for (auto* layer : layout->get_layers()->get_layers()) {
    if (layer != nullptr && layer->is_routing()) {
      routing_layers.push_back(static_cast<idb::IdbLayerRouting*>(layer));
    }
  }
  if (routing_layers.empty()) {
    throw std::invalid_argument("FastEGR found zero routing layers");
  }
  std::stable_sort(routing_layers.begin(), routing_layers.end(),
                   [](idb::IdbLayerRouting* a, idb::IdbLayerRouting* b) { return a->get_order() < b->get_order(); });
  auto findLayerIndex = [&](const std::string& name, int32_t fallback) {
    if (name.empty()) {
      return fallback;
    }
    for (int32_t i = 0; i < static_cast<int32_t>(routing_layers.size()); ++i) {
      if (routing_layers[i]->get_name() == name) {
        return i;
      }
    }
    throw std::invalid_argument("Unknown FastEGR routing layer " + name);
  };
  const int32_t bottom_idx = findLayerIndex(config.bottom_routing_layer, config.skip_bottom_layer && routing_layers.size() >= 2 ? 1 : 0);
  const int32_t top_idx = findLayerIndex(config.top_routing_layer, static_cast<int32_t>(routing_layers.size()) - 1);
  if (bottom_idx > top_idx) {
    throw std::invalid_argument("Empty active routing layer range");
  }
  config.bottom_routing_layer = routing_layers[bottom_idx]->get_name();
  config.top_routing_layer = routing_layers[top_idx]->get_name();

  std::unordered_map<idb::IdbLayer*, int32_t> layer_id_map;
  for (int32_t i = bottom_idx; i <= top_idx; ++i) {
    auto* layer = routing_layers[i];
    const bool horizontal = layer->is_horizontal();
    double pitch = layer->get_pitch_prefer();
    double spacing = 0.0;
    auto table = layer->get_spacing_table();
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
    } else if (layer->get_spacing_list() != nullptr) {
      spacing = layer->get_spacing_list()->get_spacing(layer->get_min_width());
    }
    if (pitch <= 0.0) {
      pitch = horizontal ? layer->get_pitch_y() : layer->get_pitch_x();
    }
    if (pitch <= 0.0) {
      pitch = horizontal ? layer->get_pitch_x() : layer->get_pitch_y();
    }
    if (pitch <= 0.0) {
      pitch = std::max(1.0, layer->get_min_width() + spacing);
    }
    double track_origin = 0.0;
    bool has_track_origin = false;
    int32_t prefer_grid_count = 0;
    idb::IdbTrackGrid* prefer_grid = nullptr;
    const auto prefer_dir = horizontal ? idb::IdbTrackDirection::kDirectionY : idb::IdbTrackDirection::kDirectionX;
    for (auto* tg : layer->get_track_grid_list()) {
      if (tg != nullptr && tg->get_track() != nullptr && tg->get_track()->get_direction() == prefer_dir) {
        ++prefer_grid_count;
        prefer_grid = tg;
      }
    }
    if (prefer_grid_count == 1 && prefer_grid != nullptr) {
      const double grid_pitch = prefer_grid->get_track()->get_pitch();
      if (grid_pitch > 0.0 && std::abs(grid_pitch - pitch) <= 1e-3 * pitch) {
        track_origin = static_cast<double>(prefer_grid->get_track()->get_start());
        has_track_origin = true;
      }
    }
    layer_id_map[layer] = static_cast<int32_t>(layers.size());
    layers.push_back({horizontal, pitch, std::max(0.0, spacing), std::max(0.0, static_cast<double>(layer->get_min_width())), track_origin, has_track_origin});
  }

  auto pushRect = [&](idb::IdbLayer* layer, const idb::IdbRect* rect, bool is_macro, bool pg = false) {
    if (rect == nullptr || rect->get_high_x() <= rect->get_low_x() || rect->get_high_y() <= rect->get_low_y()) {
      return;
    }
    auto it = layer_id_map.find(layer);
    if (it != layer_id_map.end()) {
      rects.push_back({
          it->second,
          static_cast<double>(rect->get_low_x()),
          static_cast<double>(rect->get_low_y()),
          static_cast<double>(rect->get_high_x()),
          static_cast<double>(rect->get_high_y()),
          is_macro,
          pg,
      });
    }
  };
  auto pushShape = [&](idb::IdbLayerShape* shape, bool is_macro) {
    if (shape == nullptr) {
      return;
    }
    for (auto* rect : shape->get_rect_list()) {
      pushRect(shape->get_layer(), rect, is_macro);
    }
  };
  auto pushVia = [&](idb::IdbVia* via) {
    if (via != nullptr && via->peek_instance() != nullptr) {
      auto top_shape = via->get_top_layer_shape();
      auto bot_shape = via->get_bottom_layer_shape();
      pushShape(&top_shape, false);
      pushShape(&bot_shape, false);
    }
  };
  auto isPhysicalPin = [](idb::IdbPin* pin) -> bool { return pin != nullptr && pin->get_term() != nullptr && pin->get_term()->get_port_number() > 0; };
  std::unordered_map<idb::IdbNet*, int32_t> net_pin_count_cache;
  auto countNetPins = [&](idb::IdbNet* net) -> int32_t {
    if (net == nullptr) {
      return 0;
    }
    auto [it, inserted] = net_pin_count_cache.emplace(net, 0);
    if (!inserted) {
      return it->second;
    }
    int32_t count = 0;
    for (auto* pin_list : {net->get_instance_pin_list(), net->get_io_pins()}) {
      if (pin_list != nullptr) {
        for (auto* pin : pin_list->get_pin_list()) {
          if (isPhysicalPin(pin)) {
            ++count;
          }
        }
      }
    }
    it->second = count;
    return count;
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
  const auto routeSignal = [&](idb::IdbNet* net) { return net && !net->is_clock() && !net->is_pdn() && !isIoPadDirectNet(net) && !preserveFixedRouting(*net); };
  auto pushInactivePin = [&](idb::IdbPin* pin, bool is_macro) {
    if (pin == nullptr) {
      return;
    }
    if (routeSignal(pin->get_net()) && countNetPins(pin->get_net()) > 1) {
      return;
    }
    for (auto* shape : pin->get_port_box_list()) {
      pushShape(shape, is_macro);
    }
    for (auto* via : pin->get_via_list()) {
      pushVia(via);
    }
  };

  // FastEGR estimates aggregate track supply, including occupied signal tracks.
  auto isPgName = [](std::string name) {
    std::transform(name.begin(), name.end(), name.begin(), [](unsigned char ch) { return std::toupper(ch); });
    return name == "POWER" || name == "GROUND" || name == "VDD" || name == "VSS";
  };
  const auto pushFixed = [&](auto* wires, bool pg = false) {
    if (!wires) {
      return;
    }
    for (auto* wire : wires->get_wire_list()) {
      if (!wire) {
        continue;
      }
      for (auto* segment : wire->get_segment_list()) {
        if (segment) {
          const idb::IdbRoutingGeometry geometry(segment);
          for (const auto& [layer, rect] : geometry.rectangles()) {
            pushRect(layer, &rect, false, pg);
          }
        }
      }
    }
  };
  if (auto* special_nets = design->get_special_net_list()) {
    for (auto* net : special_nets->get_net_list()) {
      if (net && net->get_wire_list()) {
        pushFixed(net->get_wire_list(), net->is_vdd() || net->is_vss() || isPgName(net->get_net_name()));
      }
    }
  }

  std::unordered_map<idb::IdbInstance*, int32_t> instance_node_map;
  const std::vector<idb::IdbInstance*> empty_instances;
  const std::vector<idb::IdbNet*> empty_signals;
  const auto& instances = design->get_instance_list() ? design->get_instance_list()->get_instance_list() : empty_instances;
  const auto& signals = design->get_net_list() ? design->get_net_list()->get_net_list() : empty_signals;
  for (auto* net : signals) {
    if (!net) {
      continue;
    }
    if (net->has_special_wires()) {
      pushFixed(net->get_special_wire_list(), net->is_pdn() || isPgName(net->get_net_name()));
    }
    if (net->get_wire_list()->get_num() && (net->get_wire_list()->has_fixed_wire() || !routeSignal(net) || countNetPins(net) <= 1)) {
      pushFixed(net->get_wire_list());
    }
  }
  if (instances.size() > INT32_MAX || signals.size() >= INT32_MAX) {
    throw std::length_error("Netlist exceeds 32-bit indices");
  }
  if (config.build_netlist_from_idb) {
    instance_node_map.reserve(instances.size());
    netlist.node_x.reserve(instances.size());
    netlist.node_y.reserve(instances.size());
    netlist.node_movable.reserve(instances.size());
    netlist.node_master.reserve(instances.size());
    size_t pin_count = 0;
    for (auto* net : signals) {
      if (routeSignal(net)) {
        const int32_t np = countNetPins(net);
        if (np >= 2) {
          pin_count += static_cast<size_t>(np);
        }
      }
    }
    if (pin_count > INT32_MAX) {
      throw std::length_error("Netlist exceeds 32-bit indices");
    }
    netlist.offsets.reserve(signals.size() + 1);
    netlist.pin_node.reserve(pin_count);
    netlist.pin_access.reserve(pin_count);
    netlist.pin_x.reserve(pin_count);
    netlist.pin_y.reserve(pin_count);
  }
  std::unordered_map<idb::IdbTerm*, uint8_t> term_access;
  auto visitTerm = [&](idb::IdbTerm* term, auto&& visit) {
    for (auto* port : term->get_port_list()) {
      if (!port) {
        continue;
      }
      for (auto* shape : port->get_layer_shape()) {
        if (shape) {
          visit(shape);
        }
      }
      for (auto* via : port->get_via_list()) {
        if (via && via->peek_instance()) {
          auto top = via->get_top_layer_shape();
          auto bottom = via->get_bottom_layer_shape();
          visit(&top);
          visit(&bottom);
        }
      }
    }
  };
  auto accessMask = [&](idb::IdbTerm* term) {
    auto [it, inserted] = term_access.try_emplace(term, 0);
    if (inserted) {
      visitTerm(term, [&](idb::IdbLayerShape* shape) {
        auto layer = layer_id_map.find(shape->get_layer());
        if (layer != layer_id_map.end() && !shape->get_rect_list().empty()) {
          it->second |= layers[layer->second].horizontal ? kFastEgrAccessH : kFastEgrAccessV;
        }
      });
    }
    return it->second;
  };
  std::unordered_map<idb::IdbCellMaster*, std::unordered_map<idb::IdbOrient, int32_t>> master_ids;
  auto masterIndex = [&](idb::IdbCellMaster* master, idb::IdbOrient orient) {
    auto [it, inserted] = master_ids[master].try_emplace(orient, static_cast<int32_t>(netlist.masters.size()));
    if (!inserted) {
      return it->second;
    }
    auto& model = netlist.masters.emplace_back();
    idb::IdbCoordinate<int32_t> origin(0, 0);
    idb::IdbOrientTransform transform(orient, &origin, master->get_width(), master->get_height());
    auto addShape = [&](idb::IdbLayerShape* shape, bool pg) {
      auto layer = layer_id_map.find(shape->get_layer());
      if (layer == layer_id_map.end()) {
        return;
      }
      for (auto* rect : shape->get_rect_list()) {
        if (rect) {
          idb::IdbRect box(*rect);
          transform.transformRect(&box);
          model.metal.push_back(
              {layer->second, double(box.get_low_x()), double(box.get_low_y()), double(box.get_high_x()), double(box.get_high_y()), false, pg});
        }
      }
    };
    for (auto* obs : master->get_obs_list()) {
      if (obs) {
        for (auto* layer : obs->get_obs_layer_list()) {
          if (layer && layer->get_shape()) {
            addShape(layer->get_shape(), false);
          }
        }
      }
    }
    for (auto* term : master->get_term_list()) {
      if (!term || !term->get_port_number()) {
        continue;
      }
      const bool pg = term->is_power() || term->is_ground() || isPgName(term->get_name());
      if (!pg) {
        model.pin_access.push_back(accessMask(term));
      }
      visitTerm(term, [&](idb::IdbLayerShape* shape) { addShape(shape, pg); });
    }
    return it->second;
  };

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
        if (obs_layer != nullptr && obs_layer->get_shape() != nullptr && layer_id_map.find(obs_layer->get_shape()->get_layer()) != layer_id_map.end()) {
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
          if (shape != nullptr && layer_id_map.find(shape->get_layer()) != layer_id_map.end()) {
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

  for (auto* inst : instances) {
    if (inst == nullptr) {
      throw std::invalid_argument("Missing IDB instance");
    }
    auto* master = inst->get_cell_master();
    const bool is_macro = master != nullptr && master->is_block();
    const bool is_io_cell = master != nullptr && master->is_io_cell();
    const bool is_static = inst->is_fixed() || inst->is_cover() || (inst->is_placed() && (is_macro || is_io_cell));
    if (is_static) {
      const MasterActiveFlags fl = queryMasterActive(master);
      if (fl.has_active_obs) {
        for (auto* shape : inst->get_obs_box_list()) {
          pushShape(shape, is_macro);
        }
      }
      if (fl.has_active_pin) {
        if (auto* pin_list = inst->get_pin_list()) {
          for (auto* pin : pin_list->get_pin_list()) {
            pushInactivePin(pin, is_macro);
          }
        }
      }
    }
    const int32_t master_id = !is_static && master ? masterIndex(master, inst->get_orient()) : -1;
    if (master_id >= 0 && !config.build_netlist_from_idb) {
      ++netlist.masters[master_id].instances;
    }
    if (config.build_netlist_from_idb) {
      netlist.node_master.push_back(master_id);
      netlist.node_movable.push_back(static_cast<uint8_t>(!is_static));
      instance_node_map[inst] = static_cast<int32_t>(netlist.node_x.size());
      auto* pos = inst->get_coordinate();
      if (pos == nullptr) {
        throw std::invalid_argument("Missing IDB instance coordinate");
      }
      netlist.node_x.push_back(static_cast<float>(pos->get_x()));
      netlist.node_y.push_back(static_cast<float>(pos->get_y()));
    }
  }
  if (auto* io_pins = design->get_io_pin_list()) {
    for (auto* pin : io_pins->get_pin_list()) {
      pushInactivePin(pin, false);
    }
  }
  if (auto* blockages = design->get_blockage_list()) {
    for (auto* blockage : blockages->get_blockage_list()) {
      if (blockage != nullptr && blockage->is_routing_blockage()) {
        auto* routing_blockage = static_cast<idb::IdbRoutingBlockage*>(blockage);
        if (routing_blockage->is_slots() || routing_blockage->is_fills()) {
          continue;
        }
        for (auto* rect : routing_blockage->get_rect_list()) {
          pushRect(routing_blockage->get_layer(), rect, true);
        }
      }
    }
  }
  if (config.build_netlist_from_idb) {
    for (auto* net : signals) {
      if (routeSignal(net) && countNetPins(net) >= 2) {
        const size_t pin_start = netlist.pin_node.size();
        for (auto* pin_list : {net->get_instance_pin_list(), net->get_io_pins()}) {
          if (pin_list != nullptr) {
            for (auto* pin : pin_list->get_pin_list()) {
              if (!isPhysicalPin(pin)) {
                continue;
              }
              auto* coord = pin->get_average_coordinate();
              if (coord == nullptr) {
                continue;
              }
              auto it = instance_node_map.find(pin->get_instance());
              const int32_t node_idx = it == instance_node_map.end() ? -1 : it->second;
              netlist.pin_node.push_back(node_idx);
              netlist.pin_access.push_back(accessMask(pin->get_term()));
              auto* origin = node_idx < 0 ? nullptr : pin->get_instance()->get_coordinate();
              netlist.pin_x.push_back(static_cast<float>(double(coord->get_x()) - (origin ? origin->get_x() : 0)));
              netlist.pin_y.push_back(static_cast<float>(double(coord->get_y()) - (origin ? origin->get_y() : 0)));
            }
          }
        }
        if (netlist.pin_node.size() - pin_start < 2) {
          netlist.pin_node.resize(pin_start);
          netlist.pin_access.resize(pin_start);
          netlist.pin_x.resize(pin_start);
          netlist.pin_y.resize(pin_start);
        }
      }
      netlist.offsets.push_back(static_cast<int32_t>(netlist.pin_node.size()));
    }
  }
}

// ======================== FastEgrFluteManager ========================

void FastEgrFluteManager::build(FastEgrResult& result, const FastEgrNetlist& netlist, const float* node_x, const float* node_y,
                                const std::vector<uint8_t>& ignored_nets, int32_t accuracy, int32_t num_threads)
{
  num_threads = std::max(1, num_threads);
  if (netlist.pin_node.size() > INT32_MAX || netlist.offsets.size() > INT32_MAX) {
    throw std::length_error("FastEGR netlist exceeds 32-bit indices");
  }
  const int32_t num_pins = static_cast<int32_t>(netlist.pin_node.size());
  const int32_t num_nets = netlist.offsets.empty() ? 0 : static_cast<int32_t>(netlist.offsets.size()) - 1;
  if (!ignored_nets.empty() && ignored_nets.size() != static_cast<size_t>(num_nets)) {
    throw std::invalid_argument("Invalid ignored net mask size");
  }
  result.steiner_x.resize(num_pins);
  result.steiner_y.resize(num_pins);
  std::atomic<bool> nonfinite{false};
#pragma omp parallel for num_threads(num_threads)
  for (int32_t pin_idx = 0; pin_idx < num_pins; ++pin_idx) {
    const int32_t node_idx = netlist.pin_node[pin_idx];
    const float px = netlist.pin_x[pin_idx] + (node_idx < 0 ? 0.0f : node_x[node_idx]);
    const float py = netlist.pin_y[pin_idx] + (node_idx < 0 ? 0.0f : node_y[node_idx]);
    if (!std::isfinite(px) || !std::isfinite(py)) {
      nonfinite.store(true, std::memory_order_relaxed);
    }
    result.steiner_x[pin_idx] = px;
    result.steiner_y[pin_idx] = py;
  }
  if (nonfinite.load(std::memory_order_relaxed)) {
    throw std::invalid_argument("Nonfinite pin position");
  }
  buildFluteTrees(result, netlist.offsets.data(), nullptr, num_nets, ignored_nets, accuracy, num_threads);
}

void FastEgrFluteManager::buildFromPins(FastEgrResult& result, const FastEgrExternalPinNetlistInput& pin_netlist, const std::vector<uint8_t>& ignored_nets,
                                        int32_t accuracy, int32_t num_threads)
{
  if (pin_netlist.num_pins < 0 || pin_netlist.num_net2pin < 0 || pin_netlist.num_nets < 0 || pin_netlist.flat_net2pin_start == nullptr
      || (pin_netlist.num_net2pin > 0 && pin_netlist.flat_net2pin == nullptr)
      || (pin_netlist.num_pins > 0 && (pin_netlist.pin_x == nullptr || pin_netlist.pin_y == nullptr))
      || (!ignored_nets.empty() && ignored_nets.size() != static_cast<size_t>(pin_netlist.num_nets))) {
    throw std::invalid_argument("Invalid pin netlist arrays");
  }
  const int32_t* starts = pin_netlist.flat_net2pin_start;
  if (starts[0] != 0 || starts[pin_netlist.num_nets] != pin_netlist.num_net2pin
      || !std::is_sorted(starts, starts + static_cast<size_t>(pin_netlist.num_nets) + 1)) {
    throw std::invalid_argument("Invalid net-to-pin offsets");
  }
  for (int32_t i = 0; i < pin_netlist.num_net2pin; ++i) {
    if (pin_netlist.flat_net2pin[i] < 0 || pin_netlist.flat_net2pin[i] >= pin_netlist.num_pins) {
      throw std::invalid_argument("Invalid net-to-pin index");
    }
  }
  for (int32_t pin_idx = 0; pin_idx < pin_netlist.num_pins; ++pin_idx) {
    if (!std::isfinite(pin_netlist.pin_x[pin_idx]) || !std::isfinite(pin_netlist.pin_y[pin_idx])) {
      throw std::invalid_argument("Nonfinite pin position");
    }
  }
  result.steiner_x.resize(pin_netlist.num_pins);
  result.steiner_y.resize(pin_netlist.num_pins);
  std::copy_n(pin_netlist.pin_x, pin_netlist.num_pins, result.steiner_x.begin());
  std::copy_n(pin_netlist.pin_y, pin_netlist.num_pins, result.steiner_y.begin());
  buildFluteTrees(result, starts, pin_netlist.flat_net2pin, pin_netlist.num_nets, ignored_nets, accuracy, num_threads);
}

// ======================== FastEgrSession Helpers ========================

namespace {

using Floats = std::vector<float>;

void require(bool condition, const char* message)
{
  if (!condition) {
    throw std::invalid_argument(message);
  }
}

struct Point
{
  double x = 0.0;
  double y = 0.0;
  int32_t ix = 0;
  int32_t iy = 0;
};

struct RouteSegment
{
  bool horizontal = false;
  Point a;
  Point b;
};

struct Path
{
  RouteSegment legs[3];
  int32_t count = 0;
  const RouteSegment* begin() const { return legs; }
  const RouteSegment* end() const { return legs + count; }
};

struct Geometry
{
  Point a;
  Point b;

  Path route(bool horizontal, int32_t split, const FastEgrGrid& grid) const
  {
    if (split < 0) {
      const Point bend = horizontal ? Point{b.x, a.y, b.ix, a.iy} : Point{a.x, b.y, a.ix, b.iy};
      return {{{horizontal, a, bend}, {!horizontal, bend, b}}, 2};
    }
    const auto& edges = horizontal ? grid.x_edges : grid.y_edges;
    const double mid = (edges[split] + edges[split + 1]) * 0.5;
    const Point p = horizontal ? Point{mid, a.y, split, a.iy} : Point{a.x, mid, a.ix, split};
    const Point q = horizontal ? Point{mid, b.y, split, b.iy} : Point{b.x, mid, b.ix, split};
    return {{{horizontal, a, p}, {!horizontal, p, q}, {horizontal, q, b}}, 3};
  }
};

FastEgrSpan segmentSpan(const FastEgrGrid& grid, const RouteSegment& seg)
{
  if (seg.horizontal) {
    return grid.span(true, seg.a.x, seg.b.x, seg.a.iy, seg.a.ix, seg.b.ix);
  }
  return grid.span(false, seg.a.y, seg.b.y, seg.a.ix, seg.a.iy, seg.b.iy);
}

struct EdgeGeom
{
  int32_t a_ix = 0;
  int32_t a_iy = 0;
  int32_t b_ix = 0;
  int32_t b_iy = 0;
  double lx = 0.0;
  double rx = 0.0;
  double ly = 0.0;
  double ry = 0.0;

  FastEgrSpan hSpan(int32_t row_y, int32_t ny) const { return {row_y + std::min(a_ix, b_ix) * ny, row_y + std::max(a_ix, b_ix) * ny, ny, lx, rx}; }

  FastEgrSpan vSpan(int32_t col_x, int32_t ny) const { return {col_x * ny + std::min(a_iy, b_iy), col_x * ny + std::max(a_iy, b_iy), 1, ly, ry}; }
};

EdgeGeom makeEdgeGeom(const FastEgrGrid& grid, double ax, double ay, double bx, double by, int32_t a_ix, int32_t a_iy, int32_t b_ix, int32_t b_iy)
{
  const FastEgrSpan sp_x = grid.span(true, ax, bx, 0, a_ix, b_ix);
  const FastEgrSpan sp_y = grid.span(false, ay, by, 0, a_iy, b_iy);
  return {a_ix, a_iy, b_ix, b_iy, sp_x.left, sp_x.right, sp_y.left, sp_y.right};
}

template <class F>
inline void visitSpan(FastEgrSpan sp, int32_t axis_offset, float weight, F&& add)
{
  if (weight <= 0.0f) {
    return;
  }
  if (sp.first == sp.last) {
    add(axis_offset + sp.first, static_cast<float>(sp.left * weight));
    return;
  }
  add(axis_offset + sp.first, static_cast<float>(sp.left * weight));
  for (int32_t b = sp.first + sp.stride; b < sp.last; b += sp.stride) {
    add(axis_offset + b, weight);
  }
  add(axis_offset + sp.last, static_cast<float>(sp.right * weight));
}

// Point events stay in their bin on coarse grids. On fine grids rasterize the
// actual interruption interval, clipped at the die boundary.
template <class F>
inline void visitInterruption(const FastEgrGrid& grid, const Point& p, bool horizontal, double span, int side, float weight, F&& add)
{
  if (span <= 0 || weight <= 0) {
    return;
  }
  const auto& edges = horizontal ? grid.x_edges : grid.y_edges;
  const int32_t idx = horizontal ? p.ix : p.iy;
  const double length = edges[idx + 1] - edges[idx];
  const double half = 0.5 * span;
  if (length >= span) {
    add(p.ix * grid.ny + p.iy, weight * (side == 0 ? span : half) / length);
  } else {
    const double pos = horizontal ? p.x : p.y;
    const auto sp = grid.span(horizontal, pos - (side <= 0 ? half : 0), pos + (side >= 0 ? half : 0), horizontal ? p.iy : p.ix);
    visitSpan(sp, 0, weight, add);
  }
}

template <class F>
inline void visitBend(const FastEgrGrid& grid, const Point& a, const Point& p, const Point& b, double span_h, double span_v, float weight, F&& add)
{
  // Only the side beyond each wire end is an incremental interruption.
  const double wire_x = a.x == p.x ? b.x : a.x;
  const double wire_y = a.y == p.y ? b.y : a.y;
  visitInterruption(grid, p, true, span_h, wire_x < p.x ? 1 : -1, weight, [&](int32_t bin, float w) { add(true, bin, w); });
  visitInterruption(grid, p, false, span_v, wire_y < p.y ? 1 : -1, weight, [&](int32_t bin, float w) { add(false, bin, w); });
}

// Ordinary routes use their cached spans without materializing a Path.
struct LRoute
{
  const EdgeGeom& edge;
  bool horizontal;
};

template <class F>
void visitSpans(const FastEgrGrid& grid, LRoute route, F&& apply)
{
  const auto& eg = route.edge;
  const int32_t col = route.horizontal ? eg.b_ix : eg.a_ix;
  apply(eg.hSpan(route.horizontal ? eg.a_iy : eg.b_iy, grid.ny), true, 0);
  apply(eg.vSpan(col, grid.ny), false, col);
}

template <class F>
void visitSpans(const FastEgrGrid& grid, const Path& path, F&& apply)
{
  for (const auto& leg : path) {
    apply(segmentSpan(grid, leg), leg.horizontal, leg.horizontal ? 0 : leg.a.ix);
  }
}

template <class Route, class T>
double prefixCost(const FastEgrGrid& grid, const Route& route, const std::vector<T>& h, const std::vector<T>& v)
{
  double sum = 0;
  visitSpans(grid, route, [&](FastEgrSpan span, bool horizontal, int32_t offset) { sum += grid.cost(span, offset, horizontal ? h : v); });
  return sum;
}

constexpr float kMacroPenalty = 100.0f;
constexpr double kMacroEps = 1e-6;

struct RouteCost
{
  const FastEgrGrid& grid;
  const FastEgrResult& result;
  const std::vector<int32_t>& macro_h;
  const std::vector<int32_t>& macro_v;
  const std::vector<double>& cost_h;
  const std::vector<double>& cost_v;

  // Exempt only the part of this span in either original endpoint bin.
  double endpointOverlap(FastEgrSpan span, bool horizontal, int32_t a, int32_t b) const
  {
    const auto& mask = horizontal ? result.macro_block_h : result.macro_block_v;
    double overlap = 0;
    if ((span.first == a || span.first == b) && mask[span.first]) {
      overlap += span.left;
    }
    if (span.last != span.first && (span.last == a || span.last == b) && mask[span.last]) {
      overlap += span.right;
    }
    return overlap;
  }

  template <class Route, class T>
  double evaluate(const EdgeGeom& eg, const Route& route, const std::vector<T>& h, const std::vector<T>& v, double penalty) const
  {
    const int32_t a = eg.a_ix * grid.ny + eg.a_iy;
    const int32_t b = eg.b_ix * grid.ny + eg.b_iy;
    double sum = 0;
    visitSpans(grid, route, [&](FastEgrSpan span, bool horizontal, int32_t offset) {
      sum += grid.cost(span, offset, horizontal ? h : v) - penalty * endpointOverlap(span, horizontal, a, b);
    });
    return std::max(0.0, sum);
  }

  template <class Route>
  double hits(const EdgeGeom& eg, const Route& route) const
  {
    return evaluate(eg, route, macro_h, macro_v, 1.0);
  }

  template <class Route>
  double pathCost(const EdgeGeom& eg, const Route& route) const
  {
    return evaluate(eg, route, cost_h, cost_v, kMacroPenalty);
  }
};

float sigmoid(double delta)
{
  return static_cast<float>(1.0 / (1.0 + std::exp(-std::clamp(delta, -20.0, 20.0))));
}

double binCoordinate(const std::vector<double>& edges, int32_t bin_idx, double coord)
{
  return bin_idx + (coord - edges[bin_idx]) / (edges[bin_idx + 1] - edges[bin_idx]);
}

// The floor stabilizes normalization only. It must never increase routable supply.
struct EffectiveCapacity
{
  float remaining;
  float norm;

  EffectiveCapacity(float cap, float fix, float mov) : remaining(std::max(0.0f, cap - fix - mov)), norm(std::max({remaining, 0.25f * cap, 1e-12f})) {}

  float overflow(float demand) const { return std::max(0.0f, demand - remaining); }
};

struct StraightBin
{
  int32_t bin = 0;
  float value = 0.0f;
};

bool isPaddingEdge(const FastEgrExternalSteinerInput& topo, int32_t edge_idx)
{
  return topo.flat_pin_from[edge_idx] == -1 || topo.flat_pin_to[edge_idx] == -1 || topo.edge_net_id[edge_idx] == -1;
}

// Validate external buffers before parallel rasterization or pin splatting.
std::vector<uint8_t> buildIgnoredNetsMask(FastEgrExternalSteinerInput& topo, std::vector<int32_t>& net_keys, std::vector<int32_t>& compact_ids,
                                          int32_t num_threads)
{
  int64_t num_nets = 0;
  int32_t bad_endpoint = 0;
  int32_t bad_net = 0;
#pragma omp parallel for num_threads(num_threads) reduction(| : bad_endpoint, bad_net) reduction(max : num_nets)
  for (int32_t edge_idx = 0; edge_idx < topo.num_edges; ++edge_idx) {
    const int32_t u = topo.flat_pin_from[edge_idx];
    const int32_t v = topo.flat_pin_to[edge_idx];
    const int32_t net_id = topo.edge_net_id[edge_idx];
    if (u < -1 || u >= topo.num_vertices || v < -1 || v >= topo.num_vertices) {
      bad_endpoint = 1;
    } else if (net_id < -1) {
      bad_net = 1;
    } else if (u >= 0 && v >= 0 && net_id >= 0) {
      num_nets = std::max(num_nets, static_cast<int64_t>(net_id) + 1);
    }
  }
  require(!bad_endpoint, "Invalid edge endpoint");
  require(!bad_net, "Invalid edge net id");
  // An external topology can be a sparse subset of the design. Keep CSR storage
  // proportional to the input even for non-contiguous application-assigned net IDs.
  std::unordered_map<int32_t, int32_t> net_slots;
  if (num_nets > std::max<int64_t>(65536, 4LL * topo.num_edges) || num_nets >= INT32_MAX) {
    compact_ids.reserve(topo.num_edges);
    for (int32_t edge_idx = 0; edge_idx < topo.num_edges; ++edge_idx) {
      if (isPaddingEdge(topo, edge_idx)) {
        compact_ids.push_back(-1);
        continue;
      }
      const int32_t key = topo.edge_net_id[edge_idx];
      auto [it, inserted] = net_slots.try_emplace(key, static_cast<int32_t>(net_keys.size()));
      if (inserted) {
        net_keys.push_back(key);
      }
      compact_ids.push_back(it->second);
    }
    num_nets = static_cast<int64_t>(net_keys.size());
    topo.edge_net_id = compact_ids.data();
  }
  std::vector<uint8_t> ignored(static_cast<size_t>(num_nets));
  for (int32_t i = 0; i < topo.num_ignored_nets; ++i) {
    const int32_t net_id = topo.ignored_net_ids[i];
    require(net_id >= 0, "Negative ignored net");
    if (!net_slots.empty()) {
      auto it = net_slots.find(net_id);
      if (it != net_slots.end()) {
        ignored[it->second] = 1;
      }
    } else if (net_id < num_nets) {
      ignored[net_id] = 1;
    }
  }
  return ignored;
}

bool hasMovedBeyondThreshold(const FastEgrGrid& grid, double x, double y, double old_x, double old_y, double threshold)
{
  const double dx = binCoordinate(grid.x_edges, grid.xToBin(x), x) - binCoordinate(grid.x_edges, grid.xToBin(old_x), old_x);
  const double dy = binCoordinate(grid.y_edges, grid.yToBin(y), y) - binCoordinate(grid.y_edges, grid.yToBin(old_y), old_y);
  return std::hypot(dx, dy) > threshold;
}

constexpr int32_t kMaxPatterns = 6;
constexpr int32_t kMaxProbes = 12;
constexpr double kViaCost = 0.25;
constexpr double kPatternTau = 2.0;

struct PatternCand
{
  int32_t split;
  bool horizontal;
  float weight;
};

struct SoftPatternPlan
{
  std::array<PatternCand, kMaxPatterns> cands;
  int32_t count = 0;

  template <class F>
  void visit(const Geometry& geom, const FastEgrGrid& grid, F&& apply) const
  {
    for (int32_t i = 0; i < count; ++i) {
      const auto& cand = cands[i];
      apply(geom.route(cand.horizontal, cand.split, grid), cand.weight);
    }
  }
};

void updateSoftPatterns(std::unique_ptr<SoftPatternPlan>& plan, const EdgeGeom& eg, const Geometry& geom, const RouteCost& cost, double cost_h, double cost_v,
                        int32_t iter)
{
  struct Scored
  {
    int32_t split;
    bool horizontal;
    double hits;
    double score;
    double prior = 0;
    double weight = 0;
  };
  std::array<Scored, 2 + 2 * kMaxProbes> pool;
  pool[0] = {-1, true, cost.hits(eg, LRoute{eg, true}), cost_h};
  pool[1] = {-1, false, cost.hits(eg, LRoute{eg, false}), cost_v};
  int32_t count = 2;
  const double base_macro = std::min(pool[0].hits, pool[1].hits);
  bool clean = base_macro <= kMacroEps;
  auto probe = [&](bool horizontal, int32_t split) {
    const Path path = geom.route(horizontal, split, cost.grid);
    const double hits = cost.hits(eg, path);
    if (base_macro <= kMacroEps ? hits <= kMacroEps : hits < base_macro - kMacroEps) {
      pool[count++] = {split, horizontal, hits, cost.pathCost(eg, path) + kViaCost};
      clean |= hits <= kMacroEps;
    }
  };
  for (bool horizontal : {true, false}) {
    const int32_t a = horizontal ? geom.a.ix : geom.a.iy;
    const int32_t b = horizontal ? geom.b.ix : geom.b.iy;
    const int32_t lo = std::min(a, b) + 1;
    const int32_t hi = std::max(a, b);
    if (lo >= hi) {
      continue;
    }
    const int32_t step = std::max(1, (hi - lo + kMaxProbes - 1) / kMaxProbes);
    for (int32_t i = 0, m = lo; i < kMaxProbes - 1 && m < hi - 1; ++i, m += step) {
      probe(horizontal, m);
    }
    probe(horizontal, hi - 1);
  }
  if (count == 2) {
    plan.reset();
    return;
  }

  // Filter before matching history so blocked routes cannot retain prior mass.
  auto end = pool.begin() + count;
  if (clean) {
    end = std::remove_if(pool.begin(), end, [](const Scored& c) { return c.hits > kMacroEps; });
  }
  double min_score = std::numeric_limits<double>::infinity();
  double prior_sum = 0;
  for (auto it = pool.begin(); it != end; ++it) {
    min_score = std::min(min_score, it->score);
    if (plan) {
      for (int32_t i = 0; i < plan->count; ++i) {
        const auto& old = plan->cands[i];
        if (old.horizontal == it->horizontal && old.split == it->split && old.weight > 1e-3f) {
          it->prior = old.weight;
          prior_sum += old.weight;
          break;
        }
      }
    }
  }
  double target_sum = 0;
  for (auto it = pool.begin(); it != end; ++it) {
    it->weight = std::exp((min_score - it->score) / kPatternTau);
    target_sum += it->weight;
  }
  const double alpha = prior_sum > 0 ? 0.5 / (1.0 + 0.5 * (iter - 1)) : 1.0;
  for (auto it = pool.begin(); it != end; ++it) {
    const double prior = prior_sum > 0 ? it->prior / prior_sum : 0;
    it->weight = (1 - alpha) * prior + alpha * it->weight / target_sum;
  }
  std::sort(pool.begin(), end, [](const Scored& x, const Scored& y) {
    return std::make_tuple(-x.weight, x.score, !x.horizontal, x.split) < std::make_tuple(-y.weight, y.score, !y.horizontal, y.split);
  });
  int32_t keep = 0;
  double mass = 0;
  bool has_z = false;
  while (keep < kMaxPatterns && pool.begin() + keep != end && pool[keep].weight > 1e-6) {
    mass += pool[keep].weight;
    has_z |= pool[keep].split >= 0;
    ++keep;
  }
  if (!has_z || !std::isfinite(mass)) {
    plan.reset();
    return;
  }
  if (!plan) {
    plan = std::make_unique<SoftPatternPlan>();
  }
  plan->count = keep;
  for (int32_t i = 0; i < keep; ++i) {
    plan->cands[i] = {pool[i].split, pool[i].horizontal, static_cast<float>(pool[i].weight / mass)};
  }
}

}  // namespace

// ======================== FastEgrSession ========================

struct FastEgrSession::Workspace
{
  Floats straight_h;
  Floats straight_v;
  Floats dh;
  Floats dv;
  Floats ch;
  Floats cv;
  Floats ov_h;
  Floats ov_v;
  Floats base_h;
  Floats base_v;
  Floats util_h;
  Floats util_v;
  std::vector<double> cost_prefix_h;
  std::vector<double> cost_prefix_v;
  std::vector<double> ovfl_prefix_h;
  std::vector<double> ovfl_prefix_v;
  std::vector<uint8_t> overflowing_h, overflowing_v;
  std::vector<int32_t> overflow_h;
  std::vector<int32_t> overflow_v;
  std::vector<int32_t> raw_start;
  std::vector<int32_t> raw_end;
  std::vector<int32_t> offsets;
  std::vector<int32_t> diag_offsets;
  std::vector<int32_t> edges;
  std::vector<EdgeGeom> edge_geoms;
  std::vector<EdgeGeom> diag_geoms;
  std::vector<int32_t> tid_net_bounds;
  std::vector<int32_t> straight_offsets;
  std::vector<std::vector<StraightBin>> mixed;
  std::vector<int32_t> sorted_edges;
  std::vector<uint8_t> both_blocked;
  std::vector<std::unique_ptr<SoftPatternPlan>> z_plans;
  std::vector<PrevDiagEdge> history;
};

struct FastEgrSession::RefreshContext
{
  const FastEgrGrid& grid;
  const FastEgrRefreshConfig& config;
  FastEgrResult result;
  int32_t num_bins = 0;
  double start_time = 0.0;
  double pin_topo_ms = 0.0;

  const float* pos_x = nullptr;
  const float* pos_y = nullptr;
  int32_t pos_count = 0;
  PositionSource source = PositionSource::kNodes;
  bool use_internal = false;

  const FastEgrExternalSteinerInput* ext = nullptr;
  FastEgrExternalSteinerInput topo_view{};
  std::vector<int32_t> net_keys;
  std::vector<int32_t> compact_ids;
  std::vector<uint8_t> ignored;

  int32_t num_edges = 0;
  int32_t num_nets = 0;
  int32_t num_diags = 0;
  Workspace& work;

  RefreshContext(const FastEgrGrid& g, const FastEgrRefreshConfig& cfg, const FastEgrResult& supply, Workspace& w)
      : grid(g), config(cfg), result(supply), num_bins(g.nx * g.ny), work(w)
  {
  }

  void useFluteTopology(int32_t pins, const uint8_t* movable = nullptr)
  {
    topo_view = {result.steiner_x.data(), result.steiner_y.data(),   static_cast<int32_t>(result.steiner_x.size()), result.edge_from.data(),
                 result.edge_to.data(),   result.edge_net_id.data(), static_cast<int32_t>(result.edge_from.size()), pins};
    topo_view.pin_movable = movable;
    ext = &topo_view;
  }

  Geometry geometry(int32_t edge_idx, const EdgeGeom& eg) const
  {
    const int32_t u = ext->flat_pin_from[edge_idx], v = ext->flat_pin_to[edge_idx];
    return {{ext->newx[u], ext->newy[u], eg.a_ix, eg.a_iy}, {ext->newx[v], ext->newy[v], eg.b_ix, eg.b_iy}};
  }

  bool isDiagonal(int32_t edge_idx) const
  {
    const int32_t u = ext->flat_pin_from[edge_idx], v = ext->flat_pin_to[edge_idx];
    return ext->newx[u] != ext->newx[v] && ext->newy[u] != ext->newy[v];
  }

  int32_t diagStart(int32_t net) const { return work.offsets[net + 1] - (work.diag_offsets[net + 1] - work.diag_offsets[net]); }

  const SoftPatternPlan* planFor(int32_t diag) const { return config.enable_soft_z ? work.z_plans[diag].get() : nullptr; }

  template <class F>
  void visitRoutes(int32_t edge, const EdgeGeom& eg, const SoftPatternPlan* plan, F&& apply) const
  {
    if (plan) {
      plan->visit(geometry(edge, eg), grid, apply);
      return;
    }
    const float prob = result.soft_l_prob[edge];
    if (prob > 0) {
      apply(LRoute{eg, true}, prob);
    }
    if (prob < 1) {
      apply(LRoute{eg, false}, 1.0f - prob);
    }
  }

  template <class Route, class F>
  void depositWire(const Route& route, float weight, F&& add) const
  {
    visitSpans(grid, route, [&](FastEgrSpan span, bool horizontal, int32_t) { visitSpan(span, horizontal ? 0 : num_bins, weight, add); });
  }

  template <class F>
  void visitCorners(int32_t edge, LRoute route, F&& apply) const
  {
    const auto& eg = route.edge;
    const int32_t u = ext->flat_pin_from[edge], v = ext->flat_pin_to[edge];
    const Point a{ext->newx[u], ext->newy[u], eg.a_ix, eg.a_iy};
    const Point b{ext->newx[v], ext->newy[v], eg.b_ix, eg.b_iy};
    apply(a, route.horizontal ? Point{b.x, a.y, b.ix, a.iy} : Point{a.x, b.y, a.ix, b.iy}, b);
  }

  template <class F>
  void visitCorners(int32_t, const Path& path, F&& apply) const
  {
    for (int32_t i = 1; i < path.count; ++i) {
      apply(path.legs[i - 1].a, path.legs[i].a, path.legs[i].b);
    }
  }
};

// public

std::unique_ptr<FastEgrSession> FastEgrSession::initFromIdb(const FastEgrInitConfig& input_config)
{
  FastEgrInitConfig config = input_config;
  std::vector<FastEgrStaticLayerSpec> layers;
  std::vector<FastEgrStaticObsRect> rects;
  FastEgrNetlist netlist;
  FastEgrSupplyBuilder::readIdb(config, layers, rects, netlist);
  auto session = initSynthetic(config, layers, rects, std::move(netlist));
  session->_bottom_layer_name = config.bottom_routing_layer;
  session->_top_layer_name = config.top_routing_layer;
  return session;
}

std::unique_ptr<FastEgrSession> FastEgrSession::initSynthetic(const FastEgrInitConfig& config, const std::vector<FastEgrStaticLayerSpec>& layers,
                                                              const std::vector<FastEgrStaticObsRect>& obstacles, FastEgrNetlist netlist)
{
  require(!layers.empty(), "No active layers");
  require(std::isfinite(config.local_route_span_tracks) && config.local_route_span_tracks >= 0, "Invalid local route span");
  require(netlist.node_x.size() <= INT32_MAX && netlist.pin_node.size() <= INT32_MAX && netlist.offsets.size() <= INT32_MAX, "Netlist exceeds 32-bit indices");
  double pitch_x = layers.front().pitch;
  double pitch_y = pitch_x;
  for (const FastEgrStaticLayerSpec& layer : layers) {
    if (layer.horizontal) {
      pitch_y = layer.pitch;
      break;
    }
  }
  for (const FastEgrStaticLayerSpec& layer : layers) {
    if (!layer.horizontal) {
      pitch_x = layer.pitch;
      break;
    }
  }
  require(netlist.node_x.size() == netlist.node_y.size() && netlist.pin_node.size() == netlist.pin_x.size() && netlist.pin_x.size() == netlist.pin_y.size(),
          "Invalid pin metadata");
  require(!netlist.offsets.empty() && netlist.offsets.front() == 0 && netlist.offsets.back() == static_cast<int32_t>(netlist.pin_node.size())
              && std::is_sorted(netlist.offsets.begin(), netlist.offsets.end()),
          "Invalid net offsets");
  require(netlist.node_movable.empty() || netlist.node_movable.size() == netlist.node_x.size(), "Invalid mobility flags");
  for (int32_t node_idx : netlist.pin_node) {
    require(node_idx >= -1 && node_idx < static_cast<int32_t>(netlist.node_x.size()), "Invalid pin node");
  }
  for (size_t i = 0; i < netlist.node_x.size(); ++i) {
    require(std::isfinite(netlist.node_x[i]) && std::isfinite(netlist.node_y[i]), "Nonfinite netlist node");
  }
  for (size_t i = 0; i < netlist.pin_x.size(); ++i) {
    require(std::isfinite(netlist.pin_x[i]) && std::isfinite(netlist.pin_y[i]), "Nonfinite netlist pin");
  }
  const int32_t num_threads = config.num_threads > 0 ? config.num_threads : omp_get_max_threads();
  auto session = std::unique_ptr<FastEgrSession>(new FastEgrSession(FastEgrGrid(config.grid_spec, pitch_x, pitch_y), num_threads));
  for (const FastEgrStaticLayerSpec& layer : layers) {
    ++(layer.horizontal ? session->_active_h_layers : session->_active_v_layers);
  }
  session->_nets = std::move(netlist);
  FastEgrSupply supply = FastEgrSupplyBuilder::buildFromSynthetic(session->_grid, layers, obstacles, num_threads);
  session->_bottom_layer_pitch = supply.bottom_layer_pitch;
  session->_bottom_layer_horizontal = supply.bottom_layer_horizontal;
  session->_supply = std::move(supply);
  session->_span_tracks = config.local_route_span_tracks;
  for (const auto& layer : layers) {
    double& span = layer.horizontal ? session->_span_h : session->_span_v;
    if (span == 0.0) {
      span = layer.pitch * session->_span_tracks;
    }
  }
  session->buildFootprints(obstacles);
  session->_macro_h = session->_grid.prefix<int32_t>(true, session->_supply.macro_block_h, num_threads);
  session->_macro_v = session->_grid.prefix<int32_t>(false, session->_supply.macro_block_v, num_threads);
  return session;
}

void FastEgrSession::buildFootprints(const std::vector<Rect>& obstacles)
{
  const auto& layers = _supply.layers;
  require(_nets.pin_access.empty() || _nets.pin_access.size() == _nets.pin_node.size(), "Invalid pin access metadata");
  require(_nets.node_master.empty() || _nets.node_master.size() == _nets.node_x.size(), "Invalid master mapping");
  for (uint8_t mask : _nets.pin_access) {
    require(mask <= 3, "Invalid pin access mask");
  }
  std::vector<double> counts(_nets.masters.size());
  for (size_t i = 0; i < _nets.node_master.size(); ++i) {
    const int32_t id = _nets.node_master[i];
    require(id == -1 || (id >= 0 && static_cast<size_t>(id) < counts.size()), "Invalid master index");
    if (id >= 0 && (_nets.node_movable.empty() || _nets.node_movable[i])) {
      ++counts[id];
    }
  }
  std::vector<bool> has_pg(layers.size());
  for (const auto& rect : obstacles) {
    if (rect.is_pg && rect.xl < rect.xh && rect.yl < rect.yh) {
      has_pg[rect.layer] = true;
    }
  }
  std::array<double, 4> access{};
  std::vector<int32_t> slots(layers.size(), -1);
  for (size_t i = 0; i < _nets.masters.size(); ++i) {
    const auto& master = _nets.masters[i];
    require(master.instances >= 0, "Invalid master count");
    const double count = _nets.node_master.empty() ? master.instances : counts[i];
    for (uint8_t mask : master.pin_access) {
      require(mask <= 3, "Invalid master pin access mask");
      access[mask] += count;
    }
    std::vector<std::vector<Rect>> boxes(layers.size());
    for (Rect r : master.metal) {
      require(r.layer >= 0 && size_t(r.layer) < layers.size() && std::isfinite(r.xl) && std::isfinite(r.xh) && std::isfinite(r.yl) && std::isfinite(r.yh),
              "Invalid master geometry");
      if ((r.is_pg && has_pg[r.layer]) || r.xl >= r.xh || r.yl >= r.yh) {
        continue;
      }
      padForClearance(r, layers[r.layer].spec);
      boxes[r.layer].push_back(r);
    }
    for (size_t l = 0; l < layers.size(); ++l) {
      if (boxes[l].empty()) {
        continue;
      }
      if (slots[l] < 0) {
        slots[l] = static_cast<int32_t>(_footprints.size());
        auto& layer = _footprints.emplace_back();
        layer.layer = l;
        layer.masters.resize(counts.size());
      }
      auto& layer = _footprints[slots[l]];
      auto& f = layer.masters[i];
      const auto& spec = layers[l].spec;
      const double half = _span_tracks * spec.pitch / 2;
      f.metal_area = unionArea(boxes[l]);
      const Rect& first = boxes[l].front();
      f.xl = first.xl;
      f.xh = first.xh;
      f.yl = first.yl;
      f.yh = first.yh;
      for (auto& r : boxes[l]) {
        f.xl = std::min(f.xl, r.xl);
        f.xh = std::max(f.xh, r.xh);
        f.yl = std::min(f.yl, r.yl);
        f.yh = std::max(f.yh, r.yh);
        (spec.horizontal ? r.xl : r.yl) -= half;
        (spec.horizontal ? r.xh : r.yh) += half;
      }
      f.interruption_area = unionArea(boxes[l]);
      auto& avg = layer.average;
      avg.metal_area += count * f.metal_area;
      avg.interruption_area += count * f.interruption_area;
      const double pins = count * master.pin_access.size();
      avg.xh += pins * (f.xh - f.xl);
      avg.yh += pins * (f.yh - f.yl);
    }
  }
  const double pins = std::accumulate(access.begin(), access.end(), 0.0);
  if (pins > 0) {
    _access_below = access[0] / pins;
    _access_h_only = access[kFastEgrAccessH] / pins;
    _access_v_only = access[kFastEgrAccessV] / pins;
    for (auto& layer : _footprints) {
      auto& avg = layer.average;
      avg.metal_area /= pins;
      avg.interruption_area /= pins;
      avg.xh = std::max(avg.xh / (2 * pins), 0.5 * std::sqrt(avg.metal_area));
      avg.yh = std::max(avg.yh / (2 * pins), 0.5 * std::sqrt(avg.metal_area));
      avg.xl = -avg.xh;
      avg.yl = -avg.yh;
    }
  } else {
    for (auto& layer : _footprints) {
      layer.average = Footprint{};
    }
  }
  _nets.masters.clear();
}

void FastEgrSession::resetHistory()
{
  std::lock_guard lock(_mutex);
  _has_prev_pos = false;
  _prev_edges.clear();
  _prev_net_edge_offsets.clear();
  _prev_net_keys.clear();
  _prev_node_x.clear();
  _prev_node_y.clear();
}

FastEgrSession::~FastEgrSession() = default;

FastEgrResult FastEgrSession::refresh(const float* node_x, const float* node_y, int32_t num_nodes, const FastEgrExternalSteinerInput* ext_steiner,
                                      const FastEgrRefreshConfig& config, const FastEgrExternalPinNetlistInput* pin_netlist, const int32_t* ignored_net_ids,
                                      int32_t num_ignored_nets)
{
  std::lock_guard lock(_mutex);
  RefreshContext ctx(_grid, config, _supply, *_work);
  ctx.start_time = omp_get_wtime();

  constexpr int32_t kFluteAccuracy = 3;
  constexpr double kMoveThresholdBins = 3.0;
  constexpr float kResetRatio = 0.5f;
  require(config.resolvedNumIters() >= 0, "Invalid iteration count");
  require((node_x == nullptr) == (node_y == nullptr) && num_nodes >= 0 && (node_x != nullptr || num_nodes == 0), "Invalid node arrays");
  require(num_ignored_nets >= 0 && (num_ignored_nets == 0 || ignored_net_ids != nullptr), "Invalid ignored nets");
  require(num_ignored_nets == 0 || (ext_steiner == nullptr && pin_netlist == nullptr), "Conflicting ignored net inputs");
  if (num_nodes == 0) {
    node_x = nullptr;
    node_y = nullptr;
  }
  require(ext_steiner == nullptr || pin_netlist == nullptr, "Conflicting external topologies");
  require(pin_netlist != nullptr || ext_steiner != nullptr || node_x == nullptr || num_nodes == static_cast<int32_t>(_nets.node_x.size()),
          "Fallback node count differs from IDB instance count");
  auto validatePositions = [&](const float* x, const float* y, int32_t count, const char* message) {
    if (count == 0) {
      return;
    }
    int32_t nonfinite = 0;
#pragma omp parallel for num_threads(_threads) reduction(| : nonfinite)
    for (int32_t i = 0; i < count; ++i) {
      nonfinite |= !std::isfinite(x[i]) || !std::isfinite(y[i]);
    }
    require(!nonfinite, message);
  };
  validatePositions(node_x, node_y, num_nodes, "Nonfinite node");

  ctx.pos_x = node_x != nullptr ? node_x : _nets.node_x.data();
  ctx.pos_y = node_y != nullptr ? node_y : _nets.node_y.data();
  ctx.pos_count = node_x != nullptr ? num_nodes : static_cast<int32_t>(_nets.node_x.size());
  ctx.use_internal = !ext_steiner && !pin_netlist;

  if (ext_steiner) {
    require(ext_steiner->num_edges >= 0 && ext_steiner->num_vertices >= 0 && ext_steiner->num_real_pins >= 0
                && ext_steiner->num_real_pins <= ext_steiner->num_vertices && ext_steiner->num_ignored_nets >= 0,
            "Invalid topology sizes");
    require((ext_steiner->num_vertices == 0 || (ext_steiner->newx != nullptr && ext_steiner->newy != nullptr))
                && (ext_steiner->num_edges == 0
                    || (ext_steiner->flat_pin_from != nullptr && ext_steiner->flat_pin_to != nullptr && ext_steiner->edge_net_id != nullptr))
                && (ext_steiner->num_ignored_nets == 0 || ext_steiner->ignored_net_ids != nullptr),
            "Missing topology arrays");
    validatePositions(ext_steiner->newx, ext_steiner->newy, ext_steiner->num_vertices, "Nonfinite Steiner vertex");
    ctx.topo_view = *ext_steiner;
    ctx.ignored = buildIgnoredNetsMask(ctx.topo_view, ctx.net_keys, ctx.compact_ids, _threads);
    ctx.ext = &ctx.topo_view;
  } else {
    int32_t nets = _nets.offsets.empty() ? 0 : static_cast<int32_t>(_nets.offsets.size()) - 1;
    if (pin_netlist) {
      nets = pin_netlist->num_nets;
      ignored_net_ids = pin_netlist->ignored_net_ids;
      num_ignored_nets = pin_netlist->num_ignored_nets;
      require(nets >= 0 && num_ignored_nets >= 0 && (num_ignored_nets == 0 || ignored_net_ids), "Invalid pin netlist sizes");
    }
    ctx.ignored.assign(nets, 0);
    for (int32_t i = 0; i < num_ignored_nets; ++i) {
      const int32_t net_id = ignored_net_ids[i];
      require(net_id >= 0, "Negative ignored net");
      if (net_id < nets) {
        ctx.ignored[net_id] = 1;
      }
    }
    const double flute_begin = omp_get_wtime();
    if (pin_netlist) {
      FastEgrFluteManager::buildFromPins(ctx.result, *pin_netlist, ctx.ignored, kFluteAccuracy, _threads);
      ctx.useFluteTopology(pin_netlist->num_pins, pin_netlist->pin_movable);
    } else {
      FastEgrFluteManager::build(ctx.result, _nets, ctx.pos_x, ctx.pos_y, ctx.ignored, kFluteAccuracy, _threads);
      ctx.useFluteTopology(static_cast<int32_t>(_nets.pin_node.size()));
    }
    ctx.pin_topo_ms = (omp_get_wtime() - flute_begin) * 1000.0;
  }

  if (ext_steiner || (pin_netlist && !node_x)) {
    ctx.source = PositionSource::kExternalPins;
    ctx.pos_count = ctx.ext->num_real_pins;
    ctx.pos_x = pin_netlist ? pin_netlist->pin_x : ctx.ext->newx;
    ctx.pos_y = pin_netlist ? pin_netlist->pin_y : ctx.ext->newy;
  }
  const bool comparable = _has_prev_pos && ctx.source == _prev_source && _prev_node_x.size() == static_cast<size_t>(ctx.pos_count);
  int32_t changed_count = comparable ? 0 : ctx.pos_count;
  if (comparable) {
#pragma omp parallel for num_threads(_threads) reduction(+ : changed_count)
    for (int32_t i = 0; i < ctx.pos_count; ++i) {
      if (hasMovedBeyondThreshold(_grid, ctx.pos_x[i], ctx.pos_y[i], _prev_node_x[i], _prev_node_y[i], kMoveThresholdBins)) {
        ++changed_count;
      }
    }
  }
  ctx.result.moved_ratio = ctx.pos_count > 0 ? static_cast<float>(changed_count) / ctx.pos_count : 0.0f;
  ctx.result.history_reset_triggered = !comparable || config.reset_history || ctx.result.moved_ratio > kResetRatio;

  // flush() clears value per net, and reduceScratch() drains local after each phase.
  // Discard partially initialized or dirty buffers if a refresh unwinds.
  struct ScratchGuard
  {
    std::vector<Scratch>& buffers;
    int exceptions = std::uncaught_exceptions();
    ~ScratchGuard()
    {
      if (std::uncaught_exceptions() > exceptions) {
        buffers.clear();
      }
    }
  } guard{_scratch};

  if (_scratch.empty()) {
    _scratch.resize(_threads);
    std::vector<std::exception_ptr> init_failures(_threads);
#pragma omp parallel for num_threads(_threads)
    for (int32_t part = 0; part < _threads; ++part) {
      try {
        _scratch[part] = Scratch(ctx.num_bins * 2);
      } catch (...) {
        init_failures[part] = std::current_exception();
      }
    }
    for (const std::exception_ptr& failure : init_failures) {
      if (failure) {
        std::rethrow_exception(failure);
      }
    }
  }
  computeMovablePinUsage(ctx);
  buildNetEdgesAndStraights(ctx);
  solveEquilibrium(ctx);
  resolveHistoryAndVias(ctx);
  finalizeDemandsAndMetrics(ctx);
  computeOverflowStats(ctx);
  exportDetourTopology(ctx);
  commitHistory(ctx);

  ctx.result.elapsed_ms = (omp_get_wtime() - ctx.start_time) * 1000.0;
  ctx.result.output_ms = ctx.result.elapsed_ms - ctx.result.prep_ms - ctx.result.topo_ms - ctx.result.solver_ms;
  return std::move(ctx.result);
}

// private

FastEgrSession::FastEgrSession(FastEgrGrid grid, int32_t num_threads) : _grid(std::move(grid)), _threads(num_threads), _work(std::make_unique<Workspace>())
{
}

void FastEgrSession::reduceScratch(std::vector<float>& horiz, std::vector<float>& vert)
{
  const int32_t num_bins = _grid.nx * _grid.ny;
  horiz.resize(num_bins);
  vert.resize(num_bins);
#pragma omp parallel num_threads(_threads)
  {
    reduceScratchInParallel(horiz, vert);
  }
}

// All workers participate, and each tile sums every logical partition in a fixed order.
void FastEgrSession::reduceScratchInParallel(std::vector<float>& horiz, std::vector<float>& vert)
{
  const int32_t num_bins = _grid.nx * _grid.ny;
  constexpr int32_t kTile = 256;
  const int32_t num_tiles = (num_bins + kTile - 1) / kTile;
#pragma omp for
  for (int32_t tile = 0; tile < num_tiles; ++tile) {
    const int32_t b0 = tile * kTile;
    const int32_t len = std::min(kTile, num_bins - b0);
    double acc_h[kTile] = {};
    double acc_v[kTile] = {};
    for (int32_t part = 0; part < _threads; ++part) {
      float* loc_h = _scratch[part].local.data() + b0;
      float* loc_v = loc_h + num_bins;
      for (int32_t i = 0; i < len; ++i) {
        acc_h[i] += loc_h[i];
        acc_v[i] += loc_v[i];
      }
      std::memset(loc_h, 0, sizeof(float) * static_cast<size_t>(len));
      std::memset(loc_v, 0, sizeof(float) * static_cast<size_t>(len));
    }
    float* dst_h = horiz.data() + b0;
    float* dst_v = vert.data() + b0;
    for (int32_t i = 0; i < len; ++i) {
      dst_h[i] = static_cast<float>(acc_h[i]);
      dst_v[i] = static_cast<float>(acc_v[i]);
    }
  }
}

void FastEgrSession::computeFootprintUsage(RefreshContext& ctx)
{
  auto& work = ctx.work;
  const auto& topo = *ctx.ext;
  const int32_t n = ctx.num_bins;
  auto& result = ctx.result;
  // Reuse the two scratch planes for A0 and Ag - A0, one occupied layer
  // at a time. Memory is independent of the number of physical layers.
  const int32_t count = ctx.use_internal ? static_cast<int32_t>(_nets.node_master.size()) : topo.num_real_pins;
  for (const auto& layer : _footprints) {
    const auto& supply = _supply.layers[layer.layer];
    const bool horizontal = supply.spec.horizontal;
    const double half = _span_tracks * supply.spec.pitch / 2;
#pragma omp parallel for num_threads(_threads)
    for (int32_t part = 0; part < _threads; ++part) {
      auto& local = _scratch[part].local;
      const int32_t end = partitionStart(part + 1, count);
      for (int32_t i = partitionStart(part, count); i < end; ++i) {
        if (ctx.use_internal ? (_nets.node_master[i] < 0 || (!_nets.node_movable.empty() && !_nets.node_movable[i]))
                             : (topo.pin_movable && !topo.pin_movable[i])) {
          continue;
        }
        const auto& f = ctx.use_internal ? layer.masters[_nets.node_master[i]] : layer.average;
        if (f.metal_area == 0) {
          continue;
        }
        const double x = ctx.use_internal ? ctx.pos_x[i] : topo.newx[i];
        const double y = ctx.use_internal ? ctx.pos_y[i] : topo.newy[i];
        auto deposit = [&](double area, double ex, double ey, float* dst) {
          if (area <= 0) {
            return;
          }
          const double xl = x + f.xl - ex, xh = x + f.xh + ex;
          const double yl = y + f.yl - ey, yh = y + f.yh + ey;
          const int32_t x0 = _grid.xToBin(xl), y0 = _grid.yToBin(yl);
          if (xl >= _grid.x_edges[x0] && yl >= _grid.y_edges[y0] && xh <= _grid.x_edges[x0 + 1] && yh <= _grid.y_edges[y0 + 1]) {
            dst[x0 * _grid.ny + y0] += area;
            return;
          }
          const double box_area = (xh - xl) * (yh - yl);
          if (box_area <= 0.0) {
            dst[x0 * _grid.ny + y0] += area;
            return;
          }
          const int32_t x1 = _grid.xToBin(xh), y1 = _grid.yToBin(yh);
          const double density = area / box_area;
          for (int32_t ix = x0; ix <= x1; ++ix) {
            const double dx = std::max(0.0, std::min(xh, _grid.x_edges[ix + 1]) - std::max(xl, _grid.x_edges[ix]));
            for (int32_t iy = y0; iy <= y1; ++iy) {
              const double dy = std::max(0.0, std::min(yh, _grid.y_edges[iy + 1]) - std::max(yl, _grid.y_edges[iy]));
              dst[ix * _grid.ny + iy] += dx * dy * density;
            }
          }
        };
        deposit(f.metal_area, 0, 0, local.data());
        deposit(f.interruption_area - f.metal_area, horizontal ? half : 0, horizontal ? 0 : half, local.data() + n);
      }
    }
    reduceScratch(work.dh, work.dv);
    auto& usage = horizontal ? result.mov_usage_h : result.mov_usage_v;
    const auto& total_cap = horizontal ? result.raw_capacity_h : result.raw_capacity_v;
    const auto& total_fix = horizontal ? result.fix_usage_h : result.fix_usage_v;
#pragma omp parallel for num_threads(_threads)
    for (int32_t b = 0; b < n; ++b) {
      if (work.dh[b] == 0 && work.dv[b] == 0) {
        continue;
      }
      const int32_t x = b / _grid.ny, y = b % _grid.ny;
      const double area = (_grid.x_edges[x + 1] - _grid.x_edges[x]) * (_grid.y_edges[y + 1] - _grid.y_edges[y]);
      const double scale = 1.0 / area;
      const double cap = supply.raw_cap[b];
      const double free = std::max(0.0, cap - supply.fix_usage[b]);
      const double metal = std::min(free, cap * work.dh[b] * scale);
      usage[b]
          = std::min(static_cast<float>(usage[b] + metal + (free - metal) * -std::expm1(-work.dv[b] * scale)), std::max(0.0f, total_cap[b] - total_fix[b]));
    }
  }
}

void FastEgrSession::computeMovablePinUsage(RefreshContext& ctx)
{
  FastEgrResult& result = ctx.result;
  const auto& topo = *ctx.ext;
  const int32_t n = ctx.num_bins;
  const int32_t pins = topo.num_real_pins;
  result.mov_usage_h.resize(n);
  result.mov_usage_v.resize(n);
  computeFootprintUsage(ctx);
  result.via_demand_h.resize(n);
  result.via_demand_v.resize(n);

  // A real pin can occur on multiple edges. Count it once, using the incident
  // directions as a static escape estimate (equal H/V probability for an L).
  const bool access = (ctx.use_internal && !_nets.pin_access.empty()) || _access_below > 0 || _access_h_only > 0 || _access_v_only > 0;
  if (access && pins > 0) {
    std::vector<uint8_t> escape(pins);
#pragma omp parallel for num_threads(_threads)
    for (int32_t e = 0; e < topo.num_edges; ++e) {
      if (isPaddingEdge(topo, e) || ctx.ignored[topo.edge_net_id[e]]) {
        continue;
      }
      const int32_t a = topo.flat_pin_from[e], b = topo.flat_pin_to[e];
      const uint8_t mask = (topo.newx[a] != topo.newx[b] ? kFastEgrAccessH : 0) | (topo.newy[a] != topo.newy[b] ? kFastEgrAccessV : 0);
      for (int32_t pin : {a, b}) {
        if (pin < pins) {
#pragma omp atomic update
          escape[pin] |= mask;
        }
      }
    }

    std::vector<double> transitions(_threads);
#pragma omp parallel for num_threads(_threads)
    for (int32_t part = 0; part < _threads; ++part) {
      auto& local = _scratch[part].local;
      const int32_t end = partitionStart(part + 1, pins);
      double count = 0;
      for (int32_t i = partitionStart(part, pins); i < end; ++i) {
        if (!escape[i]) {
          continue;
        }
        float below = _access_below, h_only = _access_h_only, v_only = _access_v_only;
        if (ctx.use_internal && !_nets.pin_access.empty()) {
          below = _nets.pin_access[i] == 0;
          h_only = _nets.pin_access[i] == kFastEgrAccessH;
          v_only = _nets.pin_access[i] == kFastEgrAccessV;
        }
        const float ph = escape[i] == 3 ? 0.5f : float(escape[i] == kFastEgrAccessH);
        const float pv = 1.0f - ph;
        // A pin below the stack always lands on the bottom layer first.
        const float h_cnt = (_bottom_layer_horizontal ? below : below * ph) + v_only * ph;
        const float v_cnt = (_bottom_layer_horizontal ? below * pv : below) + h_only * pv;
        if (h_cnt == 0 && v_cnt == 0) {
          continue;
        }
        // The wire covers half the span. Only a pass-through landing on the bottom layer needs both halves.
        const float h_demand = 0.5f * (h_cnt + (_bottom_layer_horizontal ? below * pv : 0.0f));
        const float v_demand = 0.5f * (v_cnt + (_bottom_layer_horizontal ? 0.0f : below * ph));
        const Point p{topo.newx[i], topo.newy[i], _grid.xToBin(topo.newx[i]), _grid.yToBin(topo.newy[i])};
        const int32_t b = p.ix * _grid.ny + p.iy;
        if (h_cnt > 0 && result.raw_capacity_h[b] > 1e-6f) {
          count += h_cnt;
          visitInterruption(_grid, p, true, _span_h, 0, h_demand, [&](int32_t bin, float value) { local[bin] += value; });
        }
        if (v_cnt > 0 && result.raw_capacity_v[b] > 1e-6f) {
          count += v_cnt;
          visitInterruption(_grid, p, false, _span_v, 0, v_demand, [&](int32_t bin, float value) { local[n + bin] += value; });
        }
      }
      transitions[part] = count;
    }
    result.gr_num_vias = std::accumulate(transitions.begin(), transitions.end(), 0.0);
    reduceScratch(result.via_demand_h, result.via_demand_v);
  }
  result.prep_ms = (omp_get_wtime() - ctx.start_time) * 1000.0 - ctx.pin_topo_ms;
}

void FastEgrSession::buildNetEdgesAndStraights(RefreshContext& ctx)
{
  auto& work = ctx.work;
  FastEgrResult& result = ctx.result;
  const FastEgrExternalSteinerInput& topo = *ctx.ext;
  ctx.num_edges = topo.num_edges;
  ctx.num_nets = static_cast<int32_t>(ctx.ignored.size());
  work.offsets.assign(ctx.num_nets + 1, 0);
  work.diag_offsets.assign(ctx.num_nets + 1, 0);
  result.hard_l_dir.resize(ctx.num_edges);
  result.soft_l_prob.resize(ctx.num_edges);
  work.edge_geoms.resize(ctx.num_edges);
  work.straight_offsets.assign(static_cast<size_t>(ctx.num_nets) + _threads, 0);
  work.mixed.resize(_threads);

  int32_t non_grouped = 0;
  if (ctx.num_edges > 0) {
#pragma omp parallel for num_threads(_threads) reduction(+ : non_grouped)
    for (int32_t edge_idx = 0; edge_idx < ctx.num_edges; ++edge_idx) {
      if (isPaddingEdge(topo, edge_idx)) {
        non_grouped += 1;
        continue;
      }
      if (edge_idx > 0 && topo.edge_net_id[edge_idx - 1] > topo.edge_net_id[edge_idx]) {
        non_grouped += 1;
      }
    }
  }

  const bool grouped = non_grouped == 0;
  work.raw_start.assign(ctx.num_nets, 0);
  work.raw_end.assign(ctx.num_nets, 0);
  int32_t indexed = ctx.num_edges;
  if (!grouped) {
    // Stable counting sort only for padded or unordered external input.
    for (int32_t e = 0; e < ctx.num_edges; ++e) {
      if (isPaddingEdge(topo, e)) {
        result.hard_l_dir[e] = kFastEgrDirUnknown;
        result.soft_l_prob[e] = -1.0f;
      } else {
        ++work.raw_end[topo.edge_net_id[e]];
      }
    }
    indexed = 0;
    for (int32_t net = 0; net < ctx.num_nets; ++net) {
      work.raw_start[net] = indexed;
      indexed += work.raw_end[net];
      work.raw_end[net] = work.raw_start[net];
    }
    work.sorted_edges.resize(indexed);
    for (int32_t e = 0; e < ctx.num_edges; ++e) {
      if (!isPaddingEdge(topo, e)) {
        work.sorted_edges[work.raw_end[topo.edge_net_id[e]]++] = e;
      }
    }
  }
  auto edgeAt = [&](int32_t pos) { return grouped ? pos : work.sorted_edges[pos]; };
  work.tid_net_bounds.assign(_threads + 1, 0);
  work.straight_h.resize(ctx.num_bins);
  work.straight_v.resize(ctx.num_bins);
  std::vector<std::exception_ptr> failures(_threads);
  std::atomic<bool> failed{false};

#pragma omp parallel num_threads(_threads)
  {
    if (grouped) {
#pragma omp for
      for (int32_t edge_idx = 0; edge_idx < ctx.num_edges; ++edge_idx) {
        const int32_t net_id = topo.edge_net_id[edge_idx];
        if (edge_idx == 0 || topo.edge_net_id[edge_idx - 1] != net_id) {
          work.raw_start[net_id] = edge_idx;
        }
        if (edge_idx + 1 == ctx.num_edges || topo.edge_net_id[edge_idx + 1] != net_id) {
          work.raw_end[net_id] = edge_idx + 1;
        }
      }
    }
#pragma omp single
    {
      for (int32_t part = 1; part < _threads && indexed > 0; ++part) {
        const int32_t target = partitionStart(part, indexed);
        const int32_t net = topo.edge_net_id[edgeAt(target)];
        work.tid_net_bounds[part] = net + (work.raw_start[net] < target);
      }
      work.tid_net_bounds[_threads] = ctx.num_nets;
    }

#pragma omp for
    for (int32_t part = 0; part < _threads; ++part) {
      try {
        Scratch& scratch = _scratch[part];
        auto& saved = work.mixed[part];
        saved.clear();
        const int32_t net_begin = work.tid_net_bounds[part];
        const int32_t net_end = work.tid_net_bounds[part + 1];
        for (int32_t net_idx = net_begin; net_idx < net_end; ++net_idx) {
          work.straight_offsets[net_idx + part] = static_cast<int32_t>(saved.size());
          const int32_t r0 = work.raw_start[net_idx];
          const int32_t r1 = work.raw_end[net_idx];
          if (r0 == r1) {
            continue;
          }
          if (ctx.ignored[net_idx]) {
            for (int32_t pos = r0; pos < r1; ++pos) {
              const int32_t edge_idx = edgeAt(pos);
              result.hard_l_dir[edge_idx] = kFastEgrDirUnknown;
              result.soft_l_prob[edge_idx] = -1.0f;
            }
            continue;
          }
          int32_t diag_cnt = 0;
          for (int32_t pos = r0; pos < r1; ++pos) {
            const int32_t edge_idx = edgeAt(pos);
            const int32_t u = topo.flat_pin_from[edge_idx];
            const int32_t v = topo.flat_pin_to[edge_idx];
            const double ax = topo.newx[u];
            const double ay = topo.newy[u];
            const double bx = topo.newx[v];
            const double by = topo.newy[v];
            const int32_t a_ix = _grid.xToBin(ax);
            const int32_t a_iy = _grid.yToBin(ay);
            const int32_t b_ix = _grid.xToBin(bx);
            const int32_t b_iy = _grid.yToBin(by);
            const EdgeGeom eg = makeEdgeGeom(_grid, ax, ay, bx, by, a_ix, a_iy, b_ix, b_iy);
            work.edge_geoms[edge_idx] = eg;
            const bool is_constant = ax == bx || ay == by || (a_ix == b_ix && a_iy == b_iy);
            result.hard_l_dir[edge_idx] = is_constant ? kFastEgrDirStraight : kFastEgrDirHFirst;
            result.soft_l_prob[edge_idx] = 0.5f;
            if (!is_constant) {
              ++diag_cnt;
            } else {
              ctx.depositWire(LRoute{eg, true}, 1.0f, [&](int32_t bin_idx, float weight) { scratch.add(bin_idx, weight); });
            }
          }
          scratch.flush([&](int32_t bin_idx, float weight) {
            scratch.local[bin_idx] += weight;
            if (diag_cnt > 0) {
              saved.push_back({bin_idx, weight});
            }
          });
          work.offsets[net_idx + 1] = r1 - r0;
          work.diag_offsets[net_idx + 1] = diag_cnt;
        }
        work.straight_offsets[net_end + part] = static_cast<int32_t>(saved.size());
      } catch (...) {
        failures[part] = std::current_exception();
        failed.store(true, std::memory_order_relaxed);
      }
    }
    if (!failed.load(std::memory_order_relaxed)) {
#pragma omp single
      {
        for (auto* arr : {&work.offsets, &work.diag_offsets}) {
          std::partial_sum(arr->begin(), arr->end(), arr->begin());
        }
        ctx.num_diags = work.diag_offsets.back();
        work.edges.resize(work.offsets.back());
        work.diag_geoms.resize(ctx.num_diags);
      }

#pragma omp for nowait
      for (int32_t net_idx = 0; net_idx < ctx.num_nets; ++net_idx) {
        if (work.offsets[net_idx] == work.offsets[net_idx + 1]) {
          continue;
        }
        int32_t straight_pos = work.offsets[net_idx];
        int32_t solver_pos = ctx.diagStart(net_idx);
        int32_t diag_pos = work.diag_offsets[net_idx];
        for (int32_t pos = work.raw_start[net_idx]; pos < work.raw_end[net_idx]; ++pos) {
          const int32_t edge_idx = edgeAt(pos);
          if (result.hard_l_dir[edge_idx] != kFastEgrDirStraight) {
            work.edges[solver_pos++] = edge_idx;
            work.diag_geoms[diag_pos++] = work.edge_geoms[edge_idx];
          } else {
            work.edges[straight_pos++] = edge_idx;
          }
        }
      }

      reduceScratchInParallel(work.straight_h, work.straight_v);
    }
  }
  for (const std::exception_ptr& failure : failures) {
    if (failure) {
      std::rethrow_exception(failure);
    }
  }
  result.total_diagonal_edges = ctx.num_diags;
  result.total_straight_edges = work.offsets.back() - result.total_diagonal_edges;
  result.topo_ms = (omp_get_wtime() - ctx.start_time) * 1000.0 - result.prep_ms;
}

void FastEgrSession::solveEquilibrium(RefreshContext& ctx)
{
  auto& work = ctx.work;
  const FastEgrRefreshConfig& config = ctx.config;
  FastEgrResult& result = ctx.result;
  const RouteCost cost{_grid, result, _macro_h, _macro_v, work.cost_prefix_h, work.cost_prefix_v};
  work.both_blocked.resize(config.enable_soft_z ? ctx.num_diags : 0);
  work.z_plans.clear();
  work.z_plans.resize(config.enable_soft_z ? ctx.num_diags : 0);
  work.dh.resize(ctx.num_bins);
  work.dv.resize(ctx.num_bins);
  work.ch.resize(ctx.num_bins);
  work.cv.resize(ctx.num_bins);
  work.base_h.resize(ctx.num_bins);
  work.base_v.resize(ctx.num_bins);
  work.cost_prefix_h.resize(static_cast<size_t>(_grid.nx + 1) * _grid.ny);
  work.cost_prefix_v.resize(static_cast<size_t>(_grid.nx) * (_grid.ny + 1));
  if (config.enable_soft_z) {
    work.ov_h.resize(ctx.num_bins);
    work.ov_v.resize(ctx.num_bins);
    work.ovfl_prefix_h.resize(static_cast<size_t>(_grid.nx + 1) * _grid.ny);
    work.ovfl_prefix_v.resize(static_cast<size_t>(_grid.nx) * (_grid.ny + 1));
  }

  auto binCost = [](float cap, float fix, float mov, float demand, bool macro, float* prefix) {
    if (cap <= 1e-6f) {
      if (prefix) {
        *prefix = 0;
      }
      return kMacroPenalty;
    }
    const EffectiveCapacity eff(cap, fix, mov);
    const float overflow = eff.overflow(demand);
    if (prefix) {
      *prefix = overflow / eff.norm;
    }
    const float u = std::min(20.0f, demand / eff.norm);
    const float ov = std::min(19.0f, overflow / eff.norm);
    return 10.0f * ov * ov + u * u + (macro ? kMacroPenalty : 0.0f);
  };

  constexpr double kLTemperature = 0.25;
  const int32_t num_iters = config.resolvedNumIters();
  std::vector<std::exception_ptr> failures(_threads);
  std::atomic<bool> failed{false};

#pragma omp parallel num_threads(_threads)
  {
#pragma omp for nowait
    for (int32_t i = 0; i < ctx.num_bins; ++i) {
      work.base_h[i] = work.straight_h[i] + result.via_demand_h[i];
      work.base_v[i] = work.straight_v[i] + result.via_demand_v[i];
    }

    for (int32_t iter = 0; iter <= num_iters; ++iter) {
#pragma omp for
      for (int32_t part = 0; part < _threads; ++part) {
        Scratch& scratch = _scratch[part];
        const int32_t net_begin = work.tid_net_bounds[part];
        const int32_t net_end = work.tid_net_bounds[part + 1];
        try {
          for (int32_t net_idx = net_begin; net_idx < net_end; ++net_idx) {
            const int32_t first = ctx.diagStart(net_idx);
            if (first == work.offsets[net_idx + 1]) {
              continue;
            }
            const bool is_single_edge = work.offsets[net_idx + 1] - work.offsets[net_idx] == 1;
            bool used_scratch = !is_single_edge;
            for (int32_t j = first; j < work.offsets[net_idx + 1]; ++j) {
              const int32_t edge_idx = work.edges[j];
              const int32_t diag_idx = work.diag_offsets[net_idx] + j - first;
              const EdgeGeom& eg = work.diag_geoms[diag_idx];
              float& prob = result.soft_l_prob[edge_idx];
              const LRoute h{eg, true}, v{eg, false};
              if (iter == 0) {
                const bool bh = cost.hits(eg, h) > kMacroEps;
                const bool bv = cost.hits(eg, v) > kMacroEps;
                if (config.enable_soft_z) {
                  work.both_blocked[diag_idx] = bh && bv;
                }
                if (bh != bv) {
                  prob = bv ? 1.0f : 0.0f;
                }
              } else {
                const double cost_h = cost.pathCost(eg, h);
                const double cost_v = cost.pathCost(eg, v);
                prob = 0.5f * (prob + sigmoid((cost_v - cost_h) / kLTemperature));
                if (config.enable_soft_z && eg.a_ix != eg.b_ix && eg.a_iy != eg.b_iy
                    && (work.z_plans[diag_idx] || work.both_blocked[diag_idx]
                        || (prefixCost(_grid, h, work.ovfl_prefix_h, work.ovfl_prefix_v) > 1e-4
                            && prefixCost(_grid, v, work.ovfl_prefix_h, work.ovfl_prefix_v) > 1e-4))) {
                  updateSoftPatterns(work.z_plans[diag_idx], eg, ctx.geometry(edge_idx, eg), cost, cost_h, cost_v, iter);
                }
              }
              const auto* plan = ctx.planFor(diag_idx);
              const bool dedup = !is_single_edge || plan;
              used_scratch |= dedup;
              auto deposit = [&](int32_t bin_idx, float weight) {
                if (!dedup) {
                  scratch.local[bin_idx] += weight;
                } else {
                  scratch.add(bin_idx, weight);
                }
              };
              ctx.visitRoutes(edge_idx, eg, plan, [&](const auto& route, float weight) { ctx.depositWire(route, weight, deposit); });
            }
            if (used_scratch) {
              if (!is_single_edge) {
                for (int32_t j = work.straight_offsets[net_idx + part]; j < work.straight_offsets[net_idx + part + 1]; ++j) {
                  const auto [bin_idx, constant] = work.mixed[part][j];
                  scratch.value[bin_idx] = std::min(scratch.value[bin_idx], 1.0f - constant);
                }
              }
              scratch.flush([&](int32_t bin_idx, float weight) { scratch.local[bin_idx] += weight; });
            }
          }
        } catch (...) {
          failures[part] = std::current_exception();
          failed.store(true, std::memory_order_relaxed);
        }
      }
      if (failed.load(std::memory_order_relaxed)) {
        break;
      }

      reduceScratchInParallel(work.dh, work.dv);
      if (iter < num_iters) {
#pragma omp for
        for (int32_t b = 0; b < ctx.num_bins; ++b) {
          work.ch[b] = binCost(result.raw_capacity_h[b], result.fix_usage_h[b], result.mov_usage_h[b], work.base_h[b] + work.dh[b], result.macro_block_h[b],
                               config.enable_soft_z ? &work.ov_h[b] : nullptr);
          work.cv[b] = binCost(result.raw_capacity_v[b], result.fix_usage_v[b], result.mov_usage_v[b], work.base_v[b] + work.dv[b], result.macro_block_v[b],
                               config.enable_soft_z ? &work.ov_v[b] : nullptr);
        }
        _grid.prefixInParallel(true, work.ch, work.cost_prefix_h, _threads);
        _grid.prefixInParallel(false, work.cv, work.cost_prefix_v, _threads);
        if (config.enable_soft_z) {
          _grid.prefixInParallel(true, work.ov_h, work.ovfl_prefix_h, _threads);
          _grid.prefixInParallel(false, work.ov_v, work.ovfl_prefix_v, _threads);
        }
#pragma omp barrier
      }
    }
  }
  for (const std::exception_ptr& failure : failures) {
    if (failure) {
      std::rethrow_exception(failure);
    }
  }
  result.solver_ms = (omp_get_wtime() - ctx.start_time) * 1000.0 - result.prep_ms - result.topo_ms;
}

void FastEgrSession::resolveHistoryAndVias(RefreshContext& ctx)
{
  auto& work = ctx.work;
  const FastEgrRefreshConfig& config = ctx.config;
  FastEgrResult& result = ctx.result;
  const FastEgrExternalSteinerInput& topo = *ctx.ext;

  constexpr float kDeadband = 0.1f;
  constexpr double kSteinerMatchBins = 1.5;
  work.history.resize(config.update_history ? result.total_diagonal_edges : 0);

  std::unordered_map<int32_t, int32_t> previous_slots;
  if (!result.history_reset_triggered && !_prev_net_keys.empty()) {
    previous_slots.reserve(_prev_net_keys.size());
    for (size_t i = 0; i < _prev_net_keys.size(); ++i) {
      previous_slots.emplace(_prev_net_keys[i], static_cast<int32_t>(i));
    }
  }

  int32_t matched = 0;
  int32_t flipped = 0;
  int32_t detours = 0;
  int32_t soft_z_edges = 0;
  std::vector<double> partition_bends(_threads, 0.0);

#pragma omp parallel for num_threads(_threads) reduction(+ : matched, flipped, detours, soft_z_edges)
  for (int32_t part = 0; part < _threads; ++part) {
    auto& local = _scratch[part].local;
    double bends = 0;
    auto addBends = [&](int32_t edge, const EdgeGeom& eg, const SoftPatternPlan* plan) {
      ctx.visitRoutes(edge, eg, plan, [&](const auto& route, float weight) {
        ctx.visitCorners(edge, route, [&](const Point& a, const Point& p, const Point& b) {
          bends += weight;
          visitBend(_grid, a, p, b, _span_h, _span_v, weight, [&](bool h, int32_t bin, float w) { local[(h ? 0 : ctx.num_bins) + bin] += w; });
        });
      });
    };
    for (int32_t net_idx = work.tid_net_bounds[part]; net_idx < work.tid_net_bounds[part + 1]; ++net_idx) {
      int32_t prev_slot = ctx.net_keys.empty() ? net_idx : ctx.net_keys[net_idx];
      if (!previous_slots.empty()) {
        auto it = previous_slots.find(prev_slot);
        prev_slot = it == previous_slots.end() ? -1 : it->second;
      }
      const int32_t diag_begin = ctx.diagStart(net_idx);
      // Same-bin diagonals have constant wire demand but still have one bend.
      for (int32_t j = work.offsets[net_idx]; j < diag_begin; ++j) {
        const int32_t edge_idx = work.edges[j];
        if (ctx.isDiagonal(edge_idx)) {
          addBends(edge_idx, work.edge_geoms[edge_idx], nullptr);
        }
      }
      for (int32_t j = diag_begin; j < work.offsets[net_idx + 1]; ++j) {
        const int32_t edge_idx = work.edges[j];
        const int32_t diag_idx = work.diag_offsets[net_idx] + j - diag_begin;
        const EdgeGeom& eg = work.diag_geoms[diag_idx];
        const float prob = result.soft_l_prob[edge_idx];

        if (!config.update_history && result.history_reset_triggered) {
          result.hard_l_dir[edge_idx] = prob >= 0.5f ? kFastEgrDirHFirst : kFastEgrDirVFirst;
        } else {
          const int32_t raw_u = topo.flat_pin_from[edge_idx];
          const int32_t raw_v = topo.flat_pin_to[edge_idx];
          const int32_t u = std::min(raw_u, raw_v);
          const int32_t v = std::max(raw_u, raw_v);
          const uint8_t is_real_pair = static_cast<uint8_t>(v < topo.num_real_pins);
          float key_mx = 0.0f;
          float key_my = 0.0f;
          if (!is_real_pair) {
            const double mx = (static_cast<double>(topo.newx[raw_u]) + static_cast<double>(topo.newx[raw_v])) * 0.5;
            const double my = (static_cast<double>(topo.newy[raw_u]) + static_cast<double>(topo.newy[raw_v])) * 0.5;
            key_mx = static_cast<float>(binCoordinate(_grid.x_edges, _grid.xToBin(mx), mx));
            key_my = static_cast<float>(binCoordinate(_grid.y_edges, _grid.yToBin(my), my));
          }
          PrevDiagEdge key{u, v, key_mx, key_my, 0, is_real_pair};
          int32_t old_dir = -1;
          if (!result.history_reset_triggered && prev_slot >= 0 && static_cast<size_t>(prev_slot) + 1 < _prev_net_edge_offsets.size()) {
            double limit = kSteinerMatchBins;
            for (int32_t i = _prev_net_edge_offsets[prev_slot]; i < _prev_net_edge_offsets[prev_slot + 1]; ++i) {
              const PrevDiagEdge& prev = _prev_edges[i];
              if (prev.is_real_pair != key.is_real_pair) {
                continue;
              }
              if (key.is_real_pair) {
                if (prev.u == u && prev.v == v) {
                  old_dir = prev.dir;
                  break;
                }
              } else {
                const double dist = std::hypot(prev.mid_x - key.mid_x, prev.mid_y - key.mid_y);
                if (dist <= limit) {
                  limit = dist;
                  old_dir = prev.dir;
                }
              }
            }
          }
          // History describes the bend when traversing the edge from left to right.
          const bool orient_flip = topo.newx[raw_u] > topo.newx[raw_v];
          const int32_t old_local = old_dir >= 0 && orient_flip ? 1 - old_dir : old_dir;
          const int32_t local_dir
              = old_local >= 0 && prob >= 0.5f - kDeadband && prob <= 0.5f + kDeadband ? old_local : (prob >= 0.5f ? kFastEgrDirHFirst : kFastEgrDirVFirst);
          result.hard_l_dir[edge_idx] = static_cast<int8_t>(local_dir);
          key.dir = static_cast<int8_t>(orient_flip ? 1 - local_dir : local_dir);
          if (old_local >= 0) {
            ++matched;
            if (old_local != local_dir) {
              ++flipped;
            }
          }
          if (config.update_history) {
            work.history[diag_idx] = key;
          }
        }

        const auto* plan = ctx.planFor(diag_idx);
        if (plan) {
          ++soft_z_edges;
          detours += work.both_blocked[diag_idx];
        }
        addBends(edge_idx, eg, plan);
      }
    }
    partition_bends[part] = bends;
  }
  result.expected_bends = std::accumulate(partition_bends.begin(), partition_bends.end(), 0.0);
  result.gr_num_vias += result.expected_bends;
  reduceScratch(work.ch, work.cv);
#pragma omp parallel for num_threads(_threads)
  for (int32_t b = 0; b < ctx.num_bins; ++b) {
    result.via_demand_h[b] = result.raw_capacity_h[b] > 1e-6f ? result.via_demand_h[b] + work.ch[b] : 0;
    result.via_demand_v[b] = result.raw_capacity_v[b] > 1e-6f ? result.via_demand_v[b] + work.cv[b] : 0;
  }

  result.soft_z_edge_count = soft_z_edges;
  result.flip_ratio = matched > 0 ? static_cast<float>(flipped) / matched : 0.0f;
  result.macro_detour_edge_count = detours;
}

void FastEgrSession::finalizeDemandsAndMetrics(RefreshContext& ctx)
{
  auto& work = ctx.work;
  const FastEgrRefreshConfig& config = ctx.config;
  FastEgrResult& result = ctx.result;
  const int32_t num_bins = ctx.num_bins;
  const double ref_pitch = std::max(_bottom_layer_pitch, 1e-3);

  result.wire_demand_h.resize(num_bins);
  result.overflow_h.resize(num_bins);
  result.wire_demand_v.resize(num_bins);
  result.overflow_v.resize(num_bins);
  work.util_h.resize(num_bins);
  work.util_v.resize(num_bins);
  work.overflowing_h.resize(num_bins);
  work.overflowing_v.resize(num_bins);
  if (config.compute_inflation_map) {
    result.inflation_overflow.resize(num_bins);
  }

  float max_h = 0.0f;
  float max_v = 0.0f;
  int32_t valid_h = 0;
  int32_t valid_v = 0;
  float inflation_max = result.inflation_ovfl_max;
  int32_t inflation_count = 0;
  struct alignas(64) ThreadBinSums
  {
    double est_shorts = 0.0;
    double gr_wirelength = 0.0;
    double inflation = 0.0;
  };
  std::vector<ThreadBinSums> thread_sums(_threads);

  auto finishTop1 = [&](Floats& util_buf, int32_t valid_count, float max_val, float& out_max, float& out_top1) {
    if (valid_count == 0) {
      out_max = 0.0f;
      out_top1 = 0.0f;
      return;
    }
    out_max = max_val;
    if (valid_count < num_bins) {
      int32_t write_pos = 0;
      for (int32_t i = 0; i < num_bins; ++i) {
        if (util_buf[i] >= 0.0f) {
          util_buf[write_pos++] = util_buf[i];
        }
      }
    }
    const int32_t top_count = (valid_count + 99) / 100;
    std::nth_element(util_buf.begin(), util_buf.begin() + top_count - 1, util_buf.begin() + valid_count, std::greater<float>());
    out_top1 = static_cast<float>(std::accumulate(util_buf.begin(), util_buf.begin() + top_count, 0.0) / top_count);
  };

#pragma omp parallel num_threads(_threads)
  {
#pragma omp for reduction(max : max_h, max_v, inflation_max) reduction(+ : valid_h, valid_v, inflation_count)
    for (int32_t part = 0; part < _threads; ++part) {
      ThreadBinSums local_sums;
      const int32_t end = partitionStart(part + 1, num_bins);
      for (int32_t i = partitionStart(part, num_bins); i < end; ++i) {
        const float wire_h = work.straight_h[i] + work.dh[i];
        const float wire_v = work.straight_v[i] + work.dv[i];
        const float via_h = result.via_demand_h[i], via_v = result.via_demand_v[i];
        const float cap_h = result.raw_capacity_h[i], cap_v = result.raw_capacity_v[i];
        auto finishAxis = [&](bool horizontal, float cap, float wire, float via, float& max_util, int32_t& valid) {
          const float fix = (horizontal ? result.fix_usage_h : result.fix_usage_v)[i];
          const float mov = (horizontal ? result.mov_usage_h : result.mov_usage_v)[i];
          const float raw = EffectiveCapacity(cap, fix, mov).overflow(wire + via);
          (horizontal ? result.wire_demand_h : result.wire_demand_v)[i] = wire;
          (horizontal ? result.overflow_h : result.overflow_v)[i] = raw;
          float& util = (horizontal ? work.util_h : work.util_v)[i];
          util = -1.0f;
          if (cap > 1e-6f) {
            util = (fix + mov + wire + via) / cap;
            max_util = std::max(max_util, util);
            ++valid;
          }
          return (horizontal ? result.macro_block_h : result.macro_block_v)[i] ? 0.0f : raw;
        };
        const float ovfl_h = finishAxis(true, cap_h, wire_h, via_h, max_h, valid_h);
        const float ovfl_v = finishAxis(false, cap_v, wire_v, via_v, max_v, valid_v);
        const int32_t x = i / _grid.ny;
        const int32_t y = i % _grid.ny;
        const double dx = _grid.x_edges[x + 1] - _grid.x_edges[x];
        const double dy = _grid.y_edges[y + 1] - _grid.y_edges[y];
        const int32_t is_ovfl = (ovfl_h > 0.0f || ovfl_v > 0.0f) ? 1 : 0;
        work.overflowing_h[i] = ovfl_h > 0.0f;
        work.overflowing_v[i] = ovfl_v > 0.0f;
        local_sums.est_shorts += ovfl_h * (0.5 * dx / ref_pitch) + ovfl_v * (0.5 * dy / ref_pitch) + (is_ovfl ? std::max(via_h, via_v) : 0.0f);
        local_sums.gr_wirelength += wire_h * dx + wire_v * dy;
        if (!config.compute_inflation_map) {
          continue;
        }
        const float global_ovfl = std::max(cap_h > 1e-6f ? ovfl_h / cap_h : 0.0f, cap_v > 1e-6f ? ovfl_v / cap_v : 0.0f);
        result.inflation_overflow[i] = global_ovfl;
        inflation_max = std::max(inflation_max, global_ovfl);
        inflation_count += global_ovfl > 0.0f ? 1 : 0;
        local_sums.inflation += global_ovfl;
      }
      thread_sums[part] = local_sums;
    }

#pragma omp sections
    {
#pragma omp section
      {
        finishTop1(work.util_h, valid_h, max_h, result.h_util_max, result.h_util_top1pct);
      }
#pragma omp section
      {
        finishTop1(work.util_v, valid_v, max_v, result.v_util_max, result.v_util_top1pct);
      }
    }
  }

  double est_shorts_sum = 0.0;
  double gr_wirelength_sum = 0.0;
  double inflation_sum = 0.0;
  for (int32_t t = 0; t < _threads; ++t) {
    est_shorts_sum += thread_sums[t].est_shorts;
    gr_wirelength_sum += thread_sums[t].gr_wirelength;
    inflation_sum += thread_sums[t].inflation;
  }
  result.est_shorts += est_shorts_sum;
  result.gr_wirelength += gr_wirelength_sum;
  result.inflation_ovfl_max = inflation_max;
  result.inflation_ovfl_bin_ratio = static_cast<float>(inflation_count) / num_bins;
  result.inflation_ovfl_mean = static_cast<float>(inflation_sum / num_bins);
}

void FastEgrSession::computeOverflowStats(RefreshContext& ctx)
{
  auto& work = ctx.work;
  FastEgrResult& result = ctx.result;
  work.overflow_h.resize(static_cast<size_t>(_grid.nx + 1) * _grid.ny);
  work.overflow_v.resize(static_cast<size_t>(_grid.nx) * (_grid.ny + 1));

  int32_t overflow_nets = 0;
#pragma omp parallel num_threads(_threads) reduction(+ : overflow_nets)
  {
    _grid.prefixInParallel(true, work.overflowing_h, work.overflow_h, _threads);
    _grid.prefixInParallel(false, work.overflowing_v, work.overflow_v, _threads);
#pragma omp barrier
#pragma omp for
    for (int32_t net = 0; net < ctx.num_nets; ++net) {
      bool hit = false;
      const int32_t first = ctx.diagStart(net);
      for (int32_t j = work.offsets[net]; j < work.offsets[net + 1] && !hit; ++j) {
        const int32_t edge = work.edges[j];
        const EdgeGeom& eg = work.edge_geoms[edge];
        if (j < first && !ctx.isDiagonal(edge)) {
          hit = prefixCost(_grid, LRoute{eg, true}, work.overflow_h, work.overflow_v) > 0;
          continue;
        }
        const auto* plan = j < first ? nullptr : ctx.planFor(work.diag_offsets[net] + j - first);
        ctx.visitRoutes(edge, eg, plan, [&](const auto& route, float weight) {
          if (hit || prefixCost(_grid, route, work.overflow_h, work.overflow_v) > 0) {
            hit = true;
            return;
          }
          ctx.visitCorners(edge, route, [&](const Point& a, const Point& p, const Point& b) {
            visitBend(_grid, a, p, b, _span_h, _span_v, weight, [&](bool h, int32_t bin, float w) {
              hit |= w > 0
                     && (h ? work.overflowing_h[bin] && result.raw_capacity_h[bin] > 1e-6f : work.overflowing_v[bin] && result.raw_capacity_v[bin] > 1e-6f);
            });
          });
        });
      }
      overflow_nets += hit;
    }
  }
  result.num_overflow_nets = overflow_nets;
}

void FastEgrSession::exportDetourTopology(RefreshContext& ctx)
{
  auto& work = ctx.work;
  const FastEgrRefreshConfig& config = ctx.config;
  FastEgrResult& result = ctx.result;
  if (!config.return_topology) {
    Floats().swap(result.steiner_x);
    Floats().swap(result.steiner_y);
    std::vector<int32_t>().swap(result.edge_from);
    std::vector<int32_t>().swap(result.edge_to);
    std::vector<int32_t>().swap(result.edge_net_id);
  } else if (result.soft_z_edge_count > 0) {
    for (int32_t net_idx = 0; net_idx < ctx.num_nets; ++net_idx) {
      const int32_t diag_begin = ctx.diagStart(net_idx);
      for (int32_t j = diag_begin; j < work.offsets[net_idx + 1]; ++j) {
        const int32_t diag_idx = work.diag_offsets[net_idx] + j - diag_begin;
        const auto* plan = ctx.planFor(diag_idx);
        if (!plan || plan->cands[0].split < 0) {
          continue;
        }
        const auto& rep = plan->cands[0];
        const int32_t edge_idx = work.edges[j];
        const Path path = ctx.geometry(edge_idx, work.diag_geoms[diag_idx]).route(rep.horizontal, rep.split, _grid);
        result.z_edge_indices.push_back(edge_idx);
        for (const RouteSegment& leg : path) {
          result.z_seg_edge_idx.push_back(edge_idx);
          result.z_seg_x1.push_back(static_cast<float>(leg.a.x));
          result.z_seg_y1.push_back(static_cast<float>(leg.a.y));
          result.z_seg_x2.push_back(static_cast<float>(leg.b.x));
          result.z_seg_y2.push_back(static_cast<float>(leg.b.y));
        }
      }
    }
  }
  if (!config.return_soft_l_prob) {
    result.soft_l_prob.clear();
  }
  if (!config.return_hard_l_dir) {
    result.hard_l_dir.clear();
  }
}

void FastEgrSession::commitHistory(RefreshContext& ctx)
{
  auto& work = ctx.work;
  if (!ctx.config.update_history) {
    return;
  }
  Floats next_x;
  Floats next_y;
  if (ctx.pos_count > 0) {
    next_x.assign(ctx.pos_x, ctx.pos_x + ctx.pos_count);
    next_y.assign(ctx.pos_y, ctx.pos_y + ctx.pos_count);
  }
  _prev_source = ctx.source;
  _prev_node_x = std::move(next_x);
  _prev_node_y = std::move(next_y);
  _has_prev_pos = true;
  _prev_net_keys = std::move(ctx.net_keys);
  _prev_edges.swap(work.history);
  _prev_net_edge_offsets.swap(work.diag_offsets);
}

}  // namespace irt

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
#include <cmath>
#include <cstring>
#include <exception>
#include <limits>
#include <numeric>
#include <stdexcept>
#include <tuple>
#include <unordered_map>

#include "FixedRouting.h"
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

double unionArea(const std::vector<Rect>& rects)
{
  if (rects.empty()) {
    return 0.0;
  }
  if (rects.size() == 1) {
    const Rect& rect = rects.front();
    return (rect.xh - rect.xl) * (rect.yh - rect.yl);
  }
  std::vector<SweepEvent> events;
  std::vector<double> ys;
  events.reserve(rects.size() * 2);
  ys.reserve(rects.size() * 2);
  for (const Rect& rect : rects) {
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

double unionMacroSpan(const std::vector<Rect>& rects, bool horizontal)
{
  std::vector<std::pair<double, double>> intervals;
  for (const Rect& rect : rects) {
    if (rect.is_hard_macro) {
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
  const int32_t num_blocks = std::min(num_nets, std::max(num_threads, num_threads * 4));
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
        chunk.edge_from.reserve(est_nets * 2);
        chunk.edge_to.reserve(est_nets * 2);
        chunk.edge_net_id.reserve(est_nets * 2);
        chunk.steiner_x.reserve(est_nets / 2);
        chunk.steiner_y.reserve(est_nets / 2);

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
              mid_id = -1 - static_cast<int32_t>(chunk.steiner_x.size());
              chunk.steiner_x.push_back(mx);
              chunk.steiner_y.push_back(my);
            }
            for (int32_t k = 0; k < 3; ++k) {
              const int32_t pid = std::get<2>(*by_y[k]);
              if (pid != mid_id) {
                addEdge(pid, mid_id);
              }
            }
          };

          // Direct edge for 2-pin nets.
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

          // Median Steiner point for 3-pin nets.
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
              vertex_ids[i] = -1 - static_cast<int32_t>(chunk.steiner_x.size());
              chunk.steiner_x.push_back(px);
              chunk.steiner_y.push_back(py);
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
  std::vector<size_t> vertex_offsets(num_blocks + 1, base_vertices);
  std::vector<size_t> edge_offsets(num_blocks + 1, 0);
  for (int32_t b = 0; b < num_blocks; ++b) {
    vertex_offsets[b + 1] = vertex_offsets[b] + chunks[b].steiner_x.size();
    edge_offsets[b + 1] = edge_offsets[b] + chunks[b].edge_from.size();
  }
  const size_t total_vertices = vertex_offsets.back();
  const size_t total_edges = edge_offsets.back();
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
                                                       const std::vector<FastEgrStaticObsRect>& obstacles, int32_t num_threads, bool exact_track_clearance)
{
  num_threads = std::max(1, num_threads);
  FastEgrSupply supply;
  const int32_t num_bins = grid.nx * grid.ny;
  for (auto* arr : {&supply.raw_capacity_h, &supply.raw_capacity_v, &supply.fix_usage_h, &supply.fix_usage_v}) {
    arr->resize(num_bins);
  }
  supply.macro_block_h.resize(num_bins);
  supply.macro_block_v.resize(num_bins);
  supply.bottom_layer_pitch = layers.empty() ? 0.0 : layers.front().pitch;
  supply.bottom_layer_horizontal = !layers.empty() && layers.front().horizontal;
  supply.bottom_layer_raw_cap.resize(num_bins);
  supply.bottom_avail_ratio.assign(num_bins, 1.0f);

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
    const auto [horizontal, pitch, spacing, min_width] = layers[layer_idx];
    if (!std::isfinite(pitch) || !(pitch > 0.0) || !std::isfinite(spacing) || !(spacing >= 0.0) || !std::isfinite(min_width) || !(min_width >= 0.0)) {
      throw std::invalid_argument("Invalid layer pitch/spacing");
    }
    const double pad_par = spacing / 2.0;
    const double pad_perp = (exact_track_clearance && min_width > 0.0) ? (spacing + 0.5 * min_width) : pad_par;
    const double pad_x = horizontal ? pad_par : pad_perp;
    const double pad_y = horizontal ? pad_perp : pad_par;
    std::vector<std::vector<Rect>> clipped(num_bins);
    for (const Rect* ptr : by_layer[layer_idx]) {
      Rect rect = *ptr;
      if (!(rect.xl < rect.xh && rect.yl < rect.yh)) {
        continue;
      }
      rect.xl -= pad_x;
      rect.yl -= pad_y;
      rect.xh += pad_x;
      rect.yh += pad_y;
      if (rect.xh <= grid.x_edges.front() || rect.xl >= grid.x_edges.back() || rect.yh <= grid.y_edges.front() || rect.yl >= grid.y_edges.back()) {
        continue;
      }
      for (int32_t x = grid.xToBin(rect.xl); x <= grid.xToBin(rect.xh); ++x) {
        for (int32_t y = grid.yToBin(rect.yl); y <= grid.yToBin(rect.yh); ++y) {
          const Rect box{
              static_cast<int32_t>(layer_idx),        std::max(grid.x_edges[x], rect.xl),     std::max(grid.y_edges[y], rect.yl),
              std::min(grid.x_edges[x + 1], rect.xh), std::min(grid.y_edges[y + 1], rect.yh), rect.is_hard_macro,
          };
          if (box.xl < box.xh && box.yl < box.yh) {
            clipped[x * grid.ny + y].push_back(box);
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
        const double macro = std::clamp(unionMacroSpan(clipped[bin_idx], horizontal) / perp, 0.0, 1.0);
        const double blocked = std::clamp(std::max(macro, unionArea(clipped[bin_idx]) / (width * height)), 0.0, 1.0);
        (horizontal ? supply.raw_capacity_h : supply.raw_capacity_v)[bin_idx] += cap;
        (horizontal ? supply.fix_usage_h : supply.fix_usage_v)[bin_idx] += cap * blocked;
        (horizontal ? free_h : free_v)[bin_idx] += (1.0 - blocked) * cap;
        (horizontal ? supply.macro_block_h : supply.macro_block_v)[bin_idx] |= static_cast<uint8_t>(macro > 0.0);
        if (layer_idx == 0) {
          supply.bottom_layer_raw_cap[bin_idx] = static_cast<float>(cap);
          supply.bottom_avail_ratio[bin_idx] = static_cast<float>(1.0 - blocked);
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
    layer_id_map[layer] = static_cast<int32_t>(layers.size());
    layers.push_back({horizontal, pitch, std::max(0.0, spacing), std::max(0.0, static_cast<double>(layer->get_min_width()))});
  }

  auto pushRect = [&](idb::IdbLayer* layer, const idb::IdbRect* rect, bool is_macro) {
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
      });
    }
  };
  auto pushShape = [&](idb::IdbLayerShape* shape, bool is_macro) {
    if (shape == nullptr) {
      return;
    }
    auto it = layer_id_map.find(shape->get_layer());
    if (it == layer_id_map.end()) {
      return;
    }
    for (auto* rect : shape->get_rect_list()) {
      if (rect != nullptr && rect->get_high_x() > rect->get_low_x() && rect->get_high_y() > rect->get_low_y()) {
        rects.push_back({
            it->second,
            static_cast<double>(rect->get_low_x()),
            static_cast<double>(rect->get_low_y()),
            static_cast<double>(rect->get_high_x()),
            static_cast<double>(rect->get_high_y()),
            is_macro,
        });
      }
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
  const auto pushFixed = [&](auto* wires) {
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
            pushRect(layer, &rect, false);
          }
        }
      }
    }
  };
  if (auto* special_nets = design->get_special_net_list()) {
    for (auto* net : special_nets->get_net_list()) {
      if (net && net->get_wire_list()) {
        pushFixed(net->get_wire_list());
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
      pushFixed(net->get_special_wire_list());
    }
    if (net->get_wire_list()->get_num() && (net->get_wire_list()->has_fixed_wire() || !routeSignal(net) || countNetPins(net) <= 1)) {
      pushFixed(net->get_wire_list());
    }
  }
  if (config.build_netlist_from_idb) {
    instance_node_map.reserve(instances.size());
    netlist.node_x.reserve(instances.size());
    netlist.node_y.reserve(instances.size());
    netlist.node_movable.reserve(instances.size());
    size_t pin_count = 0;
    for (auto* net : signals) {
      if (routeSignal(net)) {
        const int32_t np = countNetPins(net);
        if (np >= 2) {
          pin_count += static_cast<size_t>(np);
        }
      }
    }
    if (pin_count > INT32_MAX || instances.size() > INT32_MAX || signals.size() >= INT32_MAX) {
      throw std::length_error("Netlist exceeds 32-bit indices");
    }
    netlist.offsets.reserve(signals.size() + 1);
    netlist.pin_node.reserve(pin_count);
    netlist.pin_x.reserve(pin_count);
    netlist.pin_y.reserve(pin_count);
  }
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
    if (config.build_netlist_from_idb) {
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
        for (auto* rect : routing_blockage->get_rect_list()) {
          pushRect(routing_blockage->get_layer(), rect, false);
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
              netlist.pin_x.push_back(static_cast<float>(coord->get_x()) - (node_idx < 0 ? 0.0f : netlist.node_x[node_idx]));
              netlist.pin_y.push_back(static_cast<float>(coord->get_y()) - (node_idx < 0 ? 0.0f : netlist.node_y[node_idx]));
            }
          }
        }
        if (netlist.pin_node.size() - pin_start < 2) {
          netlist.pin_node.resize(pin_start);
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

bool isNonZeroSegment(const RouteSegment& seg)
{
  return std::abs(seg.a.x - seg.b.x) > 1e-9 || std::abs(seg.a.y - seg.b.y) > 1e-9;
}

struct Path
{
  RouteSegment legs[5];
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

  Path routeDetour(bool horizontal, int32_t split, int32_t trunk_a, int32_t trunk_b, const FastEgrGrid& grid) const
  {
    if (split < 0 || (trunk_a < 0 && trunk_b < 0)) {
      return route(horizontal, split, grid);
    }
    Path out{};
    out.count = 0;
    if (horizontal) {
      const double mid_x = (grid.x_edges[split] + grid.x_edges[split + 1]) * 0.5;
      const int32_t iya = trunk_a >= 0 ? trunk_a : a.iy;
      const int32_t iyb = trunk_b >= 0 ? trunk_b : b.iy;
      const double ya = iya == a.iy ? a.y : (grid.y_edges[iya] + grid.y_edges[iya + 1]) * 0.5;
      const double yb = iyb == b.iy ? b.y : (grid.y_edges[iyb] + grid.y_edges[iyb + 1]) * 0.5;
      const Point pa{a.x, ya, a.ix, iya};
      const Point pm1{mid_x, ya, split, iya};
      const Point pm2{mid_x, yb, split, iyb};
      const Point pb{b.x, yb, b.ix, iyb};
      if (iya != a.iy) {
        out.legs[out.count++] = {false, a, pa};
      }
      out.legs[out.count++] = {true, pa, pm1};
      if (iya != iyb || std::abs(ya - yb) > 1e-9) {
        out.legs[out.count++] = {false, pm1, pm2};
      }
      out.legs[out.count++] = {true, pm2, pb};
      if (iyb != b.iy) {
        out.legs[out.count++] = {false, pb, b};
      }
    } else {
      const double mid_y = (grid.y_edges[split] + grid.y_edges[split + 1]) * 0.5;
      const int32_t ixa = trunk_a >= 0 ? trunk_a : a.ix;
      const int32_t ixb = trunk_b >= 0 ? trunk_b : b.ix;
      const double xa = ixa == a.ix ? a.x : (grid.x_edges[ixa] + grid.x_edges[ixa + 1]) * 0.5;
      const double xb = ixb == b.ix ? b.x : (grid.x_edges[ixb] + grid.x_edges[ixb + 1]) * 0.5;
      const Point pa{xa, a.y, ixa, a.iy};
      const Point pm1{xa, mid_y, ixa, split};
      const Point pm2{xb, mid_y, ixb, split};
      const Point pb{xb, b.y, ixb, b.iy};
      if (ixa != a.ix) {
        out.legs[out.count++] = {true, a, pa};
      }
      out.legs[out.count++] = {false, pa, pm1};
      if (ixa != ixb || std::abs(xa - xb) > 1e-9) {
        out.legs[out.count++] = {true, pm1, pm2};
      }
      out.legs[out.count++] = {false, pm2, pb};
      if (ixb != b.ix) {
        out.legs[out.count++] = {true, pb, b};
      }
    }
    return out;
  }
};

FastEgrSpan segmentSpan(const FastEgrGrid& grid, RouteSegment seg)
{
  if (seg.horizontal) {
    return grid.span(true, seg.a.x, seg.b.x, seg.a.iy, seg.a.ix, seg.b.ix);
  }
  return grid.span(false, seg.a.y, seg.b.y, seg.a.ix, seg.a.iy, seg.b.iy);
}

template <class T>
double pathPrefixCost(const FastEgrGrid& grid, const Path& path, const std::vector<T>& h_prefix, const std::vector<T>& v_prefix)
{
  double sum = 0.0;
  for (const RouteSegment& seg : path) {
    sum += grid.cost(segmentSpan(grid, seg), seg.horizontal ? 0 : seg.a.ix, seg.horizontal ? h_prefix : v_prefix);
  }
  return sum;
}

double endpointMacroFrac(const Geometry& geom, const FastEgrGrid& grid, const Path& path, const std::vector<uint8_t>& macro_block_h,
                         const std::vector<uint8_t>& macro_block_v)
{
  const int32_t bin_a = geom.a.ix * grid.ny + geom.a.iy;
  const int32_t bin_b = geom.b.ix * grid.ny + geom.b.iy;
  double frac = 0.0;
  for (const RouteSegment& seg : path) {
    const auto& macro_block = seg.horizontal ? macro_block_h : macro_block_v;
    if (!macro_block[bin_a] && !macro_block[bin_b]) {
      continue;
    }
    const FastEgrSpan sp = segmentSpan(grid, seg);
    if (macro_block[bin_a]) {
      if (sp.first == bin_a) {
        frac += sp.left;
      } else if (sp.last == bin_a) {
        frac += sp.right;
      }
    }
    if (bin_b != bin_a && macro_block[bin_b]) {
      if (sp.first == bin_b) {
        frac += sp.left;
      } else if (sp.last == bin_b) {
        frac += sp.right;
      }
    }
  }
  return frac;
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

struct MacroEval
{
  const std::vector<int32_t>& macro_prefix_h;
  const std::vector<int32_t>& macro_prefix_v;
  const std::vector<uint8_t>& macro_block_h;
  const std::vector<uint8_t>& macro_block_v;
  bool exempt_endpoints = false;
  float w_macro = 100.0f;

  double hits(const Geometry& geom, const FastEgrGrid& grid, const Path& path) const
  {
    double hit_count = pathPrefixCost(grid, path, macro_prefix_h, macro_prefix_v);
    if (exempt_endpoints) {
      hit_count = std::max(0.0, hit_count - endpointMacroFrac(geom, grid, path, macro_block_h, macro_block_v));
    }
    return hit_count;
  }

  double pathCost(const Geometry& geom, const FastEgrGrid& grid, const Path& path, const std::vector<double>& cost_prefix_h,
                  const std::vector<double>& cost_prefix_v) const
  {
    double total_cost = pathPrefixCost(grid, path, cost_prefix_h, cost_prefix_v);
    if (exempt_endpoints) {
      total_cost = std::max(0.0, total_cost - static_cast<double>(w_macro) * endpointMacroFrac(geom, grid, path, macro_block_h, macro_block_v));
    }
    return total_cost;
  }

  double lEndpointMacroFrac(const EdgeGeom& eg, const FastEgrGrid& grid, bool h_first) const
  {
    const int32_t ny = grid.ny;
    const int32_t bin_a = eg.a_ix * ny + eg.a_iy;
    const int32_t bin_b = eg.b_ix * ny + eg.b_iy;
    double frac = 0.0;
    if (macro_block_h[bin_a] || macro_block_h[bin_b]) {
      const FastEgrSpan sp = eg.hSpan(h_first ? eg.a_iy : eg.b_iy, ny);
      if (macro_block_h[bin_a]) {
        if (sp.first == bin_a) {
          frac += sp.left;
        } else if (sp.last == bin_a) {
          frac += sp.right;
        }
      }
      if (bin_b != bin_a && macro_block_h[bin_b]) {
        if (sp.first == bin_b) {
          frac += sp.left;
        } else if (sp.last == bin_b) {
          frac += sp.right;
        }
      }
    }
    if (macro_block_v[bin_a] || macro_block_v[bin_b]) {
      const FastEgrSpan sp = eg.vSpan(h_first ? eg.b_ix : eg.a_ix, ny);
      if (macro_block_v[bin_a]) {
        if (sp.first == bin_a) {
          frac += sp.left;
        } else if (sp.last == bin_a) {
          frac += sp.right;
        }
      }
      if (bin_b != bin_a && macro_block_v[bin_b]) {
        if (sp.first == bin_b) {
          frac += sp.left;
        } else if (sp.last == bin_b) {
          frac += sp.right;
        }
      }
    }
    return frac;
  }

  template <class T>
  double lRawCost(const EdgeGeom& eg, const FastEgrGrid& grid, bool h_first, const std::vector<T>& pref_h, const std::vector<T>& pref_v) const
  {
    const int32_t ny = grid.ny;
    const int32_t h_row = h_first ? eg.a_iy : eg.b_iy;
    const int32_t v_col = h_first ? eg.b_ix : eg.a_ix;
    return grid.cost(eg.hSpan(h_row, ny), 0, pref_h) + grid.cost(eg.vSpan(v_col, ny), v_col, pref_v);
  }

  double lHits(const EdgeGeom& eg, const FastEgrGrid& grid, bool h_first) const
  {
    double hit_count = lRawCost(eg, grid, h_first, macro_prefix_h, macro_prefix_v);
    if (exempt_endpoints) {
      hit_count = std::max(0.0, hit_count - lEndpointMacroFrac(eg, grid, h_first));
    }
    return hit_count;
  }

  double lPathCost(const EdgeGeom& eg, const FastEgrGrid& grid, bool h_first, const std::vector<double>& cost_prefix_h,
                   const std::vector<double>& cost_prefix_v) const
  {
    double total_cost = lRawCost(eg, grid, h_first, cost_prefix_h, cost_prefix_v);
    if (exempt_endpoints) {
      total_cost = std::max(0.0, total_cost - static_cast<double>(w_macro) * lEndpointMacroFrac(eg, grid, h_first));
    }
    return total_cost;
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

std::array<std::pair<int32_t, double>, 2> pinBilinearWeights(const std::vector<double>& edges, int32_t bin_idx, double coord)
{
  auto center = [&](int32_t k) { return (edges[k] + edges[k + 1]) * 0.5; };
  const int32_t max_bin = static_cast<int32_t>(edges.size()) - 2;
  const int32_t lo = std::clamp(bin_idx - static_cast<int32_t>(coord < center(bin_idx)), 0, max_bin);
  const int32_t hi = std::min(lo + 1, max_bin);
  const double frac = lo == hi ? 0.0 : std::clamp((coord - center(lo)) / (center(hi) - center(lo)), 0.0, 1.0);
  return {{{lo, 1.0 - frac}, {hi, frac}}};
}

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
                                          bool& has_padding, int32_t num_threads)
{
  int64_t num_nets = 0;
  int32_t bad_endpoint = 0;
  int32_t bad_net = 0;
  int32_t pad_flag = 0;
#pragma omp parallel for num_threads(num_threads) reduction(| : bad_endpoint, bad_net, pad_flag) reduction(max : num_nets)
  for (int32_t edge_idx = 0; edge_idx < topo.num_edges; ++edge_idx) {
    const int32_t u = topo.flat_pin_from[edge_idx];
    const int32_t v = topo.flat_pin_to[edge_idx];
    const int32_t net_id = topo.edge_net_id[edge_idx];
    if (u < -1 || u >= topo.num_vertices || v < -1 || v >= topo.num_vertices) {
      bad_endpoint = 1;
    } else if (net_id < -1) {
      bad_net = 1;
    } else if (u == -1 || v == -1 || net_id == -1) {
      pad_flag = 1;
    } else {
      num_nets = std::max(num_nets, static_cast<int64_t>(net_id) + 1);
    }
  }
  require(!bad_endpoint, "Invalid edge endpoint");
  require(!bad_net, "Invalid edge net id");
  if (pad_flag) {
    has_padding = true;
  }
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

struct EdgeState
{
  int32_t split = -1;
  bool horizontal_z = false;
  bool both_blocked = false;
  bool straight_blocked = false;
  bool is_outbox_u = false;
  bool is_congestion_z = false;
  int32_t trunk_a = -1;
  int32_t trunk_b = -1;
};

double pathLengthBins(const FastEgrGrid& grid, const Path& path)
{
  double length = 0.0;
  for (const RouteSegment& leg : path) {
    const FastEgrSpan sp = segmentSpan(grid, leg);
    length += sp.left + (sp.last == sp.first ? 0.0 : sp.right + (sp.last - sp.first) / sp.stride - 1);
  }
  return length;
}

constexpr int32_t kMaxOutboxCands = 12;
constexpr int32_t kMaxTrunks = 6;
constexpr int32_t kMaxPatternCands = 12;

struct OutboxCand
{
  double hits = 0.0;
  int32_t distance = 0;
  int32_t split = -1;
  bool horizontal = false;
  int8_t side = 0;
  double weight = 0.0;
  auto rank() const { return std::tie(hits, distance, horizontal, split); }
};

struct TrunkSpread
{
  struct Entry
  {
    int32_t coord = -1;
    double weight = 0.0;
  };
  std::array<Entry, kMaxTrunks> entries;
  int32_t count = 0;
  int32_t best_coord = -1;
  uint8_t side_mask = 0;
};

inline uint8_t outboxSideBit(int8_t side)
{
  return side < 0 ? 1u : (side > 0 ? 2u : 0u);
}

struct OutboxPlan
{
  std::array<OutboxCand, kMaxOutboxCands> channels;
  int32_t count = 0;
  double base_hits = 0.0;
  bool trunk_axis = true;
  TrunkSpread ta;
  TrunkSpread tb;

  void insert(OutboxCand cand)
  {
    int32_t idx = count;
    while (idx > 0 && cand.rank() < channels[idx - 1].rank()) {
      if (idx < kMaxOutboxCands) {
        channels[idx] = channels[idx - 1];
      }
      --idx;
    }
    if (idx < kMaxOutboxCands) {
      channels[idx] = cand;
      count = std::min(count + 1, kMaxOutboxCands);
    }
  }

  template <class F>
  void visit(const Geometry& geom, const FastEgrGrid& grid, F&& apply) const
  {
    for (int32_t i = 0; i < count; ++i) {
      const OutboxCand& cand = channels[i];
      if (cand.weight <= 1e-6) {
        continue;
      }
      const uint8_t bit = outboxSideBit(cand.side);
      const bool use_a = cand.horizontal == trunk_axis && (ta.side_mask & bit) && ta.count > 0;
      const bool use_b = cand.horizontal == trunk_axis && (tb.side_mask & bit) && tb.count > 0;
      if (use_a || use_b) {
        const int32_t na = use_a ? ta.count : 1;
        const int32_t nb = use_b ? tb.count : 1;
        for (int32_t ia = 0; ia < na; ++ia) {
          const int32_t ca = use_a ? ta.entries[ia].coord : -1;
          const double wa = use_a ? ta.entries[ia].weight : 1.0;
          if (wa <= 1e-6) {
            continue;
          }
          for (int32_t ib = 0; ib < nb; ++ib) {
            const int32_t cb = use_b ? tb.entries[ib].coord : -1;
            const double wb = use_b ? tb.entries[ib].weight : 1.0;
            const double weight = cand.weight * wa * wb;
            if (weight > 1e-6) {
              apply(geom.routeDetour(cand.horizontal, cand.split, ca, cb, grid), static_cast<float>(weight));
            }
          }
        }
      } else {
        apply(geom.route(cand.horizontal, cand.split, grid), static_cast<float>(cand.weight));
      }
    }
  }
};

struct PatternCand
{
  int32_t split = -1;
  bool horizontal = true;
  double weight = 0.0;
};

struct SoftPatternPlan
{
  std::array<PatternCand, kMaxPatternCands> cands;
  int32_t count = 0;
  int32_t best_idx = 0;

  template <class F>
  void visit(const Geometry& geom, const FastEgrGrid& grid, F&& apply) const
  {
    for (int32_t i = 0; i < count; ++i) {
      if (cands[i].weight > 1e-6) {
        apply(geom.route(cands[i].horizontal, cands[i].split, grid), static_cast<float>(cands[i].weight));
      }
    }
  }
};

OutboxPlan collectOutboxCandidates(const Geometry& geom, const FastEgrGrid& grid, const FastEgrRefreshConfig& config, const MacroEval& macro_eval,
                                   double base_hits)
{
  OutboxPlan plan{};
  plan.base_hits = base_hits;
  const int32_t max_channels = std::max(1, config.outbox_u_max_channels);
  for (bool horizontal : {true, false}) {
    const int32_t a = horizontal ? geom.a.ix : geom.a.iy;
    const int32_t b = horizontal ? geom.b.ix : geom.b.iy;
    const int32_t dim = horizontal ? grid.nx : grid.ny;
    for (int32_t step : {-1, 1}) {
      const int32_t origin = step < 0 ? std::min(a, b) : std::max(a, b);
      int32_t free_channels = 0;
      OutboxCand best{std::numeric_limits<double>::infinity(), 0, -1, horizontal, static_cast<int8_t>(step)};
      for (int32_t m = origin + step; m >= 0 && m < dim && std::abs(m - origin) <= config.max_outbox_detour_bins; m += step) {
        const OutboxCand cand{macro_eval.hits(geom, grid, geom.route(horizontal, m, grid)), std::abs(m - origin), m, horizontal, static_cast<int8_t>(step)};
        if (cand.hits >= base_hits - 1e-4) {
          continue;
        }
        if (cand.hits <= 1e-6) {
          plan.insert(cand);
          if (++free_channels == max_channels) {
            break;
          }
        } else if (cand.rank() < best.rank()) {
          best = cand;
        }
      }
      if (free_channels == 0 && best.split >= 0) {
        plan.insert(best);
      }
    }
  }
  return plan;
}

void updateTrunkSpread(TrunkSpread& spread, bool is_a, bool horizontal, int32_t rep_split, int32_t far_split, int32_t opp_far_split, uint8_t rep_bit,
                       uint8_t opp_bit, const Geometry& geom, const FastEgrGrid& grid, const FastEgrRefreshConfig& config,
                       const std::vector<double>& cost_prefix_h, const std::vector<double>& cost_prefix_v, const std::vector<double>& ovfl_prefix_h,
                       const std::vector<double>& ovfl_prefix_v, const MacroEval& macro_eval, double alpha, int32_t max_keep)
{
  const Point& end_pt = is_a ? geom.a : geom.b;
  const Point& other_pt = is_a ? geom.b : geom.a;
  const int32_t orig = horizontal ? end_pt.iy : end_pt.ix;
  const int32_t other_orth = horizontal ? other_pt.iy : other_pt.ix;
  const int32_t orth_dim = horizontal ? grid.ny : grid.nx;
  const int32_t lo_m = std::min(orig, other_orth);
  const int32_t hi_m = std::max(orig, other_orth);
  const auto& split_edges = horizontal ? grid.x_edges : grid.y_edges;
  const auto& orth_edges = horizontal ? grid.y_edges : grid.x_edges;
  const double rep_mid = (split_edges[rep_split] + split_edges[rep_split + 1]) * 0.5;
  const double far_mid = (split_edges[far_split] + split_edges[far_split + 1]) * 0.5;
  const double opp_mid = opp_far_split >= 0 ? (split_edges[opp_far_split] + split_edges[opp_far_split + 1]) * 0.5 : 0.0;

  auto makeLeg = [&](int32_t t, int32_t sp, double sp_mid) {
    Path path{};
    path.count = 0;
    const double coord = t == orig ? (horizontal ? end_pt.y : end_pt.x) : (orth_edges[t] + orth_edges[t + 1]) * 0.5;
    const Point elbow = horizontal ? Point{end_pt.x, coord, end_pt.ix, t} : Point{coord, end_pt.y, t, end_pt.iy};
    const Point dst = horizontal ? Point{sp_mid, coord, sp, t} : Point{coord, sp_mid, t, sp};
    if (t != orig) {
      path.legs[path.count++] = {!horizontal, end_pt, elbow};
    }
    path.legs[path.count++] = {horizontal, elbow, dst};
    return path;
  };
  auto midLeg = [&](int32_t t, int32_t sp, double sp_mid) {
    const double coord_t = t == orig ? (horizontal ? end_pt.y : end_pt.x) : (orth_edges[t] + orth_edges[t + 1]) * 0.5;
    const double coord_other = horizontal ? other_pt.y : other_pt.x;
    const Point p1 = horizontal ? Point{sp_mid, coord_t, sp, t} : Point{coord_t, sp_mid, t, sp};
    const Point p2 = horizontal ? Point{sp_mid, coord_other, sp, other_orth} : Point{coord_other, sp_mid, other_orth, sp};
    return Path{{RouteSegment{!horizontal, p1, p2}}, 1};
  };

  const Path orig_leg = makeLeg(orig, rep_split, rep_mid);
  if (spread.count == 0 && pathPrefixCost(grid, orig_leg, ovfl_prefix_h, ovfl_prefix_v) <= 1e-4) {
    return;
  }
  const double base_macro = macro_eval.hits(geom, grid, makeLeg(orig, far_split, far_mid));
  const double base_mid_rep = macro_eval.hits(geom, grid, midLeg(orig, rep_split, rep_mid));
  const double base_mid_far = rep_split == far_split ? base_mid_rep : macro_eval.hits(geom, grid, midLeg(orig, far_split, far_mid));
  const double base_macro_opp = opp_far_split >= 0 ? macro_eval.hits(geom, grid, makeLeg(orig, opp_far_split, opp_mid)) : 0.0;
  const double base_mid_opp = opp_far_split >= 0 ? macro_eval.hits(geom, grid, midLeg(orig, opp_far_split, opp_mid)) : 0.0;
  const int32_t half_window = std::clamp(config.outbox_u_trunk_spread, 1, 6);
  const int32_t lo = std::max(0, orig - half_window);
  const int32_t hi = std::min(orth_dim - 1, orig + half_window);

  struct Cand
  {
    int32_t coord;
    double score;
    double prev;
    bool opp_ok;
  };
  std::array<Cand, 13> pool;
  int32_t num_cands = 0;
  bool any_opp_ok = false;
  for (int32_t t = lo; t <= hi; ++t) {
    bool opp_ok = opp_far_split >= 0;
    if (t != orig) {
      if (macro_eval.hits(geom, grid, makeLeg(t, far_split, far_mid)) > base_macro + 1e-6) {
        continue;
      }
      if (t < lo_m || t > hi_m) {
        if (macro_eval.hits(geom, grid, midLeg(t, rep_split, rep_mid)) > base_mid_rep + 1e-6) {
          continue;
        }
        if (far_split != rep_split && macro_eval.hits(geom, grid, midLeg(t, far_split, far_mid)) > base_mid_far + 1e-6) {
          continue;
        }
      }
      if (opp_ok) {
        if (macro_eval.hits(geom, grid, makeLeg(t, opp_far_split, opp_mid)) > base_macro_opp + 1e-6
            || ((t < lo_m || t > hi_m) && macro_eval.hits(geom, grid, midLeg(t, opp_far_split, opp_mid)) > base_mid_opp + 1e-6)) {
          opp_ok = false;
        } else {
          any_opp_ok = true;
        }
      }
    }
    const Path leg = makeLeg(t, rep_split, rep_mid);
    const int32_t extra = t < lo_m ? lo_m - t : (t > hi_m ? t - hi_m : 0);
    const double score = macro_eval.pathCost(geom, grid, leg, cost_prefix_h, cost_prefix_v) / std::max(1.0, pathLengthBins(grid, leg))
                         + config.outbox_detour_len_penalty * 2.0 * extra + (t != orig ? 0.01 : 0.0);
    double prev = 0.0;
    if (spread.count > 0) {
      for (int32_t j = 0; j < spread.count; ++j) {
        if (spread.entries[j].coord == t) {
          prev = spread.entries[j].weight;
        }
      }
    } else if (t == orig) {
      prev = 1.0;
    }
    pool[num_cands++] = {t, score, prev, opp_ok};
  }
  uint8_t side_mask = rep_bit;
  if (any_opp_ok) {
    // Filter to trunks macro-safe on BOTH sides so both Outbox-U sides spread without macro hits.
    int32_t kept = 0;
    for (int32_t i = 0; i < num_cands; ++i) {
      if (pool[i].opp_ok) {
        pool[kept++] = pool[i];
      }
    }
    if (kept > 1) {
      num_cands = kept;
      side_mask = static_cast<uint8_t>(rep_bit | opp_bit);
    }
  }
  if (num_cands <= 1) {
    spread.count = 0;
    spread.best_coord = -1;
    spread.side_mask = 0;
    return;
  }
  spread.side_mask = side_mask;
  // Keep previously active trunks in the pool so probability mass is preserved across iterations.
  std::sort(pool.begin(), pool.begin() + num_cands, [](const Cand& x, const Cand& y) {
    const bool xa = x.prev > 1e-3;
    const bool ya = y.prev > 1e-3;
    if (xa != ya) {
      return xa;
    }
    return x.score < y.score;
  });
  int32_t active_cnt = 0;
  while (active_cnt < num_cands && pool[active_cnt].prev > 1e-3) {
    ++active_cnt;
  }
  int32_t keep = std::min(num_cands, std::max(active_cnt, std::clamp(max_keep, 2, kMaxTrunks)));
  keep = std::min(keep, kMaxTrunks);
  double min_score = pool[0].score;
  for (int32_t i = 1; i < keep; ++i) {
    min_score = std::min(min_score, pool[i].score);
  }
  double target_sum = 0.0;
  double prev_sum = 0.0;
  std::array<double, kMaxTrunks> target_weights;
  const double tau = std::max(config.outbox_u_tau, 1e-3f);
  for (int32_t i = 0; i < keep; ++i) {
    target_weights[i] = std::exp(std::max(-40.0, (min_score - pool[i].score) / tau));
    target_sum += target_weights[i];
    prev_sum += pool[i].prev;
  }
  double weight_sum = 0.0;
  int32_t best_idx = 0;
  spread.count = keep;
  for (int32_t i = 0; i < keep; ++i) {
    const double prev_norm = prev_sum > 0.0 ? pool[i].prev / prev_sum : 0.0;
    const double weight = prev_sum > 0.0 ? (1.0 - alpha) * prev_norm + alpha * target_weights[i] / target_sum : target_weights[i] / target_sum;
    spread.entries[i] = {pool[i].coord, weight};
    weight_sum += weight;
    if (weight > spread.entries[best_idx].weight) {
      best_idx = i;
    }
  }
  for (int32_t i = 0; i < keep; ++i) {
    spread.entries[i].weight /= weight_sum;
  }
  spread.best_coord = spread.entries[best_idx].coord;
}

void updateSoftOutbox(std::unique_ptr<OutboxPlan>& plan, const Geometry& geom, const FastEgrGrid& grid, const FastEgrRefreshConfig& config,
                      const std::vector<double>& cost_prefix_h, const std::vector<double>& cost_prefix_v, const std::vector<double>& ovfl_prefix_h,
                      const std::vector<double>& ovfl_prefix_v, const MacroEval& macro_eval, double hits, int32_t iter, EdgeState& edge_state)
{
  if (!plan || plan->base_hits != hits) {
    OutboxPlan next = collectOutboxCandidates(geom, grid, config, macro_eval, hits);
    if (next.count == 0) {
      plan.reset();
      edge_state.trunk_a = -1;
      edge_state.trunk_b = -1;
      return;
    }
    // An inbox-Z change can alter eligibility. Carry surviving probability mass forward.
    if (plan) {
      for (int32_t i = 0; i < next.count; ++i) {
        for (int32_t j = 0; j < plan->count; ++j) {
          if (next.channels[i].rank() == plan->channels[j].rank()) {
            next.channels[i].weight = plan->channels[j].weight;
          }
        }
      }
      *plan = next;
    } else {
      plan = std::make_unique<OutboxPlan>(next);
    }
  }
  std::array<double, kMaxOutboxCands> scores;
  double min_score = std::numeric_limits<double>::infinity();
  double previous_sum = 0.0;
  for (int32_t i = 0; i < plan->count; ++i) {
    const OutboxCand& cand = plan->channels[i];
    const Path path = geom.route(cand.horizontal, cand.split, grid);
    scores[i] = config.outbox_detour_len_penalty * 2.0 * cand.distance
                + (iter > 0 ? macro_eval.pathCost(geom, grid, path, cost_prefix_h, cost_prefix_v) / std::max(1.0, pathLengthBins(grid, path))
                            : config.w_macro * cand.hits);
    min_score = std::min(min_score, scores[i]);
    previous_sum += cand.weight;
  }
  double target_sum = 0.0;
  const double tau = std::max(config.outbox_u_tau, 1e-3f);
  for (int32_t i = 0; i < plan->count; ++i) {
    scores[i] = std::exp(std::max(-40.0, (min_score - scores[i]) / tau));
    target_sum += scores[i];
  }
  const double alpha = previous_sum > 0.0 ? config.eta / (1.0 + 0.5 * std::max(0, iter - 1)) : 1.0;
  double weight_sum = 0.0;
  int32_t best_idx = 0;
  for (int32_t i = 0; i < plan->count; ++i) {
    double& weight = plan->channels[i].weight;
    const double previous = previous_sum > 0.0 ? weight / previous_sum : 0.0;
    weight = (1.0 - alpha) * previous + alpha * scores[i] / target_sum;
    weight_sum += weight;
    if (weight > plan->channels[best_idx].weight) {
      best_idx = i;
    }
  }
  for (int32_t i = 0; i < plan->count; ++i) {
    plan->channels[i].weight /= weight_sum;
  }
  edge_state.horizontal_z = plan->channels[best_idx].horizontal;
  edge_state.split = plan->channels[best_idx].split;
  edge_state.is_outbox_u = true;
  edge_state.trunk_a = -1;
  edge_state.trunk_b = -1;
  if (config.outbox_u_trunk_spread > 0 && iter > 0 && !ovfl_prefix_h.empty()) {
    const bool horizontal = plan->channels[best_idx].horizontal;
    const int8_t side = plan->channels[best_idx].side;
    if (plan->trunk_axis != horizontal) {
      plan->ta = TrunkSpread{};
      plan->tb = TrunkSpread{};
      plan->trunk_axis = horizontal;
    }
    const int32_t rep_split = plan->channels[best_idx].split;
    int32_t far_split = rep_split;
    int32_t opp_far_split = -1;
    for (int32_t i = 0; i < plan->count; ++i) {
      const OutboxCand& cand = plan->channels[i];
      if (cand.horizontal != horizontal || cand.weight <= 1e-4) {
        continue;
      }
      if (cand.side == side) {
        if ((side < 0 && cand.split < far_split) || (side > 0 && cand.split > far_split)) {
          far_split = cand.split;
        }
      } else if (opp_far_split < 0 || (cand.side < 0 && cand.split < opp_far_split) || (cand.side > 0 && cand.split > opp_far_split)) {
        opp_far_split = cand.split;
      }
    }
    const uint8_t rep_bit = outboxSideBit(side);
    const uint8_t opp_bit = outboxSideBit(static_cast<int8_t>(-side));
    const double trunk_alpha = config.eta / (1.0 + 0.5 * std::max(0, iter - 1));
    updateTrunkSpread(plan->ta, true, horizontal, rep_split, far_split, opp_far_split, rep_bit, opp_bit, geom, grid, config, cost_prefix_h, cost_prefix_v,
                      ovfl_prefix_h, ovfl_prefix_v, macro_eval, trunk_alpha, kMaxTrunks);
    updateTrunkSpread(plan->tb, false, horizontal, rep_split, far_split, opp_far_split, rep_bit, opp_bit, geom, grid, config, cost_prefix_h, cost_prefix_v,
                      ovfl_prefix_h, ovfl_prefix_v, macro_eval, trunk_alpha, plan->ta.count > 0 ? 3 : kMaxTrunks);
    if (plan->ta.count > 3 && plan->tb.count > 0) {
      // Keep cross-product bounded to <= 9 pairs when both legs spread,
      // preserving the highest-weight trunks before truncating.
      std::sort(plan->ta.entries.begin(), plan->ta.entries.begin() + plan->ta.count,
                [](const TrunkSpread::Entry& x, const TrunkSpread::Entry& y) { return x.weight > y.weight; });
      plan->ta.count = 3;
      double trunk_sum = 0.0;
      for (int32_t i = 0; i < 3; ++i) {
        trunk_sum += plan->ta.entries[i].weight;
      }
      if (trunk_sum > 1e-9) {
        for (int32_t i = 0; i < 3; ++i) {
          plan->ta.entries[i].weight /= trunk_sum;
        }
        plan->ta.best_coord = plan->ta.entries[0].coord;
      } else {
        plan->ta = TrunkSpread{};
      }
    }
    edge_state.trunk_a = plan->ta.best_coord;
    edge_state.trunk_b = plan->tb.best_coord;
  }
}

void updateCongestionZ(std::unique_ptr<SoftPatternPlan>& zplan, const Geometry& geom, const FastEgrGrid& grid, const FastEgrRefreshConfig& config,
                       const std::vector<double>& cost_prefix_h, const std::vector<double>& cost_prefix_v, const MacroEval& macro_eval, float cur_l_prob,
                       int32_t iter, EdgeState& edge_state)
{
  struct Scored
  {
    int32_t split;
    bool horizontal;
    double score;
    double prev;
  };
  std::array<Scored, 28> pool;
  int32_t num_cands = 0;
  const double base_macro = std::min(macro_eval.hits(geom, grid, geom.route(true, -1, grid)), macro_eval.hits(geom, grid, geom.route(false, -1, grid)));
  auto prevWeight = [&](bool horizontal, int32_t split) {
    if (!zplan) {
      return split < 0 ? static_cast<double>(horizontal ? cur_l_prob : 1.0f - cur_l_prob) : 0.0;
    }
    for (int32_t i = 0; i < zplan->count; ++i) {
      if (zplan->cands[i].horizontal == horizontal && zplan->cands[i].split == split) {
        return zplan->cands[i].weight;
      }
    }
    return 0.0;
  };
  auto pushCandidate = [&](bool horizontal, int32_t split) {
    const Path path = geom.route(horizontal, split, grid);
    if (split >= 0 && macro_eval.hits(geom, grid, path) > base_macro + 1e-6) {
      return;
    }
    const double score = macro_eval.pathCost(geom, grid, path, cost_prefix_h, cost_prefix_v) + (split >= 0 ? config.via_weight : 0.0);
    pool[num_cands++] = {split, horizontal, score, prevWeight(horizontal, split)};
  };
  pushCandidate(true, -1);
  pushCandidate(false, -1);
  for (bool horizontal : {true, false}) {
    const int32_t a = horizontal ? geom.a.ix : geom.a.iy;
    const int32_t b = horizontal ? geom.b.ix : geom.b.iy;
    const int32_t lo = std::min(a, b) + 1;
    const int32_t hi = std::max(a, b);
    if (lo >= hi) {
      continue;
    }
    constexpr int32_t kMaxProbes = 12;
    const int32_t step = std::max(1, (hi - lo + kMaxProbes - 1) / kMaxProbes);
    for (int32_t i = 0, m = lo; i < kMaxProbes - 1 && m < hi - 1; ++i, m += step) {
      pushCandidate(horizontal, m);
    }
    pushCandidate(horizontal, hi - 1);
  }
  if (num_cands <= 2) {
    zplan.reset();
    return;
  }
  const int32_t cap_keep = std::clamp(config.congestion_z_max_channels, 2, kMaxPatternCands);
  // Keep lowest-score candidates while preserving previously active routes in the pool.
  std::sort(pool.begin(), pool.begin() + num_cands, [](const Scored& x, const Scored& y) {
    if (x.score != y.score) {
      return x.score < y.score;
    }
    return x.prev > y.prev;
  });
  std::array<Scored, kMaxPatternCands> active;
  int32_t keep = 0;
  const int32_t prev_reserve = zplan ? std::min(zplan->count, cap_keep / 2) : 2;
  const int32_t new_budget = std::min(kMaxPatternCands - prev_reserve, std::max(2, cap_keep - (zplan ? std::min(zplan->count, cap_keep / 2) : 0)));
  for (int32_t i = 0; i < num_cands && keep < new_budget; ++i) {
    active[keep++] = pool[i];
  }
  for (int32_t i = 0; i < num_cands && keep < kMaxPatternCands; ++i) {
    if (pool[i].prev <= 1e-3) {
      continue;
    }
    bool dup = false;
    for (int32_t j = 0; j < keep; ++j) {
      if (active[j].horizontal == pool[i].horizontal && active[j].split == pool[i].split) {
        dup = true;
      }
    }
    if (!dup) {
      active[keep++] = pool[i];
    }
  }
  for (int32_t i = 0; i < num_cands && keep < cap_keep; ++i) {
    bool dup = false;
    for (int32_t j = 0; j < keep; ++j) {
      if (active[j].horizontal == pool[i].horizontal && active[j].split == pool[i].split) {
        dup = true;
      }
    }
    if (!dup) {
      active[keep++] = pool[i];
    }
  }
  double min_score = active[0].score;
  for (int32_t i = 1; i < keep; ++i) {
    min_score = std::min(min_score, active[i].score);
  }
  double target_sum = 0.0;
  double prev_sum = 0.0;
  std::array<double, kMaxPatternCands> target_weights;
  const double tau = std::max(config.congestion_z_tau, 1e-3f);
  for (int32_t i = 0; i < keep; ++i) {
    target_weights[i] = std::exp(std::max(-40.0, (min_score - active[i].score) / tau));
    target_sum += target_weights[i];
    prev_sum += active[i].prev;
  }
  const double alpha = prev_sum > 0.0 ? config.eta / (1.0 + 0.5 * std::max(0, iter - 1)) : 1.0;
  std::array<PatternCand, kMaxPatternCands> blended;
  for (int32_t i = 0; i < keep; ++i) {
    const double prev_norm = prev_sum > 0.0 ? active[i].prev / prev_sum : 0.0;
    const double weight = (1.0 - alpha) * prev_norm + alpha * target_weights[i] / target_sum;
    blended[i] = {active[i].split, active[i].horizontal, weight};
  }
  if (keep > cap_keep) {
    std::sort(blended.begin(), blended.begin() + keep, [](const PatternCand& x, const PatternCand& y) { return x.weight > y.weight; });
    keep = cap_keep;
  }
  if (!zplan) {
    zplan = std::make_unique<SoftPatternPlan>();
  }
  zplan->count = keep;
  double weight_sum = 0.0;
  int32_t best_idx = 0;
  for (int32_t i = 0; i < keep; ++i) {
    zplan->cands[i] = blended[i];
    weight_sum += blended[i].weight;
    if (blended[i].weight > zplan->cands[best_idx].weight) {
      best_idx = i;
    }
  }
  for (int32_t i = 0; i < keep; ++i) {
    zplan->cands[i].weight /= weight_sum;
  }
  zplan->best_idx = best_idx;
  edge_state.is_congestion_z = true;
}

bool findInBoxZ(const Geometry& geom, const FastEgrGrid& grid, double best_l_cost, const std::vector<double>& cost_prefix_h,
                const std::vector<double>& cost_prefix_v, const MacroEval& macro_eval, EdgeState& edge_state)
{
  double best_cost = best_l_cost - 1e-4;
  bool has_untruncated = false;
  for (bool horizontal : {true, false}) {
    const int32_t a = horizontal ? geom.a.ix : geom.a.iy;
    const int32_t b = horizontal ? geom.b.ix : geom.b.iy;
    const int32_t lo = std::min(a, b) + 1;
    const int32_t hi = std::max(a, b);
    if (lo >= hi) {
      continue;
    }
    auto probe = [&](int32_t m) {
      const Path z_path = geom.route(horizontal, m, grid);
      const double length = pathLengthBins(grid, z_path);
      const double effective_length
          = length - (macro_eval.exempt_endpoints ? endpointMacroFrac(geom, grid, z_path, macro_eval.macro_block_h, macro_eval.macro_block_v) : 0.0);
      if (effective_length <= 1e-8 || macro_eval.hits(geom, grid, z_path) >= effective_length - 1e-8) {
        return;
      }
      has_untruncated = true;
      const double z_cost = macro_eval.pathCost(geom, grid, z_path, cost_prefix_h, cost_prefix_v);
      if (z_cost < best_cost) {
        best_cost = z_cost;
        edge_state.split = m;
        edge_state.horizontal_z = horizontal;
      }
    };
    constexpr int32_t kMaxProbes = 16;
    const int32_t step = std::max(1, (hi - lo + kMaxProbes - 1) / kMaxProbes);
    // Reserve the last probe for the channel adjacent to the far endpoint.
    for (int32_t i = 0, m = lo; i < kMaxProbes - 1 && m < hi - 1; ++i, m += step) {
      probe(m);
    }
    probe(hi - 1);
  }
  return has_untruncated;
}

}  // namespace

// ======================== FastEgrSession ========================

struct FastEgrSession::Workspace
{
  Floats raw_pin_density;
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
  std::vector<double> ov_ratio_h;
  std::vector<double> ov_ratio_v;
  std::vector<double> net_ov_h_pref;
  std::vector<double> net_ov_v_pref;
  std::vector<int32_t> overflowing;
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
  std::vector<uint8_t> promoted;
  std::vector<EdgeState> state;
  std::vector<std::unique_ptr<OutboxPlan>> plans;
  std::vector<std::unique_ptr<SoftPatternPlan>> z_plans;
  std::vector<int32_t> history_offsets;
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
  bool has_padding = false;

  const FastEgrExternalSteinerInput* ext = nullptr;
  FastEgrExternalSteinerInput topo_view{};
  std::vector<int32_t> net_keys;
  std::vector<int32_t> compact_ids;
  std::vector<uint8_t> ignored;
  std::vector<uint8_t> active_pin;

  Floats& raw_pin_density;
  int32_t num_edges = 0;
  int32_t num_nets = 0;
  bool outbox = false;
  bool cong_z = false;
  bool need_ovfl_prefix = false;
  std::vector<uint8_t>& promoted;
  std::vector<int32_t>& raw_start;
  std::vector<int32_t>& raw_end;
  std::vector<int32_t>& offsets;
  std::vector<int32_t>& diag_offsets;
  int32_t num_diags = 0;
  std::vector<int32_t>& edges;
  std::vector<EdgeGeom>& edge_geoms;
  std::vector<EdgeGeom>& diag_geoms;
  std::vector<int32_t>& tid_net_bounds;
  std::vector<int32_t>& straight_offsets;
  std::vector<std::vector<StraightBin>>& mixed;
  Floats& straight_h;
  Floats& straight_v;

  std::vector<EdgeState>& state;
  std::vector<std::unique_ptr<OutboxPlan>>& plans;
  std::vector<std::unique_ptr<SoftPatternPlan>>& z_plans;
  Floats& dh;
  Floats& dv;
  Floats& ch;
  Floats& cv;
  Floats& ov_h;
  Floats& ov_v;
  Floats& base_h;
  Floats& base_v;
  Floats& util_h;
  Floats& util_v;
  std::vector<double>& cost_prefix_h;
  std::vector<double>& cost_prefix_v;
  std::vector<double>& ovfl_prefix_h;
  std::vector<double>& ovfl_prefix_v;
  std::vector<double>& ov_ratio_h;
  std::vector<double>& ov_ratio_v;
  std::vector<double>& net_ov_h_pref;
  std::vector<double>& net_ov_v_pref;

  bool pin_vias = false;
  std::vector<int32_t>& history_offsets;
  std::vector<PrevDiagEdge>& history;
  std::vector<int32_t>& overflowing;
  std::vector<int32_t>& overflow_h;
  std::vector<int32_t>& overflow_v;

  RefreshContext(const FastEgrGrid& g, const FastEgrRefreshConfig& cfg, const FastEgrResult& supply, Workspace& w)
      : grid(g),
        config(cfg),
        result(supply),
        num_bins(g.nx * g.ny),
        raw_pin_density(w.raw_pin_density),
        promoted(w.promoted),
        raw_start(w.raw_start),
        raw_end(w.raw_end),
        offsets(w.offsets),
        diag_offsets(w.diag_offsets),
        edges(w.edges),
        edge_geoms(w.edge_geoms),
        diag_geoms(w.diag_geoms),
        tid_net_bounds(w.tid_net_bounds),
        straight_offsets(w.straight_offsets),
        mixed(w.mixed),
        straight_h(w.straight_h),
        straight_v(w.straight_v),
        state(w.state),
        plans(w.plans),
        z_plans(w.z_plans),
        dh(w.dh),
        dv(w.dv),
        ch(w.ch),
        cv(w.cv),
        ov_h(w.ov_h),
        ov_v(w.ov_v),
        base_h(w.base_h),
        base_v(w.base_v),
        util_h(w.util_h),
        util_v(w.util_v),
        cost_prefix_h(w.cost_prefix_h),
        cost_prefix_v(w.cost_prefix_v),
        ovfl_prefix_h(w.ovfl_prefix_h),
        ovfl_prefix_v(w.ovfl_prefix_v),
        ov_ratio_h(w.ov_ratio_h),
        ov_ratio_v(w.ov_ratio_v),
        net_ov_h_pref(w.net_ov_h_pref),
        net_ov_v_pref(w.net_ov_v_pref),
        history_offsets(w.history_offsets),
        history(w.history),
        overflowing(w.overflowing),
        overflow_h(w.overflow_h),
        overflow_v(w.overflow_v)
  {
  }

  Geometry geometry(int32_t edge_idx) const
  {
    const auto& topo = *ext;
    auto point = [&](int32_t v_idx) { return Point{topo.newx[v_idx], topo.newy[v_idx], grid.xToBin(topo.newx[v_idx]), grid.yToBin(topo.newy[v_idx])}; };
    return Geometry{point(topo.flat_pin_from[edge_idx]), point(topo.flat_pin_to[edge_idx])};
  }

  int32_t diagStart(int32_t net_idx) const { return offsets[net_idx + 1] - (diag_offsets[net_idx + 1] - diag_offsets[net_idx]); }

  MacroEval makeMacroEval(const std::vector<int32_t>& macro_h, const std::vector<int32_t>& macro_v) const
  {
    return MacroEval{macro_h, macro_v, result.macro_block_h, result.macro_block_v, config.exempt_endpoint_macro_block, config.w_macro};
  }

  template <class F>
  void visitPath(const Path& path, float weight, F&& add) const
  {
    if (weight <= 0.0f) {
      return;
    }
    for (const RouteSegment& seg : path) {
      visitSpan(segmentSpan(grid, seg), seg.horizontal ? 0 : num_bins, weight, add);
    }
  }

  template <class F>
  void visitLRoute(const EdgeGeom& eg, bool h_first, float weight, F&& add) const
  {
    if (weight <= 0.0f) {
      return;
    }
    const int32_t ny = grid.ny;
    visitSpan(eg.hSpan(h_first ? eg.a_iy : eg.b_iy, ny), 0, weight, add);
    visitSpan(eg.vSpan(h_first ? eg.b_ix : eg.a_ix, ny), num_bins, weight, add);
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
  FastEgrSupply supply = FastEgrSupplyBuilder::buildFromSynthetic(session->_grid, layers, obstacles, num_threads, config.exact_track_clearance);
  session->_bottom_layer_pitch = supply.bottom_layer_pitch;
  session->_bottom_layer_horizontal = supply.bottom_layer_horizontal;
  session->_bottom_layer_raw_cap = std::move(supply.bottom_layer_raw_cap);
  session->_bottom_avail_ratio = std::move(supply.bottom_avail_ratio);
  session->_supply = std::move(supply);
  session->_macro_h = session->_grid.prefix<int32_t>(true, session->_supply.macro_block_h, num_threads);
  session->_macro_v = session->_grid.prefix<int32_t>(false, session->_supply.macro_block_v, num_threads);
  return session;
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

  validateRefreshConfig(config);
  require((node_x == nullptr) == (node_y == nullptr) && num_nodes >= 0 && (node_x != nullptr || num_nodes == 0), "Invalid node arrays");
  require(num_ignored_nets >= 0 && (num_ignored_nets == 0 || ignored_net_ids != nullptr), "Invalid ignored nets");
  require(num_ignored_nets == 0 || (ext_steiner == nullptr && pin_netlist == nullptr), "Conflicting ignored net inputs");
  if (num_nodes == 0) {
    node_x = nullptr;
    node_y = nullptr;
  }
  const bool internal = node_x != nullptr && num_nodes == static_cast<int32_t>(_nets.node_x.size());
  require(ext_steiner == nullptr || pin_netlist == nullptr, "Conflicting external topologies");
  require(pin_netlist != nullptr || ext_steiner != nullptr || node_x == nullptr || internal, "Fallback node count differs from IDB instance count");
  if (num_nodes > 0) {
    int32_t nonfinite = 0;
#pragma omp parallel for num_threads(_threads) reduction(| : nonfinite)
    for (int32_t i = 0; i < num_nodes; ++i) {
      if (!std::isfinite(node_x[i]) || !std::isfinite(node_y[i])) {
        nonfinite = 1;
      }
    }
    require(!nonfinite, "Nonfinite node");
  }

  ctx.pos_x = node_x != nullptr ? node_x : _nets.node_x.data();
  ctx.pos_y = node_y != nullptr ? node_y : _nets.node_y.data();
  ctx.pos_count = node_x != nullptr ? num_nodes : static_cast<int32_t>(_nets.node_x.size());
  ctx.ext = ext_steiner;

  if (pin_netlist != nullptr) {
    const FastEgrExternalPinNetlistInput& nl = *pin_netlist;
    require(nl.num_nets >= 0 && nl.num_ignored_nets >= 0 && (nl.num_ignored_nets == 0 || nl.ignored_net_ids != nullptr), "Invalid pin netlist sizes");
    ctx.ignored.resize(nl.num_nets);
    for (int32_t i = 0; i < nl.num_ignored_nets; ++i) {
      const int32_t net_id = nl.ignored_net_ids[i];
      require(net_id >= 0, "Negative ignored net");
      if (net_id < nl.num_nets) {
        ctx.ignored[net_id] = 1;
      }
    }
    const double flute_begin = omp_get_wtime();
    FastEgrFluteManager::buildFromPins(ctx.result, nl, ctx.ignored, config.flute_accuracy, _threads);
    ctx.pin_topo_ms = (omp_get_wtime() - flute_begin) * 1000.0;
    ctx.topo_view = {
        ctx.result.steiner_x.data(), ctx.result.steiner_y.data(),   static_cast<int32_t>(ctx.result.steiner_x.size()), ctx.result.edge_from.data(),
        ctx.result.edge_to.data(),   ctx.result.edge_net_id.data(), static_cast<int32_t>(ctx.result.edge_from.size()), nl.num_pins,
    };
    ctx.ext = &ctx.topo_view;
    ctx.active_pin.resize(nl.num_pins);
    for (int32_t net_idx = 0; net_idx < nl.num_nets; ++net_idx) {
      const int32_t first = nl.flat_net2pin_start[net_idx];
      const int32_t end = nl.flat_net2pin_start[net_idx + 1];
      if (!ctx.ignored[net_idx] && end - first >= 2) {
        for (int32_t i = first; i < end; ++i) {
          const int32_t pin_idx = nl.flat_net2pin[i];
          ctx.active_pin[pin_idx] = (nl.pin_movable == nullptr || nl.pin_movable[pin_idx]) ? 1 : 0;
        }
      }
    }
  } else if (ext_steiner != nullptr) {
    require(ext_steiner->num_edges >= 0 && ext_steiner->num_vertices >= 0 && ext_steiner->num_real_pins >= 0
                && ext_steiner->num_real_pins <= ext_steiner->num_vertices && ext_steiner->num_ignored_nets >= 0,
            "Invalid topology sizes");
    require((ext_steiner->num_vertices == 0 || (ext_steiner->newx != nullptr && ext_steiner->newy != nullptr))
                && (ext_steiner->num_edges == 0
                    || (ext_steiner->flat_pin_from != nullptr && ext_steiner->flat_pin_to != nullptr && ext_steiner->edge_net_id != nullptr))
                && (ext_steiner->num_ignored_nets == 0 || ext_steiner->ignored_net_ids != nullptr),
            "Missing topology arrays");
    if (ext_steiner->num_vertices > 0) {
      int32_t nonfinite = 0;
#pragma omp parallel for num_threads(_threads) reduction(| : nonfinite)
      for (int32_t i = 0; i < ext_steiner->num_vertices; ++i) {
        if (!std::isfinite(ext_steiner->newx[i]) || !std::isfinite(ext_steiner->newy[i])) {
          nonfinite = 1;
        }
      }
      require(!nonfinite, "Nonfinite Steiner vertex");
    }
    ctx.topo_view = *ext_steiner;
    ctx.ignored = buildIgnoredNetsMask(ctx.topo_view, ctx.net_keys, ctx.compact_ids, ctx.has_padding, _threads);
    ctx.ext = &ctx.topo_view;
  }

  if (ctx.ext != nullptr && node_x == nullptr) {
    ctx.source = PositionSource::kExternalPins;
    ctx.pos_count = ctx.ext->num_real_pins;
    ctx.pos_x = ctx.pos_count > 0 ? (pin_netlist != nullptr ? pin_netlist->pin_x : ctx.ext->newx) : nullptr;
    ctx.pos_y = ctx.pos_count > 0 ? (pin_netlist != nullptr ? pin_netlist->pin_y : ctx.ext->newy) : nullptr;
  }
  const bool comparable = _has_prev_pos && ctx.source == _prev_source && _prev_node_x.size() == static_cast<size_t>(ctx.pos_count);
  int32_t changed_count = comparable ? 0 : ctx.pos_count;
  if (comparable) {
#pragma omp parallel for num_threads(_threads) reduction(+ : changed_count)
    for (int32_t i = 0; i < ctx.pos_count; ++i) {
      if (hasMovedBeyondThreshold(_grid, ctx.pos_x[i], ctx.pos_y[i], _prev_node_x[i], _prev_node_y[i], config.cell_move_bin_threshold)) {
        ++changed_count;
      }
    }
  }
  ctx.result.moved_ratio = ctx.pos_count > 0 ? static_cast<float>(changed_count) / ctx.pos_count : 0.0f;
  ctx.result.history_reset_triggered = !comparable || config.reset_history || ctx.result.moved_ratio > config.moved_ratio_reset_threshold;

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
#pragma omp parallel num_threads(_threads)
    {
      const int32_t tid = omp_get_thread_num();
      try {
        _scratch[tid] = Scratch(ctx.num_bins * 2);
      } catch (...) {
        init_failures[tid] = std::current_exception();
      }
    }
    for (const std::exception_ptr& failure : init_failures) {
      if (failure) {
        std::rethrow_exception(failure);
      }
    }
  }
  if (pin_netlist == nullptr && ext_steiner == nullptr) {
    const int32_t num_internal_nets = _nets.offsets.empty() ? 0 : static_cast<int32_t>(_nets.offsets.size()) - 1;
    ctx.ignored.assign(num_internal_nets, 0);
    for (int32_t i = 0; i < num_ignored_nets; ++i) {
      const int32_t net_id = ignored_net_ids[i];
      require(net_id >= 0, "Negative ignored net");
      if (net_id < num_internal_nets) {
        ctx.ignored[net_id] = 1;
      }
    }
  }
  ctx.use_internal = pin_netlist == nullptr && (internal || (node_x == nullptr && ctx.ext == nullptr));

  computeMovablePinUsage(ctx);
  if (ctx.ext == nullptr) {
    FastEgrFluteManager::build(ctx.result, _nets, ctx.pos_x, ctx.pos_y, ctx.ignored, config.flute_accuracy, _threads);
    ctx.topo_view = {
        ctx.result.steiner_x.data(),
        ctx.result.steiner_y.data(),
        static_cast<int32_t>(ctx.result.steiner_x.size()),
        ctx.result.edge_from.data(),
        ctx.result.edge_to.data(),
        ctx.result.edge_net_id.data(),
        static_cast<int32_t>(ctx.result.edge_from.size()),
        static_cast<int32_t>(_nets.pin_node.size()),
    };
    ctx.ext = &ctx.topo_view;
  }
  buildNetEdgesAndStraights(ctx);
  solveEquilibrium(ctx);
  resolveHistoryAndVias(ctx);
  finalizeDemandsAndMetrics(ctx);
  computeOverflowStats(ctx);
  exportDetourTopology(ctx);
  commitHistory(ctx);

  ctx.result.elapsed_ms = (omp_get_wtime() - ctx.start_time) * 1000.0;
  ctx.result.output_ms = ctx.result.elapsed_ms - ctx.result.prep_ms - ctx.result.topo_ms - ctx.result.solver_ms;
  return ctx.result;
}

// private

FastEgrSession::FastEgrSession(FastEgrGrid grid, int32_t num_threads) : _grid(std::move(grid)), _threads(num_threads), _work(std::make_unique<Workspace>())
{
}

void FastEgrSession::validateRefreshConfig(const FastEgrRefreshConfig& config) const
{
  auto finite = [](float val) { return std::isfinite(val); };
  require(config.num_iters >= 0 && finite(config.eta) && config.eta >= 0.0f && config.eta <= 1.0f && finite(config.tau) && finite(config.w_ovfl)
              && config.w_ovfl >= 0.0f && finite(config.w_util) && config.w_util >= 0.0f && finite(config.w_macro) && config.w_macro >= 0.0f
              && finite(config.hysteresis_delta) && finite(config.steiner_match_max_dist_bins) && finite(config.moved_ratio_reset_threshold)
              && finite(config.cell_move_bin_threshold) && finite(config.mov_pin_weight) && finite(config.mov_bottom_pin_coeff)
              && finite(config.mov_orth_pin_coeff) && finite(config.via_weight) && config.via_weight >= 0.0f && finite(config.outbox_detour_len_penalty)
              && finite(config.outbox_u_tau) && finite(config.pin_via_bottom_coeff) && finite(config.pin_via_orth_coeff) && finite(config.congestion_z_tau)
              && finite(config.eff_cap_floor_ratio) && config.inflation_congestion_mode >= 0 && config.inflation_congestion_mode <= 2
              && config.flute_accuracy >= 1 && config.flute_accuracy <= 18,
          "Invalid solver options");
}

void FastEgrSession::reduceScratch(std::vector<float>& horiz, std::vector<float>& vert)
{
  const int32_t num_bins = _grid.nx * _grid.ny;
  horiz.resize(num_bins);
  vert.resize(num_bins);
  constexpr int32_t kTile = 256;
  const int32_t num_tiles = (num_bins + kTile - 1) / kTile;
  const int32_t num_bufs = static_cast<int32_t>(_scratch.size());
#pragma omp parallel for num_threads(_threads)
  for (int32_t tile = 0; tile < num_tiles; ++tile) {
    const int32_t b0 = tile * kTile;
    const int32_t len = std::min(kTile, num_bins - b0);
    double acc_h[kTile] = {};
    double acc_v[kTile] = {};
    for (int32_t tid = 0; tid < num_bufs; ++tid) {
      float* loc_h = _scratch[tid].local.data() + b0;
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

void FastEgrSession::computeMovablePinUsage(RefreshContext& ctx)
{
  const FastEgrRefreshConfig& config = ctx.config;
  FastEgrResult& result = ctx.result;
  if (ctx.use_internal) {
    if (ctx.ext != nullptr && ctx.ext->num_ignored_nets > 0) {
      ctx.active_pin.assign(_nets.pin_node.size(), 1);
      for (int32_t i = 0; i < ctx.ext->num_ignored_nets; ++i) {
        const int32_t net_id = ctx.ext->ignored_net_ids[i];
        if (static_cast<size_t>(net_id) + 1 < _nets.offsets.size()) {
          std::fill(ctx.active_pin.begin() + _nets.offsets[net_id], ctx.active_pin.begin() + _nets.offsets[net_id + 1], 0);
        }
      }
    } else if (ctx.ext == nullptr && std::any_of(ctx.ignored.begin(), ctx.ignored.end(), [](uint8_t flag) { return flag != 0; })) {
      ctx.active_pin.assign(_nets.pin_node.size(), 1);
      for (size_t net_id = 0; net_id < ctx.ignored.size(); ++net_id) {
        if (ctx.ignored[net_id] != 0) {
          std::fill(ctx.active_pin.begin() + _nets.offsets[net_id], ctx.active_pin.begin() + _nets.offsets[net_id + 1], 0);
        }
      }
    }
  }
  if (!ctx.use_internal && ctx.ext != nullptr && (ctx.has_padding || ctx.ext->num_ignored_nets > 0)) {
    ctx.active_pin.resize(ctx.ext->num_real_pins);
    for (int32_t edge_idx = 0; edge_idx < ctx.ext->num_edges; ++edge_idx) {
      if (!isPaddingEdge(*ctx.ext, edge_idx) && !ctx.ignored[ctx.ext->edge_net_id[edge_idx]]) {
        for (int32_t pin_idx : {ctx.ext->flat_pin_from[edge_idx], ctx.ext->flat_pin_to[edge_idx]}) {
          if (pin_idx < ctx.ext->num_real_pins) {
            ctx.active_pin[pin_idx] = 1;
          }
        }
      }
    }
  }

  auto& mov_bottom = _bottom_layer_horizontal ? result.mov_usage_h : result.mov_usage_v;
  auto& mov_orth = _bottom_layer_horizontal ? result.mov_usage_v : result.mov_usage_h;
  const auto& raw_orth = _bottom_layer_horizontal ? result.raw_capacity_v : result.raw_capacity_h;
  const auto& fix_orth = _bottom_layer_horizontal ? result.fix_usage_v : result.fix_usage_h;
  ctx.raw_pin_density.resize(ctx.num_bins);
  mov_bottom.resize(ctx.num_bins);
  mov_orth.resize(ctx.num_bins);
  constexpr int32_t kTile = 256;
  const int32_t num_tiles = (ctx.num_bins + kTile - 1) / kTile;
  const int32_t num_bufs = static_cast<int32_t>(_scratch.size());
  const float mov_weight = std::max(0.0f, config.mov_pin_weight);
  const float bot_coeff = std::max(0.0f, config.mov_bottom_pin_coeff);
  const float orth_coeff = std::max(0.0f, config.mov_orth_pin_coeff);
  const int32_t num_splats = ctx.use_internal ? static_cast<int32_t>(_nets.pin_node.size()) : (ctx.ext != nullptr ? ctx.ext->num_real_pins : 0);

#pragma omp parallel num_threads(_threads)
  {
    auto& local = _scratch[omp_get_thread_num()].local;
#pragma omp for schedule(static)
    for (int32_t pin_idx = 0; pin_idx < num_splats; ++pin_idx) {
      if (!ctx.active_pin.empty() && !ctx.active_pin[pin_idx]) {
        continue;
      }
      const int32_t node_idx = ctx.use_internal ? _nets.pin_node[pin_idx] : -1;
      if (ctx.use_internal && (node_idx < 0 || (!_nets.node_movable.empty() && !_nets.node_movable[node_idx]))) {
        continue;
      }
      const double px = ctx.use_internal ? _nets.pin_x[pin_idx] + ctx.pos_x[node_idx] : ctx.ext->newx[pin_idx];
      const double py = ctx.use_internal ? _nets.pin_y[pin_idx] + ctx.pos_y[node_idx] : ctx.ext->newy[pin_idx];
      for (const auto& [ix, wx] : pinBilinearWeights(_grid.x_edges, _grid.xToBin(px), px)) {
        for (const auto& [iy, wy] : pinBilinearWeights(_grid.y_edges, _grid.yToBin(py), py)) {
          const int32_t bin_idx = ix * _grid.ny + iy;
          local[bin_idx] += wx * wy;
        }
      }
    }

#pragma omp for
    for (int32_t tile = 0; tile < num_tiles; ++tile) {
      const int32_t b0 = tile * kTile;
      const int32_t len = std::min(kTile, ctx.num_bins - b0);
      double acc[kTile] = {};
      for (int32_t tid = 0; tid < num_bufs; ++tid) {
        float* loc = _scratch[tid].local.data() + b0;
        for (int32_t i = 0; i < len; ++i) {
          acc[i] += loc[i];
        }
        std::memset(loc, 0, sizeof(float) * static_cast<size_t>(len));
      }
      for (int32_t i = 0; i < len; ++i) {
        const int32_t bin_idx = b0 + i;
        const double pin_density = acc[i];
        ctx.raw_pin_density[bin_idx] = static_cast<float>(pin_density);
        const float pd = static_cast<float>(pin_density * mov_weight);
        if (pd <= 0.0f) {
          mov_bottom[bin_idx] = 0.0f;
          mov_orth[bin_idx] = 0.0f;
          continue;
        }
        const float bot_raw = std::max(_bottom_layer_raw_cap[bin_idx], 1e-6f);
        const float avail = std::clamp(_bottom_avail_ratio[bin_idx], 0.0f, 1.0f);
        const float exponent = bot_coeff * pd / bot_raw;
        mov_bottom[bin_idx] = bot_raw * avail * -std::expm1(-exponent);
        mov_orth[bin_idx] = std::min(0.5f * std::max(0.0f, raw_orth[bin_idx] - fix_orth[bin_idx]), orth_coeff * pd);
      }
    }
  }
  result.prep_ms = (omp_get_wtime() - ctx.start_time) * 1000.0 - ctx.pin_topo_ms;
}

void FastEgrSession::buildNetEdgesAndStraights(RefreshContext& ctx)
{
  const FastEgrRefreshConfig& config = ctx.config;
  FastEgrResult& result = ctx.result;
  const FastEgrExternalSteinerInput& topo = *ctx.ext;
  ctx.num_edges = topo.num_edges;
  ctx.num_nets = static_cast<int32_t>(ctx.ignored.size());
  ctx.offsets.assign(ctx.num_nets + 1, 0);
  ctx.diag_offsets.assign(ctx.num_nets + 1, 0);
  ctx.outbox = config.enable_macro_outbox_u && config.max_outbox_detour_bins > 0;
  ctx.cong_z = config.enable_congestion_z;
  ctx.need_ovfl_prefix = ctx.cong_z || (ctx.outbox && config.outbox_u_trunk_spread > 0);

  const MacroEval macro_eval = ctx.makeMacroEval(_macro_h, _macro_v);
  // promoted[e]: 1 = macro-blocked straight edge promoted to Outbox-U solver.
  ctx.promoted.assign(ctx.outbox ? ctx.num_edges : 0, 0);
  result.hard_l_dir.resize(ctx.num_edges);
  result.soft_l_prob.resize(ctx.num_edges);
  ctx.edge_geoms.resize(ctx.num_edges);
  ctx.straight_offsets.assign(static_cast<size_t>(ctx.num_nets) + _threads, 0);
  ctx.mixed.resize(_threads);

  int32_t non_grouped = 0;
  int32_t promoted_count = 0;
  auto isSolverEdge
      = [&](int32_t edge_idx) { return result.hard_l_dir[edge_idx] != kFastEgrDirStraight || (!ctx.promoted.empty() && ctx.promoted[edge_idx] != 0); };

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

  if (non_grouped == 0 && ctx.num_edges > 0) {
    // Build CSR, edge geometry, and straight demand directly when edge_net_id is non-decreasing.
    ctx.raw_start.assign(ctx.num_nets, 0);
    ctx.raw_end.assign(ctx.num_nets, 0);
    ctx.tid_net_bounds.assign(_threads + 1, 0);
    ctx.straight_h.resize(ctx.num_bins);
    ctx.straight_v.resize(ctx.num_bins);
    constexpr int32_t kTile = 256;
    const int32_t num_tiles = (ctx.num_bins + kTile - 1) / kTile;
    const int32_t num_bufs = static_cast<int32_t>(_scratch.size());
    std::vector<std::exception_ptr> failures(_threads);
    std::atomic<bool> failed{false};

#pragma omp parallel num_threads(_threads) reduction(+ : promoted_count)
    {
      const int32_t tid = omp_get_thread_num();
#pragma omp for
      for (int32_t edge_idx = 0; edge_idx < ctx.num_edges; ++edge_idx) {
        const int32_t net_id = topo.edge_net_id[edge_idx];
        if (edge_idx == 0 || topo.edge_net_id[edge_idx - 1] != net_id) {
          ctx.raw_start[net_id] = edge_idx;
        }
        if (edge_idx + 1 == ctx.num_edges || topo.edge_net_id[edge_idx + 1] != net_id) {
          ctx.raw_end[net_id] = edge_idx + 1;
        }
      }

#pragma omp single
      {
        // Partition nets deterministically by balanced edge count across threads.
        ctx.tid_net_bounds[0] = 0;
        for (int32_t t = 1; t < _threads; ++t) {
          const int32_t target_edge = static_cast<int32_t>(static_cast<int64_t>(ctx.num_edges) * t / _threads);
          int32_t bound_net = topo.edge_net_id[std::min(target_edge, ctx.num_edges - 1)];
          if (ctx.raw_start[bound_net] < target_edge) {
            ++bound_net;
          }
          ctx.tid_net_bounds[t] = std::max(ctx.tid_net_bounds[t - 1], std::min(bound_net, ctx.num_nets));
        }
        ctx.tid_net_bounds[_threads] = ctx.num_nets;
      }

      try {
        Scratch& scratch = _scratch[tid];
        auto& saved = ctx.mixed[tid];
        saved.clear();
        const int32_t net_begin = ctx.tid_net_bounds[tid];
        const int32_t net_end = ctx.tid_net_bounds[tid + 1];
        for (int32_t net_idx = net_begin; net_idx < net_end; ++net_idx) {
          ctx.straight_offsets[net_idx + tid] = static_cast<int32_t>(saved.size());
          const int32_t r0 = ctx.raw_start[net_idx];
          const int32_t r1 = ctx.raw_end[net_idx];
          if (r0 == r1) {
            continue;
          }
          if (ctx.ignored[net_idx]) {
            for (int32_t edge_idx = r0; edge_idx < r1; ++edge_idx) {
              result.hard_l_dir[edge_idx] = kFastEgrDirUnknown;
              result.soft_l_prob[edge_idx] = -1.0f;
            }
            continue;
          }
          int32_t valid_cnt = 0;
          int32_t diag_cnt = 0;
          for (int32_t edge_idx = r0; edge_idx < r1; ++edge_idx) {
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
            ctx.edge_geoms[edge_idx] = eg;
            const bool is_constant = std::abs(ax - bx) < 1e-4 || std::abs(ay - by) < 1e-4 || (a_ix == b_ix && a_iy == b_iy);
            bool is_solver = !is_constant;
            if (ctx.outbox && is_constant && (a_ix != b_ix || a_iy != b_iy)) {
              if (macro_eval.lHits(eg, _grid, true) > 1e-6) {
                ctx.promoted[edge_idx] = 1;
                ++promoted_count;
                is_solver = true;
              }
            }
            result.hard_l_dir[edge_idx] = is_constant ? kFastEgrDirStraight : kFastEgrDirHFirst;
            result.soft_l_prob[edge_idx] = 0.5f;
            ++valid_cnt;
            if (is_solver) {
              ++diag_cnt;
            } else {
              ctx.visitLRoute(eg, true, 1.0f, [&](int32_t bin_idx, float weight) { scratch.add(bin_idx, weight); });
            }
          }
          scratch.flush([&](int32_t bin_idx, float weight) {
            scratch.local[bin_idx] += weight;
            if (diag_cnt > 0) {
              saved.push_back({bin_idx, weight});
            }
          });
          ctx.offsets[net_idx + 1] = valid_cnt;
          ctx.diag_offsets[net_idx + 1] = diag_cnt;
        }
        ctx.straight_offsets[net_end + tid] = static_cast<int32_t>(saved.size());
      } catch (...) {
        failures[tid] = std::current_exception();
        failed.store(true, std::memory_order_relaxed);
      }

#pragma omp barrier
      if (!failed.load(std::memory_order_relaxed)) {
#pragma omp single
        {
          for (auto* arr : {&ctx.offsets, &ctx.diag_offsets}) {
            std::partial_sum(arr->begin(), arr->end(), arr->begin());
          }
          ctx.num_diags = ctx.diag_offsets.back();
          ctx.edges.resize(ctx.offsets.back());
          ctx.diag_geoms.resize(ctx.num_diags);
        }

#pragma omp for nowait
        for (int32_t net_idx = 0; net_idx < ctx.num_nets; ++net_idx) {
          if (ctx.offsets[net_idx] == ctx.offsets[net_idx + 1]) {
            continue;
          }
          int32_t straight_pos = ctx.offsets[net_idx];
          int32_t solver_pos = ctx.diagStart(net_idx);
          int32_t diag_pos = ctx.diag_offsets[net_idx];
          for (int32_t edge_idx = ctx.raw_start[net_idx]; edge_idx < ctx.raw_end[net_idx]; ++edge_idx) {
            if (isSolverEdge(edge_idx)) {
              ctx.edges[solver_pos++] = edge_idx;
              ctx.diag_geoms[diag_pos++] = ctx.edge_geoms[edge_idx];
            } else {
              ctx.edges[straight_pos++] = edge_idx;
            }
          }
        }

#pragma omp for
        for (int32_t tile = 0; tile < num_tiles; ++tile) {
          const int32_t b0 = tile * kTile;
          const int32_t len = std::min(kTile, ctx.num_bins - b0);
          double acc_h[kTile] = {};
          double acc_v[kTile] = {};
          for (int32_t t = 0; t < num_bufs; ++t) {
            float* loc_h = _scratch[t].local.data() + b0;
            float* loc_v = loc_h + ctx.num_bins;
            for (int32_t i = 0; i < len; ++i) {
              acc_h[i] += loc_h[i];
              acc_v[i] += loc_v[i];
            }
            std::memset(loc_h, 0, sizeof(float) * static_cast<size_t>(len));
            std::memset(loc_v, 0, sizeof(float) * static_cast<size_t>(len));
          }
          float* dst_h = ctx.straight_h.data() + b0;
          float* dst_v = ctx.straight_v.data() + b0;
          for (int32_t i = 0; i < len; ++i) {
            dst_h[i] = static_cast<float>(acc_h[i]);
            dst_v[i] = static_cast<float>(acc_v[i]);
          }
        }
      }
    }
    for (const std::exception_ptr& failure : failures) {
      if (failure) {
        std::rethrow_exception(failure);
      }
    }
    result.total_diagonal_edges = ctx.num_diags - promoted_count;
    result.total_straight_edges = ctx.offsets.back() - result.total_diagonal_edges;
    result.topo_ms = (omp_get_wtime() - ctx.start_time) * 1000.0 - result.prep_ms;
    return;
  }

  result.hard_l_dir.assign(ctx.num_edges, kFastEgrDirUnknown);
  result.soft_l_prob.assign(ctx.num_edges, 0.5f);
#pragma omp parallel for num_threads(_threads) reduction(+ : promoted_count)
  for (int32_t edge_idx = 0; edge_idx < ctx.num_edges; ++edge_idx) {
    if (isPaddingEdge(topo, edge_idx) || ctx.ignored[topo.edge_net_id[edge_idx]]) {
      result.soft_l_prob[edge_idx] = -1.0f;
      continue;
    }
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
    ctx.edge_geoms[edge_idx] = eg;
    const bool is_constant = std::abs(ax - bx) < 1e-4 || std::abs(ay - by) < 1e-4 || (a_ix == b_ix && a_iy == b_iy);
    if (ctx.outbox && is_constant && (a_ix != b_ix || a_iy != b_iy)) {
      if (macro_eval.lHits(eg, _grid, true) > 1e-6) {
        ctx.promoted[edge_idx] = 1;
        ++promoted_count;
      }
    }
    result.hard_l_dir[edge_idx] = is_constant ? kFastEgrDirStraight : kFastEgrDirHFirst;
  }

  for (int32_t edge_idx = 0; edge_idx < ctx.num_edges; ++edge_idx) {
    if (result.hard_l_dir[edge_idx] >= 0) {
      ++ctx.offsets[topo.edge_net_id[edge_idx] + 1];
      if (isSolverEdge(edge_idx)) {
        ++ctx.diag_offsets[topo.edge_net_id[edge_idx] + 1];
      }
    }
  }
  for (auto* arr : {&ctx.offsets, &ctx.diag_offsets}) {
    std::partial_sum(arr->begin(), arr->end(), arr->begin());
  }
  ctx.num_diags = ctx.diag_offsets.back();
  result.total_diagonal_edges = ctx.num_diags - promoted_count;
  result.total_straight_edges = ctx.offsets.back() - result.total_diagonal_edges;

  // Counting-sort each net into constant edges followed by equilibrium edges.
  ctx.edges.resize(ctx.offsets.back());
  ctx.diag_geoms.resize(ctx.num_diags);
  {
    std::vector<int32_t> cursor = ctx.offsets;
    for (int32_t pass = 0; pass < 2; ++pass) {
      for (int32_t edge_idx = 0; edge_idx < ctx.num_edges; ++edge_idx) {
        if (result.hard_l_dir[edge_idx] >= 0 && isSolverEdge(edge_idx) == (pass == 1)) {
          ctx.edges[cursor[topo.edge_net_id[edge_idx]]++] = edge_idx;
        }
      }
    }
  }

  ctx.tid_net_bounds.resize(_threads + 1);
  for (int32_t t = 0; t <= _threads; ++t) {
    ctx.tid_net_bounds[t] = static_cast<int32_t>(static_cast<int64_t>(ctx.num_nets) * t / _threads);
  }
  // Thread-owned CSR slices retain only constants that can overlap a diagonal of the same net.
  std::vector<std::exception_ptr> failures(_threads);
#pragma omp parallel for num_threads(_threads)
  for (int32_t tid = 0; tid < _threads; ++tid) {
    try {
      Scratch& scratch = _scratch[tid];
      auto& saved = ctx.mixed[tid];
      saved.clear();
      const int32_t net_begin = ctx.tid_net_bounds[tid];
      const int32_t net_end = ctx.tid_net_bounds[tid + 1];
      for (int32_t net_idx = net_begin; net_idx < net_end; ++net_idx) {
        ctx.straight_offsets[net_idx + tid] = static_cast<int32_t>(saved.size());
        if (ctx.offsets[net_idx] == ctx.offsets[net_idx + 1]) {
          continue;
        }
        const int32_t diag_begin = ctx.diagStart(net_idx);
        for (int32_t j = ctx.offsets[net_idx]; j < diag_begin; ++j) {
          ctx.visitLRoute(ctx.edge_geoms[ctx.edges[j]], true, 1.0f, [&](int32_t bin_idx, float weight) { scratch.add(bin_idx, weight); });
        }
        int32_t diag_pos = ctx.diag_offsets[net_idx];
        for (int32_t j = diag_begin; j < ctx.offsets[net_idx + 1]; ++j) {
          ctx.diag_geoms[diag_pos++] = ctx.edge_geoms[ctx.edges[j]];
        }
        scratch.flush([&](int32_t bin_idx, float weight) {
          scratch.local[bin_idx] += weight;
          if (diag_begin < ctx.offsets[net_idx + 1]) {
            saved.push_back({bin_idx, weight});
          }
        });
      }
      ctx.straight_offsets[net_end + tid] = static_cast<int32_t>(saved.size());
    } catch (...) {
      failures[tid] = std::current_exception();
    }
  }
  for (const std::exception_ptr& failure : failures) {
    if (failure) {
      std::rethrow_exception(failure);
    }
  }
  reduceScratch(ctx.straight_h, ctx.straight_v);
  result.topo_ms = (omp_get_wtime() - ctx.start_time) * 1000.0 - result.prep_ms;
}

void FastEgrSession::solveEquilibrium(RefreshContext& ctx)
{
  const FastEgrRefreshConfig& config = ctx.config;
  FastEgrResult& result = ctx.result;
  const MacroEval macro_eval = ctx.makeMacroEval(_macro_h, _macro_v);

  ctx.state.assign(ctx.num_diags, EdgeState{});
  ctx.plans.clear();
  ctx.plans.resize(ctx.outbox ? ctx.num_diags : 0);
  ctx.z_plans.clear();
  ctx.z_plans.resize(ctx.cong_z ? ctx.num_diags : 0);
  ctx.dh.resize(ctx.num_bins);
  ctx.dv.resize(ctx.num_bins);
  ctx.ch.resize(ctx.num_bins);
  ctx.cv.resize(ctx.num_bins);
  ctx.base_h.resize(ctx.num_bins);
  ctx.base_v.resize(ctx.num_bins);
  ctx.cost_prefix_h.resize(static_cast<size_t>(_grid.nx + 1) * _grid.ny);
  ctx.cost_prefix_v.resize(static_cast<size_t>(_grid.nx) * (_grid.ny + 1));
  if (ctx.need_ovfl_prefix) {
    ctx.ov_h.resize(ctx.num_bins);
    ctx.ov_v.resize(ctx.num_bins);
    ctx.ovfl_prefix_h.resize(static_cast<size_t>(_grid.nx + 1) * _grid.ny);
    ctx.ovfl_prefix_v.resize(static_cast<size_t>(_grid.nx) * (_grid.ny + 1));
  }

  auto binCost = [&](float cap, float fix, float base, float diag, bool macro) {
    if (cap <= 1e-6f) {
      return config.w_macro;
    }
    if (config.solver_use_eff_cap) {
      const float usable = std::max(cap - fix, std::max(1e-6f, config.eff_cap_floor_ratio) * cap);
      const float dyn = std::max(0.0f, base + diag - fix);
      const float u = std::min(20.0f, dyn / usable);
      const float ov = std::min(19.0f, std::max(0.0f, base + diag - cap) / usable);
      return config.w_ovfl * ov * ov + config.w_util * u * u + (macro ? config.w_macro : 0.0f);
    }
    const float u = std::min(20.0f, (base + diag) / cap);
    const float ov = std::max(0.0f, u - 1.0f);
    return config.w_ovfl * ov * ov + config.w_util * u * u + (macro ? config.w_macro : 0.0f);
  };

  constexpr int32_t kTile = 256;
  const int32_t num_tiles = (ctx.num_bins + kTile - 1) / kTile;
  const int32_t num_bufs = static_cast<int32_t>(_scratch.size());
  const double tau = std::max(config.tau, 1e-6f);
  std::vector<std::exception_ptr> failures(_threads);
  std::atomic<bool> failed{false};

  // Run Jacobi equilibrium iterations inside a single parallel region.
#pragma omp parallel num_threads(_threads)
  {
    const int32_t tid = omp_get_thread_num();
    Scratch& scratch = _scratch[tid];
    const int32_t net_begin = ctx.tid_net_bounds[tid];
    const int32_t net_end = ctx.tid_net_bounds[tid + 1];

#pragma omp for nowait
    for (int32_t i = 0; i < ctx.num_bins; ++i) {
      ctx.base_h[i] = result.fix_usage_h[i] + ctx.straight_h[i] + (config.include_mov_usage_in_solver ? result.mov_usage_h[i] : 0.0f);
      ctx.base_v[i] = result.fix_usage_v[i] + ctx.straight_v[i] + (config.include_mov_usage_in_solver ? result.mov_usage_v[i] : 0.0f);
    }

    for (int32_t iter = 0; iter <= config.num_iters; ++iter) {
      try {
        for (int32_t net_idx = net_begin; net_idx < net_end; ++net_idx) {
          const int32_t first = ctx.diagStart(net_idx);
          if (first == ctx.offsets[net_idx + 1]) {
            continue;
          }
          const bool is_single_edge = ctx.offsets[net_idx + 1] - ctx.offsets[net_idx] == 1;
          bool used_scratch = !is_single_edge;
          for (int32_t j = first; j < ctx.offsets[net_idx + 1]; ++j) {
            const int32_t edge_idx = ctx.edges[j];
            const int32_t diag_idx = ctx.diag_offsets[net_idx] + j - first;
            const EdgeGeom& eg = ctx.diag_geoms[diag_idx];
            EdgeState& edge_state = ctx.state[diag_idx];
            float& prob = result.soft_l_prob[edge_idx];
            edge_state.straight_blocked = result.hard_l_dir[edge_idx] == kFastEgrDirStraight;
            edge_state.is_outbox_u = false;
            edge_state.is_congestion_z = false;
            edge_state.trunk_a = -1;
            edge_state.trunk_b = -1;
            if (edge_state.straight_blocked) {
              edge_state.split = -1;
              prob = -1.0f;
              const Geometry geom = ctx.geometry(edge_idx);
              updateSoftOutbox(ctx.plans[diag_idx], geom, _grid, config, ctx.cost_prefix_h, ctx.cost_prefix_v, ctx.ovfl_prefix_h, ctx.ovfl_prefix_v, macro_eval,
                               macro_eval.lHits(eg, _grid, true), iter, edge_state);
            } else if (iter == 0) {
              const bool bh = macro_eval.lHits(eg, _grid, true) > 1e-6;
              const bool bv = macro_eval.lHits(eg, _grid, false) > 1e-6;
              edge_state.both_blocked = bh && bv;
              if (bh != bv) {
                prob = bv ? 1.0f : 0.0f;
              }
            } else {
              const double cost_h = macro_eval.lPathCost(eg, _grid, true, ctx.cost_prefix_h, ctx.cost_prefix_v);
              const double cost_v = macro_eval.lPathCost(eg, _grid, false, ctx.cost_prefix_h, ctx.cost_prefix_v);
              prob = (1.0f - config.eta) * prob + config.eta * sigmoid((cost_v - cost_h) / tau);
              edge_state.split = -1;
              if (edge_state.both_blocked) {
                const Geometry geom = ctx.geometry(edge_idx);
                if (config.enable_macro_inbox_z) {
                  const bool has_untruncated = findInBoxZ(geom, _grid, std::min(cost_h, cost_v), ctx.cost_prefix_h, ctx.cost_prefix_v, macro_eval, edge_state);
                  if (!ctx.outbox && iter == 1 && !has_untruncated) {
                    edge_state.both_blocked = false;
                  }
                }
                if (edge_state.both_blocked && ctx.outbox) {
                  const double hits = edge_state.split >= 0 ? macro_eval.hits(geom, _grid, geom.route(edge_state.horizontal_z, edge_state.split, _grid))
                                                            : std::min(macro_eval.lHits(eg, _grid, true), macro_eval.lHits(eg, _grid, false));
                  if (hits > 1e-6) {
                    updateSoftOutbox(ctx.plans[diag_idx], geom, _grid, config, ctx.cost_prefix_h, ctx.cost_prefix_v, ctx.ovfl_prefix_h, ctx.ovfl_prefix_v,
                                     macro_eval, hits, iter, edge_state);
                  } else {
                    ctx.plans[diag_idx].reset();
                  }
                }
              }
              if (ctx.cong_z && !edge_state.is_outbox_u && edge_state.split < 0 && eg.a_ix != eg.b_ix && eg.a_iy != eg.b_iy) {
                if (ctx.z_plans[diag_idx]
                    || (macro_eval.lRawCost(eg, _grid, true, ctx.ovfl_prefix_h, ctx.ovfl_prefix_v) > 1e-4
                        && macro_eval.lRawCost(eg, _grid, false, ctx.ovfl_prefix_h, ctx.ovfl_prefix_v) > 1e-4)) {
                  const Geometry geom = ctx.geometry(edge_idx);
                  updateCongestionZ(ctx.z_plans[diag_idx], geom, _grid, config, ctx.cost_prefix_h, ctx.cost_prefix_v, macro_eval, prob, iter, edge_state);
                }
              }
            }
            const bool dedup = !is_single_edge || edge_state.split >= 0 || edge_state.is_outbox_u || edge_state.is_congestion_z;
            if (dedup) {
              used_scratch = true;
            }
            auto deposit = [&](int32_t bin_idx, float weight) {
              if (!dedup) {
                scratch.local[bin_idx] += weight;
              } else {
                scratch.add(bin_idx, weight);
              }
            };
            if (edge_state.is_outbox_u) {
              const Geometry geom = ctx.geometry(edge_idx);
              ctx.plans[diag_idx]->visit(geom, _grid, [&](const Path& path, float weight) { ctx.visitPath(path, weight, deposit); });
            } else if (edge_state.is_congestion_z) {
              const Geometry geom = ctx.geometry(edge_idx);
              ctx.z_plans[diag_idx]->visit(geom, _grid, [&](const Path& path, float weight) { ctx.visitPath(path, weight, deposit); });
            } else if (edge_state.split >= 0) {
              const Geometry geom = ctx.geometry(edge_idx);
              ctx.visitPath(geom.route(edge_state.horizontal_z, edge_state.split, _grid), 1.0f, deposit);
            } else if (edge_state.straight_blocked) {
              ctx.visitLRoute(eg, true, 1.0f, deposit);
            } else {
              ctx.visitLRoute(eg, true, prob, deposit);
              ctx.visitLRoute(eg, false, 1.0f - prob, deposit);
            }
          }
          if (used_scratch) {
            if (!is_single_edge) {
              for (int32_t j = ctx.straight_offsets[net_idx + tid]; j < ctx.straight_offsets[net_idx + tid + 1]; ++j) {
                const auto [bin_idx, constant] = ctx.mixed[tid][j];
                scratch.value[bin_idx] = std::min(scratch.value[bin_idx], 1.0f - constant);
              }
            }
            scratch.flush([&](int32_t bin_idx, float weight) { scratch.local[bin_idx] += weight; });
          }
        }
      } catch (...) {
        failures[tid] = std::current_exception();
        failed.store(true, std::memory_order_relaxed);
      }

#pragma omp barrier
      if (failed.load(std::memory_order_relaxed)) {
        break;
      }

      const bool next_iter = iter < config.num_iters;
#pragma omp for
      for (int32_t tile = 0; tile < num_tiles; ++tile) {
        const int32_t b0 = tile * kTile;
        const int32_t len = std::min(kTile, ctx.num_bins - b0);
        double acc_h[kTile] = {};
        double acc_v[kTile] = {};
        for (int32_t t = 0; t < num_bufs; ++t) {
          float* loc_h = _scratch[t].local.data() + b0;
          float* loc_v = loc_h + ctx.num_bins;
          for (int32_t i = 0; i < len; ++i) {
            acc_h[i] += loc_h[i];
            acc_v[i] += loc_v[i];
          }
          std::memset(loc_h, 0, sizeof(float) * static_cast<size_t>(len));
          std::memset(loc_v, 0, sizeof(float) * static_cast<size_t>(len));
        }
        if (next_iter) {
          for (int32_t i = 0; i < len; ++i) {
            const int32_t b = b0 + i;
            const float dh_val = static_cast<float>(acc_h[i]);
            const float dv_val = static_cast<float>(acc_v[i]);
            ctx.dh[b] = dh_val;
            ctx.dv[b] = dv_val;
            ctx.ch[b] = binCost(result.raw_capacity_h[b], result.fix_usage_h[b], ctx.base_h[b], dh_val, result.macro_block_h[b]);
            ctx.cv[b] = binCost(result.raw_capacity_v[b], result.fix_usage_v[b], ctx.base_v[b], dv_val, result.macro_block_v[b]);
            if (ctx.need_ovfl_prefix) {
              ctx.ov_h[b]
                  = result.raw_capacity_h[b] > 1e-6f ? std::max(0.0f, ctx.base_h[b] + dh_val - result.raw_capacity_h[b]) / result.raw_capacity_h[b] : 0.0f;
              ctx.ov_v[b]
                  = result.raw_capacity_v[b] > 1e-6f ? std::max(0.0f, ctx.base_v[b] + dv_val - result.raw_capacity_v[b]) / result.raw_capacity_v[b] : 0.0f;
            }
          }
        } else {
          float* dst_h = ctx.dh.data() + b0;
          float* dst_v = ctx.dv.data() + b0;
          for (int32_t i = 0; i < len; ++i) {
            dst_h[i] = static_cast<float>(acc_h[i]);
            dst_v[i] = static_cast<float>(acc_v[i]);
          }
        }
      }

      if (next_iter) {
        _grid.prefixInParallel(true, ctx.ch, ctx.cost_prefix_h, _threads);
        _grid.prefixInParallel(false, ctx.cv, ctx.cost_prefix_v, _threads);
        if (ctx.need_ovfl_prefix) {
          _grid.prefixInParallel(true, ctx.ov_h, ctx.ovfl_prefix_h, _threads);
          _grid.prefixInParallel(false, ctx.ov_v, ctx.ovfl_prefix_v, _threads);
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
  const FastEgrRefreshConfig& config = ctx.config;
  FastEgrResult& result = ctx.result;
  const FastEgrExternalSteinerInput& topo = *ctx.ext;

  const float pin_coeff_h = std::max(0.0f, _bottom_layer_horizontal ? config.pin_via_bottom_coeff : config.pin_via_orth_coeff);
  const float pin_coeff_v = std::max(0.0f, _bottom_layer_horizontal ? config.pin_via_orth_coeff : config.pin_via_bottom_coeff);
  ctx.pin_vias = pin_coeff_h > 0.0f || pin_coeff_v > 0.0f;

  // Keep promoted straight edges out of the per-net hysteresis ranges.
  ctx.history_offsets.clear();
  if (config.update_history && ctx.num_diags != result.total_diagonal_edges) {
    ctx.history_offsets.assign(ctx.num_nets + 1, 0);
    for (int32_t edge_idx = 0; edge_idx < ctx.num_edges; ++edge_idx) {
      if (result.hard_l_dir[edge_idx] == kFastEgrDirHFirst) {
        ++ctx.history_offsets[topo.edge_net_id[edge_idx] + 1];
      }
    }
    std::partial_sum(ctx.history_offsets.begin(), ctx.history_offsets.end(), ctx.history_offsets.begin());
  }
  ctx.history.resize(config.update_history ? result.total_diagonal_edges : 0);

  std::unordered_map<int32_t, int32_t> previous_slots;
  if (!result.history_reset_triggered && !_prev_net_keys.empty()) {
    previous_slots.reserve(_prev_net_keys.size());
    for (size_t i = 0; i < _prev_net_keys.size(); ++i) {
      previous_slots.emplace(_prev_net_keys[i], static_cast<int32_t>(i));
    }
  }

  result.via_demand_h.resize(ctx.num_bins);
  result.via_demand_v.resize(ctx.num_bins);
  constexpr int32_t kTile = 256;
  const int32_t num_tiles = (ctx.num_bins + kTile - 1) / kTile;
  const int32_t num_bufs = static_cast<int32_t>(_scratch.size());

  // Calibrated vias need half-bend counts even when the per-bend track weight is zero.
  const float bend_scale = ctx.pin_vias ? 1.0f : config.via_weight;
  int32_t matched = 0;
  int32_t flipped = 0;
  int32_t detours = 0;
  int32_t outbox_detours = 0;
  int32_t cong_z_edges = 0;
  std::vector<double> thread_vias(_threads, 0.0);

#pragma omp parallel num_threads(_threads) reduction(+ : matched, flipped, detours, outbox_detours, cong_z_edges)
  {
    const int32_t tid = omp_get_thread_num();
    auto& local = _scratch[tid].local;
#pragma omp for schedule(static)
    for (int32_t net_idx = 0; net_idx < ctx.num_nets; ++net_idx) {
      int32_t prev_slot = ctx.net_keys.empty() ? net_idx : ctx.net_keys[net_idx];
      if (!previous_slots.empty()) {
        auto it = previous_slots.find(prev_slot);
        prev_slot = it == previous_slots.end() ? -1 : it->second;
      }
      int32_t next_history = ctx.history_offsets.empty() ? ctx.diag_offsets[net_idx] : ctx.history_offsets[net_idx];
      const int32_t diag_begin = ctx.diagStart(net_idx);
      for (int32_t j = diag_begin; j < ctx.offsets[net_idx + 1]; ++j) {
        const int32_t edge_idx = ctx.edges[j];
        const int32_t diag_idx = ctx.diag_offsets[net_idx] + j - diag_begin;
        const EdgeGeom& eg = ctx.diag_geoms[diag_idx];
        const EdgeState edge_state = ctx.state[diag_idx];
        const float prob = result.soft_l_prob[edge_idx];

        if (!config.update_history && result.history_reset_triggered && !edge_state.straight_blocked) {
          result.hard_l_dir[edge_idx] = prob >= 0.5f ? kFastEgrDirHFirst : kFastEgrDirVFirst;
        } else if (!edge_state.straight_blocked) {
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
            double limit = config.steiner_match_max_dist_bins;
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
          const int32_t local_dir = old_local >= 0 && prob >= 0.5f - config.hysteresis_delta && prob <= 0.5f + config.hysteresis_delta
                                        ? old_local
                                        : (prob >= 0.5f ? kFastEgrDirHFirst : kFastEgrDirVFirst);
          result.hard_l_dir[edge_idx] = static_cast<int8_t>(local_dir);
          key.dir = static_cast<int8_t>(orient_flip ? 1 - local_dir : local_dir);
          if (old_local >= 0) {
            ++matched;
            if (old_local != local_dir) {
              ++flipped;
            }
          }
          if (config.update_history) {
            ctx.history[next_history++] = key;
          }
        }

        auto addBendBin = [&](int32_t ix, int32_t iy, float weight) { local[ix * _grid.ny + iy] += 0.5f * weight * bend_scale; };
        auto addPathBends = [&](const Path& path, float weight) {
          for (int32_t i = 1; i < path.count; ++i) {
            if (path.legs[i].horizontal != path.legs[i - 1].horizontal && isNonZeroSegment(path.legs[i - 1]) && isNonZeroSegment(path.legs[i])) {
              addBendBin(path.legs[i].a.ix, path.legs[i].a.iy, weight);
            }
          }
        };
        if (edge_state.split >= 0) {
          ++detours;
          const Geometry geom = ctx.geometry(edge_idx);
          if (edge_state.is_outbox_u) {
            ++outbox_detours;
            ctx.plans[diag_idx]->visit(geom, _grid, addPathBends);
          } else {
            addPathBends(geom.route(edge_state.horizontal_z, edge_state.split, _grid), 1.0f);
          }
        } else if (edge_state.is_congestion_z) {
          ++cong_z_edges;
          const Geometry geom = ctx.geometry(edge_idx);
          ctx.z_plans[diag_idx]->visit(geom, _grid, addPathBends);
        } else if (!edge_state.straight_blocked) {
          addBendBin(eg.b_ix, eg.a_iy, prob);
          addBendBin(eg.a_ix, eg.b_iy, 1.0f - prob);
        }
      }
    }

    double local_vias = 0.0;
#pragma omp for schedule(static)
    for (int32_t tile = 0; tile < num_tiles; ++tile) {
      const int32_t b0 = tile * kTile;
      const int32_t len = std::min(kTile, ctx.num_bins - b0);
      double acc[kTile] = {};
      for (int32_t t = 0; t < num_bufs; ++t) {
        float* loc = _scratch[t].local.data() + b0;
        for (int32_t i = 0; i < len; ++i) {
          acc[i] += loc[i];
        }
        std::memset(loc, 0, sizeof(float) * static_cast<size_t>(len));
      }
      if (ctx.pin_vias) {
        for (int32_t i = 0; i < len; ++i) {
          const int32_t b = b0 + i;
          const float half_bends = static_cast<float>(acc[i]);
          local_vias += half_bends;
          const float bend_demand = half_bends * config.via_weight;
          const float density = std::sqrt(std::max(0.0f, ctx.raw_pin_density[b] + half_bends));
          result.via_demand_h[b] = result.raw_capacity_h[b] <= 1e-6f ? 0.0f : (pin_coeff_h > 0.0f ? pin_coeff_h * density : bend_demand);
          result.via_demand_v[b] = result.raw_capacity_v[b] <= 1e-6f ? 0.0f : (pin_coeff_v > 0.0f ? pin_coeff_v * density : bend_demand);
        }
      } else {
        for (int32_t i = 0; i < len; ++i) {
          const int32_t b = b0 + i;
          const float v = static_cast<float>(acc[i]);
          result.via_demand_h[b] = v;
          result.via_demand_v[b] = v;
        }
      }
    }
    thread_vias[tid] = local_vias;
  }

  result.outbox_detour_edge_count = outbox_detours;
  result.congestion_z_edge_count = cong_z_edges;
  result.flip_ratio = matched > 0 ? static_cast<float>(flipped) / matched : 0.0f;
  result.macro_detour_edge_count = detours;
  if (ctx.pin_vias) {
    double gr_vias_sum = 0.0;
    for (int32_t t = 0; t < _threads; ++t) {
      gr_vias_sum += thread_vias[t];
    }
    result.gr_num_vias += gr_vias_sum;
  }
}

void FastEgrSession::finalizeDemandsAndMetrics(RefreshContext& ctx)
{
  const FastEgrRefreshConfig& config = ctx.config;
  FastEgrResult& result = ctx.result;
  const int32_t num_bins = ctx.num_bins;
  const double ref_pitch = std::max(_bottom_layer_pitch, 1e-3);
  const bool mask_macro = config.compute_inflation_map && config.mask_macro_blocked_overflow;
  const float cap_floor = std::max(1e-6f, config.eff_cap_floor_ratio);
  const bool count_non_pin_vias = !ctx.pin_vias && config.via_weight > 1e-6f;
  const bool include_mov = config.include_mov_usage_in_solver;

  result.wire_demand_h.resize(num_bins);
  result.overflow_h.resize(num_bins);
  result.wire_demand_v.resize(num_bins);
  result.overflow_v.resize(num_bins);
  ctx.util_h.resize(num_bins);
  ctx.util_v.resize(num_bins);
  ctx.overflowing.resize(num_bins);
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
    double gr_vias = 0.0;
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
    const int32_t tid = omp_get_thread_num();
    ThreadBinSums local_sums;
#pragma omp for schedule(static) reduction(max : max_h, max_v, inflation_max) reduction(+ : valid_h, valid_v, inflation_count)
    for (int32_t i = 0; i < num_bins; ++i) {
      const float cap_h = result.raw_capacity_h[i];
      const float fix_h = result.fix_usage_h[i];
      const float mov_h = include_mov ? result.mov_usage_h[i] : 0.0f;
      const float wire_h = ctx.straight_h[i] + ctx.dh[i];
      const float via_h = result.via_demand_h[i];
      const float total_h = fix_h + mov_h + wire_h + via_h;
      const float raw_ov_h = std::max(0.0f, total_h - cap_h);
      result.wire_demand_h[i] = wire_h;
      result.overflow_h[i] = raw_ov_h;
      if (cap_h > 1e-6f) {
        const float u = total_h / cap_h;
        ctx.util_h[i] = u;
        max_h = std::max(max_h, u);
        ++valid_h;
      } else {
        ctx.util_h[i] = -1.0f;
      }

      const float cap_v = result.raw_capacity_v[i];
      const float fix_v = result.fix_usage_v[i];
      const float mov_v = include_mov ? result.mov_usage_v[i] : 0.0f;
      const float wire_v = ctx.straight_v[i] + ctx.dv[i];
      const float via_v = result.via_demand_v[i];
      const float total_v = fix_v + mov_v + wire_v + via_v;
      const float raw_ov_v = std::max(0.0f, total_v - cap_v);
      result.wire_demand_v[i] = wire_v;
      result.overflow_v[i] = raw_ov_v;
      if (cap_v > 1e-6f) {
        const float u = total_v / cap_v;
        ctx.util_v[i] = u;
        max_v = std::max(max_v, u);
        ++valid_v;
      } else {
        ctx.util_v[i] = -1.0f;
      }

      const int32_t x = i / _grid.ny;
      const int32_t y = i % _grid.ny;
      const double dx = _grid.x_edges[x + 1] - _grid.x_edges[x];
      const double dy = _grid.y_edges[y + 1] - _grid.y_edges[y];
      const float ovfl_h = mask_macro && result.macro_block_h[i] ? 0.0f : raw_ov_h;
      const float ovfl_v = mask_macro && result.macro_block_v[i] ? 0.0f : raw_ov_v;
      const int32_t is_ovfl = (ovfl_h > 0.0f || ovfl_v > 0.0f) ? 1 : 0;
      ctx.overflowing[i] = is_ovfl;
      local_sums.est_shorts += ovfl_h * (0.5 * dx / ref_pitch) + ovfl_v * (0.5 * dy / ref_pitch) + (is_ovfl ? std::max(via_h, via_v) : 0.0f);
      local_sums.gr_wirelength += wire_h * dx + wire_v * dy;
      if (count_non_pin_vias) {
        local_sums.gr_vias += via_h / config.via_weight;
      }
      if (!config.compute_inflation_map) {
        continue;
      }
      float global_ovfl = 0.0f;
      float sum_cap = 0.0f;
      float sum_total = 0.0f;
      if (!(mask_macro && result.macro_block_h[i])) {
        sum_cap += cap_h;
        sum_total += total_h;
        if (cap_h > 1e-6f) {
          const float util = config.inflation_congestion_mode == 1 ? (wire_h + via_h) / std::max(cap_h - fix_h - mov_h, cap_floor * cap_h) : total_h / cap_h;
          global_ovfl = std::max(global_ovfl, util - 1.0f);
        }
      }
      if (!(mask_macro && result.macro_block_v[i])) {
        sum_cap += cap_v;
        sum_total += total_v;
        if (cap_v > 1e-6f) {
          const float util = config.inflation_congestion_mode == 1 ? (wire_v + via_v) / std::max(cap_v - fix_v - mov_v, cap_floor * cap_v) : total_v / cap_v;
          global_ovfl = std::max(global_ovfl, util - 1.0f);
        }
      }
      if (config.inflation_congestion_mode == 2) {
        global_ovfl = sum_cap > 1e-6f ? std::max(0.0f, sum_total / sum_cap - 1.0f) : 0.0f;
      }
      result.inflation_overflow[i] = global_ovfl;
      inflation_max = std::max(inflation_max, global_ovfl);
      inflation_count += global_ovfl > 0.0f ? 1 : 0;
      local_sums.inflation += global_ovfl;
    }
    thread_sums[tid] = local_sums;

#pragma omp sections
    {
#pragma omp section
      {
        finishTop1(ctx.util_h, valid_h, max_h, result.h_util_max, result.h_util_top1pct);
      }
#pragma omp section
      {
        finishTop1(ctx.util_v, valid_v, max_v, result.v_util_max, result.v_util_top1pct);
      }
    }
  }

  double est_shorts_sum = 0.0;
  double gr_wirelength_sum = 0.0;
  double gr_vias_sum = 0.0;
  double inflation_sum = 0.0;
  for (int32_t t = 0; t < _threads; ++t) {
    est_shorts_sum += thread_sums[t].est_shorts;
    gr_wirelength_sum += thread_sums[t].gr_wirelength;
    gr_vias_sum += thread_sums[t].gr_vias;
    inflation_sum += thread_sums[t].inflation;
  }
  result.est_shorts += est_shorts_sum;
  result.gr_wirelength += gr_wirelength_sum;
  result.gr_num_vias += gr_vias_sum;
  result.inflation_ovfl_max = inflation_max;
  result.inflation_ovfl_bin_ratio = static_cast<float>(inflation_count) / num_bins;
  result.inflation_ovfl_mean = static_cast<float>(inflation_sum / num_bins);
}

void FastEgrSession::computeOverflowStats(RefreshContext& ctx)
{
  const FastEgrRefreshConfig& config = ctx.config;
  FastEgrResult& result = ctx.result;
  ctx.overflow_h.resize(static_cast<size_t>(_grid.nx + 1) * _grid.ny);
  ctx.overflow_v.resize(static_cast<size_t>(_grid.nx) * (_grid.ny + 1));

  const bool want_net_ov = config.return_net_overflow;
  const bool mask_macro = config.mask_macro_blocked_overflow;
  if (want_net_ov) {
    ctx.ov_ratio_h.resize(ctx.num_bins);
    ctx.ov_ratio_v.resize(ctx.num_bins);
    ctx.net_ov_h_pref.resize(static_cast<size_t>(_grid.nx + 1) * _grid.ny);
    ctx.net_ov_v_pref.resize(static_cast<size_t>(_grid.nx) * (_grid.ny + 1));

    int32_t out_net_count = ctx.num_nets;
    if (!ctx.net_keys.empty()) {
      const int32_t max_key = *std::max_element(ctx.net_keys.begin(), ctx.net_keys.end());
      require(max_key >= 0 && max_key < (1 << 24), "Sparse net IDs exceed return_net_overflow capacity");
      out_net_count = max_key + 1;
    }
    result.net_overflow_h.assign(out_net_count, 0.0f);
    result.net_overflow_v.assign(out_net_count, 0.0f);
  }

  const bool interior_only = config.net_overflow_interior_only;
  const int32_t min_span = std::max(0, config.net_overflow_min_span_bins);
  const int32_t ny = _grid.ny;
  auto spanOvCost = [&](FastEgrSpan sp, bool horiz, int32_t col_x) {
    const int32_t span_bins = (sp.last - sp.first) / sp.stride;
    if (span_bins < min_span) {
      return 0.0;
    }
    const auto& pref = horiz ? ctx.net_ov_h_pref : ctx.net_ov_v_pref;
    if (interior_only) {
      if (span_bins >= 2) {
        const int32_t row_off = horiz ? 0 : col_x;
        return pref[sp.last + row_off] - pref[sp.first + sp.stride + row_off];
      }
      return 0.0;
    }
    return _grid.cost(sp, horiz ? 0 : col_x, pref);
  };
  auto pathAxisCost = [&](const Path& path, bool horiz) {
    double sum = 0.0;
    for (const RouteSegment& seg : path) {
      if (seg.horizontal != horiz) {
        continue;
      }
      sum += spanOvCost(segmentSpan(_grid, seg), horiz, seg.a.ix);
    }
    return sum;
  };
  auto hitsOverflowPath = [&](const Path& path, bool check_via) {
    if (pathPrefixCost(_grid, path, ctx.overflow_h, ctx.overflow_v) > 0.0) {
      return true;
    }
    if (check_via && config.via_weight > 0.0f) {
      for (int32_t i = 1; i < path.count; ++i) {
        if (path.legs[i].horizontal != path.legs[i - 1].horizontal && isNonZeroSegment(path.legs[i - 1]) && isNonZeroSegment(path.legs[i])) {
          const Point bend = path.legs[i].a;
          if (ctx.overflowing[bend.ix * ny + bend.iy]) {
            return true;
          }
        }
      }
    }
    return false;
  };
  auto hitsOverflowL = [&](const EdgeGeom& eg, bool h_first, bool check_via) {
    const int32_t h_row = h_first ? eg.a_iy : eg.b_iy;
    const int32_t v_col = h_first ? eg.b_ix : eg.a_ix;
    if (_grid.cost(eg.hSpan(h_row, ny), 0, ctx.overflow_h) + _grid.cost(eg.vSpan(v_col, ny), v_col, ctx.overflow_v) > 0.0) {
      return true;
    }
    if (check_via && config.via_weight > 0.0f) {
      if (ctx.overflowing[v_col * ny + h_row]) {
        return true;
      }
    }
    return false;
  };

  int32_t overflow_nets = 0;
#pragma omp parallel num_threads(_threads) reduction(+ : overflow_nets)
  {
    _grid.prefixInParallel(true, ctx.overflowing, ctx.overflow_h, _threads);
    _grid.prefixInParallel(false, ctx.overflowing, ctx.overflow_v, _threads);
    if (want_net_ov) {
#pragma omp for
      for (int32_t i = 0; i < ctx.num_bins; ++i) {
        ctx.ov_ratio_h[i] = (!(mask_macro && result.macro_block_h[i]) && result.raw_capacity_h[i] > 1e-6f && result.overflow_h[i] > 0.0f)
                                ? static_cast<double>(result.overflow_h[i]) / static_cast<double>(result.raw_capacity_h[i])
                                : 0.0;
        ctx.ov_ratio_v[i] = (!(mask_macro && result.macro_block_v[i]) && result.raw_capacity_v[i] > 1e-6f && result.overflow_v[i] > 0.0f)
                                ? static_cast<double>(result.overflow_v[i]) / static_cast<double>(result.raw_capacity_v[i])
                                : 0.0;
      }
      _grid.prefixInParallel(true, ctx.ov_ratio_h, ctx.net_ov_h_pref, _threads);
      _grid.prefixInParallel(false, ctx.ov_ratio_v, ctx.net_ov_v_pref, _threads);
    }
#pragma omp barrier

#pragma omp for
    for (int32_t net_idx = 0; net_idx < ctx.num_nets; ++net_idx) {
      bool hit = false;
      double sum_h = 0.0;
      double sum_v = 0.0;
      const int32_t diag_begin = ctx.diagStart(net_idx);
      const int32_t end_j = ctx.offsets[net_idx + 1];
      for (int32_t j = ctx.offsets[net_idx]; j < end_j; ++j) {
        if (!want_net_ov && hit) {
          break;
        }
        const int32_t edge_idx = ctx.edges[j];
        const EdgeGeom& eg = ctx.edge_geoms[edge_idx];
        const int32_t diag_idx = j < diag_begin ? -1 : ctx.diag_offsets[net_idx] + j - diag_begin;
        const EdgeState edge_state = diag_idx < 0 ? EdgeState{} : ctx.state[diag_idx];
        if (edge_state.is_outbox_u && ctx.plans[diag_idx]) {
          const Geometry geom = ctx.geometry(edge_idx);
          ctx.plans[diag_idx]->visit(geom, _grid, [&](const Path& path, float weight) {
            if (!hit && hitsOverflowPath(path, true)) {
              hit = true;
            }
            if (want_net_ov && weight > 0.0f) {
              sum_h += static_cast<double>(weight) * pathAxisCost(path, true);
              sum_v += static_cast<double>(weight) * pathAxisCost(path, false);
            }
          });
        } else if (edge_state.is_congestion_z && ctx.z_plans[diag_idx]) {
          const Geometry geom = ctx.geometry(edge_idx);
          ctx.z_plans[diag_idx]->visit(geom, _grid, [&](const Path& path, float weight) {
            if (!hit && hitsOverflowPath(path, true)) {
              hit = true;
            }
            if (want_net_ov && weight > 0.0f) {
              sum_h += static_cast<double>(weight) * pathAxisCost(path, true);
              sum_v += static_cast<double>(weight) * pathAxisCost(path, false);
            }
          });
        } else if (edge_state.split >= 0) {
          const Geometry geom = ctx.geometry(edge_idx);
          const Path path = geom.route(edge_state.horizontal_z, edge_state.split, _grid);
          if (!hit && hitsOverflowPath(path, true)) {
            hit = true;
          }
          if (want_net_ov) {
            sum_h += pathAxisCost(path, true);
            sum_v += pathAxisCost(path, false);
          }
        } else if (j < diag_begin || edge_state.straight_blocked) {
          if (!hit && hitsOverflowL(eg, true, false)) {
            hit = true;
          }
          if (want_net_ov) {
            sum_h += spanOvCost(eg.hSpan(eg.a_iy, ny), true, 0);
            sum_v += spanOvCost(eg.vSpan(eg.b_ix, ny), false, eg.b_ix);
          }
        } else {
          const float prob = result.soft_l_prob[edge_idx];
          if (prob > 0.0f) {
            if (!hit && hitsOverflowL(eg, true, true)) {
              hit = true;
            }
            if (want_net_ov) {
              sum_h += static_cast<double>(prob) * spanOvCost(eg.hSpan(eg.a_iy, ny), true, 0);
              sum_v += static_cast<double>(prob) * spanOvCost(eg.vSpan(eg.b_ix, ny), false, eg.b_ix);
            }
          }
          if (prob < 1.0f) {
            if (!hit && hitsOverflowL(eg, false, true)) {
              hit = true;
            }
            if (want_net_ov) {
              const double wv = static_cast<double>(1.0f - prob);
              sum_h += wv * spanOvCost(eg.hSpan(eg.b_iy, ny), true, 0);
              sum_v += wv * spanOvCost(eg.vSpan(eg.a_ix, ny), false, eg.a_ix);
            }
          }
        }
      }
      if (hit) {
        ++overflow_nets;
      }
      if (want_net_ov) {
        const int32_t out_net = ctx.net_keys.empty() ? net_idx : ctx.net_keys[net_idx];
        result.net_overflow_h[out_net] = static_cast<float>(sum_h);
        result.net_overflow_v[out_net] = static_cast<float>(sum_v);
      }
    }
  }
  result.num_overflow_nets = overflow_nets;
}

void FastEgrSession::exportDetourTopology(RefreshContext& ctx)
{
  const FastEgrRefreshConfig& config = ctx.config;
  FastEgrResult& result = ctx.result;
  if (config.return_topology) {
    for (int32_t net_idx = 0; net_idx < ctx.num_nets; ++net_idx) {
      const int32_t diag_begin = ctx.diagStart(net_idx);
      for (int32_t j = diag_begin; j < ctx.offsets[net_idx + 1]; ++j) {
        const int32_t diag_idx = ctx.diag_offsets[net_idx] + j - diag_begin;
        const EdgeState edge_state = ctx.state[diag_idx];
        Path path{};
        if (edge_state.split >= 0) {
          path = edge_state.is_outbox_u
                     ? ctx.geometry(ctx.edges[j]).routeDetour(edge_state.horizontal_z, edge_state.split, edge_state.trunk_a, edge_state.trunk_b, _grid)
                     : ctx.geometry(ctx.edges[j]).route(edge_state.horizontal_z, edge_state.split, _grid);
        } else if (edge_state.is_congestion_z && ctx.z_plans[diag_idx]) {
          const PatternCand& rep = ctx.z_plans[diag_idx]->cands[ctx.z_plans[diag_idx]->best_idx];
          if (rep.split < 0) {
            continue;
          }
          path = ctx.geometry(ctx.edges[j]).route(rep.horizontal, rep.split, _grid);
        } else {
          continue;
        }
        const int32_t edge_idx = ctx.edges[j];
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
  } else {
    Floats().swap(result.steiner_x);
    Floats().swap(result.steiner_y);
    std::vector<int32_t>().swap(result.edge_from);
    std::vector<int32_t>().swap(result.edge_to);
    std::vector<int32_t>().swap(result.edge_net_id);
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
  _prev_edges.swap(ctx.history);
  if (ctx.history_offsets.empty()) {
    _prev_net_edge_offsets.swap(ctx.diag_offsets);
  } else {
    _prev_net_edge_offsets.swap(ctx.history_offsets);
  }
}

}  // namespace irt

// SPDX-License-Identifier: MulanPSL-2.0
#include "MasterNetwork.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <limits>
#include <map>
#include <stdexcept>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace iemir {
namespace {

constexpr double kGeomEps = 1.e-6;
constexpr double kOverlapMinDbu = 0.5;
constexpr double kOverlapMinAreaDbu2 = 0.25;
constexpr double kBoundaryTolDbu = 0.5;
constexpr int kMaxSubdivisions = 16;

double tileXLeftAt(const MasterTile& tile, double y)
{
  const double dy = tile.y_hi - tile.y_lo;
  if (dy <= kGeomEps) {
    return tile.x_lo_l;
  }
  const double t = std::clamp((y - tile.y_lo) / dy, 0.0, 1.0);
  return tile.x_lo_l + t * (tile.x_hi_l - tile.x_lo_l);
}

double tileXRightAt(const MasterTile& tile, double y)
{
  const double dy = tile.y_hi - tile.y_lo;
  if (dy <= kGeomEps) {
    return tile.x_lo_r;
  }
  const double t = std::clamp((y - tile.y_lo) / dy, 0.0, 1.0);
  return tile.x_lo_r + t * (tile.x_hi_r - tile.x_lo_r);
}

void computeTileMetrics(MasterTile& tile)
{
  const double h = tile.y_hi - tile.y_lo;
  const double b0 = std::max(0.0, tile.x_lo_r - tile.x_lo_l);
  const double b1 = std::max(0.0, tile.x_hi_r - tile.x_hi_l);
  const double b_sum = b0 + b1;
  tile.area_dbu2 = 0.5 * b_sum * h;
  if (b_sum > kGeomEps) {
    const double m0 = 0.5 * (tile.x_lo_l + tile.x_lo_r);
    const double m1 = 0.5 * (tile.x_hi_l + tile.x_hi_r);
    tile.cy = tile.y_lo + h * (b0 + 2.0 * b1) / (3.0 * b_sum);
    tile.cx = (m0 * (2.0 * b0 + b1) + m1 * (b0 + 2.0 * b1)) / (3.0 * b_sum);
  } else {
    tile.cx = 0.25 * (tile.x_lo_l + tile.x_lo_r + tile.x_hi_l + tile.x_hi_r);
    tile.cy = 0.5 * (tile.y_lo + tile.y_hi);
  }
  tile.center = Point{
      static_cast<int32_t>(std::llround(tile.cx)),
      static_cast<int32_t>(std::llround(tile.cy)),
  };
}

class TileBVH
{
 public:
  void build(const std::vector<MasterTile>& all_tiles, const std::vector<std::size_t>& tile_ids)
  {
    _items.clear();
    _nodes.clear();
    if (tile_ids.empty()) {
      return;
    }
    _items.reserve(tile_ids.size());
    for (std::size_t tid : tile_ids) {
      const Rect b = all_tiles[tid].boundingBox();
      _items.push_back(Item{tid, b.low_x, b.low_y, b.high_x, b.high_y});
    }
    _nodes.reserve(_items.size() * 2);
    buildRecursive(0, _items.size());
  }

  void queryBox(int32_t min_x, int32_t min_y, int32_t max_x, int32_t max_y, std::vector<std::size_t>& out) const
  {
    out.clear();
    if (_nodes.empty()) {
      return;
    }
    std::vector<std::size_t> stack;
    stack.reserve(64);
    stack.push_back(0);
    while (!stack.empty()) {
      const Node& node = _nodes[stack.back()];
      stack.pop_back();
      if (node.max_x < min_x || max_x < node.min_x || node.max_y < min_y || max_y < node.min_y) {
        continue;
      }
      if (node.count > 0) {
        for (std::size_t i = 0; i < node.count; ++i) {
          const Item& item = _items[node.first + i];
          if (item.max_x >= min_x && max_x >= item.min_x && item.max_y >= min_y && max_y >= item.min_y) {
            out.push_back(item.tile_id);
          }
        }
      } else {
        stack.push_back(node.right);
        stack.push_back(node.left);
      }
    }
  }

 private:
  static constexpr std::size_t kLeafSize = 8;

  struct Item
  {
    std::size_t tile_id = 0;
    int32_t min_x = 0;
    int32_t min_y = 0;
    int32_t max_x = 0;
    int32_t max_y = 0;
  };

  struct Node
  {
    int32_t min_x = std::numeric_limits<int32_t>::max();
    int32_t min_y = std::numeric_limits<int32_t>::max();
    int32_t max_x = std::numeric_limits<int32_t>::min();
    int32_t max_y = std::numeric_limits<int32_t>::min();
    std::size_t left = 0;
    std::size_t right = 0;
    std::size_t first = 0;
    std::size_t count = 0;
  };

  std::size_t buildRecursive(std::size_t begin, std::size_t end)
  {
    const std::size_t node_idx = _nodes.size();
    _nodes.push_back(Node{});
    int32_t min_x = std::numeric_limits<int32_t>::max();
    int32_t min_y = std::numeric_limits<int32_t>::max();
    int32_t max_x = std::numeric_limits<int32_t>::min();
    int32_t max_y = std::numeric_limits<int32_t>::min();
    for (std::size_t i = begin; i < end; ++i) {
      min_x = std::min(min_x, _items[i].min_x);
      min_y = std::min(min_y, _items[i].min_y);
      max_x = std::max(max_x, _items[i].max_x);
      max_y = std::max(max_y, _items[i].max_y);
    }
    _nodes[node_idx].min_x = min_x;
    _nodes[node_idx].min_y = min_y;
    _nodes[node_idx].max_x = max_x;
    _nodes[node_idx].max_y = max_y;

    const std::size_t count = end - begin;
    if (count <= kLeafSize) {
      _nodes[node_idx].first = begin;
      _nodes[node_idx].count = count;
      return node_idx;
    }

    const bool split_x = (static_cast<int64_t>(max_x) - min_x) >= (static_cast<int64_t>(max_y) - min_y);
    const std::size_t mid = begin + count / 2;
    std::nth_element(_items.begin() + static_cast<std::ptrdiff_t>(begin),
                     _items.begin() + static_cast<std::ptrdiff_t>(mid),
                     _items.begin() + static_cast<std::ptrdiff_t>(end),
                     [split_x](const Item& a, const Item& b) {
                       if (split_x) {
                         return static_cast<int64_t>(a.min_x) + a.max_x < static_cast<int64_t>(b.min_x) + b.max_x;
                       }
                       return static_cast<int64_t>(a.min_y) + a.max_y < static_cast<int64_t>(b.min_y) + b.max_y;
                     });
    const std::size_t left = buildRecursive(begin, mid);
    const std::size_t right = buildRecursive(mid, end);
    _nodes[node_idx].left = left;
    _nodes[node_idx].right = right;
    return node_idx;
  }

  std::vector<Item> _items;
  std::vector<Node> _nodes;
};

struct NonHorizEdge
{
  double x0 = 0.0;
  double y0 = 0.0;
  double x1 = 0.0;
  double y1 = 0.0;
};

struct ActiveSpan
{
  double x_bot = 0.0;
  double x_top = 0.0;
};

double polygonAreaDbu2(const Polygon2D& poly)
{
  double area2 = 0.0;
  const std::size_t n = poly.vertices.size();
  for (std::size_t i = 0; i < n; ++i) {
    const Point& a = poly.vertices[i];
    const Point& b = poly.vertices[(i + 1) % n];
    area2 += static_cast<double>(a.x) * static_cast<double>(b.y)
             - static_cast<double>(b.x) * static_cast<double>(a.y);
  }
  return 0.5 * std::abs(area2);
}

void decomposePolygonIntoTiles(const Polygon2D& poly, int32_t layer_id, const std::string& layer_name,
                               std::size_t polygon_id, double min_subdiv_pitch_dbu, const std::string& master_name,
                               std::vector<MasterTile>& out_tiles, std::vector<std::size_t>& out_layer_tile_ids,
                               std::vector<std::size_t>& out_poly_tile_ids)
{
  const std::size_t n = poly.vertices.size();
  if (n < 3) {
    return;
  }

  std::vector<int32_t> ys;
  ys.reserve(n);
  std::vector<NonHorizEdge> edges;
  edges.reserve(n);
  for (std::size_t i = 0; i < n; ++i) {
    const Point& a = poly.vertices[i];
    const Point& b = poly.vertices[(i + 1) % n];
    ys.push_back(a.y);
    if (a.y == b.y) {
      continue;  // Horizontal edges (including keyhole hole-bridges) are skipped by scanline slabs.
    }
    if (a.y < b.y) {
      edges.push_back(NonHorizEdge{static_cast<double>(a.x), static_cast<double>(a.y),
                                   static_cast<double>(b.x), static_cast<double>(b.y)});
    } else {
      edges.push_back(NonHorizEdge{static_cast<double>(b.x), static_cast<double>(b.y),
                                   static_cast<double>(a.x), static_cast<double>(a.y)});
    }
  }
  std::sort(ys.begin(), ys.end());
  ys.erase(std::unique(ys.begin(), ys.end()), ys.end());
  if (ys.size() < 2 || edges.empty()) {
    return;
  }

  double decomposed_area = 0.0;
  std::vector<ActiveSpan> spans;
  spans.reserve(edges.size());

  auto emitTile = [&](double y_lo, double y_hi, double x_lo_l, double x_lo_r, double x_hi_l, double x_hi_r) {
    MasterTile tile;
    tile.id = out_tiles.size();
    tile.layer_id = layer_id;
    tile.layer_name = layer_name;
    tile.polygon_id = polygon_id;
    tile.y_lo = y_lo;
    tile.y_hi = y_hi;
    tile.x_lo_l = x_lo_l;
    tile.x_lo_r = x_lo_r;
    tile.x_hi_l = x_hi_l;
    tile.x_hi_r = x_hi_r;
    computeTileMetrics(tile);
    if (tile.area_dbu2 <= kGeomEps) {
      return;
    }
    decomposed_area += tile.area_dbu2;
    out_layer_tile_ids.push_back(tile.id);
    out_poly_tile_ids.push_back(tile.id);
    out_tiles.push_back(std::move(tile));
  };

  for (std::size_t yi = 0; yi + 1 < ys.size(); ++yi) {
    const double y_lo = static_cast<double>(ys[yi]);
    const double y_hi = static_cast<double>(ys[yi + 1]);
    if (y_hi <= y_lo) {
      continue;
    }
    spans.clear();
    for (const auto& e : edges) {
      if (e.y0 <= y_lo && e.y1 >= y_hi) {
        const double inv_dy = 1.0 / (e.y1 - e.y0);
        const double x_bot = e.x0 + (e.x1 - e.x0) * ((y_lo - e.y0) * inv_dy);
        const double x_top = e.x0 + (e.x1 - e.x0) * ((y_hi - e.y0) * inv_dy);
        spans.push_back(ActiveSpan{x_bot, x_top});
      }
    }
    if (spans.empty()) {
      continue;
    }
    if ((spans.size() % 2) != 0) {
      throw std::runtime_error("Non-even scanline edge crossings while decomposing polygon on layer '" + layer_name
                               + "' of IO master '" + master_name + "'");
    }
    std::sort(spans.begin(), spans.end(), [](const ActiveSpan& a, const ActiveSpan& b) {
      const double ma = a.x_bot + a.x_top;
      const double mb = b.x_bot + b.x_top;
      if (std::abs(ma - mb) > kGeomEps) {
        return ma < mb;
      }
      if (std::abs(a.x_bot - b.x_bot) > kGeomEps) {
        return a.x_bot < b.x_bot;
      }
      return a.x_top < b.x_top;
    });

    for (std::size_t k = 0; k < spans.size(); k += 2) {
      const ActiveSpan& left = spans[k];
      const ActiveSpan& right = spans[k + 1];
      const double b0 = right.x_bot - left.x_bot;
      const double b1 = right.x_top - left.x_top;
      if (b0 < -kGeomEps || b1 < -kGeomEps || (b0 + b1) <= kGeomEps) {
        continue;
      }
      const double x_lo_l = left.x_bot;
      const double x_lo_r = std::max(left.x_bot, right.x_bot);
      const double x_hi_l = left.x_top;
      const double x_hi_r = std::max(left.x_top, right.x_top);
      const bool rect = std::abs(x_lo_l - x_hi_l) <= kGeomEps && std::abs(x_lo_r - x_hi_r) <= kGeomEps;
      if (!rect) {
        emitTile(y_lo, y_hi, x_lo_l, x_lo_r, x_hi_l, x_hi_r);
        continue;
      }

      const double w = x_lo_r - x_lo_l;
      const double h = y_hi - y_lo;
      const double x_pitch = std::max(h, min_subdiv_pitch_dbu);
      const double y_pitch = std::max(w, min_subdiv_pitch_dbu);
      const int nx = (w > 2.0 * x_pitch) ? std::clamp(static_cast<int>(std::ceil(w / x_pitch)), 1, kMaxSubdivisions) : 1;
      const int ny = (h > 2.0 * y_pitch) ? std::clamp(static_cast<int>(std::ceil(h / y_pitch)), 1, kMaxSubdivisions) : 1;

      const int64_t ix0 = std::llround(x_lo_l);
      const int64_t ix1 = std::llround(x_lo_r);
      const int64_t iy0 = std::llround(y_lo);
      const int64_t iy1 = std::llround(y_hi);
      const bool exact_int = std::abs(x_lo_l - static_cast<double>(ix0)) <= kGeomEps
                             && std::abs(x_lo_r - static_cast<double>(ix1)) <= kGeomEps
                             && std::abs(y_lo - static_cast<double>(iy0)) <= kGeomEps
                             && std::abs(y_hi - static_cast<double>(iy1)) <= kGeomEps;

      for (int j = 0; j < ny; ++j) {
        const double sy0 = exact_int ? static_cast<double>(iy0 + ((iy1 - iy0) * j) / ny) : (y_lo + (h * j) / ny);
        const double sy1 = exact_int ? static_cast<double>(iy0 + ((iy1 - iy0) * (j + 1)) / ny) : (y_lo + (h * (j + 1)) / ny);
        if (sy1 <= sy0 + kGeomEps) {
          continue;
        }
        for (int i = 0; i < nx; ++i) {
          const double sx0 = exact_int ? static_cast<double>(ix0 + ((ix1 - ix0) * i) / nx) : (x_lo_l + (w * i) / nx);
          const double sx1 = exact_int ? static_cast<double>(ix0 + ((ix1 - ix0) * (i + 1)) / nx) : (x_lo_l + (w * (i + 1)) / nx);
          if (sx1 <= sx0 + kGeomEps) {
            continue;
          }
          emitTile(sy0, sy1, sx0, sx1, sx0, sx1);
        }
      }
    }
  }

  const double expected_area = polygonAreaDbu2(poly);
  if (expected_area > 100.0 && std::abs(decomposed_area - expected_area) > 1.e-3 * expected_area) {
    throw std::runtime_error("Trapezoid decomposition area mismatch on layer '" + layer_name + "' of IO master '"
                             + master_name + "': expected " + std::to_string(expected_area) + " vs got "
                             + std::to_string(decomposed_area) + " DBU^2");
  }
}

uint64_t unorderedPairKey(std::size_t a, std::size_t b)
{
  const std::size_t lo = std::min(a, b);
  const std::size_t hi = std::max(a, b);
  return (static_cast<uint64_t>(lo) << 32U) | static_cast<uint64_t>(hi);
}

void stitchSameLayerTiles(const std::vector<MasterTile>& tiles, const std::vector<std::size_t>& layer_tile_ids,
                          int32_t layer_id, const std::string& layer_name, double r_per_sq,
                          std::vector<MasterBranch>& branches)
{
  if (layer_tile_ids.size() < 2) {
    return;
  }

  std::unordered_set<uint64_t> seen_pairs;
  seen_pairs.reserve(layer_tile_ids.size() * 4);

  auto addWireBranch = [&](std::size_t a_id, std::size_t b_id, double resistance, double eff_width_dbu,
                           bool em_checkable) {
    if (a_id == b_id) {
      return;
    }
    if (!seen_pairs.insert(unorderedPairKey(a_id, b_id)).second) {
      return;
    }
    const MasterTile& a = tiles[a_id];
    const MasterTile& b = tiles[b_id];
    const double dist = std::hypot(b.cx - a.cx, b.cy - a.cy);
    if (!std::isfinite(resistance) || resistance <= 0.0) {
      resistance = std::max(1.e-9, r_per_sq * std::max(dist, 1.0) / std::max(eff_width_dbu, 1.0));
    }
    MasterBranch branch;
    branch.kind = EdgeKind::kWire;
    branch.first_tile = a_id;
    branch.second_tile = b_id;
    branch.resistance_ohm = resistance;
    branch.em_checkable = em_checkable;
    branch.layer_id = layer_id;
    branch.layer_name = layer_name;
    branch.width_dbu = std::max<int32_t>(1, static_cast<int32_t>(std::llround(eff_width_dbu)));
    branch.length_dbu = std::max<int32_t>(1, static_cast<int32_t>(std::llround(dist)));
    branches.push_back(std::move(branch));
  };

  struct IntervalRef
  {
    std::size_t tile_id = 0;
    double lo = 0.0;
    double hi = 0.0;
  };
  std::unordered_map<int64_t, std::vector<IntervalRef>> horiz_top;
  std::unordered_map<int64_t, std::vector<IntervalRef>> horiz_bot;
  std::unordered_map<int64_t, std::vector<IntervalRef>> vert_left;
  std::unordered_map<int64_t, std::vector<IntervalRef>> vert_right;

  struct SlantEdge
  {
    std::size_t tile_id = 0;
    bool is_right = false;
    double y_lo = 0.0;
    double y_hi = 0.0;
    double x_lo = 0.0;
    double x_hi = 0.0;
  };
  std::vector<SlantEdge> slant_edges;

  auto quantKey = [](double v) -> int64_t { return std::llround(v * 100.0); };

  for (std::size_t tid : layer_tile_ids) {
    const MasterTile& t = tiles[tid];
    if (t.x_hi_r - t.x_hi_l > kOverlapMinDbu) {
      horiz_top[quantKey(t.y_hi)].push_back(IntervalRef{tid, t.x_hi_l, t.x_hi_r});
    }
    if (t.x_lo_r - t.x_lo_l > kOverlapMinDbu) {
      horiz_bot[quantKey(t.y_lo)].push_back(IntervalRef{tid, t.x_lo_l, t.x_lo_r});
    }
    if (std::abs(t.x_lo_l - t.x_hi_l) <= kGeomEps) {
      vert_left[quantKey(t.x_lo_l)].push_back(IntervalRef{tid, t.y_lo, t.y_hi});
    } else {
      slant_edges.push_back(SlantEdge{tid, false, t.y_lo, t.y_hi, t.x_lo_l, t.x_hi_l});
    }
    if (std::abs(t.x_lo_r - t.x_hi_r) <= kGeomEps) {
      vert_right[quantKey(t.x_lo_r)].push_back(IntervalRef{tid, t.y_lo, t.y_hi});
    } else {
      slant_edges.push_back(SlantEdge{tid, true, t.y_lo, t.y_hi, t.x_lo_r, t.x_hi_r});
    }
  }

  auto sortIntervals = [](std::vector<IntervalRef>& list) {
    std::sort(list.begin(), list.end(), [](const IntervalRef& a, const IntervalRef& b) {
      if (a.lo != b.lo) {
        return a.lo < b.lo;
      }
      return a.tile_id < b.tile_id;
    });
  };

  for (auto& [y_key, tops] : horiz_top) {
    auto bot_it = horiz_bot.find(y_key);
    if (bot_it == horiz_bot.end()) {
      continue;
    }
    auto& bots = bot_it->second;
    sortIntervals(tops);
    sortIntervals(bots);
    std::size_t j_start = 0;
    for (const auto& a : tops) {
      while (j_start < bots.size() && bots[j_start].hi <= a.lo + kOverlapMinDbu) {
        ++j_start;
      }
      for (std::size_t j = j_start; j < bots.size() && bots[j].lo < a.hi - kOverlapMinDbu; ++j) {
        const auto& b = bots[j];
        const double ov_lo = std::max(a.lo, b.lo);
        const double ov_hi = std::min(a.hi, b.hi);
        const double ov = ov_hi - ov_lo;
        if (ov <= kOverlapMinDbu) {
          continue;
        }
        const MasterTile& ta = tiles[a.tile_id];
        const MasterTile& tb = tiles[b.tile_id];
        const double if_x = 0.5 * (ov_lo + ov_hi);
        const double if_y = ta.y_hi;
        const double squares = halfBranchSquares(ta, if_x, if_y, ov, true)
                               + halfBranchSquares(tb, if_x, if_y, ov, true);
        double em_w = ov;
        if (!ta.isRectangular() || !tb.isRectangular()) {
          const double dx = tb.cx - ta.cx;
          const double dy = tb.cy - ta.cy;
          const double dist = std::hypot(dx, dy);
          if (dist > kGeomEps) {
            em_w = std::max(1.0, ov * std::abs(dy) / dist);
          }
        }
        // Partial corner/notch steps (including tiny sliver apexes against wide plates)
        // are 2D discretization interfaces rather than isolated narrow 1D wires.
        const double max_span = std::max(a.hi - a.lo, b.hi - b.lo);
        const bool em_ok = ov >= 0.5 * max_span;
        addWireBranch(a.tile_id, b.tile_id, r_per_sq * squares, em_w, em_ok);
      }
    }
  }

  for (auto& [x_key, rights] : vert_right) {
    auto left_it = vert_left.find(x_key);
    if (left_it == vert_left.end()) {
      continue;
    }
    auto& lefts = left_it->second;
    sortIntervals(rights);
    sortIntervals(lefts);
    std::size_t j_start = 0;
    for (const auto& a : rights) {
      while (j_start < lefts.size() && lefts[j_start].hi <= a.lo + kOverlapMinDbu) {
        ++j_start;
      }
      for (std::size_t j = j_start; j < lefts.size() && lefts[j].lo < a.hi - kOverlapMinDbu; ++j) {
        const auto& b = lefts[j];
        const double ov_lo = std::max(a.lo, b.lo);
        const double ov_hi = std::min(a.hi, b.hi);
        const double ov = ov_hi - ov_lo;
        if (ov <= kOverlapMinDbu) {
          continue;
        }
        const MasterTile& ta = tiles[a.tile_id];
        const MasterTile& tb = tiles[b.tile_id];
        const double if_x = ta.x_lo_r;
        const double if_y = 0.5 * (ov_lo + ov_hi);
        const double squares = halfBranchSquares(ta, if_x, if_y, ov, false)
                               + halfBranchSquares(tb, if_x, if_y, ov, false);
        const double max_span = std::max(a.hi - a.lo, b.hi - b.lo);
        const bool em_ok = ov >= 0.5 * max_span;
        addWireBranch(a.tile_id, b.tile_id, r_per_sq * squares, ov, em_ok);
      }
    }
  }

  for (std::size_t i = 0; i < slant_edges.size(); ++i) {
    const auto& a = slant_edges[i];
    for (std::size_t j = i + 1; j < slant_edges.size(); ++j) {
      const auto& b = slant_edges[j];
      if (a.tile_id == b.tile_id || a.is_right == b.is_right) {
        continue;
      }
      const double y0 = std::max(a.y_lo, b.y_lo);
      const double y1 = std::min(a.y_hi, b.y_hi);
      if (y1 - y0 <= kOverlapMinDbu) {
        continue;
      }
      auto evalX = [](const SlantEdge& e, double y) {
        return e.x_lo + (e.x_hi - e.x_lo) * ((y - e.y_lo) / (e.y_hi - e.y_lo));
      };
      const double ax0 = evalX(a, y0);
      const double bx0 = evalX(b, y0);
      const double ax1 = evalX(a, y1);
      const double bx1 = evalX(b, y1);
      if (std::abs(ax0 - bx0) > kBoundaryTolDbu || std::abs(ax1 - bx1) > kBoundaryTolDbu) {
        continue;
      }
      const double mx = 0.25 * (ax0 + bx0 + ax1 + bx1);
      const double my = 0.5 * (y0 + y1);
      const double len_if = std::hypot(0.5 * (ax1 + bx1) - 0.5 * (ax0 + bx0), y1 - y0);
      if (len_if <= kOverlapMinDbu) {
        continue;
      }
      const MasterTile& ta = tiles[a.tile_id];
      const MasterTile& tb = tiles[b.tile_id];
      const double da = std::hypot(mx - ta.cx, my - ta.cy);
      const double db = std::hypot(mx - tb.cx, my - tb.cy);
      const double resistance = r_per_sq * std::max(da + db, 1.0) / len_if;
      const double len_a = std::hypot(a.x_hi - a.x_lo, a.y_hi - a.y_lo);
      const double len_b = std::hypot(b.x_hi - b.x_lo, b.y_hi - b.y_lo);
      const bool em_ok = len_if >= 0.5 * std::max(len_a, len_b);
      addWireBranch(a.tile_id, b.tile_id, resistance, len_if, em_ok);
    }
  }
}

bool findBestTileForCut(const std::vector<MasterTile>& tiles, const TileBVH& bvh, const RawViaCut& cut,
                        std::vector<std::size_t>& candidates, std::size_t& out_tile)
{
  bvh.queryBox(cut.box.low_x, cut.box.low_y, cut.box.high_x, cut.box.high_y, candidates);
  if (candidates.empty()) {
    return false;
  }
  const double cx = static_cast<double>(cut.center.x);
  const double cy = static_cast<double>(cut.center.y);
  for (std::size_t tid : candidates) {
    if (tiles[tid].containsPoint(cx, cy, kBoundaryTolDbu)) {
      out_tile = tid;
      return true;
    }
  }

  double best_area = 0.0;
  std::size_t best_tid = 0;
  for (std::size_t tid : candidates) {
    const double area = exactTileRectOverlap(tiles[tid], cut.box).area_dbu2;
    if (area > best_area) {
      best_area = area;
      best_tid = tid;
    }
  }
  if (best_area > kOverlapMinAreaDbu2) {
    out_tile = best_tid;
    return true;
  }
  return false;
}

bool intersectTileWithVerticalLine(const MasterTile& tile, double x_line, double& out_y0, double& out_y1)
{
  const double dy = tile.y_hi - tile.y_lo;
  if (dy <= kOverlapMinDbu) {
    return false;
  }
  double t0 = 0.0;
  double t1 = 1.0;

  auto applyLinearLE = [&](double a, double b) -> bool {
    if (std::abs(a) <= kGeomEps) {
      return b >= -kGeomEps;
    }
    const double bound = b / a;
    if (a > 0.0) {
      t1 = std::min(t1, bound);
    } else {
      t0 = std::max(t0, bound);
    }
    return t0 <= t1 + kGeomEps;
  };

  if (!applyLinearLE(tile.x_hi_l - tile.x_lo_l, x_line + kBoundaryTolDbu - tile.x_lo_l)) {
    return false;
  }
  if (!applyLinearLE(-(tile.x_hi_r - tile.x_lo_r), tile.x_lo_r - (x_line - kBoundaryTolDbu))) {
    return false;
  }
  t0 = std::clamp(t0, 0.0, 1.0);
  t1 = std::clamp(t1, 0.0, 1.0);
  out_y0 = tile.y_lo + t0 * dy;
  out_y1 = tile.y_lo + t1 * dy;
  return (out_y1 - out_y0) > kOverlapMinDbu;
}

}  // namespace

struct MasterLayerIndex
{
  std::map<std::string, TileBVH> layer_bvhs;
};

bool MasterTile::containsPoint(double x, double y, double eps) const
{
  if (y < y_lo - eps || y > y_hi + eps) {
    return false;
  }
  const double xl = tileXLeftAt(*this, y);
  const double xr = tileXRightAt(*this, y);
  return x >= xl - eps && x <= xr + eps;
}

Rect MasterTile::boundingBox() const
{
  const double min_x = std::min(x_lo_l, x_hi_l);
  const double max_x = std::max(x_lo_r, x_hi_r);
  return Rect{
      static_cast<int32_t>(std::floor(min_x)),
      static_cast<int32_t>(std::floor(y_lo)),
      static_cast<int32_t>(std::ceil(max_x)),
      static_cast<int32_t>(std::ceil(y_hi)),
  };
}

bool MasterTile::isRectangular() const
{
  return std::abs(x_lo_l - x_hi_l) <= kGeomEps && std::abs(x_lo_r - x_hi_r) <= kGeomEps;
}

TileOverlapResult exactTileRectOverlap(const MasterTile& tile, const Rect& rect)
{
  TileOverlapResult res;
  const double rx0 = static_cast<double>(rect.low_x);
  const double rx1 = static_cast<double>(rect.high_x);
  const double ry0 = static_cast<double>(rect.low_y);
  const double ry1 = static_cast<double>(rect.high_y);
  if (rx1 <= rx0 + kGeomEps || ry1 <= ry0 + kGeomEps) {
    return res;
  }

  const double ya = std::max(tile.y_lo, ry0);
  const double yb = std::min(tile.y_hi, ry1);
  if (yb <= ya + kGeomEps) {
    return res;
  }

  const double dy = tile.y_hi - tile.y_lo;
  if (dy <= kGeomEps) {
    return res;
  }
  const double sl = (tile.x_hi_l - tile.x_lo_l) / dy;
  const double sr = (tile.x_hi_r - tile.x_lo_r) / dy;

  // Collect critical Y breakpoints where slanted tile edges cross rx0 or rx1.
  std::array<double, 6> ys{};
  std::size_t y_count = 0;
  ys[y_count++] = ya;
  ys[y_count++] = yb;
  auto maybeAddCrossing = [&](double x_at_lo, double slope, double target_x) {
    if (std::abs(slope) <= kGeomEps || y_count >= ys.size()) {
      return;
    }
    const double y = tile.y_lo + (target_x - x_at_lo) / slope;
    if (y > ya + kGeomEps && y < yb - kGeomEps) {
      ys[y_count++] = y;
    }
  };
  maybeAddCrossing(tile.x_lo_l, sl, rx0);
  maybeAddCrossing(tile.x_lo_l, sl, rx1);
  maybeAddCrossing(tile.x_lo_r, sr, rx0);
  maybeAddCrossing(tile.x_lo_r, sr, rx1);
  // Simple insertion sort over at most 6 elements avoids GCC's false-positive -Warray-bounds on std::sort.
  for (std::size_t i = 1; i < y_count; ++i) {
    const double key = ys[i];
    std::size_t j = i;
    while (j > 0 && ys[j - 1] > key) {
      ys[j] = ys[j - 1];
      --j;
    }
    ys[j] = key;
  }

  double total_area = 0.0;
  double sum_ax = 0.0;
  double sum_ay = 0.0;
  double bb_min_x = std::numeric_limits<double>::max();
  double bb_min_y = std::numeric_limits<double>::max();
  double bb_max_x = std::numeric_limits<double>::lowest();
  double bb_max_y = std::numeric_limits<double>::lowest();

  for (std::size_t i = 0; i + 1 < y_count; ++i) {
    const double y0 = ys[i];
    const double y1 = ys[i + 1];
    const double h = y1 - y0;
    if (h <= kGeomEps) {
      continue;
    }
    const double l0 = std::max(rx0, tileXLeftAt(tile, y0));
    const double r0 = std::min(rx1, tileXRightAt(tile, y0));
    const double l1 = std::max(rx0, tileXLeftAt(tile, y1));
    const double r1 = std::min(rx1, tileXRightAt(tile, y1));
    const double b0 = r0 - l0;
    const double b1 = r1 - l1;
    if (b0 <= -kGeomEps || b1 <= -kGeomEps) {
      continue;
    }
    const double cb0 = std::max(0.0, b0);
    const double cb1 = std::max(0.0, b1);
    const double b_sum = cb0 + cb1;
    if (b_sum <= kGeomEps) {
      continue;
    }
    const double seg_area = 0.5 * b_sum * h;
    const double m0 = 0.5 * (l0 + r0);
    const double m1 = 0.5 * (l1 + r1);
    const double cy = y0 + h * (cb0 + 2.0 * cb1) / (3.0 * b_sum);
    const double cx = (m0 * (2.0 * cb0 + cb1) + m1 * (cb0 + 2.0 * cb1)) / (3.0 * b_sum);
    total_area += seg_area;
    sum_ax += seg_area * cx;
    sum_ay += seg_area * cy;
    bb_min_x = std::min({bb_min_x, l0, l1});
    bb_max_x = std::max({bb_max_x, r0, r1});
    bb_min_y = std::min(bb_min_y, y0);
    bb_max_y = std::max(bb_max_y, y1);
  }

  if (total_area > kGeomEps) {
    res.area_dbu2 = total_area;
    res.min_x = bb_min_x;
    res.min_y = bb_min_y;
    res.max_x = bb_max_x;
    res.max_y = bb_max_y;
    res.centroid_x = sum_ax / total_area;
    res.centroid_y = sum_ay / total_area;
  }
  return res;
}

double halfBranchSquares(const MasterTile& tile, double if_x, double if_y, double if_width, bool horiz_interface)
{
  const double dx = std::abs(if_x - tile.cx);
  const double dy = std::abs(if_y - tile.cy);
  const double tile_w = std::max(tile.averageWidth(), 1.0);
  const double tile_h = std::max(tile.height(), 1.0);
  const double w_if = std::max(if_width, 1.0);
  if (horiz_interface) {
    const double w_y_eff = std::max(0.5 * (tile_w + w_if), std::min(tile_w, w_if));
    if (!tile.isRectangular()) {
      const double dist = std::hypot(dx, dy);
      if (dist <= kGeomEps) {
        return 0.0;
      }
      const double w_perp = std::max(w_y_eff * (dy / dist), 0.1 * w_y_eff);
      return dist / w_perp;
    }
    return dy / w_y_eff + dx / tile_h;
  }
  const double h_x_eff = std::max(0.5 * (tile_h + w_if), std::min(tile_h, w_if));
  if (!tile.isRectangular()) {
    const double dist = std::hypot(dx, dy);
    if (dist <= kGeomEps) {
      return 0.0;
    }
    const double h_perp = std::max(h_x_eff * (dx / dist), 0.1 * h_x_eff);
    return dist / h_perp;
  }
  return dx / h_x_eff + dy / tile_w;
}

void MasterNetwork::queryLayerBox(const std::string& layer_name, const Rect& local_box,
                                  std::vector<std::size_t>& out_tiles) const
{
  out_tiles.clear();
  if (!spatial_index) {
    return;
  }
  const auto it = spatial_index->layer_bvhs.find(layer_name);
  if (it == spatial_index->layer_bvhs.end()) {
    return;
  }
  it->second.queryBox(local_box.low_x, local_box.low_y, local_box.high_x, local_box.high_y, out_tiles);
}

MasterNetwork buildMasterNetwork(const RawMasterGeometry& raw, const std::vector<LocalPinRect>& local_pins,
                                 const Design& design, const Technology& technology, double temperature_c)
{
  MasterNetwork net;
  net.master_name = raw.master_name;
  net.width = raw.width;
  net.height = raw.height;
  net.spatial_index = std::make_shared<MasterLayerIndex>();

  const double min_subdiv_pitch_dbu = std::max(1.0, 2.0 * static_cast<double>(std::max(design.micron_dbu, 1)));

  // 1. Decompose merged polygons per metal layer into exact trapezoids/rectangles.
  std::map<std::string, std::vector<std::size_t>> tiles_by_layer;
  for (const auto& [layer_name, polygons] : raw.metal_polygons) {
    const MetalRule* rule = technology.findMetal(layer_name);
    if (rule == nullptr || rule->resistance_per_square <= 0.0) {
      throw std::runtime_error("The technology file has no sheet resistance for IO metal layer " + layer_name + "!");
    }
    const double r_per_sq = rule->resistancePerSquareAt(temperature_c);
    if (!std::isfinite(r_per_sq) || r_per_sq <= 0.0) {
      throw std::runtime_error("Invalid sheet resistance for IO metal layer " + layer_name);
    }
    const int32_t layer_id = design.findLayerId(layer_name);
    net.layer_ids[layer_name] = layer_id;
    auto& layer_tiles = tiles_by_layer[layer_name];

    for (std::size_t poly_idx = 0; poly_idx < polygons.size(); ++poly_idx) {
      auto& poly_tiles = net.polygon_tiles[{layer_name, poly_idx}];
      decomposePolygonIntoTiles(polygons[poly_idx], layer_id, layer_name, poly_idx, min_subdiv_pitch_dbu,
                                raw.master_name, net.tiles, layer_tiles, poly_tiles);
    }

    // 2. Stitch all same-layer adjacent tiles (both intra-polygon and inter-polygon shared edges).
    stitchSameLayerTiles(net.tiles, layer_tiles, layer_id, layer_name, r_per_sq, net.branches);
  }

  // 3. Build persistent per-layer 2D tile BVHs for fast via-cut matching, LEF pin binding, and IOAssembly queries.
  for (const auto& [layer_name, tile_ids] : tiles_by_layer) {
    net.spatial_index->layer_bvhs[layer_name].build(net.tiles, tile_ids);
  }

  // 4. Deduplicate coincident physical via cuts, then match & aggregate between adjacent metal layers.
  struct ViaAgg
  {
    int32_t cut_count = 0;
    double sum_x = 0.0;
    double sum_y = 0.0;
    double area_um2 = 0.0;
    int32_t min_x = std::numeric_limits<int32_t>::max();
    int32_t min_y = std::numeric_limits<int32_t>::max();
    int32_t max_x = std::numeric_limits<int32_t>::min();
    int32_t max_y = std::numeric_limits<int32_t>::min();
  };
  std::vector<std::size_t> candidates;
  for (const auto& [cut_layer_name, raw_cuts] : raw.via_cuts) {
    if (raw_cuts.empty()) {
      continue;
    }
    const ViaRule* rule = technology.findVia(cut_layer_name);
    if (rule == nullptr || rule->resistance_per_cut <= 0.0) {
      throw std::runtime_error("The technology file has no valid resistance for IO cut layer " + cut_layer_name + "!");
    }
    std::string lower_layer = rule->lower_layer;
    std::string upper_layer = rule->upper_layer;
    if (lower_layer.empty() || upper_layer.empty()) {
      if (const auto stack_it = design.cut_layer_stack.find(cut_layer_name); stack_it != design.cut_layer_stack.end()) {
        if (lower_layer.empty()) {
          lower_layer = stack_it->second.lower_layer;
        }
        if (upper_layer.empty()) {
          upper_layer = stack_it->second.upper_layer;
        }
      }
    }
    const auto low_bvh_it = net.spatial_index->layer_bvhs.find(lower_layer);
    const auto up_bvh_it = net.spatial_index->layer_bvhs.find(upper_layer);
    if (low_bvh_it == net.spatial_index->layer_bvhs.end() || up_bvh_it == net.spatial_index->layer_bvhs.end()) {
      continue;
    }

    // Deduplicate identical physical cut rectangles so overlapping GDS hierarchy copies
    // cannot double-count via cuts and artificially inflate conductance or EM capacity.
    std::vector<RawViaCut> unique_cuts = raw_cuts;
    std::sort(unique_cuts.begin(), unique_cuts.end(), [](const RawViaCut& a, const RawViaCut& b) {
      return std::tie(a.box.low_x, a.box.low_y, a.box.high_x, a.box.high_y)
             < std::tie(b.box.low_x, b.box.low_y, b.box.high_x, b.box.high_y);
    });
    unique_cuts.erase(std::unique(unique_cuts.begin(), unique_cuts.end(),
                                  [](const RawViaCut& a, const RawViaCut& b) { return a.box == b.box; }),
                      unique_cuts.end());

    std::map<std::pair<std::size_t, std::size_t>, ViaAgg> grouped;
    for (const auto& cut : unique_cuts) {
      std::size_t lo_tile = 0;
      std::size_t hi_tile = 0;
      if (!findBestTileForCut(net.tiles, low_bvh_it->second, cut, candidates, lo_tile)) {
        continue;
      }
      if (!findBestTileForCut(net.tiles, up_bvh_it->second, cut, candidates, hi_tile)) {
        continue;
      }
      auto& agg = grouped[{lo_tile, hi_tile}];
      ++agg.cut_count;
      agg.sum_x += static_cast<double>(cut.center.x);
      agg.sum_y += static_cast<double>(cut.center.y);
      agg.area_um2 += cut.area_um2;
      agg.min_x = std::min(agg.min_x, cut.box.low_x);
      agg.min_y = std::min(agg.min_y, cut.box.low_y);
      agg.max_x = std::max(agg.max_x, cut.box.high_x);
      agg.max_y = std::max(agg.max_y, cut.box.high_y);
    }

    for (const auto& [endpoints, agg] : grouped) {
      const double resistance = rule->resistance_per_cut / static_cast<double>(agg.cut_count);
      if (!std::isfinite(resistance) || resistance <= 0.0) {
        throw std::runtime_error("Invalid computed IO via resistance on cut layer " + cut_layer_name);
      }
      const Point center{
          static_cast<int32_t>(std::llround(agg.sum_x / static_cast<double>(agg.cut_count))),
          static_cast<int32_t>(std::llround(agg.sum_y / static_cast<double>(agg.cut_count))),
      };
      MasterBranch branch;
      branch.kind = EdgeKind::kVia;
      branch.first_tile = endpoints.first;
      branch.second_tile = endpoints.second;
      branch.resistance_ohm = resistance;
      branch.em_checkable = true;
      branch.cut_layer_name = cut_layer_name;
      branch.bottom_layer_name = lower_layer;
      branch.via_center = center;
      branch.cut_count = agg.cut_count;
      branch.cut_area_um2 = agg.area_um2;
      branch.cut_box = Rect{
          agg.min_x - center.x,
          agg.min_y - center.y,
          agg.max_x - center.x,
          agg.max_y - center.y,
      };
      net.branches.push_back(std::move(branch));
    }
  }

  // 5. Label 3D connected conductor components deterministically.
  DisjointSet dsu(net.tiles.size());
  for (const auto& branch : net.branches) {
    dsu.unite(branch.first_tile, branch.second_tile);
  }
  std::unordered_map<std::size_t, std::size_t> root_to_conductor;
  root_to_conductor.reserve(net.tiles.size());
  for (std::size_t tid = 0; tid < net.tiles.size(); ++tid) {
    const std::size_t root = dsu.find(tid);
    auto [it, inserted] = root_to_conductor.emplace(root, net.conductor_tiles.size());
    if (inserted) {
      net.conductor_tiles.emplace_back();
    }
    net.tiles[tid].conductor_id = it->second;
    net.conductor_tiles[it->second].push_back(tid);
  }
  net.conductor_count = net.conductor_tiles.size();

  // 6. Bind LEF local PG pin rectangles to overlapping GDS tiles and conductors using exact positive-area overlap.
  for (const auto& pin : local_pins) {
    auto& binding = net.pin_bindings[pin.pin_name];
    binding.pin_name = pin.pin_name;
    net.queryLayerBox(pin.layer_name, pin.box, candidates);
    for (std::size_t tid : candidates) {
      if (exactTileRectOverlap(net.tiles[tid], pin.box).area_dbu2 > kOverlapMinAreaDbu2) {
        binding.tile_ids.push_back(tid);
        binding.conductor_ids.push_back(net.tiles[tid].conductor_id);
      }
    }
  }
  for (auto& [pin_name, binding] : net.pin_bindings) {
    std::sort(binding.tile_ids.begin(), binding.tile_ids.end());
    binding.tile_ids.erase(std::unique(binding.tile_ids.begin(), binding.tile_ids.end()), binding.tile_ids.end());
    std::sort(binding.conductor_ids.begin(), binding.conductor_ids.end());
    binding.conductor_ids.erase(std::unique(binding.conductor_ids.begin(), binding.conductor_ids.end()),
                                binding.conductor_ids.end());
  }

  // 7. Extract cell-boundary port intervals along x=0, x=width, y=0, y=height.
  const double w_dbu = static_cast<double>(raw.width);
  const double h_dbu = static_cast<double>(raw.height);
  for (const auto& tile : net.tiles) {
    double y0 = 0.0;
    double y1 = 0.0;
    if (intersectTileWithVerticalLine(tile, 0.0, y0, y1)) {
      net.boundary_ports.push_back(
          BoundaryPort{BoundarySide::kLeft, tile.layer_id, tile.layer_name, tile.id, tile.conductor_id, y0, y1});
    }
    if (intersectTileWithVerticalLine(tile, w_dbu, y0, y1)) {
      net.boundary_ports.push_back(
          BoundaryPort{BoundarySide::kRight, tile.layer_id, tile.layer_name, tile.id, tile.conductor_id, y0, y1});
    }
    if (tile.y_lo <= kBoundaryTolDbu && tile.y_hi >= -kBoundaryTolDbu) {
      const double y_eval = std::clamp(0.0, tile.y_lo, tile.y_hi);
      const double x0 = tileXLeftAt(tile, y_eval);
      const double x1 = tileXRightAt(tile, y_eval);
      if (x1 - x0 > kOverlapMinDbu) {
        net.boundary_ports.push_back(
            BoundaryPort{BoundarySide::kBottom, tile.layer_id, tile.layer_name, tile.id, tile.conductor_id, x0, x1});
      }
    }
    if (tile.y_lo <= h_dbu + kBoundaryTolDbu && tile.y_hi >= h_dbu - kBoundaryTolDbu) {
      const double y_eval = std::clamp(h_dbu, tile.y_lo, tile.y_hi);
      const double x0 = tileXLeftAt(tile, y_eval);
      const double x1 = tileXRightAt(tile, y_eval);
      if (x1 - x0 > kOverlapMinDbu) {
        net.boundary_ports.push_back(
            BoundaryPort{BoundarySide::kTop, tile.layer_id, tile.layer_name, tile.id, tile.conductor_id, x0, x1});
      }
    }
  }

  return net;
}

}  // namespace iemir

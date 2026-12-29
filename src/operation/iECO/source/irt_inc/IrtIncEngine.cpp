// SPDX-License-Identifier: MulanPSL-2.0
// Resident incremental 3D Global Router (iECO/irt_inc):
//   - Compact 3D GCell graph with exact per-edge supply, demand, & history cost
//   - EventBus-driven dirty-net tracking (respecting ScopedCallbackPause)
//   - Fast 3D L/Z pattern routing + bounded-bbox multi-source 3D A* maze routing
//   - Hard overflow rip-up/reroute iteration cap (OpenROAD 59278a577d port)
//   - Exact per-edge 3D demand snapshot & restore (OpenROAD 63117d97d3 port)
//   - Direct RouteTree3D -> extractNetRcFromSegments -> TimingView::setNetRcTree
//   - Clean handoffToDetailedRouter() tearing down resident 3D grid before DR
#include "ieco/routing_view.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <deque>
#include <limits>
#include <memory>
#include <queue>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "IrtIncNativeAdapter.hpp"
#include "ieco/design_view.hpp"
#include "ieco/event_bus.hpp"

namespace ieco {

namespace {

struct GridCoord3D {
  int32_t x = 0;
  int32_t y = 0;
  int32_t l = 0;
  bool operator==(const GridCoord3D& o) const { return x == o.x && y == o.y && l == o.l; }
  bool operator<(const GridCoord3D& o) const {
    return std::tie(l, y, x) < std::tie(o.l, o.y, o.x);
  }
};

struct GridEdge {
  bool horizontal = true;  // true: (x, y, l) <-> (x+1, y, l); false: (x, y, l) <-> (x, y+1, l)
  int32_t x = 0;
  int32_t y = 0;
  int32_t l = 0;
  bool operator==(const GridEdge& o) const {
    return horizontal == o.horizontal && x == o.x && y == o.y && l == o.l;
  }
  bool operator<(const GridEdge& o) const {
    return std::tie(horizontal, l, y, x) < std::tie(o.horizontal, o.l, o.y, o.x);
  }
};

struct EdgeCell {
  float supply = 8.0f;
  float demand = 0.0f;
  float history = 0.0f;

  float overflow() const { return std::max(0.0f, demand - supply); }
};

struct NetRouteRecord {
  RouteTree3D tree;
  std::vector<GridEdge> edges;
  bool valid = false;
};

struct SavedNetSnapshot {
  NetId net = kInvalidId;
  NetRouteRecord record;
};

}  // namespace

struct RoutingView::Impl : public DesignEventListener {
  DesignView& design;
  TimingView& timing;

  bool attached = false;
  bool use_native_irt = false;
  bool skip_timing_rc_override = false;
  bool skip_timing_rc_extract = false;
  DetailedRouteSummary last_dr_summary{};
  std::unique_ptr<IrtIncNativeAdapter> native_adapter;
  RoutingConfig cfg{};
  std::vector<NetId> last_touched_nets;

  BoxDbu die_box{};
  int32_t tile_w = 1000;
  int32_t tile_h = 1000;
  uint32_t nx = 0;
  uint32_t ny = 0;
  uint32_t nl = 0;
  std::vector<bool> layer_is_horiz;
  std::vector<int32_t> h_layers;
  std::vector<int32_t> v_layers;

  // Flat 3D edge arrays:
  //   h_edges: nl * ny * (nx - 1), indexed by ((l * ny + y) * (nx - 1) + x)
  //   v_edges: nl * (ny - 1) * nx, indexed by ((l * (ny - 1) + y) * nx + x)
  std::vector<EdgeCell> h_edges;
  std::vector<EdgeCell> v_edges;

  // Per-net resident route state indexed by NetId
  std::vector<NetRouteRecord> net_routes;
  std::unordered_set<NetId> dirty_nets;

  // Snapshot storage for bit-exact per-edge demand restoration
  static constexpr size_t kMaxRetainedSnapshots = 64;
  uint64_t next_snapshot_id = 1;
  std::unordered_map<uint64_t, std::vector<SavedNetSnapshot>> snapshots;
  std::deque<uint64_t> snapshot_order;

  // Reusable A* search workspace (generation-stamped -> zero per-net memset)
  std::vector<uint32_t> astar_gen;
  std::vector<float> astar_g;
  std::vector<int32_t> astar_parent;
  uint32_t cur_gen = 1;

  Impl(DesignView& d, TimingView& t) : design(d), timing(t) {}

  size_t hIdx(int32_t l, int32_t y, int32_t x) const {
    return (static_cast<size_t>(l) * ny + static_cast<size_t>(y)) * (nx - 1) +
           static_cast<size_t>(x);
  }
  size_t vIdx(int32_t l, int32_t y, int32_t x) const {
    return (static_cast<size_t>(l) * (ny - 1) + static_cast<size_t>(y)) * nx +
           static_cast<size_t>(x);
  }
  size_t nodeIdx(int32_t l, int32_t y, int32_t x) const {
    return (static_cast<size_t>(l) * ny + static_cast<size_t>(y)) * nx + static_cast<size_t>(x);
  }
  GridCoord3D decodeNode(int32_t id) const {
    const int32_t plane = static_cast<int32_t>(nx * ny);
    const int32_t l = id / plane;
    const int32_t rem = id % plane;
    const int32_t y = rem / static_cast<int32_t>(nx);
    const int32_t x = rem % static_cast<int32_t>(nx);
    return {x, y, l};
  }

  EdgeCell& edgeRef(const GridEdge& e) {
    return e.horizontal ? h_edges[hIdx(e.l, e.y, e.x)] : v_edges[vIdx(e.l, e.y, e.x)];
  }
  const EdgeCell& edgeRef(const GridEdge& e) const {
    return e.horizontal ? h_edges[hIdx(e.l, e.y, e.x)] : v_edges[vIdx(e.l, e.y, e.x)];
  }

  int32_t toGx(int32_t x_dbu) const {
    if (nx <= 1 || tile_w <= 0) return 0;
    return std::clamp((x_dbu - die_box.xl) / tile_w, 0, static_cast<int32_t>(nx) - 1);
  }
  int32_t toGy(int32_t y_dbu) const {
    if (ny <= 1 || tile_h <= 0) return 0;
    return std::clamp((y_dbu - die_box.yl) / tile_h, 0, static_cast<int32_t>(ny) - 1);
  }
  int32_t gcellCenterX(int32_t gx) const {
    return std::clamp(die_box.xl + gx * tile_w + tile_w / 2, die_box.xl, die_box.xh);
  }
  int32_t gcellCenterY(int32_t gy) const {
    return std::clamp(die_box.yl + gy * tile_h + tile_h / 2, die_box.yl, die_box.yh);
  }

  float edgeTraverseCost(const EdgeCell& c, float extra_hist_weight = 1.0f) const {
    // Congestion-aware cost smoothly penalizing edges near/over capacity
    const float next_d = c.demand + 1.0f;
    const float ovf = std::max(0.0f, next_d - c.supply);
    float cost = 1.0f;
    if (c.supply <= 0.0f) {
      cost += static_cast<float>(cfg.congestion_penalty * 4.0) + 10.0f * next_d;
    } else if (ovf > 0.0f) {
      cost += static_cast<float>(cfg.congestion_penalty) * ovf *
              (1.0f + extra_hist_weight * c.history);
    } else if (c.demand >= 0.8f * c.supply) {
      cost += 0.35f * (next_d / std::max(1.0f, c.supply));
    }
    return cost;
  }

  void ensureNetSlot(NetId nid) {
    if (nid >= net_routes.size()) {
      net_routes.resize(static_cast<size_t>(nid) + 1);
    }
  }

  void ripupNet(NetId nid) {
    if (nid >= net_routes.size() || !net_routes[nid].valid) return;
    for (const auto& e : net_routes[nid].edges) {
      auto& cell = edgeRef(e);
      cell.demand = std::max(0.0f, cell.demand - 1.0f);
    }
    net_routes[nid].edges.clear();
    net_routes[nid].tree.segments.clear();
    net_routes[nid].valid = false;
  }

  void commitNet(NetId nid, std::vector<GridEdge> edges, RouteTree3D tree) {
    ensureNetSlot(nid);
    // Deduplicate grid edges so each net contributes exactly 1.0 demand per traversed edge
    std::sort(edges.begin(), edges.end());
    edges.erase(std::unique(edges.begin(), edges.end()), edges.end());
    for (const auto& e : edges) {
      edgeRef(e).demand += 1.0f;
    }
    net_routes[nid].edges = std::move(edges);
    net_routes[nid].tree = std::move(tree);
    net_routes[nid].valid = !net_routes[nid].tree.segments.empty();
  }

  void initGridFromDesign(const RoutingConfig& config) {
    cfg = config;
    die_box = design.dieBox().valid() ? design.dieBox() : design.coreBox();
    if (!die_box.valid()) {
      die_box = {0, 0, 10000, 10000};
    }

    const auto& rlayers = design.routingLayers();
    const int32_t raw_nl = std::max<int32_t>(2, static_cast<int32_t>(rlayers.size()));
    const int32_t top_l =
        (cfg.top_layer >= 0) ? std::min(cfg.top_layer, raw_nl - 1) : (raw_nl - 1);
    nl = static_cast<uint32_t>(std::max<int32_t>(2, top_l + 1));

    layer_is_horiz.resize(nl);
    h_layers.clear();
    v_layers.clear();
    const int32_t min_l = std::clamp(cfg.bottom_layer, 0, static_cast<int32_t>(nl) - 1);
    int32_t min_pitch = 0;
    for (uint32_t l = 0; l < nl; ++l) {
      bool horiz = (l % 2 == 0);
      if (l < rlayers.size()) {
        horiz = rlayers[l].is_horizontal;
        const int32_t p = horiz ? rlayers[l].pitch_y_dbu : rlayers[l].pitch_x_dbu;
        if (p > 0) {
          min_pitch = (min_pitch == 0) ? p : std::min(min_pitch, p);
        }
      }
      layer_is_horiz[l] = horiz;
      if (static_cast<int32_t>(l) >= min_l) {
        if (horiz) {
          h_layers.push_back(static_cast<int32_t>(l));
        } else {
          v_layers.push_back(static_cast<int32_t>(l));
        }
      }
    }
    // Guarantee at least one horizontal and one vertical layer for 3D routing
    if (h_layers.empty()) {
      for (uint32_t l = 0; l < nl; ++l) {
        if (layer_is_horiz[l]) {
          h_layers.push_back(static_cast<int32_t>(l));
          break;
        }
      }
      if (h_layers.empty()) {
        layer_is_horiz[0] = true;
        h_layers.push_back(0);
      }
    }
    if (v_layers.empty()) {
      for (uint32_t l = 0; l < nl; ++l) {
        if (!layer_is_horiz[l]) {
          v_layers.push_back(static_cast<int32_t>(l));
          break;
        }
      }
      if (v_layers.empty()) {
        layer_is_horiz[1] = false;
        v_layers.push_back(1);
      }
    }

    // Choose GCell tile pitch (default: max(row_h, 10*min_pitch), capped to <= 128x128 grid)
    int32_t pitch = cfg.gcell_pitch_dbu;
    if (pitch <= 0) {
      const int32_t row_h = std::max(1, design.rowHeightDbu());
      pitch = std::max(row_h, min_pitch > 0 ? min_pitch * 10 : row_h);
    }
    constexpr int32_t kMaxGridDim = 128;
    tile_w = std::max(pitch, (die_box.width() + kMaxGridDim - 1) / kMaxGridDim);
    tile_h = std::max(pitch, (die_box.height() + kMaxGridDim - 1) / kMaxGridDim);
    tile_w = std::max(1, tile_w);
    tile_h = std::max(1, tile_h);

    nx = static_cast<uint32_t>(std::max(2, (die_box.width() + tile_w - 1) / tile_w));
    ny = static_cast<uint32_t>(std::max(2, (die_box.height() + tile_h - 1) / tile_h));

    h_edges.assign(static_cast<size_t>(nl) * ny * (nx - 1), EdgeCell{});
    v_edges.assign(static_cast<size_t>(nl) * (ny - 1) * nx, EdgeCell{});

    // Set layer-specific track supply per GCell edge
    for (uint32_t l = 0; l < nl; ++l) {
      float sup = static_cast<float>(cfg.default_track_supply);
      if (l < rlayers.size()) {
        const int32_t lp =
            layer_is_horiz[l] ? rlayers[l].pitch_y_dbu : rlayers[l].pitch_x_dbu;
        if (lp > 0) {
          const int32_t span = layer_is_horiz[l] ? tile_h : tile_w;
          sup = std::max(2.0f, static_cast<float>(span / lp));
        }
      }
      if (layer_is_horiz[l]) {
        for (uint32_t y = 0; y < ny; ++y) {
          for (uint32_t x = 0; x + 1 < nx; ++x) {
            h_edges[hIdx(l, y, x)].supply = sup;
          }
        }
        for (uint32_t y = 0; y + 1 < ny; ++y) {
          for (uint32_t x = 0; x < nx; ++x) {
            v_edges[vIdx(l, y, x)].supply = 0.0f;  // non-preferred direction
          }
        }
      } else {
        for (uint32_t y = 0; y + 1 < ny; ++y) {
          for (uint32_t x = 0; x < nx; ++x) {
            v_edges[vIdx(l, y, x)].supply = sup;
          }
        }
        for (uint32_t y = 0; y < ny; ++y) {
          for (uint32_t x = 0; x + 1 < nx; ++x) {
            h_edges[hIdx(l, y, x)].supply = 0.0f;  // non-preferred direction
          }
        }
      }
    }

    // Subtract fixed macro blockage capacity on lower routing layers (M1..M3)
    const uint32_t ni = design.numInstSlots();
    const uint32_t obs_top = std::min<uint32_t>(nl, 3u);
    for (InstId iid = 0; iid < ni; ++iid) {
      if (!design.isInstAlive(iid) || !design.isInstFixed(iid)) continue;
      if (!design.isMasterBlock(design.instMaster(iid))) continue;
      const BoxDbu bb = design.instBBox(iid);
      if (!bb.valid()) continue;
      const int32_t gx0 = toGx(bb.xl);
      const int32_t gx1 = toGx(bb.xh - 1);
      const int32_t gy0 = toGy(bb.yl);
      const int32_t gy1 = toGy(bb.yh - 1);
      for (uint32_t l = 0; l < obs_top; ++l) {
        if (layer_is_horiz[l]) {
          for (int32_t y = gy0; y <= gy1; ++y) {
            for (int32_t x = gx0; x < gx1 && x + 1 < static_cast<int32_t>(nx); ++x) {
              h_edges[hIdx(l, y, x)].supply *= 0.2f;
            }
          }
        } else {
          for (int32_t y = gy0; y < gy1 && y + 1 < static_cast<int32_t>(ny); ++y) {
            for (int32_t x = gx0; x <= gx1; ++x) {
              v_edges[vIdx(l, y, x)].supply *= 0.2f;
            }
          }
        }
      }
    }

    // Pre-size A* workspace
    const size_t total_nodes = static_cast<size_t>(nl) * ny * nx;
    astar_gen.assign(total_nodes, 0);
    astar_g.assign(total_nodes, 0.0f);
    astar_parent.assign(total_nodes, -1);
    cur_gen = 1;

    net_routes.assign(design.numNetSlots(), NetRouteRecord{});
    dirty_nets.clear();
    snapshots.clear();
  }

  // Extract deduplicated terminal GCells + exact pin coordinates for a net
  void collectNetTerminals(NetId nid, std::vector<GridCoord3D>& terms,
                           std::vector<std::pair<PointDbu, GridCoord3D>>& pin_map) const {
    terms.clear();
    pin_map.clear();
    if (!design.isNetAlive(nid)) return;
    const auto pins = design.netPins(nid);
    const int32_t pin_layer = std::clamp(cfg.bottom_layer, 0, static_cast<int32_t>(nl) - 1);
    for (PinId pid : pins) {
      if (!design.isPinAlive(pid)) continue;
      const PointDbu pt = design.pinLocation(pid);
      const GridCoord3D gc{toGx(pt.x), toGy(pt.y), pin_layer};
      pin_map.push_back({pt, gc});
      if (std::find(terms.begin(), terms.end(), gc) == terms.end()) {
        terms.push_back(gc);
      }
    }
  }

  // Build RouteTree3D from deduplicated 3D edges + via connections + pin access stubs.
  // Terminal GCells are anchored at the exact pin (or pin-centroid) coordinate rather than
  // the geometric GCell center so short inter-GCell nets do not suffer phantom 2-6x center
  // overshoot detours while preserving 3D congestion detours, layer assignments, and vias.
  RouteTree3D buildRouteTreeFromEdges(
      NetId nid, const std::vector<GridEdge>& raw_edges,
      const std::vector<std::pair<PointDbu, GridCoord3D>>& pin_map) const {
    RouteTree3D rt;
    rt.net = nid;

    // Deduplicate grid edges so parallel MST overlaps never double-count capacitance
    std::vector<GridEdge> edges = raw_edges;
    std::sort(edges.begin(), edges.end());
    edges.erase(std::unique(edges.begin(), edges.end()), edges.end());

    // Compute per-GCell anchor: mean pin coordinate for terminal GCells, center for Steiner GCells
    struct AnchorAccum {
      int64_t sx = 0;
      int64_t sy = 0;
      int32_t cnt = 0;
    };
    std::unordered_map<uint64_t, AnchorAccum> term_accum;
    auto xyKey = [](int32_t gx, int32_t gy) -> uint64_t {
      return (static_cast<uint64_t>(static_cast<uint32_t>(gx)) << 32) |
             static_cast<uint32_t>(gy);
    };
    for (const auto& [pt, gc] : pin_map) {
      auto& a = term_accum[xyKey(gc.x, gc.y)];
      a.sx += pt.x;
      a.sy += pt.y;
      ++a.cnt;
    }
    auto gcellAnchor = [&](int32_t gx, int32_t gy) -> PointDbu {
      auto it = term_accum.find(xyKey(gx, gy));
      if (it != term_accum.end() && it->second.cnt > 0) {
        return {static_cast<int32_t>(it->second.sx / it->second.cnt),
                static_cast<int32_t>(it->second.sy / it->second.cnt)};
      }
      return {gcellCenterX(gx), gcellCenterY(gy)};
    };

    // Collect layers active at each (gx, gy) for via generation
    std::unordered_map<uint64_t, std::pair<int32_t, int32_t>> xy_layer_range;
    auto recordXYLayer = [&](int32_t gx, int32_t gy, int32_t l) {
      const uint64_t key = xyKey(gx, gy);
      auto it = xy_layer_range.find(key);
      if (it == xy_layer_range.end()) {
        xy_layer_range.emplace(key, std::make_pair(l, l));
      } else {
        it->second.first = std::min(it->second.first, l);
        it->second.second = std::max(it->second.second, l);
      }
    };

    for (const auto& [pt, gc] : pin_map) {
      recordXYLayer(gc.x, gc.y, gc.l);
    }

    for (const auto& e : edges) {
      if (e.horizontal) {
        const PointDbu a1 = gcellAnchor(e.x, e.y);
        const PointDbu a2 = gcellAnchor(e.x + 1, e.y);
        if (a1.x != a2.x) rt.segments.push_back({a1.x, a1.y, e.l, a2.x, a1.y, e.l});
        if (a1.y != a2.y) rt.segments.push_back({a2.x, a1.y, e.l, a2.x, a2.y, e.l});
        recordXYLayer(e.x, e.y, e.l);
        recordXYLayer(e.x + 1, e.y, e.l);
      } else {
        const PointDbu a1 = gcellAnchor(e.x, e.y);
        const PointDbu a2 = gcellAnchor(e.x, e.y + 1);
        if (a1.y != a2.y) rt.segments.push_back({a1.x, a1.y, e.l, a1.x, a2.y, e.l});
        if (a1.x != a2.x) rt.segments.push_back({a1.x, a2.y, e.l, a2.x, a2.y, e.l});
        recordXYLayer(e.x, e.y, e.l);
        recordXYLayer(e.x, e.y + 1, e.l);
      }
    }

    // Emit via stacks wherever multiple layers meet at a GCell anchor
    for (const auto& [key, rng] : xy_layer_range) {
      if (rng.first < rng.second) {
        const int32_t gx = static_cast<int32_t>(key >> 32);
        const int32_t gy = static_cast<int32_t>(key & 0xffffffffu);
        const PointDbu a = gcellAnchor(gx, gy);
        for (int32_t l = rng.first; l < rng.second; ++l) {
          rt.segments.push_back({a.x, a.y, l, a.x, a.y, l + 1});
        }
      }
    }

    // Emit pin-access stubs ONLY when multiple pins share a GCell and differ from its centroid
    if (!edges.empty()) {
      for (const auto& [pt, gc] : pin_map) {
        const PointDbu a = gcellAnchor(gc.x, gc.y);
        if (pt.x != a.x || pt.y != a.y) {
          if (pt.x != a.x) rt.segments.push_back({pt.x, pt.y, gc.l, a.x, pt.y, gc.l});
          if (pt.y != a.y) rt.segments.push_back({a.x, pt.y, gc.l, a.x, a.y, gc.l});
        }
      }
    }

    // Degenerate case: all pins in same GCell -> connect pin-to-pin directly
    if (rt.segments.empty() && pin_map.size() >= 2) {
      const auto p0 = pin_map[0].first;
      const int32_t l0 = pin_map[0].second.l;
      for (size_t i = 1; i < pin_map.size(); ++i) {
        const auto pi = pin_map[i].first;
        if (pi.x != p0.x) rt.segments.push_back({p0.x, p0.y, l0, pi.x, p0.y, l0});
        if (pi.y != p0.y) rt.segments.push_back({pi.x, p0.y, l0, pi.x, pi.y, l0});
      }
    }

    return rt;
  }

  // Fast 3D L-shape pattern router for a 2-terminal trunk edge, reusing edges already
  // owned by the same net at zero incremental cost (shared Steiner trunks).
  void patternRoutePair(const GridCoord3D& a, const GridCoord3D& b,
                        std::vector<GridEdge>& out_edges) const {
    if (a.x == b.x && a.y == b.y) return;

    auto isOwned = [&](const GridEdge& e) -> bool {
      return std::find(out_edges.begin(), out_edges.end(), e) != out_edges.end();
    };

    auto evalL = [&](bool h_first, int32_t lh, int32_t lv,
                     std::vector<GridEdge>& cand) -> float {
      cand.clear();
      float cost = 0.0f;
      if (a.x != b.x && a.y != b.y) {
        cost += static_cast<float>(cfg.via_cost) * std::abs(lh - lv);
      }
      const int32_t hy = h_first ? a.y : b.y;
      const int32_t vx = h_first ? b.x : a.x;
      const int32_t x0 = std::min(a.x, b.x);
      const int32_t x1 = std::max(a.x, b.x);
      for (int32_t x = x0; x < x1; ++x) {
        const GridEdge e{true, x, hy, lh};
        if (!isOwned(e)) cost += edgeTraverseCost(edgeRef(e));
        cand.push_back(e);
      }
      const int32_t y0 = std::min(a.y, b.y);
      const int32_t y1 = std::max(a.y, b.y);
      for (int32_t y = y0; y < y1; ++y) {
        const GridEdge e{false, vx, y, lv};
        if (!isOwned(e)) cost += edgeTraverseCost(edgeRef(e));
        cand.push_back(e);
      }
      return cost;
    };

    float best_cost = std::numeric_limits<float>::infinity();
    std::vector<GridEdge> best_edges;
    std::vector<GridEdge> trial;
    for (int32_t lh : h_layers) {
      for (int32_t lv : v_layers) {
        for (bool hf : {true, false}) {
          const float c = evalL(hf, lh, lv, trial);
          if (c < best_cost) {
            best_cost = c;
            best_edges = trial;
          }
          if (a.x == b.x || a.y == b.y) break;
        }
      }
    }
    out_edges.insert(out_edges.end(), best_edges.begin(), best_edges.end());
  }

  // Route a net via Prim MST + 3D L-shape pattern routing
  void routeNetPattern(NetId nid) {
    std::vector<GridCoord3D> terms;
    std::vector<std::pair<PointDbu, GridCoord3D>> pin_map;
    collectNetTerminals(nid, terms, pin_map);
    if (pin_map.size() < 2) {
      ensureNetSlot(nid);
      net_routes[nid] = NetRouteRecord{};
      return;
    }

    std::vector<GridEdge> edges;
    if (terms.size() >= 2) {
      // Prim MST over unique terminal GCells
      const size_t k = terms.size();
      std::vector<uint8_t> in_mst(k, 0);
      std::vector<int32_t> best_dist(k, std::numeric_limits<int32_t>::max());
      std::vector<size_t> parent(k, 0);
      best_dist[0] = 0;

      for (size_t step = 0; step < k; ++step) {
        size_t u = k;
        for (size_t i = 0; i < k; ++i) {
          if (!in_mst[i] && (u == k || best_dist[i] < best_dist[u])) u = i;
        }
        if (u == k) break;
        in_mst[u] = 1;
        if (step > 0) {
          patternRoutePair(terms[parent[u]], terms[u], edges);
        }
        for (size_t v = 0; v < k; ++v) {
          if (in_mst[v]) continue;
          const int32_t d =
              std::abs(terms[u].x - terms[v].x) + std::abs(terms[u].y - terms[v].y);
          if (d < best_dist[v]) {
            best_dist[v] = d;
            parent[v] = u;
          }
        }
      }
    }

    RouteTree3D rt = buildRouteTreeFromEdges(nid, edges, pin_map);
    commitNet(nid, std::move(edges), std::move(rt));
  }

  // Bounded-bbox multi-source 3D A* maze router for congestion-aware rerouting
  void routeNetMaze3D(NetId nid, int32_t bbox_margin) {
    std::vector<GridCoord3D> terms;
    std::vector<std::pair<PointDbu, GridCoord3D>> pin_map;
    collectNetTerminals(nid, terms, pin_map);
    if (pin_map.size() < 2) {
      ensureNetSlot(nid);
      net_routes[nid] = NetRouteRecord{};
      return;
    }
    if (terms.size() < 2) {
      RouteTree3D rt = buildRouteTreeFromEdges(nid, {}, pin_map);
      commitNet(nid, {}, std::move(rt));
      return;
    }

    int32_t min_x = terms[0].x, max_x = terms[0].x;
    int32_t min_y = terms[0].y, max_y = terms[0].y;
    for (const auto& t : terms) {
      min_x = std::min(min_x, t.x);
      max_x = std::max(max_x, t.x);
      min_y = std::min(min_y, t.y);
      max_y = std::max(max_y, t.y);
    }
    min_x = std::max(0, min_x - bbox_margin);
    max_x = std::min(static_cast<int32_t>(nx) - 1, max_x + bbox_margin);
    min_y = std::max(0, min_y - bbox_margin);
    max_y = std::min(static_cast<int32_t>(ny) - 1, max_y + bbox_margin);

    std::vector<GridEdge> net_edges;
    std::vector<int32_t> tree_nodes;
    tree_nodes.push_back(static_cast<int32_t>(nodeIdx(terms[0].l, terms[0].y, terms[0].x)));

    // Connect each remaining terminal to the current Steiner-like tree via 3D A*
    using PqItem = std::pair<float, int32_t>;
    for (size_t ti = 1; ti < terms.size(); ++ti) {
      const GridCoord3D target = terms[ti];
      const int32_t target_id = static_cast<int32_t>(nodeIdx(target.l, target.y, target.x));
      if (++cur_gen == 0) {
        std::fill(astar_gen.begin(), astar_gen.end(), 0);
        cur_gen = 1;
      }

      std::priority_queue<PqItem, std::vector<PqItem>, std::greater<PqItem>> pq;
      for (int32_t src_id : tree_nodes) {
        astar_gen[src_id] = cur_gen;
        astar_g[src_id] = 0.0f;
        astar_parent[src_id] = -1;
        const auto sc = decodeNode(src_id);
        const float h = static_cast<float>(std::abs(sc.x - target.x) + std::abs(sc.y - target.y));
        pq.push({h, src_id});
      }

      int32_t reached = -1;
      while (!pq.empty()) {
        const auto [f, u_id] = pq.top();
        pq.pop();
        if (u_id == target_id) {
          reached = u_id;
          break;
        }
        const float g_u = astar_g[u_id];
        const auto uc = decodeNode(u_id);
        const float h_u = static_cast<float>(std::abs(uc.x - target.x) + std::abs(uc.y - target.y));
        if (f > g_u + h_u + 1e-4f) continue;

        auto relax = [&](int32_t nx_c, int32_t ny_c, int32_t nl_c, float step_cost) {
          const int32_t v_id = static_cast<int32_t>(nodeIdx(nl_c, ny_c, nx_c));
          const float ng = g_u + step_cost;
          if (astar_gen[v_id] != cur_gen || ng < astar_g[v_id]) {
            astar_gen[v_id] = cur_gen;
            astar_g[v_id] = ng;
            astar_parent[v_id] = u_id;
            const float hv =
                static_cast<float>(std::abs(nx_c - target.x) + std::abs(ny_c - target.y));
            pq.push({ng + hv, v_id});
          }
        };

        // Preferred planar wire moves
        if (layer_is_horiz[static_cast<size_t>(uc.l)]) {
          if (uc.x > min_x) {
            relax(uc.x - 1, uc.y, uc.l, edgeTraverseCost(h_edges[hIdx(uc.l, uc.y, uc.x - 1)]));
          }
          if (uc.x < max_x) {
            relax(uc.x + 1, uc.y, uc.l, edgeTraverseCost(h_edges[hIdx(uc.l, uc.y, uc.x)]));
          }
        } else {
          if (uc.y > min_y) {
            relax(uc.x, uc.y - 1, uc.l, edgeTraverseCost(v_edges[vIdx(uc.l, uc.y - 1, uc.x)]));
          }
          if (uc.y < max_y) {
            relax(uc.x, uc.y + 1, uc.l, edgeTraverseCost(v_edges[vIdx(uc.l, uc.y, uc.x)]));
          }
        }
        // Adjacent layer via moves (clamped to [bottom_layer, nl-1])
        const int32_t min_l = std::clamp(cfg.bottom_layer, 0, static_cast<int32_t>(nl) - 1);
        if (uc.l > min_l) {
          relax(uc.x, uc.y, uc.l - 1, static_cast<float>(cfg.via_cost));
        }
        if (uc.l + 1 < static_cast<int32_t>(nl)) {
          relax(uc.x, uc.y, uc.l + 1, static_cast<float>(cfg.via_cost));
        }
      }

      if (reached >= 0) {
        int32_t cur = reached;
        while (cur >= 0) {
          tree_nodes.push_back(cur);
          const int32_t par = astar_parent[cur];
          if (par >= 0) {
            const auto cc = decodeNode(cur);
            const auto pc = decodeNode(par);
            if (cc.l == pc.l) {
              if (cc.x != pc.x) {
                net_edges.push_back({true, std::min(cc.x, pc.x), cc.y, cc.l});
              } else if (cc.y != pc.y) {
                net_edges.push_back({false, cc.x, std::min(cc.y, pc.y), cc.l});
              }
            }
          }
          cur = par;
        }
      } else {
        patternRoutePair(terms[0], target, net_edges);
      }
    }

    RouteTree3D rt = buildRouteTreeFromEdges(nid, net_edges, pin_map);
    commitNet(nid, std::move(net_edges), std::move(rt));
  }

  bool netHasOverflow(NetId nid) const {
    if (nid >= net_routes.size() || !net_routes[nid].valid) return false;
    for (const auto& e : net_routes[nid].edges) {
      if (edgeRef(e).overflow() > 1e-6f) return true;
    }
    return false;
  }

  void bumpOverflowHistory() {
    for (auto& c : h_edges) {
      const float ovf = c.overflow();
      if (ovf > 0.0f) c.history += 0.5f * ovf;
    }
    for (auto& c : v_edges) {
      const float ovf = c.overflow();
      if (ovf > 0.0f) c.history += 0.5f * ovf;
    }
  }

  double computeTotalOverflow() const {
    double sum = 0.0;
    for (const auto& c : h_edges) sum += static_cast<double>(c.overflow());
    for (const auto& c : v_edges) sum += static_cast<double>(c.overflow());
    return sum;
  }

  // EventBus listener callbacks (paused automatically during ScopedCallbackPause)
  void markIncidentDirty(InstId inst) {
    if (!attached || !design.isInstAlive(inst)) return;
    for (PinId p : design.instPins(inst)) {
      const NetId nid = design.pinNet(p);
      if (nid == kInvalidId) continue;
      // A clock sink can cross a GCell or move its access stub within a cell.
      // Only the router can decide whether its trunk is reusable.
      if (design.isClockNet(nid) && !cfg.route_clock_nets) continue;
      if (use_native_irt && native_adapter) {
        native_adapter->markDirtyNet(nid);
      } else {
        dirty_nets.insert(nid);
      }
    }
  }

  void onInstMoved(InstId inst, PointDbu, Orient, PointDbu, Orient) override {
    markIncidentDirty(inst);
  }
  void onMasterChanged(InstId inst, MasterId, MasterId) override { markIncidentDirty(inst); }
  void onPinConnected(PinId, NetId net) override {
    if (!attached) return;
    if (use_native_irt && native_adapter) {
      if (net != kInvalidId) native_adapter->markDirtyNet(net);
      return;
    }
    if (net != kInvalidId &&
        (!design.isAttached() || cfg.route_clock_nets || !design.isClockNet(net))) {
      dirty_nets.insert(net);
    }
  }
  void onPinDisconnected(PinId, NetId net) override {
    if (!attached) return;
    if (use_native_irt && native_adapter) {
      if (net != kInvalidId) native_adapter->markDirtyNet(net);
      return;
    }
    if (net != kInvalidId &&
        (!design.isAttached() || cfg.route_clock_nets || !design.isClockNet(net))) {
      dirty_nets.insert(net);
    }
  }
  void onNetCreated(NetId net) override {
    if (!attached) return;
    if (use_native_irt && native_adapter) {
      if (net != kInvalidId) native_adapter->markDirtyNet(net);
      return;
    }
    if (net != kInvalidId &&
        (!design.isAttached() || cfg.route_clock_nets || !design.isClockNet(net))) {
      dirty_nets.insert(net);
    }
  }
  void onNetDestroyed(NetId net) override {
    if (!attached) return;
    if (use_native_irt && native_adapter) {
      if (net != kInvalidId) native_adapter->markDirtyNet(net);
      return;
    }
    if (net != kInvalidId) dirty_nets.insert(net);
  }
};

// ============================================================================
// RoutingView Public API
// ============================================================================

RoutingView::RoutingView(DesignView& design, TimingView& timing, EventBus& bus)
    : design_(design), timing_(timing), bus_(bus), impl_(new Impl(design, timing)) {
  bus_.subscribe(impl_);
}

RoutingView::~RoutingView() {
  detach();
  bus_.unsubscribe(impl_);
  delete impl_;
}

bool RoutingView::attachFromGlobalRoute(const RoutingConfig& cfg) {
  detach();
  impl_->last_dr_summary = {};
  impl_->cfg = cfg;
  impl_->skip_timing_rc_extract = cfg.skip_timing_rc_extract || impl_->skip_timing_rc_override;
  impl_->cfg.skip_timing_rc_extract = impl_->skip_timing_rc_extract;
  impl_->dirty_nets.clear();
  impl_->last_touched_nets.clear();

  // Preferred path: drive real iRT (ExactEgrSession or PinAccessor + GlobalRouter) in memory!
  if (design_.isAttached() && (impl_->cfg.use_exact_egr || !impl_->cfg.rt_config_file.empty())) {
    impl_->native_adapter = std::make_unique<IrtIncNativeAdapter>(design_, timing_);
    if (impl_->native_adapter->attach(impl_->cfg)) {
      impl_->use_native_irt = true;
      impl_->attached = true;
      return true;
    }
    impl_->native_adapter.reset();
  }

  // Fallback path (synthetic unit tests or flows without rt_config_file): lightweight 3D GR
  impl_->use_native_irt = false;
  impl_->attached = true;
  if (!design_.isAttached()) {
    return true;
  }
  impl_->initGridFromDesign(impl_->cfg);

  const uint32_t nn = design_.numNetSlots();
  for (NetId nid = 0; nid < nn; ++nid) {
    if (!design_.isNetAlive(nid)) continue;
    if (!impl_->cfg.route_clock_nets && design_.isClockNet(nid)) continue;
    impl_->dirty_nets.insert(nid);
  }
  updateDirtyNets(impl_->cfg.max_overflow_iters);
  return true;
}

bool RoutingView::handoffToDetailedRouter(bool run_detailed_route) {
  if (!impl_->attached) return false;
  impl_->last_dr_summary = {};
  if (impl_->use_native_irt && impl_->native_adapter) {
    const bool ok = impl_->native_adapter->handoffToDetailedRouter(run_detailed_route);
    impl_->last_dr_summary = impl_->native_adapter->lastDetailedRouteSummary();
    impl_->native_adapter.reset();
    impl_->use_native_irt = false;
    impl_->attached = false;
    impl_->dirty_nets.clear();
    impl_->last_touched_nets.clear();
    impl_->skip_timing_rc_extract = impl_->skip_timing_rc_override;
    return ok;
  }
  if (!impl_->dirty_nets.empty()) {
    updateDirtyNets(impl_->cfg.max_overflow_iters);
  }
  detach();
  return true;
}

void RoutingView::detach() {
  if (impl_->native_adapter) {
    impl_->native_adapter->detach();
    impl_->native_adapter.reset();
  }
  impl_->use_native_irt = false;
  impl_->attached = false;
  impl_->dirty_nets.clear();
  impl_->last_touched_nets.clear();
  impl_->skip_timing_rc_extract = impl_->skip_timing_rc_override;
  impl_->net_routes.clear();
  impl_->h_edges.clear();
  impl_->v_edges.clear();
  impl_->snapshots.clear();
  impl_->snapshot_order.clear();
  impl_->astar_gen.clear();
  impl_->astar_g.clear();
  impl_->astar_parent.clear();
  impl_->nx = impl_->ny = impl_->nl = 0;
}

bool RoutingView::isAttached() const { return impl_->attached; }
bool RoutingView::isUsingNativeIrt() const { return impl_->attached && impl_->use_native_irt; }
bool RoutingView::isUsingExactEgr() const {
  return impl_->attached && impl_->use_native_irt && impl_->native_adapter &&
         impl_->native_adapter->isUsingExactEgr();
}
DetailedRouteSummary RoutingView::lastDetailedRouteSummary() const { return impl_->last_dr_summary; }

void RoutingView::markDirtyNet(NetId net) {
  if (!impl_->attached || net == kInvalidId) return;
  if (impl_->use_native_irt && impl_->native_adapter) {
    impl_->native_adapter->markDirtyNet(net);
    return;
  }
  if (impl_->cfg.route_clock_nets || !design_.isClockNet(net)) {
    impl_->dirty_nets.insert(net);
  }
}

uint32_t RoutingView::dirtyNetCount() const {
  if (!impl_->attached) return 0;
  if (impl_->use_native_irt && impl_->native_adapter) {
    return impl_->native_adapter->dirtyNetCount();
  }
  return static_cast<uint32_t>(impl_->dirty_nets.size());
}

std::vector<NetId> RoutingView::dirtyNets() const {
  if (!impl_->attached) return {};
  const auto& pending = impl_->use_native_irt ? impl_->native_adapter->dirtyNets() : impl_->dirty_nets;
  std::vector<NetId> nets(pending.begin(), pending.end());
  std::sort(nets.begin(), nets.end());
  return nets;
}

void RoutingView::setSkipTimingRcExtract(bool skip) {
  impl_->skip_timing_rc_override = skip;
  impl_->skip_timing_rc_extract = skip;
  impl_->cfg.skip_timing_rc_extract = skip;
  if (impl_->use_native_irt && impl_->native_adapter) {
    impl_->native_adapter->setSkipTimingRcExtract(skip);
  }
}

bool RoutingView::skipTimingRcExtract() const {
  if (impl_->use_native_irt && impl_->native_adapter) {
    return impl_->native_adapter->skipTimingRcExtract();
  }
  return impl_->skip_timing_rc_extract;
}

std::vector<NetId> RoutingView::lastTouchedNets() const {
  if (!impl_->attached) return {};
  if (impl_->use_native_irt && impl_->native_adapter) {
    return impl_->native_adapter->lastTouchedNets();
  }
  return impl_->last_touched_nets;
}

uint32_t RoutingView::updateDirtyNets(uint32_t max_overflow_iters,
                                      std::vector<NetId>* touched_nets_out) {
  impl_->last_touched_nets.clear();
  if (touched_nets_out) touched_nets_out->clear();
  if (!impl_->attached) return 0;
  if (impl_->use_native_irt && impl_->native_adapter) {
    return impl_->native_adapter->updateDirtyNets(max_overflow_iters, touched_nets_out);
  }
  if (impl_->dirty_nets.empty()) return 0;

  std::vector<NetId> batch(impl_->dirty_nets.begin(), impl_->dirty_nets.end());
  std::sort(batch.begin(), batch.end());
  impl_->dirty_nets.clear();
  if (!design_.isAttached()) {
    impl_->last_touched_nets = batch;
    if (touched_nets_out) *touched_nets_out = batch;
    return static_cast<uint32_t>(batch.size());
  }

  std::unordered_set<NetId> touched_nets;
  for (NetId nid : batch) {
    impl_->ripupNet(nid);
    if (!design_.isNetAlive(nid) || (!impl_->cfg.route_clock_nets && design_.isClockNet(nid))) {
      if (timing_.isAttached() && !design_.isNetAlive(nid)) timing_.clearNetParasitics(nid);
      else if (timing_.isAttached() && !impl_->skip_timing_rc_extract) timing_.clearNetParasitics(nid);
      continue;
    }
    impl_->routeNetPattern(nid);
    touched_nets.insert(nid);
  }

  for (uint32_t iter = 0; iter < max_overflow_iters; ++iter) {
    if (impl_->computeTotalOverflow() <= 1e-6) break;
    impl_->bumpOverflowHistory();

    std::vector<NetId> ovf_nets;
    const uint32_t nn = static_cast<uint32_t>(impl_->net_routes.size());
    for (NetId nid = 0; nid < nn; ++nid) {
      if (design_.isNetAlive(nid) && impl_->netHasOverflow(nid)) {
        ovf_nets.push_back(nid);
      }
    }
    if (ovf_nets.empty()) break;

    const int32_t margin = 2 + static_cast<int32_t>(iter) * 2;
    for (NetId nid : ovf_nets) {
      impl_->ripupNet(nid);
      impl_->routeNetMaze3D(nid, margin);
      touched_nets.insert(nid);
    }
  }

  std::vector<NetId> sorted_touched(touched_nets.begin(), touched_nets.end());
  std::sort(sorted_touched.begin(), sorted_touched.end());
  impl_->last_touched_nets = sorted_touched;
  if (touched_nets_out) *touched_nets_out = sorted_touched;

  if (timing_.isAttached()) {
    for (NetId nid : sorted_touched) {
      if (nid >= impl_->net_routes.size() || !impl_->net_routes[nid].valid) {
        timing_.clearNetParasitics(nid);
      } else if (!impl_->skip_timing_rc_extract) {
        extractNetRcToTiming(nid);
      }
    }
  }

  return static_cast<uint32_t>(sorted_touched.size());
}

RouteSnapshot RoutingView::snapshotRoutes(std::span<const NetId> nets) const {
  if (impl_->attached && impl_->use_native_irt && impl_->native_adapter) {
    return impl_->native_adapter->snapshotRoutes(nets);
  }
  RouteSnapshot snap;
  snap.snapshot_id = impl_->next_snapshot_id++;
  if (!impl_->attached) return snap;

  std::vector<SavedNetSnapshot> saved;
  saved.reserve(nets.size());
  snap.saved_trees.reserve(nets.size());
  std::unordered_set<NetId> seen;
  for (NetId nid : nets) {
    if (nid == kInvalidId || !seen.insert(nid).second) continue;
    SavedNetSnapshot entry;
    entry.net = nid;
    if (nid < impl_->net_routes.size() && impl_->net_routes[nid].valid) {
      entry.record = impl_->net_routes[nid];
      snap.saved_trees.push_back(entry.record.tree);
    } else {
      RouteTree3D empty;
      empty.net = nid;
      snap.saved_trees.push_back(empty);
    }
    saved.push_back(std::move(entry));
  }
  impl_->snapshots[snap.snapshot_id] = std::move(saved);
  impl_->snapshot_order.push_back(snap.snapshot_id);
  while (impl_->snapshots.size() > Impl::kMaxRetainedSnapshots && !impl_->snapshot_order.empty()) {
    const uint64_t evict_id = impl_->snapshot_order.front();
    impl_->snapshot_order.pop_front();
    impl_->snapshots.erase(evict_id);
  }
  return snap;
}

bool RoutingView::restoreRoutes(const RouteSnapshot& snapshot,
                                std::vector<NetId>* touched_nets_out) {
  impl_->last_touched_nets.clear();
  if (touched_nets_out) touched_nets_out->clear();
  if (!impl_->attached) return false;
  if (impl_->use_native_irt && impl_->native_adapter) {
    return impl_->native_adapter->restoreRoutes(snapshot, touched_nets_out);
  }
  auto it = impl_->snapshots.find(snapshot.snapshot_id);
  if (it == impl_->snapshots.end()) return false;

  std::vector<NetId> restored_nets;
  restored_nets.reserve(it->second.size());
  for (const auto& entry : it->second) {
    impl_->ripupNet(entry.net);
    impl_->dirty_nets.erase(entry.net);
    if (design_.isNetAlive(entry.net)) {
      restored_nets.push_back(entry.net);
    }
    if (entry.record.valid && design_.isNetAlive(entry.net)) {
      impl_->commitNet(entry.net, entry.record.edges, entry.record.tree);
      if (timing_.isAttached() && !impl_->skip_timing_rc_extract) {
        extractNetRcToTiming(entry.net);
      }
    } else if (timing_.isAttached()) {
      timing_.clearNetParasitics(entry.net);
    }
  }
  std::sort(restored_nets.begin(), restored_nets.end());
  restored_nets.erase(std::unique(restored_nets.begin(), restored_nets.end()), restored_nets.end());
  impl_->last_touched_nets = restored_nets;
  if (touched_nets_out) *touched_nets_out = restored_nets;
  return true;
}

void RoutingView::releaseSnapshot(const RouteSnapshot& snapshot) {
  if (!impl_->attached || snapshot.snapshot_id == 0) return;
  if (impl_->use_native_irt && impl_->native_adapter) {
    impl_->native_adapter->releaseSnapshot(snapshot);
    return;
  }
  impl_->snapshots.erase(snapshot.snapshot_id);
  while (!impl_->snapshot_order.empty() &&
         !impl_->snapshots.contains(impl_->snapshot_order.front())) {
    impl_->snapshot_order.pop_front();
  }
}

uint32_t RoutingView::activeSnapshotCount() const {
  if (!impl_->attached) return 0;
  if (impl_->use_native_irt && impl_->native_adapter) {
    return impl_->native_adapter->activeSnapshotCount();
  }
  return static_cast<uint32_t>(impl_->snapshots.size());
}

RouteTree3D RoutingView::netRouteTree(NetId net) const {
  if (!impl_->attached) return RouteTree3D{net, {}};
  if (impl_->use_native_irt && impl_->native_adapter) {
    return impl_->native_adapter->netRouteTree(net);
  }
  if (net >= impl_->net_routes.size() || !impl_->net_routes[net].valid) {
    return RouteTree3D{net, {}};
  }
  return impl_->net_routes[net].tree;
}

RouteTree3D RoutingView::trialRouteNet(NetId net) const {
  if (!impl_->attached) return RouteTree3D{net, {}};
  if (impl_->use_native_irt && impl_->native_adapter) {
    return impl_->native_adapter->trialRouteNet(net);
  }
  return netRouteTree(net);
}

bool RoutingView::extractNetRcToTiming(NetId net) {
  if (!impl_->attached || !timing_.isAttached() || !design_.isNetAlive(net)) return false;
  if (impl_->use_native_irt && impl_->native_adapter) {
    return impl_->native_adapter->extractNetRcToTiming(net);
  }
  if (net >= impl_->net_routes.size() || !impl_->net_routes[net].valid) {
    timing_.clearNetParasitics(net);
    return false;
  }
  const auto& tree = impl_->net_routes[net].tree;
  const bool has_split_rc =
      !impl_->cfg.late_layer_rc_override.empty() || !impl_->cfg.early_layer_rc_override.empty();
  if (has_split_rc) {
    const NetRcTree rc_late =
        extractNetRcFromSegments(design_, tree, impl_->cfg.late_layer_rc_override);
    const NetRcTree rc_early = extractNetRcFromSegments(
        design_, tree,
        impl_->cfg.early_layer_rc_override.empty() ? impl_->cfg.late_layer_rc_override
                                                   : impl_->cfg.early_layer_rc_override);
    if (rc_late.segments.empty() && rc_early.segments.empty()) {
      timing_.clearNetParasitics(net);
      return false;
    }
    if (!rc_late.segments.empty()) timing_.setNetRcTreeForCorner(CornerMode::kLate, rc_late);
    if (!rc_early.segments.empty()) timing_.setNetRcTreeForCorner(CornerMode::kEarly, rc_early);
    return true;
  }
  const NetRcTree rc = extractNetRcFromSegments(design_, tree);
  if (rc.segments.empty()) {
    timing_.clearNetParasitics(net);
    return false;
  }
  timing_.setNetRcTree(rc);
  return true;
}

float RoutingView::congestionOverflowAt(PointDbu loc) const {
  if (!impl_->attached) return 0.0f;
  if (impl_->use_native_irt && impl_->native_adapter) {
    return impl_->native_adapter->congestionOverflowAt(loc);
  }
  if (impl_->nx == 0 || impl_->ny == 0) return 0.0f;
  const int32_t gx = impl_->toGx(loc.x);
  const int32_t gy = impl_->toGy(loc.y);
  float ovf = 0.0f;
  for (uint32_t l = 0; l < impl_->nl; ++l) {
    if (impl_->layer_is_horiz[l]) {
      if (gx > 0) ovf += impl_->h_edges[impl_->hIdx(l, gy, gx - 1)].overflow();
      if (gx + 1 < static_cast<int32_t>(impl_->nx)) {
        ovf += impl_->h_edges[impl_->hIdx(l, gy, gx)].overflow();
      }
    } else {
      if (gy > 0) ovf += impl_->v_edges[impl_->vIdx(l, gy - 1, gx)].overflow();
      if (gy + 1 < static_cast<int32_t>(impl_->ny)) {
        ovf += impl_->v_edges[impl_->vIdx(l, gy, gx)].overflow();
      }
    }
  }
  return ovf;
}

double RoutingView::totalOverflow() const {
  if (!impl_->attached) return 0.0;
  if (impl_->use_native_irt && impl_->native_adapter) {
    return impl_->native_adapter->totalOverflow();
  }
  return impl_->computeTotalOverflow();
}

int64_t RoutingView::totalWirelengthDbu() const {
  if (!impl_->attached) return 0;
  if (impl_->use_native_irt && impl_->native_adapter) {
    return impl_->native_adapter->totalWirelengthDbu();
  }
  int64_t wl = 0;
  for (const auto& nr : impl_->net_routes) {
    if (!nr.valid) continue;
    for (const auto& seg : nr.tree.segments) {
      wl += std::abs(int64_t(seg.x2) - int64_t(seg.x1)) +
            std::abs(int64_t(seg.y2) - int64_t(seg.y1));
    }
  }
  return wl;
}

uint64_t RoutingView::edgeDemandChecksum() const {
  if (!impl_->attached) return 0;
  if (impl_->use_native_irt && impl_->native_adapter) {
    return impl_->native_adapter->edgeDemandChecksum();
  }
  uint64_t h = 14695981039346656037ULL;
  auto mix = [&](uint64_t v) {
    h ^= v;
    h *= 1099511628211ULL;
  };
  for (const auto& c : impl_->h_edges) {
    mix(static_cast<uint64_t>(std::llround(c.demand * 1000.0)));
  }
  for (const auto& c : impl_->v_edges) {
    mix(static_cast<uint64_t>(std::llround(c.demand * 1000.0)));
  }
  return h;
}

uint32_t RoutingView::gridSizeX() const {
  if (impl_->attached && impl_->use_native_irt && impl_->native_adapter) {
    return impl_->native_adapter->gridSizeX();
  }
  return impl_->nx;
}
uint32_t RoutingView::gridSizeY() const {
  if (impl_->attached && impl_->use_native_irt && impl_->native_adapter) {
    return impl_->native_adapter->gridSizeY();
  }
  return impl_->ny;
}
uint32_t RoutingView::numRoutingLayers() const {
  if (impl_->attached && impl_->use_native_irt && impl_->native_adapter) {
    return impl_->native_adapter->numRoutingLayers();
  }
  return impl_->nl;
}
uint32_t RoutingView::routedNetSlotCount() const {
  if (!impl_->attached) return 0;
  if (impl_->use_native_irt && impl_->native_adapter) {
    return impl_->native_adapter->routedNetSlotCount();
  }
  return static_cast<uint32_t>(impl_->net_routes.size());
}

}  // namespace ieco

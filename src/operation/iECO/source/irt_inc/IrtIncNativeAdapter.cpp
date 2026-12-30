// SPDX-License-Identifier: MulanPSL-2.0
#include "IrtIncNativeAdapter.hpp"
#include "ExactEgrAdapter.hpp"

#include <algorithm>
#include <any>
#include <cmath>
#include <fstream>
#include <iostream>
#include <map>
#include <string>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <vector>

#include "DataManager.hpp"
#include "GlobalRouter.hpp"
#include "GRGridGraph.hpp"
#include "GRNet.hpp"
#include "Net.hpp"
#include "RTInterface.hpp"
#include "Utility.hpp"
#include "idm.h"
#include "ieco/design_view.hpp"
#include "ieco/timing_view.hpp"
#include "json.hpp"

namespace ieco {

namespace {

bool parseRtConfigToAnyMap(const RoutingConfig& cfg, const DesignView& design,
                           std::map<std::string, std::any>& out) {
  auto parseBoolOrInt = [](const std::string& raw) -> int {
    if (raw == "true" || raw == "TRUE" || raw == "True") return 1;
    if (raw == "false" || raw == "FALSE" || raw == "False") return 0;
    return std::stoi(raw);
  };
  if (!cfg.rt_config_file.empty()) {
    std::ifstream ifs(cfg.rt_config_file);
    if (!ifs.is_open()) return false;
    nlohmann::json j;
    ifs >> j;
    if (j.contains("RT") && j["RT"].is_object()) {
      const auto& rt = j["RT"];
      auto readStr = [&](const char* k) -> std::string {
        if (!rt.contains(k) || rt[k].is_null()) return "";
        const auto& v = rt[k];
        if (v.is_string()) return v.get<std::string>();
        if (v.is_boolean()) return v.get<bool>() ? "1" : "0";
        if (v.is_number_integer()) return std::to_string(v.get<int64_t>());
        return "";
      };
      for (const char* k : {"-temp_directory_path", "-bottom_routing_layer", "-top_routing_layer"}) {
        const std::string v = readStr(k);
        if (!v.empty()) out[k] = v;
      }
      for (const char* k : {"-thread_number", "-output_inter_result", "-enable_timing", "-output_csv"}) {
        const std::string v = readStr(k);
        if (!v.empty()) out[k] = parseBoolOrInt(v);
      }
    }
  }
  const auto& rlayers = design.routingLayers();
  if (cfg.bottom_layer > 0 && static_cast<size_t>(cfg.bottom_layer) < rlayers.size()) {
    out["-bottom_routing_layer"] = rlayers[static_cast<size_t>(cfg.bottom_layer)].name;
  } else if (cfg.bottom_layer == 0 && !out.count("-bottom_routing_layer") && !rlayers.empty()) {
    out["-bottom_routing_layer"] = rlayers[0].name;
  }
  if (cfg.top_layer >= 0 && static_cast<size_t>(cfg.top_layer) < rlayers.size()) {
    out["-top_routing_layer"] = rlayers[static_cast<size_t>(cfg.top_layer)].name;
  }
  for (const auto& [k, v] : cfg.rt_overrides) {
    if (v.empty()) continue;
    if (k == "-thread_number" || k == "-output_inter_result" || k == "-enable_timing" ||
        k == "-output_csv") {
      out[k] = parseBoolOrInt(v);
    } else {
      out[k] = v;
    }
  }
  return true;
}

// Compare terminal multisets, including multiplicity and access layer. A pin
// swap may change the order without changing the routing problem.
bool sameTerminals(const std::vector<irt::GRPin>& a, const std::vector<irt::GRPin>& b) {
  if (a.size() != b.size()) return false;
  const auto key = [](const irt::GRPin& p) {
    return std::tuple{p.grid_coord.get_x(), p.grid_coord.get_y(), p.layer_idx};
  };
  if (std::equal(a.begin(), a.end(), b.begin(),
                 [&](const auto& x, const auto& y) { return key(x) == key(y); })) return true;
  const auto sorted = [&](const auto& pins) {
    std::vector<std::tuple<int32_t, int32_t, int32_t>> keys;
    keys.reserve(pins.size());
    for (const auto& pin : pins) keys.push_back(key(pin));
    std::sort(keys.begin(), keys.end());
    return keys;
  };
  return sorted(a) == sorted(b);
}

// Compute the exact contribution of a committed tree to grid total overflow in O(|tree|)
// time, without scanning the full routing grid.
double committedTreeOverflowContribution(const irt::GRNet& gnet, const irt::GRGridGraph& grid,
                                         const irt::GRParams& params, const irt::GRTree& tree) {
  if (tree.wire_list.empty() && tree.via_list.empty()) return 0.0;
  double contrib = 0.0;
  auto accum = [&](const irt::GRWireEdgeId& edge_id, double amt) {
    if (!grid.hasWireEdge(edge_id)) return;
    const auto& edge = grid.getWireEdge(edge_id);
    const double supply = edge.getUsableSupply();
    const double d_with = edge.getDemand();
    const double d_without = std::max(0.0, d_with - amt);
    contrib += std::max(0.0, d_with - supply) - std::max(0.0, d_without - supply);
  };
  gnet.visitUsage(
      grid, tree,
      [&](const irt::GRWireEdgeId& e) { accum(e, 1.0); },
      [&](const irt::GRWireEdgeId& e) { accum(e, params.via_demand); });
  return contrib;
}

bool treeOverlapsBBox(const irt::GRTree& tree, int32_t x0, int32_t y0, int32_t x1, int32_t y1) {
  for (const auto& w : tree.wire_list) {
    const int32_t lo_x = std::min(w.first.get_x(), w.second.get_x());
    const int32_t hi_x = std::max(w.first.get_x(), w.second.get_x());
    const int32_t lo_y = std::min(w.first.get_y(), w.second.get_y());
    const int32_t hi_y = std::max(w.first.get_y(), w.second.get_y());
    if (hi_x >= x0 && lo_x <= x1 && hi_y >= y0 && lo_y <= y1) return true;
  }
  for (const auto& v : tree.via_list) {
    const int32_t vx = v.coord.get_x();
    const int32_t vy = v.coord.get_y();
    if (vx >= x0 && vx <= x1 && vy >= y0 && vy <= y1) return true;
  }
  return false;
}

}  // namespace

struct IrtIncNativeAdapter::Impl {
  struct SavedGrNet {
    NetId net = kInvalidId;
    int32_t gr_idx = -1;
    bool had_tree = false;
    bool is_clock = false;
    bool was_gr_mutated = false;
    irt::Net* origin_net = nullptr;
    std::vector<irt::GRPin> pins;
    irt::GRTree tree;
    RouteTree3D route_tree_3d;
  };

  static constexpr size_t kMaxRetainedSnapshots = 64;

  struct OrigInstState {
    int32_t x = 0;
    int32_t y = 0;
    Orient orient = Orient::kN;
    MasterId master = kInvalidId;
  };

  std::vector<int32_t> net_to_gr_idx;
  std::vector<RouteTree3D> cached_trees;
  // Stable-address storage for newly created ECO nets not yet wrapped in RTDM
  std::deque<irt::Net> eco_synthetic_nets;
  // Original PinAccessor access points and instance placements captured at attach() so
  // pins (especially macro/pad pins with escape corridors) retain PA metadata when ECO
  // buffering splits them onto newly created nets.
  std::unordered_map<std::string, irt::GRPin> orig_pin_ap_by_name;
  std::unordered_map<std::string, OrigInstState> orig_inst_state_by_name;
  size_t orig_gr_net_count = 0;
  double baseline_overflow = 0.0;
  uint64_t attach_idb_write_epoch = 0;
  std::unordered_set<int32_t> mutated_gr_indices;
  std::vector<int32_t> free_eco_gr_indices;
  std::unordered_set<int32_t> free_eco_gr_set;

  uint64_t next_snapshot_id = 1;
  std::unordered_map<uint64_t, std::vector<SavedGrNet>> snapshots;
  std::deque<uint64_t> snapshot_order;

  bool isGrIdxReferencedBySnapshot(int32_t gidx, uint64_t ignore_snap_id = 0) const {
    for (const auto& [sid, entries] : snapshots) {
      if (sid == ignore_snap_id) continue;
      for (const auto& e : entries) {
        if (e.gr_idx == gidx) return true;
      }
    }
    return false;
  }

  void reclaimEcoGrSlot(int32_t gidx, std::vector<irt::GRNet>& gr_nets, irt::GRGridGraph& grid,
                        uint64_t ignore_snap_id = 0) {
    if (gidx < static_cast<int32_t>(orig_gr_net_count) ||
        static_cast<size_t>(gidx) >= gr_nets.size()) {
      return;
    }
    if (isGrIdxReferencedBySnapshot(gidx, ignore_snap_id)) {
      return;
    }
    auto& gnet = gr_nets[static_cast<size_t>(gidx)];
    if (gnet.get_origin_net() == nullptr || gnet.get_origin_net()->get_net_idx() != -1) {
      return;
    }
    gnet.initFromPins(gnet.get_origin_net(), false, {}, grid);
    if (free_eco_gr_set.insert(gidx).second) {
      free_eco_gr_indices.push_back(gidx);
    }
    // Compact trailing free synthetic ECO GRNet slots so RTGR.netList() returns to baseline size
    // after rolled-back trials (std::deque::pop_back never invalidates earlier element addresses).
    while (gr_nets.size() > orig_gr_net_count) {
      const int32_t tail = static_cast<int32_t>(gr_nets.size() - 1);
      if (!free_eco_gr_set.contains(tail)) break;
      free_eco_gr_set.erase(tail);
      auto it = std::find(free_eco_gr_indices.begin(), free_eco_gr_indices.end(), tail);
      if (it != free_eco_gr_indices.end()) {
        *it = free_eco_gr_indices.back();
        free_eco_gr_indices.pop_back();
      }
      gr_nets.pop_back();
      if (!eco_synthetic_nets.empty()) {
        eco_synthetic_nets.pop_back();
      }
    }
  }

  void ensureNetSlot(NetId nid) {
    if (nid >= net_to_gr_idx.size()) {
      net_to_gr_idx.resize(static_cast<size_t>(nid) + 1, -1);
    }
    if (nid >= cached_trees.size()) {
      cached_trees.resize(static_cast<size_t>(nid) + 1);
    }
  }

  static irt::PlanarCoord toGCellCoord(PointDbu loc, const irt::GRGridGraph& grid) {
    auto& gcell_axis = RTDM.getDatabase().get_gcell_axis();
    const auto& x_grids = gcell_axis.get_x_grid_list();
    const auto& y_grids = gcell_axis.get_y_grid_list();
    const int32_t max_gx = std::max(0, grid.getXSize() - 1);
    const int32_t max_gy = std::max(0, grid.getYSize() - 1);
    int32_t gx = 0;
    if (!x_grids.empty()) {
      const int32_t clamped_x =
          std::clamp(loc.x, x_grids.front().get_start_line(), x_grids.back().get_end_line());
      gx = std::clamp(RTUTIL.getGCellGridLB(clamped_x, x_grids), 0, max_gx);
    }
    int32_t gy = 0;
    if (!y_grids.empty()) {
      const int32_t clamped_y =
          std::clamp(loc.y, y_grids.front().get_start_line(), y_grids.back().get_end_line());
      gy = std::clamp(RTUTIL.getGCellGridLB(clamped_y, y_grids), 0, max_gy);
    }
    return irt::PlanarCoord(gx, gy);
  }

  RouteTree3D convertGrTreeToRouteTree3D(const DesignView& design, NetId nid,
                                         const irt::GRNet* gr_net) const {
    RouteTree3D out;
    out.net = nid;
    if (!design.isNetAlive(nid)) return out;

    const auto pins = design.netPins(nid);
    if (pins.size() < 2) return out;

    const auto& grid = RTGR.gridGraph();
    const int32_t bl = std::max(0, grid.getBottomLayerIdx());
    const int32_t tl = std::max(bl, grid.getTopLayerIdx());

    if (!gr_net || (gr_net->get_tree().wire_list.empty() && gr_net->get_tree().via_list.empty())) {
      // Local 1-GCell net: connect sinks directly to driver on bottom routing layer
      const PinId drv = design.netDriverPin(nid);
      const PinId root_pin = (drv != kInvalidId) ? drv : pins.front();
      const PointDbu rp = design.pinLocation(root_pin);
      for (PinId sp : pins) {
        if (sp == root_pin || !design.isPinAlive(sp)) continue;
        const PointDbu lp = design.pinLocation(sp);
        if (lp.x != rp.x) out.segments.push_back({rp.x, rp.y, bl, lp.x, rp.y, bl});
        if (lp.y != rp.y) out.segments.push_back({lp.x, rp.y, bl, lp.x, lp.y, bl});
        if (lp.x == rp.x && lp.y == rp.y) out.segments.push_back({rp.x, rp.y, bl, lp.x, lp.y, bl});
      }
      return out;
    }

    auto cellKey = [](int32_t x, int32_t y) -> uint64_t {
      return (static_cast<uint64_t>(static_cast<uint32_t>(x)) << 32) |
             static_cast<uint32_t>(y);
    };

    // Compute exact pin bounding box so every GCell maps to a strictly orthogonal,
    // monotonic coordinate (ax(gx), ay(gy)) that has ZERO sawtooth zig-zags along
    // straight trunks AND ZERO GCell-center overshoot on short inter-GCell nets,
    // while preserving real congestion detours outside the pin bounding box.
    int32_t bx_lo = std::numeric_limits<int32_t>::max();
    int32_t bx_hi = std::numeric_limits<int32_t>::min();
    int32_t by_lo = std::numeric_limits<int32_t>::max();
    int32_t by_hi = std::numeric_limits<int32_t>::min();
    std::vector<std::pair<PointDbu, irt::PlanarCoord>> pin_gcells;
    pin_gcells.reserve(pins.size());
    for (PinId pid : pins) {
      if (!design.isPinAlive(pid)) continue;
      const PointDbu ploc = design.pinLocation(pid);
      bx_lo = std::min(bx_lo, ploc.x);
      bx_hi = std::max(bx_hi, ploc.x);
      by_lo = std::min(by_lo, ploc.y);
      by_hi = std::max(by_hi, ploc.y);
      pin_gcells.emplace_back(ploc, toGCellCoord(ploc, grid));
    }
    auto& gcell_axis = RTDM.getDatabase().get_gcell_axis();
    auto gcellAnchorX = [&](int32_t gx) -> int32_t {
      const auto r = RTUTIL.getRealRectByGCell(irt::PlanarCoord(gx, 0), gcell_axis);
      const int32_t lo = r.get_ll_x();
      const int32_t hi = r.get_ur_x();
      const int32_t mid = lo + (hi - lo) / 2;
      if (bx_lo <= bx_hi && hi >= bx_lo && lo <= bx_hi) {
        return std::clamp(mid, std::max(lo, bx_lo), std::min(hi, bx_hi));
      }
      return mid;
    };
    auto gcellAnchorY = [&](int32_t gy) -> int32_t {
      const auto r = RTUTIL.getRealRectByGCell(irt::PlanarCoord(0, gy), gcell_axis);
      const int32_t lo = r.get_ll_y();
      const int32_t hi = r.get_ur_y();
      const int32_t mid = lo + (hi - lo) / 2;
      if (by_lo <= by_hi && hi >= by_lo && lo <= by_hi) {
        return std::clamp(mid, std::max(lo, by_lo), std::min(hi, by_hi));
      }
      return mid;
    };

    // Expand merged multi-GCell GRTree wires into deduplicated unit GCell edges so every
    // intermediate pin, Steiner junction, and via connects seamlessly in NetRcExtractor.
    struct UnitEdge {
      bool horiz = true;
      int32_t x = 0;
      int32_t y = 0;
      int32_t l = 0;
      bool operator<(const UnitEdge& o) const {
        return std::tie(horiz, l, y, x) < std::tie(o.horiz, o.l, o.y, o.x);
      }
      bool operator==(const UnitEdge& o) const {
        return horiz == o.horiz && l == o.l && y == o.y && x == o.x;
      }
    };
    std::vector<UnitEdge> unit_edges;
    std::unordered_map<uint64_t, std::pair<int32_t, int32_t>> xy_layer_range;
    auto recordXYLayer = [&](int32_t gx, int32_t gy, int32_t l) {
      const uint64_t key = cellKey(gx, gy);
      auto it = xy_layer_range.find(key);
      if (it == xy_layer_range.end()) {
        xy_layer_range.emplace(key, std::make_pair(l, l));
      } else {
        it->second.first = std::min(it->second.first, l);
        it->second.second = std::max(it->second.second, l);
      }
    };

    const auto& tree = gr_net->get_tree();
    unit_edges.reserve(tree.wire_list.size() * 4);
    for (const auto& w : tree.wire_list) {
      const int32_t l = std::clamp(w.first.get_layer_idx(), bl, tl);
      const int32_t x1 = w.first.get_x();
      const int32_t y1 = w.first.get_y();
      const int32_t x2 = w.second.get_x();
      const int32_t y2 = w.second.get_y();
      if (y1 == y2) {
        const int32_t lo = std::min(x1, x2);
        const int32_t hi = std::max(x1, x2);
        for (int32_t gx = lo; gx < hi; ++gx) {
          unit_edges.push_back({true, gx, y1, l});
          recordXYLayer(gx, y1, l);
          recordXYLayer(gx + 1, y1, l);
        }
        if (lo == hi) recordXYLayer(lo, y1, l);
      } else if (x1 == x2) {
        const int32_t lo = std::min(y1, y2);
        const int32_t hi = std::max(y1, y2);
        for (int32_t gy = lo; gy < hi; ++gy) {
          unit_edges.push_back({false, x1, gy, l});
          recordXYLayer(x1, gy, l);
          recordXYLayer(x1, gy + 1, l);
        }
        if (lo == hi) recordXYLayer(x1, lo, l);
      } else {
        // Non-orthogonal fallback: split along L-bend
        const int32_t xlo = std::min(x1, x2), xhi = std::max(x1, x2);
        for (int32_t gx = xlo; gx < xhi; ++gx) {
          unit_edges.push_back({true, gx, y1, l});
          recordXYLayer(gx, y1, l);
          recordXYLayer(gx + 1, y1, l);
        }
        const int32_t ylo = std::min(y1, y2), yhi = std::max(y1, y2);
        for (int32_t gy = ylo; gy < yhi; ++gy) {
          unit_edges.push_back({false, x2, gy, l});
          recordXYLayer(x2, gy, l);
          recordXYLayer(x2, gy + 1, l);
        }
      }
    }
    for (const auto& v : tree.via_list) {
      const int32_t lb = std::clamp(v.bottom_layer_idx, bl, tl);
      const int32_t lt = std::clamp(v.top_layer_idx, bl, tl);
      recordXYLayer(v.coord.get_x(), v.coord.get_y(), lb);
      recordXYLayer(v.coord.get_x(), v.coord.get_y(), lt);
    }

    // Snap any boundary pin whose pin-center GCell differs from PA's AccessPoint GCell
    // onto the nearest GCell present in the routed GRTree (preventing MET1 fallback!).
    std::vector<std::pair<int32_t, int32_t>> tree_cells;
    tree_cells.reserve(xy_layer_range.size());
    for (const auto& [key, _] : xy_layer_range) {
      tree_cells.emplace_back(static_cast<int32_t>(key >> 32),
                              static_cast<int32_t>(key & 0xFFFFFFFFULL));
    }
    for (auto& [ploc, gc] : pin_gcells) {
      if (!tree_cells.empty() &&
          xy_layer_range.find(cellKey(gc.get_x(), gc.get_y())) == xy_layer_range.end()) {
        int64_t best_d = std::numeric_limits<int64_t>::max();
        irt::PlanarCoord best_gc = gc;
        for (const auto& [tx, ty] : tree_cells) {
          const int64_t d = std::abs(int64_t(gcellAnchorX(tx)) - int64_t(ploc.x)) +
                            std::abs(int64_t(gcellAnchorY(ty)) - int64_t(ploc.y));
          if (d < best_d) {
            best_d = d;
            best_gc = irt::PlanarCoord(tx, ty);
          }
        }
        gc = best_gc;
      }
      recordXYLayer(gc.get_x(), gc.get_y(), bl);
    }

    std::sort(unit_edges.begin(), unit_edges.end());
    unit_edges.erase(std::unique(unit_edges.begin(), unit_edges.end()), unit_edges.end());

    out.segments.reserve(unit_edges.size() + xy_layer_range.size() * 2 + pin_gcells.size() * 2);
    for (const auto& e : unit_edges) {
      if (e.horiz) {
        const int32_t x1 = gcellAnchorX(e.x);
        const int32_t x2 = gcellAnchorX(e.x + 1);
        const int32_t y = gcellAnchorY(e.y);
        if (x1 != x2) out.segments.push_back({x1, y, e.l, x2, y, e.l});
      } else {
        const int32_t x = gcellAnchorX(e.x);
        const int32_t y1 = gcellAnchorY(e.y);
        const int32_t y2 = gcellAnchorY(e.y + 1);
        if (y1 != y2) out.segments.push_back({x, y1, e.l, x, y2, e.l});
      }
    }

    // Emit unit layer-by-layer via hops so intermediate layers at the same GCell all connect
    for (const auto& [key, lrange] : xy_layer_range) {
      if (lrange.second > lrange.first) {
        const int32_t gx = static_cast<int32_t>(key >> 32);
        const int32_t gy = static_cast<int32_t>(key & 0xFFFFFFFFULL);
        const int32_t ax = gcellAnchorX(gx);
        const int32_t ay = gcellAnchorY(gy);
        for (int32_t l = lrange.first; l < lrange.second; ++l) {
          out.segments.push_back({ax, ay, l, ax, ay, l + 1});
        }
      }
    }

    // Connect each pin cleanly to its snapped GCell anchor on bottom routing layer
    for (const auto& [ploc, gc] : pin_gcells) {
      const int32_t ax = gcellAnchorX(gc.get_x());
      const int32_t ay = gcellAnchorY(gc.get_y());
      if (ploc.x != ax) out.segments.push_back({ploc.x, ploc.y, bl, ax, ploc.y, bl});
      if (ploc.y != ay) out.segments.push_back({ax, ploc.y, bl, ax, ay, bl});
    }
    return out;
  }

  std::vector<irt::GRPin> buildGrPinsForDesignNet(const DesignView& design, NetId nid,
                                                  const irt::GRGridGraph& grid,
                                                  const irt::GRNet* prev_gr_net) const {
    std::vector<irt::GRPin> out;
    const auto pins = design.netPins(nid);
    out.reserve(pins.size());
    const int32_t bl = std::max(0, grid.getBottomLayerIdx());
    const int32_t tl = std::max(bl, grid.getTopLayerIdx());

    // A previous PA point may outlive a move or a master replacement.
    std::unordered_map<std::string, irt::GRPin> prev_by_name;
    if (prev_gr_net) {
      for (const auto& gp : prev_gr_net->get_pin_list()) {
        if (gp.pin != nullptr) {
          prev_by_name[gp.pin->get_pin_name()] = gp;
        }
      }
    }

    for (PinId pid : pins) {
      if (!design.isPinAlive(pid)) continue;
      const PointDbu loc = design.pinLocation(pid);
      const auto gc = toGCellCoord(loc, grid);
      irt::GRPin gp;
      gp.pin = nullptr;
      gp.grid_coord = gc;
      gp.layer_idx = bl;
      gp.real_coord = irt::PlanarCoord(loc.x, loc.y);

      const auto shapes = design.pinShapes(pid);
      if (!shapes.empty()) {
        int32_t best_layer = shapes.front().first;
        for (const auto& [lidx, box] : shapes) {
          (void)box;
          if (lidx > best_layer) best_layer = lidx;
        }
        gp.layer_idx = std::clamp(best_layer, bl, tl);
      }

      std::string full_name;
      InstId pin_iid = kInvalidId;
      if (design.pinIsIoPort(pid)) {
        full_name = std::string(design.pinName(pid));
      } else {
        pin_iid = design.pinInst(pid);
        if (pin_iid != kInvalidId) {
          full_name = std::string(design.instName(pin_iid)) + ":" + std::string(design.pinTermName(pid));
        }
      }
      const irt::GRPin* preserved_ap = nullptr;
      if (auto it = prev_by_name.find(full_name); it != prev_by_name.end()) {
        preserved_ap = &it->second;
      } else if (auto oit = orig_pin_ap_by_name.find(full_name); oit != orig_pin_ap_by_name.end()) {
        preserved_ap = &oit->second;
      }
      if (preserved_ap != nullptr) {
        const auto& old = *preserved_ap;
        bool inst_unmodified = design.pinIsIoPort(pid);
        if (!inst_unmodified && pin_iid != kInvalidId) {
          auto sit = orig_inst_state_by_name.find(std::string(design.instName(pin_iid)));
          if (sit != orig_inst_state_by_name.end()) {
            const PointDbu cur_loc = design.instLocation(pin_iid);
            inst_unmodified = (cur_loc.x == sit->second.x && cur_loc.y == sit->second.y &&
                               design.instOrient(pin_iid) == sit->second.orient &&
                               design.instMaster(pin_iid) == sit->second.master);
          }
        }
        // Preserve the original PA point while the instance is untouched or the AP still
        // lies on current pin metal (critical for macro pins transferred onto new ECO nets).
        const bool valid_ap = inst_unmodified || std::any_of(shapes.begin(), shapes.end(), [&](const auto& shape) {
          const auto& [layer, box] = shape;
          return std::clamp(layer, bl, tl) == old.layer_idx &&
                 box.xl <= old.real_coord.get_x() && old.real_coord.get_x() <= box.xh &&
                 box.yl <= old.real_coord.get_y() && old.real_coord.get_y() <= box.yh;
        });
        if (valid_ap) {
          out.push_back(old);
          continue;
        }
        if (shapes.empty()) {
          gp.layer_idx = std::clamp(old.layer_idx, bl, tl);
        }
      }
      out.push_back(gp);
    }
    return out;
  }
};

IrtIncNativeAdapter::IrtIncNativeAdapter(DesignView& design, TimingView& timing)
    : design_(design), timing_(timing), impl_(new Impl()) {}

IrtIncNativeAdapter::~IrtIncNativeAdapter() {
  detach();
  delete impl_;
}

bool IrtIncNativeAdapter::attach(const RoutingConfig& cfg) {
  detach();
  cfg_ = cfg;
  skip_timing_rc_extract_ = cfg.skip_timing_rc_extract;
  last_touched_nets_.clear();
  if (!design_.isAttached()) return false;

  bool want_exact_egr = cfg.use_exact_egr;
  if (auto it = cfg.rt_overrides.find("-gr_engine"); it != cfg.rt_overrides.end()) {
    if (it->second == "exact_egr" || it->second == "fast_egr") want_exact_egr = true;
    else if (it->second == "irt") want_exact_egr = false;
  }
  if (want_exact_egr) {
    exact_egr_ = std::make_unique<ExactEgrAdapter>(design_, timing_);
    if (exact_egr_->attach(cfg)) {
      attached_ = true;
      return true;
    }
    exact_egr_.reset();
    if (cfg.rt_config_file.empty()) return false;
  }
  if (cfg.rt_config_file.empty()) return false;

  std::map<std::string, std::any> cfg_map;
  if (!parseRtConfigToAnyMap(cfg, design_, cfg_map)) return false;

  // Flush any pending DesignView edits incrementally to iDB before running real iRT PA + GR.
  design_.flushDirtyToIdb();
  if (auto* idb_design = dmInst->get_idb_design()) {
    idb_design->canonicalizeNetNames();
  }

  if (!RTI.initAndRunGlobalRouteResident(cfg_map)) {
    return false;
  }
  if (!irt::GlobalRouter::hasInst()) {
    RTI.abortResidentGlobalRoute();
    return false;
  }

  // Index real RTGR net_list_ by net name -> map every DesignView NetId
  auto& gr_nets = RTGR.netList();
  std::unordered_map<std::string, int32_t> name_to_gr;
  name_to_gr.reserve(gr_nets.size() * 2 + 16);
  for (size_t i = 0; i < gr_nets.size(); ++i) {
    if (gr_nets[i].get_origin_net() != nullptr) {
      name_to_gr[gr_nets[i].get_origin_net()->get_net_name()] = static_cast<int32_t>(i);
    }
  }

  const uint32_t nn = design_.numNetSlots();
  impl_->net_to_gr_idx.assign(nn, -1);
  impl_->cached_trees.assign(nn, {});
  impl_->eco_synthetic_nets.clear();
  impl_->orig_pin_ap_by_name.clear();
  impl_->orig_inst_state_by_name.clear();
  impl_->orig_pin_ap_by_name.reserve(gr_nets.size() * 4 + 32);
  for (const auto& gnet : gr_nets) {
    for (const auto& gp : gnet.get_pin_list()) {
      if (gp.pin != nullptr) {
        impl_->orig_pin_ap_by_name.try_emplace(gp.pin->get_pin_name(), gp);
      }
    }
  }
  const uint32_t ni = design_.numInstSlots();
  impl_->orig_inst_state_by_name.reserve(ni + 16);
  for (InstId iid = 0; iid < ni; ++iid) {
    if (!design_.isInstAlive(iid)) continue;
    const PointDbu loc = design_.instLocation(iid);
    impl_->orig_inst_state_by_name.emplace(
        std::string(design_.instName(iid)),
        Impl::OrigInstState{loc.x, loc.y, design_.instOrient(iid), design_.instMaster(iid)});
  }
  impl_->orig_gr_net_count = gr_nets.size();
  impl_->baseline_overflow = RTGR.gridGraph().getTotalOverflow();
  impl_->attach_idb_write_epoch = design_.idbWriteEpoch();
  impl_->mutated_gr_indices.clear();
  impl_->free_eco_gr_indices.clear();
  impl_->free_eco_gr_set.clear();
  impl_->snapshots.clear();
  impl_->snapshot_order.clear();
  dirty_nets_.clear();
  attached_ = true;

  for (NetId nid = 0; nid < nn; ++nid) {
    if (!design_.isNetAlive(nid)) continue;
    auto it = name_to_gr.find(std::string(design_.netName(nid)));
    if (it != name_to_gr.end()) {
      impl_->net_to_gr_idx[nid] = it->second;
      impl_->cached_trees[nid] =
          impl_->convertGrTreeToRouteTree3D(design_, nid, &gr_nets[static_cast<size_t>(it->second)]);
    } else if (design_.netPins(nid).size() >= 2 &&
               (cfg_.route_clock_nets || !design_.isClockNet(nid))) {
      impl_->cached_trees[nid] = impl_->convertGrTreeToRouteTree3D(design_, nid, nullptr);
    }
    if (timing_.isAttached() && !skip_timing_rc_extract_ &&
        (cfg_.route_clock_nets || !design_.isClockNet(nid))) {
      extractNetRcToTiming(nid);
    }
  }

  std::clog << "[iECO-iRT] Attached native resident iRT::GlobalRouter: grid=" << gridSizeX() << "x"
            << gridSizeY() << "x" << numRoutingLayers() << " gr_nets=" << gr_nets.size()
            << " overflow=" << impl_->baseline_overflow << std::endl;
  return true;
}

bool IrtIncNativeAdapter::handoffToDetailedRouter(bool run_detailed_route) {
  if (!attached_) return false;
  if (exact_egr_) {
    const bool ok = exact_egr_->handoffToDetailedRouter(run_detailed_route);
    exact_egr_.reset();
    attached_ = false;
    dirty_nets_.clear();
    return ok;
  }
  if (!dirty_nets_.empty()) {
    updateDirtyNets(cfg_.max_overflow_iters);
  }

  if (!run_detailed_route) {
    detach();
    return true;
  }

  // Capture all live post-ECO GRTrees keyed by net name BEFORE flushing/handoff.
  std::unordered_map<std::string, irt::GRTree> preserved_trees;
  if (irt::GlobalRouter::hasInst()) {
    const auto& gr_nets = RTGR.netList();
    preserved_trees.reserve(gr_nets.size());
    const uint32_t nn = design_.numNetSlots();
    for (NetId nid = 0; nid < nn; ++nid) {
      if (!design_.isNetAlive(nid) || nid >= impl_->net_to_gr_idx.size()) continue;
      const int32_t gidx = impl_->net_to_gr_idx[nid];
      if (gidx >= 0 && static_cast<size_t>(gidx) < gr_nets.size()) {
        const auto& tree = gr_nets[static_cast<size_t>(gidx)].get_tree();
        if (!tree.wire_list.empty() || !tree.via_list.empty()) {
          preserved_trees.emplace(std::string(design_.netName(nid)), tree);
        }
      }
    }
  }

  bool flushed_now = false;
  if (design_.isAttached()) {
    design_.flushDirtyToIdb(nullptr, &flushed_now);
  }
  const bool mutated =
      flushed_now || (design_.isAttached() && design_.idbWriteEpoch() != impl_->attach_idb_write_epoch) ||
      !impl_->mutated_gr_indices.empty();
  if (mutated && design_.isAttached()) {
    if (auto* idb_design = dmInst->get_idb_design()) {
      idb_design->canonicalizeNetNames();
    }
  }

  // Strip any synthetic ECO GRNets before tearing down eco_synthetic_nets so RTGR.netList()
  // never holds dangling origin_net pointers (critical on the !mutated uploadGRResult fast path).
  if (irt::GlobalRouter::hasInst()) {
    auto& gr_nets = RTGR.netList();
    if (gr_nets.size() > impl_->orig_gr_net_count) {
      auto& grid = RTGR.gridGraph();
      const auto& params = RTGR.params();
      for (size_t i = impl_->orig_gr_net_count; i < gr_nets.size(); ++i) {
        irt::GRTree t = gr_nets[i].release_tree();
        if (!t.wire_list.empty() || !t.via_list.empty()) {
          gr_nets[i].ripupUsage(grid, params, t);
        }
      }
      gr_nets.resize(impl_->orig_gr_net_count);
    }
  }

  // Clear local adapter state before RTI tears down resident GR -> runs TA -> DR -> SO.
  attached_ = false;
  dirty_nets_.clear();
  impl_->net_to_gr_idx.clear();
  impl_->cached_trees.clear();
  impl_->snapshots.clear();
  impl_->snapshot_order.clear();
  impl_->free_eco_gr_indices.clear();
  impl_->free_eco_gr_set.clear();
  impl_->eco_synthetic_nets.clear();
  impl_->orig_pin_ap_by_name.clear();
  impl_->orig_inst_state_by_name.clear();
  impl_->orig_gr_net_count = 0;
  impl_->baseline_overflow = 0.0;
  impl_->mutated_gr_indices.clear();

  last_dr_summary_ = {};
  RTI.clearLastDetailedRouteSummary();
  const bool ok = RTI.finishDetailedRouteFromResidentGr(preserved_trees, mutated);
  const auto rt_sum = RTI.getLastDetailedRouteSummary();
  if (rt_sum.measured) {
    last_dr_summary_.measured = true;
    last_dr_summary_.within_net_violations = rt_sum.within_net_violations;
    last_dr_summary_.among_net_violations = rt_sum.among_net_violations;
    last_dr_summary_.total_violations = rt_sum.total_violations;
    last_dr_summary_.total_vias = rt_sum.total_vias;
    last_dr_summary_.total_patches = rt_sum.total_patches;
    last_dr_summary_.total_wirelength_um = rt_sum.total_wirelength_um;
  }
  return ok;
}

void IrtIncNativeAdapter::detach() {
  if (!attached_) return;
  attached_ = false;
  dirty_nets_.clear();
  last_touched_nets_.clear();
  if (exact_egr_) {
    exact_egr_->detach();
    exact_egr_.reset();
    return;
  }
  // Destroy resident GlobalRouter before releasing eco_synthetic_nets backing storage.
  if (RTI.hasResidentGlobalRoute()) {
    RTI.abortResidentGlobalRoute();
  }
  impl_->net_to_gr_idx.clear();
  impl_->cached_trees.clear();
  impl_->snapshots.clear();
  impl_->snapshot_order.clear();
  impl_->free_eco_gr_indices.clear();
  impl_->free_eco_gr_set.clear();
  impl_->eco_synthetic_nets.clear();
  impl_->orig_pin_ap_by_name.clear();
  impl_->orig_inst_state_by_name.clear();
  impl_->orig_gr_net_count = 0;
  impl_->baseline_overflow = 0.0;
}

void IrtIncNativeAdapter::markDirtyNet(NetId net) {
  if (!attached_ || net == kInvalidId) return;
  if (exact_egr_) {
    exact_egr_->markDirtyNet(net);
    return;
  }
  if (!design_.isAttached() || cfg_.route_clock_nets || !design_.isClockNet(net)) {
    dirty_nets_.insert(net);
  }
}

uint32_t IrtIncNativeAdapter::dirtyNetCount() const {
  return exact_egr_ ? exact_egr_->dirtyNetCount() : static_cast<uint32_t>(dirty_nets_.size());
}

const std::unordered_set<NetId>& IrtIncNativeAdapter::dirtyNets() const {
  return exact_egr_ ? exact_egr_->dirtyNets() : dirty_nets_;
}

void IrtIncNativeAdapter::setSkipTimingRcExtract(bool skip) {
  skip_timing_rc_extract_ = skip;
  cfg_.skip_timing_rc_extract = skip;
  if (exact_egr_) exact_egr_->setSkipTimingRcExtract(skip);
}

bool IrtIncNativeAdapter::skipTimingRcExtract() const {
  return exact_egr_ ? exact_egr_->skipTimingRcExtract() : skip_timing_rc_extract_;
}

std::vector<NetId> IrtIncNativeAdapter::lastTouchedNets() const {
  if (!attached_) return {};
  return exact_egr_ ? exact_egr_->lastTouchedNets() : last_touched_nets_;
}

uint32_t IrtIncNativeAdapter::updateDirtyNets(uint32_t max_overflow_iters,
                                              std::vector<NetId>* touched_nets_out) {
  last_touched_nets_.clear();
  if (touched_nets_out) touched_nets_out->clear();
  if (exact_egr_) return exact_egr_->updateDirtyNets(max_overflow_iters, touched_nets_out);
  if (!attached_ || dirty_nets_.empty()) return 0;
  if (!irt::GlobalRouter::hasInst() || !design_.isAttached()) {
    dirty_nets_.clear();
    return 0;
  }

  std::vector<NetId> batch(dirty_nets_.begin(), dirty_nets_.end());
  std::sort(batch.begin(), batch.end());
  dirty_nets_.clear();

  auto& grid = RTGR.gridGraph();
  const auto& params = RTGR.params();
  auto& gr_nets = RTGR.netList();

  std::unordered_set<NetId> touched;
  std::vector<std::pair<NetId, size_t>> routed_gr_indices;
  routed_gr_indices.reserve(batch.size());
  // Exact pre-batch overflow snapshot for every edge touched by Step 1 (O(|dirty_edges|)).
  std::unordered_map<uint64_t, std::pair<irt::GRWireEdgeId, double>> edge_ovf_before;
  auto recordBeforeRipup = [&](const irt::GRNet& gnet, const irt::GRTree& tree) {
    if (tree.wire_list.empty() && tree.via_list.empty()) return;
    auto rec = [&](const irt::GRWireEdgeId& e) {
      if (!grid.hasWireEdge(e)) return;
      const uint64_t key = irt::grPackCoord(e.x, e.y, e.layer_idx);
      edge_ovf_before.try_emplace(key, e, grid.getWireEdge(e).getOverflow());
    };
    gnet.visitUsage(grid, tree, rec, rec);
  };
  auto recordAfterCommit = [&](const irt::GRNet& gnet, const irt::GRTree& tree) {
    if (tree.wire_list.empty() && tree.via_list.empty()) return;
    auto rec = [&](const irt::GRWireEdgeId& e, double amt) {
      if (!grid.hasWireEdge(e)) return;
      const uint64_t key = irt::grPackCoord(e.x, e.y, e.layer_idx);
      if (edge_ovf_before.contains(key)) return;
      const auto& edge = grid.getWireEdge(e);
      const double d_before = std::max(0.0, edge.getDemand() - amt);
      edge_ovf_before.emplace(key, std::make_pair(e, std::max(0.0, d_before - edge.getUsableSupply())));
    };
    gnet.visitUsage(
        grid, tree,
        [&](const irt::GRWireEdgeId& e) { rec(e, 1.0); },
        [&](const irt::GRWireEdgeId& e) { rec(e, params.via_demand); });
  };

  // 1. Incrementally rip up, update GRPins, and reroute each dirty net on live iRT GRGridGraph
  std::vector<std::pair<NetId, size_t>> pending_reroute;
  pending_reroute.reserve(batch.size());
  for (NetId nid : batch) {
    impl_->ensureNetSlot(nid);
    int32_t gidx = impl_->net_to_gr_idx[nid];
    if (!design_.isNetAlive(nid) || design_.netPins(nid).size() < 2 ||
        (!cfg_.route_clock_nets && design_.isClockNet(nid))) {
      if (gidx >= 0 && static_cast<size_t>(gidx) < gr_nets.size()) {
        auto& gnet = gr_nets[static_cast<size_t>(gidx)];
        irt::GRTree old_tree = gnet.release_tree();
        if (!old_tree.wire_list.empty() || !old_tree.via_list.empty()) {
          recordBeforeRipup(gnet, old_tree);
          gnet.ripupUsage(grid, params, old_tree);
          if (gidx < static_cast<int32_t>(impl_->orig_gr_net_count)) {
            impl_->mutated_gr_indices.insert(gidx);
          }
        }
        if (!design_.isNetAlive(nid) &&
            gidx >= static_cast<int32_t>(impl_->orig_gr_net_count)) {
          impl_->net_to_gr_idx[nid] = -1;
          impl_->reclaimEcoGrSlot(gidx, gr_nets, grid);
        }
      }
      impl_->cached_trees[nid] = RouteTree3D{nid, {}};
      if (design_.isNetAlive(nid) && (cfg_.route_clock_nets || !design_.isClockNet(nid))) {
        touched.insert(nid);
      }
      if (timing_.isAttached() &&
          (!design_.isNetAlive(nid) || cfg_.route_clock_nets || !design_.isClockNet(nid))) {
        timing_.clearNetParasitics(nid);
      }
      continue;
    }

    if (gidx >= 0 && static_cast<size_t>(gidx) < gr_nets.size()) {
      auto& gnet = gr_nets[static_cast<size_t>(gidx)];
      const std::string_view cur_name = design_.netName(nid);
      const bool name_matches =
          (gnet.get_origin_net() != nullptr && gnet.get_origin_net()->get_net_name() == cur_name);
      auto pins = impl_->buildGrPinsForDesignNet(design_, nid, grid, name_matches ? &gnet : nullptr);
      const bool has_tree = !gnet.get_tree().wire_list.empty() || !gnet.get_tree().via_list.empty();
      // Same-GCell edits (such as cell resizes or sub-GCell nudges) preserve terminal GCells
      // and can safely reuse the existing 3D trunk even on already-congested nets.
      const bool reuse = name_matches && has_tree && gnet.isClock() == design_.isClockNet(nid) &&
                         sameTerminals(pins, gnet.get_pin_list());
      irt::GRTree old_tree = gnet.release_tree();
      if (has_tree) {
        recordBeforeRipup(gnet, old_tree);
        gnet.ripupUsage(grid, params, old_tree);
      }
      if (reuse) {
        // The trunk is reusable, but pin identity, real coordinates, escape
        // exemptions and bbox-clipped stubs may have changed within a GCell.
        gnet.initFromPins(gnet.get_origin_net(), design_.isClockNet(nid), std::move(pins), grid);
        gnet.commitUsage(grid, params, old_tree);
        recordAfterCommit(gnet, old_tree);
        gnet.set_tree(std::move(old_tree));
        touched.insert(nid);
        continue;
      }
      if (!name_matches && gnet.get_origin_net() != nullptr &&
          gnet.get_origin_net()->get_net_idx() == -1) {
        gnet.get_origin_net()->set_net_name(std::string(cur_name));
      }
      gnet.initFromPins(gnet.get_origin_net(), design_.isClockNet(nid), std::move(pins), grid);
    } else {
      // Newly created ECO net: recycle a freed synthetic GRNet slot if available, else append
      auto pins = impl_->buildGrPinsForDesignNet(design_, nid, grid, nullptr);
      if (!impl_->free_eco_gr_indices.empty()) {
        gidx = impl_->free_eco_gr_indices.back();
        impl_->free_eco_gr_indices.pop_back();
        impl_->free_eco_gr_set.erase(gidx);
        auto& gnet = gr_nets[static_cast<size_t>(gidx)];
        irt::Net* snet = gnet.get_origin_net();
        if (snet) snet->set_net_name(std::string(design_.netName(nid)));
        gnet.initFromPins(snet, design_.isClockNet(nid), std::move(pins), grid);
      } else {
        impl_->eco_synthetic_nets.emplace_back();
        irt::Net& snet = impl_->eco_synthetic_nets.back();
        snet.set_net_name(std::string(design_.netName(nid)));
        snet.set_net_idx(-1);
        gidx = static_cast<int32_t>(gr_nets.size());
        gr_nets.emplace_back();
        gr_nets.back().initFromPins(&snet, design_.isClockNet(nid), std::move(pins), grid);
      }
      impl_->net_to_gr_idx[nid] = gidx;
    }

    pending_reroute.emplace_back(nid, static_cast<size_t>(gidx));
  }

  if (!pending_reroute.empty()) {
    std::vector<size_t> reroute_gr_indices;
    reroute_gr_indices.reserve(pending_reroute.size());
    for (const auto& [nid, gidx] : pending_reroute) {
      (void)nid;
      reroute_gr_indices.push_back(gidx);
    }
    RTGR.incrementalRerouteNets(reroute_gr_indices);
    // Accumulate exact newly-committed demand across the whole batch before snapshotting
    // pre-batch edge overflow for edges that were untouched prior to Step 1.
    std::unordered_map<uint64_t, std::pair<irt::GRWireEdgeId, double>> committed_amt;
    auto accEdge = [&](const irt::GRWireEdgeId& e, double amt) {
      if (!grid.hasWireEdge(e)) return;
      const uint64_t key = irt::grPackCoord(e.x, e.y, e.layer_idx);
      if (edge_ovf_before.contains(key)) return;
      auto [it, ins] = committed_amt.emplace(key, std::make_pair(e, amt));
      if (!ins) it->second.second += amt;
    };
    for (const auto& [nid, gidx] : pending_reroute) {
      auto& routed_gnet = gr_nets[gidx];
      const auto& tree = routed_gnet.get_tree();
      if (!tree.wire_list.empty() || !tree.via_list.empty()) {
        routed_gnet.visitUsage(
            grid, tree,
            [&](const irt::GRWireEdgeId& e) { accEdge(e, 1.0); },
            [&](const irt::GRWireEdgeId& e) { accEdge(e, params.via_demand); });
      }
      if (gidx < impl_->orig_gr_net_count) {
        impl_->mutated_gr_indices.insert(static_cast<int32_t>(gidx));
      }
      routed_gr_indices.emplace_back(nid, gidx);
      touched.insert(nid);
    }
    for (const auto& [key, entry] : committed_amt) {
      const auto& edge = grid.getWireEdge(entry.first);
      const double d_before = std::max(0.0, edge.getDemand() - entry.second);
      edge_ovf_before.emplace(key, std::make_pair(entry.first, std::max(0.0, d_before - edge.getUsableSupply())));
    }
  }

  // 2. Baseline-aware, locally-scoped, bounded overflow rip-up & maze reroute.
  //    Clean (baseline_overflow == 0) grids keep full overflow resolution; structurally
  //    congested grids focus strictly on newly-worsened overflow above pre-batch baseline
  //    with local history updates and early zero-progress termination.
  if (max_overflow_iters > 0 && !routed_gr_indices.empty()) {
    const bool congested_baseline = impl_->baseline_overflow > irt::GRParams::kEpsilon;
    double cur_batch_ovf_delta = 0.0;
    for (const auto& [key, entry] : edge_ovf_before) {
      (void)key;
      cur_batch_ovf_delta += grid.getWireEdge(entry.first).getOverflow() - entry.second;
    }
    bool any_dirty_overflow = false;
    for (const auto& [nid, gidx] : routed_gr_indices) {
      (void)nid;
      if (gr_nets[gidx].hasOverflow(grid)) {
        any_dirty_overflow = true;
        break;
      }
    }
    const bool run_step2 =
        any_dirty_overflow && (!congested_baseline || cur_batch_ovf_delta > irt::GRParams::kEpsilon);

    if (run_step2) {
      std::vector<irt::GRWireEdgeId> history_edges;
      std::unordered_set<uint64_t> history_edge_keys;
      auto bumpLocalHistory = [&](const std::vector<std::pair<NetId, size_t>>& active_nets,
                                  double alpha) {
        std::unordered_set<uint64_t> iter_seen;
        auto bumpEdge = [&](const irt::GRWireEdgeId& e) {
          if (!grid.hasWireEdge(e)) return;
          const uint64_t k = irt::grPackCoord(e.x, e.y, e.layer_idx);
          if (!iter_seen.insert(k).second) return;
          auto& edge = grid.getWireEdge(e);
          const double ovf = edge.getOverflow();
          if (ovf > irt::GRParams::kEpsilon) {
            edge.history_cost += alpha * ovf;
            if (history_edge_keys.insert(k).second) {
              history_edges.push_back(e);
            }
          }
        };
        for (const auto& [nid, gidx] : active_nets) {
          (void)nid;
          const auto& gn = gr_nets[gidx];
          gn.visitUsage(grid, gn.get_tree(), bumpEdge, bumpEdge);
        }
      };

      const uint32_t dirty_iters =
          congested_baseline ? std::min<uint32_t>(max_overflow_iters, 2u) : max_overflow_iters;
      constexpr size_t kMaxCongestedDirtyPerIter = 64;
      uint32_t zero_progress_iters = 0;

      for (uint32_t iter = 0; iter < dirty_iters; ++iter) {
        std::vector<std::pair<NetId, size_t>> ovf;
        if (congested_baseline && routed_gr_indices.size() > kMaxCongestedDirtyPerIter) {
          std::vector<std::tuple<double, NetId, size_t>> ranked;
          ranked.reserve(routed_gr_indices.size());
          for (const auto& [nid, gidx] : routed_gr_indices) {
            const double net_ovf = gr_nets[gidx].getOverflow(grid, gr_nets[gidx].get_tree());
            if (net_ovf > irt::GRParams::kEpsilon) {
              ranked.emplace_back(net_ovf, nid, gidx);
            }
          }
          if (ranked.size() > kMaxCongestedDirtyPerIter) {
            std::partial_sort(ranked.begin(), ranked.begin() + kMaxCongestedDirtyPerIter,
                              ranked.end(), [](const auto& a, const auto& b) {
                                return std::get<0>(a) != std::get<0>(b)
                                           ? std::get<0>(a) > std::get<0>(b)
                                           : std::get<1>(a) < std::get<1>(b);
                              });
            ranked.resize(kMaxCongestedDirtyPerIter);
          }
          ovf.reserve(ranked.size());
          for (const auto& [w, nid, gidx] : ranked) {
            (void)w;
            ovf.emplace_back(nid, gidx);
          }
        } else {
          for (const auto& [nid, gidx] : routed_gr_indices) {
            if (gr_nets[gidx].hasOverflow(grid)) {
              ovf.emplace_back(nid, gidx);
            }
          }
        }
        if (ovf.empty()) {
          any_dirty_overflow = false;
          break;
        }
        bumpLocalHistory(ovf, 0.5);
        double iter_delta = 0.0;
        for (const auto& [nid, gidx] : ovf) {
          auto& gn = gr_nets[gidx];
          const double before_c = committedTreeOverflowContribution(gn, grid, params, gn.get_tree());
          RTGR.incrementalRerouteNet(gn);
          const double after_c = committedTreeOverflowContribution(gn, grid, params, gn.get_tree());
          iter_delta += (after_c - before_c);
          touched.insert(nid);
        }
        cur_batch_ovf_delta += iter_delta;
        if (congested_baseline && cur_batch_ovf_delta <= irt::GRParams::kEpsilon) {
          break;
        }
        if (iter_delta >= -irt::GRParams::kEpsilon) {
          ++zero_progress_iters;
          if (congested_baseline || zero_progress_iters >= 2) break;
        } else {
          zero_progress_iters = 0;
        }
      }

      // Bounded local neighbor fallback only when no speculative snapshot is active (so
      // un-snapshotted collateral nets never break rollback), targeting only nets touching
      // edges where this batch has unresolved overflow.
      const bool need_neighbors =
          impl_->snapshots.empty() &&
          (congested_baseline ? (cur_batch_ovf_delta > 2.0) : any_dirty_overflow);
      if (need_neighbors) {
        const uint32_t nb_iters =
            congested_baseline ? 1u : std::min<uint32_t>(max_overflow_iters, 6u);
        const size_t max_nb_per_iter = congested_baseline ? 16u : 64u;
        uint32_t nb_zero_progress = 0;

        for (uint32_t iter = 0; iter < nb_iters; ++iter) {
          std::unordered_set<uint64_t> target_edge_keys;
          int32_t tx0 = std::numeric_limits<int32_t>::max();
          int32_t ty0 = std::numeric_limits<int32_t>::max();
          int32_t tx1 = std::numeric_limits<int32_t>::min();
          int32_t ty1 = std::numeric_limits<int32_t>::min();
          auto collectTarget = [&](const irt::GRWireEdgeId& e) {
            if (!grid.hasWireEdge(e)) return;
            const double cur_ovf = grid.getWireEdge(e).getOverflow();
            if (cur_ovf <= irt::GRParams::kEpsilon) return;
            const uint64_t key = irt::grPackCoord(e.x, e.y, e.layer_idx);
            if (congested_baseline) {
              auto it = edge_ovf_before.find(key);
              if (it != edge_ovf_before.end() && cur_ovf <= it->second.second + irt::GRParams::kEpsilon) {
                return;
              }
            }
            if (target_edge_keys.insert(key).second) {
              tx0 = std::min(tx0, e.x);
              ty0 = std::min(ty0, e.y);
              tx1 = std::max(tx1, e.x + 1);
              ty1 = std::max(ty1, e.y + 1);
            }
          };
          for (const auto& [nid, gidx] : routed_gr_indices) {
            (void)nid;
            const auto& gn = gr_nets[gidx];
            gn.visitUsage(grid, gn.get_tree(), collectTarget, collectTarget);
          }
          if (target_edge_keys.empty()) break;

          std::vector<std::pair<NetId, size_t>> nb_ovf;
          nb_ovf.reserve(max_nb_per_iter);
          const size_t n_slots = impl_->net_to_gr_idx.size();
          for (size_t nid = 0; nid < n_slots && nb_ovf.size() < max_nb_per_iter; ++nid) {
            const int32_t gidx = impl_->net_to_gr_idx[nid];
            if (gidx < 0 || static_cast<size_t>(gidx) >= gr_nets.size()) continue;
            if (!design_.isNetAlive(static_cast<NetId>(nid)) ||
                design_.isClockNet(static_cast<NetId>(nid))) {
              continue;
            }
            const auto& gnet = gr_nets[static_cast<size_t>(gidx)];
            if (gnet.isClock()) continue;
            if (!treeOverlapsBBox(gnet.get_tree(), tx0, ty0, tx1, ty1)) continue;
            bool touches_target = false;
            auto probe = [&](const irt::GRWireEdgeId& e) {
              if (!touches_target &&
                  target_edge_keys.contains(irt::grPackCoord(e.x, e.y, e.layer_idx))) {
                touches_target = true;
              }
            };
            gnet.visitUsage(grid, gnet.get_tree(), probe, probe);
            if (touches_target) {
              nb_ovf.emplace_back(static_cast<NetId>(nid), static_cast<size_t>(gidx));
            }
          }
          if (nb_ovf.empty()) break;

          bumpLocalHistory(nb_ovf, 0.5);
          double iter_delta = 0.0;
          for (const auto& [nid, gidx] : nb_ovf) {
            auto& gn = gr_nets[gidx];
            const double before_c = committedTreeOverflowContribution(gn, grid, params, gn.get_tree());
            RTGR.incrementalRerouteNet(gn);
            const double after_c = committedTreeOverflowContribution(gn, grid, params, gn.get_tree());
            iter_delta += (after_c - before_c);
            if (gidx < impl_->orig_gr_net_count) {
              impl_->mutated_gr_indices.insert(static_cast<int32_t>(gidx));
            }
            touched.insert(nid);
          }
          cur_batch_ovf_delta += iter_delta;
          if (congested_baseline ? (cur_batch_ovf_delta <= 2.0)
                                 : (cur_batch_ovf_delta <= irt::GRParams::kEpsilon)) {
            break;
          }
          if (iter_delta >= -irt::GRParams::kEpsilon) {
            ++nb_zero_progress;
            if (congested_baseline || nb_zero_progress >= 2) break;
          } else {
            nb_zero_progress = 0;
          }
        }
      }

      for (const auto& e : history_edges) {
        grid.getWireEdge(e).history_cost = 0.0;
      }
    }
  }

  // 3. Refresh cached RouteTree3D & optionally extract RC directly into TimingView
  std::vector<NetId> sorted_touched(touched.begin(), touched.end());
  std::sort(sorted_touched.begin(), sorted_touched.end());
  last_touched_nets_ = sorted_touched;
  if (touched_nets_out) *touched_nets_out = sorted_touched;

  for (NetId nid : sorted_touched) {
    const int32_t gidx = impl_->net_to_gr_idx[nid];
    const irt::GRNet* gnet =
        (gidx >= 0 && static_cast<size_t>(gidx) < gr_nets.size()) ? &gr_nets[static_cast<size_t>(gidx)] : nullptr;
    if (design_.isNetAlive(nid) && design_.netPins(nid).size() >= 2 &&
        (cfg_.route_clock_nets || !design_.isClockNet(nid))) {
      impl_->cached_trees[nid] = impl_->convertGrTreeToRouteTree3D(design_, nid, gnet);
    } else {
      impl_->cached_trees[nid] = RouteTree3D{nid, {}};
    }
    if (timing_.isAttached()) {
      if (!impl_->cached_trees[nid].valid()) {
        timing_.clearNetParasitics(nid);
      } else if (!skip_timing_rc_extract_) {
        extractNetRcToTiming(nid);
      }
    }
  }
  // Preserve the number of actual reroutes, excluding pin-only refreshes.
  return static_cast<uint32_t>(routed_gr_indices.size());
}

RouteSnapshot IrtIncNativeAdapter::snapshotRoutes(std::span<const NetId> nets) {
  if (exact_egr_) return exact_egr_->snapshotRoutes(nets);
  RouteSnapshot snap;
  snap.snapshot_id = impl_->next_snapshot_id++;
  if (!attached_ || !irt::GlobalRouter::hasInst()) return snap;

  const auto& gr_nets = RTGR.netList();
  std::vector<Impl::SavedGrNet> saved;
  saved.reserve(nets.size());
  snap.saved_trees.reserve(nets.size());
  std::unordered_set<NetId> seen;

  for (NetId nid : nets) {
    if (nid == kInvalidId || !seen.insert(nid).second) continue;
    Impl::SavedGrNet entry;
    entry.net = nid;
    if (nid < impl_->net_to_gr_idx.size()) {
      entry.gr_idx = impl_->net_to_gr_idx[nid];
    }
    if (entry.gr_idx >= 0 && static_cast<size_t>(entry.gr_idx) < gr_nets.size()) {
      const auto& gnet = gr_nets[static_cast<size_t>(entry.gr_idx)];
      entry.had_tree = !gnet.get_tree().wire_list.empty() || !gnet.get_tree().via_list.empty();
      entry.is_clock = gnet.isClock();
      entry.was_gr_mutated = impl_->mutated_gr_indices.contains(entry.gr_idx);
      entry.origin_net = gnet.get_origin_net();
      entry.pins = gnet.get_pin_list();
      entry.tree = gnet.get_tree();
    }
    if (nid < impl_->cached_trees.size()) {
      entry.route_tree_3d = impl_->cached_trees[nid];
      snap.saved_trees.push_back(entry.route_tree_3d);
    } else {
      snap.saved_trees.push_back(RouteTree3D{nid, {}});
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

bool IrtIncNativeAdapter::restoreRoutes(const RouteSnapshot& snapshot,
                                        std::vector<NetId>* touched_nets_out) {
  last_touched_nets_.clear();
  if (touched_nets_out) touched_nets_out->clear();
  if (exact_egr_) return exact_egr_->restoreRoutes(snapshot, touched_nets_out);
  if (!attached_ || !irt::GlobalRouter::hasInst()) return false;
  auto it = impl_->snapshots.find(snapshot.snapshot_id);
  if (it == impl_->snapshots.end()) return false;

  auto& grid = RTGR.gridGraph();
  const auto& params = RTGR.params();
  auto& gr_nets = RTGR.netList();

  // Pass 1: Rip up current trees of all snapshotted nets (reclaiming orphaned synthetic ECO slots)
  for (const auto& entry : it->second) {
    dirty_nets_.erase(entry.net);
    if (entry.net < impl_->net_to_gr_idx.size()) {
      const int32_t cur_idx = impl_->net_to_gr_idx[entry.net];
      if (cur_idx >= 0 && static_cast<size_t>(cur_idx) < gr_nets.size()) {
        auto& gnet = gr_nets[static_cast<size_t>(cur_idx)];
        irt::GRTree cur_tree = gnet.release_tree();
        if (!cur_tree.wire_list.empty() || !cur_tree.via_list.empty()) {
          gnet.ripupUsage(grid, params, cur_tree);
        }
        if (cur_idx != entry.gr_idx && cur_idx >= static_cast<int32_t>(impl_->orig_gr_net_count)) {
          impl_->net_to_gr_idx[entry.net] = -1;
          // Pass ignore_snap_id = 0 so Pass 1 NEVER shrinks gr_nets below any
          // entry.gr_idx that Pass 2 of this same snapshot is about to restore!
          impl_->reclaimEcoGrSlot(cur_idx, gr_nets, grid, /*ignore_snap_id=*/0);
        }
      }
    }
  }

  // Pass 2: Restore exact saved GRPin + GRTree and re-commit onto real GRGridGraph
  std::vector<NetId> restored_nets;
  restored_nets.reserve(it->second.size());
  for (const auto& entry : it->second) {
    impl_->ensureNetSlot(entry.net);
    impl_->net_to_gr_idx[entry.net] = entry.gr_idx;
    if (entry.gr_idx >= 0 && static_cast<size_t>(entry.gr_idx) < gr_nets.size()) {
      auto& gnet = gr_nets[static_cast<size_t>(entry.gr_idx)];
      gnet.initFromPins(entry.origin_net, entry.is_clock, entry.pins, grid);
      if (entry.had_tree) {
        gnet.commitUsage(grid, params, entry.tree);
        gnet.set_tree(entry.tree);
      }
      if (entry.was_gr_mutated) {
        impl_->mutated_gr_indices.insert(entry.gr_idx);
      } else {
        impl_->mutated_gr_indices.erase(entry.gr_idx);
      }
    }
    impl_->cached_trees[entry.net] = entry.route_tree_3d;
    if (design_.isNetAlive(entry.net)) {
      restored_nets.push_back(entry.net);
    }
    if (timing_.isAttached()) {
      if (entry.route_tree_3d.valid() && design_.isNetAlive(entry.net)) {
        if (!skip_timing_rc_extract_) extractNetRcToTiming(entry.net);
      } else {
        timing_.clearNetParasitics(entry.net);
      }
    }
  }
  std::sort(restored_nets.begin(), restored_nets.end());
  restored_nets.erase(std::unique(restored_nets.begin(), restored_nets.end()), restored_nets.end());
  last_touched_nets_ = restored_nets;
  if (touched_nets_out) *touched_nets_out = restored_nets;
  return true;
}

void IrtIncNativeAdapter::releaseSnapshot(const RouteSnapshot& snapshot) {
  if (exact_egr_) {
    exact_egr_->releaseSnapshot(snapshot);
    return;
  }
  if (snapshot.snapshot_id == 0) return;
  impl_->snapshots.erase(snapshot.snapshot_id);
  while (!impl_->snapshot_order.empty() &&
         !impl_->snapshots.contains(impl_->snapshot_order.front())) {
    impl_->snapshot_order.pop_front();
  }
}

uint32_t IrtIncNativeAdapter::activeSnapshotCount() const {
  if (exact_egr_) return exact_egr_->activeSnapshotCount();
  return static_cast<uint32_t>(impl_->snapshots.size());
}

RouteTree3D IrtIncNativeAdapter::netRouteTree(NetId net) const {
  if (exact_egr_) return exact_egr_->netRouteTree(net);
  if (!attached_ || net >= impl_->cached_trees.size()) return RouteTree3D{net, {}};
  return impl_->cached_trees[net];
}

RouteTree3D IrtIncNativeAdapter::trialRouteNet(NetId net) const {
  if (exact_egr_) return exact_egr_->trialRouteNet(net);
  return netRouteTree(net);
}

bool IrtIncNativeAdapter::extractNetRcToTiming(NetId net) {
  if (exact_egr_) return exact_egr_->extractNetRcToTiming(net);
  if (!attached_ || !timing_.isAttached() || !design_.isNetAlive(net)) return false;
  if (net >= impl_->cached_trees.size() || !impl_->cached_trees[net].valid()) {
    timing_.clearNetParasitics(net);
    return false;
  }
  const auto& tree = impl_->cached_trees[net];
  const bool has_split_rc =
      !cfg_.late_layer_rc_override.empty() || !cfg_.early_layer_rc_override.empty();
  if (has_split_rc) {
    const NetRcTree rc_late =
        extractNetRcFromSegments(design_, tree, cfg_.late_layer_rc_override);
    const NetRcTree rc_early = extractNetRcFromSegments(
        design_, tree,
        cfg_.early_layer_rc_override.empty() ? cfg_.late_layer_rc_override
                                             : cfg_.early_layer_rc_override);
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

float IrtIncNativeAdapter::congestionOverflowAt(PointDbu loc) const {
  if (exact_egr_) return exact_egr_->congestionOverflowAt(loc);
  if (!attached_ || !irt::GlobalRouter::hasInst()) return 0.0f;
  const auto& grid = RTGR.gridGraph();
  const auto gc = Impl::toGCellCoord(loc, grid);
  const int32_t gx = gc.get_x();
  const int32_t gy = gc.get_y();
  double ovf = 0.0;
  for (int32_t l = grid.getBottomLayerIdx(); l <= grid.getTopLayerIdx(); ++l) {
    if (grid.isHorizontalLayer(l)) {
      if (gx > 0) ovf += grid.getWireEdge(irt::GRWireEdgeId{gx - 1, gy, l}).getOverflow();
      if (gx + 1 < grid.getXSize()) ovf += grid.getWireEdge(irt::GRWireEdgeId{gx, gy, l}).getOverflow();
    } else {
      if (gy > 0) ovf += grid.getWireEdge(irt::GRWireEdgeId{gx, gy - 1, l}).getOverflow();
      if (gy + 1 < grid.getYSize()) ovf += grid.getWireEdge(irt::GRWireEdgeId{gx, gy, l}).getOverflow();
    }
  }
  return static_cast<float>(ovf);
}

double IrtIncNativeAdapter::totalOverflow() const {
  if (exact_egr_) return exact_egr_->totalOverflow();
  if (!attached_ || !irt::GlobalRouter::hasInst()) return 0.0;
  return RTGR.gridGraph().getTotalOverflow();
}

int64_t IrtIncNativeAdapter::totalWirelengthDbu() const {
  if (exact_egr_) return exact_egr_->totalWirelengthDbu();
  if (!attached_) return 0;
  int64_t wl = 0;
  for (const auto& tree : impl_->cached_trees) {
    if (!tree.valid()) continue;
    for (const auto& seg : tree.segments) {
      wl += std::abs(int64_t(seg.x2) - int64_t(seg.x1)) +
            std::abs(int64_t(seg.y2) - int64_t(seg.y1));
    }
  }
  return wl;
}

uint64_t IrtIncNativeAdapter::edgeDemandChecksum() const {
  if (exact_egr_) return exact_egr_->edgeDemandChecksum();
  if (!attached_ || !irt::GlobalRouter::hasInst()) return 0;
  const auto& grid = RTGR.gridGraph();
  uint64_t h = 14695981039346656037ULL;
  auto mix = [&](uint64_t v) {
    h ^= v;
    h *= 1099511628211ULL;
  };
  for (int32_t l = grid.getBottomLayerIdx(); l <= grid.getTopLayerIdx(); ++l) {
    const auto& em = grid.getEdgeMap(l);
    for (int32_t x = 0; x < em.get_x_size(); ++x) {
      for (int32_t y = 0; y < em.get_y_size(); ++y) {
        mix(static_cast<uint64_t>(std::llround(em[x][y].routing_demand * 1e6)));
      }
    }
  }
  return h;
}

uint32_t IrtIncNativeAdapter::gridSizeX() const {
  if (exact_egr_) return exact_egr_->gridSizeX();
  if (!attached_ || !irt::GlobalRouter::hasInst()) return 0;
  return static_cast<uint32_t>(std::max(0, RTGR.gridGraph().getXSize()));
}

uint32_t IrtIncNativeAdapter::gridSizeY() const {
  if (exact_egr_) return exact_egr_->gridSizeY();
  if (!attached_ || !irt::GlobalRouter::hasInst()) return 0;
  return static_cast<uint32_t>(std::max(0, RTGR.gridGraph().getYSize()));
}

uint32_t IrtIncNativeAdapter::numRoutingLayers() const {
  if (exact_egr_) return exact_egr_->numRoutingLayers();
  if (!attached_ || !irt::GlobalRouter::hasInst()) return 0;
  return static_cast<uint32_t>(std::max(0, RTGR.gridGraph().getLayerNum()));
}

uint32_t IrtIncNativeAdapter::routedNetSlotCount() const {
  if (exact_egr_) return exact_egr_->routedNetSlotCount();
  if (!attached_ || !irt::GlobalRouter::hasInst()) return 0;
  return static_cast<uint32_t>(RTGR.netList().size());
}

}  // namespace ieco

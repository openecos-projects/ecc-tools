// SPDX-License-Identifier: MulanPSL-2.0
#include "ExactEgrAdapter.hpp"

#include <algorithm>
#include <cmath>
#include <deque>
#include <fstream>
#include <iostream>
#include <limits>
#include <memory>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "ExactEgr.hpp"
#include "idm.h"
#include "ieco/design_view.hpp"
#include "ieco/timing_view.hpp"
#include "json.hpp"

namespace ieco {

namespace {

void parseExactEgrConfig(const DesignView& design, const RoutingConfig& cfg,
                         irt::ExactEgrConfig& out) {
  out = irt::ExactEgrConfig{};
  out.route_clock_nets = cfg.route_clock_nets;
  out.respect_routed_wires = false;
  out.max_routable_signal_fanout = static_cast<int32_t>(cfg.max_routable_signal_fanout);

  if (!cfg.rt_config_file.empty()) {
    std::ifstream ifs(cfg.rt_config_file);
    if (ifs.is_open()) {
      nlohmann::json j;
      ifs >> j;
      if (j.contains("RT") && j["RT"].is_object()) {
        const auto& rt = j["RT"];
        auto readStr = [&](const char* k) -> std::string {
          if (!rt.contains(k) || rt[k].is_null()) return "";
          const auto& v = rt[k];
          if (v.is_string()) return v.get<std::string>();
          if (v.is_number_integer()) return std::to_string(v.get<int64_t>());
          return "";
        };
        const std::string bl = readStr("-bottom_routing_layer");
        const std::string tl = readStr("-top_routing_layer");
        const std::string tn = readStr("-thread_number");
        if (!bl.empty()) out.bottom_routing_layer = bl;
        if (!tl.empty()) out.top_routing_layer = tl;
        if (!tn.empty()) out.num_threads = std::max(1, std::stoi(tn));
      }
    }
  }

  for (const auto& [k, v] : cfg.rt_overrides) {
    if (v.empty()) continue;
    if (k == "-bottom_routing_layer") out.bottom_routing_layer = v;
    else if (k == "-top_routing_layer") out.top_routing_layer = v;
    else if (k == "-thread_number") out.num_threads = std::max(1, std::stoi(v));
  }

  // Fallback to numeric layer indices from RoutingConfig when layer names are absent.
  const auto& layers = design.routingLayers();
  const uint32_t nl = static_cast<uint32_t>(layers.size());
  if (out.bottom_routing_layer.empty() && cfg.bottom_layer >= 0 &&
      static_cast<uint32_t>(cfg.bottom_layer) < nl) {
    out.bottom_routing_layer = layers[static_cast<size_t>(cfg.bottom_layer)].name;
  }
  if (out.top_routing_layer.empty() && cfg.top_layer >= 0 &&
      static_cast<uint32_t>(cfg.top_layer) < nl) {
    out.top_routing_layer = layers[static_cast<size_t>(cfg.top_layer)].name;
  }
  // Give initial global routing enough ripup/reroute rounds to eliminate transient hotspots
  // before Post-GR ECO begins (still takes only tens of milliseconds on 70k-net designs).
  out.reroute_rounds = std::max(out.reroute_rounds, 6);
}

bool isMegaFanoutExcludedSignalNet(const DesignView& design, NetId nid,
                                   uint32_t max_routable_signal_fanout) {
  if (max_routable_signal_fanout == 0) return false;
  if (!design.isNetAlive(nid) || design.isClockNet(nid)) return false;
  const auto pins = design.netPins(nid);
  if (pins.size() <= max_routable_signal_fanout) return false;
  uint32_t alive_pins = 0;
  for (PinId pid : pins) {
    if (design.isPinAlive(pid) && ++alive_pins > max_routable_signal_fanout) {
      return true;
    }
  }
  return false;
}

RouteTree3D buildLocalStarTree(const DesignView& design, NetId nid, int32_t layer) {
  RouteTree3D out;
  out.net = nid;
  if (!design.isNetAlive(nid)) return out;
  const auto pins = design.netPins(nid);
  if (pins.size() < 2) return out;
  const PinId drv = design.netDriverPin(nid);
  const PinId root_pin = (drv != kInvalidId) ? drv : pins.front();
  const PointDbu rp = design.pinLocation(root_pin);
  for (PinId sp : pins) {
    if (sp == root_pin || !design.isPinAlive(sp)) continue;
    const PointDbu lp = design.pinLocation(sp);
    if (lp.x != rp.x) out.segments.push_back({rp.x, rp.y, layer, lp.x, rp.y, layer});
    if (lp.y != rp.y) out.segments.push_back({lp.x, rp.y, layer, lp.x, lp.y, layer});
    if (lp.x == rp.x && lp.y == rp.y) {
      out.segments.push_back({rp.x, rp.y, layer, lp.x, lp.y, layer});
    }
  }
  return out;
}

RouteTree3D convertExactEgrRouteDataToTree3D(const DesignView& design, NetId nid,
                                             irt::ExactEgrNetStatus status,
                                             const irt::ExactEgrRouteVertex* vertices,
                                             int32_t num_vertices,
                                             const irt::ExactEgrRouteEdge* edges,
                                             int32_t num_edges,
                                             const std::vector<irt::ExactEgrRoutePin>& pins,
                                             int32_t bottom_active_layer,
                                             int32_t num_all_layers) {
  RouteTree3D out;
  out.net = nid;
  if (!design.isNetAlive(nid)) return out;
  const auto net_pins = design.netPins(nid);
  if (net_pins.size() < 2) return out;

  const int32_t max_l = std::max(0, num_all_layers - 1);
  const int32_t bl = std::clamp(bottom_active_layer, 0, max_l);

  if (status != irt::ExactEgrNetStatus::kRouted || num_vertices <= 0 || num_edges <= 0 ||
      vertices == nullptr || edges == nullptr) {
    return buildLocalStarTree(design, nid, bl);
  }

  out.segments.reserve(static_cast<size_t>(num_edges) + pins.size() * 3);
  for (int32_t i = 0; i < num_edges; ++i) {
    const auto& ed = edges[i];
    if (ed.from < 0 || ed.from >= num_vertices || ed.to < 0 || ed.to >= num_vertices) {
      continue;
    }
    const auto& a = vertices[ed.from];
    const auto& b = vertices[ed.to];
    out.segments.push_back({a.x_dbu, a.y_dbu, static_cast<int32_t>(a.layer),
                            b.x_dbu, b.y_dbu, static_cast<int32_t>(b.layer)});
  }

  // Emit pin access vias and orthogonal stubs anchoring every physical pin to its tree vertex.
  for (const auto& p : pins) {
    if (p.vertex_idx < 0 || p.vertex_idx >= num_vertices) continue;
    const auto& av = vertices[p.vertex_idx];
    const int32_t phys_l = std::clamp<int32_t>(p.physical_layer, 0, max_l);
    const int32_t acc_l = std::clamp<int32_t>(av.layer, 0, max_l);
    const int32_t lo_l = std::min(phys_l, acc_l);
    const int32_t hi_l = std::max(phys_l, acc_l);
    for (int32_t l = lo_l; l < hi_l; ++l) {
      out.segments.push_back({av.x_dbu, av.y_dbu, l, av.x_dbu, av.y_dbu, l + 1});
    }
    if (p.x_dbu != av.x_dbu) {
      out.segments.push_back({p.x_dbu, p.y_dbu, phys_l, av.x_dbu, p.y_dbu, phys_l});
    }
    if (p.y_dbu != av.y_dbu) {
      out.segments.push_back({av.x_dbu, p.y_dbu, phys_l, av.x_dbu, av.y_dbu, phys_l});
    }
  }
  return out;
}

RouteTree3D convertExactEgrRouteToTree3D(const DesignView& design, NetId nid,
                                         const irt::ExactEgrNetRouteView& view,
                                         int32_t bottom_active_layer,
                                         int32_t num_all_layers) {
  return convertExactEgrRouteDataToTree3D(design, nid, view.status, view.vertices,
                                          view.num_vertices, view.edges, view.num_edges,
                                          view.pins, bottom_active_layer, num_all_layers);
}

}  // namespace

struct ExactEgrAdapter::Impl {
  struct SavedEntry {
    NetId net = kInvalidId;
    int32_t egr_id = -1;
    bool had_egr_route = false;
    irt::ExactEgrNetRoute egr_route;
    RouteTree3D route_tree_3d;
  };
  struct SnapshotData {
    int32_t saved_next_egr_id = 0;
    std::vector<SavedEntry> entries;
    // First-write transaction journal for any pre-existing net modified outside `entries`
    // while this snapshot is active (e.g. collateral neighbor nets rerouted by
    // `repairLocalOverflow` or EventBus-triggered dirty nets).
    std::unordered_set<NetId> captured_nets;
    std::vector<SavedEntry> collateral_entries;
    // Pending dirty nets at snapshot entry so rollback preserves any outer transaction's
    // pre-existing invalidations rather than erasing them.
    std::unordered_set<NetId> saved_dirty_nets;
  };

  static constexpr size_t kMaxRetainedSnapshots = 64;

  void recordCollateralPreState(NetId nid, int32_t eid, const irt::ExactEgrNetRoute& pre_route) {
    if (snapshots.empty() || nid == kInvalidId || eid < 0) return;
    for (auto& [sid, sdata] : snapshots) {
      (void)sid;
      if (eid >= sdata.saved_next_egr_id) continue;
      if (!sdata.captured_nets.insert(nid).second) continue;
      SavedEntry ce;
      ce.net = nid;
      ce.egr_id = eid;
      // Preserve pre-existing EGR slot even when status is kExcluded so restoreNetRoutes()
      // subtracts any trial demand routed on this EGR ID before rollback.
      ce.had_egr_route = true;
      ce.egr_route = pre_route;
      if (nid < cached_trees.size()) {
        ce.route_tree_3d = cached_trees[nid];
      }
      sdata.collateral_entries.push_back(std::move(ce));
    }
  }

  std::unique_ptr<irt::ExactEgrSession> session;
  std::vector<int32_t> net_to_egr_id;
  std::unordered_map<int32_t, NetId> egr_id_to_net;
  std::vector<RouteTree3D> cached_trees;
  int32_t next_egr_id = 0;

  uint64_t next_snapshot_id = 1;
  std::unordered_map<uint64_t, SnapshotData> snapshots;
  std::deque<uint64_t> snapshot_order;

  void ensureNetSlot(NetId nid) {
    if (nid >= net_to_egr_id.size()) {
      net_to_egr_id.resize(static_cast<size_t>(nid) + 1, -1);
    }
    if (nid >= cached_trees.size()) {
      cached_trees.resize(static_cast<size_t>(nid) + 1);
    }
  }

  irt::ExactEgrNetUpdate buildNetUpdate(const DesignView& design, NetId nid, int32_t egr_id,
                                        bool route_clock_nets) const {
    irt::ExactEgrNetUpdate upd;
    upd.net_id = egr_id;
    upd.name = std::string(design.netName(nid));
    upd.is_clock = design.isClockNet(nid);
    upd.is_excluded = (!route_clock_nets && upd.is_clock);
    upd.track_demand_units = static_cast<uint8_t>(irt::kExactEgrTrackUnit);

    const auto& ginfo = session->gridInfo();
    const int32_t bot_l = ginfo.bottom_active_layer;
    const int32_t top_l = ginfo.top_active_layer;
    const int32_t max_l = std::max(0, static_cast<int32_t>(ginfo.all_layer_names.size()) - 1);

    const PinId drv = design.netDriverPin(nid);
    const auto pins = design.netPins(nid);
    upd.pins.reserve(pins.size());
    for (PinId pid : pins) {
      if (!design.isPinAlive(pid)) continue;
      const PointDbu loc = design.pinLocation(pid);
      irt::ExactEgrPinSpec ps;
      ps.x_dbu = loc.x;
      ps.y_dbu = loc.y;
      ps.is_driver = (pid == drv);
      ps.is_io_pin = design.pinIsIoPort(pid);
      if (ps.is_io_pin) {
        ps.name = std::string(design.pinName(pid));
      } else {
        const InstId iid = design.pinInst(pid);
        if (iid != kInvalidId) {
          ps.name = std::string(design.instName(iid)) + ":" + std::string(design.pinTermName(pid));
        }
      }
      int32_t best_l = -1;
      const auto shapes = design.pinShapes(pid);
      for (const auto& [lidx, box] : shapes) {
        (void)box;
        const int32_t cl = std::clamp(lidx, 0, max_l);
        if (irt::isBetterPinRoutingLayer(cl, best_l, bot_l, top_l)) {
          best_l = cl;
        }
      }
      ps.physical_layer = static_cast<int8_t>(best_l >= 0 ? best_l : std::clamp(bot_l, 0, max_l));
      upd.pins.push_back(std::move(ps));
    }
    return upd;
  }
};

ExactEgrAdapter::ExactEgrAdapter(DesignView& design, TimingView& timing)
    : design_(design), timing_(timing), impl_(new Impl()) {}

ExactEgrAdapter::~ExactEgrAdapter() {
  detach();
  delete impl_;
}

bool ExactEgrAdapter::attach(const RoutingConfig& cfg) {
  detach();
  cfg_ = cfg;
  if (!design_.isAttached()) return false;

  // Flush pending DesignView edits into iDB before ExactEgr reads iDB.
  design_.flushDirtyToIdb();
  if (auto* idb_design = dmInst->get_idb_design()) {
    idb_design->canonicalizeNetNames();
  }

  irt::ExactEgrConfig ecfg;
  parseExactEgrConfig(design_, cfg, ecfg);

  try {
    impl_->session = irt::ExactEgrSession::fromIdb(ecfg);
  } catch (const std::exception& e) {
    std::cerr << "[iECO-ExactEGR] fromIdb failed: " << e.what() << std::endl;
    impl_->session.reset();
    return false;
  }
  if (!impl_->session) return false;

  irt::ExactEgrBuildOptions build_opts;
  if (cfg_.max_routable_signal_fanout > 0) {
    const uint32_t nn_scan = design_.numNetSlots();
    for (NetId nid = 0; nid < nn_scan; ++nid) {
      if (isMegaFanoutExcludedSignalNet(design_, nid, cfg_.max_routable_signal_fanout)) {
        const std::string_view nname = design_.netName(nid);
        if (!nname.empty()) {
          build_opts.excluded_net_names.emplace_back(nname);
        }
      }
    }
  }
  const irt::ExactEgrSummary summary = impl_->session->buildInitial(build_opts);
  const auto& ginfo = impl_->session->gridInfo();
  // Clean up any residual initial overflow hotspots BEFORE taking the baseline snapshot so
  // subsequent incremental ECO updates don't rip up unrelated unmodified nets to clear old overflow.
  if (impl_->session->totalOverflowTracks() > 0.0) {
    const BoxDbu die = design_.dieBox();
    const irt::ExactEgrBBox full_roi{die.xl, die.yl, die.xh, die.yh};
    for (int iter = 0; iter < 4; ++iter) {
      if (impl_->session->totalOverflowTracks() <= 0.0) break;
      const auto stats = impl_->session->repairLocalOverflow(full_roi, 512);
      if (stats.rerouted_nets == 0 || stats.overflow_after >= stats.overflow_before - 1e-6) {
        break;
      }
    }
  }
  const int32_t num_all_layers = static_cast<int32_t>(ginfo.all_layer_names.size());
  const int32_t bot_active = ginfo.bottom_active_layer;

  // Map ExactEgr net IDs by net name to DesignView NetIds.
  const int32_t num_egr_nets = impl_->session->numNets();
  std::unordered_map<std::string, int32_t> name_to_egr;
  name_to_egr.reserve(static_cast<size_t>(num_egr_nets) * 2 + 16);
  for (int32_t eid = 0; eid < num_egr_nets; ++eid) {
    const auto view = impl_->session->getNetRoute(eid);
    if (!view.name.empty()) {
      name_to_egr[view.name] = eid;
    }
  }

  const uint32_t nn = design_.numNetSlots();
  impl_->net_to_egr_id.assign(nn, -1);
  impl_->egr_id_to_net.clear();
  impl_->egr_id_to_net.reserve(nn * 2 + 16);
  impl_->cached_trees.assign(nn, {});
  impl_->next_egr_id = num_egr_nets;
  impl_->snapshots.clear();
  impl_->snapshot_order.clear();
  dirty_nets_.clear();
  last_touched_nets_.clear();
  skip_timing_rc_extract_ = cfg_.skip_timing_rc_extract;
  attached_ = true;

  for (NetId nid = 0; nid < nn; ++nid) {
    if (!design_.isNetAlive(nid)) continue;
    const bool mega_excluded =
        isMegaFanoutExcludedSignalNet(design_, nid, cfg_.max_routable_signal_fanout);
    auto it = name_to_egr.find(std::string(design_.netName(nid)));
    if (it != name_to_egr.end()) {
      const int32_t eid = it->second;
      impl_->net_to_egr_id[nid] = eid;
      impl_->egr_id_to_net[eid] = nid;
      if (mega_excluded) {
        impl_->cached_trees[nid] = RouteTree3D{nid, {}};
      } else {
        const auto view = impl_->session->getNetRoute(eid);
        impl_->cached_trees[nid] =
            convertExactEgrRouteToTree3D(design_, nid, view, bot_active, num_all_layers);
      }
    } else if (!mega_excluded && design_.netPins(nid).size() >= 2 &&
               (cfg_.route_clock_nets || !design_.isClockNet(nid))) {
      impl_->cached_trees[nid] = buildLocalStarTree(design_, nid, bot_active);
    }
    if (timing_.isAttached() && !skip_timing_rc_extract_ && !mega_excluded &&
        (cfg_.route_clock_nets || !design_.isClockNet(nid))) {
      extractNetRcToTiming(nid);
    }
  }

  std::clog << "[iECO-ExactEGR] Attached ExactEgrSession: grid=" << summary.nx << "x"
            << summary.ny << "x" << summary.num_all_layers
            << " active=[" << summary.bottom_active_layer << ".." << summary.top_active_layer
            << "] nets=" << summary.total_nets << " routed=" << summary.routed_nets
            << " excluded=" << summary.excluded_nets
            << " overflow=" << impl_->session->totalOverflowTracks()
            << " (raw=" << summary.total_overflow_tracks << ")"
            << " init_ms=" << summary.init_ms << " build_ms=" << summary.build_ms
            << " route2d_ms=" << summary.route2d_ms << " layer3d_ms=" << summary.layer3d_ms
            << std::endl;
  return true;
}

bool ExactEgrAdapter::handoffToDetailedRouter(bool run_detailed_route) {
  if (!attached_) return false;
  if (!dirty_nets_.empty()) {
    updateDirtyNets(cfg_.max_overflow_iters);
  }
  if (!run_detailed_route) {
    detach();
    return true;
  }
  if (design_.isAttached()) {
    design_.flushDirtyToIdb();
  }
  detach();
  return true;
}

void ExactEgrAdapter::detach() {
  if (!attached_) return;
  attached_ = false;
  dirty_nets_.clear();
  last_touched_nets_.clear();
  impl_->session.reset();
  impl_->net_to_egr_id.clear();
  impl_->egr_id_to_net.clear();
  impl_->cached_trees.clear();
  impl_->next_egr_id = 0;
  impl_->snapshots.clear();
  impl_->snapshot_order.clear();
}

void ExactEgrAdapter::markDirtyNet(NetId net) {
  if (!attached_ || net == kInvalidId) return;
  if (!design_.isAttached() || cfg_.route_clock_nets || !design_.isClockNet(net)) {
    dirty_nets_.insert(net);
  }
}

uint32_t ExactEgrAdapter::updateDirtyNets(uint32_t max_overflow_iters,
                                          std::vector<NetId>* touched_nets_out) {
  last_touched_nets_.clear();
  if (touched_nets_out) touched_nets_out->clear();
  if (!attached_ || dirty_nets_.empty()) return 0;
  if (!impl_->session || !design_.isAttached()) {
    dirty_nets_.clear();
    return 0;
  }

  std::vector<NetId> work(dirty_nets_.begin(), dirty_nets_.end());
  std::sort(work.begin(), work.end());
  dirty_nets_.clear();

  const auto& ginfo = impl_->session->gridInfo();
  const int32_t num_all_layers = static_cast<int32_t>(ginfo.all_layer_names.size());
  const int32_t bot_active = ginfo.bottom_active_layer;

  std::vector<int32_t> remove_ids;
  std::vector<irt::ExactEgrNetUpdate> upserts;
  std::vector<NetId> removed_nids;
  std::vector<NetId> upserted_nids;
  remove_ids.reserve(work.size());
  upserts.reserve(work.size());

  int32_t roi_xl = std::numeric_limits<int32_t>::max();
  int32_t roi_yl = std::numeric_limits<int32_t>::max();
  int32_t roi_xh = std::numeric_limits<int32_t>::min();
  int32_t roi_yh = std::numeric_limits<int32_t>::min();

  const bool has_active_snapshots = !impl_->snapshots.empty();
  auto journalExistingNetIfNeeded = [&](NetId nid, int32_t old_eid) {
    if (!has_active_snapshots || old_eid < 0) return;
    bool need_export = false;
    for (const auto& [sid, sdata] : impl_->snapshots) {
      (void)sid;
      if (old_eid < sdata.saved_next_egr_id && !sdata.captured_nets.contains(nid)) {
        need_export = true;
        break;
      }
    }
    if (!need_export) return;
    const auto pre_route = impl_->session->exportNetRoute(old_eid);
    impl_->recordCollateralPreState(nid, old_eid, pre_route);
  };

  for (NetId nid : work) {
    impl_->ensureNetSlot(nid);
    const int32_t old_eid = impl_->net_to_egr_id[nid];
    journalExistingNetIfNeeded(nid, old_eid);
    const bool alive = design_.isNetAlive(nid);
    const bool skip_clk = alive && !cfg_.route_clock_nets && design_.isClockNet(nid);
    const bool skip_mega_fanout =
        alive && isMegaFanoutExcludedSignalNet(design_, nid, cfg_.max_routable_signal_fanout);
    if (!alive || skip_clk || skip_mega_fanout || design_.netPins(nid).size() < 2) {
      if (old_eid >= 0) {
        remove_ids.push_back(old_eid);
        impl_->egr_id_to_net.erase(old_eid);
        impl_->net_to_egr_id[nid] = -1;
      }
      impl_->cached_trees[nid] = RouteTree3D{nid, {}};
      removed_nids.push_back(nid);
      continue;
    }

    int32_t eid = old_eid;
    if (eid < 0) {
      eid = impl_->next_egr_id++;
      impl_->net_to_egr_id[nid] = eid;
      impl_->egr_id_to_net[eid] = nid;
    }
    auto upd = impl_->buildNetUpdate(design_, nid, eid, cfg_.route_clock_nets);
    for (const auto& p : upd.pins) {
      roi_xl = std::min(roi_xl, p.x_dbu);
      roi_yl = std::min(roi_yl, p.y_dbu);
      roi_xh = std::max(roi_xh, p.x_dbu);
      roi_yh = std::max(roi_yh, p.y_dbu);
    }
    upserts.push_back(std::move(upd));
    upserted_nids.push_back(nid);
  }

  const uint64_t prev_epoch = impl_->session->currentEpoch();
  const double ovf_before = impl_->session->totalOverflowTracks();
  if (!remove_ids.empty() || !upserts.empty()) {
    impl_->session->applyChanges(remove_ids, upserts, nullptr);
  }

  // Only invoke local overflow repair when this incremental update adds meaningful new
  // overflow (>2.0 tracks on ExactEgr's 0.5-track 2-row grid), and stop as soon as overflow
  // drops back within the soft tolerance so unrelated critical nets are never disturbed.
  constexpr double kSoftOvfSlack = 2.0;
  const double ovf_after = impl_->session->totalOverflowTracks();
  if (max_overflow_iters > 0 && roi_xl <= roi_xh && ovf_after > ovf_before + kSoftOvfSlack) {
    const int32_t pad = std::max(2000, ginfo.row_height * ginfo.gcell_row_mult * 2);
    irt::ExactEgrBBox roi{roi_xl - pad, roi_yl - pad, roi_xh + pad, roi_yh + pad};
    for (uint32_t iter = 0; iter < std::min<uint32_t>(max_overflow_iters, 3u); ++iter) {
      const double ovf = impl_->session->totalOverflowTracks();
      if (ovf <= ovf_before + kSoftOvfSlack) break;
      std::vector<irt::ExactEgrNetRoute> pre_repair_routes;
      const auto stats = impl_->session->repairLocalOverflow(
          roi, 64, has_active_snapshots ? &pre_repair_routes : nullptr);
      if (has_active_snapshots) {
        for (const auto& pre_r : pre_repair_routes) {
          auto mit = impl_->egr_id_to_net.find(pre_r.net_id);
          if (mit != impl_->egr_id_to_net.end()) {
            impl_->recordCollateralPreState(mit->second, pre_r.net_id, pre_r);
          }
        }
      }
      if (stats.rerouted_nets == 0 || stats.overflow_after >= stats.overflow_before - 1e-6) {
        break;
      }
    }
  }

  // Refresh cached 3D trees and push updated RC to TimingView for all nets modified in this step
  // (including any neighbor nets rerouted by repairLocalOverflow) in deterministic NetId order.
  std::vector<NetId> refresh_nids = upserted_nids;
  for (int32_t eid : impl_->session->dirtyNetIds(prev_epoch)) {
    auto it = impl_->egr_id_to_net.find(eid);
    if (it != impl_->egr_id_to_net.end() && design_.isNetAlive(it->second)) {
      refresh_nids.push_back(it->second);
    }
  }
  std::sort(refresh_nids.begin(), refresh_nids.end());
  refresh_nids.erase(std::unique(refresh_nids.begin(), refresh_nids.end()), refresh_nids.end());
  std::vector<NetId> touched_all = refresh_nids;
  for (NetId nid : removed_nids) {
    if (design_.isNetAlive(nid) && (cfg_.route_clock_nets || !design_.isClockNet(nid))) {
      touched_all.push_back(nid);
      if (timing_.isAttached()) {
        timing_.clearNetParasitics(nid);
      }
    } else if (timing_.isAttached() && !design_.isNetAlive(nid)) {
      timing_.clearNetParasitics(nid);
    }
  }
  std::sort(touched_all.begin(), touched_all.end());
  touched_all.erase(std::unique(touched_all.begin(), touched_all.end()), touched_all.end());
  last_touched_nets_ = touched_all;
  if (touched_nets_out) *touched_nets_out = touched_all;

  for (NetId nid : refresh_nids) {
    impl_->ensureNetSlot(nid);
    const int32_t eid = impl_->net_to_egr_id[nid];
    if (eid >= 0) {
      const auto view = impl_->session->getNetRoute(eid);
      impl_->cached_trees[nid] =
          convertExactEgrRouteToTree3D(design_, nid, view, bot_active, num_all_layers);
    } else {
      impl_->cached_trees[nid] = buildLocalStarTree(design_, nid, bot_active);
    }
    if (timing_.isAttached()) {
      if (!impl_->cached_trees[nid].valid()) {
        timing_.clearNetParasitics(nid);
      } else if (!skip_timing_rc_extract_) {
        extractNetRcToTiming(nid);
      }
    }
  }

  return static_cast<uint32_t>(work.size());
}

RouteSnapshot ExactEgrAdapter::snapshotRoutes(std::span<const NetId> nets) {
  RouteSnapshot snap;
  snap.snapshot_id = impl_->next_snapshot_id++;
  if (!attached_ || !impl_->session) return snap;

  Impl::SnapshotData sdata;
  sdata.saved_next_egr_id = impl_->next_egr_id;
  sdata.saved_dirty_nets = dirty_nets_;
  sdata.entries.reserve(nets.size());
  sdata.captured_nets.reserve(nets.size() * 2 + 8);
  snap.saved_trees.reserve(nets.size());

  for (NetId nid : nets) {
    impl_->ensureNetSlot(nid);
    Impl::SavedEntry entry;
    entry.net = nid;
    entry.egr_id = impl_->net_to_egr_id[nid];
    entry.route_tree_3d = impl_->cached_trees[nid];
    if (entry.egr_id >= 0) {
      entry.had_egr_route = true;
      entry.egr_route = impl_->session->exportNetRoute(entry.egr_id);
    }
    snap.saved_trees.push_back(entry.route_tree_3d);
    sdata.captured_nets.insert(nid);
    sdata.entries.push_back(std::move(entry));
  }

  impl_->snapshots[snap.snapshot_id] = std::move(sdata);
  impl_->snapshot_order.push_back(snap.snapshot_id);
  while (impl_->snapshots.size() > Impl::kMaxRetainedSnapshots && !impl_->snapshot_order.empty()) {
    const uint64_t evict = impl_->snapshot_order.front();
    impl_->snapshot_order.pop_front();
    impl_->snapshots.erase(evict);
  }
  return snap;
}

bool ExactEgrAdapter::restoreRoutes(const RouteSnapshot& snapshot,
                                    std::vector<NetId>* touched_nets_out) {
  last_touched_nets_.clear();
  if (touched_nets_out) touched_nets_out->clear();
  if (!attached_ || !impl_->session) return false;
  auto it = impl_->snapshots.find(snapshot.snapshot_id);
  if (it == impl_->snapshots.end()) return false;

  const auto& sdata = it->second;

  // Remove any synthetic ECO nets created after this snapshot.
  std::vector<int32_t> remove_ids;
  std::vector<NetId> restored_nets;
  restored_nets.reserve(sdata.entries.size() + sdata.collateral_entries.size());
  for (int32_t eid = sdata.saved_next_egr_id; eid < impl_->next_egr_id; ++eid) {
    remove_ids.push_back(eid);
    auto mit = impl_->egr_id_to_net.find(eid);
    if (mit != impl_->egr_id_to_net.end()) {
      const NetId nid = mit->second;
      if (nid < impl_->net_to_egr_id.size()) impl_->net_to_egr_id[nid] = -1;
      if (nid < impl_->cached_trees.size()) impl_->cached_trees[nid] = RouteTree3D{nid, {}};
      dirty_nets_.erase(nid);
      if (design_.isNetAlive(nid)) {
        restored_nets.push_back(nid);
        if (timing_.isAttached()) {
          timing_.clearNetParasitics(nid);
        }
      }
      impl_->egr_id_to_net.erase(mit);
    }
  }

  std::vector<irt::ExactEgrNetRoute> restore_routes;
  restore_routes.reserve(sdata.entries.size() + sdata.collateral_entries.size());
  auto applySavedEntry = [&](const Impl::SavedEntry& entry) {
    impl_->ensureNetSlot(entry.net);
    const int32_t cur_eid = impl_->net_to_egr_id[entry.net];
    if (cur_eid >= 0 && cur_eid != entry.egr_id) {
      remove_ids.push_back(cur_eid);
      impl_->egr_id_to_net.erase(cur_eid);
    }
    impl_->net_to_egr_id[entry.net] = entry.egr_id;
    if (entry.egr_id >= 0) {
      impl_->egr_id_to_net[entry.egr_id] = entry.net;
      if (entry.had_egr_route) {
        restore_routes.push_back(entry.egr_route);
      }
    }
    impl_->cached_trees[entry.net] = entry.route_tree_3d;
    if (sdata.saved_dirty_nets.contains(entry.net)) {
      dirty_nets_.insert(entry.net);
    } else {
      dirty_nets_.erase(entry.net);
    }
  };
  for (const auto& entry : sdata.entries) {
    applySavedEntry(entry);
    if (design_.isNetAlive(entry.net)) restored_nets.push_back(entry.net);
  }
  for (const auto& entry : sdata.collateral_entries) {
    applySavedEntry(entry);
    if (design_.isNetAlive(entry.net)) restored_nets.push_back(entry.net);
  }

  if (!impl_->session->restoreNetRoutes(restore_routes, remove_ids)) {
    return false;
  }

  std::sort(restored_nets.begin(), restored_nets.end());
  restored_nets.erase(std::unique(restored_nets.begin(), restored_nets.end()), restored_nets.end());
  last_touched_nets_ = restored_nets;
  if (touched_nets_out) *touched_nets_out = restored_nets;

  // Optionally re-inject exact restored 1D RC into TimingView for explicitly snapshotted
  // and collateral nets when an external RC extractor does not own TimingView parasitics.
  if (timing_.isAttached()) {
    auto restoreEntryRc = [&](const Impl::SavedEntry& entry) {
      if (design_.isNetAlive(entry.net) && entry.route_tree_3d.valid()) {
        if (!skip_timing_rc_extract_) extractNetRcToTiming(entry.net);
      } else if (design_.isNetAlive(entry.net)) {
        timing_.clearNetParasitics(entry.net);
      }
    };
    for (const auto& entry : sdata.entries) {
      restoreEntryRc(entry);
    }
    for (const auto& entry : sdata.collateral_entries) {
      restoreEntryRc(entry);
    }
  }
  return true;
}

void ExactEgrAdapter::releaseSnapshot(const RouteSnapshot& snapshot) {
  if (!attached_ || snapshot.snapshot_id == 0) return;
  impl_->snapshots.erase(snapshot.snapshot_id);
  while (!impl_->snapshot_order.empty() &&
         !impl_->snapshots.contains(impl_->snapshot_order.front())) {
    impl_->snapshot_order.pop_front();
  }
}

uint32_t ExactEgrAdapter::activeSnapshotCount() const {
  return attached_ ? static_cast<uint32_t>(impl_->snapshots.size()) : 0u;
}

RouteTree3D ExactEgrAdapter::netRouteTree(NetId net) const {
  if (!attached_ || net >= impl_->cached_trees.size()) return RouteTree3D{net, {}};
  return impl_->cached_trees[net];
}

RouteTree3D ExactEgrAdapter::trialRouteNet(NetId net) const {
  if (!attached_ || !impl_->session || !design_.isAttached() || !design_.isNetAlive(net)) {
    return RouteTree3D{net, {}};
  }
  if (!cfg_.route_clock_nets && design_.isClockNet(net)) {
    return RouteTree3D{net, {}};
  }
  if (design_.netPins(net).size() < 2) {
    return RouteTree3D{net, {}};
  }
  if (isMegaFanoutExcludedSignalNet(design_, net, cfg_.max_routable_signal_fanout)) {
    return RouteTree3D{net, {}};
  }

  const auto& ginfo = impl_->session->gridInfo();
  const int32_t num_all_layers = static_cast<int32_t>(ginfo.all_layer_names.size());
  const int32_t bot_active = ginfo.bottom_active_layer;

  const int32_t old_eid =
      (net < impl_->net_to_egr_id.size()) ? impl_->net_to_egr_id[net] : -1;
  auto upd = impl_->buildNetUpdate(design_, net, old_eid, cfg_.route_clock_nets);
  if (upd.pins.size() < 2) {
    return RouteTree3D{net, {}};
  }

  std::vector<irt::ExactEgrNetRoute> routes;
  try {
    routes = impl_->session->trialRouteNets({upd});
  } catch (const std::exception&) {
    if (upd.net_id >= 0) {
      upd.net_id = -1;
      try {
        routes = impl_->session->trialRouteNets({upd});
      } catch (const std::exception&) {
        return buildLocalStarTree(design_, net, bot_active);
      }
    } else {
      return buildLocalStarTree(design_, net, bot_active);
    }
  }

  if (routes.empty()) {
    return buildLocalStarTree(design_, net, bot_active);
  }
  const auto& r = routes.front();
  return convertExactEgrRouteDataToTree3D(
      design_, net, r.status, r.vertices.data(), static_cast<int32_t>(r.vertices.size()),
      r.edges.data(), static_cast<int32_t>(r.edges.size()), r.pins, bot_active, num_all_layers);
}

bool ExactEgrAdapter::extractNetRcToTiming(NetId net) {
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

float ExactEgrAdapter::congestionOverflowAt(PointDbu loc) const {
  if (!attached_ || !impl_->session) return 0.0f;
  return impl_->session->cellOverflowAt(loc.x, loc.y);
}

double ExactEgrAdapter::totalOverflow() const {
  if (!attached_ || !impl_->session) return 0.0;
  return impl_->session->totalOverflowTracks();
}

int64_t ExactEgrAdapter::totalWirelengthDbu() const {
  if (!attached_) return 0;
  int64_t wl = 0;
  for (size_t nid = 0; nid < impl_->cached_trees.size(); ++nid) {
    if (!design_.isNetAlive(static_cast<NetId>(nid))) continue;
    const auto& tree = impl_->cached_trees[nid];
    for (const auto& seg : tree.segments) {
      wl += std::abs(int64_t(seg.x2) - int64_t(seg.x1)) +
            std::abs(int64_t(seg.y2) - int64_t(seg.y1));
    }
  }
  return wl;
}

uint64_t ExactEgrAdapter::edgeDemandChecksum() const {
  if (!attached_ || !impl_->session) return 0;
  return impl_->session->usageChecksum();
}

uint32_t ExactEgrAdapter::gridSizeX() const {
  if (!attached_ || !impl_->session) return 0;
  return static_cast<uint32_t>(std::max(0, impl_->session->gridInfo().nx));
}

uint32_t ExactEgrAdapter::gridSizeY() const {
  if (!attached_ || !impl_->session) return 0;
  return static_cast<uint32_t>(std::max(0, impl_->session->gridInfo().ny));
}

uint32_t ExactEgrAdapter::numRoutingLayers() const {
  if (!attached_ || !impl_->session) return 0;
  return static_cast<uint32_t>(impl_->session->gridInfo().all_layer_names.size());
}

uint32_t ExactEgrAdapter::routedNetSlotCount() const {
  return attached_ ? static_cast<uint32_t>(impl_->cached_trees.size()) : 0u;
}

}  // namespace ieco

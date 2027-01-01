// SPDX-License-Identifier: MulanPSL-2.0
#include "IstaIncInternal.hpp"

#include <cstring>

#include "DmpCeffCalculator.hpp"
#include "DmpDelayCalculator.hpp"
#include "EarlyDelayCoverage.hpp"
#include "RcModelBuilder.hpp"
#include "liberty/TimingCheckType.hpp"
#include "sdc/ClockEdges.hpp"

namespace ieco {

using namespace ista_inc_detail;

float IstaIncBackend::getPinInputCap(PinId pid, int m, int r) const {
  if (!design.isPinAlive(pid)) return 0.0f;
  if (design.pinIsIoPort(pid)) {
    return (pid < pin_states.size()) ? pin_states[pid].ext_load_f[m][r] : 0.0f;
  }
  const InstId iid = design.pinInst(pid);
  const MasterId mid = design.instMaster(iid);
  if (mid >= master_models.size() || !master_models[mid].valid) return 0.0f;
  auto pit = master_models[mid].ports.find(std::string(design.pinTermName(pid)));
  if (pit == master_models[mid].ports.end()) return 0.0f;
  return pit->second.cap_f[m][r];
}

void IstaIncBackend::ensureNetRcEvaluated(NetId nid, int /*m*/, int /*r*/, float drv_slew_hint_s) {
  if (!design.isNetAlive(nid) || nid >= net_caches.size()) return;
  auto& nc = net_caches[nid];
  if (!nc.rc_eval_dirty && nc.eval_data) return;
  saveNet(nid);

  const auto npins = design.netPins(nid);
  const PinId drv = design.netDriverPin(nid);

  // Fast invariant hash over (rc_tree pointers, alive sink PinIds & input caps):
  // when a driver cell is resized (or same-cap VT-swapped), its output net's RC tree
  // and sink caps are unchanged — reuse existing eval_data & keep DMP/receiver memos hot!
  uint64_t cap_hash = 14695981039346656037ULL;
  auto mix64 = [&](uint64_t v) {
    cap_hash ^= v;
    cap_hash *= 1099511628211ULL;
  };
  mix64(reinterpret_cast<uintptr_t>(nc.has_rc_tree[0] ? nc.rc_tree[0].get() : nullptr));
  mix64(reinterpret_cast<uintptr_t>(nc.has_rc_tree[1] ? nc.rc_tree[1].get() : nullptr));
  mix64(static_cast<uint64_t>(drv));
  mix64(static_cast<uint64_t>(npins.size()));
  for (PinId pid : npins) {
    if (pid == drv) continue;
    mix64(static_cast<uint64_t>(pid));
    for (int cm = 0; cm < 2; ++cm) {
      for (int cr = 0; cr < 2; ++cr) {
        const float c = getPinInputCap(pid, cm, cr);
        uint32_t bits = 0;
        std::memcpy(&bits, &c, sizeof(bits));
        mix64(static_cast<uint64_t>(bits));
      }
    }
  }
  if (nc.eval_data && nc.eval_data->cap_hash == cap_hash) {
    nc.rc_eval_dirty = false;
    return;
  }

  auto ed = std::make_shared<NetRcEvalData>();
  ed->cap_hash = cap_hash;

  // Reusable flat BFS topology cache so identical trees across cm=0/1 & cr=0/1 only BFS once
  struct BfsTopo {
    const NetRcTree* src_tree = nullptr;
    std::vector<uint32_t> bfs;
    std::vector<int32_t> bfs_parent;
    std::vector<double> res_kohm;
    std::vector<double> wire_cap_pf;
    std::vector<std::pair<size_t, PinId>> sink_nodes;
  };
  BfsTopo cached_topo;

  auto buildBfsTopo = [&](const NetRcTree& tree, BfsTopo& out) {
    if (out.src_tree == &tree) return;
    out.src_tree = &tree;
    const size_t n = tree.node_pins.size();
    out.bfs.clear();
    out.bfs_parent.clear();
    out.res_kohm.clear();
    out.wire_cap_pf.clear();
    out.sink_nodes.clear();
    if (n == 0) return;

    // Flat CSR adjacency (zero per-node heap allocations)
    std::vector<double> base_c(n, 0.0);
    for (size_t i = 0; i < n; ++i) {
      if (i < tree.node_cap_f.size()) base_c[i] += std::max(0.0, tree.node_cap_f[i]);
    }
    std::vector<uint32_t> deg(n, 0);
    for (const auto& seg : tree.segments) {
      if (seg.u >= n || seg.v >= n || seg.u == seg.v) continue;
      const double c_half = 0.5 * std::max(0.0, seg.capacitance_f);
      base_c[seg.u] += c_half;
      base_c[seg.v] += c_half;
      ++deg[seg.u];
      ++deg[seg.v];
    }
    std::vector<uint32_t> off(n + 1, 0);
    for (size_t i = 0; i < n; ++i) off[i + 1] = off[i] + deg[i];
    std::vector<uint32_t> adj_to(off[n]);
    std::vector<double> adj_r(off[n]);
    std::vector<uint32_t> cur = off;
    for (const auto& seg : tree.segments) {
      if (seg.u >= n || seg.v >= n || seg.u == seg.v) continue;
      const double r_ohm = std::max(0.0, seg.resistance_ohm);
      const uint32_t pu = cur[seg.u]++;
      adj_to[pu] = seg.v;
      adj_r[pu] = r_ohm;
      const uint32_t pv = cur[seg.v]++;
      adj_to[pv] = seg.u;
      adj_r[pv] = r_ohm;
    }

    uint32_t root = 0;
    for (size_t i = 0; i < n; ++i) {
      if (tree.node_pins[i] == drv) {
        root = static_cast<uint32_t>(i);
        break;
      }
    }

    std::vector<int32_t> orig_to_bfs(n, -1);
    out.bfs.reserve(n);
    out.bfs_parent.reserve(n);
    out.res_kohm.reserve(n);
    out.wire_cap_pf.reserve(n);

    orig_to_bfs[root] = 0;
    out.bfs.push_back(root);
    out.bfs_parent.push_back(-1);
    out.res_kohm.push_back(0.0);
    out.wire_cap_pf.push_back(base_c[root] * 1e12);

    for (size_t head = 0; head < out.bfs.size(); ++head) {
      const uint32_t u = out.bfs[head];
      for (uint32_t e = off[u]; e < off[u + 1]; ++e) {
        const uint32_t v = adj_to[e];
        if (orig_to_bfs[v] < 0) {
          const size_t bidx = out.bfs.size();
          orig_to_bfs[v] = static_cast<int32_t>(bidx);
          out.bfs.push_back(v);
          out.bfs_parent.push_back(static_cast<int32_t>(head));
          out.res_kohm.push_back(adj_r[e] * 1e-3);  // Ohm -> kOhm (kOhm * pF = ns)
          out.wire_cap_pf.push_back(base_c[v] * 1e12);
          const PinId sp = tree.node_pins[v];
          if (sp != kInvalidId && sp != drv) {
            out.sink_nodes.emplace_back(bidx, sp);
          }
        }
      }
    }
  };

  std::vector<double> cap_pf;
  std::vector<double> prev_cap_pf;
  std::array<std::vector<double>, 4> moment_list;
  std::vector<double> branch_current;

  for (int cm = 0; cm < 2; ++cm) {
    const NetRcTree* tree_ptr =
        (nc.has_rc_tree[cm] && nc.rc_tree[cm] && !nc.rc_tree[cm]->node_pins.empty())
            ? nc.rc_tree[cm].get()
            : nullptr;
    if (tree_ptr) {
      buildBfsTopo(*tree_ptr, cached_topo);
    }

    bool has_prev_cr = false;
    for (int cr = 0; cr < 2; ++cr) {
      nc.has_dmp_pi[cm][cr] = false;

      if (!tree_ptr) {
        double total_cap = 0.0;
        ed->sinks[cm][cr].reserve(npins.size());
        for (PinId pid : npins) {
          if (pid == drv) continue;
          total_cap += static_cast<double>(getPinInputCap(pid, cm, cr));
          SinkRcInfo si;
          si.pin = pid;
          si.elmore_s = 0.0f;
          ed->sinks[cm][cr].push_back(std::move(si));
        }
        if (ed->sinks[cm][cr].size() > 16) {
          std::sort(ed->sinks[cm][cr].begin(), ed->sinks[cm][cr].end(),
                    [](const SinkRcInfo& a, const SinkRcInfo& b) { return a.pin < b.pin; });
        }
        nc.total_cap_f[cm][cr] = static_cast<float>(total_cap);
        nc.ceff_f[cm][cr] = static_cast<float>(total_cap);
        continue;
      }

      const size_t k = cached_topo.bfs.size();
      cap_pf = cached_topo.wire_cap_pf;
      for (const auto& [bidx, sp] : cached_topo.sink_nodes) {
        cap_pf[bidx] += static_cast<double>(getPinInputCap(sp, cm, cr)) * 1e12;
      }

      // If fall pin caps are identical to rise pin caps on the same RC topology, copy directly!
      if (cr == 1 && has_prev_cr && cap_pf.size() == prev_cap_pf.size()) {
        bool identical = true;
        for (size_t i = 0; i < k; ++i) {
          if (std::abs(cap_pf[i] - prev_cap_pf[i]) > 1e-12) {
            identical = false;
            break;
          }
        }
        if (identical) {
          nc.total_cap_f[cm][1] = nc.total_cap_f[cm][0];
          nc.ceff_f[cm][1] = nc.ceff_f[cm][0];
          nc.has_dmp_pi[cm][1] = nc.has_dmp_pi[cm][0];
          ed->dmp_model[cm][1] = ed->dmp_model[cm][0];
          ed->sinks[cm][1] = ed->sinks[cm][0];
          continue;
        }
      }

      double c_tot_pf = 0.0;
      for (double c : cap_pf) c_tot_pf += c;
      nc.total_cap_f[cm][cr] = static_cast<float>(c_tot_pf * 1e-12);

      // 1. Build real iSTA O'Brien-Savarino Pi-model via RcModelBuilder::buildParasiticDmpPiModel
      ista::ParasiticDmpModel dmp_model;
      ista::RcModelBuilder::buildParasiticDmpPiModel(
          dmp_model, cached_topo.bfs_parent, cached_topo.res_kohm, cap_pf);
      nc.has_dmp_pi[cm][cr] = dmp_model.get_is_valid() && dmp_model.get_pi_resistance() > 0.0;

      // Initialize fallback C_eff from Pi-model (refined by DmpCeffCalculator on resistive nets)
      double c_eff_pf = c_tot_pf;
      if (nc.has_dmp_pi[cm][cr]) {
        const double c_near = dmp_model.get_driver_capacitance();
        const double c_far = dmp_model.get_load_capacitance();
        const double tau_ns = dmp_model.get_pi_resistance() * c_far;
        const double tr_ns = std::max<double>(drv_slew_hint_s * 1e9, 0.01);
        if (tau_ns > 1e-9) {
          const double x = tr_ns / tau_ns;
          const double shield = (x > 1e-4) ? (1.0 - (1.0 - std::exp(-x)) / x) : (0.5 * x);
          c_eff_pf = c_near + c_far * std::clamp(shield, 0.05, 1.0);
        }
      }
      nc.ceff_f[cm][cr] = static_cast<float>(c_eff_pf * 1e-12);
      ed->dmp_model[cm][cr] = std::move(dmp_model);

      // 2. Compute 3-moment impulse response & build real iSTA 2-pole ParasiticDmpLoadModel per sink
      for (int mi = 1; mi < 4; ++mi) moment_list[mi].assign(k, 0.0);
      branch_current.assign(k, 0.0);
      for (int mi = 1; mi < 4; ++mi) {
        for (size_t idx = 0; idx < k; ++idx) {
          const double prev = (mi == 1) ? 1.0 : moment_list[mi - 1][idx];
          branch_current[idx] = cap_pf[idx] * prev;
        }
        for (size_t idx = k; idx-- > 1;) {
          branch_current[static_cast<size_t>(cached_topo.bfs_parent[idx])] += branch_current[idx];
        }
        moment_list[mi][0] = 0.0;
        for (size_t idx = 1; idx < k; ++idx) {
          const size_t pidx = static_cast<size_t>(cached_topo.bfs_parent[idx]);
          moment_list[mi][idx] =
              moment_list[mi][pidx] - cached_topo.res_kohm[idx] * branch_current[idx];
        }
      }

      auto& sink_vec = ed->sinks[cm][cr];
      sink_vec.reserve(cached_topo.sink_nodes.size());
      for (const auto& [idx, sp] : cached_topo.sink_nodes) {
        const float elm_s = static_cast<float>(std::max(0.0, -moment_list[1][idx] * 1e-9));
        SinkRcInfo si;
        si.pin = sp;
        si.elmore_s = elm_s;
        if (elm_s > 1e-16f) {
          auto lm = ista::RcModelBuilder::buildParasiticDmpLoadModel(
              moment_list[1][idx], moment_list[2][idx], moment_list[3][idx]);
          if (lm.get_is_valid()) {
            si.load_model = std::move(lm);
          }
        }
        sink_vec.push_back(std::move(si));
      }
      if (sink_vec.size() > 16) {
        std::sort(sink_vec.begin(), sink_vec.end(),
                  [](const SinkRcInfo& a, const SinkRcInfo& b) { return a.pin < b.pin; });
      }
      if (cr == 0) {
        prev_cap_pf = cap_pf;
        has_prev_cr = true;
      }
    }
  }
  nc.eval_data = std::move(ed);
  nc.rc_eval_dirty = false;
}

CellArcPrediction IstaIncBackend::evalCellArcDirect(
    const CellArcModel& cam, float cap_f, float in_slew_s, CornerMode mode, RiseFall out_rf,
    std::optional<RiseFall> forced_in_rf) const {
  CellArcPrediction pred;
  const int m = modeIdx(mode);
  const auto lanes = cam.effectiveLanes(m);
  if (lanes.empty()) return pred;
  const int orf = rfIdx(out_rf);
  float best_d = (mode == CornerMode::kLate) ? kNegInf : kPosInf;
  float best_s = (mode == CornerMode::kLate) ? kNegInf : kPosInf;
  bool found = false;

  for (const auto& lane : lanes) {
    if (!lane.supportsDelay(cam.is_clock_arc[m], forced_in_rf, orf)) continue;
    const float d =
        evalIstaTableSi(lane.delay_tbl[orf], in_slew_s, cap_f, lane.time_scale, lane.cap_scale);
    const float s =
        lane.has_slew[orf]
            ? evalIstaTableSi(lane.slew_tbl[orf], in_slew_s, cap_f, lane.time_scale, lane.cap_scale)
            : in_slew_s;
    if (!std::isfinite(d)) continue;
    if (!found || (mode == CornerMode::kLate ? d > best_d : d < best_d)) {
      best_d = d;
      best_s = std::max(0.0f, s);
      found = true;
    }
  }
  if (found) {
    pred.delay_s = best_d;
    pred.slew_s = best_s;
    pred.valid = true;
  }
  return pred;
}

CellArcPrediction IstaIncBackend::evalCellArcModel(
    const MasterModel& mm, const std::string& in_term, const std::string& out_term, float cap_f,
    float in_slew_s, CornerMode mode, RiseFall out_rf, std::optional<RiseFall> forced_in_rf) const {
  CellArcPrediction best;
  float best_d = (mode == CornerMode::kLate) ? kNegInf : kPosInf;
  for (const auto& cam : mm.arcs) {
    if (cam.in_term != in_term || cam.out_term != out_term) continue;
    const auto p = evalCellArcDirect(cam, cap_f, in_slew_s, mode, out_rf, forced_in_rf);
    if (!p.valid) continue;
    if (!best.valid || (mode == CornerMode::kLate ? p.delay_s > best_d : p.delay_s < best_d)) {
      best = p;
      best_d = p.delay_s;
    }
  }
  return best;
}

IstaIncBackend::DmpArcEvalResult IstaIncBackend::evalCellArcWithDmpDirect(
    const CellArcModel& cam, NetId out_net, float in_slew_s, CornerMode mode, RiseFall out_rf,
    std::optional<RiseFall> forced_in_rf, InstId iid) const {
  DmpArcEvalResult res;
  const int m = modeIdx(mode);
  const auto lanes = cam.effectiveLanes(m);
  if (lanes.empty()) return res;
  const int orf = rfIdx(out_rf);
  const ista::TransType tr = toIstaRf(out_rf);

  const NetTimingCache* nc =
      (out_net != kInvalidId && out_net < net_caches.size()) ? &net_caches[out_net] : nullptr;
  const NetRcEvalData* ed = (nc && nc->eval_data) ? nc->eval_data.get() : nullptr;
  const double in_slew_ns = std::max(0.0, static_cast<double>(in_slew_s) * 1e9);

  // Only invoke iterative 3D Newton DmpCeffCalculator when resistive shielding is non-negligible
  // (tau_pi = R_pi * C_far > 0.1% of slew); tiny-R nets have C_eff == C_total to < 0.05ps.
  bool use_dmp = false;
  if (nc != nullptr && ed != nullptr && nc->has_dmp_pi[m][orf]) {
    const auto& dm = ed->dmp_model[m][orf];
    const double tau_ns = dm.get_pi_resistance() * dm.get_load_capacitance();
    use_dmp = (tau_ns > 1e-3 * std::max(in_slew_ns, 0.01));
  }
  const float fallback_cap_f =
      nc ? (use_dmp ? nc->ceff_f[m][orf] : nc->total_cap_f[m][orf]) : 0.0f;

  float best_d = (mode == CornerMode::kLate) ? kNegInf : kPosInf;
  float best_s = 0.0f;
  float best_ceff = fallback_cap_f;
  const ista::TimingArc* best_arc = nullptr;
  bool found = false;
  bool used_dmp = false;

  for (const auto& lane : lanes) {
    if (lane.raw_arc && !isVariantEnabled(iid, lane.raw_arc->get_when_expression())) continue;
    if (!lane.supportsDelay(cam.is_clock_arc[m], forced_in_rf, orf)) continue;

    float d = kPosInf;
    float s = in_slew_s;
    float ceff = fallback_cap_f;
    bool lane_dmp = false;

    if (use_dmp && lane.raw_arc != nullptr && lane.has_slew[orf]) {
      // Check the pure-function memo on NetRcEvalData first
      bool hit = false;
      for (const auto& slot : ed->dmp_memo[m][orf]) {
        if (slot.arc == lane.raw_arc && std::abs(slot.in_slew_s - in_slew_s) <= 1e-15f) {
          d = slot.delay_s;
          s = slot.slew_s;
          ceff = slot.ceff_f;
          lane_dmp = true;
          hit = true;
          break;
        }
      }
      if (!hit) {
        double gd_ns = 0.0;
        double ds_ns = 0.0;
        double ceff_pf = 0.0;
        ista::DmpCeffCalculator calc;
        if (calc.calculate(*lane.raw_arc, tr, in_slew_ns, ed->dmp_model[m][orf],
                           gd_ns, ds_ns, ceff_pf) &&
            std::isfinite(gd_ns) && std::isfinite(ds_ns) && std::isfinite(ceff_pf) &&
            ds_ns >= 0.0 && ceff_pf >= 0.0) {
          d = static_cast<float>(gd_ns * 1e-9);
          s = static_cast<float>(ds_ns * 1e-9);
          ceff = static_cast<float>(ceff_pf * 1e-12);
          lane_dmp = true;
          // Trial frames share the baseline RC models and their memos.
          if (trial_stack.empty()) {
            uint8_t& next = ed->dmp_memo_next[m][orf];
            ed->dmp_memo[m][orf][next & 7] = {lane.raw_arc, in_slew_s, d, s, ceff};
            next = static_cast<uint8_t>((next + 1) & 7);
          }
        }
      }
    }
    if (!lane_dmp) {
      d = evalIstaTableSi(lane.delay_tbl[orf], in_slew_s, fallback_cap_f,
                          lane.time_scale, lane.cap_scale);
      s = lane.has_slew[orf]
              ? evalIstaTableSi(lane.slew_tbl[orf], in_slew_s, fallback_cap_f,
                                lane.time_scale, lane.cap_scale)
              : in_slew_s;
    }
    if (!std::isfinite(d)) continue;
    if (!found || (mode == CornerMode::kLate ? d > best_d : d < best_d)) {
      best_d = d;
      best_s = std::max(0.0f, s);
      best_ceff = ceff;
      best_arc = lane.raw_arc;
      found = true;
      used_dmp = lane_dmp;
    }
  }
  if (found) {
    res.delay_s = best_d;
    res.slew_s = best_s;
    res.ceff_f = best_ceff;
    res.winning_arc = best_arc;
    res.valid = true;
    res.used_dmp = used_dmp;
  }
  return res;
}

IstaIncBackend::DmpArcEvalResult IstaIncBackend::evalCellArcWithDmp(
    const MasterModel& mm, const std::string& in_term, const std::string& out_term, NetId out_net,
    float in_slew_s, CornerMode mode, RiseFall out_rf,
    std::optional<RiseFall> forced_in_rf, InstId iid) const {
  DmpArcEvalResult best;
  float best_d = (mode == CornerMode::kLate) ? kNegInf : kPosInf;
  for (const auto& cam : mm.arcs) {
    if (cam.in_term != in_term || cam.out_term != out_term) continue;
    const auto r = evalCellArcWithDmpDirect(cam, out_net, in_slew_s, mode, out_rf, forced_in_rf, iid);
    if (!r.valid) continue;
    if (!best.valid || (mode == CornerMode::kLate ? r.delay_s > best_d : r.delay_s < best_d)) {
      best = r;
      best_d = r.delay_s;
    }
  }
  return best;
}

std::pair<float, float> IstaIncBackend::evalWireReceiverResponse(
    NetId nid, PinId sink_pin, int m, int r, float drv_slew_s, const ista::TimingArc* driver_arc) {
  if (nid == kInvalidId || nid >= net_caches.size()) return {0.0f, drv_slew_s};
  const auto& nc = net_caches[nid];
  const auto& ed = nc.eval_data;
  const SinkRcInfo* si = ed ? ed->findSink(m, r, sink_pin) : nullptr;
  const float elm = si ? si->elmore_s : 0.0f;

  // Fast exact path for negligible-R short wires (elm <= 0.1% of driver slew)
  if (elm <= 1e-3f * std::max(drv_slew_s, 1e-12f)) {
    const float sink_slew_s = std::hypot(drv_slew_s, rc_slew_factor * elm);
    return {elm, sink_slew_s};
  }

  // Real iSTA 2-pole DmpDelayCalculator::receiverResponse with pure-function per-sink memo
  const ista::TimingArc* drv_arc = driver_arc ? driver_arc : nc.last_driver_arc[m][r];
  if (nc.has_rc_tree[m] && si != nullptr && drv_arc != nullptr && drv_slew_s >= 0.0f &&
      si->load_model.get_is_valid()) {
    if (si->memo_arc == drv_arc && std::abs(si->memo_drv_slew_s - drv_slew_s) <= 1e-15f) {
      return {si->memo_wire_delay_s, si->memo_sink_slew_s};
    }

    const bool is_fall = (r == 1);
    double thr = normalizeThresholdPct(
        is_fall ? drv_arc->get_output_threshold_pct_fall()
                : drv_arc->get_output_threshold_pct_rise(),
        0.5);
    double lo = normalizeThresholdPct(
        is_fall ? drv_arc->get_slew_lower_threshold_pct_fall()
                : drv_arc->get_slew_lower_threshold_pct_rise(),
        0.2);
    double hi = normalizeThresholdPct(
        is_fall ? drv_arc->get_slew_upper_threshold_pct_fall()
                : drv_arc->get_slew_upper_threshold_pct_rise(),
        0.8);
    double derate = drv_arc->get_slew_derate() > 0.0 ? drv_arc->get_slew_derate() : 1.0;

    if (!design.pinIsIoPort(sink_pin)) {
      const InstId siid = design.pinInst(sink_pin);
      if (siid != kInvalidId && design.isInstAlive(siid)) {
        const MasterId smid = design.instMaster(siid);
        if (smid < master_models.size() && master_models[smid].valid) {
          const auto& smm = master_models[smid];
          thr = is_fall ? smm.in_thr_fall : smm.in_thr_rise;
          lo = is_fall ? smm.slew_lo_fall : smm.slew_lo_rise;
          hi = is_fall ? smm.slew_hi_fall : smm.slew_hi_rise;
          derate = smm.slew_derate;
        }
      }
    }

    double wd_ns = 0.0;
    double ss_ns = 0.0;
    const auto tr = is_fall ? ista::TransType::kFall : ista::TransType::kRise;
    const double drv_slew_ns = std::max(1e-6, static_cast<double>(drv_slew_s) * 1e9);
    if (ista::DmpDelayCalculator::receiverResponse(si->load_model, *drv_arc, tr, drv_slew_ns,
                                                   thr, lo, hi, derate, wd_ns, ss_ns) &&
        std::isfinite(wd_ns) && std::isfinite(ss_ns) && ss_ns >= 0.0) {
      const float wire_delay_s = static_cast<float>(std::max(0.0, wd_ns) * 1e-9);
      const float sink_slew_s = static_cast<float>(ss_ns * 1e-9);
      if (trial_stack.empty()) {
        si->memo_arc = drv_arc;
        si->memo_drv_slew_s = drv_slew_s;
        si->memo_wire_delay_s = wire_delay_s;
        si->memo_sink_slew_s = sink_slew_s;
      }
      return {wire_delay_s, sink_slew_s};
    }
  }

  // Fallback for IO-driven / lumped nets: Elmore + PERI root-sum-square slew
  const float sink_slew_s = std::hypot(drv_slew_s, rc_slew_factor * elm);
  return {elm, sink_slew_s};
}

float IstaIncBackend::evalEndpointCheckSec(
    const MasterModel& mm, const std::string& data_term, bool is_hold, bool is_async_endpoint,
    RiseFall clk_rf, RiseFall data_rf, float clk_slew_s, float data_slew_s, int corner_m,
    std::string_view clock_term, std::optional<ista::TimingCheckType> exact_type,
    std::string_view capture_clock, InstId iid) const {
  if (!max_db) {
    return is_hold ? mm.hold_margin_s : mm.setup_margin_s;
  }

  if (mm.check_arcs[0].empty() && mm.check_arcs[1].empty()) {
    return is_hold ? mm.hold_margin_s : mm.setup_margin_s;
  }

  const ista::TransType clk_tr = toIstaRf(clk_rf);
  const ista::TransType data_tr = toIstaRf(data_rf);
  const double cs_ns = std::max(0.0, static_cast<double>(clk_slew_s) * 1e9);
  const double ds_ns = std::max(0.0, static_cast<double>(data_slew_s) * 1e9);

  ista::EarlyCheckCoverage coverage;
  const uint8_t bit = 1u << rfIdx(data_rf);
  double best_ns = -std::numeric_limits<double>::infinity();
  auto scan_arcs = [&](const std::vector<ista::TimingCheckArc*>& arcs, bool from_min) {
    for (ista::TimingCheckArc* chk : arcs) {
      if (!chk || chk->get_data_port() != data_term || chk->get_clock_trans_type() != clk_tr ||
          (!clock_term.empty() && chk->get_clock_port() != clock_term)) continue;
      const auto ct = chk->get_check_type();
      if ((exact_type || !capture_clock.empty()) && chk->captureClock() != capture_clock) continue;
      bool match = false;
      if (exact_type) {
        match = ct == *exact_type;
      } else if (!is_hold) {
        match = (!is_async_endpoint && (ct == ista::TimingCheckType::kSetup ||
                                        ct == ista::TimingCheckType::kClockGatingSetup)) ||
                (is_async_endpoint && ct == ista::TimingCheckType::kRecovery);
      } else {
        match = (!is_async_endpoint && (ct == ista::TimingCheckType::kHold ||
                                        ct == ista::TimingCheckType::kClockGatingHold)) ||
                (is_async_endpoint && ct == ista::TimingCheckType::kRemoval);
      }
      if (!match) continue;
      if (chk->get_timing_arc_list().empty() && !from_min && !(coverage.covered(*chk, nullptr) & bit))
        best_ns = std::max(best_ns, chk->get_check_time());
      for (auto& variant : chk->get_timing_arc_list()) {
        auto& tables = variant.get_check_table_map();
        if (!ista::hasTimingTable(tables, data_tr) ||
            !isVariantEnabled(iid, variant.get_when_expression())) continue;
        if (from_min) coverage.add(*chk, variant);
        else if (coverage.covered(*chk, &variant) & bit) continue;
        const auto scale = variant.get_time_unit_scale();
        const auto value = tables.at(data_tr).findValue(cs_ns * scale, ds_ns * scale) / scale;
        if (std::isfinite(value)) best_ns = std::max(best_ns, value);
      }
    }
  };
  if (corner_m == 1 && is_hold) scan_arcs(mm.check_arcs[1], true);
  scan_arcs(mm.check_arcs[0], false);
  if (std::isfinite(best_ns)) return static_cast<float>(best_ns * 1e-9);
  return is_hold ? mm.hold_margin_s : mm.setup_margin_s;
}

std::pair<float, float> IstaIncBackend::clockTiming(const ClockEdge& edge, int m, bool capture) const {
  float latency = edge.latency_s, slew = edge.slew_s;
  if (edge.pin < pin_states.size()) {
    if (propagated_clock && edge.pin < clk_nodes.size()) {
      if (!clk_nodes[edge.pin].valid_trans[m][edge.local_rf])
        return {std::numeric_limits<float>::quiet_NaN(), 0.0f};
      const auto& node = clk_nodes[edge.pin];
      const bool late = capture ? m == 1 : m == 0;
      latency = edge.source_s + (late ? node.arr_late : node.arr_early)[m][edge.local_rf];
      slew = node.slew[m][edge.local_rf];
    }
    latency += pin_states[edge.pin].clk_latency_offset_s;
  }
  return {latency, slew};
}

namespace {
// PathChecker::exceptionClockShift counts same-polarity edges, including
// multi-pulse clocks whose adjacent pulses need not be one period apart.
double clockShift(const ista::TimingClock* clock, int64_t index, int steps, bool forward) {
  if (!clock) return 0;
  const int64_t target = index + (forward ? 2LL : -2LL) * steps;
  const int64_t count = clock->edgeCount();
  const auto wrapped = (target % count + count) % count;
  const auto periods = (target - wrapped) / count;
  const double delta = clock->edge(wrapped).time + periods * clock->get_period() - clock->edge(index).time;
  return forward ? delta : -delta;
}

double captureTime(const ista::TimingClock& launch, const ista::TimingClock& capture,
                   double start, size_t index, int m, bool level_sensitive, bool gating_hold) {
  const double end = capture.edge(index).time;
  const double period = capture.get_period();
  if (!gating_hold)
    return start + ista::clockEdgeSeparation(launch.get_period(), period, start, end, analysisAt(m), level_sensitive);
  const auto count = capture.edgeCount();
  const double open = capture.edge((index + count - 1) % count).time - (index ? 0 : period);
  const double next = capture.edge((index + 1) % count).time + ((index + 1) / count) * period;
  const double offset = -ista::clockEdgeSeparation(launch.get_period(), period, start, open, analysisAt(m));
  if (offset >= next - open - period * 1e-10) return kPosInf;
  return start + end - open - offset;
}
}  // namespace

void IstaIncBackend::evalEndpointRequired(PinId ep) {
  auto& ps = pin_states[ep];
  ps.slacks = {};
  const bool output = design.pinIsIoPort(ep);
  const InstId iid = output ? kInvalidId : design.pinInst(ep);
  const auto mid = output ? kInvalidId : design.instMaster(iid);
  const auto* mm = mid < master_models.size() ? &master_models[mid] : nullptr;
  const std::string term(design.pinTermName(ep));
  const auto& sdc = max_db->sdc();
  const bool exceptions = !sdc.get_path_exception_list().empty();
  const auto end = exceptions ? fullPinName(ep) : std::string{};
  const ista::ExceptionMatcher matcher(sdc, max_db->network());
  const auto& bounds = boundaries.at(ep);
  for (int m = 0; m < 2; ++m) {
    for (int r = 0; r < 2; ++r) {
      const auto tr = toIstaRf(rfAt(r));
      for (auto& lane : ps.lanes[m][r]) {
        lane.required_s = openRequired(m);
        lane.endpoint_required_s = openRequired(m);
        const auto& tag = tags.values[lane.tag];
        const auto& from = clocks.values[tag.launch_clk_id];
        const auto start = exceptions ? fullPinName(lane.start_pin) : std::string{};
        const auto* launch = clock_defs[tag.launch_clk_id];
        const double launch_ns = launch ? launch->edge(tag.launch_edge_index).time : 0;
        const auto launch_tr = toIstaRf(tag.launch_edge);
        for (const auto& candidate : bounds.captures[m][r]) {
          const auto& edge = candidate.edge;
          const auto& to = clocks.values[edge.clock];
          const auto cap_tr = toIstaRf(rfAt(edge.index % 2));
          const auto resolved = matcher.resolve(start, from, end, to, analysisAt(m), tr, cap_tr,
                                                exception_states.values[tag.exc_state_id]);
          if (resolved.false_path) continue;
          const auto* cap = clock_defs[edge.clock];
          const bool periodic = launch && cap && launch->get_period() > 0 && cap->get_period() > 0;
          const bool has_margin = candidate.output || candidate.check;
          if (!candidate.fallback && !resolved.path_delay && !(periodic && has_margin)) continue;
          if (candidate.fallback && !m && primary_clk_period_s <= 0) continue;

          const auto [latency, slew] = clockTiming(edge, m, true);
          if (!std::isfinite(latency)) continue;
          double margin = 0;
          if (candidate.output) {
            margin = -candidate.output->get_delay() * 1e-9;
          } else if (candidate.check && mm) {
            const float check = evalEndpointCheckSec(*mm, term, m, candidate.is_async,
                rfAt(edge.local_rf), rfAt(r), slew, lane.slew_s, m, design.pinTermName(edge.pin),
                candidate.check_type, candidate.capture_clock, iid);
            margin = (m ? 1 : -1) * applyDerateFactor(check,
                dataDerateFactor(m, r, ista::DerateDelay::kCheck, iid, mid));
          }
          double required;
          if (resolved.path_delay && resolved.path_delay->get_ignore_clock_latency()) {
            required = lane.launch_time_s + resolved.path_delay->get_delay() * 1e-9 + margin;
          } else {
            if (has_margin) {
              const auto pair = sdc.resolve_clock_uncertainty_value(from, launch_tr, to, cap_tr, analysisAt(m));
              const double uncertainty = pair ? *pair * 1e-9 : edge.uncertainty_s;
              const auto credit = computeClockCpprCredit(lane.launch_clk_pin, lane.launch_clk_rf, edge.pin, edge.local_rf, m);
              margin += latency + (m ? uncertainty - credit : credit - uncertainty);
            }
            if (resolved.path_delay) {
              required = (launch_ns + resolved.path_delay->get_delay()) * 1e-9 + margin;
            } else {
              double capture_ns = m ? 0.0 : primary_clk_period_s * 1e9;
              if (periodic) {
                capture_ns = captureTime(*launch, *cap, launch_ns, edge.index, m,
                    candidate.output && candidate.output->get_level_sensitive(), candidate.gating_hold);
              }
              if (const auto* setup = resolved.setup_multicycle) {
                const bool use_end = setup->get_setup_use_end_clock();
                capture_ns += clockShift(use_end ? cap : launch, use_end ? edge.index : tag.launch_edge_index,
                                         *setup->get_setup_multiplier() - 1, use_end);
              }
              if (const auto* hold = resolved.hold_multicycle) {
                const bool use_end = hold->get_hold_use_end_clock();
                capture_ns -= clockShift(use_end ? cap : launch, use_end ? edge.index : tag.launch_edge_index,
                                         *hold->get_hold_multiplier(), !use_end);
              }
              required = capture_ns * 1e-9 + margin;
            }
          }
          if (!std::isfinite(required)) continue;
          tighten(lane.required_s, required, m);
          tighten(lane.endpoint_required_s, required, m);
          const float slack = m ? lane.arrival_s - float(required) : float(required) - lane.arrival_s;
          auto& summary = ps.slacks;
          summary.global[m] = std::min(summary.global[m], slack);
          if (output || tag.source == LaunchClass::kIo) summary.io[m] = std::min(summary.io[m], slack);
          else if (mm && mm->is_clock_gating) summary.reg2icg[m] = std::min(summary.reg2icg[m], slack);
          else if (mm && mm->is_sequential) summary.reg2reg[m] = std::min(summary.reg2reg[m], slack);
        }
      }
    }
  }
  summarizeRequired(ps);
}

}  // namespace ieco

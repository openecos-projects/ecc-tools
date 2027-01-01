// SPDX-License-Identifier: MulanPSL-2.0
#include "IstaIncInternal.hpp"

#include <queue>

#include "sdc/Sdc.hpp"
#include "sdc/TimingClock.hpp"
#include "sdc/TimingDerates.hpp"

namespace ieco {

using namespace ista_inc_detail;

// ============================================================================
// Clock-Tree LCA & Incremental CPPR (Common Path Pessimism Removal)
// ============================================================================

PinId IstaIncBackend::findClockLca(PinId ck_a, PinId ck_b) const {
  if (ck_a == kInvalidId || ck_b == kInvalidId) return kInvalidId;
  if (ck_a >= clk_nodes.size() || ck_b >= clk_nodes.size()) return kInvalidId;
  if (!clk_nodes[ck_a].valid || !clk_nodes[ck_b].valid) return kInvalidId;

  PinId a = ck_a;
  PinId b = ck_b;
  int guard = 0;
  while (a != b && a != kInvalidId && b != kInvalidId && guard++ < 512) {
    if (clk_nodes[a].depth > clk_nodes[b].depth) {
      a = clk_nodes[a].parent_pin;
    } else if (clk_nodes[b].depth > clk_nodes[a].depth) {
      b = clk_nodes[b].parent_pin;
    } else {
      a = clk_nodes[a].parent_pin;
      b = clk_nodes[b].parent_pin;
    }
  }
  return (a == b) ? a : kInvalidId;
}

float IstaIncBackend::computeClockCpprCredit(PinId launch_ck, PinId capture_ck,
                                               int corner_m, int erf) const {
  if (!propagated_clock) return 0.0f;
  const PinId lca = findClockLca(launch_ck, capture_ck);
  if (lca == kInvalidId || lca >= clk_nodes.size() || !clk_nodes[lca].valid) return 0.0f;
  const auto& nd = clk_nodes[lca];
  const float a_late = nd.arr_late[corner_m][erf];
  const float a_early = nd.arr_early[corner_m][erf];
  if (!std::isfinite(a_late) || !std::isfinite(a_early)) return 0.0f;
  return std::max(0.0f, a_late - a_early);
}

// ============================================================================
// Propagated Clock Tree Analysis (post-CTS, OCV-aware with LCA CPPR)
// ============================================================================

void IstaIncBackend::propagateClockTree() {
  propagated_clock_nets.clear();
  if (!propagated_clock || !design.isAttached()) return;
  ensureSlotCapacities();

  const uint32_t np = design.numPinSlots();
  clk_nodes.assign(np, ClockNodeState{});
  std::queue<PinId> q;
  std::unordered_set<PinId> visited;

  // Read SDC OCV clock derates (identity 1.0 when unconstrained)
  const ista::TimingDerates* derates = max_db ? &max_db->sdc().timingDerates() : nullptr;
  auto clkDerate = [&](bool is_late_path, int rf_i, ista::DerateDelay kind,
                       std::string_view inst_name, const std::string& cell_name,
                       std::string_view net_name) -> double {
    if (!derates || derates->entries().empty()) return 1.0;
    ista::DerateContext ctx{inst_name, cell_name, net_name};
    const auto am = is_late_path ? ista::AnalysisType::kMax : ista::AnalysisType::kMin;
    const auto tr = (rf_i == 0) ? ista::TransType::kRise : ista::TransType::kFall;
    return derates->factor(am, /*clock_path=*/true, tr, kind, ctx);
  };

  // 1. Seed clock root pins from SDC create_clock source objects.
  if (max_db) {
    auto& sdc = max_db->sdc();
    std::unordered_map<std::string, PinId> io_name_to_pin;
    for (PinId pid = 0; pid < np; ++pid) {
      if (!design.isPinAlive(pid) || !design.pinIsIoPort(pid)) continue;
      io_name_to_pin[std::string(design.pinName(pid))] = pid;
    }
    for (auto& [cname, clk] : sdc.get_clock_map()) {
      (void)cname;
      const float per_s = static_cast<float>(clk.get_period() * 1e-9);
      const float s_unc = static_cast<float>(clk.get_setup_uncertainty() * 1e-9);
      const float h_unc = static_cast<float>(clk.get_hold_uncertainty() * 1e-9);
      for (const std::string& src : clk.get_source_objects()) {
        PinId rpin = kInvalidId;
        if (auto it = io_name_to_pin.find(src); it != io_name_to_pin.end()) {
          rpin = it->second;
        } else {
          auto sep = src.find(':');
          if (sep == std::string::npos) sep = src.rfind('/');
          if (sep != std::string::npos) {
            const InstId iid = design.findInst(src.substr(0, sep));
            if (iid != kInvalidId) {
              const std::string tname = src.substr(sep + 1);
              for (PinId p : design.instPins(iid)) {
                if (design.pinTermName(p) == tname) {
                  rpin = p;
                  break;
                }
              }
            }
          }
        }
        if (rpin == kInvalidId || !design.isPinAlive(rpin)) continue;
        auto& cd = clk_nodes[rpin];
        cd.valid = true;
        cd.parent_pin = kInvalidId;
        cd.depth = 0;
        cd.period_s = (per_s > 0.0f) ? per_s : primary_clk_period_s;
        cd.setup_unc_s = s_unc;
        cd.hold_unc_s = h_unc;
        for (int m = 0; m < 2; ++m) {
          for (int r = 0; r < 2; ++r) {
            cd.arr_late[m][r] = 0.0f;
            cd.arr_early[m][r] = 0.0f;
            const auto& transitions = clk.get_transition_map();
            const auto mode = analysisAt(m);
            const auto edge = toIstaRf(rfAt(r));
            cd.slew[m][r] = transitions.contains(mode) && transitions.at(mode).contains(edge)
                                ? static_cast<float>(transitions.at(mode).at(edge) * 1e-9)
                                : default_in_slew_s;
          }
        }
        pin_states[rpin].is_clock = true;
        if (visited.insert(rpin).second) q.push(rpin);
      }
    }
  }

  // Fallback: if no SDC root matched, seed drivers of clock-marked nets.
  if (q.empty()) {
    const uint32_t nn = design.numNetSlots();
    for (NetId nid = 0; nid < nn; ++nid) {
      if (!design.isNetAlive(nid) || !design.isClockNet(nid)) continue;
      const PinId drv = design.netDriverPin(nid);
      if (drv == kInvalidId || !design.isPinAlive(drv)) continue;
      auto& cd = clk_nodes[drv];
      cd.valid = true;
      cd.parent_pin = kInvalidId;
      cd.depth = 0;
      cd.period_s = primary_clk_period_s;
      for (int m = 0; m < 2; ++m) {
        for (int r = 0; r < 2; ++r) {
          cd.arr_late[m][r] = 0.0f;
          cd.arr_early[m][r] = 0.0f;
          cd.slew[m][r] = default_in_slew_s;
        }
      }
      pin_states[drv].is_clock = true;
      if (visited.insert(drv).second) q.push(drv);
    }
  }

  // 2. BFS forward through clock nets and clock buffers/inverters/ICGs.
  while (!q.empty()) {
    const PinId u = q.front();
    q.pop();
    const ClockNodeState ucd = clk_nodes[u];
    const bool u_is_driver =
        design.pinIsIoPort(u) ? (design.pinDir(u) == PinDir::kInput)
                              : (design.pinDir(u) == PinDir::kOutput);

    if (u_is_driver) {
      const NetId nid = design.pinNet(u);
      if (nid == kInvalidId || !design.isNetAlive(nid)) continue;
      propagated_clock_nets.insert(nid);
      ensureNetRcEvaluated(nid, 0, 0);
      const std::string_view nname = design.netName(nid);
      for (PinId sink : design.netPins(nid)) {
        if (sink == u || !design.isPinAlive(sink) || sink >= np) continue;
        auto& scd = clk_nodes[sink];
        if (!scd.valid) {
          scd = ucd;
          scd.parent_pin = u;
          scd.depth = ucd.depth + 1;
          for (int m = 0; m < 2; ++m) {
            for (int r = 0; r < 2; ++r) {
              const auto [wd_s, ss_s] = evalWireReceiverResponse(nid, sink, m, r, ucd.slew[m][r]);
              const double dl = clkDerate(true, r, ista::DerateDelay::kNet, {}, {}, nname);
              const double de = clkDerate(false, r, ista::DerateDelay::kNet, {}, {}, nname);
              scd.arr_late[m][r] = ucd.arr_late[m][r] + static_cast<float>(wd_s * dl);
              scd.arr_early[m][r] = ucd.arr_early[m][r] + static_cast<float>(wd_s * de);
              scd.slew[m][r] = ss_s;
            }
          }
          pin_states[sink].is_clock = true;
          for (int m = 0; m < 2; ++m) {
            for (int r = 0; r < 2; ++r) {
              pin_states[sink].slew[m][r] = scd.slew[m][r];
            }
          }
          if (visited.insert(sink).second) q.push(sink);
        }
      }
    } else if (!design.pinIsIoPort(u)) {
      const InstId iid = design.pinInst(u);
      if (iid == kInvalidId || !design.isInstAlive(iid)) continue;
      const MasterId mid = design.instMaster(iid);
      if (mid >= master_models.size() || !master_models[mid].valid) continue;
      const auto& mm = master_models[mid];
      if (mm.is_sequential && !mm.is_clock_gating) continue;

      const std::string in_term(design.pinTermName(u));
      const std::string_view iname = design.instName(iid);
      const std::string mname(design.masterName(mid));
      for (PinId op : design.instPins(iid)) {
        if (!design.isPinAlive(op) || design.pinDir(op) != PinDir::kOutput || op >= np) continue;
        const std::string out_term(design.pinTermName(op));
        const NetId onet = design.pinNet(op);
        if (onet != kInvalidId && design.isNetAlive(onet)) {
          propagated_clock_nets.insert(onet);
          ensureNetRcEvaluated(onet, 0, 0);
        }
        ClockNodeState ocd;
        ocd.period_s = ucd.period_s;
        ocd.setup_unc_s = ucd.setup_unc_s;
        ocd.hold_unc_s = ucd.hold_unc_s;
        ocd.parent_pin = u;
        ocd.depth = ucd.depth + 1;
        bool any_arc = false;
        for (int m = 0; m < 2; ++m) {
          const CornerMode cm = (m == 0) ? CornerMode::kLate : CornerMode::kEarly;
          for (int orf_i = 0; orf_i < 2; ++orf_i) {
            const RiseFall orf = (orf_i == 0) ? RiseFall::kRise : RiseFall::kFall;
            const double dl = clkDerate(true, orf_i, ista::DerateDelay::kCell, iname, mname, {});
            const double de = clkDerate(false, orf_i, ista::DerateDelay::kCell, iname, mname, {});
            float best_al = kNegInf;
            float best_ae = kPosInf;
            float best_s = default_in_slew_s;
            float win_ceff = 0.0f;
            const ista::TimingArc* win_arc = nullptr;
            bool win_dmp = false;

            for (int irf_i = 0; irf_i < 2; ++irf_i) {
              const RiseFall irf = (irf_i == 0) ? RiseFall::kRise : RiseFall::kFall;
              const auto pred = evalCellArcWithDmp(mm, in_term, out_term, onet, ucd.slew[m][irf_i],
                                                   cm, orf, irf);
              if (!pred.valid) continue;
              const float cand_al = ucd.arr_late[m][irf_i] + static_cast<float>(pred.delay_s * dl);
              const float cand_ae = ucd.arr_early[m][irf_i] + static_cast<float>(pred.delay_s * de);
              if (!std::isfinite(best_al) || cand_al > best_al) {
                best_al = cand_al;
                if (m == 0) {
                  best_s = pred.slew_s;
                  win_ceff = pred.ceff_f;
                  win_arc = pred.winning_arc;
                  win_dmp = pred.used_dmp;
                }
                any_arc = true;
              }
              if (!std::isfinite(best_ae) || cand_ae < best_ae) {
                best_ae = cand_ae;
                if (m == 1) {
                  best_s = pred.slew_s;
                  win_ceff = pred.ceff_f;
                  win_arc = pred.winning_arc;
                  win_dmp = pred.used_dmp;
                }
                any_arc = true;
              }
            }
            ocd.arr_late[m][orf_i] = std::isfinite(best_al) ? best_al : ucd.arr_late[m][orf_i];
            ocd.arr_early[m][orf_i] = std::isfinite(best_ae) ? best_ae : ucd.arr_early[m][orf_i];
            ocd.slew[m][orf_i] = best_s;
            if (onet != kInvalidId && onet < net_caches.size()) {
              if (win_dmp) net_caches[onet].ceff_f[m][orf_i] = win_ceff;
              if (win_arc) net_caches[onet].last_driver_arc[m][orf_i] = win_arc;
            }
          }
        }
        if (any_arc && !clk_nodes[op].valid) {
          ocd.valid = true;
          clk_nodes[op] = ocd;
          pin_states[op].is_clock = true;
          for (int m = 0; m < 2; ++m) {
            for (int r = 0; r < 2; ++r) {
              pin_states[op].slew[m][r] = ocd.slew[m][r];
            }
          }
          if (visited.insert(op).second) q.push(op);
        }
      }
    }
  }

  // Launches and checks sample these live same-corner values in clockTiming().
  for (PinId pin : visited) {
    const auto& node = clk_nodes[pin];
    for (int m = 0; m < 2; ++m)
      for (int r = 0; r < 2; ++r) {
        pin_states[pin].arrival[m][r] = m ? node.arr_early[m][r] : node.arr_late[m][r];
        pin_states[pin].slew[m][r] = node.slew[m][r];
      }
  }
}

// ============================================================================
// Topological Levelization (Kahn's Algorithm on Combinational Graph)
// ============================================================================

void IstaIncBackend::rebuildTopology() {
  ensureSlotCapacities();
  if (has_through_exceptions) rebuildThroughIndex();
  if (propagated_clock) propagateClockTree();
  else propagated_clock_nets.clear();
  topo_order.clear();
  const uint32_t np = design.numPinSlots();
  std::vector<int32_t> indeg(np, 0);
  std::vector<std::vector<PinId>> fwd(np);

  const uint32_t nn = design.numNetSlots();
  for (NetId nid = 0; nid < nn; ++nid) {
    if (!design.isNetAlive(nid) || isClockNetEffective(nid)) continue;
    const PinId drv = design.netDriverPin(nid);
    if (drv == kInvalidId) continue;
    for (PinId lp : design.netPins(nid)) {
      if (lp == drv || !design.isPinAlive(lp)) continue;
      fwd[drv].push_back(lp);
      ++indeg[lp];
    }
  }

  const uint32_t ni = design.numInstSlots();
  for (InstId iid = 0; iid < ni; ++iid) {
    if (!design.isInstAlive(iid)) continue;
    const MasterId mid = design.instMaster(iid);
    if (mid >= master_models.size() || !master_models[mid].valid) continue;
    const auto& mm = master_models[mid];
    if (mm.is_sequential) continue;
    if (mm.is_clock_gating) {
      // Active SDC clock-tree ICGs are propagated by propagateClockTree().
      // For unsynthesized secondary-clock ICGs after CTS (e.g. axi_dmac/eth_top/ddr_sdram_ctrl),
      // add CK->ECK edges so real output slew propagates to downstream /CK sinks for DRV closure!
      if (propagated_clock) {
        const auto ipins = design.instPins(iid);
        for (PinId op : ipins) {
          if (!design.isPinAlive(op) || design.pinDir(op) != PinDir::kOutput) continue;
          const NetId onet = design.pinNet(op);
          if (onet != kInvalidId && isClockNetEffective(onet)) continue;
          const auto out_tn = design.pinTermName(op);
          for (const auto& cam : mm.arcs) {
            if (cam.out_term != out_tn) continue;
            auto pit = mm.ports.find(cam.in_term);
            if (!cam.is_clock_arc && (pit == mm.ports.end() || !pit->second.is_clock)) continue;
            for (PinId ip : ipins) {
              if (design.isPinAlive(ip) && design.pinTermName(ip) == cam.in_term) {
                fwd[ip].push_back(op);
                ++indeg[op];
              }
            }
          }
        }
      }
      continue;
    }
    const auto ipins = design.instPins(iid);
    for (const auto& cam : mm.arcs) {
      if (cam.is_clock_arc) continue;
      PinId in_p = kInvalidId;
      PinId out_p = kInvalidId;
      for (PinId pid : ipins) {
        const auto tn = design.pinTermName(pid);
        if (tn == cam.in_term) in_p = pid;
        if (tn == cam.out_term) out_p = pid;
      }
      if (in_p != kInvalidId && out_p != kInvalidId) {
        fwd[in_p].push_back(out_p);
        ++indeg[out_p];
      }
    }
  }

  std::queue<PinId> q;
  for (PinId pid = 0; pid < np; ++pid) {
    if (!design.isPinAlive(pid)) continue;
    pin_states[pid].level = 0;
    if (indeg[pid] == 0) q.push(pid);
  }
  while (!q.empty()) {
    const PinId u = q.front();
    q.pop();
    topo_order.push_back(u);
    const int32_t next_lvl = pin_states[u].level + 1;
    for (PinId v : fwd[u]) {
      pin_states[v].level = std::max(pin_states[v].level, next_lvl);
      if (--indeg[v] == 0) q.push(v);
    }
  }
  topo_dirty = false;
  topo_order_stale = false;
}

// ============================================================================
// Single-Pin Forward Evaluation (DMP C_eff + 2-Pole Receiver + Launch-Clk Tag)
// ============================================================================

bool IstaIncBackend::evalPinForward(PinId pid) {
  if (!design.isPinAlive(pid) || pid >= pin_states.size()) return false;
  savePin(pid);
  syncPinMasterState(pid);
  auto& ps = pin_states[pid];
  if (propagated_clock && clk_nodes[pid].valid) {
    ps.incoming.clear();
    for (auto& mode : ps.lanes)
      for (auto& lanes : mode) lanes.clear();
    return false;
  }
  const bool io = design.pinIsIoPort(pid);
  const auto nid = design.pinNet(pid);
  const bool driver = io ? design.pinDir(pid) == PinDir::kInput : design.pinDir(pid) == PinDir::kOutput;
  const bool connected = nid < net_caches.size() && design.isNetAlive(nid) && !isClockNetEffective(nid);
  const InstId iid = io ? kInvalidId : design.pinInst(pid);
  const MasterId mid = io ? kInvalidId : design.instMaster(iid);
  const auto* mm = mid < master_models.size() ? &master_models[mid] : nullptr;
  const auto out_term = io ? std::string{} : std::string(design.pinTermName(pid));
  if (connected) {
    if (driver) saveNet(nid);
    ensureNetRcEvaluated(nid, 0, 0);
  }
  ps.incoming.clear();
  bool changed = false;
  auto differs = [](float a, float b) { return a != b && std::abs(a - b) > kConvergeEpsS; };
  Lanes next;
  for (int m = 0; m < 2; ++m) {
    const auto mode = m ? CornerMode::kEarly : CornerMode::kLate;
    for (int r = 0; r < 2; ++r) {
      auto& old = ps.lanes[m][r];
      next.clear();
      const auto rf = rfAt(r);
      const auto derate = dataDerateFactor(m, r, driver ? ista::DerateDelay::kCell : ista::DerateDelay::kNet,
                                           iid, mid, nid);
      float arrival = m ? kPosInf : kNegInf;
      float slew = io && driver ? ps.slew[m][r] : 0;
      const ista::TimingArc* winner = nullptr;
      float ceff = 0;
      auto better = [m](float a, float b) { return m ? a < b : a > b; };
      auto accept = [&](PathLane lane, float cap) {
        if (better(lane.arrival_s, arrival)) {
          arrival = lane.arrival_s;
          slew = lane.slew_s;
          winner = lane.driver_arc;
          ceff = cap;
        }
        for (auto& current : next) {
          if (current.tag != lane.tag) continue;
          if (better(lane.arrival_s, current.arrival_s)) current = lane;
          return;
        }
        next.push_back(lane);
      };
      auto propagate = [&](const PathLane& input, PinId from, int ir, float delay, float out_slew,
                           const ista::TimingArc* arc, float cap) {
        PathLane lane = input;
        lane.pred_pin = from;
        lane.pred_tag = input.tag;
        lane.pred_rf = rfAt(ir);
        lane.tag = advanceTag(input.tag, pid, rf, from);
        const float d = applyDerateFactor(delay, derate);
        lane.arrival_s += d;
        lane.slew_s = out_slew;
        lane.driver_arc = arc;
        ps.incoming.push_back({from, input.tag, lane.tag, int8_t(m), int8_t(ir), int8_t(r), d});
        accept(lane, cap);
      };

      if (ps.is_startpoint) {
        auto it = boundaries.find(pid);
        if (it != boundaries.end()) {
          for (const auto& seed : it->second.launches[m][r]) {
            PathLane lane;
            lane.tag = seed.tag;
            if (has_through_exceptions) {
              if (!io) lane.tag = advanceTag(lane.tag, seed.edge.pin, rfAt(seed.edge.local_rf), kInvalidId);
              lane.tag = advanceTag(lane.tag, pid, rf, io ? kInvalidId : seed.edge.pin);
            }
            lane.start_pin = pid;
            lane.launch_clk_pin = seed.edge.pin;
            const auto [latency, clock_slew] = clockTiming(seed.edge, m, false);
            const auto* clk = clock_defs[seed.edge.clock];
            const double time = clk ? clk->edge(seed.edge.index).time : 0;
            lane.launch_time_s = time * 1e-9 + latency;
            lane.arrival_s = lane.launch_time_s + seed.delay_s;
            lane.slew_s = seed.slew_s;
            float cap = 0;
            if (!io && mm) {
              const auto pred = evalCellArcWithDmp(*mm, std::string(design.pinTermName(seed.edge.pin)),
                                                   out_term, nid, clock_slew, mode, rf, rfAt(seed.edge.local_rf));
              lane.arrival_s += pred.valid ? applyDerateFactor(pred.delay_s, derate) : 0;
              lane.slew_s = pred.valid ? pred.slew_s : clock_slew;
              lane.driver_arc = pred.winning_arc;
              cap = pred.ceff_f;
            }
            accept(lane, cap);
          }
        }
      } else if (driver && mm && (!mm->is_sequential || mm->is_clock_gating)) {
        for (const auto& arc : mm->arcs) {
          if (arc.out_term != out_term) continue;
          if (mm->is_clock_gating) {
            const auto port = mm->ports.find(arc.in_term);
            if (!propagated_clock || (!arc.is_clock_arc && (port == mm->ports.end() || !port->second.is_clock)))
              continue;
          } else if (arc.is_clock_arc) continue;
          const auto from = design.findInstPin(iid, arc.in_term);
          if (from >= pin_states.size()) continue;
          const auto& input = pin_states[from];
          for (int ir = 0; ir < 2; ++ir) {
            if (mm->is_clock_gating || input.lanes[m][ir].empty()) {
              // Unconstrained pins still need electrical slew for DRV checks.
              if (!next.empty()) continue;
              const float in_slew = mm->is_clock_gating ? std::max(input.slew[m][ir], 20e-12f) : input.slew[m][ir];
              const auto pred = evalCellArcWithDmpDirect(arc, nid, in_slew, mode, rf, rfAt(ir));
              if (pred.valid && pred.slew_s >= slew) {
                slew = pred.slew_s;
                winner = pred.winning_arc;
                ceff = pred.ceff_f;
              }
              continue;
            }
            for (const auto& lane : input.lanes[m][ir]) {
              const auto pred = evalCellArcWithDmpDirect(arc, nid, lane.slew_s, mode, rf, rfAt(ir));
              if (pred.valid) propagate(lane, from, ir, pred.delay_s, pred.slew_s, pred.winning_arc, pred.ceff_f);
            }
          }
        }
      } else if (!driver && connected) {
        const auto from = design.netDriverPin(nid);
        if (from < pin_states.size() && from != pid) {
          const auto& input = pin_states[from];
          if (input.lanes[m][r].empty())
            slew = evalWireReceiverResponse(nid, pid, m, r, input.slew[m][r]).second;
          for (const auto& lane : input.lanes[m][r]) {
            const auto [delay, sink_slew] = evalWireReceiverResponse(nid, pid, m, r, lane.slew_s, lane.driver_arc);
            propagate(lane, from, r, delay, sink_slew, lane.driver_arc, 0);
          }
        }
      }
      if (driver && connected) {
        auto& nc = net_caches[nid];
        changed |= winner != nc.last_driver_arc[m][r];
        nc.last_driver_arc[m][r] = winner;
        nc.ceff_f[m][r] = ceff > 0 ? ceff : nc.total_cap_f[m][r];
      }
      changed |= old.size() != next.size() || differs(slew, ps.slew[m][r]);
      for (auto& lane : next) {
        const auto* prev = lookup(old, lane.tag);
        lane.required_s = prev ? prev->required_s : openRequired(m);
        if (!prev || differs(prev->arrival_s, lane.arrival_s) || differs(prev->slew_s, lane.slew_s) ||
            differs(prev->launch_time_s, lane.launch_time_s) || lane.start_pin != prev->start_pin ||
            lane.launch_clk_pin != prev->launch_clk_pin || lane.driver_arc != prev->driver_arc ||
            lane.pred_pin != prev->pred_pin || lane.pred_tag != prev->pred_tag || lane.pred_rf != prev->pred_rf)
          changed = true;
      }
      old.swap(next);
      ps.arrival[m][r] = arrival;
      ps.slew[m][r] = slew;
    }
  }
  return changed;
}

void IstaIncBackend::summarizeRequired(PinState& ps) {
  for (int m = 0; m < 2; ++m) {
    for (int r = 0; r < 2; ++r) {
      ps.required[m][r] = openRequired(m);
      for (const auto& lane : ps.lanes[m][r]) tighten(ps.required[m][r], lane.required_s, m);
    }
  }
}

// Pull from all fanouts, including untouched branches during incremental updates.
bool IstaIncBackend::evalPinRequired(PinId pin) {
  savePin(pin);
  auto& ps = pin_states[pin];
  if (ps.is_endpoint) {
    evalEndpointRequired(pin);
    return true;
  }
  const bool io = design.pinIsIoPort(pin);
  const bool driver = io ? design.pinDir(pin) == PinDir::kInput : design.pinDir(pin) == PinDir::kOutput;
  const auto net = design.pinNet(pin);
  std::vector<PinId> fanouts;
  if (driver) {
    if (net != kInvalidId && !isClockNetEffective(net)) fanouts = design.netPins(net);
  } else if (!io) {
    fanouts = design.instPins(design.pinInst(pin));
    std::erase_if(fanouts, [&](PinId to) { return design.pinDir(to) != PinDir::kOutput; });
  }
  bool changed = false;
  for (int m = 0; m < 2; ++m) {
    for (int r = 0; r < 2; ++r) {
      for (auto& lane : ps.lanes[m][r]) {
        float req = openRequired(m);
        for (PinId to : fanouts) {
          if (to == pin || to >= pin_states.size()) continue;
          const auto& dst = pin_states[to];
          for (const auto& arc : dst.incoming) {
            if (arc.from != pin || arc.mode != m || arc.in_rf != r || arc.from_tag != lane.tag) continue;
            const auto* target = lookup(dst.lanes[m][arc.out_rf], arc.to_tag);
            if (target) tighten(req, target->required_s - arc.delay_s, m);
          }
        }
        changed |= req != lane.required_s && std::abs(req - lane.required_s) > kConvergeEpsS;
        lane.required_s = req;
      }
    }
  }
  summarizeRequired(ps);
  return changed;
}

void IstaIncBackend::runFullPropagation() {
  saveTopology();
  saveDrv();
  if (topo_dirty || topo_order_stale) rebuildTopology();
  else if (propagated_clock) propagateClockTree();
  ensureSlotCapacities();
  for (PinId pid : topo_order) evalPinForward(pid);
  for (auto it = topo_order.rbegin(); it != topo_order.rend(); ++it) evalPinRequired(*it);
  dirty_nets.clear();
  dirty_insts.clear();
  drv_sets_dirty = true;
  recomputeGlobalMetrics();
}

void IstaIncBackend::refreshPinSlewViol(PinId pid) {
  if (!design.isPinAlive(pid) || pid >= pin_states.size()) {
    slew_viol_pins.erase(pid);
    return;
  }
  syncPinMasterState(pid);
  const auto& ps = pin_states[pid];
  const NetId nid = design.pinNet(pid);
  const bool active_clk_pin =
      ps.is_clock && (!propagated_clock || nid == kInvalidId || isClockNetEffective(nid));
  bool viol = false;
  if (!active_clk_pin && std::isfinite(ps.max_slew_s) && ps.max_slew_s > 0.0f) {
    const float worst_slw = std::max(ps.slew[0][0], ps.slew[0][1]);
    viol = (worst_slw > ps.max_slew_s + 1e-15f);
  }
  if (viol) slew_viol_pins.insert(pid);
  else slew_viol_pins.erase(pid);
}

void IstaIncBackend::refreshNetDrvViol(NetId nid) {
  if (!design.isNetAlive(nid)) {
    cap_viol_nets.erase(nid);
    fo_viol_nets.erase(nid);
    return;
  }
  const PinId drv = design.netDriverPin(nid);
  if (drv == kInvalidId || drv >= pin_states.size()) {
    cap_viol_nets.erase(nid);
    fo_viol_nets.erase(nid);
    return;
  }
  bool is_icg_drv = false;
  if (!design.pinIsIoPort(drv)) {
    const InstId di = design.pinInst(drv);
    if (di != kInvalidId && design.isInstAlive(di)) {
      const MasterId dm = design.instMaster(di);
      if (dm < master_models.size() && master_models[dm].is_clock_gating) {
        is_icg_drv = true;
      }
    }
  }
  const bool clk_net = isClockNetEffective(nid);
  if (clk_net && !(propagated_clock && is_icg_drv)) {
    cap_viol_nets.erase(nid);
    fo_viol_nets.erase(nid);
    return;
  }
  syncPinMasterState(drv);
  if (nid < net_caches.size() && net_caches[nid].rc_eval_dirty) {
    ensureNetRcEvaluated(nid, 0, 0);
  }
  const auto& dps = pin_states[drv];
  bool cap_v = false;
  if (std::isfinite(dps.max_cap_f) && dps.max_cap_f > 0.0f && nid < net_caches.size()) {
    const float ncap = std::max(net_caches[nid].total_cap_f[0][0],
                                net_caches[nid].total_cap_f[0][1]);
    cap_v = (ncap > dps.max_cap_f + 1e-18f);
  }
  if (cap_v) cap_viol_nets.insert(nid);
  else cap_viol_nets.erase(nid);

  bool fo_v = false;
  if (!clk_net && std::isfinite(dps.max_fanout) && dps.max_fanout > 0.0f) {
    const auto npins = design.netPins(nid);
    const float fo = static_cast<float>(npins.size() > 0 ? npins.size() - 1 : 0);
    fo_v = (fo > dps.max_fanout + 1e-6f);
  }
  if (fo_v) fo_viol_nets.insert(nid);
  else fo_viol_nets.erase(nid);
}

void IstaIncBackend::rebuildDrvViolSets() {
  saveDrv();
  slew_viol_pins.clear();
  cap_viol_nets.clear();
  fo_viol_nets.clear();
  const uint32_t np = design.numPinSlots();
  for (PinId pid = 0; pid < np; ++pid) {
    if (!design.isPinAlive(pid) || pid >= pin_states.size()) continue;
    syncPinMasterState(pid);
    const auto& ps = pin_states[pid];
    const NetId nid = design.pinNet(pid);
    const bool active_clk_pin =
        ps.is_clock && (!propagated_clock || nid == kInvalidId || isClockNetEffective(nid));
    if (active_clk_pin) continue;
    if (std::isfinite(ps.max_slew_s) && ps.max_slew_s > 0.0f) {
      const float worst_slw = std::max(ps.slew[0][0], ps.slew[0][1]);
      if (worst_slw > ps.max_slew_s + 1e-15f) slew_viol_pins.insert(pid);
    }
  }
  const uint32_t nn = design.numNetSlots();
  for (NetId nid = 0; nid < nn; ++nid) {
    refreshNetDrvViol(nid);
  }
  drv_sets_dirty = false;
}

void IstaIncBackend::recomputeGlobalMetrics() {
  struct Reduction {
    GroupTimingSummary group;
    double setup_tns = 0, hold_tns = 0;
    void add(const float (&slack)[2]) {
      if (std::isfinite(slack[0])) {
        ++group.measured_setup_endpoints;
        group.raw_setup_wns = std::min(group.raw_setup_wns, slack[0]);
        if (slack[0] < 0) {
          ++group.setup_violating_endpoints;
          setup_tns += slack[0];
        }
      }
      if (std::isfinite(slack[1])) {
        ++group.measured_hold_endpoints;
        group.raw_hold_wns = std::min(group.raw_hold_wns, slack[1]);
        if (slack[1] < 0) {
          ++group.hold_violating_endpoints;
          hold_tns += slack[1];
        }
      }
    }
    GroupTimingSummary finish() {
      group.setup_tns = setup_tns;
      group.hold_tns = hold_tns;
      return group;
    }
  };
  Reduction global, reg, icg, io;
  for (PinId ep : endpoints) {
    if (!design.isPinAlive(ep) || ep >= pin_states.size()) continue;
    const auto& slacks = pin_states[ep].slacks;
    global.add(slacks.global);
    reg.add(slacks.reg2reg);
    icg.add(slacks.reg2icg);
    io.add(slacks.io);
  }
  cached_groups = {reg.finish(), icg.finish(), io.finish(), true};
  const auto all = global.finish();
  auto clamp = [](float raw) { return std::isfinite(raw) ? std::min(0.0f, raw) : 0.0f; };
  TimingMetrics m;
  m.setup_wns = clamp(all.raw_setup_wns);
  m.hold_wns = clamp(all.raw_hold_wns);
  m.setup_tns = all.setup_tns;
  m.hold_tns = all.hold_tns;
  if (drv_sets_dirty) {
    rebuildDrvViolSets();
  }
  m.slew_violations = static_cast<uint32_t>(slew_viol_pins.size());
  m.cap_violations = static_cast<uint32_t>(cap_viol_nets.size());
  m.fanout_violations = static_cast<uint32_t>(fo_viol_nets.size());

  cached_metrics = m;
  cached_detail = {};
  cached_detail.metrics = m;
  cached_detail.actual_accuracy = TrialAccuracy::kFullIncremental;
  cached_detail.complete_requireds = true;
  cached_detail.complete_drv = !drv_sets_dirty;
  cached_detail.valid = attached && (endpoints.empty() || all.measured_setup_endpoints > 0);
  cached_detail.raw_setup_wns = all.raw_setup_wns;
  cached_detail.raw_hold_wns = all.raw_hold_wns;
  cached_detail.measured_setup_endpoints = all.measured_setup_endpoints;
  cached_detail.measured_hold_endpoints = all.measured_hold_endpoints;
  cached_detail.raw_reg2reg_setup_wns = cached_groups.reg2reg.raw_setup_wns;
  cached_detail.raw_reg2reg_setup_tns = cached_groups.reg2reg.setup_tns;
  cached_detail.raw_reg2icg_setup_wns = cached_groups.reg2icg.raw_setup_wns;
  cached_detail.raw_reg2icg_setup_tns = cached_groups.reg2icg.setup_tns;
  metrics_dirty = false;
}

void IstaIncBackend::runIncrementalUpdate() {
  if (!attached) return;
  if (max_db->sdc().revision() != sdc_revision) {
    rebuildAll();
    return;
  }
  if (dirty_nets.empty() && dirty_insts.empty() && !topo_dirty) {
    if (metrics_dirty || drv_sets_dirty) recomputeGlobalMetrics();
    return;
  }
  saveDrv();
  if (topo_dirty || dirty_nets.size() > design.aliveNetCount() / 3 + 64) {
    runFullPropagation();
    return;
  }

  ensureSlotCapacities();
  auto cmp = [&](PinId a, PinId b) { return pin_states[a].level > pin_states[b].level; };
  std::priority_queue<PinId, std::vector<PinId>, decltype(cmp)> pq(cmp);
  std::unordered_set<PinId> in_pq;
  std::unordered_set<PinId> touched_pins;

  auto pushPin = [&](PinId pid) {
    if (design.isPinAlive(pid) && pid < pin_states.size() && in_pq.insert(pid).second) {
      pq.push(pid);
    }
  };

  for (NetId nid : dirty_nets) {
    if (!design.isNetAlive(nid)) continue;
    if (isClockNetEffective(nid)) {
      if (propagated_clock) {
        runFullPropagation();
        return;
      }
      continue;
    }
    saveNet(nid);
    if (nid < net_caches.size()) net_caches[nid].rc_eval_dirty = true;
    const PinId drv = design.netDriverPin(nid);
    if (drv != kInvalidId) pushPin(drv);
    for (PinId lp : design.netPins(nid)) pushPin(lp);
  }
  for (InstId iid : dirty_insts) {
    if (!design.isInstAlive(iid)) continue;
    for (PinId pid : design.instPins(iid)) pushPin(pid);
  }

  while (!pq.empty()) {
    const PinId u = pq.top();
    pq.pop();
    in_pq.erase(u);
    touched_pins.insert(u);
    const bool changed = evalPinForward(u);
    if (!changed) continue;

    if (!design.pinIsIoPort(u) && design.pinDir(u) == PinDir::kInput) {
      const InstId iid = design.pinInst(u);
      const MasterId mid = design.instMaster(iid);
      if (mid < master_models.size() && master_models[mid].valid &&
          !master_models[mid].is_sequential) {
        if (!master_models[mid].is_clock_gating) {
          for (PinId op : design.instPins(iid)) {
            if (design.pinDir(op) == PinDir::kOutput) pushPin(op);
          }
        } else if (propagated_clock) {
          for (PinId op : design.instPins(iid)) {
            if (design.pinDir(op) != PinDir::kOutput) continue;
            const NetId onet = design.pinNet(op);
            if (onet == kInvalidId || !isClockNetEffective(onet)) pushPin(op);
          }
        }
      }
    } else {
      const NetId nid = design.pinNet(u);
      if (nid != kInvalidId && design.isNetAlive(nid) && !isClockNetEffective(nid)) {
        for (PinId lp : design.netPins(nid)) {
          if (lp != u) pushPin(lp);
        }
      }
    }
  }

  // Exact reverse-level incremental backward required propagation
  auto rcmp = [&](PinId a, PinId b) { return pin_states[a].level < pin_states[b].level; };
  std::priority_queue<PinId, std::vector<PinId>, decltype(rcmp)> bpq(rcmp);
  std::unordered_set<PinId> in_bpq;
  auto pushBack = [&](PinId pid) {
    if (design.isPinAlive(pid) && pid < pin_states.size() && in_bpq.insert(pid).second) {
      bpq.push(pid);
    }
  };
  for (PinId p : touched_pins) pushBack(p);

  while (!bpq.empty()) {
    const PinId v = bpq.top();
    bpq.pop();
    in_bpq.erase(v);
    if (!design.isPinAlive(v) || v >= pin_states.size()) continue;
    if (!evalPinRequired(v) && !touched_pins.contains(v)) continue;
    const bool io = design.pinIsIoPort(v);
    if (!io && design.pinDir(v) == PinDir::kOutput) {
      if (pin_states[v].is_startpoint) continue;
      for (PinId input : design.instPins(design.pinInst(v)))
        if (design.pinDir(input) == PinDir::kInput) pushBack(input);
    } else if (!io || design.pinDir(v) == PinDir::kOutput) {
      const auto net = design.pinNet(v);
      if (net != kInvalidId && !isClockNetEffective(net)) {
        const auto drv = design.netDriverPin(net);
        if (drv != kInvalidId && drv != v) pushBack(drv);
      }
    }
  }

  // O(|dirty|) incremental DRV tracking matching full-chip scan bit-for-bit
  if (!drv_sets_dirty) {
    std::unordered_set<NetId> drv_touched_nets(dirty_nets.begin(), dirty_nets.end());
    for (PinId pid : touched_pins) {
      refreshPinSlewViol(pid);
      if (design.isPinAlive(pid)) {
        const NetId nid = design.pinNet(pid);
        if (nid != kInvalidId) drv_touched_nets.insert(nid);
      }
    }
    for (NetId nid : drv_touched_nets) {
      refreshNetDrvViol(nid);
    }
  }

  dirty_nets.clear();
  dirty_insts.clear();
  recomputeGlobalMetrics();
}

void IstaIncBackend::rebuildAll() {
  buildMasterModels();
  pullSdcAndAuthoritativeBoundaries();
  topo_dirty = true;
  for (auto& nc : net_caches) nc.rc_eval_dirty = true;
  runFullPropagation();
}

// ============================================================================
// FrozenConeSandbox (TrialScope) — 2-hop Speculative Evaluation + O(dirty) Undo
// ============================================================================

void IstaIncBackend::savePin(PinId pid) {
  for (auto& frame : trial_stack) {
    if (pid < frame.orig_pin_state_size && pid < pin_states.size() &&
        frame.saved_pin_index.try_emplace(pid, frame.saved_states.size()).second)
      frame.saved_states.emplace_back(pid, pin_states[pid]);
  }
}

void IstaIncBackend::saveConnection(PinId pin, NetId original) {
  for (auto& frame : trial_stack) {
    if (pin >= frame.orig_pin_state_size) continue;
    if (std::none_of(frame.saved_pin_nets.begin(), frame.saved_pin_nets.end(),
                     [pin](const auto& row) { return row.first == pin; }))
      frame.saved_pin_nets.emplace_back(pin, original);
  }
}

void IstaIncBackend::saveNet(NetId net) {
  for (auto& frame : trial_stack) {
    if (net < frame.orig_net_cache_size && net < net_caches.size() && frame.saved_net_cache_set.insert(net).second)
      frame.saved_net_caches.emplace_back(net, net_caches[net]);
  }
}

void IstaIncBackend::saveDrv() {
  for (auto& frame : trial_stack) {
    if (frame.saved_drv) continue;
    frame.saved_drv = true;
    frame.slew = slew_viol_pins;
    frame.cap = cap_viol_nets;
    frame.fanout = fo_viol_nets;
  }
}

void IstaIncBackend::saveTopology() {
  if (trial_stack.empty()) return;
  for (auto& frame : trial_stack) {
    if (frame.saved_topology) continue;
    frame.saved_topology = true;
    frame.topo_order = topo_order;
    frame.clocks = clk_nodes;
    frame.clock_nets = propagated_clock_nets;
  }
  // Levelization and clock propagation may write any existing pin or net.
  for (PinId p = 0; p < pin_states.size(); ++p) savePin(p);
  if (propagated_clock)
    for (NetId n = 0; n < net_caches.size(); ++n) saveNet(n);
}

uint64_t IstaIncBackend::beginTrialScopeImpl(std::span<const InstId> seed_insts) {
  if (!attached) return 0;
  runIncrementalUpdate();
  ensureSlotCapacities();

  TrialSandboxFrame frame;
  frame.scope_id = next_scope_id++;
  frame.orig_pin_state_size = pin_states.size();
  frame.orig_net_cache_size = net_caches.size();
  frame.orig_tags = tags.values.size();
  frame.orig_states = exception_states.values.size();
  frame.saved_propagated = propagated_clock;
  frame.saved_metrics = cached_metrics;
  frame.saved_detail = cached_detail;
  frame.saved_groups = cached_groups;
  frame.saved_order_stale = topo_order_stale;
  frame.saved_drv_dirty = drv_sets_dirty;
  frame.saved_topo_dirty = topo_dirty;

  std::unordered_set<InstId> visited_insts;
  std::unordered_set<NetId> touched_nets;
  std::queue<std::pair<InstId, int>> q;
  for (InstId iid : seed_insts) {
    if (design.isInstAlive(iid) && visited_insts.insert(iid).second) {
      q.emplace(iid, 0);
    }
  }

  while (!q.empty()) {
    const auto [iid, depth] = q.front();
    q.pop();
    for (PinId pid : design.instPins(iid)) {
      if (frame.cone_set.insert(pid).second) frame.cone_pins.push_back(pid);
      const NetId nid = design.pinNet(pid);
      if (nid == kInvalidId || !design.isNetAlive(nid) || isClockNetEffective(nid)) continue;
      touched_nets.insert(nid);
      if (design.pinDir(pid) == PinDir::kOutput) {
        for (PinId lp : design.netPins(nid)) {
          if (lp == pid) continue;
          if (frame.cone_set.insert(lp).second) frame.cone_pins.push_back(lp);
          const InstId dst_i = design.pinInst(lp);
          if (dst_i != kInvalidId && depth < 2 && !design.isInstSequential(dst_i)) {
            if (visited_insts.insert(dst_i).second) q.emplace(dst_i, depth + 1);
          } else {
            if (frame.boundary_set.insert(lp).second) frame.boundary_pins.push_back(lp);
          }
        }
      } else {
        const PinId drv = design.netDriverPin(nid);
        if (drv != kInvalidId && frame.cone_set.insert(drv).second) {
          frame.cone_pins.push_back(drv);
        }
      }
    }
  }

  for (PinId pid : frame.cone_pins) {
    if (pid < pin_states.size() && pin_states[pid].is_endpoint) {
      if (frame.boundary_set.insert(pid).second) frame.boundary_pins.push_back(pid);
    }
    if (design.pinDir(pid) == PinDir::kOutput) {
      const NetId nid = design.pinNet(pid);
      if (nid != kInvalidId) {
        for (PinId lp : design.netPins(nid)) {
          if (lp != pid && !frame.cone_set.contains(lp)) {
            if (frame.boundary_set.insert(pid).second) frame.boundary_pins.push_back(pid);
            break;
          }
        }
      }
    }
  }

  std::sort(frame.cone_pins.begin(), frame.cone_pins.end(), [&](PinId a, PinId b) {
    return pin_states[a].level < pin_states[b].level;
  });

  frame.saved_states.reserve(frame.cone_pins.size() + frame.boundary_pins.size());
  frame.saved_pin_nets.reserve(frame.cone_pins.size() + frame.boundary_pins.size());
  frame.saved_pin_index.reserve((frame.cone_pins.size() + frame.boundary_pins.size()) * 2 + 4);
  for (PinId pid : frame.cone_pins) {
    if (frame.saved_pin_index.try_emplace(pid, frame.saved_states.size()).second) {
      frame.saved_states.emplace_back(pid, pin_states[pid]);
      frame.saved_pin_nets.emplace_back(pid, design.isPinAlive(pid) ? design.pinNet(pid) : kInvalidId);
    }
  }
  for (PinId pid : frame.boundary_pins) {
    if (frame.saved_pin_index.try_emplace(pid, frame.saved_states.size()).second) {
      frame.saved_states.emplace_back(pid, pin_states[pid]);
      frame.saved_pin_nets.emplace_back(
          pid, design.isPinAlive(pid) ? design.pinNet(pid) : kInvalidId);
    }
  }
  frame.saved_insts.reserve(visited_insts.size());
  frame.saved_inst_set.reserve(visited_insts.size() * 2 + 4);
  for (InstId iid : visited_insts) {
    if (design.isInstAlive(iid) && frame.saved_inst_set.insert(iid).second) {
      frame.saved_insts.push_back(
          SavedInstSnapshot{iid, design.instMaster(iid), design.instLocation(iid)});
    }
  }
  frame.saved_net_caches.reserve(touched_nets.size());
  frame.saved_net_cache_set.reserve(touched_nets.size() * 2 + 4);
  for (NetId nid : touched_nets) {
    if (nid < net_caches.size() && frame.saved_net_cache_set.insert(nid).second) {
      frame.saved_net_caches.emplace_back(nid, net_caches[nid]);
    }
  }

  const uint64_t sid = frame.scope_id;
  trial_stack.push_back(std::move(frame));
  return sid;
}

TimingMetrics IstaIncBackend::evaluateTrialScopeImpl(uint64_t scope_id) {
  if (!attached || trial_stack.empty() || trial_stack.back().scope_id != scope_id) {
    return cached_metrics;
  }
  auto& frame = trial_stack.back();
  ensureSlotCapacities();

  // Dynamically absorb any extra nets/pins dirtied after beginTrialScope (e.g., Abacus-shoved
  // neighbor cells whose wire RC changed during the trial!) so their timing/slew regressions are
  // accurately priced in proj.setup_wns / proj.hold_wns instead of leaking invisibly on commit!
  auto absorbExtraPin = [&](PinId pid, bool mark_boundary) {
    if (!design.isPinAlive(pid) || pid >= pin_states.size()) return;
    if (pid < frame.orig_pin_state_size &&
        frame.saved_pin_index.try_emplace(pid, frame.saved_states.size()).second) {
      frame.saved_states.emplace_back(pid, pin_states[pid]);
      frame.saved_pin_nets.emplace_back(pid, design.pinNet(pid));
    }
    if (frame.cone_set.insert(pid).second) {
      frame.cone_pins.push_back(pid);
    }
    if ((mark_boundary || pin_states[pid].is_endpoint) && frame.boundary_set.insert(pid).second) {
      frame.boundary_pins.push_back(pid);
    }
  };
  bool added_extra = false;
  for (NetId nid : dirty_nets) {
    saveNet(nid);
    if (nid < net_caches.size()) net_caches[nid].rc_eval_dirty = true;
    if (!design.isNetAlive(nid) || isClockNetEffective(nid)) continue;
    const PinId drv = design.netDriverPin(nid);
    if (drv != kInvalidId && !frame.cone_set.contains(drv)) {
      absorbExtraPin(drv, /*mark_boundary=*/true);
      added_extra = true;
    }
    for (PinId lp : design.netPins(nid)) {
      if (lp == drv || !design.isPinAlive(lp)) continue;
      if (!frame.cone_set.contains(lp)) {
        absorbExtraPin(lp, /*mark_boundary=*/true);
        added_extra = true;
      }
      if (!design.pinIsIoPort(lp) && design.pinDir(lp) == PinDir::kInput) {
        const InstId dst_i = design.pinInst(lp);
        if (dst_i != kInvalidId && design.isInstAlive(dst_i) && !design.isInstSequential(dst_i)) {
          for (PinId op : design.instPins(dst_i)) {
            if (design.pinDir(op) == PinDir::kOutput && !frame.cone_set.contains(op)) {
              absorbExtraPin(op, /*mark_boundary=*/true);
              added_extra = true;
            }
          }
        }
      }
    }
  }
  if (added_extra) {
    std::sort(frame.cone_pins.begin(), frame.cone_pins.end(), [&](PinId a, PinId b) {
      return pin_states[a].level < pin_states[b].level;
    });
  }

  std::vector<PinId> eval_pins = frame.cone_pins;
  size_t new_pin_cnt = 0;
  for (PinId pid = static_cast<PinId>(frame.orig_pin_state_size);
       pid < design.numPinSlots(); ++pid) {
    if (design.isPinAlive(pid)) {
      eval_pins.push_back(pid);
      ++new_pin_cnt;
    }
  }

  const int max_passes = static_cast<int>(std::min<size_t>(64, std::max<size_t>(6, 2 * new_pin_cnt + 4)));
  for (int pass = 0; pass < max_passes; ++pass) {
    bool any_changed = false;
    for (PinId pid : eval_pins) {
      if (evalPinForward(pid)) any_changed = true;
    }
    if (!any_changed) break;
  }

  TimingMetrics proj = frame.saved_metrics;
  for (PinId bp : frame.boundary_pins) {
    if (!design.isPinAlive(bp) || bp >= pin_states.size()) continue;
    const auto& ps = pin_states[bp];
    const auto saved = frame.saved_pin_index.find(bp);
    if (ps.is_endpoint) evalEndpointRequired(bp);
    for (int m = 0; m < 2; ++m) {
      for (int r = 0; r < 2; ++r) {
        for (const auto& lane : ps.lanes[m][r]) {
          const auto* baseline = saved == frame.saved_pin_index.end() ? nullptr :
              lookup(frame.saved_states[saved->second].second.lanes[m][r], lane.tag);
          if (!baseline) {
            frame.requires_full = true;
            return proj;
          }
          const float required = ps.is_endpoint ? lane.required_s : baseline->required_s;
          if (m) proj.hold_wns = std::min(proj.hold_wns, lane.arrival_s - required);
          else proj.setup_wns = std::min(proj.setup_wns, required - lane.arrival_s);
        }
      }
    }
  }
  return proj;
}

TrialTimingResult IstaIncBackend::evaluateTrialScopeDetailed(uint64_t scope_id, TrialAccuracy accuracy) {
  TrialTimingResult result;
  result.metrics = cached_metrics;
  if (!attached || trial_stack.empty() || trial_stack.back().scope_id != scope_id) return result;
  auto& frame = trial_stack.back();
  // Callers may suppress EventBus callbacks while editing a seed.
  for (const auto& snap : frame.saved_insts) {
    if (!design.isInstAlive(snap.inst)) {
      topo_dirty = true;
      continue;
    }
    const auto loc = design.instLocation(snap.inst);
    if (snap.master == design.instMaster(snap.inst) && snap.loc.x == loc.x && snap.loc.y == loc.y) continue;
    dirty_insts.insert(snap.inst);
    for (PinId pin : design.instPins(snap.inst)) {
      const auto net = design.pinNet(pin);
      if (net != kInvalidId && (!isClockNetEffective(net) || design.pinDir(pin) == PinDir::kOutput))
        dirty_nets.insert(net);
    }
  }
  for (const auto& [pin, net] : frame.saved_pin_nets) {
    if (!design.isPinAlive(pin) || design.pinNet(pin) != net) {
      topo_dirty = true;
      through_cache.clear();
      if (net != kInvalidId) markDirtyNet(net);
      if (design.isPinAlive(pin) && design.pinNet(pin) != kInvalidId) markDirtyNet(design.pinNet(pin));
    }
  }
  if (design.numPinSlots() != frame.orig_pin_state_size || design.numNetSlots() != frame.orig_net_cache_size)
    topo_dirty = true;
  if (accuracy == TrialAccuracy::kLocalProjection && !frame.requires_full) {
    frame.used_local_eval = true;
    cached_metrics = evaluateTrialScopeImpl(scope_id);
    if (!frame.requires_full) {
      last_trial_accuracy = TrialAccuracy::kLocalProjection;
      ++trial_eval_stats.local_trials;
      return globalMetricsDetailed();
    }
  }
  // A previous projection may already have changed the forward frontier.
  // Reset those values before testing convergence in the real incremental pass.
  if (frame.used_local_eval) {
    for (const auto& [pin, state] : frame.saved_states)
      if (pin < pin_states.size()) pin_states[pin] = state;
    frame.used_local_eval = false;
  }
  frame.requires_full = true;
  metrics_dirty = true;
  ++trial_eval_stats.full_sync_updates;
  runIncrementalUpdate();
  last_trial_accuracy = TrialAccuracy::kFullIncremental;
  if (accuracy == TrialAccuracy::kFullIncremental) {
    ++trial_eval_stats.explicit_full_trials;
  } else {
    ++trial_eval_stats.fallback_full_trials;
  }
  return cached_detail;
}

void IstaIncBackend::endTrialScopeImpl(uint64_t scope_id) {
  if (!attached || trial_stack.empty() || trial_stack.back().scope_id != scope_id) {
    return;
  }
  auto frame = std::move(trial_stack.back());
  trial_stack.pop_back();

  pin_states.resize(frame.orig_pin_state_size);
  for (auto& [pid, st] : frame.saved_states) {
    if (pid < pin_states.size()) pin_states[pid] = std::move(st);
  }
  net_caches.resize(frame.orig_net_cache_size);
  for (const auto& [nid, nc] : frame.saved_net_caches) {
    if (nid < net_caches.size()) net_caches[nid] = nc;
  }
  cached_metrics = frame.saved_metrics;
  cached_detail = frame.saved_detail;
  cached_groups = frame.saved_groups;
  drv_sets_dirty = frame.saved_drv_dirty;
  topo_order_stale = frame.saved_order_stale;
  if (frame.saved_drv) {
    slew_viol_pins = std::move(frame.slew);
    cap_viol_nets = std::move(frame.cap);
    fo_viol_nets = std::move(frame.fanout);
  }
  if (frame.saved_topology) {
    topo_order = std::move(frame.topo_order);
    clk_nodes = std::move(frame.clocks);
    propagated_clock_nets = std::move(frame.clock_nets);
  }
  clk_nodes.resize(frame.orig_pin_state_size);
  propagated_clock = frame.saved_propagated;
  if (topo_dirty || frame.saved_topology || frame.orig_states != exception_states.values.size())
    through_cache.clear();
  tags.truncate(frame.orig_tags);
  exception_states.truncate(frame.orig_states);
  topo_dirty = frame.saved_topo_dirty;
  metrics_dirty = false;
  dirty_nets.clear();
  dirty_insts.clear();

  bool structural_mut = false;
  for (PinId pid = static_cast<PinId>(frame.orig_pin_state_size);
       pid < design.numPinSlots(); ++pid) {
    if (design.isPinAlive(pid)) {
      structural_mut = true;
      break;
    }
  }
  std::vector<std::pair<PinId, NetId>> swapped_pins;
  if (!structural_mut) {
    for (const auto& [pid, orig_net] : frame.saved_pin_nets) {
      if (!design.isPinAlive(pid)) {
        structural_mut = true;
        break;
      }
      if (design.pinNet(pid) != orig_net) {
        swapped_pins.emplace_back(pid, orig_net);
      }
    }
  }

  // Detect in-place commits (replaceMaster / moveInst / destroy) performed inside
  // TrialScope so closing the scope never silently drops committed timing updates.
  std::vector<InstId> committed_master_insts;
  std::vector<InstId> committed_moved_insts;
  if (!structural_mut) {
    for (const auto& snap : frame.saved_insts) {
      if (!design.isInstAlive(snap.inst)) {
        structural_mut = true;
        break;
      }
      if (design.instMaster(snap.inst) != snap.master) {
        committed_master_insts.push_back(snap.inst);
      }
      const PointDbu cur_loc = design.instLocation(snap.inst);
      if (cur_loc.x != snap.loc.x || cur_loc.y != snap.loc.y) {
        committed_moved_insts.push_back(snap.inst);
      }
    }
  }

  auto markInstIncidentNetsDirty = [&](InstId iid, bool sync_master) {
    for (PinId pid : design.instPins(iid)) {
      if (sync_master) syncPinMasterState(pid);
      const NetId nid = design.pinNet(pid);
      if (nid == kInvalidId || !design.isNetAlive(nid)) continue;
      if (isClockNetEffective(nid) && design.pinDir(pid) != PinDir::kOutput) continue;
      dirty_nets.insert(nid);
      if (nid < net_caches.size()) net_caches[nid].rc_eval_dirty = true;
    }
  };

  if (structural_mut) {
    topo_dirty = true;
    metrics_dirty = true;
  } else {
    if (!swapped_pins.empty()) {
      bool levels_valid = true;
      for (const auto& [pid, orig_net] : swapped_pins) {
        (void)orig_net;
        const NetId nid = design.pinNet(pid);
        if (nid == kInvalidId || design.pinDir(pid) != PinDir::kInput || design.pinIsIoPort(pid)) {
          levels_valid = false;
          break;
        }
        const PinId drv = design.netDriverPin(nid);
        if (drv == kInvalidId || drv >= pin_states.size() || pid >= pin_states.size()) {
          levels_valid = false;
          break;
        }
        pin_states[pid].level = pin_states[drv].level + 1;
      }
      if (levels_valid) {
        for (const auto& [pid, orig_net] : swapped_pins) {
          (void)orig_net;
          const InstId iid = design.pinInst(pid);
          if (iid == kInvalidId) {
            levels_valid = false;
            break;
          }
          const int32_t plvl = pin_states[pid].level;
          for (PinId op : design.instPins(iid)) {
            if (design.pinDir(op) == PinDir::kOutput && op < pin_states.size() &&
                pin_states[op].level <= plvl) {
              levels_valid = false;
              break;
            }
          }
          if (!levels_valid) break;
        }
      }
      if (levels_valid) {
        topo_order_stale = true;
        metrics_dirty = true;
        for (const auto& [pid, orig_net] : swapped_pins) {
          if (orig_net != kInvalidId && design.isNetAlive(orig_net) &&
              !isClockNetEffective(orig_net)) {
            dirty_nets.insert(orig_net);
            if (orig_net < net_caches.size()) net_caches[orig_net].rc_eval_dirty = true;
          }
          const NetId cur_net = design.pinNet(pid);
          if (cur_net != kInvalidId && design.isNetAlive(cur_net) &&
              !isClockNetEffective(cur_net)) {
            dirty_nets.insert(cur_net);
            if (cur_net < net_caches.size()) net_caches[cur_net].rc_eval_dirty = true;
          }
          const InstId iid = design.pinInst(pid);
          if (iid != kInvalidId && design.isInstAlive(iid)) dirty_insts.insert(iid);
        }
      } else {
        topo_dirty = true;
        metrics_dirty = true;
      }
    }

    for (InstId iid : committed_master_insts) {
      dirty_insts.insert(iid);
      markInstIncidentNetsDirty(iid, /*sync_master=*/true);
      metrics_dirty = true;
    }
    for (InstId iid : committed_moved_insts) {
      dirty_insts.insert(iid);
      markInstIncidentNetsDirty(iid, /*sync_master=*/false);
      metrics_dirty = true;
    }
  }
}

}  // namespace ieco

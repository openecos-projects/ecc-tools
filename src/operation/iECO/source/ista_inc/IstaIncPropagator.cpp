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
    const auto& sdc = max_db->sdc();
    std::unordered_map<std::string, PinId> io_name_to_pin;
    for (PinId pid = 0; pid < np; ++pid) {
      if (!design.isPinAlive(pid) || !design.pinIsIoPort(pid)) continue;
      io_name_to_pin[std::string(design.pinName(pid))] = pid;
    }
    for (const auto& [cname, clk] : sdc.get_clock_map()) {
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
            cd.slew[m][r] = default_in_slew_s;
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

  // 3. Apply propagated clock arrivals/slews to sequential & ICG pins.
  const uint32_t ni = design.numInstSlots();
  for (InstId iid = 0; iid < ni; ++iid) {
    if (!design.isInstAlive(iid)) continue;
    const MasterId mid = design.instMaster(iid);
    if (mid >= master_models.size() || !master_models[mid].valid) continue;
    const auto& mm = master_models[mid];
    if (!mm.is_sequential && !mm.is_clock_gating) continue;

    PinId ck_pin = kInvalidId;
    for (PinId pid : design.instPins(iid)) {
      if (pid < np && clk_nodes[pid].valid) {
        ck_pin = pid;
        break;
      }
    }
    if (ck_pin == kInvalidId) continue;
    const auto& cd = clk_nodes[ck_pin];
    const int erf = mm.is_falling_edge ? 1 : 0;

    for (int m = 0; m < 2; ++m) {
      for (int r = 0; r < 2; ++r) {
        // Store same-corner launch clock arrival on CK pin
        pin_states[ck_pin].arrival[m][r] = (m == 0) ? cd.arr_late[0][r] : cd.arr_early[1][r];
        pin_states[ck_pin].slew[m][r] = cd.slew[m][r];
      }
    }

    for (PinId pid : design.instPins(iid)) {
      if (!design.isPinAlive(pid) || pid >= np || pid == ck_pin) continue;
      auto& ps = pin_states[pid];
      if (ps.is_startpoint && design.pinDir(pid) == PinDir::kOutput) {
        ps.startpoint_clk_pin = ck_pin;
        for (int m = 0; m < 2; ++m) {
          // Setup launch uses late clock in setup corner; Hold launch uses early clock in hold corner.
          const float ca_erf = (m == 0) ? cd.arr_late[0][erf] : cd.arr_early[1][erf];
          const float ca_r0 = (m == 0) ? cd.arr_late[0][0] : cd.arr_early[1][0];
          const float ca = std::isfinite(ca_erf) ? ca_erf : ca_r0;
          const float cs = std::max(cd.slew[m][erf], default_in_slew_s);
          const float edge_off = (m == 0) ? ps.launch_edge_offset_s : 0.0f;
          ps.launch_arrival[m][0] = ps.launch_arrival[m][1] = edge_off + ca;
          ps.launch_slew[m][0] = ps.launch_slew[m][1] = cs;
        }
      } else if (ps.is_endpoint && design.pinDir(pid) == PinDir::kInput) {
        ps.capture_clk_pin = ck_pin;
      }
    }
  }
}

// ============================================================================
// Topological Levelization (Kahn's Algorithm on Combinational Graph)
// ============================================================================

void IstaIncBackend::rebuildTopology() {
  ensureSlotCapacities();
  if (propagated_clock) propagateClockTree();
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
  syncPinMasterState(pid);
  auto& ps = pin_states[pid];
  float new_arr[2][2] = {{kNegInf, kNegInf}, {kPosInf, kPosInf}};
  float new_slw[2][2] = {{0.0f, 0.0f}, {0.0f, 0.0f}};
  PinId new_pred[2][2] = {{kInvalidId, kInvalidId}, {kInvalidId, kInvalidId}};
  PinId new_lclk[2][2] = {{kInvalidId, kInvalidId}, {kInvalidId, kInvalidId}};

  if (ps.is_startpoint) {
    const bool is_io = design.pinIsIoPort(pid);
    if (is_io) {
      const NetId out_net = design.pinNet(pid);
      if (out_net != kInvalidId && out_net < net_caches.size()) {
        for (int m = 0; m < 2; ++m)
          for (int r = 0; r < 2; ++r) net_caches[out_net].last_driver_arc[m][r] = nullptr;
      }
      for (int m = 0; m < 2; ++m) {
        for (int r = 0; r < 2; ++r) {
          new_arr[m][r] = ps.launch_arrival[m][r];
          new_slw[m][r] = ps.launch_slew[m][r];
          new_lclk[m][r] = kInvalidId;
        }
      }
    } else {
      // Sequential cell output Q: launch_arrival + clk_offset + DMP CK->Q arc delay
      const InstId iid = design.pinInst(pid);
      const MasterId mid = design.instMaster(iid);
      const NetId out_net = design.pinNet(pid);
      float clk_off = 0.0f;
      std::string clk_term;
      PinId ck_pin = ps.startpoint_clk_pin;
      if (mid < master_models.size() && master_models[mid].valid) {
        const auto& mm = master_models[mid];
        for (PinId sib : design.instPins(iid)) {
          auto pit = mm.ports.find(std::string(design.pinTermName(sib)));
          if (pit != mm.ports.end() && pit->second.is_clock) {
            clk_term = pit->first;
            ck_pin = sib;
            ps.startpoint_clk_pin = sib;
            if (sib < pin_states.size()) clk_off = pin_states[sib].clk_latency_offset_s;
            break;
          }
        }
        if (out_net != kInvalidId) ensureNetRcEvaluated(out_net, 0, 0);
        const std::string out_term(design.pinTermName(pid));
        for (int m = 0; m < 2; ++m) {
          const CornerMode cm = (m == 0) ? CornerMode::kLate : CornerMode::kEarly;
          for (int r = 0; r < 2; ++r) {
            const RiseFall orf = (r == 0) ? RiseFall::kRise : RiseFall::kFall;
            const float c_slew = std::max(ps.launch_slew[m][r], 0.0f);
            const auto pred = evalCellArcWithDmp(mm, clk_term, out_term, out_net, c_slew, cm, orf);
            const float d_nom = pred.valid ? pred.delay_s : 0.0f;
            const double cder = dataDerateFactor(m, r, ista::DerateDelay::kCell, iid, mid);
            const float d = applyDerateFactor(d_nom, cder);
            const float s = pred.valid ? pred.slew_s : c_slew;
            new_arr[m][r] = ps.launch_arrival[m][r] + clk_off + d;
            new_slw[m][r] = s;
            new_lclk[m][r] = ck_pin;
            if (out_net != kInvalidId && out_net < net_caches.size()) {
              if (pred.used_dmp) net_caches[out_net].ceff_f[m][r] = pred.ceff_f;
              net_caches[out_net].last_driver_arc[m][r] = pred.winning_arc;
            }
          }
        }
      }
    }
  } else if (!design.pinIsIoPort(pid) && design.pinDir(pid) == PinDir::kOutput) {
    // Combinational cell output pin: propagate via real iSTA DMP C_eff / NLDM
    const InstId iid = design.pinInst(pid);
    const MasterId mid = design.instMaster(iid);
    const NetId out_net = design.pinNet(pid);
    if (mid < master_models.size() && master_models[mid].valid) {
      const auto& mm = master_models[mid];
      if (!mm.is_sequential && !mm.is_clock_gating) {
        if (out_net != kInvalidId) ensureNetRcEvaluated(out_net, 0, 0);
        const std::string out_term(design.pinTermName(pid));
        const auto ipins = design.instPins(iid);

        float win_ceff[2][2] = {{0.0f, 0.0f}, {0.0f, 0.0f}};
        bool win_dmp[2][2] = {{false, false}, {false, false}};
        const ista::TimingArc* win_arc[2][2] = {{nullptr, nullptr}, {nullptr, nullptr}};
        double cder[2][2] = {{1.0, 1.0}, {1.0, 1.0}};
        if (max_db && !max_db->sdc().timingDerates().entries().empty()) {
          for (int m = 0; m < 2; ++m)
            for (int r = 0; r < 2; ++r)
              cder[m][r] = dataDerateFactor(m, r, ista::DerateDelay::kCell, iid, mid);
        }

        for (const auto& cam : mm.arcs) {
          if (cam.is_clock_arc || cam.out_term != out_term) continue;
          PinId in_p = kInvalidId;
          for (PinId sp : ipins) {
            if (design.pinTermName(sp) == cam.in_term) {
              in_p = sp;
              break;
            }
          }
          if (in_p == kInvalidId || in_p >= pin_states.size()) continue;
          const auto& ips = pin_states[in_p];

          for (int m = 0; m < 2; ++m) {
            const CornerMode cm = (m == 0) ? CornerMode::kLate : CornerMode::kEarly;
            for (int orf_i = 0; orf_i < 2; ++orf_i) {
              const RiseFall orf = (orf_i == 0) ? RiseFall::kRise : RiseFall::kFall;
              for (int irf_i = 0; irf_i < 2; ++irf_i) {
                const float in_a = ips.arrival[m][irf_i];
                if (!std::isfinite(in_a) && std::isfinite(new_arr[m][orf_i])) continue;
                const RiseFall irf = (irf_i == 0) ? RiseFall::kRise : RiseFall::kFall;
                const auto pred = evalCellArcWithDmpDirect(cam, out_net,
                                                           ips.slew[m][irf_i], cm, orf, irf);
                if (!pred.valid) continue;
                if (!std::isfinite(in_a)) {
                  if (!std::isfinite(new_arr[m][orf_i])) {
                    if (pred.slew_s >= new_slw[m][orf_i]) {
                      new_slw[m][orf_i] = pred.slew_s;
                      if (!win_arc[m][orf_i]) {
                        win_arc[m][orf_i] = pred.winning_arc;
                        if (pred.used_dmp) {
                          win_ceff[m][orf_i] = pred.ceff_f;
                          win_dmp[m][orf_i] = true;
                        }
                      }
                    }
                  }
                  continue;
                }
                const float cand_a = in_a + applyDerateFactor(pred.delay_s, cder[m][orf_i]);
                if (m == 0 ? (cand_a > new_arr[0][orf_i]) : (cand_a < new_arr[1][orf_i])) {
                  new_arr[m][orf_i] = cand_a;
                  new_slw[m][orf_i] = pred.slew_s;
                  new_pred[m][orf_i] = in_p;
                  new_lclk[m][orf_i] = ips.launch_clk_pin[m][irf_i];
                  win_arc[m][orf_i] = pred.winning_arc;
                  win_ceff[m][orf_i] = pred.ceff_f;
                  win_dmp[m][orf_i] = pred.used_dmp;
                }
              }
            }
          }
        }
        if (out_net != kInvalidId && out_net < net_caches.size()) {
          for (int m = 0; m < 2; ++m) {
            for (int r = 0; r < 2; ++r) {
              if (win_dmp[m][r]) net_caches[out_net].ceff_f[m][r] = win_ceff[m][r];
              net_caches[out_net].last_driver_arc[m][r] = win_arc[m][r];
            }
          }
        }
      } else if (mm.is_clock_gating && propagated_clock &&
                 (out_net == kInvalidId || !isClockNetEffective(out_net))) {
        // Unsynthesized secondary-clock ICG (not on any SDC create_clock tree): propagate
        // exact NLDM/DMP output slew onto ECK without injecting fake data arrivals!
        if (out_net != kInvalidId) ensureNetRcEvaluated(out_net, 0, 0);
        const std::string out_term(design.pinTermName(pid));
        const auto ipins = design.instPins(iid);
        for (const auto& cam : mm.arcs) {
          if (cam.out_term != out_term) continue;
          auto pit = mm.ports.find(cam.in_term);
          if (!cam.is_clock_arc && (pit == mm.ports.end() || !pit->second.is_clock)) continue;
          PinId in_p = kInvalidId;
          for (PinId sp : ipins) {
            if (design.isPinAlive(sp) && design.pinTermName(sp) == cam.in_term) {
              in_p = sp;
              break;
            }
          }
          if (in_p == kInvalidId || in_p >= pin_states.size()) continue;
          const auto& ips = pin_states[in_p];
          for (int m = 0; m < 2; ++m) {
            const CornerMode cm = (m == 0) ? CornerMode::kLate : CornerMode::kEarly;
            for (int orf_i = 0; orf_i < 2; ++orf_i) {
              const RiseFall orf = (orf_i == 0) ? RiseFall::kRise : RiseFall::kFall;
              for (int irf_i = 0; irf_i < 2; ++irf_i) {
                const RiseFall irf = (irf_i == 0) ? RiseFall::kRise : RiseFall::kFall;
                const float in_slw = std::max(ips.slew[m][irf_i], 20e-12f);
                const auto pred = evalCellArcWithDmpDirect(cam, out_net, in_slw, cm, orf, irf);
                if (!pred.valid) continue;
                if (pred.slew_s > new_slw[m][orf_i]) {
                  new_slw[m][orf_i] = pred.slew_s;
                  if (out_net != kInvalidId && out_net < net_caches.size()) {
                    if (pred.used_dmp) net_caches[out_net].ceff_f[m][orf_i] = pred.ceff_f;
                    net_caches[out_net].last_driver_arc[m][orf_i] = pred.winning_arc;
                  }
                }
              }
            }
          }
        }
      }
    }
  } else {
    // Sink / load pin: propagate across net via real iSTA DmpDelayCalculator::receiverResponse
    const NetId nid = design.pinNet(pid);
    if (nid != kInvalidId && design.isNetAlive(nid) && !isClockNetEffective(nid)) {
      const PinId drv = design.netDriverPin(nid);
      if (drv != kInvalidId && drv != pid && drv < pin_states.size()) {
        ensureNetRcEvaluated(nid, 0, 0);
        const auto& dps = pin_states[drv];
        for (int m = 0; m < 2; ++m) {
          for (int r = 0; r < 2; ++r) {
            const float ds = dps.slew[m][r];
            const auto [wire_delay_s, sink_slew_s] = evalWireReceiverResponse(nid, pid, m, r, ds);
            new_slw[m][r] = sink_slew_s;
            const float da = dps.arrival[m][r];
            if (std::isfinite(da)) {
              const double nder =
                  dataDerateFactor(m, r, ista::DerateDelay::kNet, kInvalidId, kInvalidId, nid);
              new_arr[m][r] = da + applyDerateFactor(wire_delay_s, nder);
              new_pred[m][r] = drv;
              new_lclk[m][r] = dps.launch_clk_pin[m][r];
            }
          }
        }
      }
    }
  }

  bool changed = false;
  for (int m = 0; m < 2; ++m) {
    for (int r = 0; r < 2; ++r) {
      if (std::isfinite(new_arr[m][r]) != std::isfinite(ps.arrival[m][r]) ||
          (std::isfinite(new_arr[m][r]) &&
           std::abs(double(new_arr[m][r]) - double(ps.arrival[m][r])) > kConvergeEpsS) ||
          std::abs(double(new_slw[m][r]) - double(ps.slew[m][r])) > kConvergeEpsS ||
          new_pred[m][r] != ps.pred_pin[m][r] ||
          new_lclk[m][r] != ps.launch_clk_pin[m][r]) {
        changed = true;
      }
      ps.arrival[m][r] = new_arr[m][r];
      ps.slew[m][r] = new_slw[m][r];
      ps.pred_pin[m][r] = new_pred[m][r];
      ps.launch_clk_pin[m][r] = new_lclk[m][r];
    }
  }
  return changed;
}

// ============================================================================
// Full & Incremental Dual-Corner Propagation
// ============================================================================

void IstaIncBackend::runFullPropagation() {
  if (topo_dirty || topo_order_stale) {
    rebuildTopology();
  } else if (propagated_clock) {
    propagateClockTree();
  }
  ensureSlotCapacities();

  // 1. Forward pass in topological order
  for (PinId pid : topo_order) {
    evalPinForward(pid);
  }

  // 2. Evaluate live 2D CheckDelayCalculator + CPPR required times at endpoints & clear others
  const uint32_t np = design.numPinSlots();
  for (PinId pid = 0; pid < np; ++pid) {
    if (!design.isPinAlive(pid)) continue;
    auto& ps = pin_states[pid];
    if (ps.is_endpoint) {
      evalEndpointRequired(pid);
    } else {
      ps.required[0][0] = ps.required[0][1] = kPosInf;
      ps.required[1][0] = ps.required[1][1] = kNegInf;
    }
  }

  // 3. Backward required pass in reverse topological order
  for (auto it = topo_order.rbegin(); it != topo_order.rend(); ++it) {
    const PinId v = *it;
    if (!design.isPinAlive(v) || v >= pin_states.size()) continue;
    const auto& vps = pin_states[v];

    if (!design.pinIsIoPort(v) && design.pinDir(v) == PinDir::kOutput && !vps.is_startpoint) {
      const InstId iid = design.pinInst(v);
      const MasterId mid = design.instMaster(iid);
      const NetId out_net = design.pinNet(v);
      if (mid >= master_models.size() || !master_models[mid].valid) continue;
      const auto& mm = master_models[mid];
      if (mm.is_sequential || mm.is_clock_gating) continue;
      const std::string out_term(design.pinTermName(v));
      const auto ipins = design.instPins(iid);
      double cder[2][2] = {{1.0, 1.0}, {1.0, 1.0}};
      if (max_db && !max_db->sdc().timingDerates().entries().empty()) {
        for (int m = 0; m < 2; ++m)
          for (int r = 0; r < 2; ++r)
            cder[m][r] = dataDerateFactor(m, r, ista::DerateDelay::kCell, iid, mid);
      }
      for (const auto& cam : mm.arcs) {
        if (cam.is_clock_arc || cam.out_term != out_term) continue;
        PinId u = kInvalidId;
        for (PinId sp : ipins) {
          if (design.pinTermName(sp) == cam.in_term) {
            u = sp;
            break;
          }
        }
        if (u == kInvalidId || u >= pin_states.size()) continue;
        auto& ups = pin_states[u];
        for (int m = 0; m < 2; ++m) {
          const CornerMode cm = (m == 0) ? CornerMode::kLate : CornerMode::kEarly;
          for (int orf_i = 0; orf_i < 2; ++orf_i) {
            const float v_req = vps.required[m][orf_i];
            if (!std::isfinite(v_req)) continue;
            const RiseFall orf = (orf_i == 0) ? RiseFall::kRise : RiseFall::kFall;
            const float ceff = (out_net != kInvalidId && out_net < net_caches.size())
                                   ? net_caches[out_net].ceff_f[m][orf_i]
                                   : 0.0f;
            for (int irf_i = 0; irf_i < 2; ++irf_i) {
              const RiseFall irf = (irf_i == 0) ? RiseFall::kRise : RiseFall::kFall;
              auto pred = evalCellArcDirect(cam, ceff, ups.slew[m][irf_i], cm, orf, irf);
              if (!pred.valid) continue;
              const float req_u = v_req - applyDerateFactor(pred.delay_s, cder[m][orf_i]);
              if (m == 0) {
                ups.required[0][irf_i] = std::min(ups.required[0][irf_i], req_u);
              } else {
                ups.required[1][irf_i] = std::max(ups.required[1][irf_i], req_u);
              }
            }
          }
        }
      }
    } else if (design.pinIsIoPort(v) ? (design.pinDir(v) == PinDir::kOutput)
                                     : (design.pinDir(v) == PinDir::kInput)) {
      const NetId nid = design.pinNet(v);
      if (nid == kInvalidId || !design.isNetAlive(nid) || isClockNetEffective(nid)) continue;
      const PinId drv = design.netDriverPin(nid);
      if (drv == kInvalidId || drv == v || drv >= pin_states.size()) continue;
      auto& dps = pin_states[drv];
      for (int m = 0; m < 2; ++m) {
        for (int r = 0; r < 2; ++r) {
          const float v_req = vps.required[m][r];
          if (!std::isfinite(v_req)) continue;
          const float wd = vps.wire_delay_s[m][r];
          const double nder =
              dataDerateFactor(m, r, ista::DerateDelay::kNet, kInvalidId, kInvalidId, nid);
          const float req_d = v_req - applyDerateFactor(wd, nder);
          if (m == 0) {
            dps.required[0][r] = std::min(dps.required[0][r], req_d);
          } else {
            dps.required[1][r] = std::max(dps.required[1][r], req_d);
          }
        }
      }
    }
  }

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
  TimingMetrics m;
  for (PinId ep : endpoints) {
    if (!design.isPinAlive(ep) || ep >= pin_states.size()) continue;
    const auto& ps = pin_states[ep];
    float worst_s = kPosInf;
    for (int r = 0; r < 2; ++r) {
      if (std::isfinite(ps.arrival[0][r]) && std::isfinite(ps.required[0][r])) {
        worst_s = std::min(worst_s, ps.required[0][r] - ps.arrival[0][r]);
      }
    }
    if (std::isfinite(worst_s) && worst_s < 0.0f) {
      m.setup_wns = std::min(m.setup_wns, worst_s);
      m.setup_tns += worst_s;
    }

    float worst_h = kPosInf;
    for (int r = 0; r < 2; ++r) {
      if (std::isfinite(ps.arrival[1][r]) && std::isfinite(ps.required[1][r])) {
        worst_h = std::min(worst_h, ps.arrival[1][r] - ps.required[1][r]);
      }
    }
    if (std::isfinite(worst_h) && worst_h < 0.0f) {
      m.hold_wns = std::min(m.hold_wns, worst_h);
      m.hold_tns += worst_h;
    }
  }

  if (drv_sets_dirty) {
    rebuildDrvViolSets();
  }
  m.slew_violations = static_cast<uint32_t>(slew_viol_pins.size());
  m.cap_violations = static_cast<uint32_t>(cap_viol_nets.size());
  m.fanout_violations = static_cast<uint32_t>(fo_viol_nets.size());

  cached_metrics = m;
  metrics_dirty = false;
}

void IstaIncBackend::runIncrementalUpdate() {
  if (!attached) return;
  if (dirty_nets.empty() && dirty_insts.empty() && !topo_dirty) {
    if (metrics_dirty) recomputeGlobalMetrics();
    return;
  }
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
    if (u < pin_states.size() && pin_states[u].is_endpoint) {
      // Refresh live 2D CheckDelayCalculator + CPPR required time whenever endpoint slew/master changes
      evalEndpointRequired(u);
    }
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
    const auto& vps = pin_states[v];

    if (!design.pinIsIoPort(v) && design.pinDir(v) == PinDir::kOutput && !vps.is_startpoint) {
      const InstId iid = design.pinInst(v);
      const MasterId mid = design.instMaster(iid);
      if (mid >= master_models.size() || !master_models[mid].valid) continue;
      const auto& mm = master_models[mid];
      if (mm.is_sequential || mm.is_clock_gating) continue;
      double cder[2][2] = {{1.0, 1.0}, {1.0, 1.0}};
      if (max_db && !max_db->sdc().timingDerates().entries().empty()) {
        for (int m = 0; m < 2; ++m)
          for (int r = 0; r < 2; ++r)
            cder[m][r] = dataDerateFactor(m, r, ista::DerateDelay::kCell, iid, mid);
      }
      for (PinId u : design.instPins(iid)) {
        if (design.pinDir(u) != PinDir::kInput || u >= pin_states.size()) continue;
        auto& ups = pin_states[u];
        const std::string in_term(design.pinTermName(u));
        float req_l[2] = {kPosInf, kPosInf};
        float req_e[2] = {kNegInf, kNegInf};
        for (PinId op : design.instPins(iid)) {
          if (design.pinDir(op) != PinDir::kOutput || op >= pin_states.size()) continue;
          const auto& ops = pin_states[op];
          const NetId onet = design.pinNet(op);
          const std::string otn(design.pinTermName(op));
          for (int m = 0; m < 2; ++m) {
            const CornerMode cm = (m == 0) ? CornerMode::kLate : CornerMode::kEarly;
            for (int orf_i = 0; orf_i < 2; ++orf_i) {
              const float oreq = ops.required[m][orf_i];
              if (!std::isfinite(oreq)) continue;
              const RiseFall orf = (orf_i == 0) ? RiseFall::kRise : RiseFall::kFall;
              const float ceff = (onet != kInvalidId && onet < net_caches.size())
                                     ? net_caches[onet].ceff_f[m][orf_i]
                                     : 0.0f;
              for (int irf_i = 0; irf_i < 2; ++irf_i) {
                const RiseFall irf = (irf_i == 0) ? RiseFall::kRise : RiseFall::kFall;
                auto pred = evalCellArcModel(mm, in_term, otn, ceff, ups.slew[m][irf_i], cm,
                                             orf, irf);
                if (!pred.valid) continue;
                const float d_der = applyDerateFactor(pred.delay_s, cder[m][orf_i]);
                if (m == 0) req_l[irf_i] = std::min(req_l[irf_i], oreq - d_der);
                else req_e[irf_i] = std::max(req_e[irf_i], oreq - d_der);
              }
            }
          }
        }
        bool changed = false;
        for (int r = 0; r < 2; ++r) {
          if (std::isfinite(req_l[r]) != std::isfinite(ups.required[0][r]) ||
              (std::isfinite(req_l[r]) &&
               std::abs(double(req_l[r]) - double(ups.required[0][r])) > kConvergeEpsS)) {
            changed = true;
          }
          if (std::isfinite(req_e[r]) != std::isfinite(ups.required[1][r]) ||
              (std::isfinite(req_e[r]) &&
               std::abs(double(req_e[r]) - double(ups.required[1][r])) > kConvergeEpsS)) {
            changed = true;
          }
          ups.required[0][r] = req_l[r];
          ups.required[1][r] = req_e[r];
        }
        if (changed) pushBack(u);
      }
    } else if (design.pinIsIoPort(v) ? (design.pinDir(v) == PinDir::kOutput)
                                     : (design.pinDir(v) == PinDir::kInput)) {
      const NetId nid = design.pinNet(v);
      if (nid == kInvalidId || !design.isNetAlive(nid) || isClockNetEffective(nid)) continue;
      const PinId drv = design.netDriverPin(nid);
      if (drv == kInvalidId || drv == v || drv >= pin_states.size()) continue;
      auto& dps = pin_states[drv];
      float req_l[2] = {kPosInf, kPosInf};
      float req_e[2] = {kNegInf, kNegInf};
      double nder[2][2] = {{1.0, 1.0}, {1.0, 1.0}};
      if (max_db && !max_db->sdc().timingDerates().entries().empty()) {
        for (int m = 0; m < 2; ++m)
          for (int r = 0; r < 2; ++r)
            nder[m][r] = dataDerateFactor(m, r, ista::DerateDelay::kNet, kInvalidId, kInvalidId, nid);
      }
      for (PinId sp : design.netPins(nid)) {
        if (sp == drv || !design.isPinAlive(sp) || sp >= pin_states.size()) continue;
        const auto& sps = pin_states[sp];
        for (int m = 0; m < 2; ++m) {
          for (int r = 0; r < 2; ++r) {
            const float sreq = sps.required[m][r];
            if (!std::isfinite(sreq)) continue;
            const float wd = applyDerateFactor(sps.wire_delay_s[m][r], nder[m][r]);
            if (m == 0) req_l[r] = std::min(req_l[r], sreq - wd);
            else req_e[r] = std::max(req_e[r], sreq - wd);
          }
        }
      }
      bool changed = false;
      for (int r = 0; r < 2; ++r) {
        if (std::isfinite(req_l[r]) != std::isfinite(dps.required[0][r]) ||
            (std::isfinite(req_l[r]) &&
             std::abs(double(req_l[r]) - double(dps.required[0][r])) > kConvergeEpsS)) {
          changed = true;
        }
        if (std::isfinite(req_e[r]) != std::isfinite(dps.required[1][r]) ||
            (std::isfinite(req_e[r]) &&
             std::abs(double(req_e[r]) - double(dps.required[1][r])) > kConvergeEpsS)) {
          changed = true;
        }
        dps.required[0][r] = req_l[r];
        dps.required[1][r] = req_e[r];
      }
      if (changed) pushBack(drv);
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

uint64_t IstaIncBackend::beginTrialScopeImpl(std::span<const InstId> seed_insts) {
  if (!attached) return 0;
  runIncrementalUpdate();
  ensureSlotCapacities();

  TrialSandboxFrame frame;
  frame.scope_id = next_scope_id++;
  frame.orig_pin_state_size = pin_states.size();
  frame.orig_net_cache_size = net_caches.size();
  frame.saved_metrics = cached_metrics;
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
  frame.saved_pin_set.reserve((frame.cone_pins.size() + frame.boundary_pins.size()) * 2 + 4);
  for (PinId pid : frame.cone_pins) {
    if (frame.saved_pin_set.insert(pid).second) {
      frame.saved_states.emplace_back(pid, pin_states[pid]);
      frame.saved_pin_nets.emplace_back(pid, design.isPinAlive(pid) ? design.pinNet(pid) : kInvalidId);
    }
  }
  for (PinId pid : frame.boundary_pins) {
    if (frame.saved_pin_set.insert(pid).second) {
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
    if (pid < frame.orig_pin_state_size && frame.saved_pin_set.insert(pid).second) {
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
    if (pin_states[bp].is_endpoint) {
      // Live 2D CheckDelayCalculator & CPPR update on touched endpoints inside TrialScope!
      evalEndpointRequired(bp);
    }
    const auto& ps = pin_states[bp];
    float worst_s = kPosInf;
    float worst_h = kPosInf;
    for (int r = 0; r < 2; ++r) {
      if (std::isfinite(ps.arrival[0][r]) && std::isfinite(ps.required[0][r])) {
        worst_s = std::min(worst_s, ps.required[0][r] - ps.arrival[0][r]);
      }
      if (std::isfinite(ps.arrival[1][r]) && std::isfinite(ps.required[1][r])) {
        worst_h = std::min(worst_h, ps.arrival[1][r] - ps.required[1][r]);
      }
    }
    if (std::isfinite(worst_s) && worst_s < proj.setup_wns) {
      proj.setup_wns = worst_s;
    }
    if (std::isfinite(worst_h) && worst_h < proj.hold_wns) {
      proj.hold_wns = worst_h;
    }
  }
  return proj;
}

void IstaIncBackend::endTrialScopeImpl(uint64_t scope_id) {
  if (!attached || trial_stack.empty() || trial_stack.back().scope_id != scope_id) {
    return;
  }
  auto frame = std::move(trial_stack.back());
  trial_stack.pop_back();

  pin_states.resize(frame.orig_pin_state_size);
  for (const auto& [pid, st] : frame.saved_states) {
    if (pid < pin_states.size()) pin_states[pid] = st;
  }
  net_caches.resize(frame.orig_net_cache_size);
  for (const auto& [nid, nc] : frame.saved_net_caches) {
    if (nid < net_caches.size()) net_caches[nid] = nc;
  }
  cached_metrics = frame.saved_metrics;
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

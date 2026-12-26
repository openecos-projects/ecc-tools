// SPDX-License-Identifier: MulanPSL-2.0
#include "IstaIncInternal.hpp"

#include <filesystem>
#include <mutex>

#include "Lib.hh"
#include "ReadLiberty.hpp"
#include "graph/Graph.hpp"
#include "graph/TimingPoint.hpp"
#include "liberty/LibertyPort.hpp"
#include "liberty/TimingCellArc.hpp"
#include "liberty/TimingCheckType.hpp"
#include "sdc/Sdc.hpp"
#include "sdc/TimingClock.hpp"
#include "sdc/TimingPortConstraint.hpp"

namespace ieco {

namespace ista_inc_detail {

uint32_t computeStackDepthFromExpr(const ista::LogicExpression& expr) {
  if (expr.get_is_empty()) return 1u;
  struct DepthPair {
    uint32_t pd = 1;  // pull-down series stack depth
    uint32_t pu = 1;  // pull-up series stack depth
  };
  std::vector<DepthPair> stk;
  for (const auto& term : expr.get_term_list()) {
    switch (term.get_operation_type()) {
      case ista::LogicOperationType::kPort:
        stk.push_back({1u, 1u});
        break;
      case ista::LogicOperationType::kOne:
      case ista::LogicOperationType::kZero:
        stk.push_back({0u, 0u});
        break;
      case ista::LogicOperationType::kNot:
        if (!stk.empty()) {
          auto a = stk.back();
          stk.back() = {a.pu, a.pd};
        }
        break;
      case ista::LogicOperationType::kAnd:
        if (stk.size() >= 2) {
          auto b = stk.back();
          stk.pop_back();
          auto a = stk.back();
          stk.back() = {a.pd + b.pd, std::max(a.pu, b.pu)};
        }
        break;
      case ista::LogicOperationType::kOr:
        if (stk.size() >= 2) {
          auto b = stk.back();
          stk.pop_back();
          auto a = stk.back();
          stk.back() = {std::max(a.pd, b.pd), a.pu + b.pu};
        }
        break;
      case ista::LogicOperationType::kXor:
        if (stk.size() >= 2) {
          auto b = stk.back();
          stk.pop_back();
          auto a = stk.back();
          stk.back() = {std::max(a.pd, b.pd) + 1u, std::max(a.pu, b.pu) + 1u};
        }
        break;
      default:
        break;
    }
  }
  if (stk.empty()) return 1u;
  return std::max(1u, std::max(stk.back().pd, stk.back().pu));
}

std::string buildCanonicalEquivSignature(const ista::LibertyCell& cell) {
  if (cell.get_is_macro()) return "";
  std::vector<std::string> in_ports;
  std::vector<std::string> out_ports;
  bool has_inout = false;
  bool has_clock = false;
  std::string dir_sig;
  for (const auto& [pname, port] : cell.get_port_map()) {
    if (port.get_is_input() && port.get_is_output()) has_inout = true;
    if (port.get_is_input()) in_ports.push_back(pname);
    if (port.get_is_output()) out_ports.push_back(pname);
    if (port.get_is_clock()) has_clock = true;
    dir_sig += pname + (port.get_is_input() ? ":I" : "") + (port.get_is_output() ? ":O" : "") +
               (port.get_is_clock() ? ":C" : "") + ";";
  }
  std::sort(in_ports.begin(), in_ports.end());
  std::sort(out_ports.begin(), out_ports.end());

  if (cell.get_is_clock_gating()) {
    // Group functionally identical clock-gating cells (same ports, clock-to-out arc
    // sense, setup/hold check edge polarity, and sequential latch expressions) so
    // weak ICGs (e.g. ICGX0P5) can be cleanly upsized (e.g. to ICGX2/3/4) while never
    // mixing posedge/negedge or precontrol/postcontrol/test-enable variants.
    std::string sig = "ICG|" + dir_sig + "|A:";
    std::vector<std::string> arc_sigs;
    for (const auto& raw_arc : cell.get_cell_arc_list()) {
      auto& ma = const_cast<ista::TimingCellArc&>(raw_arc);
      if (ma.get_is_disable_arc()) continue;
      for (const auto& ta : ma.get_timing_arc_list()) {
        arc_sigs.push_back(ma.get_source_port() + "->" + ma.get_sink_port() + ":" +
                           std::to_string(static_cast<int>(ta.get_sense())) + ":" +
                           std::to_string(static_cast<int>(ta.get_trigger_trans_type())));
      }
    }
    std::sort(arc_sigs.begin(), arc_sigs.end());
    arc_sigs.erase(std::unique(arc_sigs.begin(), arc_sigs.end()), arc_sigs.end());
    for (const auto& s : arc_sigs) sig += s + ",";
    sig += "|C:";
    std::vector<std::string> chk_sigs;
    for (const auto& chk : const_cast<ista::LibertyCell&>(cell).get_check_arc_list()) {
      chk_sigs.push_back(chk.get_clock_port() + "->" + chk.get_data_port() + ":" +
                         std::to_string(static_cast<int>(chk.get_check_type())) + ":" +
                         std::to_string(static_cast<int>(chk.get_clock_trans_type())));
    }
    std::sort(chk_sigs.begin(), chk_sigs.end());
    chk_sigs.erase(std::unique(chk_sigs.begin(), chk_sigs.end()), chk_sigs.end());
    for (const auto& s : chk_sigs) sig += s + ",";
    sig += "|S:";
    for (const auto& g : cell.get_sequential_groups()) {
      sig += g.is_latch ? "L:" : "F:";
      for (const auto& [k, expr] : g.expressions) {
        sig += k + "=";
        for (const auto& t : expr.get_term_list()) {
          sig += std::to_string(static_cast<int>(t.get_operation_type())) + ":" +
                 t.get_port_name() + ",";
        }
        sig += ";";
      }
    }
    return sig;
  }

  // Keep delay cells (DLY*/DEL*) out of normal buffer equivalence groups so they
  // are never chosen as setup/DRV buffer replacements.
  std::string up_name = const_cast<ista::LibertyCell&>(cell).get_cell_name();
  for (char& ch : up_name) ch = static_cast<char>(std::toupper(static_cast<unsigned char>(ch)));
  const bool is_dly_cell = (up_name.find("DLY") != std::string::npos ||
                            up_name.find("DELAY") != std::string::npos ||
                            up_name.find("DEL_") != std::string::npos ||
                            up_name.rfind("DEL", 0) == 0);
  const bool canonical_single_out_comb =
      !is_dly_cell && !cell.get_is_sequential() && !cell.get_is_clock_gating() && !has_inout &&
      !has_clock && out_ports.size() == 1 && !in_ports.empty();
  std::string eff_dir_sig = dir_sig;
  if (canonical_single_out_comb) {
    eff_dir_sig.clear();
    for (const auto& ip : in_ports) eff_dir_sig += ip + ":I;";
    eff_dir_sig += "$OUT:O;";
  }
  std::string sig = (is_dly_cell ? "DLY|" : (cell.get_is_sequential() ? "SEQ|" : "COMB|")) +
                    eff_dir_sig + "|";
  if (cell.get_is_sequential()) {
    const auto& groups = cell.get_sequential_groups();
    if (groups.empty()) return "";
    for (const auto& g : groups) {
      sig += g.is_latch ? "L:" : "F:";
      for (const auto& [k, expr] : g.expressions) {
        sig += k + "=";
        for (const auto& t : expr.get_term_list()) {
          sig += std::to_string(static_cast<int>(t.get_operation_type())) + ":" +
                 t.get_port_name() + ",";
        }
        sig += ";";
      }
    }
    return sig;
  }

  for (const auto& op : out_ports) {
    const std::string& op_tag = canonical_single_out_comb ? std::string("$OUT") : op;
    const auto& port = cell.get_port_map().at(op);
    const auto& ts_expr = port.get_three_state_expression();
    if (!ts_expr.get_is_empty()) {
      sig += op_tag + ":TS=";
      for (const auto& t : ts_expr.get_term_list()) {
        sig += std::to_string(static_cast<int>(t.get_operation_type())) + ":" +
               t.get_port_name() + ",";
      }
      sig += ";";
    }
    const auto& expr = port.get_function_expression();
    if (expr.get_is_empty()) return "";
    sig += op_tag + "=";
    if (in_ports.size() <= 6) {
      uint64_t tt = 0;
      const uint32_t combos = 1u << in_ports.size();
      std::map<std::string, bool> vals;
      bool exact_ok = true;
      for (uint32_t mask = 0; mask < combos; ++mask) {
        for (size_t b = 0; b < in_ports.size(); ++b) {
          vals[in_ports[b]] = ((mask >> b) & 1u) != 0;
        }
        auto ev = expr.evaluate_constant(vals);
        if (!ev.has_value()) {
          exact_ok = false;
          break;
        }
        if (*ev) tt |= (1ULL << mask);
      }
      if (exact_ok) {
        sig += "TT:" + std::to_string(tt) + ";";
        continue;
      }
    }
    for (const auto& t : expr.get_term_list()) {
      sig += std::to_string(static_cast<int>(t.get_operation_type())) + ":" +
             t.get_port_name() + ",";
    }
    sig += ";";
  }
  return sig;
}

}  // namespace ista_inc_detail

using namespace ista_inc_detail;

void IstaIncBackend::initFreshPinState(PinId pid) {
  if (pid >= pin_states.size()) return;
  pin_states[pid] = PinState{};
  pin_states[pid].sdc_max_slew_s = design_max_slew_s;
  pin_states[pid].sdc_max_cap_f = design_max_cap_f;
  pin_states[pid].sdc_max_fanout = design_max_fanout;
  pin_states[pid].max_slew_s = design_max_slew_s;
  pin_states[pid].max_cap_f = design_max_cap_f;
  pin_states[pid].max_fanout = design_max_fanout;
  pin_states[pid].last_limit_master = kInvalidId;
  if (pid < clk_nodes.size()) {
    clk_nodes[pid] = ClockNodeState{};
  }
}

void IstaIncBackend::ensureSlotCapacities() {
  const uint32_t np = design.numPinSlots();
  if (pin_states.size() < np) {
    const size_t old_sz = pin_states.size();
    pin_states.resize(np);
    if (clk_nodes.size() < np) clk_nodes.resize(np);
    for (size_t i = old_sz; i < np; ++i) {
      initFreshPinState(static_cast<PinId>(i));
    }
  } else {
    if (pin_states.size() > np) {
      pin_states.resize(np);
      std::erase_if(slew_viol_pins, [np](PinId pid) { return pid >= np; });
    }
    if (clk_nodes.size() != np) {
      clk_nodes.resize(np);
    }
  }
  const uint32_t nn = design.numNetSlots();
  if (net_caches.size() != nn) {
    if (net_caches.size() > nn) {
      std::erase_if(cap_viol_nets, [nn](NetId nid) { return nid >= nn; });
      std::erase_if(fo_viol_nets, [nn](NetId nid) { return nid >= nn; });
    }
    net_caches.resize(nn);
  }
}

// Synchronize live Liberty port electrical limits (max_cap/max_slew/max_fanout) whenever
// a cell's master changes or a new cell is inserted. Live 2D setup/hold check margins
// are evaluated directly via CheckDelayCalculator in evalEndpointRequired().
void IstaIncBackend::syncPinMasterState(PinId pid) {
  if (pid >= pin_states.size() || !design.isPinAlive(pid) || design.pinIsIoPort(pid)) return;
  auto& ps = pin_states[pid];
  const InstId iid = design.pinInst(pid);
  if (iid == kInvalidId || !design.isInstAlive(iid)) return;
  const MasterId mid = design.instMaster(iid);
  if (mid == ps.last_limit_master) return;
  if (mid >= master_models.size() || !master_models[mid].valid) return;
  const auto& mm = master_models[mid];
  ps.max_slew_s = ps.sdc_max_slew_s;
  ps.max_cap_f = ps.sdc_max_cap_f;
  ps.max_fanout = ps.sdc_max_fanout;
  auto pit = mm.ports.find(std::string(design.pinTermName(pid)));
  if (pit != mm.ports.end()) {
    ps.max_slew_s = std::min(ps.max_slew_s, pit->second.max_slew_s);
    ps.max_cap_f = std::min(ps.max_cap_f, pit->second.max_cap_f);
    ps.max_fanout = std::min(ps.max_fanout, pit->second.max_fanout);
  }
  ps.last_limit_master = mid;
  if (ps.is_endpoint && (mm.is_sequential || mm.is_clock_gating)) {
    evalEndpointRequired(pid);
  }
}

void IstaIncBackend::populateArcLanesFromCell(const ista::LibertyCell& cell, MasterModel& mm,
                                                bool only_min_corner) {
  std::map<std::pair<std::string, std::string>, size_t> arc_idx_map;
  for (size_t i = 0; i < mm.arcs.size(); ++i) {
    arc_idx_map[{mm.arcs[i].in_term, mm.arcs[i].out_term}] = i;
  }

  auto& mut_cell = const_cast<ista::LibertyCell&>(cell);
  for (auto& mut_arc : mut_cell.get_cell_arc_list()) {
    if (mut_arc.get_is_disable_arc() || mut_arc.get_is_clear_preset_arc()) continue;
    const std::string src = mut_arc.get_source_port();
    const std::string snk = mut_arc.get_sink_port();
    if (src.empty() || snk.empty()) continue;

    size_t idx = 0;
    auto ait = arc_idx_map.find({src, snk});
    if (ait == arc_idx_map.end()) {
      idx = mm.arcs.size();
      CellArcModel cam;
      cam.in_term = src;
      cam.out_term = snk;
      cam.is_clock_arc = mut_arc.get_is_clock_arc();
      mm.arcs.push_back(std::move(cam));
      arc_idx_map[{src, snk}] = idx;
    } else {
      idx = ait->second;
    }

    const auto atype = mut_arc.analysisType();
    const bool for_late = !only_min_corner &&
                          (atype == ista::AnalysisType::kNone || atype == ista::AnalysisType::kMax);
    const bool for_early = only_min_corner ||
                           (atype == ista::AnalysisType::kNone || atype == ista::AnalysisType::kMin);

    if (only_min_corner) {
      mm.arcs[idx].lanes[1].clear();
    }

    for (auto& mt : mut_arc.get_timing_arc_list()) {
      if (mt.isRetaining()) continue;
      ArcTablePair pair;
      pair.raw_arc = &mt;
      pair.sense = mt.get_sense();
      pair.time_scale = mt.get_time_unit_scale() > 0.0 ? mt.get_time_unit_scale() : 1.0;
      pair.cap_scale = mt.get_cap_unit_scale() > 0.0 ? mt.get_cap_unit_scale() : 1.0;
      pair.slew_derate = mt.get_slew_derate() > 0.0 ? mt.get_slew_derate() : 1.0;
      pair.slew_span_rise = std::max(0.05, mt.get_slew_upper_threshold_pct_rise() -
                                               mt.get_slew_lower_threshold_pct_rise());
      pair.slew_span_fall = std::max(0.05, mt.get_slew_upper_threshold_pct_fall() -
                                               mt.get_slew_lower_threshold_pct_fall());
      for (int r = 0; r < 2; ++r) {
        const auto tr = (r == 0) ? ista::TransType::kRise : ista::TransType::kFall;
        auto dit = mt.get_delay_table_map().find(tr);
        if (dit != mt.get_delay_table_map().end() && !dit->second.get_value_list().empty()) {
          pair.has_delay[r] = true;
          pair.delay_tbl[r] = dit->second;
        }
        auto sit = mt.get_slew_table_map().find(tr);
        if (sit != mt.get_slew_table_map().end() && !sit->second.get_value_list().empty()) {
          pair.has_slew[r] = true;
          pair.slew_tbl[r] = sit->second;
        }
      }
      if (for_late) mm.arcs[idx].lanes[0].push_back(pair);
      if (for_early) mm.arcs[idx].lanes[1].push_back(pair);
    }
  }
}

float IstaIncBackend::estimateDriveResFromModel(const MasterModel& mm, int corner) {
  double sum_r = 0.0;
  int cnt = 0;
  for (const auto& cam : mm.arcs) {
    if (cam.is_clock_arc) continue;
    for (const auto& lane : cam.lanes[corner]) {
      for (int r = 0; r < 2; ++r) {
        if (!lane.has_slew[r]) continue;
        const float s1 = evalIstaTableSi(lane.slew_tbl[r], 20e-12, 2e-15,
                                         lane.time_scale, lane.cap_scale);
        const float s2 = evalIstaTableSi(lane.slew_tbl[r], 20e-12, 22e-15,
                                         lane.time_scale, lane.cap_scale);
        if (std::isfinite(s1) && std::isfinite(s2) && s2 > s1) {
          const double r_est = double(s2 - s1) / (20e-15 * 1.5);
          if (r_est > 1.0 && r_est < 1e7) {
            sum_r += r_est;
            ++cnt;
          }
        }
      }
    }
  }
  return cnt > 0 ? static_cast<float>(sum_r / cnt) : 0.0f;
}

void IstaIncBackend::buildMasterModels() {
  const uint32_t nm = design.numMasters();
  master_models.assign(nm, {});
  equiv_groups.clear();
  if (!max_db) return;

  auto& max_lib = max_db->liberty();
  ista::LibertyLibrary* min_lib =
      owned_min_liberty ? owned_min_liberty.get()
                        : (min_db ? &min_db->liberty() : nullptr);
  dual_corner = (min_lib != nullptr);

  // Library RC slew factor: ln(upper_pct / lower_pct) / slew_derate (fallback for non-DMP nets)
  {
    const double lo = normalizeThresholdPct(max_lib.get_slew_lower_threshold_pct_rise(), 0.2);
    const double hi = normalizeThresholdPct(max_lib.get_slew_upper_threshold_pct_rise(), 0.8);
    const double derate = max_lib.get_slew_derate_from_library() > 0.0
                              ? max_lib.get_slew_derate_from_library()
                              : 1.0;
    if (lo > 0.0 && hi > lo && hi < 1.0) {
      rc_slew_factor = static_cast<float>(std::log(hi / lo) / derate);
    } else {
      rc_slew_factor = 2.1972f;
    }
  }

  const float lib_def_max_slew =
      max_lib.get_default_max_transition().has_value()
          ? static_cast<float>(*max_lib.get_default_max_transition() * 1e-9)
          : kPosInf;
  const float lib_def_max_fanout =
      max_lib.get_default_max_fanout().has_value()
          ? static_cast<float>(*max_lib.get_default_max_fanout())
          : kPosInf;

  for (MasterId mid = 0; mid < nm; ++mid) {
    const std::string mname(design.masterName(mid));
    auto cit = max_lib.get_cell_map().find(mname);
    if (cit == max_lib.get_cell_map().end()) continue;

    auto& cell = cit->second;
    auto& mm = master_models[mid];
    mm.valid = true;
    mm.is_sequential = cell.get_is_sequential();
    mm.is_clock_gating = cell.get_is_clock_gating();
    mm.is_macro = cell.get_is_macro();
    mm.leakage_w = cell.get_leakage_power() * 1e-3;  // mW -> W
    mm.lib_area = cell.get_area();
    mm.lib_name = cell.get_library_name();

    // Receiver waveform thresholds for real iSTA DmpDelayCalculator::receiverResponse
    mm.in_thr_rise = normalizeThresholdPct(cell.get_input_threshold_pct_rise(), 0.5);
    mm.in_thr_fall = normalizeThresholdPct(cell.get_input_threshold_pct_fall(), 0.5);
    mm.slew_lo_rise = normalizeThresholdPct(cell.get_slew_lower_threshold_pct_rise(), 0.2);
    mm.slew_hi_rise = normalizeThresholdPct(cell.get_slew_upper_threshold_pct_rise(), 0.8);
    mm.slew_lo_fall = normalizeThresholdPct(cell.get_slew_lower_threshold_pct_fall(), 0.2);
    mm.slew_hi_fall = normalizeThresholdPct(cell.get_slew_upper_threshold_pct_fall(), 0.8);
    mm.slew_derate = (cell.get_slew_derate_from_library() > 0.0)
                         ? cell.get_slew_derate_from_library()
                         : (max_lib.get_slew_derate_from_library() > 0.0
                                ? max_lib.get_slew_derate_from_library()
                                : 1.0);

    int sig_in = 0;
    int sig_out = 0;
    std::string single_in_name;
    std::string single_out_name;
    uint32_t max_stack = 1;

    for (auto& [pname, mp] : cell.get_port_map()) {
      PortModel pm;
      pm.name = pname;
      pm.is_input = mp.get_is_input();
      pm.is_output = mp.get_is_output();
      pm.is_clock = mp.get_is_clock();
      pm.fanout_load = static_cast<float>(mp.get_fanout_load());
      if (mp.get_max_transition().has_value()) {
        pm.max_slew_s = static_cast<float>(*mp.get_max_transition() * 1e-9);
      } else {
        pm.max_slew_s = lib_def_max_slew;
      }
      if (mp.get_max_capacitance().has_value()) {
        pm.max_cap_f = static_cast<float>(*mp.get_max_capacitance() * 1e-12);
      }
      if (mp.get_max_fanout().has_value()) {
        pm.max_fanout = static_cast<float>(*mp.get_max_fanout());
      } else {
        pm.max_fanout = lib_def_max_fanout;
      }

      const float base_cap_f = static_cast<float>(mp.get_capacitance() * 1e-12);
      const auto& tcap = mp.get_trans_capacitance_map();
      for (int m = 0; m < 2; ++m) {
        const auto am = (m == 0) ? ista::AnalysisType::kMax : ista::AnalysisType::kMin;
        if (m == 1 && tcap.contains(ista::AnalysisType::kMin)) dual_corner = true;
        for (int r = 0; r < 2; ++r) {
          const auto tr = (r == 0) ? ista::TransType::kRise : ista::TransType::kFall;
          float val = base_cap_f;
          auto mit = tcap.find(am);
          if (mit != tcap.end()) {
            auto tit = mit->second.find(tr);
            if (tit != mit->second.end()) val = static_cast<float>(tit->second * 1e-12);
          }
          pm.cap_f[m][r] = val;
        }
      }

      if (pm.is_input && !pm.is_clock) {
        ++sig_in;
        single_in_name = pname;
      }
      if (pm.is_output) {
        ++sig_out;
        single_out_name = pname;
        if (!mp.get_three_state_expression().get_is_empty()) {
          mm.is_three_state = true;
        }
        const auto& expr = mp.get_function_expression();
        max_stack = std::max(max_stack, computeStackDepthFromExpr(expr));
        for (const auto& t : expr.get_term_list()) {
          LogicTermToken tok;
          tok.op = static_cast<LogicTermToken::Op>(static_cast<int>(t.get_operation_type()));
          tok.port_name = t.get_port_name();
          pm.func_tokens.push_back(std::move(tok));
        }
      }
      mm.ports[pname] = std::move(pm);
    }
    mm.stack_depth = max_stack;

    // Classify pure single-input buffer vs inverter using LogicExpression
    if (!mm.is_sequential && !mm.is_clock_gating && !mm.is_macro && !mm.is_three_state &&
        sig_in == 1 && sig_out == 1) {
      const auto& expr = cell.get_port_map().at(single_out_name).get_function_expression();
      auto v0 = expr.evaluate_constant({{single_in_name, false}});
      auto v1 = expr.evaluate_constant({{single_in_name, true}});
      if (v0.has_value() && v1.has_value()) {
        if (!*v0 && *v1) mm.is_buffer = true;
        if (*v0 && !*v1) mm.is_inverter = true;
      }
    }

    // Bind live TimingCheckArc* pointers for exact 2D CheckDelayCalculator evaluation
    bool saw_rise_clk_check = false;
    bool saw_fall_clk_check = false;
    bool has_setup_margin = false;
    bool has_hold_margin = false;
    for (auto& chk : cell.get_check_arc_list()) {
      mm.check_arcs[0].push_back(&chk);
      const auto ct = chk.get_check_type();
      if (ct == ista::TimingCheckType::kSetup ||
          ct == ista::TimingCheckType::kClockGatingSetup) {
        if (!chk.get_data_port().empty()) mm.check_data_ports.insert(chk.get_data_port());
        if (chk.get_clock_trans_type() == ista::TransType::kFall) saw_fall_clk_check = true;
        else if (chk.get_clock_trans_type() == ista::TransType::kRise) saw_rise_clk_check = true;
      } else if (ct == ista::TimingCheckType::kHold ||
                 ct == ista::TimingCheckType::kClockGatingHold) {
        if (!chk.get_data_port().empty()) mm.check_data_ports.insert(chk.get_data_port());
      } else if (ct == ista::TimingCheckType::kRecovery ||
                 ct == ista::TimingCheckType::kRemoval) {
        if (!chk.get_data_port().empty()) mm.async_check_data_ports.insert(chk.get_data_port());
      }
    }
    if (mm.is_sequential && !mm.is_clock_gating) {
      if (saw_fall_clk_check && !saw_rise_clk_check) {
        mm.is_falling_edge = true;
      } else if (!saw_rise_clk_check) {
        for (const auto& raw_arc : cell.get_cell_arc_list()) {
          auto& ma = const_cast<ista::TimingCellArc&>(raw_arc);
          if (!ma.get_is_clock_arc()) continue;
          for (const auto& ta : ma.get_timing_arc_list()) {
            if (ta.get_trigger_trans_type() == ista::TransType::kFall) saw_fall_clk_check = true;
            else if (ta.get_trigger_trans_type() == ista::TransType::kRise) saw_rise_clk_check = true;
          }
        }
        if (saw_fall_clk_check && !saw_rise_clk_check) mm.is_falling_edge = true;
      }
    }

    // Nominal fallback check margins (computed via real CheckDelayCalculator at typ slews)
    const RiseFall nominal_clk_rf = mm.is_falling_edge ? RiseFall::kFall : RiseFall::kRise;
    for (const auto& dp : mm.check_data_ports) {
      const float sm = std::max(
          evalEndpointCheckSec(mm, dp, false, false, nominal_clk_rf, RiseFall::kRise, 60e-12f, 80e-12f, 0),
          evalEndpointCheckSec(mm, dp, false, false, nominal_clk_rf, RiseFall::kFall, 60e-12f, 80e-12f, 0));
      if (std::isfinite(sm)) {
        mm.setup_margin_s = has_setup_margin ? std::max(mm.setup_margin_s, sm) : sm;
        has_setup_margin = true;
      }
      const float hm = std::max(
          evalEndpointCheckSec(mm, dp, true, false, nominal_clk_rf, RiseFall::kRise, 60e-12f, 80e-12f, 0),
          evalEndpointCheckSec(mm, dp, true, false, nominal_clk_rf, RiseFall::kFall, 60e-12f, 80e-12f, 0));
      if (std::isfinite(hm)) {
        mm.hold_margin_s = has_hold_margin ? std::max(mm.hold_margin_s, hm) : hm;
        has_hold_margin = true;
      }
    }

    populateArcLanesFromCell(cell, mm, /*only_min_corner=*/false);
    for (const auto& raw_arc : cell.get_cell_arc_list()) {
      if (raw_arc.analysisType() == ista::AnalysisType::kMin) dual_corner = true;
    }

    // Apply separate min-corner Liberty library (cell delay arcs + hold check arcs + pin caps)
    if (min_lib) {
      auto min_cit = min_lib->get_cell_map().find(mname);
      if (min_cit != min_lib->get_cell_map().end()) {
        auto& mcell = min_cit->second;
        for (auto& [pname, mp] : mcell.get_port_map()) {
          auto pit = mm.ports.find(pname);
          if (pit == mm.ports.end()) continue;
          const float mcap = static_cast<float>(mp.get_capacitance() * 1e-12);
          const auto& mtc = mp.get_trans_capacitance_map();
          for (int r = 0; r < 2; ++r) {
            const auto tr = (r == 0) ? ista::TransType::kRise : ista::TransType::kFall;
            float v = mcap;
            if (auto it = mtc.find(ista::AnalysisType::kMin); it != mtc.end()) {
              if (auto jt = it->second.find(tr); jt != it->second.end())
                v = static_cast<float>(jt->second * 1e-12);
            } else if (auto it2 = mtc.find(ista::AnalysisType::kMax); it2 != mtc.end()) {
              if (auto jt2 = it2->second.find(tr); jt2 != it2->second.end())
                v = static_cast<float>(jt2->second * 1e-12);
            }
            pit->second.cap_f[1][r] = v;
          }
        }
        populateArcLanesFromCell(mcell, mm, /*only_min_corner=*/true);
        for (auto& mchk : mcell.get_check_arc_list()) {
          mm.check_arcs[1].push_back(&mchk);
        }
      }
    }

    mm.drive_res_ohm[0] = estimateDriveResFromModel(mm, 0);
    mm.drive_res_ohm[1] = estimateDriveResFromModel(mm, 1);

    mm.equiv_sig = buildCanonicalEquivSignature(cell);
    if (!mm.equiv_sig.empty()) {
      equiv_groups[mm.equiv_sig].push_back(mid);
    }
  }
}

void IstaIncBackend::pullSdcAndAuthoritativeBoundaries() {
  ensureSlotCapacities();
  startpoints.clear();
  endpoints.clear();
  primary_clk_period_s = 0.0f;
  design_max_slew_s = kPosInf;
  design_max_cap_f = kPosInf;
  design_max_fanout = kPosInf;

  if (!max_db) return;
  const auto& sdc = max_db->sdc();
  const auto& graph = max_db->graph();

  // 1. Primary clock period & design electrical limits
  for (const auto& [cname, clk] : sdc.get_clock_map()) {
    (void)cname;
    const float period_s = static_cast<float>(clk.get_period() * 1e-9);
    if (period_s > 0.0f && (primary_clk_period_s == 0.0f || period_s < primary_clk_period_s)) {
      primary_clk_period_s = period_s;
    }
  }
  if (auto lim = sdc.electricalLimits().limit(ista::ElectricalRule::kTransition, "", false, "",
                                              "", false, ista::TransType::kRise)) {
    design_max_slew_s = static_cast<float>(*lim * 1e-9);
  }
  if (auto lim = sdc.electricalLimits().limit(ista::ElectricalRule::kCapacitance, "", false, "",
                                              "", false, ista::TransType::kRise)) {
    design_max_cap_f = static_cast<float>(*lim * 1e-12);
  }
  if (sdc.get_max_fanout().has_value()) {
    design_max_fanout = static_cast<float>(*sdc.get_max_fanout());
  }
  if (std::isfinite(override_max_fanout) && override_max_fanout > 0.0f) {
    design_max_fanout = std::min(design_max_fanout, override_max_fanout);
  }
  // Sync SDC set_dont_touch constraints directly into DesignView
  for (const std::string& iname : sdc.dontTouchInsts()) {
    const InstId iid = design.findInst(iname);
    if (iid != kInvalidId) design.setDontTouchInst(iid, true);
  }
  for (const std::string& nname : sdc.dontTouchNets()) {
    const NetId nid = design.findNet(nname);
    if (nid != kInvalidId) design.setDontTouchNet(nid, true);
  }

  auto fullPinName = [&](PinId pid) -> std::string {
    if (design.pinIsIoPort(pid)) return std::string(design.pinName(pid));
    const InstId iid = design.pinInst(pid);
    if (iid == kInvalidId) return "";
    return std::string(design.instName(iid)) + ":" + std::string(design.pinTermName(pid));
  };

  const uint32_t np = design.numPinSlots();
  for (PinId pid = 0; pid < np; ++pid) {
    if (!design.isPinAlive(pid)) continue;
    auto& ps = pin_states[pid];
    ps.is_startpoint = false;
    ps.is_endpoint = false;
    ps.is_async_check_endpoint = false;
    ps.is_clock = false;
    ps.capture_clk_pin = kInvalidId;
    ps.startpoint_clk_pin = kInvalidId;
    ps.has_capture_req_base = false;
    ps.has_hold_req_base = false;
    ps.max_slew_s = design_max_slew_s;
    ps.max_cap_f = design_max_cap_f;
    ps.max_fanout = design_max_fanout;
    ps.sdc_max_slew_s = design_max_slew_s;
    ps.sdc_max_cap_f = design_max_cap_f;
    ps.sdc_max_fanout = design_max_fanout;
    ps.last_limit_master = kInvalidId;

    const std::string fname = fullPinName(pid);
    const bool is_io = design.pinIsIoPort(pid);
    const InstId iid = design.pinInst(pid);
    const MasterId mid = (iid != kInvalidId) ? design.instMaster(iid) : kInvalidId;
    const MasterModel* mm = (mid < master_models.size() && master_models[mid].valid)
                                ? &master_models[mid]
                                : nullptr;

    // SDC pin/port electrical limits
    if (auto lim = sdc.electricalLimits().limit(ista::ElectricalRule::kTransition, fname, is_io,
                                                "", "", false, ista::TransType::kRise)) {
      ps.sdc_max_slew_s = std::min(ps.sdc_max_slew_s, static_cast<float>(*lim * 1e-9));
    }
    if (auto lim = sdc.electricalLimits().limit(ista::ElectricalRule::kCapacitance, fname, is_io,
                                                "", "", false, ista::TransType::kRise)) {
      ps.sdc_max_cap_f = std::min(ps.sdc_max_cap_f, static_cast<float>(*lim * 1e-12));
    }
    ps.max_slew_s = ps.sdc_max_slew_s;
    ps.max_cap_f = ps.sdc_max_cap_f;
    ps.max_fanout = ps.sdc_max_fanout;
    ps.last_limit_master = mid;

    if (mm) {
      auto pit = mm->ports.find(std::string(design.pinTermName(pid)));
      if (pit != mm->ports.end()) {
        ps.max_slew_s = std::min(ps.max_slew_s, pit->second.max_slew_s);
        ps.max_cap_f = std::min(ps.max_cap_f, pit->second.max_cap_f);
        ps.max_fanout = std::min(ps.max_fanout, pit->second.max_fanout);
        if (pit->second.is_clock) ps.is_clock = true;
      }
    }

    const NetId nid = design.pinNet(pid);
    if (nid != kInvalidId && design.isClockNet(nid)) ps.is_clock = true;

    const ista::TimingPoint* tp = nullptr;
    auto tpit = graph.points().find(fname);
    if (tpit != graph.points().end()) {
      tp = &tpit->second;
      if (tp->get_is_clock_point()) ps.is_clock = true;
    }

    // External port loads from SDC
    if (is_io && (design.pinDir(pid) == PinDir::kOutput || design.pinDir(pid) == PinDir::kInout)) {
      auto pcit = sdc.get_port_constraint_map().find(fname);
      if (pcit != sdc.get_port_constraint_map().end()) {
        for (int m = 0; m < 2; ++m) {
          const auto am = (m == 0) ? ista::AnalysisType::kMax : ista::AnalysisType::kMin;
          for (int r = 0; r < 2; ++r) {
            const auto tr = (r == 0) ? ista::TransType::kRise : ista::TransType::kFall;
            const double ld = pcit->second.get_load(am, tr);
            if (std::isfinite(ld) && ld > 0.0) {
              ps.ext_load_f[m][r] = static_cast<float>(ld * 1e-12);
            }
          }
        }
      }
    }

    // Classify Startpoints: primary input ports & sequential cell output pins
    if (is_io && design.pinDir(pid) == PinDir::kInput && !ps.is_clock) {
      ps.is_startpoint = true;
      float arr[2][2] = {{kNegInf, kNegInf}, {kPosInf, kPosInf}};
      float slw[2][2] = {{default_in_slew_s, default_in_slew_s},
                         {default_in_slew_s, default_in_slew_s}};
      bool has_sdc_in_delay = false;
      auto pcit = sdc.get_port_constraint_map().find(fname);
      if (pcit != sdc.get_port_constraint_map().end()) {
        for (int m = 0; m < 2; ++m) {
          const auto am = (m == 0) ? ista::AnalysisType::kMax : ista::AnalysisType::kMin;
          for (int r = 0; r < 2; ++r) {
            const auto tr = (r == 0) ? ista::TransType::kRise : ista::TransType::kFall;
            const auto& idels = pcit->second.get_input_delays(am, tr);
            if (!idels.empty()) {
              double best = (m == 0) ? -1e30 : 1e30;
              for (const auto* d : idels) {
                best = (m == 0) ? std::max(best, d->get_delay())
                                : std::min(best, d->get_delay());
              }
              if (std::abs(best) < 1e20) {
                arr[m][r] = static_cast<float>(best * 1e-9);
                has_sdc_in_delay = true;
              }
            }
            const double tr_ns = pcit->second.get_input_transition(am, tr);
            if (std::isfinite(tr_ns) && tr_ns > 0.0) {
              slw[m][r] = static_cast<float>(tr_ns * 1e-9);
            }
          }
        }
      }
      if (tp && has_sdc_in_delay) {
        for (int m = 0; m < 2; ++m) {
          const auto am = (m == 0) ? ista::AnalysisType::kMax : ista::AnalysisType::kMin;
          auto mit = tp->get_path_state_map().find(am);
          if (mit == tp->get_path_state_map().end()) continue;
          for (const auto& [src_t, tr_map] : mit->second) {
            (void)src_t;
            for (int r = 0; r < 2; ++r) {
              const auto tr = (r == 0) ? ista::TransType::kRise : ista::TransType::kFall;
              auto rit = tr_map.find(tr);
              if (rit == tr_map.end()) continue;
              for (const auto& [tag, state] : rit->second) {
                (void)tag;
                const float a_s = static_cast<float>(state.get_arrival() * 1e-9);
                const float s_s = static_cast<float>(state.get_slew() * 1e-9);
                if (std::isfinite(a_s)) arr[m][r] = a_s;
                if (std::isfinite(s_s) && s_s > 0.0f) slw[m][r] = s_s;
              }
            }
          }
        }
      }
      for (int m = 0; m < 2; ++m) {
        for (int r = 0; r < 2; ++r) {
          ps.launch_arrival[m][r] = arr[m][r];
          ps.launch_slew[m][r] = slw[m][r];
        }
      }
      startpoints.push_back(pid);
    } else if (!is_io && mm && mm->is_clock_gating && design.pinDir(pid) == PinDir::kOutput) {
      ps.is_clock = true;
    } else if (!is_io && mm && mm->is_sequential && design.pinDir(pid) == PinDir::kOutput) {
      float base_launch[2][2] = {{0.0f, 0.0f}, {0.0f, 0.0f}};
      float base_slew[2][2] = {{default_in_slew_s, default_in_slew_s},
                               {default_in_slew_s, default_in_slew_s}};
      float clk_per = primary_clk_period_s;
      PinId ck_pin = kInvalidId;
      bool has_active_sdc_clk = false;
      const bool has_sta_graph = !graph.points().empty() && !sdc.get_clock_map().empty();
      for (PinId sib : design.instPins(iid)) {
        auto sit = mm->ports.find(std::string(design.pinTermName(sib)));
        if (sit != mm->ports.end() && sit->second.is_clock) {
          ck_pin = sib;
          auto ctp = graph.points().find(fullPinName(sib));
          if (ctp != graph.points().end()) {
            for (const auto& [cname, cstate] : ctp->second.get_clock_state_map()) {
              if (cstate.is_source_path_only) continue;
              has_active_sdc_clk = true;
              auto clkit = sdc.get_clock_map().find(cname);
              if (clkit != sdc.get_clock_map().end() && clkit->second.get_period() > 0.0) {
                clk_per = static_cast<float>(clkit->second.get_period() * 1e-9);
              }
              const auto edge_tr =
                  mm->is_falling_edge ? ista::TransType::kFall : ista::TransType::kRise;
              if (auto v = cstate.arrival(ista::AnalysisType::kMax, edge_tr)) {
                if (std::isfinite(*v)) {
                  base_launch[0][0] = base_launch[0][1] = static_cast<float>(*v * 1e-9);
                }
              } else if (auto vr = cstate.arrival(ista::AnalysisType::kMax, ista::TransType::kRise)) {
                if (std::isfinite(*vr)) {
                  const float off = mm->is_falling_edge ? (0.5f * clk_per) : 0.0f;
                  base_launch[0][0] = base_launch[0][1] = static_cast<float>(*vr * 1e-9) + off;
                }
              }
              if (auto v = cstate.arrival(ista::AnalysisType::kMin, ista::TransType::kRise)) {
                if (std::isfinite(*v)) {
                  base_launch[1][0] = base_launch[1][1] = static_cast<float>(*v * 1e-9);
                }
              } else if (auto v = cstate.arrival(ista::AnalysisType::kMin, edge_tr)) {
                if (std::isfinite(*v)) {
                  base_launch[1][0] = base_launch[1][1] = static_cast<float>(*v * 1e-9);
                }
              }
              if (auto s = cstate.slew(ista::AnalysisType::kMax, edge_tr)) {
                if (std::isfinite(*s) && *s >= 0.0) {
                  base_slew[0][0] = base_slew[0][1] = static_cast<float>(*s * 1e-9);
                }
              }
              if (auto s = cstate.slew(ista::AnalysisType::kMin, edge_tr)) {
                if (std::isfinite(*s) && *s >= 0.0) {
                  base_slew[1][0] = base_slew[1][1] = static_cast<float>(*s * 1e-9);
                }
              }
            }
          }
        }
      }
      if (has_sta_graph && !has_active_sdc_clk) continue;
      ps.is_startpoint = true;
      ps.startpoint_clk_pin = ck_pin;
      ps.launch_edge_offset_s = mm->is_falling_edge ? (0.5f * clk_per) : 0.0f;
      for (int m = 0; m < 2; ++m) {
        for (int r = 0; r < 2; ++r) {
          ps.launch_arrival[m][r] = base_launch[m][r];
          ps.launch_slew[m][r] = base_slew[m][r];
        }
      }
      startpoints.push_back(pid);
    }

    // Classify Endpoints: constrained primary output ports & sequential/ICG data/async pins
    if (is_io && design.pinDir(pid) == PinDir::kOutput && !ps.is_clock) {
      auto pcit = sdc.get_port_constraint_map().find(fname);
      bool has_sdc_out_delay = false;
      float req_late_arr[2] = {kPosInf, kPosInf};
      float req_early_arr[2] = {kNegInf, kNegInf};
      if (pcit != sdc.get_port_constraint_map().end()) {
        for (int m = 0; m < 2; ++m) {
          const auto am = (m == 0) ? ista::AnalysisType::kMax : ista::AnalysisType::kMin;
          for (int r = 0; r < 2; ++r) {
            const auto tr = (r == 0) ? ista::TransType::kRise : ista::TransType::kFall;
            const auto& odels = pcit->second.get_output_delays(am, tr);
            if (!odels.empty()) {
              double best_od = (m == 0) ? -1e30 : 1e30;
              std::string ref_clk;
              for (const auto* d : odels) {
                if ((m == 0 && d->get_delay() > best_od) ||
                    (m == 1 && d->get_delay() < best_od)) {
                  best_od = d->get_delay();
                  ref_clk = d->get_clock_name();
                }
              }
              float period_s = primary_clk_period_s;
              if (!ref_clk.empty()) {
                auto cit = sdc.get_clock_map().find(ref_clk);
                if (cit != sdc.get_clock_map().end()) {
                  period_s = static_cast<float>(cit->second.get_period() * 1e-9);
                }
              }
              has_sdc_out_delay = true;
              if (m == 0) {
                req_late_arr[r] = period_s - static_cast<float>(best_od * 1e-9);
              } else {
                req_early_arr[r] = -static_cast<float>(best_od * 1e-9);
              }
            }
          }
        }
      }
      if (has_sdc_out_delay) {
        ps.is_endpoint = true;
        ps.endpoint_required[0][0] = req_late_arr[0];
        ps.endpoint_required[0][1] = req_late_arr[1];
        ps.endpoint_required[1][0] = req_early_arr[0];
        ps.endpoint_required[1][1] = req_early_arr[1];
        endpoints.push_back(pid);
      }
    } else if (!is_io && mm && (mm->is_sequential || mm->is_clock_gating) &&
               design.pinDir(pid) == PinDir::kInput && !ps.is_clock) {
      const std::string tname(design.pinTermName(pid));
      const bool is_sync_check_pin =
          mm->check_data_ports.empty() || mm->check_data_ports.count(tname) > 0;
      const bool is_async_check_pin =
          !is_sync_check_pin && mm->async_check_data_ports.count(tname) > 0;
      if (!is_sync_check_pin && !is_async_check_pin) continue;

      float cap_clk_lat_early = 0.0f;
      float cap_clk_lat_late = 0.0f;
      float cap_clk_slew_late = default_in_slew_s;
      float cap_clk_slew_early = default_in_slew_s;
      float clk_per = primary_clk_period_s;
      float setup_unc = 0.0f;
      float hold_unc = 0.0f;
      PinId ck_pin = kInvalidId;
      bool has_active_sdc_clk = false;
      const bool has_sta_graph = !graph.points().empty() && !sdc.get_clock_map().empty();
      const auto edge_tr = mm->is_falling_edge ? ista::TransType::kFall : ista::TransType::kRise;

      for (PinId sib : design.instPins(iid)) {
        auto sit = mm->ports.find(std::string(design.pinTermName(sib)));
        if (sit != mm->ports.end() && sit->second.is_clock) {
          ck_pin = sib;
          auto ctp = graph.points().find(fullPinName(sib));
          if (ctp != graph.points().end()) {
            for (const auto& [cname, cstate] : ctp->second.get_clock_state_map()) {
              if (cstate.is_source_path_only) continue;
              has_active_sdc_clk = true;
              auto clkit = sdc.get_clock_map().find(cname);
              if (clkit != sdc.get_clock_map().end()) {
                if (clkit->second.get_period() > 0.0) {
                  clk_per = static_cast<float>(clkit->second.get_period() * 1e-9);
                }
                setup_unc = static_cast<float>(clkit->second.get_setup_uncertainty() * 1e-9);
                hold_unc = static_cast<float>(clkit->second.get_hold_uncertainty() * 1e-9);
              }
              if (auto v = cstate.arrival(ista::AnalysisType::kMin, ista::TransType::kRise)) {
                if (std::isfinite(*v)) cap_clk_lat_early = static_cast<float>(*v * 1e-9);
              }
              if (auto v = cstate.arrival(ista::AnalysisType::kMax, ista::TransType::kRise)) {
                if (std::isfinite(*v)) cap_clk_lat_late = static_cast<float>(*v * 1e-9);
              }
              if (auto s = cstate.slew(ista::AnalysisType::kMax, edge_tr)) {
                if (std::isfinite(*s) && *s > 0.0) cap_clk_slew_late = static_cast<float>(*s * 1e-9);
              }
              if (auto s = cstate.slew(ista::AnalysisType::kMin, edge_tr)) {
                if (std::isfinite(*s) && *s > 0.0) cap_clk_slew_early = static_cast<float>(*s * 1e-9);
              }
            }
          }
        }
      }

      if (has_sta_graph && !has_active_sdc_clk) continue;
      const bool has_auth_req =
          (tp != nullptr && std::isfinite(tp->get_required()) && tp->get_required() < 1e20);
      if (has_sta_graph && !has_auth_req) continue;
      // Only activate async recovery/removal endpoints when authoritative iSTA checks them
      // (so primary-input false-pathed resets never pollute WNS/TNS).
      if (is_async_check_pin && !has_auth_req) continue;

      ps.is_endpoint = true;
      ps.is_async_check_endpoint = is_async_check_pin;
      ps.capture_clk_pin = ck_pin;
      ps.cap_clk_lat_late_s = cap_clk_lat_late;
      ps.cap_clk_lat_early_s = cap_clk_lat_early;
      ps.cap_clk_slew_late_s = cap_clk_slew_late;
      ps.cap_clk_slew_early_s = cap_clk_slew_early;

      // Read authoritative initial data slew on endpoint (if iSTA ran) to isolate pure
      // edge-capture base without double-counting the initial 2D CheckDelayCalculator value.
      float init_data_slew[2] = {default_in_slew_s, default_in_slew_s};
      if (tp) {
        auto mit = tp->get_path_state_map().find(ista::AnalysisType::kMax);
        if (mit != tp->get_path_state_map().end()) {
          for (const auto& [src_t, tr_map] : mit->second) {
            (void)src_t;
            for (int r = 0; r < 2; ++r) {
              const auto tr = (r == 0) ? ista::TransType::kRise : ista::TransType::kFall;
              auto rit = tr_map.find(tr);
              if (rit == tr_map.end()) continue;
              for (const auto& [tag, state] : rit->second) {
                (void)tag;
                if (std::isfinite(state.get_slew()) && state.get_slew() > 0.0) {
                  init_data_slew[r] = static_cast<float>(state.get_slew() * 1e-9);
                }
              }
            }
          }
        }
      }

      const RiseFall clk_rf = mm->is_falling_edge ? RiseFall::kFall : RiseFall::kRise;
      for (int r = 0; r < 2; ++r) {
        const RiseFall drf = (r == 0) ? RiseFall::kRise : RiseFall::kFall;
        const float init_setup_chk = evalEndpointCheckSec(
            *mm, tname, /*is_hold=*/false, is_async_check_pin, clk_rf, drf,
            cap_clk_slew_late, init_data_slew[r], 0);
        const float init_hold_chk = evalEndpointCheckSec(
            *mm, tname, /*is_hold=*/true, is_async_check_pin, clk_rf, drf,
            cap_clk_slew_early, init_data_slew[r], 1);
        if (has_auth_req) {
          const float auth_req = static_cast<float>(tp->get_required() * 1e-9);
          ps.capture_req_no_check_s[r] = auth_req - cap_clk_lat_late + init_setup_chk;
          ps.endpoint_required[0][r] = auth_req;
        } else {
          const float edge_per = mm->is_falling_edge ? (0.5f * clk_per) : clk_per;
          ps.capture_req_no_check_s[r] = edge_per - setup_unc;
          ps.endpoint_required[0][r] = ps.capture_req_no_check_s[r] + cap_clk_lat_late - init_setup_chk;
        }
        ps.hold_req_no_check_s[r] = hold_unc;
        ps.endpoint_required[1][r] = ps.hold_req_no_check_s[r] + cap_clk_lat_early + init_hold_chk;
      }
      ps.has_capture_req_base = true;
      ps.has_hold_req_base = true;
      endpoints.push_back(pid);
    }
  }

  // Pure-combinational fallback: if zero sequential endpoints and zero SDC set_output_delay
  if (endpoints.empty()) {
    const float req_late = (primary_clk_period_s > 0.0f) ? primary_clk_period_s : kPosInf;
    for (PinId pid = 0; pid < np; ++pid) {
      if (!design.isPinAlive(pid) || !design.pinIsIoPort(pid)) continue;
      auto& ps = pin_states[pid];
      if (ps.is_clock) continue;
      if (design.pinDir(pid) == PinDir::kInput) {
        for (int m = 0; m < 2; ++m) {
          for (int r = 0; r < 2; ++r) {
            if (!std::isfinite(ps.launch_arrival[m][r])) ps.launch_arrival[m][r] = 0.0f;
          }
        }
      } else if (design.pinDir(pid) == PinDir::kOutput) {
        ps.is_endpoint = true;
        ps.endpoint_required[0][0] = ps.endpoint_required[0][1] = req_late;
        ps.endpoint_required[1][0] = ps.endpoint_required[1][1] = 0.0f;
        endpoints.push_back(pid);
      }
    }
  }
}

namespace {

std::mutex& minLibCacheMutex() {
  static std::mutex m;
  return m;
}

std::unordered_map<std::string, std::shared_ptr<ista::LibertyLibrary>>& minLibCache() {
  static std::unordered_map<std::string, std::shared_ptr<ista::LibertyLibrary>> cache;
  return cache;
}

std::string buildMinLibCacheKey(const std::vector<std::string>& paths) {
  namespace fs = std::filesystem;
  std::string key;
  for (const auto& p : paths) {
    std::error_code ec;
    const fs::path cp = fs::weakly_canonical(p, ec);
    const std::string norm = ec ? p : cp.string();
    const uintmax_t sz = fs::file_size(p, ec);
    const uintmax_t safe_sz = ec ? 0 : sz;
    const auto mt = fs::last_write_time(p, ec);
    const int64_t mtime_ns = ec ? 0 : mt.time_since_epoch().count();
    key += norm;
    key += '|';
    key += std::to_string(safe_sz);
    key += '|';
    key += std::to_string(mtime_ns);
    key += ';';
  }
  return key;
}

}  // namespace

bool IstaIncBackend::loadMinCornerLibertyImpl(const std::vector<std::string>& min_lib_paths) {
  if (min_lib_paths.empty()) return false;

  const std::string cache_key = buildMinLibCacheKey(min_lib_paths);
  {
    std::lock_guard<std::mutex> lk(minLibCacheMutex());
    auto& cache = minLibCache();
    if (auto it = cache.find(cache_key); it != cache.end() && it->second) {
      owned_min_liberty = it->second;
      dual_corner = true;
      if (attached) {
        rebuildAll();
      }
      return true;
    }
  }

  auto min_lib = std::make_shared<ista::LibertyLibrary>();
  ista::Network dummy_net;
  ista::ReadLiberty reader(*min_lib, dummy_net);

  // Reuse iSTA's native ReadLiberty::readCell directly so min-corner libraries get exact
  // delay arcs, check arcs (hold/removal), waveform thresholds, and unit scales without
  // duplicating LibArc parsing logic (while bypassing iSTA's same-PVT restriction).
  std::vector<std::unique_ptr<idb::LibLibrary>> parsed_libs;
  std::vector<idb::LibLibrary*> raw_ptrs;
  parsed_libs.reserve(min_lib_paths.size());
  raw_ptrs.reserve(min_lib_paths.size());

  for (const auto& path : min_lib_paths) {
    idb::LibertyReader lib_reader(path.c_str());
    if (lib_reader.readLib() == 0U || lib_reader.linkLib() == 0U) return false;
    auto lib_ptr = lib_reader.takeLib();
    if (!lib_ptr) return false;
    raw_ptrs.push_back(lib_ptr.get());
    for (const auto& raw_cell : lib_ptr->get_cells()) {
      if (!raw_cell) continue;
      ista::LibertyCell lc = reader.readCell(raw_cell.get());
      for (auto& tca : lc.get_cell_arc_list()) {
        tca.setAnalysisType(ista::AnalysisType::kMin);
      }
      min_lib->get_cell_map()[lc.get_cell_name()] = std::move(lc);
    }
    parsed_libs.push_back(std::move(lib_ptr));
  }
  if (!raw_ptrs.empty()) {
    reader.readLibraryInfo(raw_ptrs);
  }

  {
    std::lock_guard<std::mutex> lk(minLibCacheMutex());
    auto& cache = minLibCache();
    if (cache.size() >= 8) {
      cache.clear();
    }
    cache[cache_key] = min_lib;
  }

  owned_min_liberty = std::move(min_lib);
  dual_corner = true;
  if (attached) {
    rebuildAll();
  }
  return true;
}

}  // namespace ieco

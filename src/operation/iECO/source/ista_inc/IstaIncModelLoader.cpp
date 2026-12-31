// SPDX-License-Identifier: MulanPSL-2.0
#include "IstaIncInternal.hpp"

#include <filesystem>
#include <mutex>
#include <iostream>

#include "graph/TimingStateQuery.hpp"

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

bool isHoldCheckType(ista::TimingCheckType type) {
  return type == ista::TimingCheckType::kHold ||
         type == ista::TimingCheckType::kRemoval ||
         type == ista::TimingCheckType::kClockGatingHold;
}

bool hasNonEmptyDelayTable(ista::TimingArc& variant) {
  for (auto& [_, tbl] : variant.get_delay_table_map()) {
    if (!tbl.get_value_list().empty()) return true;
  }
  return false;
}

bool hasNonEmptyCheckTable(ista::TimingCheckArc& check) {
  for (auto& variant : check.get_timing_arc_list()) {
    for (auto& [_, tbl] : variant.get_check_table_map()) {
      if (!tbl.get_value_list().empty()) return true;
    }
  }
  return false;
}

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
    // iSTA does not model statetable-only ICGs as latch/ff groups.
    const auto& groups = cell.get_sequential_groups();
    if (groups.empty() || out_ports.empty()) return "";
    std::string sig = "ICG|" + dir_sig;
    auto append_expr = [&](const ista::LogicExpression& expr) {
      for (const auto& t : expr.get_term_list()) {
        sig += std::to_string(static_cast<int>(t.get_operation_type())) + ":" +
               t.get_port_name() + ",";
      }
      sig += ";";
    };
    for (const auto& op : out_ports) {
      const auto& port = cell.get_port_map().at(op);
      if (port.get_function_expression().get_is_empty()) return "";
      sig += "|O:" + op + "=";
      append_expr(port.get_function_expression());
      sig += "TS=";
      append_expr(port.get_three_state_expression());
    }
    sig += "|A:";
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
    for (const auto& g : groups) {
      sig += g.is_latch ? "L:" : "F:";
      for (const auto& var : g.state_variables) sig += var + ",";
      sig += ";";
      for (const auto& [k, value] : g.raw_attributes) sig += "raw:" + k + "=" + value + ";";
      for (const auto& [k, expr] : g.expressions) {
        sig += k + "=";
        append_expr(expr);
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
  savePin(pid);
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
}

void IstaIncBackend::populateArcLanesFromCell(const ista::LibertyCell& cell, MasterModel& mm,
                                                bool only_min_corner) {
  std::map<std::pair<std::string, std::string>, size_t> arc_idx_map;
  for (size_t i = 0; i < mm.arcs.size(); ++i) {
    arc_idx_map[{mm.arcs[i].in_term, mm.arcs[i].out_term}] = i;
  }

  std::unordered_set<size_t> replaced;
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

    if (only_min_corner && replaced.insert(idx).second) mm.arcs[idx].lanes[1].clear();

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
                        : (min_db && min_db != max_db ? &min_db->liberty() : nullptr);
  dual_corner = false;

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
        dual_corner = true;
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
          if (ista_inc_detail::isHoldCheckType(mchk.get_check_type()) &&
              ista_inc_detail::hasNonEmptyCheckTable(mchk)) {
            mm.check_arcs[1].push_back(&mchk);
          }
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

std::string IstaIncBackend::fullPinName(PinId pin) const {
  if (pin == kInvalidId || !design.isPinAlive(pin)) return {};
  if (design.pinIsIoPort(pin)) return std::string(design.pinName(pin));
  return std::string(design.instName(design.pinInst(pin))) + ":" + std::string(design.pinTermName(pin));
}

void IstaIncBackend::rebuildThroughIndex() {
  through_cache.clear();
  const auto& network = max_db->network();
  const auto& sdc = max_db->sdc();
  if (network.netSegments().empty()) {
    through_index.rebuild(sdc, network);
    return;
  }
  // The hierarchy index requires every net object to be a linked segment.
  // Keep group positions intact and leave ECO-only nets to advanceTag().
  ista::Sdc linked;
  for (const auto& ex : sdc.get_path_exception_list()) {
    auto groups = ex.get_through_list();
    for (auto& group : groups) {
      auto objects = group.get_objects();
      std::erase_if(objects, [&](const auto& obj) {
        return obj.type == ista::ExceptionObjectType::kNet && !network.hasNet(obj.name);
      });
      group.set_objects(objects);
    }
    linked.get_path_exception_list().emplace_back().set_through_list(groups);
  }
  through_index.rebuild(linked, network);
}

IstaIncBackend::TagId IstaIncBackend::advanceTag(TagId id, PinId pin, RiseFall rf, PinId src) {
  if (!has_through_exceptions) return id;
  auto tag = tags.values[id];
  const auto key = std::tuple{tag.exc_state_id, pin, rf, src};
  auto [it, added] = through_cache.try_emplace(key);
  if (added) {
    const auto& network = max_db->network();
    const auto& sdc = max_db->sdc();
    const auto name = fullPinName(pin);
    const auto tr = toIstaRf(rf);
    const auto& old = exception_states.values[tag.exc_state_id];
    auto next = ista::ExceptionMatcher(sdc, network).advanceState(through_index, old, name, tr, fullPinName(src));

    // The linked network predates ECO insertion and reconnection. Match the
    // current physical objects at changed pins, ignoring stale net membership.
    const NetId net = design.pinNet(pin);
    const std::string net_name = net == kInvalidId ? "" : std::string(design.netName(net));
    auto linked = network.pins().find(name);
    if (linked == network.pins().end() || linked->second.get_net_name(network.strings()) != net_name) {
      using Kind = ista::ExceptionObjectType;
      const std::string inst = design.pinIsIoPort(pin) ? "" : std::string(design.instName(design.pinInst(pin)));
      for (size_t i = 0; i < next.size(); ++i) {
        const auto& groups = sdc.get_path_exception_list()[i].get_through_list();
        auto& pos = next[i];
        pos = old[i];
        while (pos >= 0 && static_cast<size_t>(pos) < groups.size()) {
          const auto& group = groups[pos];
          if (group.get_trans_type() != ista::TransType::kNone && group.get_trans_type() != tr) break;
          const auto& objects = group.get_objects();
          if (!objects.contains({Kind::kPin, name}) && !objects.contains({Kind::kPort, name}) &&
              !objects.contains({Kind::kCell, inst}) && !objects.contains({Kind::kNet, net_name})) break;
          ++pos;
        }
      }
    }
    it->second = exception_states.intern(next);
  }
  if (tag.exc_state_id == it->second) return id;
  tag.exc_state_id = it->second;
  return tags.intern(tag);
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

  sdc_revision = sdc.revision();
  clocks = {};
  clocks.intern("");
  tags = {};
  exception_states = {};
  exception_states.intern({});
  start_classes = {};
  start_classes.intern({});
  boundaries.clear();
  through_cache.clear();
  has_through_exceptions = false;
  bool path_delay = false;
  for (const auto& exception : sdc.get_path_exception_list()) {
    has_through_exceptions |= !exception.get_through_list().empty();
    path_delay |= exception.get_type() == ista::TimingExceptionType::kMaxDelay ||
                  exception.get_type() == ista::TimingExceptionType::kMinDelay;
  }
  ista::ExceptionMatcher matcher(sdc, max_db->network());
  ista::TimingStateQuery query(*max_db);
  std::string primary;
  for (const auto& [name, clk] : sdc.get_clock_map()) {
    clocks.intern(name);
    if (clk.get_period() > 0 && static_cast<float>(clk.get_period() * 1e-9) == primary_clk_period_s)
      primary = name;
  }

  auto activeClocks = [&](PinId ck) {
    std::vector<std::string> names;
    const auto point = graph.points().find(fullPinName(ck));
    if (point != graph.points().end()) {
      for (const auto& [name, state] : point->second.get_clock_state_map())
        if (!state.is_source_path_only) names.push_back(name);
    }
    if (names.empty() && (graph.points().empty() || path_delay))
      names.push_back(graph.points().empty() ? primary : "");
    return names;
  };

  std::unordered_map<std::string, PinId> reference_pins;
  auto referencePin = [&](const std::string& name) {
    if (name.empty()) return kInvalidId;
    if (reference_pins.empty()) {
      for (PinId p = 0; p < design.numPinSlots(); ++p)
        if (design.isPinAlive(p)) reference_pins.emplace(fullPinName(p), p);
    }
    auto it = reference_pins.find(name);
    return it == reference_pins.end() ? kInvalidId : it->second;
  };

  // Resolve the local transition back to its source waveform once, at sync.
  auto edges = [&](const std::string& name, PinId ck, ista::TransType local, int m,
                   bool capture, const ista::TimingIoDelay* io) {
    std::vector<ClockEdge> result;
    const auto mode = analysisAt(capture ? 1 - m : m);
    const auto pin = io ? io->get_reference_pin() : fullPinName(ck);
    const auto def = sdc.get_clock_map().find(name);
    const bool defined = def != sdc.get_clock_map().end();
    for (auto origin : ista::clockSourceTransitions(*max_db, pin, name, mode, local)) {
      const auto values = ista::clockPinValues(*max_db, pin, name, mode, local, analysisAt(m), origin);
      ClockEdge edge;
      edge.pin = ck;
      edge.clock = clocks.intern(name);
      edge.local_rf = local == ista::TransType::kFall;
      edge.uncertainty_s = values.uncertainty * 1e-9;
      edge.source_s = values.source_latency * 1e-9;
      if (io && pin.empty()) {
        if (io->get_source_latency_included()) edge.source_s = 0;
        edge.latency_s = edge.source_s;
        if (!io->get_network_latency_included() && !values.propagated)
          edge.latency_s += values.network_latency * 1e-9;
      } else {
        if (io && !values.propagated) edge.latency_s = edge.source_s;
        else if (graph.points().empty()) edge.latency_s = edge.source_s + values.network_latency * 1e-9;
        else edge.latency_s = query.getClockArrival(pin, name, mode, local, origin) * 1e-9;
        edge.slew_s = query.getClockSlew(pin, name, mode, local, origin) * 1e-9;
        if (graph.points().empty()) edge.slew_s = default_in_slew_s;
      }
      const auto count = defined ? def->second.edgeCount() : 2;
      for (edge.index = origin == ista::TransType::kFall; edge.index < count; edge.index += 2)
        result.push_back(edge);
    }
    return result;
  };
  auto seed = [&](PinId pid, int m, int r, LaunchClass source, const ClockEdge& edge, float delay, float slew) {
    PathTag tag{source, edge.clock, rfAt(edge.index % 2), edge.index};
    if (!sdc.get_path_exception_list().empty()) {
      const auto start = fullPinName(pid);
      const auto& name = clocks.values[edge.clock];
      tag.exc_state_id = exception_states.intern(
          matcher.initState(start, name, toIstaRf(rfAt(r)), analysisAt(m), toIstaRf(tag.launch_edge)));
      tag.start_spec_class_id = start_classes.intern(matcher.startSpecificity(start, name));
    }
    const auto id = tags.intern(tag);
    boundaries[pid].launches[m][r].push_back({edge, id, delay, slew});
  };
  bool has_output_delay = false, has_seq_endpoint = false;
  std::vector<PinId> outputs;
  const uint32_t np = design.numPinSlots();
  for (PinId pid = 0; pid < np; ++pid) {
    if (!design.isPinAlive(pid)) continue;
    auto& ps = pin_states[pid];
    const float offset = ps.clk_latency_offset_s;
    ps = PinState{};
    ps.clk_latency_offset_s = offset;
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

    const auto port = sdc.get_port_constraint_map().find(fname);
    const bool has_port = port != sdc.get_port_constraint_map().end();
    if (is_io && !ps.is_clock && design.pinDir(pid) == PinDir::kInput) {
      ps.is_startpoint = true;
      startpoints.push_back(pid);
      for (int m = 0; m < 2; ++m) {
        for (int r = 0; r < 2; ++r) {
          const auto tr = toIstaRf(rfAt(r));
          float slew = default_in_slew_s;
          std::vector<const ista::TimingIoDelay*> delays;
          if (has_port) {
            const auto transition = port->second.get_input_transition(analysisAt(m), tr);
            if (std::isfinite(transition) && transition > 0) slew = transition * 1e-9;
            delays = port->second.get_input_delays(analysisAt(m), tr);
            if (delays.empty() && m) delays = port->second.get_input_delays(analysisAt(0), tr);
          }
          ps.slew[m][r] = slew;
          if (delays.empty() && path_delay) seed(pid, m, r, LaunchClass::kIo, {}, 0, slew);
          for (const auto& delay : ista::resolveIoDelays(*max_db, delays)) {
            for (const auto& edge : edges(delay.get_clock_name(), referencePin(delay.get_reference_pin()),
                                          delay.get_clock_trans_type(), m, false, &delay)) {
              float input_slew = slew;
              double input_ns = delay.get_delay();
              // A driving cell adds its delay after the reference edge. Use
              // only the authoritative state for this exact clock and edge.
              if (tp && port->second.get_has_driving_cell(analysisAt(m), tr)) {
                const auto& states = tp->get_path_state_map();
                auto mode = states.find(analysisAt(m));
                if (mode != states.end()) {
                  for (const auto& [source, transitions] : mode->second) {
                    if (!transitions.contains(tr)) continue;
                    for (const auto& [id, state] : transitions.at(tr)) {
                      if (state.get_clock_name() != delay.get_clock_name() ||
                          state.get_launch_clock_edge_index() != edge.index ||
                          state.get_input_delay() != delay.get_delay()) continue;
                      input_ns = state.get_arrival() - state.get_launch_time();
                      input_slew = state.get_slew() * 1e-9;
                    }
                  }
                }
              }
              seed(pid, m, r, LaunchClass::kIo, edge, input_ns * 1e-9, input_slew);
            }
          }
        }
      }
    } else if (is_io && !ps.is_clock && design.pinDir(pid) == PinDir::kOutput) {
      outputs.push_back(pid);
      const bool constrained = has_port && !port->second.get_output_delay_list().empty();
      has_output_delay |= constrained;
      if (!constrained && !path_delay) continue;
      ps.is_endpoint = true;
      endpoints.push_back(pid);
      for (int m = 0; m < 2; ++m) {
        for (int r = 0; r < 2; ++r) {
          auto& candidates = boundaries[pid].captures[m][r];
          if (has_port) {
            const auto delays = port->second.get_output_delays(analysisAt(m), toIstaRf(rfAt(r)));
            for (const auto& delay : ista::resolveIoDelays(*max_db, delays)) {
              auto local = delay.get_clock_trans_type();
              if (m && delay.get_level_sensitive())
                local = local == ista::TransType::kRise ? ista::TransType::kFall : ista::TransType::kRise;
              for (const auto& edge : edges(delay.get_clock_name(), referencePin(delay.get_reference_pin()),
                                            local, m, true, &delay))
                candidates.push_back({edge, delay});
            }
          }
          if (candidates.empty() && path_delay) {
            auto& candidate = candidates.emplace_back();
            if (has_port) candidate.edge.clock = clocks.intern(port->second.outputClock());
          }
        }
      }
    } else if (!is_io && mm && (mm->is_sequential || mm->is_clock_gating)) {
      const std::string term(design.pinTermName(pid));
      if (design.pinDir(pid) == PinDir::kOutput) {
        if (mm->is_clock_gating) {
          ps.is_clock = true;
          continue;
        }
        // Bind each Q only to its actual triggering pins and polarities.
        for (const auto& arc : mm->arcs) {
          if (!arc.is_clock_arc || arc.out_term != term) continue;
          const auto ck = design.findInstPin(iid, arc.in_term);
          if (ck == kInvalidId) continue;
          for (const auto& name : activeClocks(ck)) {
            for (int m = 0; m < 2; ++m) {
              const auto& variants = arc.lanes[m].empty() ? arc.lanes[0] : arc.lanes[m];
              bool active[2] = {};
              for (const auto& variant : variants) {
                const auto trigger = variant.raw_arc->get_trigger_trans_type();
                active[trigger == ista::TransType::kNone ? mm->is_falling_edge : trigger == ista::TransType::kFall] = true;
              }
              for (int local = 0; local < 2; ++local) {
                if (!active[local]) continue;
                for (const auto& edge : edges(name, ck, toIstaRf(rfAt(local)), m, false, nullptr)) {
                  for (int r = 0; r < 2; ++r) seed(pid, m, r, LaunchClass::kReg, edge, 0, 0);
                  ps.is_startpoint = true;
                }
              }
            }
          }
        }
        if (ps.is_startpoint) startpoints.push_back(pid);
      } else if (!ps.is_clock && design.pinDir(pid) == PinDir::kInput) {
        ps.is_async_check_endpoint = mm->async_check_data_ports.contains(term) &&
                                     !mm->check_data_ports.contains(term);
        if (!ps.is_async_check_endpoint && !mm->check_data_ports.contains(term)) continue;
        for (int m = 0; m < 2; ++m) {
          const bool use_min_checks =
              m == 1 &&
              std::any_of(mm->check_arcs[1].begin(), mm->check_arcs[1].end(), [&](auto* arc) {
                return arc && arc->get_data_port() == term &&
                       ista_inc_detail::isHoldCheckType(arc->get_check_type()) &&
                       ista_inc_detail::hasNonEmptyCheckTable(*arc);
              });
          const auto& arcs = use_min_checks ? mm->check_arcs[1] : mm->check_arcs[0];
          for (auto* arc : arcs) {
            if (arc->get_data_port() != term) continue;
            using Type = ista::TimingCheckType;
            const auto type = arc->get_check_type();
            const bool hold = type == Type::kHold || type == Type::kRemoval || type == Type::kClockGatingHold;
            const bool setup = type == Type::kSetup || type == Type::kRecovery || type == Type::kClockGatingSetup;
            if (m ? !hold : !setup) continue;
            const auto ck = design.findInstPin(iid, arc->get_clock_port());
            if (ck == kInvalidId) continue;
            for (const auto& name : activeClocks(ck)) {
              if (!arc->captureClock().empty() && name != arc->captureClock()) continue;
              for (const auto& edge : edges(name, ck, arc->get_clock_trans_type(), m, true, nullptr)) {
                for (int r = 0; r < 2; ++r) {
                  const auto& variants = arc->get_timing_arc_list();
                  if (!variants.empty() && std::none_of(variants.begin(), variants.end(), [&](const auto& v) {
                        return v.get_check_table_map().contains(toIstaRf(rfAt(r)));
                      })) continue;
                  boundaries[pid].captures[m][r].push_back(
                      {edge, std::nullopt, false, true, type == Type::kClockGatingHold});
                  ps.is_endpoint = true;
                }
              }
            }
          }
        }
        if (ps.is_endpoint) {
          has_seq_endpoint = true;
          endpoints.push_back(pid);
        }
      }
    }
  }

  // Unconstrained combinational designs still expose electrical arrivals.
  // Setup stays open unless a positive primary period actually exists.
  if (!has_seq_endpoint && !has_output_delay && !path_delay) {
    for (PinId pin : startpoints) {
      if (!design.pinIsIoPort(pin)) continue;
      for (int m = 0; m < 2; ++m)
        for (int r = 0; r < 2; ++r)
          if (boundaries[pin].launches[m][r].empty())
            seed(pin, m, r, LaunchClass::kIo, {}, 0, pin_states[pin].slew[m][r]);
    }
    for (PinId pin : outputs) {
      pin_states[pin].is_endpoint = true;
      endpoints.push_back(pin);
      for (auto& mode : boundaries[pin].captures)
        for (auto& rf : mode) rf.emplace_back().fallback = true;
    }
  }
  clock_defs.clear();
  for (const auto& name : clocks.values) {
    const auto it = sdc.get_clock_map().find(name);
    clock_defs.push_back(it == sdc.get_clock_map().end() ? nullptr : &it->second);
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
  if (min_lib_paths.empty() || !max_db) return false;
  auto install = [&](std::shared_ptr<ista::LibertyLibrary> library) {
    size_t matched = 0, early = 0, hold = 0;
    for (MasterId mid = 0; mid < design.numMasters(); ++mid) {
      const std::string name(design.masterName(mid));
      auto it = library->get_cell_map().find(name);
      if (it == library->get_cell_map().end() || !max_db->liberty().get_cell_map().contains(name)) continue;
      ++matched;
      for (auto& arc : it->second.get_cell_arc_list()) {
        if (arc.get_is_disable_arc() || arc.get_is_clear_preset_arc()) continue;
        for (auto& variant : arc.get_timing_arc_list()) {
          early += (!variant.isRetaining() && ista_inc_detail::hasNonEmptyDelayTable(variant));
        }
      }
      for (auto& check : it->second.get_check_arc_list()) {
        hold += (ista_inc_detail::isHoldCheckType(check.get_check_type()) &&
                 ista_inc_detail::hasNonEmptyCheckTable(check));
      }
    }
    const bool usable = matched > 0 && (early > 0 || hold > 0);
    std::clog << "[iECO-IstaInc] min-corner Liberty " << (usable ? "loaded" : "rejected")
              << ": matched_masters=" << matched << " early_arcs=" << early
              << " hold_check_arcs=" << hold << '\n';
    if (!usable) return false;
    owned_min_liberty = std::move(library);
    rebuildAll();
    return true;
  };

  const std::string cache_key = buildMinLibCacheKey(min_lib_paths);
  std::shared_ptr<ista::LibertyLibrary> cached;
  {
    std::lock_guard<std::mutex> lk(minLibCacheMutex());
    auto& cache = minLibCache();
    if (auto it = cache.find(cache_key); it != cache.end()) cached = it->second;
  }
  if (cached) return install(std::move(cached));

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

  return install(std::move(min_lib));
}

}  // namespace ieco

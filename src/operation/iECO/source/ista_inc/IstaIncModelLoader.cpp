// SPDX-License-Identifier: MulanPSL-2.0
#include "IstaIncInternal.hpp"

#include <algorithm>
#include <deque>
#include <filesystem>
#include <iostream>
#include <mutex>
#include <queue>
#include <set>

#include "../idb_eco/IdbEcoInternal.hpp"
#include "EarlyDelayCoverage.hpp"
#include "Lib.hh"
#include "ReadLiberty.hpp"
#include "graph/Graph.hpp"
#include "graph/TimingPoint.hpp"
#include "graph/TimingStateQuery.hpp"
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

namespace {

bool isThreeStatePort(const ista::LibertyPort& port) {
  return (port.get_is_input() && port.get_is_output()) || !port.get_three_state_expression().get_is_empty();
}

using MasterTerms = std::map<std::string, PinDir>;

MasterTerms collectDesignMasterTerms(const DesignView& design, MasterId mid) {
  MasterTerms terms;
  if (auto* master = design.rawIdbMaster(mid)) {
    for (auto* term : master->get_term_list())
      if (term && !idb_eco_detail::isPowerOrGroundTerm(term))
        terms[term->get_name()] = idb_eco_detail::fromIdbDir(term->get_direction());
    return terms;
  }
  for (InstId iid = 0; iid < design.numInstSlots(); ++iid) {
    if (!design.isInstAlive(iid) || design.instMaster(iid) != mid) continue;
    for (PinId pin : design.instPins(iid))
      if (design.isPinAlive(pin)) terms[std::string(design.pinTermName(pin))] = design.pinDir(pin);
    break;
  }
  return terms;
}

bool isBindablePort(const MasterTerms& terms, const ista::LibertyCell& max_cell, const ista::LibertyCell& min_cell,
                    const std::string& name, PinDir dir) {
  const auto term = terms.find(name);
  if (term == terms.end() || term->second != dir)
    return false;
  for (const auto* cell : {&max_cell, &min_cell}) {
    const auto port = cell->get_port_map().find(name);
    if (port == cell->get_port_map().end()) return false;
    if (!(dir == PinDir::kInput ? port->second.get_is_input() : port->second.get_is_output())) return false;
  }
  return true;
}

bool isBindableDelayArc(const MasterTerms& terms, const ista::LibertyCell& max_cell,
                        const ista::LibertyCell& min_cell, const ista::TimingCellArc& arc) {
  return isBindablePort(terms, max_cell, min_cell, arc.get_source_port(), PinDir::kInput) &&
         isBindablePort(terms, max_cell, min_cell, arc.get_sink_port(), PinDir::kOutput);
}

bool isBindableHoldCheck(const MasterTerms& terms, const ista::LibertyCell& max_cell,
                         const ista::LibertyCell& min_cell, const ista::TimingCheckArc& arc) {
  return isBindablePort(terms, max_cell, min_cell, arc.get_clock_port(), PinDir::kInput) &&
         isBindablePort(terms, max_cell, min_cell, arc.get_data_port(), PinDir::kInput);
}

template <typename Fn>
void forEachEffectiveCheck(const std::vector<ista::TimingCheckArc*>& late_checks,
                           const std::vector<ista::TimingCheckArc*>& early_checks, Fn fn) {
  ista::EarlyCheckCoverage coverage;
  for (const auto* chk : early_checks) {
    if (!chk || !ista::isEarlyCheckType(chk->get_check_type())) continue;
    for (const auto& v : chk->get_timing_arc_list()) {
      const auto mask = ista::checkVariantTransitionMask(v);
      if (!mask) continue;
      coverage.add(*chk, v);
      fn(1, chk, true, mask, &v);
    }
  }
  for (const auto* chk : late_checks) {
    if (!chk) continue;
    const bool hold = ista::isEarlyCheckType(chk->get_check_type());
    auto emit = [&](const ista::TimingArc* v, uint8_t mask) {
      if (hold) mask &= ~coverage.covered(*chk, v);
      if (mask) fn(hold ? 1 : 0, chk, false, mask, v);
    };
    if (chk->get_timing_arc_list().empty()) emit(nullptr, 3u);
    for (const auto& v : chk->get_timing_arc_list()) emit(&v, ista::checkVariantTransitionMask(v));
  }
}

bool launchesOnFall(const IstaIncBackend::ArcTablePair& lane, bool falling_edge) {
  const auto trigger = lane.raw_arc->get_trigger_trans_type();
  return trigger == ista::TransType::kNone ? falling_edge : trigger == ista::TransType::kFall;
}

std::array<std::array<bool, 2>, 2> launchOutputEdges(const IstaIncBackend::CellArcModel& arc,
                                                     int m, bool falling_edge, const IstaIncBackend& backend,
                                                     InstId iid) {
  std::array<std::array<bool, 2>, 2> active{};
  for (const auto& variant : arc.effectiveLanes(m)) {
    if (!variant.raw_arc || !variant.is_clock ||
        !backend.isVariantEnabled(iid, variant.raw_arc->get_when_expression())) continue;
    const int clk_rf = launchesOnFall(variant, falling_edge) ? 1 : 0;
    for (int r = 0; r < 2; ++r) active[clk_rf][r] |= variant.has_delay[r];
  }
  return active;
}

bool isEffectiveMinDelayArc(const MasterTerms& terms, const ista::LibertyCell& max_cell,
                            const ista::LibertyCell& min_cell, const ista::TimingCellArc& arc) {
  if (arc.get_is_disable_arc() || arc.get_is_clear_preset_arc() || !ista::hasUsableDelayTable(arc) ||
      !isBindableDelayArc(terms, max_cell, min_cell, arc)) return false;
  return ista::isEffectiveSequentialOrGateDelayArc(min_cell, arc);
}

}  // namespace

bool isBusMember(std::string_view name, std::string_view bus) {
  if (bus.empty() || !name.starts_with(bus)) return false;
  name.remove_prefix(bus.size());
  if (name.starts_with('\\')) name.remove_prefix(1);
  if (!name.starts_with('[') || !name.ends_with(']')) return false;
  name.remove_prefix(1);
  name.remove_suffix(1);
  if (name.ends_with('\\')) name.remove_suffix(1);
  if (name.starts_with('-') || name.starts_with('+')) name.remove_prefix(1);
  return !name.empty() && name.find_first_not_of("0123456789") == std::string_view::npos;
}

}  // namespace ista_inc_detail

using namespace ista_inc_detail;

std::string IstaIncBackend::buildCanonicalEquivSignature(const ista::LibertyCell& cell,
                                                        const ista::LibertyCell* min_cell, const MasterModel& mm) {
  // Matching Boolean functions and destinations cannot prove identical enables.
  for (const auto* model : {&cell, min_cell}) {
    if (!model) continue;
    if (model->get_is_macro()) return "";
    for (const auto& [_, port] : model->get_port_map()) {
      if (isThreeStatePort(port)) return "";
    }
    for (const auto& arc : model->get_cell_arc_list()) {
      if (arc.isThreeStateArc()) return "";
    }
  }
  std::vector<std::string> in_ports;
  std::vector<std::string> out_ports;
  bool has_clock = false;
  std::string dir_sig;
  for (const auto& [pname, port] : cell.get_port_map()) {
    if (port.get_is_input()) in_ports.push_back(pname);
    if (port.get_is_output()) out_ports.push_back(pname);
    if (port.get_is_clock()) has_clock = true;
    dir_sig += pname + (port.get_is_input() ? ":I" : "") + (port.get_is_output() ? ":O" : "") +
               (port.get_is_clock() ? ":C" : "") + ";";
  }
  std::sort(in_ports.begin(), in_ports.end());
  std::sort(out_ports.begin(), out_ports.end());

  std::string sig;
  auto append_expr = [](std::string& dest, const ista::LogicExpression& expr) {
    for (const auto& t : expr.get_term_list()) {
      dest += std::to_string(static_cast<int>(t.get_operation_type())) + ":" + t.get_port_name() + ",";
    }
    dest += ";";
  };

  // A state declaration alone does not determine output polarity or enable.
  // Without both the state model and output functions, keep the cell a singleton.
  std::string max_outputs;
  auto append_corner = [&](const ista::LibertyCell& model, const char* tag) {
    const auto& groups = model.get_sequential_groups();
    if (groups.empty() || out_ports.empty()) return false;
    std::string outputs;
    for (const auto& [op, port] : model.get_port_map()) {
      if (!port.get_is_output()) continue;
      if (port.get_function_expression().get_is_empty()) return false;
      outputs += "|O:" + op + "=";
      append_expr(outputs, port.get_function_expression());
    }
    if (&model == &cell) max_outputs = outputs;
    else if (outputs != max_outputs) return false;
    sig += tag + outputs;
    for (const auto& g : groups) {
      sig += g.is_latch ? "L:" : "F:";
      for (const auto& var : g.state_variables) sig += var + ",";
      sig += ";";
      for (const auto& [k, value] : g.raw_attributes) sig += "raw:" + k + "=" + value + ";";
      for (const auto& [k, expr] : g.expressions) {
        sig += k + "=";
        append_expr(sig, expr);
      }
    }
    return true;
  };

  auto append_sequential = [&]() {
    return append_corner(cell, "|S0:") && (!min_cell || append_corner(*min_cell, "|S1:"));
  };

  auto encode_check = [&](int corner_m, const ista::TimingCheckArc* chk, bool from_min, uint8_t mask, const ista::TimingArc* variant) {
    std::string key = std::to_string(corner_m) + (from_min ? ":min:" : ":inh:") + std::to_string(mask) +
                      ":" + chk->get_clock_port() + "->" + chk->get_data_port() +
                      ":" + std::to_string(static_cast<int>(chk->get_check_type())) +
                      ":" + std::to_string(static_cast<int>(chk->get_clock_trans_type())) +
                      ":" + chk->captureClock();
    if (!variant) return key + ":NO_VAR";
    key += ":" + std::to_string(static_cast<int>(variant->get_check_trans_type())) + ":";
    append_expr(key, variant->get_when_expression());
    key += const_cast<ista::TimingArc*>(variant)->get_sdf_cond();
    return key;
  };

  auto append_checks = [&]() {
    std::set<std::string> checks;
    forEachEffectiveCheck(mm.check_arcs[0], mm.check_arcs[1],
                          [&](int m, const auto* chk, bool from_min, uint8_t mask, const ista::TimingArc* variant) {
      checks.insert(encode_check(m, chk, from_min, mask, variant));
    });
    sig += "|C:";
    for (const auto& key : checks) sig += std::to_string(key.size()) + ":" + key;
    return !checks.empty();
  };

  auto arc_origin = [](const CellArcModel& arc, int m) -> std::string {
    if (m == 0) return {};
    return std::string(arc.early_uses_min_override ? ":min" : ":inh") + (arc.had_rejected_min_arc ? ":rej" : "");
  };

  auto sense_and_delay = [](const ArcTablePair& lane) {
    return std::to_string(static_cast<int>(lane.sense)) + ":" +
           (lane.has_delay[0] ? "R" : "-") + (lane.has_delay[1] ? "F" : "-") +
           ":" + ista::whenKey(lane.raw_arc->get_when_expression());
  };

  if (cell.get_is_clock_gating()) {
    sig += "ICG|" + dir_sig;
    if (!append_sequential()) return "";
    // ICGs must also agree on clock-to-output arc sense and timing check edges.
    sig += "|A:";
    std::set<std::string> arc_sigs;
    for (const auto& arc : mm.arcs) {
      for (int m = 0; m < 2; ++m) {
        for (const auto& variant : arc.effectiveLanes(m)) {
          arc_sigs.insert(std::to_string(m) + arc_origin(arc, m) + ":" + arc.in_term + "->" + arc.out_term +
                          (arc.is_clock_arc[m] ? ":1:" : ":0:") + sense_and_delay(variant) +
                          ":" + std::to_string(static_cast<int>(variant.raw_arc->get_trigger_trans_type())));
        }
      }
    }
    for (const auto& s : arc_sigs) sig += s + ",";
    append_checks();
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
  const bool is_sequential = mm.is_sequential;
  const bool canonical_single_out_comb =
      !is_dly_cell && !is_sequential && !has_clock && out_ports.size() == 1 && !in_ports.empty();
  std::string eff_dir_sig = dir_sig;
  if (canonical_single_out_comb) {
    eff_dir_sig.clear();
    for (const auto& ip : in_ports) eff_dir_sig += ip + ":I;";
    eff_dir_sig += "$OUT:O;";
  }
  if (is_dly_cell) sig += "DLY|";
  sig += (is_sequential ? "SEQ|" : "COMB|") + eff_dir_sig + "|";
  if (is_sequential) {
    // Incremental resizing reuses both boundaries and the transparent data topology.
    if (!append_sequential() || !append_checks()) return "";
    std::set<std::string> launches, data_arcs;
    for (const auto& arc : mm.arcs) {
      const auto path = arc.in_term + "->" + arc.out_term;
      for (int m = 0; m < 2; ++m) {
        const bool data = arc.is_latch_data_arc[m] || arc.is_comb_data_arc[m];
        if (!data && !arc.is_clock_arc[m]) continue;
        const std::string data_kind = arc.is_latch_data_arc[m] ? "L:" : "C:";
        const auto lanes = arc.effectiveLanes(m);
        const auto prefix = std::to_string(m) + arc_origin(arc, m) + ":" + path + ":";
        if (data && lanes.empty()) data_arcs.insert(data_kind + prefix + "NONE");
        for (const auto& lane : lanes) {
          const auto key = prefix + sense_and_delay(lane);
          if (data)
            data_arcs.insert(data_kind + key + ":" + (lane.has_slew[0] ? "r" : "-") + (lane.has_slew[1] ? "f" : "-"));
          if (arc.is_clock_arc[m])
            launches.insert(key + (launchesOnFall(lane, mm.is_falling_edge) ? ":F" : ":R"));
        }
      }
    }
    sig += "|L:";
    for (const auto& key : launches) sig += key + ",";
    sig += "|D:";
    for (const auto& key : data_arcs) sig += key + ",";
    return sig;
  }

  for (const auto& op : out_ports) {
    const std::string& op_tag = canonical_single_out_comb ? std::string("$OUT") : op;
    const auto& port = cell.get_port_map().at(op);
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
    append_expr(sig, expr);
  }
  return sig;
}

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

bool IstaIncBackend::populateArcLanesFromCell(const ista::LibertyCell& cell, MasterModel& mm,
                                             const ista::LibertyCell& max_cell, const MasterTerms* min_terms) {
  const bool only_min_corner = &cell != &max_cell;
  bool installed_min_delay = false;
  std::map<std::pair<std::string, std::string>, size_t> arc_idx_map;
  for (size_t i = 0; i < mm.arcs.size(); ++i) {
    arc_idx_map[{mm.arcs[i].in_term, mm.arcs[i].out_term}] = i;
  }

  auto& mut_cell = const_cast<ista::LibertyCell&>(cell);
  const auto is_min_arc = [only_min_corner](const ista::TimingCellArc& arc) {
    return only_min_corner || arc.analysisType() == ista::AnalysisType::kMin;
  };
  ista::EarlyDelayCoverage coverage;
  if (only_min_corner) {
    for (const auto& arc : mm.arcs) {
      for (const auto& lane : arc.lanes[0])
        coverage.addLate(arc.in_term, arc.out_term, arc.is_clock_arc[0] || mm.isGateClockArc(arc, 0),
                         lane.raw_arc ? ista::whenKey(lane.raw_arc->get_when_expression()) : std::string{}, lane.transitionMask());
    }
  }
  for (const auto& raw : cell.get_cell_arc_list()) {
    if (!is_min_arc(raw)) coverage.addLate(cell, raw);
    else if (isEffectiveMinDelayArc(*min_terms, max_cell, cell, raw)) coverage.addEarlyCandidate(cell, raw);
  }
  coverage.finalize(!max_cell.get_is_clock_gating() && cell.get_is_clock_gating());
  if (only_min_corner) {
    for (auto& arc : mm.arcs) {
      if (!coverage.overrides(arc.in_term, arc.out_term, arc.is_clock_arc[0] || mm.isGateClockArc(arc, 0))) {
        // A gate's CK path can be a combinational delay. Inherit its table,
        // but not its clock propagation when min models a data output instead.
        arc.late_only_gate_clock = mm.isGateClockArc(arc, 0) && !mm.is_clock_gating_corner[1] &&
                                   coverage.hasNonClockDelay(arc.out_term);
        continue;
      }
      arc.lanes[1].clear();
      arc.has_corner_arc[1] = false;
      arc.is_clock_arc[1] = false;
      arc.is_latch_data_arc[1] = false;
    }
  }

  for (auto& mut_arc : mut_cell.get_cell_arc_list()) {
    if (is_min_arc(mut_arc) && !isEffectiveMinDelayArc(*min_terms, max_cell, cell, mut_arc)) continue;
    if (mut_arc.get_is_disable_arc() || mut_arc.get_is_clear_preset_arc()) continue;
    const auto& src = mut_arc.get_source_port();
    const auto& snk = mut_arc.get_sink_port();
    if (src.empty() || snk.empty()) continue;
    const bool rejected = is_min_arc(mut_arc) && !coverage.acceptsEarly(src, snk);
    auto ait = arc_idx_map.find({src, snk});
    if (rejected) {
      if (ait != arc_idx_map.end() && ista::hasUsableDelayTable(mut_arc))
        mm.arcs[ait->second].had_rejected_min_arc = true;
      continue;
    }

    size_t idx = 0;
    if (ait == arc_idx_map.end()) {
      idx = mm.arcs.size();
      CellArcModel cam;
      cam.in_term = src;
      cam.out_term = snk;
      mm.arcs.push_back(std::move(cam));
      arc_idx_map[{src, snk}] = idx;
    } else {
      idx = ait->second;
    }
    auto& arc = mm.arcs[idx];
    const bool is_clk = mut_arc.get_is_clock_arc();
    // The reader's source-only latch flag cannot distinguish different outputs.
    const bool is_latch = cell.get_sequential_groups().empty() ? mut_arc.get_is_latch_data_arc()
                                                               : !is_clk && isLatchDataPath(cell, src, snk);

    const bool for_late = !is_min_arc(mut_arc);
    const bool for_early = !for_late || !coverage.overrides(src, snk, ista::isEffectiveClockArc(cell, mut_arc));

    if (for_late) {
      arc.has_corner_arc[0] = true;
      arc.is_clock_arc[0] |= is_clk;
      arc.is_latch_data_arc[0] |= is_latch;
    }
    if (for_early) {
      arc.has_corner_arc[1] = true;
      arc.is_clock_arc[1] |= is_clk;
      arc.is_latch_data_arc[1] |= is_latch;
    }

    for (auto& mt : mut_arc.get_timing_arc_list()) {
      if (mt.isRetaining()) continue;
      ArcTablePair pair;
      mm.has_conditional_timing |= !mt.get_when_expression().get_is_empty();
      pair.raw_arc = &mt;
      pair.is_clock = is_clk;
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
      if (for_late) arc.lanes[0].push_back(pair);
      if (for_early) {
        arc.lanes[1].push_back(pair);
        if (is_min_arc(mut_arc)) {
          arc.early_uses_min_override = true;
          installed_min_delay |= pair.has_delay[0] || pair.has_delay[1];
        }
      }
    }
  }
  return installed_min_delay;
}

float IstaIncBackend::estimateDriveResFromModel(const MasterModel& mm, int corner) {
  double sum_r = 0.0;
  int cnt = 0;
  for (const auto& cam : mm.arcs) {
    if (cam.is_clock_arc[corner]) continue;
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
  if (!max_db) {
    design.clearMasterSequentialOverrides(this);
    return;
  }

  std::vector<int8_t> overrides(nm, -1);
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

  // LEF pins can exist even when the entire master is missing from the max library.
  const auto collect_three_state = [](MasterModel& mm, const ista::LibertyCell& model) {
    for (const auto& [name, port] : model.get_port_map())
      if (isThreeStatePort(port)) mm.three_state_ports.insert(name);
    for (const auto& arc : model.get_cell_arc_list()) {
      if (!arc.isThreeStateArc()) continue;
      mm.three_state_ports.insert(arc.get_sink_port());
      mm.three_state_buses.insert(arc.get_sink_port());
    }
    if (mm.three_state_ports.empty()) return;
    mm.is_three_state = true;
    for (auto& [name, port] : mm.ports) {
      port.is_three_state = mm.three_state_ports.contains(name);
      for (const auto& bus : mm.three_state_buses)
        if (isBusMember(name, bus)) port.is_three_state = true;
    }
  };

  for (MasterId mid = 0; mid < nm; ++mid) {
    const std::string mname(design.masterName(mid));
    auto cit = max_lib.get_cell_map().find(mname);
    const ista::LibertyCell* mcell = nullptr;
    decltype(cit) min_cit;
    if (min_lib) {
      min_cit = min_lib->get_cell_map().find(mname);
      if (min_cit != min_lib->get_cell_map().end()) mcell = &min_cit->second;
    }
    const bool has_max = cit != max_lib.get_cell_map().end();
    if (!has_max && !mcell) continue;

    auto& mm = master_models[mid];
    const bool max_seq = has_max && isSequentialCell(cit->second);
    const bool min_seq = mcell ? isSequentialCell(*mcell) : max_seq;
    const bool max_icg = has_max && cit->second.get_is_clock_gating();
    const bool min_icg = mcell ? mcell->get_is_clock_gating() : max_icg;
    mm.is_sequential_corner[0] = max_seq;
    mm.is_sequential_corner[1] = min_seq;
    mm.is_clock_gating_corner[0] = max_icg;
    mm.is_clock_gating_corner[1] = min_icg;
    mm.is_sequential = max_seq || min_seq;
    mm.is_clock_gating = max_icg || min_icg;
    overrides[mid] = (mm.is_sequential && !mm.is_clock_gating) ? 1 : 0;
    mm.is_macro = (has_max && cit->second.get_is_macro()) || (mcell && mcell->get_is_macro());
    if (!has_max) {
      // Preserve protection flags without enabling timing or resize equivalence.
      collect_three_state(mm, *mcell);
      continue;
    }

    auto& cell = cit->second;
    mm.valid = true;
    const bool corner_class_mismatch =
        max_seq != min_seq || max_icg != min_icg ||
        (mcell && cell.get_is_macro() != mcell->get_is_macro()) ||
        (mcell && cell.get_sequential_groups().empty() != mcell->get_sequential_groups().empty()) ||
        (mcell && cell.get_has_state_table() != mcell->get_has_state_table());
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

    const auto terms = collectDesignMasterTerms(design, mid);
    for (auto& [pname, mp] : cell.get_port_map()) {
      PortModel pm;
      pm.name = pname;
      pm.is_input = mp.get_is_input();
      pm.is_output = mp.get_is_output();
      pm.is_clock[0] = pm.is_clock[1] = mp.get_is_clock();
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
      if (mp.get_has_min_capacitance() && terms.contains(pname) &&
          (terms.at(pname) == PinDir::kInput || terms.at(pname) == PinDir::kOutput))
        dual_corner = true;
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

      if (pm.is_input && !pm.is_clock[0]) {
        ++sig_in;
        single_in_name = pname;
      }
      if (pm.is_output) {
        ++sig_out;
        single_out_name = pname;
        const auto& expr = mp.get_function_expression();
        max_stack = std::max(max_stack, computeStackDepthFromExpr(expr));
        auto tokenize = [](const ista::LogicExpression& expression, std::vector<LogicTermToken>& tokens) {
          for (const auto& t : expression.get_term_list()) {
            LogicTermToken tok;
            tok.op = static_cast<LogicTermToken::Op>(t.get_operation_type());
            tok.port_name = t.get_port_name();
            tokens.push_back(std::move(tok));
          }
        };
        tokenize(expr, pm.func_tokens);
        tokenize(mp.get_three_state_expression(), pm.three_state_tokens);
        mm.has_constant_output |= !pm.func_tokens.empty() && std::ranges::none_of(pm.func_tokens, [](const auto& token) {
          return token.op == LogicTermToken::Op::kPort;
        });
      }
      mm.ports[pname] = std::move(pm);
    }
    collect_three_state(mm, cell);
    if (mcell) collect_three_state(mm, *mcell);
    mm.stack_depth = max_stack;

    // Classify pure single-input buffer vs inverter using LogicExpression
    if (!mm.is_sequential && !mm.is_clock_gating && !mm.is_macro && !mm.is_three_state &&
        !corner_class_mismatch && sig_in == 1 && sig_out == 1) {
      const auto& expr = cell.get_port_map().at(single_out_name).get_function_expression();
      auto v0 = expr.evaluate_constant({{single_in_name, false}});
      auto v1 = expr.evaluate_constant({{single_in_name, true}});
      if (v0.has_value() && v1.has_value()) {
        if (!*v0 && *v1) mm.is_buffer = true;
        if (*v0 && !*v1) mm.is_inverter = true;
      }
    }

    for (auto& chk : cell.get_check_arc_list()) {
      mm.check_arcs[0].push_back(&chk);
      if (chk.get_from_min_corner() && ista::isEarlyCheckType(chk.get_check_type()) &&
          ista::checkTransitionMask(chk) && isBindableHoldCheck(terms, cell, cell, chk))
        dual_corner = true;
    }
    const bool installed_native_min_delay = populateArcLanesFromCell(cell, mm, cell, &terms);
    if (installed_native_min_delay) dual_corner = true;

    // Apply separate min-corner Liberty library (cell delay arcs + hold check arcs + pin caps)
    if (mcell) {
      // The capacitance and check table APIs require mutable access.
      for (auto& [pname, mp] : min_cit->second.get_port_map()) {
        auto pit = mm.ports.find(pname);
        if (pit == mm.ports.end()) continue;
        pit->second.is_clock[1] = mp.get_is_clock();
        const float mcap = static_cast<float>(mp.get_capacitance() * 1e-12);
        const auto& mtc = mp.get_trans_capacitance_map();
        for (int r = 0; r < 2; ++r) {
          const auto tr = (r == 0) ? ista::TransType::kRise : ista::TransType::kFall;
          if (mp.has_capacitance()) pit->second.cap_f[1][r] = mcap;
          for (auto mode : {ista::AnalysisType::kMin, ista::AnalysisType::kMax}) {
            const auto it = mtc.find(mode);
            if (it == mtc.end() || !it->second.contains(tr)) continue;
            pit->second.cap_f[1][r] = static_cast<float>(it->second.at(tr) * 1e-12);
            break;
          }
        }
      }
      const bool installed_min_delay = populateArcLanesFromCell(*mcell, mm, cell, &terms);
      // Preserve structural ICG protection, but keep the inherited data path
      // active when none of the proposed gate-clock delays was usable.
      if (!max_icg && min_icg && !installed_min_delay) {
        mm.is_clock_gating_corner[1] = false;
        mm.is_sequential_corner[1] = max_seq;
      }
      for (auto& mchk : min_cit->second.get_check_arc_list()) {
        if (ista::isEarlyCheckType(mchk.get_check_type()) && ista::checkTransitionMask(mchk) &&
            isBindableHoldCheck(terms, cell, *mcell, mchk))
          mm.check_arcs[1].push_back(&mchk);
      }
      if (installed_min_delay || !mm.check_arcs[1].empty()) dual_corner = true;
    }

    bool saw_rise = false, saw_fall = false;
    auto note_edge = [&](ista::TransType edge) {
      saw_rise |= edge == ista::TransType::kRise;
      saw_fall |= edge == ista::TransType::kFall;
    };
    forEachEffectiveCheck(mm.check_arcs[0], mm.check_arcs[1], [&](int, const auto* chk, bool, uint8_t, const ista::TimingArc* variant) {
      mm.has_conditional_timing |= variant && !variant->get_when_expression().get_is_empty();
      using Type = ista::TimingCheckType;
      const auto& dp = chk->get_data_port();
      if (dp.empty()) return;
      const auto type = chk->get_check_type();
      if (type == Type::kSetup || type == Type::kClockGatingSetup ||
          type == Type::kHold || type == Type::kClockGatingHold) {
        mm.check_data_ports.insert(dp);
        note_edge(chk->get_clock_trans_type());
      } else if (type == Type::kRecovery || type == Type::kRemoval) {
        mm.async_check_data_ports.insert(dp);
        note_edge(chk->get_clock_trans_type());
      }
    });
    if (mm.is_sequential && !mm.is_clock_gating) {
      if (!saw_rise && !saw_fall) {
        for (const auto& arc : mm.arcs) {
          if (!arc.anyClockArc()) continue;
          for (int m = 0; m < 2; ++m) {
            if (!arc.is_clock_arc[m]) continue;
            for (const auto& lane : arc.lanes[m]) note_edge(lane.raw_arc->get_trigger_trans_type());
          }
        }
      }
      mm.is_falling_edge = saw_fall && !saw_rise;
    }

    // Nominal fallback check margins at typical slews.
    bool has_setup_margin = false, has_hold_margin = false;
    const int hold_corner = mm.check_arcs[1].empty() ? 0 : 1;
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
          evalEndpointCheckSec(mm, dp, true, false, nominal_clk_rf, RiseFall::kRise, 60e-12f, 80e-12f, hold_corner),
          evalEndpointCheckSec(mm, dp, true, false, nominal_clk_rf, RiseFall::kFall, 60e-12f, 80e-12f, hold_corner));
      if (std::isfinite(hm)) {
        mm.hold_margin_s = has_hold_margin ? std::max(mm.hold_margin_s, hm) : hm;
        has_hold_margin = true;
      }
    }

    // A launch reserves its output only in the corner that models it.
    for (int m = 0; m < 2; ++m) {
      mm.drive_res_ohm[m] = estimateDriveResFromModel(mm, m);
      if (mm.is_clock_gating_corner[m]) continue;
      const auto& corner_cell = (m == 1 && mcell && min_icg == mm.is_clock_gating_corner[1]) ? *mcell : cell;
      std::unordered_set<std::string> clocked_outputs;
      for (const auto& arc : mm.arcs) {
        if (!arc.has_corner_arc[m]) continue;
        if (arc.is_clock_arc[m]) clocked_outputs.insert(arc.out_term);
        mm.has_transparent_latch_data_arc[m] |= arc.is_latch_data_arc[m];
      }
      for (auto& arc : mm.arcs) {
        if (!arc.has_corner_arc[m] || arc.is_clock_arc[m] || arc.is_latch_data_arc[m]) continue;
        if (arc.effectiveLanes(m).empty()) continue;
        arc.is_comb_data_arc[m] = !clocked_outputs.contains(arc.out_term) &&
                                  isIndependentDataPath(corner_cell, arc.in_term, arc.out_term);
        mm.has_comb_data_arc[m] |= arc.is_comb_data_arc[m];
      }
    }

    if (mm.is_three_state || corner_class_mismatch) {
      mm.is_buffer = mm.is_inverter = false;
      mm.equiv_sig.clear();
      continue;
    }
    mm.equiv_sig = buildCanonicalEquivSignature(cell, mcell, mm);
    if (!mm.equiv_sig.empty()) {
      equiv_groups[mm.equiv_sig].push_back(mid);
    }
  }
  design.setMasterSequentialOverrides(this, overrides);
}

std::string IstaIncBackend::fullPinName(PinId pin) const {
  if (pin == kInvalidId || !design.isPinAlive(pin)) return {};
  if (design.pinIsIoPort(pin)) return std::string(design.pinName(pin));
  return std::string(design.instName(design.pinInst(pin))) + ":" + std::string(design.pinTermName(pin));
}

IstaIncBackend::IoPins IstaIncBackend::indexIoPins() const {
  IoPins ports;
  for (PinId p = 0; p < design.numPinSlots(); ++p)
    if (design.isPinAlive(p) && design.pinIsIoPort(p)) ports.emplace(design.pinName(p), p);
  return ports;
}

PinId IstaIncBackend::resolveSdcPin(const IoPins& ports, std::string_view name) const {
  if (name.empty()) return kInvalidId;
  if (auto it = ports.find(name); it != ports.end()) return it->second;
  const auto sep = name.find_last_of(":/");
  if (sep == std::string_view::npos) return kInvalidId;
  const auto iid = design.findInst(name.substr(0, sep));
  return iid == kInvalidId ? kInvalidId : design.findInstPin(iid, name.substr(sep + 1));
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

std::optional<bool> IstaIncBackend::liveCaseValue(InstId iid, std::string_view port) const {
  const PinId pin = design.findInstPin(iid, port);
  if (pin == kInvalidId) return std::nullopt;
  if (auto it = live_pin_const.find(pin); it != live_pin_const.end()) return it->second;
  if (auto it = live_net_const.find(design.pinNet(pin)); it != live_net_const.end()) return it->second;
  return std::nullopt;
}

bool IstaIncBackend::isVariantEnabled(InstId iid, const ista::LogicExpression& cond) const {
  if (iid == kInvalidId || cond.get_is_empty()) return true;
  std::map<std::string, bool> values;
  for (const auto& term : cond.get_term_list()) {
    if (term.get_operation_type() != ista::LogicOperationType::kPort) continue;
    const auto& port = term.get_port_name();
    if (auto value = liveCaseValue(iid, port)) values[port] = *value;
  }
  return cond.evaluate_constant(values) != std::optional<bool>(false);
}

void IstaIncBackend::captureAuthoritativeSupplyTies() {
  auth_supply_ties.clear();
  const auto ports = indexIoPins();
  for (const auto& [name, orig] : max_db->network().pins()) {
    const auto cv = orig.get_constant_value();
    if (cv != ista::TimingCaseValue::kZero && cv != ista::TimingCaseValue::kOne) continue;
    const auto pin = resolveSdcPin(ports, name);
    if (!design.isPinAlive(pin)) continue;
    const bool value = cv == ista::TimingCaseValue::kOne;
    std::string orig_net(orig.get_net_name(max_db->strings()));
    // ReadNetwork omits regular PG nets too. Only a verified SPECIALNETS
    // connection can justify an unnamed tie after an iDB flush.
    if (orig_net.empty()) {
      if (design.pinIsIoPort(pin)) {
        const NetId live_net = design.pinNet(pin);
        if (!design.isNetAlive(live_net)) continue;
        orig_net = design.netName(live_net);
      } else {
        const auto expected_type = value ? idb::IdbConnectType::kPower : idb::IdbConnectType::kGround;
        auto* inst = design.rawIdbInstance(design.pinInst(pin));
        auto* raw = inst ? inst->find_existing_pin(design.pinTermName(pin)) : nullptr;
        if (!raw) continue;
        if (auto* net = raw->get_net()) {
          if (net->get_connect_type() != expected_type) continue;
          orig_net = net->get_net_name();
        } else {
          auto* snet = raw->get_special_net();
          if (!snet || snet->get_connect_type() != expected_type) continue;
        }
      }
    }
    auth_supply_ties.emplace(name, AuthSupplyTie{value, std::move(orig_net)});
  }
}

void IstaIncBackend::rebuildLiveCaseValues(const IoPins& ports) {
  live_pin_const.clear();
  live_net_const.clear();
  if (!max_db) return;

  std::unordered_map<PinId, bool> explicit_pin_const;
  for (const auto& [name, value] : max_db->sdc().get_case_analysis_map()) {
    if (value != ista::TimingCaseValue::kZero && value != ista::TimingCaseValue::kOne) continue;
    const auto pin = resolveSdcPin(ports, name);
    if (design.isPinAlive(pin)) explicit_pin_const[pin] = value == ista::TimingCaseValue::kOne;
  }
  for (const auto& [name, tie] : auth_supply_ties) {
    const auto pin = resolveSdcPin(ports, name);
    if (!design.isPinAlive(pin) || explicit_pin_const.contains(pin)) continue;
    const NetId live_net = design.pinNet(pin);
    if (tie.orig_net.empty() ? live_net == kInvalidId
                             : design.isNetAlive(live_net) && design.netName(live_net) == tie.orig_net)
      explicit_pin_const.emplace(pin, tie.value);
  }
  live_pin_const = explicit_pin_const;

  using Op = LogicTermToken::Op;
  using Value = std::optional<bool>;
  std::vector<Value> stack;
  auto evalTokens = [&](InstId iid, const std::vector<LogicTermToken>& tokens) -> Value {
    stack.clear();
    for (const auto& token : tokens) {
      switch (token.op) {
        case Op::kPort: stack.push_back(liveCaseValue(iid, token.port_name)); break;
        case Op::kZero: case Op::kOne: stack.emplace_back(token.op == Op::kOne); break;
        case Op::kNot:
          if (stack.empty()) return {};
          if (stack.back()) stack.back() = !*stack.back();
          break;
        case Op::kAnd: case Op::kOr: case Op::kXor: {
          if (stack.size() < 2) return {};
          const auto b = stack.back();
          stack.pop_back();
          auto& a = stack.back();
          if (token.op == Op::kAnd && (a == false || b == false)) a = false;
          else if (token.op == Op::kOr && (a == true || b == true)) a = true;
          else if (!a || !b) a.reset();
          else if (token.op == Op::kXor) a = *a != *b;
          // Otherwise both operands are the non-controlling value.
          break;
        }
        default: return {};
      }
    }
    return stack.size() == 1 ? stack.back() : Value{};
  };

  auto isDriver = [&](PinId pin) {
    const auto dir = design.pinDir(pin);
    return dir == PinDir::kInout || dir == (design.pinIsIoPort(pin) ? PinDir::kInput : PinDir::kOutput);
  };
  auto resolveNetValue = [&](NetId net) -> Value {
    Value resolved;
    for (PinId pin : design.netPins(net)) {
      if (!design.isPinAlive(pin) || !isDriver(pin)) continue;
      Value value;
      if (auto it = explicit_pin_const.find(pin); it != explicit_pin_const.end()) {
        value = it->second;
      } else {
        if (design.pinIsIoPort(pin)) return {};
        const auto iid = design.pinInst(pin);
        const auto mid = design.instMaster(iid);
        if (mid >= master_models.size()) return {};
        const auto& outputs = master_models[mid].ports;
        const auto output = outputs.find(std::string(design.pinTermName(pin)));
        if (output == outputs.end()) return {};
        const auto& port = output->second;
        if (!port.three_state_tokens.empty()) {
          const auto disabled = evalTokens(iid, port.three_state_tokens);
          if (!disabled) return {};
          if (*disabled) continue;
        } else if (port.is_three_state) {
          return {};
        }
        value = evalTokens(iid, port.func_tokens);
      }
      if (!value || (resolved && value != resolved)) return {};
      resolved = value;
    }
    return resolved;
  };

  // Each rebuild starts at unknown. A net becomes known only once all
  // drivers are definite or High-Z, so each fanout pin wakes its cell once.
  std::queue<NetId> pending;
  std::vector<bool> queued(design.numNetSlots());
  auto enqueue = [&](NetId net) {
    if (net >= queued.size() || queued[net] || !design.isNetAlive(net)) return;
    queued[net] = true;
    pending.push(net);
  };
  for (NetId net = 0; net < queued.size(); ++net) enqueue(net);
  while (!pending.empty()) {
    const auto net = pending.front();
    pending.pop();
    queued[net] = false;
    const auto value = resolveNetValue(net);
    if (!value || !live_net_const.emplace(net, *value).second) continue;
    for (PinId pin : design.netPins(net)) {
      if (!design.isPinAlive(pin) || explicit_pin_const.contains(pin)) continue;
      if (isDriver(pin) && design.pinDir(pin) != PinDir::kInout) continue;
      live_pin_const[pin] = *value;
      if (design.pinIsIoPort(pin)) continue;
      for (PinId out : design.instPins(design.pinInst(pin)))
        if (design.isPinAlive(out) && isDriver(out)) enqueue(design.pinNet(out));
    }
  }
}

void IstaIncBackend::pullSdcAndAuthoritativeBoundaries() {
  ensureSlotCapacities();
  const auto ports = indexIoPins();
  rebuildLiveCaseValues(ports);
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
  std::unordered_set<std::string> physical_sdc_clocks;
  for (const auto& [name, clk] : sdc.get_clock_map()) {
    clocks.intern(name);
    if (!clk.get_source_objects().empty()) physical_sdc_clocks.insert(name);
    if (clk.get_period() > 0 && static_cast<float>(clk.get_period() * 1e-9) == primary_clk_period_s)
      primary = name;
  }

  auto referencePin = [&](const std::string& name) { return resolveSdcPin(ports, name); };

  const auto& network = max_db->network();
  auto unchangedNet = [&](PinId pin, const std::string& name) {
    const auto it = network.pins().find(name);
    const auto net = design.pinNet(pin);
    return it != network.pins().end() && design.isNetAlive(net) &&
           design.netName(net) == it->second.get_net_name(max_db->strings());
  };

  // Stable parent links preserve each intermediate annotation and its local
  // polarity without copying a whole path per sink.
  struct ClockRoute {
    std::string name;
    PinId pin;
    bool inverted;
    const ClockRoute* parent;
    bool unchanged;
  };
  std::deque<ClockRoute> paths;
  std::unordered_map<PinId, std::vector<const ClockRoute*>> routes[2];
  live_clock_insts.clear();
  for (int m = 0; m < 2; ++m) {
    std::queue<const ClockRoute*> pending;
    auto visit = [&](PinId pin, const std::string& name, bool inverted, const ClockRoute* parent) {
      if (!design.isPinAlive(pin)) return;
      const auto pin_name = fullPinName(pin);
      const auto& clock = sdc.get_clock_map().at(name);
      if (!sdc.clockAllowsPin(name, clock.get_source_list(), pin_name)) return;
      auto& found = routes[m][pin];
      for (const auto* old : found)
        if (old->name == name && old->inverted == inverted) return;
      const bool unchanged = (!parent || parent->unchanged) && unchangedNet(pin, pin_name);
      paths.push_back({name, pin, inverted, parent, unchanged});
      found.push_back(&paths.back());
      pending.push(&paths.back());
    };
    for (const auto& [name, clock] : sdc.get_clock_map())
      for (const auto& source : clock.get_source_objects())
        visit(referencePin(source), name, false, nullptr);
    while (!pending.empty()) {
      const auto* route = pending.front();
      const auto pin = route->pin;
      pending.pop();
      const bool io = design.pinIsIoPort(pin);
      if (design.pinDir(pin) == (io ? PinDir::kInput : PinDir::kOutput)) {
        const auto net = design.pinNet(pin);
        if (design.isNetAlive(net)) {
          const auto src = fullPinName(pin);
          for (auto sink : design.netPins(net)) {
            if (!design.isPinAlive(sink) ||
                design.pinDir(sink) != (design.pinIsIoPort(sink) ? PinDir::kOutput : PinDir::kInput)) continue;
            const auto dst = fullPinName(sink);
            if (network.pins().contains(src) && network.pins().contains(dst) &&
                !sdc.clockAllowsNetArc(network, route->name, src, dst)) continue;
            visit(sink, route->name, route->inverted, route);
          }
        }
        continue;
      }
      if (io || design.pinDir(pin) != PinDir::kInput) continue;
      const auto iid = design.pinInst(pin);
      const auto mid = design.instMaster(iid);
      if (mid >= master_models.size()) continue;
      const auto& mm = master_models[mid];
      if (!mm.valid || (mm.is_sequential_corner[m] && !mm.is_clock_gating_corner[m])) continue;
      live_clock_insts.insert(iid);
      for (const auto& arc : mm.arcs) {
        if (arc.in_term != design.pinTermName(pin) || (m && arc.late_only_gate_clock) ||
            (mm.is_clock_gating_corner[m] && !mm.isGateClockArc(arc, m))) continue;
        const auto output = design.findInstPin(iid, arc.out_term);
        for (const auto& lane : arc.effectiveLanes(m)) {
          if (!lane.transitionMask() || (lane.raw_arc && !isVariantEnabled(iid, lane.raw_arc->get_when_expression()))) continue;
          if (lane.sense != ista::TimingArcSense::kNegative) visit(output, route->name, route->inverted, route);
          if (lane.sense != ista::TimingArcSense::kPositive) visit(output, route->name, !route->inverted, route);
        }
      }
    }
  }
  auto activeClocks = [&](PinId ck) {
    std::vector<std::string> names;
    for (const auto& corner : routes) {
      if (auto it = corner.find(ck); it != corner.end()) {
        for (const auto& route : it->second)
          if (std::ranges::find(names, route->name) == names.end()) names.push_back(route->name);
      }
    }
    const auto ck_name = fullPinName(ck);
    if (!names.empty() || ((!graph.points().empty() || !network.pins().empty()) && !unchangedNet(ck, ck_name))) return names;
    const auto point = graph.points().find(ck_name);
    if (point != graph.points().end()) {
      for (const auto& [name, state] : point->second.get_clock_state_map())
        if (!state.is_source_path_only && !physical_sdc_clocks.contains(name)) names.push_back(name);
    }
    // Model-only loads have no authoritative clock states to consult.
    if (names.empty() && (graph.points().empty() || path_delay))
      names.push_back(graph.points().empty() ? primary : "");
    return names;
  };

  // Resolve the local transition back to its source waveform once, at sync.
  auto edges = [&](const std::string& name, PinId ck, ista::TransType local, int m,
                   bool capture, const ista::TimingIoDelay* io) {
    std::vector<ClockEdge> result;
    const auto mode = analysisAt(capture ? 1 - m : m);
    const auto pin = io ? io->get_reference_pin() : fullPinName(ck);
    const auto def = sdc.get_clock_map().find(name);
    const bool defined = def != sdc.get_clock_map().end();
    auto append = [&](ista::TransType origin, const ClockRoute* route) {
      auto reference = pin;
      auto reference_rf = local;
      // Use the closest matching STA waveform, including the register CK
      // itself when the original path is intact.
      std::vector<std::pair<std::string, ista::TransType>> annotations;
      for (auto* step = route; step; step = step->parent) {
        reference = fullPinName(step->pin);
        reference_rf = step->inverted ? (origin == ista::TransType::kRise ? ista::TransType::kFall : ista::TransType::kRise) : origin;
        if (step->unchanged) {
          const auto* wave = ista::clockWaveform(*max_db, reference, name, origin);
          if (wave && wave->arrival(mode, reference_rf)) break;
        }
        if (sdc.clockPinConstraints().contains(reference)) annotations.emplace_back(reference, reference_rf);
      }
      auto values = ista::clockPinValues(*max_db, reference, name, mode, reference_rf, analysisAt(m), origin);
      // Overlay only the fields explicitly set along the new segment.
      // Nearer pins and clock-specific constraints take precedence.
      for (auto it = annotations.rbegin(); it != annotations.rend(); ++it) {
        const auto& [annotated, rf] = *it;
        const auto& by_clock = sdc.clockPinConstraints().at(annotated);
        auto apply = [&](const ista::ClockPinConstraint& constraint) {
          const auto variation = ista::clockVariation(mode);
          const auto& source = constraint.source_latency;
          if (source.contains(mode) && source.at(mode).contains(variation) && source.at(mode).at(variation).contains(rf))
            values.source_latency = source.at(mode).at(variation).at(rf);
          const auto& network_latency = constraint.network_latency;
          if (network_latency.contains(mode) && network_latency.at(mode).contains(rf))
            values.network_latency = network_latency.at(mode).at(rf);
          const auto uncertainty = m ? constraint.hold_uncertainty : constraint.setup_uncertainty;
          if (uncertainty) values.uncertainty = *uncertainty;
          if (constraint.propagated) values.propagated = *constraint.propagated;
        };
        if (by_clock.contains("")) apply(by_clock.at(""));
        if (by_clock.contains(name)) apply(by_clock.at(name));
      }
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
        else if (graph.points().empty() || (route && !values.propagated))
          edge.latency_s = (values.source_latency + values.network_latency) * 1e-9;
        else edge.latency_s = query.getClockArrival(reference, name, mode, reference_rf, origin) * 1e-9;
        edge.slew_s = query.getClockSlew(reference, name, mode, reference_rf, origin) * 1e-9;
        if (graph.points().empty()) edge.slew_s = default_in_slew_s;
      }
      const auto count = defined ? def->second.edgeCount() : 2;
      for (edge.index = origin == ista::TransType::kFall; edge.index < count; edge.index += 2)
        result.push_back(edge);
    };
    if (const auto it = routes[m].find(ck); it != routes[m].end()) {
      for (const auto& route : it->second) {
        if (route->name != name) continue;
        const auto origin = route->inverted ? (local == ista::TransType::kRise ? ista::TransType::kFall : ista::TransType::kRise) : local;
        append(origin, route);
      }
    } else if (io && pin.empty()) {
      // An IO delay without a reference pin uses the source waveform directly.
      append(local, nullptr);
    } else if (graph.points().empty() && !io && !routes[1 - m].contains(ck)) {
      // Model-only loads synthesize a primary edge without consulting STA.
      append(local, nullptr);
    } else if (!physical_sdc_clocks.contains(name) && !routes[1 - m].contains(ck)) {
      for (auto origin : ista::clockSourceTransitions(*max_db, pin, name, mode, local)) append(origin, nullptr);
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
  const bool separate_min = owned_min_liberty != nullptr || (min_db && min_db != max_db);
  std::vector<PinId> outputs;
  const uint32_t np = design.numPinSlots();
  for (PinId pid = 0; pid < np; ++pid) {
    auto& ps = pin_states[pid];
    if (!design.isPinAlive(pid)) {
      ps = PinState{};
      continue;
    }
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
        for (int m = 0; m < 2; ++m) ps.is_static_clock_corner[m] = pit->second.is_clock[m];
      }
      if (design.pinDir(pid) == PinDir::kOutput) {
        for (int m = 0; m < 2; ++m) ps.is_static_clock_corner[m] |= mm->is_clock_gating_corner[m];
      }
    }

    const NetId nid = design.pinNet(pid);
    if (nid != kInvalidId && design.isClockNet(nid))
      ps.is_static_clock_corner[0] = ps.is_static_clock_corner[1] = true;

    const ista::TimingPoint* tp = nullptr;
    auto tpit = graph.points().find(fname);
    if (tpit != graph.points().end()) {
      tp = &tpit->second;
      if (tp->get_is_clock_point()) {
        ps.is_static_clock_corner[0] = true;
        if (!separate_min) ps.is_static_clock_corner[1] = true;
      }
    }
    if (min_db && min_db != max_db) {
      const auto& points = min_db->graph().points();
      if (auto it = points.find(fname); it != points.end() && it->second.get_is_clock_point())
        ps.is_static_clock_corner[1] = true;
    }
    ps.resetClockRole();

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
    const bool clock_in_both = ps.is_clock_corner[0] && ps.is_clock_corner[1];
    if (is_io && !clock_in_both && design.pinDir(pid) == PinDir::kInput) {
      for (int m = 0; m < 2; ++m) {
        if (ps.is_clock_corner[m]) continue;
        ps.is_startpoint_corner[m] = ps.is_startpoint = true;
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
      if (ps.is_startpoint) startpoints.push_back(pid);
    } else if (is_io && !clock_in_both && design.pinDir(pid) == PinDir::kOutput) {
      outputs.push_back(pid);
      for (int m = 0; m < 2; ++m) {
        if (ps.is_clock_corner[m]) continue;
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
          if (!candidates.empty()) ps.is_endpoint = true;
        }
      }
      if (ps.is_endpoint) {
        has_output_delay = true;
        endpoints.push_back(pid);
      }
    } else if (!is_io && mm && (mm->is_sequential || mm->is_clock_gating)) {
      const std::string term(design.pinTermName(pid));
      if (design.pinDir(pid) == PinDir::kOutput) {
        if (mm->is_clock_gating_corner[0] && mm->is_clock_gating_corner[1]) continue;
        // Bind each Q only to its actual triggering pins and polarities.
        for (const auto& arc : mm->arcs) {
          if (!arc.anyClockArc() || arc.out_term != term) continue;
          const auto ck = design.findInstPin(iid, arc.in_term);
          if (ck == kInvalidId) continue;
          for (const auto& name : activeClocks(ck)) {
            for (int m = 0; m < 2; ++m) {
              if (mm->is_clock_gating_corner[m] || !arc.has_corner_arc[m] || !arc.is_clock_arc[m]) continue;
              const auto active = launchOutputEdges(arc, m, mm->is_falling_edge, *this, iid);
              for (int local = 0; local < 2; ++local) {
                if (!active[local][0] && !active[local][1]) continue;
                for (const auto& edge : edges(name, ck, toIstaRf(rfAt(local)), m, false, nullptr)) {
                  for (int r = 0; r < 2; ++r) {
                    if (!active[local][r]) continue;
                    seed(pid, m, r, LaunchClass::kReg, edge, 0, 0);
                    ps.is_startpoint_corner[m] = true;
                    ps.is_startpoint = true;
                  }
                }
              }
            }
          }
        }
        if (ps.is_startpoint) startpoints.push_back(pid);
      } else if (!clock_in_both && design.pinDir(pid) == PinDir::kInput) {
        ps.is_async_check_endpoint = mm->async_check_data_ports.contains(term) &&
                                     !mm->check_data_ports.contains(term);
        if (!ps.is_async_check_endpoint && !mm->check_data_ports.contains(term)) continue;
        forEachEffectiveCheck(mm->check_arcs[0], mm->check_arcs[1],
                              [&](int m, const auto* arc, bool, uint8_t mask, const ista::TimingArc* variant) {
          if (ps.is_clock_corner[m] || arc->get_data_port() != term) return;
          if (variant && !isVariantEnabled(iid, variant->get_when_expression())) return;
          using Type = ista::TimingCheckType;
          const auto type = arc->get_check_type();
          if (!m && type != Type::kSetup && type != Type::kRecovery && type != Type::kClockGatingSetup) return;
          const bool is_async = type == Type::kRecovery || type == Type::kRemoval;
          const auto ck = design.findInstPin(iid, arc->get_clock_port());
          if (ck == kInvalidId) return;
          for (const auto& name : activeClocks(ck)) {
            if (!arc->captureClock().empty() && name != arc->captureClock()) continue;
            for (const auto& edge : edges(name, ck, arc->get_clock_trans_type(), m, true, nullptr)) {
              for (int r = 0; r < 2; ++r) {
                if (!(mask & (1u << r))) continue;
                boundaries[pid].captures[m][r].push_back(
                    {edge, std::nullopt, false, true, type == Type::kClockGatingHold, is_async, type, arc->captureClock()});
                ps.is_endpoint = true;
              }
            }
          }
        });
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
      for (int m = 0; m < 2; ++m) {
        if (pin_states[pin].is_clock_corner[m]) continue;
        for (int r = 0; r < 2; ++r)
          if (boundaries[pin].launches[m][r].empty())
            seed(pin, m, r, LaunchClass::kIo, {}, 0, pin_states[pin].slew[m][r]);
      }
    }
    for (PinId pin : outputs) {
      pin_states[pin].is_endpoint = true;
      endpoints.push_back(pin);
      for (int m = 0; m < 2; ++m) {
        if (pin_states[pin].is_clock_corner[m]) continue;
        for (auto& rf : boundaries[pin].captures[m]) rf.emplace_back().fallback = true;
      }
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
    const auto& max_cells = max_db->liberty().get_cell_map();
    for (MasterId mid = 0; mid < design.numMasters(); ++mid) {
      const std::string name(design.masterName(mid));
      auto it = library->get_cell_map().find(name);
      const auto max_it = max_cells.find(name);
      if (it == library->get_cell_map().end() || max_it == max_cells.end()) continue;
      ++matched;
      const auto& min_cell = it->second;
      const auto& max_cell = max_it->second;
      const auto terms = collectDesignMasterTerms(design, mid);
      ista::EarlyDelayCoverage coverage;
      for (const auto& arc : max_cell.get_cell_arc_list())
        if (arc.analysisType() != ista::AnalysisType::kMin) coverage.addLate(max_cell, arc);
      for (const auto& arc : min_cell.get_cell_arc_list())
        if (isEffectiveMinDelayArc(terms, max_cell, min_cell, arc)) coverage.addEarlyCandidate(min_cell, arc);
      coverage.finalize(!max_cell.get_is_clock_gating() && min_cell.get_is_clock_gating());
      for (const auto& arc : min_cell.get_cell_arc_list()) {
        if (isEffectiveMinDelayArc(terms, max_cell, min_cell, arc) &&
            coverage.acceptsEarly(arc.get_source_port(), arc.get_sink_port()))
          ++early;
      }
      for (const auto& check : min_cell.get_check_arc_list()) {
        if (ista::isEarlyCheckType(check.get_check_type()) && ista::checkTransitionMask(check) &&
            isBindableHoldCheck(terms, max_cell, min_cell, check)) ++hold;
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

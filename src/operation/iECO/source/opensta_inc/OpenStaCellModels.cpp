// SPDX-License-Identifier: GPL-3.0-or-later
#include "OpenStaIncInternal.hpp"

#include <algorithm>
#include <cmath>
#include <unordered_map>

#include "sta/EquivCells.hh"
#include "sta/FuncExpr.hh"
#include "sta/PortDirection.hh"
#include "sta/Sequential.hh"
#include "sta/TableModel.hh"
#include "sta/TimingArc.hh"
#include "sta/TimingModel.hh"
#include "sta/TimingRole.hh"

namespace ieco {

using namespace opensta_detail;

namespace {

struct StackPair {
  uint32_t pd = 1;  // pull-down series stack depth
  uint32_t pu = 1;  // pull-up series stack depth
};

bool evalFuncExprBool(const sta::FuncExpr* expr,
                      const std::unordered_map<std::string, bool>& vals, bool& out_val);

void collectFuncExprPorts(const sta::FuncExpr* expr, std::vector<std::string>& ports) {
  if (!expr) return;
  if (expr->op() == sta::FuncExpr::Op::port) {
    if (expr->port()) {
      const std::string nm(expr->port()->name());
      if (std::find(ports.begin(), ports.end(), nm) == ports.end()) {
        ports.push_back(nm);
      }
    }
    return;
  }
  collectFuncExprPorts(expr->left(), ports);
  collectFuncExprPorts(expr->right(), ports);
}

// Compute exact canonical CMOS pull-down / pull-up stack depth from the Boolean truth table
// for <= 6-input unate functions (immune to repeated-variable Liberty syntax like AOI22!).
bool computeCanonicalUnateStackDepth(const sta::FuncExpr* expr, StackPair& out) {
  if (!expr) return false;
  std::vector<std::string> ports;
  collectFuncExprPorts(expr, ports);
  const size_t n = ports.size();
  if (n == 0 || n > 6) return false;

  const uint32_t rows = 1u << n;
  const uint64_t full = ~uint64_t{0} >> (64u - rows);
  uint64_t tt = 0;
  std::unordered_map<std::string, bool> vals;
  vals.reserve(n * 2);
  for (uint32_t mask = 0; mask < rows; ++mask) {
    for (size_t i = 0; i < n; ++i) vals[ports[i]] = ((mask >> i) & 1u) != 0u;
    bool fv = false;
    if (!evalFuncExprBool(expr, vals, fv)) return false;
    if (fv) tt |= (uint64_t{1} << mask);
  }
  if (tt == 0u || tt == full) {
    out = {0u, 0u};
    return true;
  }

  // Check unateness per variable; flip positive-unate inputs so the function becomes
  // purely negative-unate (or purely positive-unate if inverted stage + output inverter).
  uint32_t pos_mask = 0u;
  uint32_t neg_mask = 0u;
  for (size_t i = 0; i < n; ++i) {
    const uint32_t bit = 1u << i;
    bool saw_pos = false, saw_neg = false;
    for (uint32_t m = 0; m < rows; ++m) {
      if (m & bit) continue;
      const bool f0 = ((tt >> m) & 1u) != 0u;
      const bool f1 = ((tt >> (m | bit)) & 1u) != 0u;
      if (!f0 && f1) saw_pos = true;
      if (f0 && !f1) saw_neg = true;
    }
    if (saw_pos && saw_neg) return false;  // non-unate (XOR/MUX): use syntactic fallback
    if (saw_pos) pos_mask |= bit;
    if (saw_neg) neg_mask |= bit;
  }
  // If all active inputs are positive-unate (e.g. AND/OR/AO22/OA22 = inverting stage + INV),
  // analyze the complemented inverting stage (!f); otherwise flip positive-unate inputs.
  uint64_t norm_tt = 0u;
  if (neg_mask == 0u && pos_mask != 0u) {
    norm_tt = (~tt) & full;
  } else {
    for (uint32_t m = 0; m < rows; ++m) {
      if ((tt >> (m ^ pos_mask)) & 1u) norm_tt |= (uint64_t{1} << m);
    }
  }

  // For a purely negative-unate CMOS stage:
  //   - Pull-down prime implicants = minimal-weight 0-minterms (series NMOS count = popcount(m)).
  //   - Pull-up prime implicants   = maximal-weight 1-minterms (series PMOS count = n - popcount(m)).
  uint32_t max_pd = 1u;
  uint32_t max_pu = 1u;
  for (uint32_t m = 0; m < rows; ++m) {
    const bool v = ((norm_tt >> m) & 1u) != 0u;
    if (!v) {
      bool is_min = true;
      for (size_t i = 0; i < n; ++i) {
        if ((m & (1u << i)) && !((norm_tt >> (m ^ (1u << i))) & 1u)) {
          is_min = false;
          break;
        }
      }
      if (is_min) max_pd = std::max<uint32_t>(max_pd, static_cast<uint32_t>(__builtin_popcount(m)));
    } else {
      bool is_max = true;
      for (size_t i = 0; i < n; ++i) {
        if (!(m & (1u << i)) && ((norm_tt >> (m | (1u << i))) & 1u)) {
          is_max = false;
          break;
        }
      }
      if (is_max) {
        max_pu = std::max<uint32_t>(max_pu, static_cast<uint32_t>(n - __builtin_popcount(m)));
      }
    }
  }
  out = {max_pd, max_pu};
  return true;
}

StackPair computeFuncStackDepth(const sta::FuncExpr* expr) {
  if (!expr) return {1u, 1u};
  switch (expr->op()) {
    case sta::FuncExpr::Op::port:
      return {1u, 1u};
    case sta::FuncExpr::Op::one:
    case sta::FuncExpr::Op::zero:
      return {0u, 0u};
    case sta::FuncExpr::Op::not_: {
      const auto a = computeFuncStackDepth(expr->left());
      return {a.pu, a.pd};
    }
    case sta::FuncExpr::Op::and_: {
      const auto a = computeFuncStackDepth(expr->left());
      const auto b = computeFuncStackDepth(expr->right());
      return {a.pd + b.pd, std::max(a.pu, b.pu)};
    }
    case sta::FuncExpr::Op::or_: {
      const auto a = computeFuncStackDepth(expr->left());
      const auto b = computeFuncStackDepth(expr->right());
      return {std::max(a.pd, b.pd), a.pu + b.pu};
    }
    case sta::FuncExpr::Op::xor_: {
      const auto a = computeFuncStackDepth(expr->left());
      const auto b = computeFuncStackDepth(expr->right());
      return {std::max(a.pd, b.pd) + 1u, std::max(a.pu, b.pu) + 1u};
    }
    default:
      return {1u, 1u};
  }
}

void emitFuncExprRpn(const sta::FuncExpr* expr, std::vector<LogicTermToken>& out) {
  if (!expr) return;
  switch (expr->op()) {
    case sta::FuncExpr::Op::port: {
      LogicTermToken tok;
      tok.op = LogicTermToken::Op::kPort;
      if (expr->port()) tok.port_name = expr->port()->name();
      out.push_back(std::move(tok));
      break;
    }
    case sta::FuncExpr::Op::one:
      out.push_back({LogicTermToken::Op::kOne, {}});
      break;
    case sta::FuncExpr::Op::zero:
      out.push_back({LogicTermToken::Op::kZero, {}});
      break;
    case sta::FuncExpr::Op::not_:
      emitFuncExprRpn(expr->left(), out);
      out.push_back({LogicTermToken::Op::kNot, {}});
      break;
    case sta::FuncExpr::Op::and_:
      emitFuncExprRpn(expr->left(), out);
      emitFuncExprRpn(expr->right(), out);
      out.push_back({LogicTermToken::Op::kAnd, {}});
      break;
    case sta::FuncExpr::Op::or_:
      emitFuncExprRpn(expr->left(), out);
      emitFuncExprRpn(expr->right(), out);
      out.push_back({LogicTermToken::Op::kOr, {}});
      break;
    case sta::FuncExpr::Op::xor_:
      emitFuncExprRpn(expr->left(), out);
      emitFuncExprRpn(expr->right(), out);
      out.push_back({LogicTermToken::Op::kXor, {}});
      break;
    default:
      break;
  }
}

bool isThreeStatePort(const sta::LibertyPort* port) {
  return (port->direction() && port->direction()->isAnyTristate()) ||
         port->tristateEnable() != nullptr;
}

bool isThreeStateArc(const sta::TimingArcSet* arc_set) {
  if (!arc_set || !arc_set->role()) return false;
  return arc_set->role() == sta::TimingRole::tristateEnable() ||
         arc_set->role() == sta::TimingRole::tristateDisable();
}

bool hasThreeStateSemantics(const sta::LibertyCell* cell) {
  if (!cell) return false;
  sta::LibertyCellPortBitIterator piter(cell);
  while (piter.hasNext()) {
    const sta::LibertyPort* port = piter.next();
    if (!port || port->isPwrGnd()) continue;
    if (isThreeStatePort(port)) return true;
  }
  for (const sta::TimingArcSet* arc_set : cell->timingArcSets()) {
    if (isThreeStateArc(arc_set)) return true;
  }
  return false;
}

void sortUnique(std::vector<std::string>& entries) {
  std::sort(entries.begin(), entries.end());
  entries.erase(std::unique(entries.begin(), entries.end()), entries.end());
}

std::vector<std::string> collectThreeStatePorts(const sta::LibertyCell* cell) {
  std::vector<std::string> ports;
  if (!cell) return ports;
  sta::LibertyCellPortBitIterator piter(cell);
  while (piter.hasNext()) {
    const auto* port = piter.next();
    if (port && !port->isPwrGnd() && isThreeStatePort(port)) ports.push_back(port->name());
  }
  // The arc source controls the high-impedance state of the destination.
  for (const auto* set : cell->timingArcSets()) {
    if (isThreeStateArc(set) && set->to()) ports.push_back(set->to()->name());
  }
  sortUnique(ports);
  return ports;
}

void appendArcSignature(std::vector<std::string>& entries, const sta::LibertyCell* cell,
                        const sta::TimingArcSet* set, std::string_view tag) {
  const auto* mode = cell && !set->modeName().empty() ? cell->findModeDef(set->modeName()) : nullptr;
  const auto* value = mode ? mode->findValueDef(set->modeValue()) : nullptr;
  const auto prefix = std::string(tag) + (set->from() ? set->from()->name() : "") + "->" +
                      (set->to() ? set->to()->name() : "") + ":" + set->role()->to_string() + ":" +
                      (set->cond() ? set->cond()->to_string() : "") + ":" +
                      set->sdfCondStart() + ":" + set->sdfCondEnd() + ":" +
                      set->modeName() + ":" + set->modeValue() + ":" +
                      (value && value->cond() ? value->cond()->to_string() : "") + ":" +
                      (value ? value->sdfCond() : "") + ":";
  if (set->arcs().empty()) entries.push_back(prefix + "empty");
  for (const auto* arc : set->arcs()) {
    if (!arc) continue;
    // TimingArc::to_string() dereferences the absent source port on clock tree paths.
    entries.push_back(prefix + arc->fromEdge()->to_string() + "->" + arc->toEdge()->to_string() + ":" +
                      std::to_string(static_cast<int>(arc->sense())) + (arc->model() ? ":1" : ":0"));
  }
}

std::vector<std::string> collectThreeStateSignature(const sta::LibertyCell* cell) {
  std::vector<std::string> entries;
  if (!cell) return entries;
  sta::LibertyCellPortBitIterator piter(cell);
  while (piter.hasNext()) {
    const auto* port = piter.next();
    if (!port || port->isPwrGnd() || !isThreeStatePort(port)) continue;
    entries.push_back("P:" + port->name() + ":" + (port->direction() ? std::string(port->direction()->name()) : "") +
                      ":" + (port->tristateEnable() ? port->tristateEnable()->to_string() : ""));
  }
  for (const auto* set : cell->timingArcSets()) {
    if (isThreeStateArc(set)) appendArcSignature(entries, cell, set, "A:");
  }
  sortUnique(entries);
  return entries;
}

std::vector<std::string> collectPropagationArcSignature(const sta::LibertyCell* cell, std::string_view corner_tag = "") {
  std::vector<std::string> entries;
  if (!cell) return entries;
  for (const auto* set : cell->timingArcSets()) {
    if (!set || !set->role() || set->role()->isTimingCheck()) continue;
    appendArcSignature(entries, cell, set, corner_tag);
  }
  sortUnique(entries);
  return entries;
}

bool isSequentialCheckRole(const sta::TimingRole* role) {
  return role == sta::TimingRole::setup() || role == sta::TimingRole::hold() ||
         role == sta::TimingRole::recovery() || role == sta::TimingRole::removal() ||
         role == sta::TimingRole::latchSetup() || role == sta::TimingRole::latchHold();
}

std::vector<std::string> collectTimingCheckSignature(const sta::LibertyCell* cell, std::string_view corner_tag = "",
                                                     bool include_sequential_checks = true) {
  std::vector<std::string> checks;
  if (!cell) return checks;
  for (const auto* set : cell->timingArcSets()) {
    if (!set || !set->role() || !set->role()->isTimingCheck() || !set->from() || !set->to()) continue;
    if (!include_sequential_checks && isSequentialCheckRole(set->role())) continue;
    // sdfCond() aliases sdfCondStart() for checks. Preserve both endpoints.
    appendArcSignature(checks, cell, set, corner_tag);
  }
  sortUnique(checks);
  return checks;
}

std::vector<std::string> collectSequentialModelSignature(const sta::LibertyCell* cell, std::string_view corner_tag = "") {
  std::vector<std::string> entries;
  if (!cell) return entries;
  const auto expr = [](const sta::FuncExpr* fn) { return fn ? fn->to_string() : std::string{}; };
  const auto name = [](const sta::LibertyPort* port) { return port ? port->name() : std::string{}; };
  for (const auto& seq : cell->sequentials()) {
    std::string entry(corner_tag);
    entry += seq.isRegister() ? "REG:" : "LATCH:";
    entry += expr(seq.clock()) + "|D=" + expr(seq.data());
    entry += "|C=" + expr(seq.clear()) + "|P=" + expr(seq.preset());
    entry += "|CP=" + std::to_string(static_cast<int>(seq.clearPresetOutput())) + "," +
             std::to_string(static_cast<int>(seq.clearPresetOutputInv()));
    entry += "|O=" + name(seq.output()) + "|OI=" + name(seq.outputInv());
    entries.push_back(std::move(entry));
  }
  if (const auto* st = cell->statetable()) {
    // Port order defines the meaning of the columns. Row order is immaterial.
    std::string table = std::string(corner_tag) + "ST:";
    for (const auto* port : st->inputPorts()) table += name(port) + ",";
    table += "/";
    for (const auto* port : st->internalPorts()) table += name(port) + ",";
    const auto values = [](const auto& column) {
      std::string result;
      for (auto value : column) result += std::to_string(static_cast<int>(value)) + ",";
      return result;
    };
    std::vector<std::string> rows;
    for (const auto& row : st->table()) {
      rows.push_back(values(row.inputValues()) + ":" + values(row.currentValues()) + ":" + values(row.nextValues()));
    }
    std::sort(rows.begin(), rows.end());
    for (const auto& row : rows) table += "[" + row + "]";
    entries.push_back(std::move(table));
  }
  std::sort(entries.begin(), entries.end());
  return entries;
}

bool hasAllOutputFunctions(const sta::LibertyCell* cell) {
  if (!cell) return false;
  bool has_output = false;
  sta::LibertyCellPortBitIterator piter(cell);
  while (piter.hasNext()) {
    const sta::LibertyPort* port = piter.next();
    if (!port || port->isPwrGnd() || !port->direction() || !port->direction()->isAnyOutput()) continue;
    if (!port->function()) return false;
    has_output = true;
  }
  return has_output;
}

std::string buildIcgEquivSignature(const sta::LibertyCell* cell) {
  if (!cell || !cell->isClockGate() || !hasAllOutputFunctions(cell)) return {};
  std::vector<std::string> port_sigs;
  sta::LibertyCellPortIterator piter(cell);
  while (piter.hasNext()) {
    const sta::LibertyPort* port = piter.next();
    if (!port || port->isPwrGnd()) continue;
    std::string ps = port->name() + ":";
    if (port->direction()) ps += std::string(port->direction()->name());
    if (port->isClock()) ps += ":C";
    if (port->isClockGateClock()) ps += ":CGC";
    if (port->isClockGateEnable()) ps += ":CGE";
    if (port->isClockGateOut()) ps += ":CGO";
    if (port->isRegClk()) ps += ":RC";
    if (port->isCheckClk()) ps += ":CC";
    if (const sta::FuncExpr* fn = port->function()) {
      ps += ":F(" + fn->to_string() + ")";
    }
    port_sigs.push_back(std::move(ps));
  }
  std::sort(port_sigs.begin(), port_sigs.end());

  std::string sig = "ICG|";
  if (cell->isClockGateLatchPosedge()) sig += "POS|";
  else if (cell->isClockGateLatchNegedge()) sig += "NEG|";
  else sig += "OTH|";
  for (const auto& s : port_sigs) sig += s + ";";

  // Missing or malformed state models cannot establish gate equivalence.
  for (const auto& seq : cell->sequentials()) {
    if (!seq.clock() || !seq.data()) return {};
  }
  if (const auto* st = cell->statetable()) {
    if (st->table().empty()) return {};
    for (const auto* port : st->inputPorts()) if (!port) return {};
    for (const auto* port : st->internalPorts()) if (!port) return {};
    for (const auto& row : st->table()) {
      if (row.inputValues().size() != st->inputPorts().size() ||
          row.currentValues().size() != st->internalPorts().size() ||
          row.nextValues().size() != st->internalPorts().size()) return {};
    }
  }
  const auto state = collectSequentialModelSignature(cell);
  if (state.empty()) return {};
  for (const auto& entry : state) sig += entry + ";";

  for (const auto& s : collectTimingCheckSignature(cell, "CHK:")) sig += s + ",";
  for (const auto& s : collectPropagationArcSignature(cell, "ARC:")) sig += s + ",";
  for (const auto& s : collectThreeStateSignature(cell)) sig += s + ",";
  return sig;
}

bool isDelayCellName(std::string_view cell_name) {
  std::string up(cell_name);
  for (char& ch : up) ch = static_cast<char>(std::toupper(static_cast<unsigned char>(ch)));
  return (up.find("DLY") != std::string::npos || up.find("DELAY") != std::string::npos ||
          up.find("DEL_") != std::string::npos || up.rfind("DEL", 0) == 0);
}

bool evalFuncExprBool(const sta::FuncExpr* expr,
                      const std::unordered_map<std::string, bool>& vals, bool& out_val) {
  if (!expr) return false;
  switch (expr->op()) {
    case sta::FuncExpr::Op::port: {
      if (!expr->port()) return false;
      auto it = vals.find(std::string(expr->port()->name()));
      if (it == vals.end()) return false;
      out_val = it->second;
      return true;
    }
    case sta::FuncExpr::Op::one:
      out_val = true;
      return true;
    case sta::FuncExpr::Op::zero:
      out_val = false;
      return true;
    case sta::FuncExpr::Op::not_: {
      bool a = false;
      if (!evalFuncExprBool(expr->left(), vals, a)) return false;
      out_val = !a;
      return true;
    }
    case sta::FuncExpr::Op::and_: {
      bool a = false, b = false;
      if (!evalFuncExprBool(expr->left(), vals, a) ||
          !evalFuncExprBool(expr->right(), vals, b)) {
        return false;
      }
      out_val = a && b;
      return true;
    }
    case sta::FuncExpr::Op::or_: {
      bool a = false, b = false;
      if (!evalFuncExprBool(expr->left(), vals, a) ||
          !evalFuncExprBool(expr->right(), vals, b)) {
        return false;
      }
      out_val = a || b;
      return true;
    }
    case sta::FuncExpr::Op::xor_: {
      bool a = false, b = false;
      if (!evalFuncExprBool(expr->left(), vals, a) ||
          !evalFuncExprBool(expr->right(), vals, b)) {
        return false;
      }
      out_val = (a != b);
      return true;
    }
    default:
      return false;
  }
}

bool hasSequentialTimingCheck(const sta::LibertyCell* cell) {
  // Width, period and other non-sequential checks also occur on ordinary buffers.
  for (const auto* set : cell->timingArcSets()) {
    if (set && isSequentialCheckRole(set->role())) return true;
  }
  return false;
}

bool isOpaqueEtmMacro(const sta::LibertyCell* cell) {
  return cell && cell->isMacro() && !cell->hasSequentials() && !cell->statetable() && !cell->isClockGate();
}

bool isSequentialLibertyCell(const sta::LibertyCell* cell) {
  return cell && (cell->hasSequentials() || cell->hasInferedRegTimingArcs() || hasSequentialTimingCheck(cell));
}

/// Canonical equivalence signature for single-output combinational cells that is
/// invariant to the output pin name (e.g., NOR4BX1P4/Z <-> NOR4BX4/Y,
/// OAI2BB1X4/Z <-> OAI2BB1X6/Y) while strictly preserving exact input pin names
/// and Boolean function.
std::string buildSingleOutputCombEquivSignature(const sta::LibertyCell* cell) {
  if (!cell || isSequentialLibertyCell(cell) || cell->isClockGate() || hasThreeStateSemantics(cell) ||
      isDelayCellName(cell->name())) {
    return {};
  }
  std::vector<std::string> in_ports;
  const sta::LibertyPort* out_port = nullptr;
  int out_count = 0;
  sta::LibertyCellPortIterator piter(cell);
  while (piter.hasNext()) {
    const sta::LibertyPort* port = piter.next();
    if (!port || port->isPwrGnd()) continue;
    const auto* dir = port->direction();
    if (!dir) return {};
    const bool is_in = dir->isAnyInput();
    const bool is_out = dir->isAnyOutput();
    if (is_in && is_out) return {};  // Exclude inout/bidirect cells
    if (is_in) {
      if (port->isClock()) return {};
      in_ports.emplace_back(port->name());
    } else if (is_out) {
      out_port = port;
      ++out_count;
    } else {
      return {};
    }
  }
  if (out_count != 1 || !out_port || !out_port->function() || in_ports.empty()) {
    return {};
  }
  std::sort(in_ports.begin(), in_ports.end());

  std::string sig = "COMB1|";
  for (const auto& ip : in_ports) sig += ip + ",";
  sig += "|";

  if (in_ports.size() <= 6) {
    uint64_t tt = 0;
    const uint32_t combos = 1u << in_ports.size();
    std::unordered_map<std::string, bool> vals;
    vals.reserve(in_ports.size() * 2 + 2);
    bool exact_ok = true;
    for (uint32_t mask = 0; mask < combos; ++mask) {
      for (size_t b = 0; b < in_ports.size(); ++b) {
        vals[in_ports[b]] = ((mask >> b) & 1u) != 0;
      }
      bool res = false;
      if (!evalFuncExprBool(out_port->function(), vals, res)) {
        exact_ok = false;
        break;
      }
      if (res) tt |= (1ULL << mask);
    }
    if (exact_ok) {
      sig += "TT:" + std::to_string(tt);
      return sig;
    }
  }
  std::vector<LogicTermToken> rpn;
  emitFuncExprRpn(out_port->function(), rpn);
  if (rpn.empty()) return {};
  for (const auto& t : rpn) {
    sig += std::to_string(static_cast<int>(t.op)) + ":" + t.port_name + ";";
  }
  return sig;
}

const sta::LibertyPort* resolveOutputPort(const sta::LibertyCell* lcell,
                                          std::string_view out_term) {
  if (!lcell) return nullptr;
  if (!out_term.empty()) {
    if (const sta::LibertyPort* exact = lcell->findLibertyPort(out_term)) {
      return exact;
    }
  }
  // Fallback for single-output cells whose output pin name differs across drive
  // strengths (e.g. querying NOR4BX4H7L with NOR4BX1P4H7L's "Z" pin name).
  const sta::LibertyPort* unique_out = nullptr;
  int out_count = 0;
  sta::LibertyCellPortIterator piter(lcell);
  while (piter.hasNext()) {
    const sta::LibertyPort* port = piter.next();
    if (!port || port->isPwrGnd() || !port->direction() || !port->direction()->isAnyOutput()) {
      continue;
    }
    unique_out = port;
    ++out_count;
  }
  return (out_count == 1) ? unique_out : nullptr;
}

float computeDriveResForCell(const sta::LibertyCell* cell, const sta::MinMax* min_max) {
  if (!cell) return 0.0f;
  float best_r = 0.0f;
  sta::LibertyCellPortIterator piter(cell);
  while (piter.hasNext()) {
    const sta::LibertyPort* port = piter.next();
    if (!port || port->isPwrGnd() || !port->direction() || !port->direction()->isAnyOutput()) {
      continue;
    }
    const float rr = port->driveResistance(sta::RiseFall::rise(), min_max);
    const float rf = port->driveResistance(sta::RiseFall::fall(), min_max);
    const float r = std::max(rr, rf);
    if (std::isfinite(r) && r > 0.0f) {
      best_r = (best_r > 0.0f) ? std::min(best_r, r) : r;
    }
  }
  return best_r;
}

NldmSurface extractNldmSurface(const sta::TableModel* model) {
  NldmSurface surf;
  if (!model || !model->table()) return surf;
  const sta::Table& tbl = *model->table();
  const int order = tbl.order();

  // OpenSTA stores Liberty table axes & values natively in SI seconds / Farads.
  constexpr float kSecToPs = 1e12f;
  constexpr float kFaradToPf = 1e12f;

  auto isCapVar = [](sta::TableAxisVariable v) {
    return v == sta::TableAxisVariable::total_output_net_capacitance ||
           v == sta::TableAxisVariable::equal_or_opposite_output_net_capacitance;
  };

  if (order == 0) {
    const float v_ps = tbl.value(0, 0, 0) * kSecToPs;
    surf.slew_axis_ps = {10.0f, 100.0f};
    surf.cap_axis_pf = {0.001f, 0.050f};
    surf.values_ps = {v_ps, v_ps, v_ps, v_ps};
    return surf;
  }

  if (order == 1) {
    const sta::TableAxis* a1 = tbl.axis1();
    if (!a1 || a1->size() == 0) return surf;
    const size_t n0 = a1->size();
    if (isCapVar(a1->variable())) {
      surf.slew_axis_ps = {10.0f, 100.0f};
      surf.cap_axis_pf.reserve(n0);
      for (float c : a1->values()) surf.cap_axis_pf.push_back(c * kFaradToPf);
      surf.values_ps.resize(2 * n0);
      for (size_t j = 0; j < n0; ++j) {
        const float v = tbl.value(j) * kSecToPs;
        surf.values_ps[j] = v;
        surf.values_ps[n0 + j] = v;
      }
    } else {
      surf.slew_axis_ps.reserve(n0);
      for (float s : a1->values()) surf.slew_axis_ps.push_back(s * kSecToPs);
      surf.cap_axis_pf = {0.001f, 0.050f};
      surf.values_ps.resize(n0 * 2);
      for (size_t i = 0; i < n0; ++i) {
        const float v = tbl.value(i) * kSecToPs;
        surf.values_ps[i * 2 + 0] = v;
        surf.values_ps[i * 2 + 1] = v;
      }
    }
    return surf;
  }

  if (order >= 2) {
    const sta::TableAxis* a1 = tbl.axis1();
    const sta::TableAxis* a2 = tbl.axis2();
    if (!a1 || !a2 || a1->size() == 0 || a2->size() == 0) return surf;
    const size_t n1 = a1->size();
    const size_t n2 = a2->size();
    const bool cap_first = isCapVar(a1->variable());
    if (!cap_first) {
      surf.slew_axis_ps.reserve(n1);
      surf.cap_axis_pf.reserve(n2);
      for (float s : a1->values()) surf.slew_axis_ps.push_back(s * kSecToPs);
      for (float c : a2->values()) surf.cap_axis_pf.push_back(c * kFaradToPf);
      surf.values_ps.resize(n1 * n2);
      for (size_t i = 0; i < n1; ++i) {
        for (size_t j = 0; j < n2; ++j) {
          surf.values_ps[i * n2 + j] = tbl.value(i, j) * kSecToPs;
        }
      }
    } else {
      surf.slew_axis_ps.reserve(n2);
      surf.cap_axis_pf.reserve(n1);
      for (float s : a2->values()) surf.slew_axis_ps.push_back(s * kSecToPs);
      for (float c : a1->values()) surf.cap_axis_pf.push_back(c * kFaradToPf);
      surf.values_ps.resize(n2 * n1);
      for (size_t i_slew = 0; i_slew < n2; ++i_slew) {
        for (size_t j_cap = 0; j_cap < n1; ++j_cap) {
          surf.values_ps[i_slew * n1 + j_cap] = tbl.value(j_cap, i_slew) * kSecToPs;
        }
      }
    }
  }
  return surf;
}

}  // namespace

// ============================================================================
// Master Cache Builder (Liberty -> MasterId lookup, equivCells, dont_use)
// ============================================================================

sta::LibertyCell* OpenStaIncBackend::resolveMasterLibertyCell(MasterId mid, int corner_idx) const {
  if (mid >= master_caches_.size()) return nullptr;
  const auto& mc = master_caches_[mid];
  if (corner_idx == 1 && mc.lib_cell[1]) return mc.lib_cell[1];
  return mc.lib_cell[0];
}

void OpenStaIncBackend::syncMasterMetadataToDesign() {
  std::vector<int8_t> overrides(design_.numMasters(), -1);
  for (MasterId mid = 0; mid < master_caches_.size() && mid < overrides.size(); ++mid) {
    const auto& mc = master_caches_[mid];
    const auto* cell = mc.lib_cell[0] ? mc.lib_cell[0] : (mc.lib_cell[1] ? mc.lib_cell[1] : mc.link_cell);
    if (!cell || design_.masterName(mid) != cell->name()) continue;
    overrides[mid] = (mc.is_sequential && !mc.is_clock_gating) ? 1 : 0;
    if (cell->dontUse()) design_.setDontUseMaster(mid, true);
  }
  design_.setMasterSequentialOverrides(this, overrides);
  published_seq_overrides_ = true;
}

bool OpenStaIncBackend::isLinkCellCompatible(const sta::LibertyCell* link_cell, const sta::LibertyCell* corner_cell) {
  if (!link_cell || !corner_cell) return false;
  // Opaque ETMs may split or prune sequential checks by corner. equivCells
  // compares all arcs for functionless cells, so compare the arc classes separately.
  const bool include_sequential_checks = !isOpaqueEtmMacro(link_cell);
  if (!sta::equivCellPorts(link_cell, corner_cell) || !sta::equivCellFuncs(link_cell, corner_cell) ||
      !sta::equivCellSequentials(link_cell, corner_cell) ||
      hasThreeStateSemantics(link_cell) != hasThreeStateSemantics(corner_cell) ||
      collectThreeStateSignature(link_cell) != collectThreeStateSignature(corner_cell) ||
      isSequentialLibertyCell(link_cell) != isSequentialLibertyCell(corner_cell) ||
      link_cell->hasSequentials() != corner_cell->hasSequentials() ||
      link_cell->isClockGate() != corner_cell->isClockGate() ||
      link_cell->isMacro() != corner_cell->isMacro() ||
      collectSequentialModelSignature(link_cell) != collectSequentialModelSignature(corner_cell) ||
      collectTimingCheckSignature(link_cell, "", include_sequential_checks) !=
          collectTimingCheckSignature(corner_cell, "", include_sequential_checks) ||
      collectPropagationArcSignature(link_cell) != collectPropagationArcSignature(corner_cell)) return false;
  return !link_cell->isClockGate() || buildIcgEquivSignature(link_cell) == buildIcgEquivSignature(corner_cell);
}

void OpenStaIncBackend::buildMasterCaches() {
  master_caches_.clear();
  if (!sta_ || !concrete_net_) return;

  const uint32_t n_masters = design_.numMasters();
  master_caches_.resize(n_masters);

  // Build LibertyCell equivalence table across all late-corner libraries
  sta::LibertyLibrarySeq equiv_libs;
  if (late_scene_) {
    const auto& libs = late_scene_->libertyLibraries(sta::MinMax::max());
    equiv_libs.assign(libs.begin(), libs.end());
  }
  if (equiv_libs.empty()) {
    std::unique_ptr<sta::LibertyLibraryIterator> liter(concrete_net_->libertyLibraryIterator());
    while (liter->hasNext()) {
      equiv_libs.push_back(liter->next());
    }
  }
  if (!equiv_libs.empty()) {
    sta_->makeEquivCells(&equiv_libs, nullptr);
  }

  std::unordered_map<const sta::LibertyCell*, MasterId> libcell_to_master;
  libcell_to_master.reserve(n_masters * 2);
  std::unordered_map<std::string, std::vector<MasterId>> icg_groups;
  std::unordered_map<std::string, std::vector<MasterId>> single_out_comb_groups;
  std::vector<std::string> group_sig(n_masters);
  std::vector<uint8_t> corner_class_mismatch(n_masters, 0);

  for (MasterId mid = 0; mid < n_masters; ++mid) {
    auto& mc = master_caches_[mid];
    const std::string_view mname = design_.masterName(mid);
    if (mname.empty()) continue;

    // A network-wide lookup can find a cell in any loaded library, including min.
    const auto scene_cell = [mname](sta::Scene* scene, const sta::MinMax* mode) -> sta::LibertyCell* {
      if (!scene) return nullptr;
      // LibertyLibrary::makeSceneMap lets the last definition win.
      const auto& libs = scene->libertyLibraries(mode);
      for (auto it = libs.rbegin(); it != libs.rend(); ++it) {
        auto* lib = *it;
        if (!lib) continue;
        if (auto* cell = lib->findLibertyCell(mname)) return cell;
      }
      return nullptr;
    };
    auto* late_cell = scene_cell(late_scene_, sta::MinMax::max());
    auto* early_cell = early_scene_ == late_scene_ ? late_cell : scene_cell(early_scene_, sta::MinMax::min());
    if (!early_cell) early_cell = late_cell;
    mc.lib_cell[0] = late_cell;
    mc.lib_cell[1] = early_cell;
    const auto& link_paths = config_.link_lib_paths;
    mc.link_cell = link_paths.empty() ? late_cell : concrete_net_->findLibertyCell(mname);
    if (!link_paths.empty() && mc.link_cell &&
        std::ranges::find(link_paths, mc.link_cell->libertyLibrary()->filename()) == link_paths.end()) {
      mc.link_cell = nullptr;
    }

    // Preserve protection flags even when this master has no setup model.
    if (!late_cell && !early_cell && !mc.link_cell) continue;
    auto& ports = mc.three_state_ports;
    const bool late_seq = isSequentialLibertyCell(late_cell);
    bool mismatch = false;
    const auto collect_metadata = [&](const sta::LibertyCell* cell) {
      if (!cell) return;
      const bool sequential = cell == late_cell ? late_seq : isSequentialLibertyCell(cell);
      if (late_cell && cell != late_cell) {
        mismatch |= late_seq != sequential || late_cell->isClockGate() != cell->isClockGate() ||
                    late_cell->isMacro() != cell->isMacro() || late_cell->hasSequentials() != cell->hasSequentials();
      }
      const auto extra = collectThreeStatePorts(cell);
      ports.insert(ports.end(), extra.begin(), extra.end());
      mc.is_three_state |= hasThreeStateSemantics(cell);
      mc.is_sequential |= sequential;
      mc.is_clock_gating |= cell->isClockGate();
      mc.is_macro |= cell->isMacro();
    };
    collect_metadata(late_cell);
    if (early_cell != late_cell) collect_metadata(early_cell);
    if (mc.link_cell != late_cell && mc.link_cell != early_cell) collect_metadata(mc.link_cell);
    sortUnique(ports);
    mc.is_three_state |= !ports.empty();
    if (!late_cell || !mc.link_cell) {
      mc.equiv_masters = {mid};
      continue;
    }
    libcell_to_master[late_cell] = mid;

    mc.lib_area = static_cast<double>(late_cell->area());
    corner_class_mismatch[mid] = mismatch;
    if (!mc.is_three_state && !mc.is_sequential && !mc.is_clock_gating && !mc.is_macro && !mismatch) {
      mc.is_buffer = late_cell->isBuffer();
      mc.is_inverter = late_cell->isInverter();
    }
    mc.lib_name = late_cell->libertyLibrary() ? late_cell->libertyLibrary()->name() : "";

    // Leakage power in Watts (SI)
    float leak = 0.0f;
    bool leak_exists = false;
    late_cell->leakagePower(leak, leak_exists);
    if (leak_exists && std::isfinite(leak) && leak > 0.0f) {
      mc.leakage_w = static_cast<double>(leak);
    } else if (!late_cell->leakagePowers().empty()) {
      double sum = 0.0;
      for (const auto& lp : late_cell->leakagePowers()) {
        sum += static_cast<double>(lp.power());
      }
      mc.leakage_w = sum / static_cast<double>(late_cell->leakagePowers().size());
    }

    // Compute stack depth from output functions.
    uint32_t max_depth = 1u;
    sta::LibertyCellPortBitIterator piter(late_cell);
    while (piter.hasNext()) {
      const sta::LibertyPort* port = piter.next();
      if (!port || port->isPwrGnd()) continue;
      if (!port->function()) continue;
      StackPair dp;
      if (!computeCanonicalUnateStackDepth(port->function(), dp)) {
        dp = computeFuncStackDepth(port->function());
      }
      max_depth = std::max(max_depth, std::max(dp.pd, dp.pu));
    }
    mc.stack_depth = max_depth;

    // Drive resistance
    mc.drive_res_ohm[0] = computeDriveResForCell(late_cell, sta::MinMax::max());
    mc.drive_res_ohm[1] = computeDriveResForCell(early_cell, sta::MinMax::min());

    // Boolean equivalence alone does not preserve three-state enable semantics.
    if (mc.is_three_state || mc.is_macro || mismatch) continue;
    if (mc.is_clock_gating) {
      auto sig = buildIcgEquivSignature(late_cell);
      if (sig.empty()) continue;
      if (early_cell && early_cell != late_cell) {
        const auto early_sig = buildIcgEquivSignature(early_cell);
        if (early_sig.empty()) continue;
        sig += "|E:" + early_sig;
      }
      icg_groups[sig].push_back(mid);
      group_sig[mid] = std::move(sig);
    } else if (mc.is_sequential) {
      // Each corner must identify the state and how it drives every output bit.
      if (!late_cell->hasSequentials() || !hasAllOutputFunctions(late_cell) ||
          (early_cell && (!early_cell->hasSequentials() || !hasAllOutputFunctions(early_cell)))) {
        continue;
      }
      // Launch arcs alone must never make an unchecked sequential cell resizable.
      const bool separate_early = early_cell && early_cell != late_cell;
      auto append = [&](const std::vector<std::string>& entries) {
        mc.check_sig.insert(mc.check_sig.end(), entries.begin(), entries.end());
      };
      mc.check_sig = collectTimingCheckSignature(late_cell, "L:");
      if (separate_early) append(collectTimingCheckSignature(early_cell, "E:"));
      if (mc.check_sig.empty()) continue;
      append(collectSequentialModelSignature(late_cell, "LS:"));
      if (separate_early) append(collectSequentialModelSignature(early_cell, "ES:"));
      append(collectPropagationArcSignature(late_cell, "LA:"));
      if (separate_early) append(collectPropagationArcSignature(early_cell, "EA:"));
    } else {
      std::string comb_sig = buildSingleOutputCombEquivSignature(late_cell);
      if (!comb_sig.empty()) {
        single_out_comb_groups[comb_sig].push_back(mid);
        group_sig[mid] = std::move(comb_sig);
      }
    }
  }

  // Populate equiv_masters for every MasterId
  for (MasterId mid = 0; mid < n_masters; ++mid) {
    auto& mc = master_caches_[mid];
    sta::LibertyCell* lcell = mc.lib_cell[0];
    if (!lcell) continue;
    if (!mc.link_cell || mc.is_three_state || mc.is_macro || corner_class_mismatch[mid] ||
        (mc.is_sequential && !mc.is_clock_gating && mc.check_sig.empty())) {
      mc.equiv_masters = {mid};
      continue;
    }

    std::vector<MasterId> eq;
    if (mc.is_clock_gating) {
      // Clock-gating cells must satisfy full semantic equivalence (port roles/functions,
      // latch polarity, Sequential/Statetable transitions, and timing arcs). Never bypass
      // via sta_->equivCells(), which can group incompatible ICG state-table polarities.
      if (auto it = icg_groups.find(group_sig[mid]); it != icg_groups.end()) eq = it->second;
    } else {
      if (sta::LibertyCellSeq* seq = sta_->equivCells(lcell)) {
        for (sta::LibertyCell* ec : *seq) {
          auto it = libcell_to_master.find(ec);
          if (it == libcell_to_master.end() || corner_class_mismatch[it->second]) continue;
          const auto& other = master_caches_[it->second];
          if (other.is_clock_gating || other.is_three_state || other.is_macro || other.is_sequential != mc.is_sequential) continue;
          if (mc.is_sequential) {
            if (other.check_sig != mc.check_sig) continue;
            if (mc.lib_cell[1] && other.lib_cell[1] &&
                (mc.lib_cell[1] != lcell || other.lib_cell[1] != other.lib_cell[0]) &&
                !sta::equivCells(mc.lib_cell[1], other.lib_cell[1])) continue;
          }
          eq.push_back(it->second);
        }
      }
      if (!group_sig[mid].empty()) {
        auto git = single_out_comb_groups.find(group_sig[mid]);
        if (git != single_out_comb_groups.end() && git->second.size() > 1) {
          eq.insert(eq.end(), git->second.begin(), git->second.end());
        }
      }
    }
    if (eq.empty()) eq.push_back(mid);
    std::sort(eq.begin(), eq.end());
    eq.erase(std::unique(eq.begin(), eq.end()), eq.end());
    mc.equiv_masters = std::move(eq);
  }
}

// ============================================================================
// Cell Modeling Query Methods
// ============================================================================

std::vector<MasterId> OpenStaIncBackend::equivMasters(MasterId master) const {
  if (!attached_ || master >= master_caches_.size()) return {};
  if (master_caches_[master].equiv_masters.empty()) return {master};
  return master_caches_[master].equiv_masters;
}

uint32_t OpenStaIncBackend::cmosSeriesStackDepth(MasterId master) const {
  if (!attached_ || master >= master_caches_.size()) return 1u;
  return master_caches_[master].stack_depth;
}

double OpenStaIncBackend::cellLeakagePowerW(MasterId master) const {
  if (!attached_ || master >= master_caches_.size()) return 0.0;
  return master_caches_[master].leakage_w;
}

double OpenStaIncBackend::masterLibertyArea(MasterId master) const {
  if (!attached_ || master >= master_caches_.size()) return 0.0;
  return master_caches_[master].lib_area;
}

bool OpenStaIncBackend::isMasterBuffer(MasterId master) const {
  return attached_ && master < master_caches_.size() && master_caches_[master].is_buffer;
}

bool OpenStaIncBackend::isMasterInverter(MasterId master) const {
  return attached_ && master < master_caches_.size() && master_caches_[master].is_inverter;
}

bool OpenStaIncBackend::isMasterSequential(MasterId master) const {
  return attached_ && master < master_caches_.size() && master_caches_[master].is_sequential;
}

bool OpenStaIncBackend::isMasterClockGating(MasterId master) const {
  return attached_ && master < master_caches_.size() && master_caches_[master].is_clock_gating;
}

bool OpenStaIncBackend::isMasterThreeState(MasterId master) const {
  return attached_ && master < master_caches_.size() && master_caches_[master].is_three_state;
}

bool OpenStaIncBackend::isPinThreeState(PinId pin) const {
  if (!attached_ || !design_.isPinAlive(pin)) return false;
  if (design_.pinDir(pin) == PinDir::kInout) return true;
  if (design_.pinIsIoPort(pin)) return false;
  const InstId inst = design_.pinInst(pin);
  if (inst == kInvalidId || !design_.isInstAlive(inst)) return false;
  const MasterId mid = design_.instMaster(inst);
  if (mid >= master_caches_.size()) return false;
  const auto& mc = master_caches_[mid];
  if (!mc.is_three_state) return false;
  const auto& ports = mc.three_state_ports;
  auto matches = [&](std::string_view name) {
    return std::binary_search(ports.begin(), ports.end(), name);
  };
  const auto tname = design_.pinTermName(pin);
  return matches(tname) ||
         (tname.find('\\') != std::string_view::npos && matches(unescapePortName(tname))) ||
         (tname.find_first_of("/[]") != std::string_view::npos && matches(toStaFlatEscapedName(tname)));
}

bool OpenStaIncBackend::isMasterMacro(MasterId master) const {
  return attached_ && master < master_caches_.size() && master_caches_[master].is_macro;
}

float OpenStaIncBackend::masterPinCap(MasterId master, std::string_view term_name, CornerMode mode,
                                      RiseFall rf) const {
  if (!attached_) return 0.0f;
  sta::LibertyCell* lcell = resolveMasterLibertyCell(master, modeIdx(mode));
  if (!lcell) return 0.0f;
  const sta::LibertyPort* port = lcell->findLibertyPort(term_name);
  if (!port) return 0.0f;
  const float c = port->capacitance(toStaRf(rf), toStaMinMax(mode));
  return isStaFinite(c) ? c : 0.0f;
}

float OpenStaIncBackend::masterDriveResistance(MasterId master, CornerMode mode) const {
  if (!attached_ || master >= master_caches_.size()) return 0.0f;
  return master_caches_[master].drive_res_ohm[modeIdx(mode)];
}

float OpenStaIncBackend::masterMaxCap(MasterId master, std::string_view out_term) const {
  if (!attached_) return kPosInf;
  sta::LibertyCell* lcell = resolveMasterLibertyCell(master, 0);
  if (!lcell) return kPosInf;

  auto queryPort = [](const sta::LibertyPort* port) -> float {
    if (!port) return kPosInf;
    float limit = 0.0f;
    bool exists = false;
    port->capacitanceLimit(sta::MinMax::max(), limit, exists);
    if (!exists && port->direction()->isAnyOutput()) {
      port->libertyLibrary()->defaultMaxCapacitance(limit, exists);
    }
    return (exists && isStaFinite(limit) && limit > 0.0f) ? limit : kPosInf;
  };

  if (!out_term.empty()) {
    return queryPort(resolveOutputPort(lcell, out_term));
  }
  sta::LibertyCellPortIterator piter(lcell);
  while (piter.hasNext()) {
    const sta::LibertyPort* port = piter.next();
    if (port && !port->isPwrGnd() && port->direction() && port->direction()->isAnyOutput()) {
      return queryPort(port);
    }
  }
  return kPosInf;
}

float OpenStaIncBackend::masterMaxSlew(MasterId master, std::string_view term_name) const {
  if (!attached_) return kPosInf;
  sta::LibertyCell* lcell = resolveMasterLibertyCell(master, 0);
  if (!lcell) return kPosInf;

  auto queryPort = [&](const sta::LibertyPort* port) -> float {
    if (!port) return kPosInf;
    float limit = 0.0f;
    bool exists = false;
    port->slewLimit(sta::MinMax::max(), limit, exists);
    if (exists && isStaFinite(limit) && limit > 0.0f) return limit;
    if (!exists && port->direction()->isAnyOutput()) {
      port->libertyLibrary()->defaultMaxSlew(limit, exists);
      if (exists && isStaFinite(limit) && limit > 0.0f) return limit;
    }
    return kPosInf;
  };

  if (!term_name.empty()) {
    const sta::LibertyPort* port = lcell->findLibertyPort(term_name);
    if (!port) port = resolveOutputPort(lcell, term_name);
    return queryPort(port);
  }
  sta::LibertyCellPortIterator piter(lcell);
  while (piter.hasNext()) {
    const sta::LibertyPort* port = piter.next();
    if (port && !port->isPwrGnd() && port->direction() && port->direction()->isAnyOutput()) {
      return queryPort(port);
    }
  }
  return kPosInf;
}

std::string OpenStaIncBackend::masterLibraryName(MasterId master) const {
  if (!attached_ || master >= master_caches_.size()) return "";
  return master_caches_[master].lib_name;
}

CellArcPrediction OpenStaIncBackend::predictCellArc(MasterId master, std::string_view in_term,
                                                    std::string_view out_term, float load_cap_f,
                                                    float in_slew_s, CornerMode mode,
                                                    RiseFall out_rf) const {
  CellArcPrediction best;
  if (!attached_) return best;
  sta::LibertyCell* lcell = resolveMasterLibertyCell(master, modeIdx(mode));
  if (!lcell) return best;

  const sta::LibertyPort* from_port = lcell->findLibertyPort(in_term);
  const sta::LibertyPort* to_port = resolveOutputPort(lcell, out_term);
  if (!from_port || !to_port) return best;

  const sta::RiseFall* rf = toStaRf(out_rf);
  const sta::Pvt* pvt = nullptr;
  if (const sta::LibertyLibrary* lib = lcell->libertyLibrary()) {
    pvt = lib->defaultOperatingConditions();
  }

  const bool want_max = (mode == CornerMode::kLate);
  const float safe_slew = std::max(0.0f, in_slew_s);
  const float safe_cap = std::max(0.0f, load_cap_f);

  for (const sta::TimingArcSet* arc_set : lcell->timingArcSets(from_port, to_port)) {
    if (!arc_set || !arc_set->role() || arc_set->role()->isTimingCheck()) continue;
    const sta::TimingModel* raw_model = arc_set->model(rf);
    const auto* gate_model = dynamic_cast<const sta::GateTimingModel*>(raw_model);
    if (!gate_model) continue;

    float d = 0.0f;
    float s = 0.0f;
    gate_model->gateDelay(pvt, safe_slew, safe_cap, d, s);
    if (!isStaFinite(d) || !isStaFinite(s)) continue;

    if (!best.valid || (want_max ? (d > best.delay_s) : (d < best.delay_s))) {
      best.delay_s = d;
      best.slew_s = s;
      best.valid = true;
    }
  }
  return best;
}

std::vector<LogicTermToken> OpenStaIncBackend::masterOutputFunction(
    MasterId master, std::string_view out_term) const {
  std::vector<LogicTermToken> out;
  if (!attached_) return out;
  sta::LibertyCell* lcell = resolveMasterLibertyCell(master, 0);
  if (!lcell) return out;
  const sta::LibertyPort* port = lcell->findLibertyPort(out_term);
  if (!port || !port->function()) return out;
  emitFuncExprRpn(port->function(), out);
  return out;
}

std::vector<CellArcNldm> OpenStaIncBackend::masterNldmArcSets(MasterId master,
                                                              CornerMode mode) const {
  std::vector<CellArcNldm> out;
  if (!attached_) return out;
  const auto* cell = resolveMasterLibertyCell(master, modeIdx(mode));
  if (!cell) return out;
  for (const sta::TimingArcSet* set : cell->timingArcSets()) {
    if (!set || !set->from() || !set->to() ||
        set->role() != sta::TimingRole::combinational()) continue;
    const auto* r = dynamic_cast<const sta::GateTableModel*>(set->model(sta::RiseFall::rise()));
    const auto* f = dynamic_cast<const sta::GateTableModel*>(set->model(sta::RiseFall::fall()));
    // Do not silently drop an unmodelled condition from the worst-case envelope.
    if (!r || !f) return {};
    CellArcNldm arc;
    arc.in_term = set->from()->name();
    arc.out_term = set->to()->name();
    arc.sense = set->sense() == sta::TimingSense::positive_unate ? 1
              : set->sense() == sta::TimingSense::negative_unate ? -1 : 0;
    arc.cell_rise = extractNldmSurface(r->delayModel());
    arc.cell_fall = extractNldmSurface(f->delayModel());
    arc.rise_trans = extractNldmSurface(r->slewModel());
    arc.fall_trans = extractNldmSurface(f->slewModel());
    out.push_back(std::move(arc));
  }
  return out;
}

std::vector<CellArcNldm> OpenStaIncBackend::masterNldmArcs(MasterId master, CornerMode mode) const {
  std::vector<CellArcNldm> out;
  if (!attached_) return out;
  sta::LibertyCell* lcell = resolveMasterLibertyCell(master, modeIdx(mode));
  if (!lcell) return out;

  // Group combinational timing arc sets by (from_port, to_port)
  struct PairKey {
    const sta::LibertyPort* from = nullptr;
    const sta::LibertyPort* to = nullptr;
    bool operator==(const PairKey& o) const { return from == o.from && to == o.to; }
  };
  struct PairHash {
    size_t operator()(const PairKey& k) const {
      return std::hash<const void*>{}(k.from) ^ (std::hash<const void*>{}(k.to) * 0x9e3779b9ULL);
    }
  };

  std::unordered_map<PairKey, std::vector<const sta::TimingArcSet*>, PairHash> grouped;
  std::vector<PairKey> order;
  for (const sta::TimingArcSet* arc_set : lcell->timingArcSets()) {
    if (!arc_set || !arc_set->from() || !arc_set->to() || !arc_set->role()) continue;
    if (arc_set->role() != sta::TimingRole::combinational()) continue;
    const PairKey key{arc_set->from(), arc_set->to()};
    auto& vec = grouped[key];
    if (vec.empty()) order.push_back(key);
    vec.push_back(arc_set);
  }

  for (const PairKey& key : order) {
    const auto& sets = grouped[key];
    const sta::GateTableModel* best_r = nullptr;
    const sta::GateTableModel* best_f = nullptr;
    double best_score = -1.0;
    bool saw_pos = false;
    bool saw_neg = false;
    bool saw_non = false;

    for (const sta::TimingArcSet* aset : sets) {
      const auto sense = aset->sense();
      if (sense == sta::TimingSense::positive_unate) saw_pos = true;
      else if (sense == sta::TimingSense::negative_unate) saw_neg = true;
      else saw_non = true;

      const auto* gm_r = dynamic_cast<const sta::GateTableModel*>(aset->model(sta::RiseFall::rise()));
      const auto* gm_f = dynamic_cast<const sta::GateTableModel*>(aset->model(sta::RiseFall::fall()));
      if (!gm_r || !gm_f) continue;
      if (!gm_r->delayModel() || !gm_r->slewModel() || !gm_f->delayModel() || !gm_f->slewModel()) {
        continue;
      }
      // Score by midpoint delay to pick worst-case conditional arc consistently
      float dr = 0.0f, sr = 0.0f, df = 0.0f, sf = 0.0f;
      gm_r->gateDelay(nullptr, 50e-12f, 10e-15f, dr, sr);
      gm_f->gateDelay(nullptr, 50e-12f, 10e-15f, df, sf);
      const double score = static_cast<double>(dr) + static_cast<double>(df);
      if (!best_r || score > best_score) {
        best_r = gm_r;
        best_f = gm_f;
        best_score = score;
      }
    }
    if (!best_r || !best_f) continue;

    CellArcNldm arc;
    arc.in_term = key.from->name();
    arc.out_term = key.to->name();
    if (saw_non || (saw_pos && saw_neg)) {
      arc.sense = 0;
    } else if (saw_pos) {
      arc.sense = 1;
    } else if (saw_neg) {
      arc.sense = -1;
    } else {
      arc.sense = 0;
    }
    arc.cell_rise = extractNldmSurface(best_r->delayModel());
    arc.cell_fall = extractNldmSurface(best_f->delayModel());
    arc.rise_trans = extractNldmSurface(best_r->slewModel());
    arc.fall_trans = extractNldmSurface(best_f->slewModel());
    if (!arc.cell_rise.values_ps.empty() && !arc.cell_fall.values_ps.empty() &&
        !arc.rise_trans.values_ps.empty() && !arc.fall_trans.values_ps.empty()) {
      out.push_back(std::move(arc));
    }
  }

  return out;
}

}  // namespace ieco

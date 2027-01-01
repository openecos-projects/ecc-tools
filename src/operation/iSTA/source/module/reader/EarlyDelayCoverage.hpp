// SPDX-License-Identifier: MulanPSL-2.0
#pragma once

#include <algorithm>
#include <cstdint>
#include <map>
#include <set>
#include <string>
#include <tuple>
#include <utility>

#include "liberty/LibertyCell.hpp"
#include "liberty/TimingCellArc.hpp"
#include "liberty/TimingCheckArc.hpp"

namespace ista {

inline bool isEarlyCheckType(TimingCheckType type)
{
  return type == TimingCheckType::kHold || type == TimingCheckType::kRemoval || type == TimingCheckType::kClockGatingHold;
}

using CheckKey = std::tuple<TimingCheckType, std::string, TransType, std::string, std::string>;

inline CheckKey checkKey(const TimingCheckArc& arc)
{
  return {arc.get_check_type(), arc.get_clock_port(), arc.get_clock_trans_type(), arc.get_data_port(), arc.captureClock()};
}

inline bool hasTimingTable(const SparseEnumTable<TimingTable, TransType>& tables, TransType tr)
{
  return tables.contains(tr) && !tables.at(tr).get_value_list().empty();
}

inline std::string whenKey(const LogicExpression& expr)
{
  std::string key;
  for (const auto& term : expr.get_term_list()) {
    const auto& name = term.get_port_name();
    key += std::to_string(static_cast<int>(term.get_operation_type())) + ":" + std::to_string(name.size()) + ":" + name;
  }
  return key;
}

inline uint8_t checkVariantTransitionMask(const TimingArc& variant)
{
  const auto& tables = variant.get_check_table_map();
  return (hasTimingTable(tables, TransType::kRise) ? 1u : 0u) | (hasTimingTable(tables, TransType::kFall) ? 2u : 0u);
}

inline uint8_t checkTransitionMask(const TimingCheckArc& arc)
{
  uint8_t mask = 0;
  for (const auto& variant : arc.get_timing_arc_list())
    mask |= checkVariantTransitionMask(variant);
  return mask;
}

using WhenMasks = std::map<std::string, uint8_t>;

inline uint8_t coveredMask(const WhenMasks& masks, const std::string& key)
{
  const auto exact = masks.find(key);
  const auto unconditional = masks.find("");
  return (exact == masks.end() ? 0 : exact->second) | (unconditional == masks.end() ? 0 : unconditional->second);
}

class EarlyCheckCoverage
{
 public:
  void add(const TimingCheckArc& arc, const TimingArc& variant)
  {
    _masks[checkKey(arc)][whenKey(variant.get_when_expression())] |= checkVariantTransitionMask(variant);
  }

  uint8_t covered(const TimingCheckArc& arc, const TimingArc* variant) const
  {
    if (_masks.empty())
      return 0;
    const auto it = _masks.find(checkKey(arc));
    return it == _masks.end() ? 0 : coveredMask(it->second, variant ? whenKey(variant->get_when_expression()) : "");
  }

 private:
  std::map<CheckKey, WhenMasks> _masks;
};

// Bit index = 2 * input_is_fall + output_is_fall.
inline uint8_t delayVariantTransitionMask(bool is_clock, bool is_three_state, TransType trigger, TimingArcSense sense,
                                         bool has_rise, bool has_fall)
{
  const uint8_t outputs = (has_rise ? 1u : 0u) | (has_fall ? 2u : 0u);
  const uint8_t both_inputs = outputs | (outputs << 2);
  if (is_clock || is_three_state) {
    if (trigger == TransType::kRise)
      return outputs;
    if (trigger == TransType::kFall)
      return outputs << 2;
  } else if (sense == TimingArcSense::kPositive) {
    return both_inputs & 0b1001;
  } else if (sense == TimingArcSense::kNegative) {
    return both_inputs & 0b0110;
  }
  return both_inputs;
}

inline uint8_t delayVariantTransitionMask(const TimingCellArc& arc, const TimingArc& variant)
{
  if (variant.isRetaining())
    return 0;
  const auto& tables = variant.get_delay_table_map();
  return delayVariantTransitionMask(arc.get_is_clock_arc(), variant.isThreeStateArc(), variant.get_trigger_trans_type(),
                                    variant.get_sense(), hasTimingTable(tables, TransType::kRise), hasTimingTable(tables, TransType::kFall));
}

inline uint8_t delayTransitionMask(const TimingCellArc& arc)
{
  uint8_t mask = 0;
  for (const auto& variant : arc.get_timing_arc_list())
    mask |= delayVariantTransitionMask(arc, variant);
  return mask;
}

inline bool hasUsableDelayTable(const TimingCellArc& arc) { return delayTransitionMask(arc) != 0; }

inline bool isEffectiveClockArc(const LibertyCell& cell, const TimingCellArc& arc)
{
  if (arc.get_is_clock_arc())
    return true;
  if (!cell.get_is_clock_gating())
    return false;
  const auto& ports = cell.get_port_map();
  const auto port = ports.find(arc.get_source_port());
  return port != ports.end() && port->second.get_is_clock();
}

inline bool isSequentialCell(const LibertyCell& cell) {
  return cell.get_is_sequential() || !cell.get_sequential_groups().empty() || cell.get_has_state_table() ||
         (!cell.get_is_clock_gating() && std::ranges::any_of(cell.get_cell_arc_list(), [](const auto& arc) {
           return !arc.get_is_disable_arc() && arc.get_is_clock_arc();
         }));
}

inline bool referencesPort(const LogicExpression& expr, const std::string& name) {
  const auto& terms = expr.get_term_list();
  return std::any_of(terms.begin(), terms.end(), [&](const auto& term) {
    return term.get_operation_type() == LogicOperationType::kPort && term.get_port_name() == name;
  });
}

inline bool groupReferencesPort(const LibertySequentialGroup& group, const std::string& key,
                         const std::string& term) {
  const auto expr = group.expressions.find(key);
  if (expr != group.expressions.end() && referencesPort(expr->second, term)) return true;
  const auto raw = group.raw_attributes.find(key);
  return raw != group.raw_attributes.end() && raw->second == term;
}

inline bool usesControl(const LibertySequentialGroup& group, const std::string& term) {
  for (const auto* key : {"clocked_on", "clocked_on_also", "enable", "enable_also", "clear", "preset"}) {
    if (groupReferencesPort(group, key, term)) return true;
  }
  return false;
}

inline bool usesSequentialControl(const LibertyCell& cell, const std::string& term) {
  for (const auto& group : cell.get_sequential_groups()) {
    if (usesControl(group, term)) return true;
  }
  return false;
}

inline bool referencesSequentialState(const LibertyCell& cell, const std::string& term) {
  const auto port = cell.get_port_map().find(term);
  if (port == cell.get_port_map().end()) return false;
  const auto& fn = port->second.get_function_expression();
  for (const auto& group : cell.get_sequential_groups()) {
    for (const auto& state : group.state_variables) {
      if (referencesPort(fn, state)) return true;
    }
  }
  return false;
}

inline bool isClockPortInCell(const LibertyCell& cell, const std::string& term) {
  const auto port = cell.get_port_map().find(term);
  return port != cell.get_port_map().end() && port->second.get_is_clock();
}

inline bool isIndependentDataPath(const LibertyCell& cell, const std::string& src, const std::string& snk) {
  if (isClockPortInCell(cell, src) || referencesSequentialState(cell, snk)) return false;
  if (cell.get_sequential_groups().empty()) return true;
  // A control for one state may also drive an independent combinational output.
  const auto port = cell.get_port_map().find(snk);
  const bool has_function = port != cell.get_port_map().end() && !port->second.get_function_expression().get_is_empty();
  return has_function || !usesSequentialControl(cell, src);
}

inline bool isLatchDataPath(const LibertyCell& cell, const std::string& src, const std::string& snk) {
  for (const auto& group : cell.get_sequential_groups()) {
    if (!group.is_latch || group.state_variables.empty()) continue;
    if (!groupReferencesPort(group, "data_in", src) || usesControl(group, src)) continue;
    auto sink = cell.get_port_map().find(snk);
    if (sink == cell.get_port_map().end()) continue;
    const auto& fn = sink->second.get_function_expression();
    if (fn.get_is_empty()) continue;
    for (const auto& state : group.state_variables) {
      if (referencesPort(fn, state)) return true;
    }
  }
  return false;
}

inline bool isEffectiveSequentialOrGateDelayArc(const LibertyCell& cell, const TimingCellArc& arc) {
  if (cell.get_is_clock_gating()) return isEffectiveClockArc(cell, arc);
  if (!isSequentialCell(cell) || arc.get_is_clock_arc()) return true;
  const auto& src = arc.get_source_port();
  const auto& snk = arc.get_sink_port();
  return isLatchDataPath(cell, src, snk) || isIndependentDataPath(cell, src, snk);
}

// A transparent latch may have both launch and data paths to the same output.
class EarlyDelayCoverage
{
  static uint8_t outMask(uint8_t mask) { return (mask | (mask >> 2)) & 3u; }

  struct OutputCoverage
  {
    uint8_t mask = 0;
    WhenMasks by_when;

    void add(const std::string& key, uint8_t transitions)
    {
      mask |= outMask(transitions);
      by_when[key] |= outMask(transitions);
    }

    bool covers(const OutputCoverage& late) const
    {
      if ((mask & late.mask) != late.mask)
        return false;
      for (const auto& [key, required] : late.by_when)
        if ((coveredMask(by_when, key) & required) != required)
          return false;
      return true;
    }
  };

  struct PairCoverage
  {
    uint8_t late = 0;
    uint8_t early = 0;
    WhenMasks late_by_when;
    WhenMasks early_by_when;
    bool clock = false;
    bool nonclock = false;
    bool rejected = false;

    bool coversLate(bool changed_role) const
    {
      // Only the output polarity is shared across different roles.
      for (const auto& [key, mask] : late_by_when) {
        const auto available = coveredMask(early_by_when, key);
        const auto required = changed_role ? outMask(mask) : mask;
        if (((changed_role ? outMask(available) : available) & required) != required)
          return false;
      }
      return true;
    }

    bool accepted() const { return !rejected && early != 0; }
  };

 public:
  void addLate(const std::string& source, const std::string& sink, bool is_clock, const std::string& when_key, uint8_t mask)
  {
    if (!mask)
      return;
    auto& pair = _pairs[{source, sink}];
    pair.late |= mask;
    pair.late_by_when[when_key] |= mask;
    (is_clock ? _late_clock_outputs : _late_nonclock_outputs)[sink].add(when_key, mask);
  }

  void addLate(const LibertyCell& cell, const TimingCellArc& arc)
  {
    if (arc.get_is_disable_arc() || arc.get_is_clear_preset_arc())
      return;
    for (const auto& variant : arc.get_timing_arc_list())
      addLate(arc.get_source_port(), arc.get_sink_port(), isEffectiveClockArc(cell, arc), whenKey(variant.get_when_expression()),
              delayVariantTransitionMask(arc, variant));
  }

  void addEarlyCandidate(const LibertyCell& cell, const TimingCellArc& arc)
  {
    if (arc.get_is_disable_arc() || arc.get_is_clear_preset_arc())
      return;
    for (const auto& variant : arc.get_timing_arc_list()) {
      const auto mask = delayVariantTransitionMask(arc, variant);
      if (!mask)
        continue;
      auto& pair = _pairs[{arc.get_source_port(), arc.get_sink_port()}];
      pair.early |= mask;
      pair.early_by_when[whenKey(variant.get_when_expression())] |= mask;
      (isEffectiveClockArc(cell, arc) ? pair.clock : pair.nonclock) = true;
    }
  }

  void finalize(bool early_only_icg = false)
  {
    _early_clock_outputs.clear();
    _early_nonclock_outputs.clear();
    for (auto& [ports, pair] : _pairs) {
      const auto& sink = ports.second;
      const bool changed_role = pair.clock != pair.nonclock
                                && !(pair.clock ? _late_clock_outputs : _late_nonclock_outputs).contains(sink);
      pair.rejected = pair.late && !pair.coversLate(changed_role);
      if (!pair.accepted())
        continue;
      for (const auto& [key, mask] : pair.early_by_when) {
        if (pair.clock)
          _early_clock_outputs[sink].add(key, mask);
        if (pair.nonclock)
          _early_nonclock_outputs[sink].add(key, mask);
      }
    }

    // A change of source can displace every inherited arc of the other role.
    std::set<std::string> rejected_sinks;
    auto validate = [&](const auto& late, const auto& other_late, const auto& same_early, auto& replacement) {
      for (const auto& [sink, required] : late) {
        if (other_late.contains(sink) || same_early.contains(sink))
          continue;
        const auto it = replacement.find(sink);
        if (it != replacement.end() && !it->second.covers(required)) {
          rejected_sinks.insert(sink);
          replacement.erase(it);
        }
      }
    };
    validate(_late_clock_outputs, _late_nonclock_outputs, _early_clock_outputs, _early_nonclock_outputs);
    validate(_late_nonclock_outputs, _late_clock_outputs, _early_nonclock_outputs, _early_clock_outputs);
    // A gate changes propagation for the entire master. A partial switch
    // would suppress inherited data on every uncovered output.
    if (early_only_icg) {
      for (const auto& [sink, required] : _late_nonclock_outputs) {
        const auto it = _early_clock_outputs.find(sink);
        if (it == _early_clock_outputs.end() || !it->second.covers(required)) {
          _early_clock_outputs.clear();
          for (auto& [ports, pair] : _pairs)
            if (pair.clock)
              pair.rejected = true;
          break;
        }
      }
    }
    for (auto& [ports, pair] : _pairs)
      if (rejected_sinks.contains(ports.second))
        pair.rejected = true;
  }

  bool acceptsEarly(const std::string& source, const std::string& sink) const
  {
    const auto it = _pairs.find({source, sink});
    return it != _pairs.end() && it->second.accepted();
  }

  bool overrides(const std::string& source, const std::string& sink, bool is_clock) const
  {
    if (acceptsEarly(source, sink))
      return true;
    if (is_clock)
      return !_late_nonclock_outputs.contains(sink) && !_early_clock_outputs.contains(sink) && _early_nonclock_outputs.contains(sink);
    return !_late_clock_outputs.contains(sink) && _early_clock_outputs.contains(sink) && !_early_nonclock_outputs.contains(sink);
  }

  bool hasNonClockDelay(const std::string& sink) const { return _early_nonclock_outputs.contains(sink); }

 private:
  std::map<std::pair<std::string, std::string>, PairCoverage> _pairs;
  std::map<std::string, OutputCoverage> _late_clock_outputs, _late_nonclock_outputs;
  std::map<std::string, OutputCoverage> _early_clock_outputs, _early_nonclock_outputs;
};

}  // namespace ista

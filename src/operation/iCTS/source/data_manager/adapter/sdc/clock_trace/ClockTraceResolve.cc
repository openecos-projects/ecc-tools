// ***************************************************************************************
// Copyright (c) 2023-2025 Peng Cheng Laboratory
// Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip
//
// iEDA is licensed under Mulan PSL v2.
// You can use this software according to the terms and conditions of the Mulan PSL v2.
// You may obtain a copy of Mulan PSL v2 at:
// http://license.coscl.org.cn/MulanPSL2
//
// THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
// EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT,
// MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
//
// See the Mulan PSL v2 for more details.
// ***************************************************************************************
/**
 * @file ClockTraceResolve.cc
 * @author Dawn Li (dawnli619215645@gmail.com)
 * @date 2026-05-19
 * @brief Net resolution and traversal logic for SDC clock tracing.
 */

#include <algorithm>
#include <cstddef>
#include <deque>
#include <map>
#include <memory>
#include <optional>
#include <ranges>
#include <set>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "ClockTrace.hh"
#include "IdbCellMaster.h"
#include "IdbDesign.h"
#include "IdbEnum.h"
#include "IdbInstance.h"
#include "IdbNet.h"
#include "IdbPins.h"
#include "IdbTerm.h"
#include "Lib.hh"
#include "LibParserCpp.hh"
#include "SDCClockTraceAlgorithm.hh"
#include "TimingConstraints.hh"
#include "liberty_model/FastSTACondition.hh"

namespace icts::clock_trace {

namespace {

auto CollectOutputPins(idb::IdbInstance* inst) -> std::vector<idb::IdbPin*>
{
  std::vector<idb::IdbPin*> outputs;
  if (inst == nullptr || inst->get_pin_list() == nullptr) {
    return outputs;
  }
  for (auto* pin : inst->get_pin_list()->get_pin_list()) {
    if (IsOutputLike(pin)) {
      outputs.push_back(pin);
    }
  }
  return outputs;
}

auto CollectClockGateOutputPins(idb::IdbInstance* inst, idb::LibCell* lib_cell) -> std::vector<idb::IdbPin*>
{
  std::vector<idb::IdbPin*> outputs;
  if (inst == nullptr || inst->get_pin_list() == nullptr || lib_cell == nullptr) {
    return outputs;
  }
  for (auto* pin : inst->get_pin_list()->get_pin_list()) {
    auto* port = FindLibPort(lib_cell, pin);
    if (port != nullptr && port->isOutput() != 0U) {
      outputs.push_back(pin);
    }
  }
  return outputs;
}

auto CollectInputPins(idb::IdbInstance* inst) -> std::vector<idb::IdbPin*>
{
  std::vector<idb::IdbPin*> inputs;
  if (inst == nullptr || inst->get_pin_list() == nullptr) {
    return inputs;
  }
  for (auto* pin : inst->get_pin_list()->get_pin_list()) {
    if (IsInputLike(pin)) {
      inputs.push_back(pin);
    }
  }
  return inputs;
}

auto IsCaseConstrained(idb::IdbPin* pin, const CaseConstraintSet& case_constraints) -> bool
{
  if (pin == nullptr) {
    return false;
  }
  const auto full_name = PinFullName(pin);
  if (case_constraints.pin_names.contains(full_name) || case_constraints.pin_names.contains(TermName(pin))) {
    return true;
  }
  auto* net = pin->get_net();
  return net != nullptr && case_constraints.net_names.contains(net->get_net_name());
}

auto caseValue(idb::IdbPin* pin, const CaseConstraintSet& facts) -> std::optional<bool>
{
  const auto pin_value = facts.pin_values.find(PinFullName(pin));
  auto* net = pin == nullptr ? nullptr : pin->get_net();
  const auto net_value = net == nullptr ? facts.net_values.end() : facts.net_values.find(net->get_net_name());
  if (pin_value != facts.pin_values.end()) {
    if (net_value != facts.net_values.end() && pin_value->second != net_value->second)
      return std::nullopt;
    return pin_value->second;
  }
  return net_value == facts.net_values.end() ? std::nullopt : net_value->second;
}

auto isThreeStateDisabled(idb::LibPort* port, const std::vector<idb::IdbPin*>& inputs, const CaseConstraintSet& facts) -> bool
{
  if (port == nullptr || port->get_three_state_expr_str().empty()) {
    return false;
  }
  const auto lookup = [&](const std::string& name) -> std::optional<bool> {
    const auto pin = std::ranges::find_if(inputs, [&](auto* item) -> bool { return TermName(item) == name; });
    return pin == inputs.end() ? std::nullopt : caseValue(*pin, facts);
  };
  return FastStaCondition::evaluate(port->get_three_state_expr_str(), lookup) == FastStaLogicValue::kOne;
}

auto selectModeInput(const std::string& function, const std::vector<idb::IdbPin*>& inputs, const CaseConstraintSet& facts,
                     const idb::IdbPin* toggled_control = nullptr) -> std::optional<idb::IdbPin*>
{
  const auto lookup = [&](const std::string& name) -> std::optional<bool> {
    const auto pin = std::ranges::find_if(inputs, [&](auto* item) -> bool { return TermName(item) == name; });
    if (pin == inputs.end())
      return std::nullopt;
    const auto value = caseValue(*pin, facts);
    if (*pin == toggled_control && value)
      return !*value;
    return value;
  };
  idb::IdbPin* selected = nullptr;
  for (auto* input : inputs) {
    if (caseValue(input, facts).has_value())
      continue;
    const auto sensitivity = FastStaCondition::isSensitized(function, TermName(input), lookup);
    if (sensitivity == FastStaLogicValue::kUnknown || sensitivity == FastStaLogicValue::kInvalid)
      return std::nullopt;
    if (sensitivity == FastStaLogicValue::kOne) {
      if (selected != nullptr)
        return std::nullopt;
      selected = input;
    }
  }
  return selected;
}

auto selectsDifferentClockInput(const std::string& function, const std::vector<idb::IdbPin*>& inputs, const CaseConstraintSet& facts,
                                const idb::IdbPin* active_input) -> bool
{
  // Changing a selector must make the output depend on a different input.
  return std::ranges::any_of(inputs, [&](auto* control) -> bool {
    if (!caseValue(control, facts))
      return false;
    const auto alternative = selectModeInput(function, inputs, facts, control);
    return alternative && *alternative != nullptr && *alternative != active_input;
  });
}

auto OtherInputsCaseConstrained(idb::IdbInstance* inst, idb::IdbPin* clock_input_pin, const CaseConstraintSet& case_constraints) -> bool
{
  bool has_other_input = false;
  for (auto* input_pin : CollectInputPins(inst)) {
    if (input_pin == nullptr || input_pin == clock_input_pin) {
      continue;
    }
    has_other_input = true;
    if (!IsCaseConstrained(input_pin, case_constraints)) {
      return false;
    }
  }
  return has_other_input;
}

auto LibertyExpressionUsesPort(LibertyExpr* expression, const std::string& port_name) -> bool
{
  if (expression == nullptr || port_name.empty()) {
    return false;
  }

  std::vector<LibertyExpr*> stack = {expression};
  std::vector<LibertyExpr*> owned_exprs;
  while (!stack.empty()) {
    auto* current = stack.back();
    stack.pop_back();
    if (current == nullptr) {
      continue;
    }
    if (current->port_name != nullptr && port_name == current->port_name) {
      for (auto* owned_expr : owned_exprs) {
        liberty_free_expr(owned_expr);
      }
      return true;
    }

    auto* left_expr = liberty_get_expr_left(current);
    if (left_expr != nullptr) {
      stack.push_back(left_expr);
      owned_exprs.push_back(left_expr);
    }
    auto* right_expr = liberty_get_expr_right(current);
    if (right_expr != nullptr) {
      stack.push_back(right_expr);
      owned_exprs.push_back(right_expr);
    }
  }
  for (auto* owned_expr : owned_exprs) {
    liberty_free_expr(owned_expr);
  }
  return false;
}

auto OutputFunctionUsesInput(idb::LibCell* lib_cell, idb::IdbPin* output_pin, idb::IdbPin* input_pin) -> bool
{
  if (lib_cell == nullptr) {
    return true;
  }
  auto* output_port = FindLibPort(lib_cell, output_pin);
  if (output_port == nullptr || output_port->get_func_expr() == nullptr) {
    return true;
  }
  return LibertyExpressionUsesPort(output_port->get_func_expr(), TermName(input_pin));
}

auto HasDirectClockGateSink(const SdcLibertyCellLookup& liberty_cell_lookup, idb::IdbNet* net) -> bool
{
  for (auto* pin : CollectNetPins(net).loads) {
    if (pin == nullptr || pin->is_io_pin() || !IsInputLike(pin)) {
      continue;
    }
    auto* lib_cell = FindLibCell(liberty_cell_lookup, pin->get_instance());
    if (lib_cell == nullptr) {
      continue;
    }
    auto* lib_port = FindLibPort(lib_cell, pin);
    if (lib_port != nullptr && (lib_port->get_clock_gate_clock_pin() || lib_port->isClock()) && lib_cell->isICG()) {
      return true;
    }
  }
  return false;
}

auto NetHasDirectClockSinks(const SdcLibertyCellLookup& liberty_cell_lookup, idb::IdbNet* net) -> bool
{
  return net != nullptr && (IsClockTarget(CountDirectClockSinks(liberty_cell_lookup, net)) || HasDirectClockGateSink(liberty_cell_lookup, net));
}

auto NetLeadsToClockSinks(const SdcLibertyCellLookup& liberty_cell_lookup, idb::IdbNet* net) -> bool
{
  // A stage's output net may still be buffered before the sink fanout (an existing
  // buffer tree between a mux and the flops). The trace walk crosses BUF/INV stages
  // unconditionally, so mirror that here: follow buffer/inverter fanout and report
  // whether any reachable net carries clock targets.
  std::vector<idb::IdbNet*> frontier;
  std::unordered_set<idb::IdbNet*> visited;
  if (net != nullptr) {
    frontier.push_back(net);
  }
  while (!frontier.empty()) {
    auto* current = frontier.back();
    frontier.pop_back();
    if (current == nullptr || !visited.insert(current).second) {
      continue;
    }
    if (NetHasDirectClockSinks(liberty_cell_lookup, current)) {
      return true;
    }
    for (auto* load_pin : CollectNetPins(current).loads) {
      auto* inst = load_pin == nullptr ? nullptr : load_pin->get_instance();
      auto* lib_cell = FindLibCell(liberty_cell_lookup, inst);
      if (lib_cell == nullptr || !(lib_cell->isBuffer() || lib_cell->isInverter())) {
        continue;
      }
      idb::LibPort* input_port = nullptr;
      idb::LibPort* output_port = nullptr;
      lib_cell->bufferPorts(input_port, output_port);
      if (input_port == nullptr || output_port == nullptr) {
        continue;
      }
      auto* input_pin = ResolveInstPinByLibPort(inst, input_port);
      auto* output_pin = ResolveInstPinByLibPort(inst, output_port);
      if (input_pin == load_pin && output_pin != nullptr && output_pin->get_net() != nullptr) {
        frontier.push_back(output_pin->get_net());
      }
    }
  }
  return false;
}

auto CountInputPinsOnNet(idb::IdbInstance* inst, idb::IdbNet* net) -> std::size_t
{
  if (inst == nullptr || net == nullptr) {
    return 0U;
  }
  std::size_t input_pin_count = 0U;
  for (auto* input_pin : CollectInputPins(inst)) {
    if (input_pin != nullptr && input_pin->get_net() == net) {
      ++input_pin_count;
    }
  }
  return input_pin_count;
}

auto CountClockTargetOutputs(const SdcLibertyCellLookup& liberty_cell_lookup, const std::vector<idb::IdbPin*>& output_pins) -> std::size_t
{
  std::size_t clock_target_output_count = 0U;
  for (auto* output_pin : output_pins) {
    auto* output_net = output_pin == nullptr ? nullptr : output_pin->get_net();
    if (NetHasDirectClockSinks(liberty_cell_lookup, output_net) || NetLeadsToClockSinks(liberty_cell_lookup, output_net)) {
      ++clock_target_output_count;
    }
  }
  return clock_target_output_count;
}

auto LibertyMarksClockInput(idb::IdbPin* input_pin, idb::LibCell* lib_cell) -> bool
{
  if (input_pin == nullptr || lib_cell == nullptr) {
    return false;
  }
  auto* lib_port = FindLibPort(lib_cell, input_pin);
  return lib_port != nullptr && (lib_port->isClock() || lib_port->get_clock_gate_clock_pin());
}

auto HasUniqueClockGateArc(idb::LibCell* lib_cell, idb::IdbPin* input_pin, idb::IdbPin* output_pin) -> bool
{
  auto* input_port = FindLibPort(lib_cell, input_pin);
  auto* output_port = FindLibPort(lib_cell, output_pin);
  if (lib_cell == nullptr || input_port == nullptr || output_port == nullptr || !LibertyMarksClockInput(input_pin, lib_cell) || output_port->isOutput() == 0U) {
    return false;
  }

  const auto input_name = TermName(input_pin);
  const auto output_name = TermName(output_pin);
  std::set<std::string> clock_sources;
  bool has_usable_arc = false;
  bool has_unsupported_arc = false;
  for (const auto& arc_set : lib_cell->get_cell_arcs()) {
    if (arc_set == nullptr) {
      continue;
    }
    for (const auto& arc_holder : arc_set->get_arcs()) {
      auto* arc = arc_holder.get();
      if (arc == nullptr || arc->isDisableArc() != 0U || std::string(arc->get_snk_port()) != output_name) {
        continue;
      }
      const auto timing_type = arc->get_timing_type();
      if (timing_type != idb::LibArc::TimingType::kComb && timing_type != idb::LibArc::TimingType::kCombRise
          && timing_type != idb::LibArc::TimingType::kCombFall) {
        continue;
      }
      auto* source_port = lib_cell->get_cell_port_or_port_bus(arc->get_src_port());
      if (source_port == nullptr || (!source_port->isClock() && !source_port->get_clock_gate_clock_pin())) {
        continue;
      }
      clock_sources.insert(arc->get_src_port());
      if (arc->isUnateArc() == 0U) {
        has_unsupported_arc = true;
      }
      if (input_name == arc->get_src_port() && arc->isUnateArc() != 0U) {
        has_usable_arc = true;
      }
    }
  }
  return has_usable_arc && !has_unsupported_arc && clock_sources.size() == 1U;
}

auto OtherInputsAreControlCandidates(idb::IdbInstance* inst, idb::IdbPin* clock_input_pin, idb::LibCell* lib_cell, const CaseConstraintSet& case_constraints,
                                     const SdcLibertyCellLookup& liberty_cell_lookup) -> bool
{
  bool has_other_input = false;
  for (auto* input_pin : CollectInputPins(inst)) {
    if (input_pin == nullptr || input_pin == clock_input_pin) {
      continue;
    }
    has_other_input = true;
    if (IsCaseConstrained(input_pin, case_constraints)) {
      continue;
    }
    if (LibertyMarksClockInput(input_pin, lib_cell) || NetHasDirectClockSinks(liberty_cell_lookup, input_pin->get_net())) {
      return false;
    }
  }
  return has_other_input;
}

auto PropagationOwnershipReason(ClockTracePropagationKind kind) -> const char*
{
  switch (kind) {
    case ClockTracePropagationKind::kClockGate:
      return "liberty_clock_gate_transition";
    case ClockTracePropagationKind::kIoPad:
      return "liberty_io_pad_transition";
    case ClockTracePropagationKind::kClockMux:
      return "sdc_primary_clock_mux_transition";
    case ClockTracePropagationKind::kModeSelectedMux:
      return "sdc_case_selected_clock_mux_transition";
    case ClockTracePropagationKind::kBuffer:
    case ClockTracePropagationKind::kInverter:
      break;
  }
  return "liberty_buffer_transition";
}

auto AddOutputTransition(std::vector<TraceTransition>& transitions, idb::IdbPin* input_pin, idb::IdbPin* output_pin, const std::string& reason,
                         std::optional<ClockTracePropagationKind> propagation_kind = std::nullopt) -> void
{
  if (output_pin == nullptr || output_pin->get_net() == nullptr) {
    return;
  }
  TraceTransition transition{
      .net = output_pin->get_net(),
      .path_step = PinDisplayName(output_pin) + "->" + output_pin->get_net()->get_net_name(),
      .reason = reason,
      .propagation_step = std::nullopt,
  };
  auto* inst = input_pin == nullptr ? nullptr : input_pin->get_instance();
  if (propagation_kind.has_value() && inst != nullptr && output_pin->get_instance() == inst && input_pin->get_net() != nullptr) {
    transition.propagation_step = ClockTracePropagationStep{
        .clock_name = {},
        .inst_name = inst->get_name(),
        .input_pin_name = TermName(input_pin),
        .output_pin_name = TermName(output_pin),
        .input_net_name = input_pin->get_net()->get_net_name(),
        .output_net_name = output_pin->get_net()->get_net_name(),
        .kind = *propagation_kind,
        .ownership_reason = PropagationOwnershipReason(*propagation_kind),
    };
  }
  transitions.push_back(std::move(transition));
}

auto MakeTraceRecord(const std::string& clock_name, const std::string& net_name, const std::string& status, const std::string& target_kind,
                     std::size_t sequential_clock_sinks, std::size_t macro_clock_sinks, const std::string& trace_path, const std::string& reason)
    -> ClockTraceRecord
{
  return ClockTraceRecord{
      .clock_name = clock_name,
      .net_name = net_name,
      .status = status,
      .target_kind = target_kind,
      .sequential_clock_sinks = sequential_clock_sinks,
      .macro_clock_sinks = macro_clock_sinks,
      .trace_path = trace_path,
      .reason = reason,
      .clock_kind = "unknown",
      .master_clock_name = "n/a",
      .dominance = "undetermined",
      .propagation_steps = {},
  };
}

auto CollectSafeTransitions(const SdcLibertyCellLookup& liberty_cell_lookup, idb::IdbNet* net, const CaseConstraintSet& case_constraints,
                            SdcClockDecl::Kind clock_kind) -> std::vector<TraceTransition>
{
  std::vector<TraceTransition> transitions;
  const auto net_pins = CollectNetPins(net);
  bool io_boundary_recorded = false;
  for (auto* load_pin : net_pins.loads) {
    if (load_pin == nullptr || !IsInputLike(load_pin)) {
      continue;
    }
    if (load_pin->is_io_pin()) {
      // A clock reaching an IO pin is a boundary this reader does not cross. Report it
      // as a stop rather than dropping it: a boundary the reader cannot classify must
      // stay visible, never disappear into a zero-record trace.
      if (!io_boundary_recorded) {
        transitions.push_back(TraceTransition{
            .net = net,
            .path_step = PinDisplayName(load_pin),
            .reason = "io_pin_clock_boundary",
            .propagation_step = std::nullopt,
        });
        io_boundary_recorded = true;
      }
      continue;
    }
    auto* inst = load_pin->get_instance();
    auto* lib_cell = FindLibCell(liberty_cell_lookup, inst);
    if (inst == nullptr || IsSequentialCell(inst, lib_cell)) {
      continue;
    }

    auto* cell_master = inst->get_cell_master();
    if (cell_master != nullptr && cell_master->is_pad()) {
      // Keep the physical PAD identity even when its receiver function is a
      // simple buffer/inverter, matching Wrapper's instance classification.
      if (CountInputPinsOnNet(inst, net) != 1U) {
        continue;
      }
      const auto pad_inputs = CollectInputPins(inst);
      for (auto* output_pin : CollectOutputPins(inst)) {
        if (output_pin == nullptr || output_pin == load_pin || output_pin->get_net() == nullptr
            || isThreeStateDisabled(FindLibPort(lib_cell, output_pin), pad_inputs, case_constraints)) {
          continue;
        }
        if (!OutputFunctionUsesInput(lib_cell, output_pin, load_pin)) {
          continue;
        }
        AddOutputTransition(transitions, load_pin, output_pin, "io_pad_receiver", ClockTracePropagationKind::kIoPad);
      }
      continue;
    }

    if (lib_cell != nullptr && (lib_cell->isBuffer() || lib_cell->isInverter())) {
      idb::LibPort* input_port = nullptr;
      idb::LibPort* output_port = nullptr;
      lib_cell->bufferPorts(input_port, output_port);
      if (input_port != nullptr && output_port != nullptr) {
        auto* input_pin = ResolveInstPinByLibPort(inst, input_port);
        auto* output_pin = ResolveInstPinByLibPort(inst, output_port);
        if (input_pin == load_pin) {
          AddOutputTransition(transitions, load_pin, output_pin, lib_cell->isBuffer() ? "buffer" : "inverter",
                              lib_cell->isBuffer() ? ClockTracePropagationKind::kBuffer : ClockTracePropagationKind::kInverter);
        }
      }
      continue;
    }

    if (lib_cell != nullptr && lib_cell->isICG()) {
      auto* input_port = FindLibPort(lib_cell, load_pin);
      const bool is_clock_gate_clock_pin = input_port != nullptr && (input_port->get_clock_gate_clock_pin() || input_port->isClock());
      auto* term = load_pin->get_term();
      if (is_clock_gate_clock_pin || (term != nullptr && term->get_type() == idb::IdbConnectType::kClock)) {
        const auto outputs = CollectClockGateOutputPins(inst, lib_cell);
        const auto usable_outputs
            = std::ranges::count_if(outputs, [&](auto* output_pin) -> bool { return HasUniqueClockGateArc(lib_cell, load_pin, output_pin); });
        for (auto* output_pin : outputs) {
          const bool usable = usable_outputs == 1 && HasUniqueClockGateArc(lib_cell, load_pin, output_pin);
          AddOutputTransition(transitions, load_pin, output_pin, "clock_gate", usable ? std::optional{ClockTracePropagationKind::kClockGate} : std::nullopt);
        }
      }
      continue;
    }

    const auto input_pins = CollectInputPins(inst);
    const auto output_pins = CollectOutputPins(inst);
    const bool single_input_output_trace = input_pins.size() == 1U && input_pins.front() == load_pin && output_pins.size() == 1U;
    const bool constrained_gate = OtherInputsCaseConstrained(inst, load_pin, case_constraints);
    const bool single_clock_provenance_input = CountInputPinsOnNet(inst, net) == 1U && load_pin->get_net() == net;
    const auto clock_target_output_count = CountClockTargetOutputs(liberty_cell_lookup, output_pins);
    const bool constrained_output_count = output_pins.size() == 1U || clock_target_output_count == 1U;
    const bool control_candidate_gate = constrained_output_count && single_clock_provenance_input
                                        && OtherInputsAreControlCandidates(inst, load_pin, lib_cell, case_constraints, liberty_cell_lookup);
    const bool has_mode_controls
        = input_pins.size() > 1U && std::ranges::any_of(input_pins, [&](auto* input) -> bool { return caseValue(input, case_constraints).has_value(); });
    if (!single_input_output_trace && !constrained_gate && !control_candidate_gate && !has_mode_controls) {
      continue;
    }

    for (auto* output_pin : output_pins) {
      auto* output_net = output_pin == nullptr ? nullptr : output_pin->get_net();
      if (output_net == nullptr || output_pin == load_pin) {
        continue;
      }
      auto* output_port = FindLibPort(lib_cell, output_pin);
      if (isThreeStateDisabled(output_port, input_pins, case_constraints)) {
        continue;
      }
      const auto output_stats = CountDirectClockSinks(liberty_cell_lookup, output_net);
      const bool output_reaches_clock = IsClockTarget(output_stats) || NetLeadsToClockSinks(liberty_cell_lookup, output_net);
      if (has_mode_controls && constrained_output_count && output_reaches_clock) {
        const auto function = output_port == nullptr ? std::string{} : output_port->get_func_expr_str();
        if (!function.empty()) {
          const auto selected = selectModeInput(function, input_pins, case_constraints);
          if (selected.has_value()) {
            if (*selected == load_pin) {
              if (selectsDifferentClockInput(function, input_pins, case_constraints, load_pin)) {
                AddOutputTransition(transitions, load_pin, output_pin, "case_selected_clock_input", ClockTracePropagationKind::kModeSelectedMux);
              } else {
                AddOutputTransition(transitions, load_pin, output_pin, "case_constrained_comb_clock_gate");
              }
            }
            continue;
          }
        }
      }
      if (!single_input_output_trace && !constrained_gate && !control_candidate_gate)
        continue;
      if (!OutputFunctionUsesInput(lib_cell, output_pin, load_pin) && !(control_candidate_gate && output_reaches_clock)) {
        continue;
      }
      if (IsClockTarget(output_stats)) {
        if (control_candidate_gate) {
          // The stage's control inputs are not pinned by SDC, so which clock reaches the
          // output is undecidable. Only a primary clock claims through it; a generated
          // clock stops here so ownership stays with the declared primary clock.
          if (clock_kind == SdcClockDecl::Kind::kPrimary) {
            AddOutputTransition(transitions, load_pin, output_pin, "clock_mux_select_undecidable", ClockTracePropagationKind::kClockMux);
          } else {
            AddOutputTransition(transitions, load_pin, output_pin, "clock_mux_select_undecidable_generated_clock");
          }
          continue;
        }
        std::string reason = "single_input_clock_buffer_like";
        if (constrained_gate) {
          reason = "case_constrained_comb_clock_gate";
        }
        AddOutputTransition(transitions, load_pin, output_pin, reason);
      } else if (control_candidate_gate && output_reaches_clock) {
        // The stage's output net drives no sink directly, but the clock still reaches
        // clock targets through buffer-like stages (an existing buffer tree between
        // the stage and the sink fanout). Same undecidable-select rule as the direct
        // case: only a primary clock claims through it; a generated clock stops.
        if (clock_kind == SdcClockDecl::Kind::kPrimary) {
          AddOutputTransition(transitions, load_pin, output_pin, "clock_mux_select_undecidable", ClockTracePropagationKind::kClockMux);
        } else {
          AddOutputTransition(transitions, load_pin, output_pin, "clock_mux_select_undecidable_generated_clock");
        }
        continue;
      } else if (output_net->is_clock() && constrained_gate) {
        AddOutputTransition(transitions, load_pin, output_pin, "case_constrained_clock_net");
      }
    }
  }
  return transitions;
}

}  // namespace

auto ObjectKindName(SdcObjectKind kind) -> std::string
{
  switch (kind) {
    case SdcObjectKind::kPort:
      return "port";
    case SdcObjectKind::kPin:
      return "pin";
    case SdcObjectKind::kNet:
      return "net";
    case SdcObjectKind::kClock:
      return "clock";
    case SdcObjectKind::kCell:
      return "cell";
    case SdcObjectKind::kUnknown:
      return "unknown";
  }
  return "unknown";
}

auto ResolvePortNet(idb::IdbDesign* idb_design, const std::string& port_name) -> idb::IdbNet*
{
  auto* io_pin_list = idb_design == nullptr ? nullptr : idb_design->get_io_pin_list();
  if (io_pin_list != nullptr) {
    for (auto* pin : io_pin_list->get_pin_list()) {
      if (pin == nullptr) {
        continue;
      }
      if (pin->get_pin_name() == port_name || TermName(pin) == port_name) {
        return pin->get_net();
      }
    }
  }
  auto* net_list = idb_design == nullptr ? nullptr : idb_design->get_net_list();
  return net_list == nullptr ? nullptr : net_list->find_net(port_name);
}

auto ResolvePinNet(idb::IdbDesign* idb_design, const std::string& pin_name) -> idb::IdbNet*
{
  auto separator_pos = pin_name.rfind('/');
  if (separator_pos == std::string::npos) {
    separator_pos = pin_name.rfind(':');
  }
  if (separator_pos == std::string::npos || separator_pos == 0U || separator_pos + 1U >= pin_name.size()) {
    auto* io_pin_list = idb_design == nullptr ? nullptr : idb_design->get_io_pin_list();
    if (io_pin_list == nullptr) {
      return nullptr;
    }
    for (auto* pin : io_pin_list->get_pin_list()) {
      if (pin != nullptr && (pin->get_pin_name() == pin_name || TermName(pin) == pin_name)) {
        return pin->get_net();
      }
    }
    return nullptr;
  }
  auto* inst_list = idb_design == nullptr ? nullptr : idb_design->get_instance_list();
  if (inst_list == nullptr) {
    return nullptr;
  }
  const auto inst_name = pin_name.substr(0U, separator_pos);
  const auto port_name = pin_name.substr(separator_pos + 1U);
  auto* inst = inst_list->find_instance(inst_name);
  if (inst == nullptr || inst->get_pin_list() == nullptr) {
    return nullptr;
  }
  for (auto* pin : inst->get_pin_list()->get_pin_list()) {
    if (pin != nullptr && (pin->get_pin_name() == port_name || TermName(pin) == port_name)) {
      return pin->get_net();
    }
  }
  return nullptr;
}

auto ResolveRefNets(idb::IdbDesign* idb_design, const SdcObjectRef& ref) -> std::vector<idb::IdbNet*>
{
  std::vector<idb::IdbNet*> nets;
  auto* net_list = idb_design == nullptr ? nullptr : idb_design->get_net_list();
  auto append_net = [&nets](idb::IdbNet* net) -> void {
    if (net != nullptr && std::ranges::find(nets, net) == nets.end()) {
      nets.push_back(net);
    }
  };

  switch (ref.kind) {
    case SdcObjectKind::kPort:
      append_net(ResolvePortNet(idb_design, ref.name));
      break;
    case SdcObjectKind::kPin:
      append_net(ResolvePinNet(idb_design, ref.name));
      break;
    case SdcObjectKind::kNet:
      append_net(net_list == nullptr ? nullptr : net_list->find_net(ref.name));
      break;
    case SdcObjectKind::kClock:
      break;
    case SdcObjectKind::kCell:
      break;
    case SdcObjectKind::kUnknown:
      append_net(net_list == nullptr ? nullptr : net_list->find_net(ref.name));
      append_net(ResolvePortNet(idb_design, ref.name));
      append_net(ResolvePinNet(idb_design, ref.name));
      break;
  }
  return nets;
}

auto BuildCaseConstraintSet(idb::IdbDesign* design, const SdcClockData& clock_data) -> CaseConstraintSet
{
  CaseConstraintSet constraints;
  const auto record = [](auto& values, const std::string& name, bool value) -> void {
    const auto [position, inserted] = values.try_emplace(name, value);
    if (!inserted && position->second != value)
      position->second.reset();
  };
  for (const auto& analysis : clock_data.case_analyses) {
    const bool boolean_value = analysis.value == SdcCaseValue::kZero || analysis.value == SdcCaseValue::kOne;
    const bool value = analysis.value == SdcCaseValue::kOne;
    for (const auto& object : analysis.objects) {
      if (boolean_value) {
        if (object.kind == SdcObjectKind::kPin)
          record(constraints.pin_values, object.name, value);
        for (auto* net : ResolveRefNets(design, object)) {
          auto* driver = CollectNetPins(net).driver;
          // A case on a receiving pin constrains that input alone. Only a
          // declared net or its actual driver supplies a value to other loads.
          const bool driven = driver != nullptr && (PinFullName(driver) == object.name || (driver->is_io_pin() && TermName(driver) == object.name));
          if (object.kind == SdcObjectKind::kNet || driven)
            record(constraints.net_values, net->get_net_name(), value);
        }
      }
      if (object.kind == SdcObjectKind::kPin) {
        constraints.pin_names.insert(object.name);
      } else if (object.kind == SdcObjectKind::kNet) {
        constraints.net_names.insert(object.name);
      } else if (object.kind == SdcObjectKind::kUnknown) {
        constraints.pin_names.insert(object.name);
        constraints.net_names.insert(object.name);
      }
    }
  }
  return constraints;
}

auto BuildGeneratedBoundaryOwners(idb::IdbDesign* idb_design, const SdcClockData& clock_data) -> std::unordered_map<idb::IdbNet*, std::string>
{
  std::unordered_map<idb::IdbNet*, std::string> boundary_owner_by_net;
  for (const auto& clock : clock_data.clocks) {
    if (clock.kind != SdcClockDecl::Kind::kGenerated) {
      continue;
    }
    for (const auto& target : clock.targets) {
      for (auto* net : ResolveRefNets(idb_design, target)) {
        boundary_owner_by_net[net] = clock.clock_name;
      }
    }
  }
  return boundary_owner_by_net;
}

auto TraceClock(const SdcLibertyCellLookup& liberty_cell_lookup, idb::IdbDesign* idb_design, const SdcClockDecl& clock,
                const CaseConstraintSet& case_constraints, const std::unordered_map<idb::IdbNet*, std::string>& generated_boundary_owner_by_net)
    -> std::vector<ClockTraceRecord>
{
  std::vector<ClockTraceRecord> records;
  if (clock.is_virtual || clock.targets.empty()) {
    records.push_back(MakeTraceRecord(clock.clock_name, "", "skipped", "virtual_clock", 0U, 0U, "", "no_netlist_source"));
    return records;
  }

  std::vector<idb::IdbNet*> seed_nets;
  for (const auto& target : clock.targets) {
    auto resolved_nets = ResolveRefNets(idb_design, target);
    seed_nets.insert(seed_nets.end(), resolved_nets.begin(), resolved_nets.end());
    if (resolved_nets.empty()) {
      records.push_back(MakeTraceRecord(clock.clock_name, target.name, "rejected", ObjectKindName(target.kind), 0U, 0U, target.name, "unresolved_sdc_object"));
    }
  }
  std::ranges::sort(seed_nets);
  const auto unique_seed_nets = std::ranges::unique(seed_nets);
  seed_nets.erase(unique_seed_nets.begin(), unique_seed_nets.end());
  if (seed_nets.empty()) {
    records.push_back(MakeTraceRecord(clock.clock_name, "", "rejected", "sdc_source", 0U, 0U, "", "no_resolved_seed_net"));
    return records;
  }

  std::deque<TraceNode> queue;
  std::unordered_set<idb::IdbNet*> visited;
  visited.reserve(1024U);
  for (auto* seed_net : seed_nets) {
    if (seed_net != nullptr) {
      queue.push_back({seed_net, seed_net->get_net_name(), 0U, {}});
    }
  }

  while (!queue.empty()) {
    auto node = queue.front();
    queue.pop_front();
    if (node.net == nullptr || !visited.insert(node.net).second) {
      continue;
    }
    if (visited.size() > kTraceNetVisitLimit) {
      records.push_back(MakeTraceRecord(clock.clock_name, NetName(node.net), "rejected", "trace_limit", 0U, 0U, node.path, "trace_net_visit_limit"));
      break;
    }

    if (const auto boundary_iter = generated_boundary_owner_by_net.find(node.net);
        boundary_iter != generated_boundary_owner_by_net.end() && boundary_iter->second != clock.clock_name) {
      records.push_back(
          MakeTraceRecord(clock.clock_name, NetName(node.net), "trace_stop", "generated_clock_boundary", 0U, 0U, node.path, boundary_iter->second));
      continue;
    }

    const auto stats = CountDirectClockSinks(liberty_cell_lookup, node.net);
    const bool regular_target = IsClockTarget(stats);
    const bool clock_gate_target = !regular_target && HasDirectClockGateSink(liberty_cell_lookup, node.net);
    if (regular_target || clock_gate_target) {
      const auto target_kind = clock_gate_target ? std::string{"clock_gate_ck"} : TargetKind(stats);
      auto accepted = MakeTraceRecord(clock.clock_name, node.net->get_net_name(), "accepted", target_kind, stats.sequential_clock_sinks,
                                      stats.macro_clock_sinks, node.path, "sdc_reachable_clock_sink_net");
      accepted.propagation_steps = node.propagation_steps;
      for (auto& step : accepted.propagation_steps) {
        step.clock_name = clock.clock_name;
        if (step.kind != ClockTracePropagationKind::kModeSelectedMux)
          step.ownership_reason = "sdc_reachable_owned_transition";
      }
      records.push_back(std::move(accepted));
    }

    if (node.depth >= kTraceDepthLimit) {
      records.push_back(MakeTraceRecord(clock.clock_name, NetName(node.net), "trace_stop", "depth_limit", stats.sequential_clock_sinks, stats.macro_clock_sinks,
                                        node.path, "trace_depth_limit"));
      continue;
    }

    for (const auto& transition : CollectSafeTransitions(liberty_cell_lookup, node.net, case_constraints, clock.kind)) {
      if (transition.net == nullptr || visited.contains(transition.net)) {
        continue;
      }
      if (!transition.propagation_step.has_value()) {
        records.push_back(MakeTraceRecord(clock.clock_name, transition.net->get_net_name(), "trace_stop", transition.reason, 0U, 0U, node.path,
                                          "non_propagation_clock_boundary"));
        continue;
      }
      auto next_path = node.path;
      if (!next_path.empty()) {
        next_path += " -> ";
      }
      next_path += transition.path_step;
      auto next_steps = node.propagation_steps;
      if (transition.propagation_step.has_value()) {
        next_steps.push_back(*transition.propagation_step);
      }
      queue.push_back({transition.net, std::move(next_path), node.depth + 1U, std::move(next_steps)});
      records.push_back(
          MakeTraceRecord(clock.clock_name, transition.net->get_net_name(), "trace_through", transition.reason, 0U, 0U, node.path, transition.reason));
    }
  }
  return records;
}

}  // namespace icts::clock_trace

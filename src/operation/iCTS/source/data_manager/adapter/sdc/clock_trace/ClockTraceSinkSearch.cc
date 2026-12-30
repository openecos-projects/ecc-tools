// ***************************************************************************************
// Copyright (c) 2023-2025 Peng Cheng Laboratory
// Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip
//
// iEDA is licensed under Mulan PSL v2.
// You may use this software according to the terms and conditions of the Mulan PSL v2.
// You may obtain a copy of Mulan PSL v2 at:
// http://license.coscl.org.cn/MulanPSL2
//
// THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
// EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO, NON-INFRINGEMENT,
// FITNESS FOR A PARTICULAR PURPOSE, OR NONINFRINGEMENT.
//
// See the Mulan PSL v2 for more details.
// ***************************************************************************************
// SPDX-License-Identifier: MulanPSL-2.0
#include "ClockTraceSinkSearch.hh"

#include <algorithm>
#include <cstddef>
#include <ranges>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "Lib.hh"
#include "LibParserCpp.hh"

namespace icts::clock_trace {

namespace {

auto CollectSinkOutputPins(const TraceInstance* inst) -> std::vector<const TracePin*>
{
  std::vector<const TracePin*> outputs;
  if (inst == nullptr) {
    return outputs;
  }
  for (auto* pin : inst->pins) {
    if (IsOutputLike(pin)) {
      outputs.push_back(pin);
    }
  }
  return outputs;
}

auto CollectSinkInputPins(const TraceInstance* inst) -> std::vector<const TracePin*>
{
  std::vector<const TracePin*> inputs;
  if (inst == nullptr) {
    return inputs;
  }
  for (auto* pin : inst->pins) {
    if (IsInputLike(pin)) {
      inputs.push_back(pin);
    }
  }
  return inputs;
}

auto IsSinkCaseConstrained(const TracePin* pin, const CaseConstraintSet& case_constraints) -> bool
{
  if (pin == nullptr) {
    return false;
  }
  const auto full_name = PinFullName(pin);
  if (case_constraints.pin_names.contains(full_name) || case_constraints.pin_names.contains(TermName(pin))) {
    return true;
  }
  auto* net = pin->net;
  return net != nullptr && case_constraints.net_names.contains(net->name);
}

auto SinkCaseValue(const TracePin* pin, const CaseConstraintSet& facts) -> std::optional<bool>
{
  const auto pin_value = facts.pin_values.find(PinFullName(pin));
  auto* net = pin == nullptr ? nullptr : pin->net;
  const auto net_value = net == nullptr ? facts.net_values.end() : facts.net_values.find(net->name);
  if (pin_value != facts.pin_values.end()) {
    if (net_value != facts.net_values.end() && pin_value->second != net_value->second) {
      return std::nullopt;
    }
    return pin_value->second;
  }
  return net_value == facts.net_values.end() ? std::nullopt : net_value->second;
}

auto OtherSinkInputsCaseConstrained(const TraceInstance* inst, const TracePin* clock_input_pin, const CaseConstraintSet& case_constraints) -> bool
{
  bool has_other_input = false;
  for (auto* input_pin : CollectSinkInputPins(inst)) {
    if (input_pin == nullptr || input_pin == clock_input_pin) {
      continue;
    }
    has_other_input = true;
    if (!IsSinkCaseConstrained(input_pin, case_constraints)) {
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

auto collectClockSinkChildren(const SdcLibertyCellLookup& liberty_cell_lookup, const TraceNet* current, const CaseConstraintSet& case_constraints)
    -> std::vector<const TraceNet*>
{
  std::vector<const TraceNet*> children;
  if (current == nullptr) {
    return children;
  }
  for (auto* load_pin : CollectNetPins(current).loads) {
    auto* inst = load_pin == nullptr ? nullptr : load_pin->instance;
    auto* lib_cell = FindLibCell(liberty_cell_lookup, inst);
    if (lib_cell == nullptr || inst == nullptr || IsSequentialCell(inst, lib_cell)) {
      continue;
    }
    for (auto* output_pin : CollectSinkOutputPins(inst)) {
      if (output_pin == nullptr || output_pin->net == nullptr || !OutputFunctionUsesInput(lib_cell, output_pin, load_pin)) {
        continue;
      }
      const auto inputs = CollectSinkInputPins(inst);
      const bool single_input = inputs.size() == 1U;
      const bool selected_input = std::ranges::find(inputs, load_pin) != inputs.end() && SinkCaseValue(load_pin, case_constraints).has_value();
      const bool controls_constrained = OtherSinkInputsCaseConstrained(inst, load_pin, case_constraints);
      if (!single_input && !selected_input && !controls_constrained && !lib_cell->isBuffer() && !lib_cell->isInverter() && !lib_cell->isICG()) {
        continue;
      }
      children.push_back(output_pin->net);
    }
  }
  return children;
}

auto reachesClockSink(const SdcLibertyCellLookup& liberty_cell_lookup, const TraceNet* net, const CaseConstraintSet& case_constraints,
                      std::unordered_map<const TraceNet*, bool>& memo) -> bool
{
  struct Frame
  {
    const TraceNet* net;
    std::vector<const TraceNet*> children;
    std::size_t next = 0U;
  };
  std::vector<Frame> stack;
  std::unordered_set<const TraceNet*> visiting;
  const auto push = [&](const TraceNet* current) -> void {
    stack.push_back({current, collectClockSinkChildren(liberty_cell_lookup, current, case_constraints), 0U});
    visiting.insert(current);
  };
  push(net);
  while (!stack.empty()) {
    auto& frame = stack.back();
    if (NetHasDirectClockSinks(liberty_cell_lookup, frame.net)) {
      memo[frame.net] = true;
      visiting.erase(frame.net);
      stack.pop_back();
      continue;
    }
    bool advanced = false;
    while (frame.next < frame.children.size()) {
      auto* child = frame.children[frame.next++];
      if (const auto found = memo.find(child); found != memo.end()) {
        if (found->second) {
          memo[frame.net] = true;
          visiting.erase(frame.net);
          stack.pop_back();
          advanced = true;
          break;
        }
        continue;
      }
      if (visiting.contains(child)) {
        continue;
      }
      push(child);
      advanced = true;
      break;
    }
    if (advanced) {
      continue;
    }
    memo[frame.net] = false;
    visiting.erase(frame.net);
    stack.pop_back();
  }
  return memo[net];
}

}  // namespace

auto OutputFunctionUsesInput(eccdb::LibCell* lib_cell, const TracePin* output_pin, const TracePin* input_pin) -> bool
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

auto HasDirectClockGateSink(const SdcLibertyCellLookup& liberty_cell_lookup, const TraceNet* net) -> bool
{
  for (auto* pin : CollectNetPins(net).loads) {
    if (pin == nullptr || pin->isPort() || !IsInputLike(pin)) {
      continue;
    }
    auto* lib_cell = FindLibCell(liberty_cell_lookup, pin->instance);
    if (lib_cell == nullptr) {
      continue;
    }
    auto* lib_port = FindLibPort(lib_cell, pin);
    if (lib_cell->isICG() && (pin->clock || (lib_port && (lib_port->get_clock_gate_clock_pin() || lib_port->isClock())))) {
      return true;
    }
  }
  return false;
}

auto NetHasDirectClockSinks(const SdcLibertyCellLookup& liberty_cell_lookup, const TraceNet* net) -> bool
{
  return net != nullptr && (IsClockTarget(CountDirectClockSinks(liberty_cell_lookup, net)) || HasDirectClockGateSink(liberty_cell_lookup, net));
}

auto NetLeadsToClockSinks(const SdcLibertyCellLookup& liberty_cell_lookup, const TraceNet* net, const CaseConstraintSet& case_constraints) -> bool
{
  std::unordered_map<const TraceNet*, bool> memo;
  return reachesClockSink(liberty_cell_lookup, net, case_constraints, memo);
}

}  // namespace icts::clock_trace

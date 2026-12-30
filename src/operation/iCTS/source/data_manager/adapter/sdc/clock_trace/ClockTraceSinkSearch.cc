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

#include "IdbInstance.h"
#include "IdbNet.h"
#include "IdbPins.h"
#include "Lib.hh"
#include "LibParserCpp.hh"

namespace icts::clock_trace {

namespace {

auto CollectSinkOutputPins(idb::IdbInstance* inst) -> std::vector<idb::IdbPin*>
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

auto CollectSinkInputPins(idb::IdbInstance* inst) -> std::vector<idb::IdbPin*>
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

auto IsSinkCaseConstrained(idb::IdbPin* pin, const CaseConstraintSet& case_constraints) -> bool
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

auto SinkCaseValue(idb::IdbPin* pin, const CaseConstraintSet& facts) -> std::optional<bool>
{
  const auto pin_value = facts.pin_values.find(PinFullName(pin));
  auto* net = pin == nullptr ? nullptr : pin->get_net();
  const auto net_value = net == nullptr ? facts.net_values.end() : facts.net_values.find(net->get_net_name());
  if (pin_value != facts.pin_values.end()) {
    if (net_value != facts.net_values.end() && pin_value->second != net_value->second) {
      return std::nullopt;
    }
    return pin_value->second;
  }
  return net_value == facts.net_values.end() ? std::nullopt : net_value->second;
}

auto OtherSinkInputsCaseConstrained(idb::IdbInstance* inst, idb::IdbPin* clock_input_pin, const CaseConstraintSet& case_constraints) -> bool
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

auto collectClockSinkChildren(const SdcLibertyCellLookup& liberty_cell_lookup, idb::IdbNet* current, const CaseConstraintSet& case_constraints)
    -> std::vector<idb::IdbNet*>
{
  std::vector<idb::IdbNet*> children;
  if (current == nullptr) {
    return children;
  }
  for (auto* load_pin : CollectNetPins(current).loads) {
    auto* inst = load_pin == nullptr ? nullptr : load_pin->get_instance();
    auto* lib_cell = FindLibCell(liberty_cell_lookup, inst);
    if (lib_cell == nullptr || inst == nullptr || IsSequentialCell(inst, lib_cell)) {
      continue;
    }
    for (auto* output_pin : CollectSinkOutputPins(inst)) {
      if (output_pin == nullptr || output_pin->get_net() == nullptr || !OutputFunctionUsesInput(lib_cell, output_pin, load_pin)) {
        continue;
      }
      const auto inputs = CollectSinkInputPins(inst);
      const bool single_input = inputs.size() == 1U;
      const bool selected_input = std::ranges::find(inputs, load_pin) != inputs.end() && SinkCaseValue(load_pin, case_constraints).has_value();
      const bool controls_constrained = OtherSinkInputsCaseConstrained(inst, load_pin, case_constraints);
      if (!single_input && !selected_input && !controls_constrained && !lib_cell->isBuffer() && !lib_cell->isInverter() && !lib_cell->isICG()) {
        continue;
      }
      children.push_back(output_pin->get_net());
    }
  }
  return children;
}

auto reachesClockSink(const SdcLibertyCellLookup& liberty_cell_lookup, idb::IdbNet* net, const CaseConstraintSet& case_constraints,
                      std::unordered_map<idb::IdbNet*, bool>& memo) -> bool
{
  struct Frame
  {
    idb::IdbNet* net;
    std::vector<idb::IdbNet*> children;
    std::size_t next = 0U;
  };
  std::vector<Frame> stack;
  std::unordered_set<idb::IdbNet*> visiting;
  const auto push = [&](idb::IdbNet* current) -> void {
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

auto NetLeadsToClockSinks(const SdcLibertyCellLookup& liberty_cell_lookup, idb::IdbNet* net, const CaseConstraintSet& case_constraints) -> bool
{
  std::unordered_map<idb::IdbNet*, bool> memo;
  return reachesClockSink(liberty_cell_lookup, net, case_constraints, memo);
}

}  // namespace icts::clock_trace

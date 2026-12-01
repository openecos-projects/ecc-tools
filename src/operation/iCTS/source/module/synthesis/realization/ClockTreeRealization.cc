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
 * @file ClockTreeRealization.cc
 * @author Dawn Li (dawnli619215645@gmail.com)
 * @date 2026-04-26
 * @brief Clock-tree realization helper implementation.
 */

#include "synthesis/realization/ClockTreeRealization.hh"

#include <algorithm>
#include <cctype>
#include <compare>
#include <cstddef>
#include <limits>
#include <memory>
#include <optional>
#include <ranges>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "Logger.hh"
#include "design/Clock.hh"
#include "design/ClockLayout.hh"
#include "design/Design.hh"
#include "design/Inst.hh"
#include "design/Net.hh"
#include "design/Pin.hh"
#include "spatial/Point.hh"

namespace icts {
namespace {

auto makeSafeNameToken(const std::string& value, const std::string& default_token) -> std::string
{
  std::string token;
  token.reserve(value.size());
  for (const auto character : value) {
    const auto uch = static_cast<unsigned char>(character);
    if (std::isalnum(uch) != 0) {
      token.push_back(static_cast<char>(character));
    } else {
      token.push_back('_');
    }
  }
  const auto duplicate_underscores = std::ranges::unique(token, [](char lhs, char rhs) -> bool { return lhs == '_' && rhs == '_'; });
  token.erase(duplicate_underscores.begin(), duplicate_underscores.end());
  while (!token.empty() && token.front() == '_') {
    token.erase(token.begin());
  }
  while (!token.empty() && token.back() == '_') {
    token.pop_back();
  }
  return token.empty() ? default_token : token;
}

auto makeClockPrefix(const Clock& clock, std::size_t clock_index) -> std::string
{
  return "cts_flow_clk_" + std::to_string(clock_index) + "_" + makeSafeNameToken(clock.get_clock_name(), "clock");
}

auto makeSinkDomainName(SinkDomainKind sink_domain) -> std::string
{
  switch (sink_domain) {
    case SinkDomainKind::kHardMacro:
      return "hard_macro";
    case SinkDomainKind::kRegular:
      return "regular";
    case SinkDomainKind::kSourceToRoot:
      return "source_to_root";
    case SinkDomainKind::kUnknown:
      return "unknown";
  }
  return "unknown";
}

}  // namespace

auto ClockTreeRealization::partitionClockSinks(const std::vector<Pin*>& sinks) -> ClockSinkPartitionOutput
{
  ClockSinkPartitionOutput output;
  output.macro_sinks.reserve(sinks.size());
  output.regular_sinks.reserve(sinks.size());

  for (auto* sink : sinks) {
    if (sink == nullptr) {
      continue;
    }

    const auto* inst = sink->get_inst();
    if (inst != nullptr && inst->is_macro_block()) {
      output.macro_sinks.push_back(sink);
    } else {
      output.regular_sinks.push_back(sink);
    }
  }
  return output;
}

auto ClockTreeRealization::deriveSynthesisFrontier(const Clock& clock, unsigned max_fanout) -> ClockSynthesisFrontier
{
  ClockSynthesisFrontier frontier;
  std::unordered_set<const Pin*> traced_outputs;
  std::unordered_set<const Pin*> traced_tree_outputs;
  for (const auto& arc : clock.get_propagation_arcs()) {
    if (arc.origin != ClockPropagationOrigin::kTracedInput) {
      continue;
    }
    frontier.has_traced_topology = true;
    if (arc.output_pin != nullptr) {
      traced_outputs.insert(arc.output_pin);
      if (arc.kind == ClockPropagationKind::kBuffer || arc.kind == ClockPropagationKind::kInverter) {
        traced_tree_outputs.insert(arc.output_pin);
      }
    }
  }

  const auto is_driven_by_traced_output = [&traced_outputs](const Pin* pin) -> bool {
    const auto* net = pin == nullptr ? nullptr : pin->get_net();
    return net != nullptr && traced_outputs.contains(net->get_driver());
  };
  for (const auto& arc : clock.get_propagation_arcs()) {
    if (arc.origin == ClockPropagationOrigin::kTracedInput && arc.input_pin != nullptr && !is_driven_by_traced_output(arc.input_pin)) {
      frontier.top_level_traced_inputs.push_back(arc.input_pin);
    }
  }
  for (auto* terminal_load : clock.get_loads()) {
    if (terminal_load == nullptr) {
      continue;
    }
    const auto* load_net = terminal_load->get_net();
    const auto* load_driver = load_net == nullptr ? nullptr : load_net->get_driver();
    // A pre-existing tree stage whose output net already exceeds the configured fanout
    // limit cannot serve as the sinks' cover: the structure under it must be synthesized.
    // A boundary stage (pad/mux/gate) is left alone here -- its own downstream region
    // continues the distribution from its output.
    const bool tree_stage_over_limit = max_fanout != 0U && load_driver != nullptr && traced_tree_outputs.contains(load_driver)
                                       && load_net->get_loads().size() + load_net->get_ignore_loads().size() > max_fanout;
    if (!is_driven_by_traced_output(terminal_load) || tree_stage_over_limit) {
      frontier.uncovered_terminal_loads.push_back(terminal_load);
    }
  }

  const auto pin_less = [](const Pin* lhs, const Pin* rhs) -> bool { return Design::getPinFullName(lhs) < Design::getPinFullName(rhs); };
  std::ranges::sort(frontier.top_level_traced_inputs, pin_less);
  std::ranges::sort(frontier.uncovered_terminal_loads, pin_less);
  frontier.pins.reserve(frontier.top_level_traced_inputs.size() + frontier.uncovered_terminal_loads.size());
  frontier.pins.insert(frontier.pins.end(), frontier.top_level_traced_inputs.begin(), frontier.top_level_traced_inputs.end());
  frontier.pins.insert(frontier.pins.end(), frontier.uncovered_terminal_loads.begin(), frontier.uncovered_terminal_loads.end());
  std::ranges::sort(frontier.pins, pin_less);
  const auto duplicate_pins = std::ranges::unique(frontier.pins);
  frontier.pins.erase(duplicate_pins.begin(), duplicate_pins.end());
  return frontier;
}

auto ClockTreeRealization::makeSinkDomainPrefix(const Clock& clock, std::size_t clock_index, SinkDomainKind sink_domain) -> std::string
{
  return makeClockPrefix(clock, clock_index) + "_" + makeSinkDomainName(sink_domain);
}

auto ClockTreeRealization::reconnectNet(const NetConnectionInput& input) -> void
{
  if (input.net == nullptr) {
    CTSLOG.error(Loc::current(), "ClockTreeRealization: net reconnection target is null.");
  }
  auto& net = *input.net;
  auto* old_driver = net.get_driver();
  if (old_driver != nullptr && old_driver != input.driver && old_driver->get_net() == &net) {
    old_driver->set_net(nullptr);
  }

  const auto old_loads = net.get_loads();
  for (auto* old_load : old_loads) {
    if (old_load == nullptr || old_load->get_net() != &net) {
      continue;
    }
    if (std::ranges::find(input.loads, old_load) == input.loads.end()) {
      old_load->set_net(nullptr);
    }
  }

  net.set_driver(input.driver);
  if (input.driver != nullptr) {
    input.driver->set_net(&net);
  }

  net.set_loads({});
  for (auto* load : input.loads) {
    if (load == nullptr) {
      continue;
    }
    net.add_load(load);
    load->set_net(&net);
  }
}

auto ClockTreeRealization::restoreSynthesizedSubtreesToParentNets(Clock& clock) -> void
{
  std::unordered_map<const Pin*, Pin*> synthesized_output_by_input;
  std::unordered_set<const Pin*> synthesized_outputs;
  for (const auto& arc : clock.get_propagation_arcs()) {
    if (arc.origin != ClockPropagationOrigin::kSynthesized || arc.input_pin == nullptr || arc.output_pin == nullptr) {
      continue;
    }
    synthesized_output_by_input.emplace(arc.input_pin, arc.output_pin);
    synthesized_outputs.insert(arc.output_pin);
  }
  if (synthesized_output_by_input.empty()) {
    return;
  }

  std::vector<Net*> candidate_nets = clock.get_nets();
  auto* clock_source_net = clock.get_clock_source_net();
  if (clock_source_net == nullptr && clock.get_clock_source() != nullptr) {
    clock_source_net = clock.get_clock_source()->get_net();
  }
  if (clock_source_net != nullptr && std::ranges::find(candidate_nets, clock_source_net) == candidate_nets.end()) {
    candidate_nets.push_back(clock_source_net);
  }

  for (auto* net : candidate_nets) {
    if (net == nullptr || synthesized_outputs.contains(net->get_driver())) {
      continue;
    }
    const bool has_synthesized_child = std::ranges::any_of(
        net->get_loads(), [&synthesized_output_by_input](const Pin* load) -> bool { return load != nullptr && synthesized_output_by_input.contains(load); });
    if (!has_synthesized_child) {
      continue;
    }

    std::vector<Pin*> restored_loads;
    std::unordered_set<const Pin*> seen_loads;
    std::unordered_set<const Pin*> visited_inputs;
    const auto collect_subtree_loads = [&](auto& self, Pin* pin) -> void {
      if (pin == nullptr) {
        return;
      }
      const auto arc = synthesized_output_by_input.find(pin);
      if (arc == synthesized_output_by_input.end()) {
        if (seen_loads.insert(pin).second) {
          restored_loads.push_back(pin);
        }
        return;
      }
      if (!visited_inputs.insert(pin).second) {
        return;
      }
      auto* synth_net = arc->second == nullptr ? nullptr : arc->second->get_net();
      if (synth_net == nullptr) {
        return;
      }
      for (auto* child_load : synth_net->get_loads()) {
        self(self, child_load);
      }
    };

    for (auto* load : net->get_loads()) {
      collect_subtree_loads(collect_subtree_loads, load);
    }
    reconnectNet(NetConnectionInput{
        .net = net,
        .driver = net->get_driver(),
        .loads = restored_loads,
    });
  }
}

auto ClockTreeRealization::commitInsertedObjects(const InsertedObjectCommitInput& input) -> bool
{
  if (input.design == nullptr) {
    CTSLOG.error(Loc::current(), "ClockTreeRealization: inserted-object commit design is null.");
  }
  if (input.clock == nullptr) {
    CTSLOG.error(Loc::current(), "ClockTreeRealization: inserted-object commit clock is null.");
  }
  if (input.inserted_insts == nullptr) {
    CTSLOG.error(Loc::current(), "ClockTreeRealization: inserted-object commit inst payload is null.");
  }
  if (input.inserted_pins == nullptr) {
    CTSLOG.error(Loc::current(), "ClockTreeRealization: inserted-object commit pin payload is null.");
  }
  if (input.inserted_nets == nullptr) {
    CTSLOG.error(Loc::current(), "ClockTreeRealization: inserted-object commit net payload is null.");
  }
  if (input.propagation_arcs == nullptr) {
    CTSLOG.error(Loc::current(), "ClockTreeRealization: inserted-object commit propagation-arc payload is null.");
  }
  if (input.design == nullptr || input.clock == nullptr || input.inserted_insts == nullptr || input.inserted_pins == nullptr || input.inserted_nets == nullptr
      || input.propagation_arcs == nullptr) {
    return false;
  }
  auto& design = *input.design;
  auto& clock = *input.clock;
  auto& inserted_insts = *input.inserted_insts;
  auto& inserted_pins = *input.inserted_pins;
  auto& inserted_nets = *input.inserted_nets;
  auto& propagation_arcs = *input.propagation_arcs;

  std::unordered_set<std::string> inst_names;
  std::unordered_set<const Inst*> inserted_inst_objects;
  for (const auto& inst : inserted_insts) {
    if (inst == nullptr) {
      CTSLOG.warn(Loc::current(), "ClockTreeRealization: reject inserted-object commit because the inst payload contains null ownership.");
      return false;
    }
    if (inst->get_name().empty()) {
      CTSLOG.warn(Loc::current(), "ClockTreeRealization: reject inserted-object commit because an algorithm inst name is empty.");
      return false;
    }
    if (!inst->is_buffer() && !inst->is_inverter()) {
      CTSLOG.warn(Loc::current(), "ClockTreeRealization: reject algorithm inst \"", inst->get_name(),
                  "\" because this propagation-only commit boundary does not accept non-propagation objects.");
      return false;
    }
    if (!inserted_inst_objects.insert(inst.get()).second || !inst_names.insert(inst->get_name()).second) {
      CTSLOG.warn(Loc::current(), "ClockTreeRealization: reject committing duplicate algorithm inst \"", inst->get_name(), "\".");
      return false;
    }
    if (design.findInst(inst->get_name()) != nullptr) {
      CTSLOG.warn(Loc::current(), "ClockTreeRealization: reject committing algorithm inst \"", inst->get_name(),
                  "\" because a final inst with the same name already exists.");
      return false;
    }
  }

  std::unordered_set<std::string> pin_full_names;
  std::unordered_set<const Pin*> inserted_pin_objects;
  for (const auto& pin : inserted_pins) {
    if (pin == nullptr) {
      CTSLOG.warn(Loc::current(), "ClockTreeRealization: reject inserted-object commit because the pin payload contains null ownership.");
      return false;
    }
    if (!inserted_pin_objects.insert(pin.get()).second) {
      CTSLOG.warn(Loc::current(), "ClockTreeRealization: reject inserted-object commit because algorithm pin ownership is duplicated.");
      return false;
    }
    if (!inserted_inst_objects.contains(pin->get_inst())) {
      CTSLOG.warn(Loc::current(), "ClockTreeRealization: reject inserted-object commit because an algorithm pin is not owned by an inserted inst.");
      return false;
    }
    const auto pin_full_name = Design::getPinFullName(pin.get());
    if (pin_full_name.empty()) {
      CTSLOG.warn(Loc::current(), "ClockTreeRealization: reject committing algorithm pin because its full name is empty.");
      return false;
    }
    if (!pin_full_names.insert(pin_full_name).second) {
      CTSLOG.warn(Loc::current(), "ClockTreeRealization: reject committing duplicate algorithm pin \"", pin_full_name, "\".");
      return false;
    }
    auto* existing_pin = design.findPin(pin_full_name);
    if (existing_pin != nullptr && existing_pin != pin.get()) {
      CTSLOG.warn(Loc::current(), "ClockTreeRealization: reject committing algorithm pin \"", pin_full_name,
                  "\" because a final pin with the same full name already exists.");
      return false;
    }
  }

  if (propagation_arcs.size() != inserted_inst_objects.size()) {
    CTSLOG.warn(Loc::current(), "ClockTreeRealization: reject inserted-object commit because explicit synthesized propagation count ", propagation_arcs.size(),
                " does not match inserted inst count ", inserted_inst_objects.size(), ".");
    return false;
  }
  std::unordered_set<const Inst*> propagation_insts;
  std::unordered_set<const Pin*> propagation_pins;
  for (const auto& arc : propagation_arcs) {
    if (arc.origin != ClockPropagationOrigin::kSynthesized || !inserted_inst_objects.contains(arc.inst) || !inserted_pin_objects.contains(arc.input_pin)
        || !inserted_pin_objects.contains(arc.output_pin)) {
      CTSLOG.warn(Loc::current(),
                  "ClockTreeRealization: reject inserted-object commit because a synthesized propagation record does not own its exact inst/pins.");
      return false;
    }
    if (!propagation_insts.insert(arc.inst).second || !propagation_pins.insert(arc.input_pin).second || !propagation_pins.insert(arc.output_pin).second) {
      CTSLOG.warn(Loc::current(), "ClockTreeRealization: reject inserted-object commit because synthesized propagation ownership is duplicated.");
      return false;
    }
    const auto propagation_status = clock.validatePropagationArc(arc);
    if (!propagation_status.ok()) {
      CTSLOG.warn(Loc::current(), "ClockTreeRealization: reject synthesized propagation before commit: ", propagation_status.message, ".");
      return false;
    }
  }
  if (propagation_insts.size() != inserted_inst_objects.size() || propagation_pins.size() != inserted_pin_objects.size()) {
    CTSLOG.warn(Loc::current(),
                "ClockTreeRealization: reject inserted-object commit because every propagation-only inst and pin must have one exact synthesized arc.");
    return false;
  }

  std::unordered_set<const Pin*> known_pin_objects = inserted_pin_objects;
  for (const auto* pin : design.get_pins()) {
    if (pin != nullptr) {
      known_pin_objects.insert(pin);
    }
  }
  std::unordered_set<std::string> net_names;
  for (const auto& net : inserted_nets) {
    if (net == nullptr) {
      CTSLOG.warn(Loc::current(), "ClockTreeRealization: reject inserted-object commit because the net payload contains null ownership.");
      return false;
    }
    if (net->get_name().empty()) {
      CTSLOG.warn(Loc::current(), "ClockTreeRealization: reject inserted-object commit because an algorithm net name is empty.");
      return false;
    }
    if (!net_names.insert(net->get_name()).second) {
      CTSLOG.warn(Loc::current(), "ClockTreeRealization: reject committing duplicate algorithm net \"", net->get_name(), "\".");
      return false;
    }
    if (design.findNet(net->get_name()) != nullptr) {
      CTSLOG.warn(Loc::current(), "ClockTreeRealization: reject committing algorithm net \"", net->get_name(),
                  "\" because a final net with the same name already exists.");
      return false;
    }
    auto* driver = net->get_driver();
    if (driver == nullptr || !known_pin_objects.contains(driver) || driver->get_net() != net.get()) {
      CTSLOG.warn(Loc::current(), "ClockTreeRealization: reject algorithm net \"", net->get_name(),
                  "\" because its driver is missing, foreign, or inconsistently connected.");
      return false;
    }
    std::unordered_set<const Pin*> net_loads;
    for (auto* load : net->get_loads()) {
      if (load == nullptr || !known_pin_objects.contains(load) || load->get_net() != net.get() || !net_loads.insert(load).second) {
        CTSLOG.warn(Loc::current(), "ClockTreeRealization: reject algorithm net \"", net->get_name(),
                    "\" because a load is null, foreign, duplicated, or inconsistently connected.");
        return false;
      }
    }
  }

  for (auto& inst : inserted_insts) {
    if (inst == nullptr) {
      continue;
    }
    auto* committed_inst = design.commitInst(std::move(inst));
    if (committed_inst == nullptr) {
      CTSLOG.warn(Loc::current(), "ClockTreeRealization: failed to commit algorithm inst.");
      return false;
    }
  }
  inserted_insts.clear();

  for (auto& pin : inserted_pins) {
    if (pin == nullptr) {
      continue;
    }
    if (design.commitPin(std::move(pin)) == nullptr) {
      CTSLOG.warn(Loc::current(), "ClockTreeRealization: failed to commit algorithm pin.");
      return false;
    }
  }
  inserted_pins.clear();

  for (auto& net : inserted_nets) {
    if (net == nullptr) {
      continue;
    }
    auto* committed_net = design.commitNet(std::move(net));
    if (committed_net == nullptr) {
      CTSLOG.warn(Loc::current(), "ClockTreeRealization: failed to commit algorithm net.");
      return false;
    }
    clock.add_net(committed_net);
  }
  inserted_nets.clear();
  for (const auto& arc : propagation_arcs) {
    const auto status = clock.addPropagationArc(arc);
    if (!status.ok()) {
      CTSLOG.warn(Loc::current(), "ClockTreeRealization: failed to register propagation for committed inst \"",
                  (arc.inst == nullptr ? std::string{} : arc.inst->get_name()), "\": ", status.message, ".");
      return false;
    }
  }
  propagation_arcs.clear();
  return true;
}

}  // namespace icts

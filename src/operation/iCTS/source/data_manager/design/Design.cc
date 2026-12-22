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
 * @file Design.cc
 * @author Dawn Li (dawnli619215645@gmail.com)
 * @date 2026-04-16
 * @brief Canonical iCTS design ownership and indexing.
 */

#include "data_manager/design/Design.hh"

#include <algorithm>
#include <array>
#include <boost/unordered/unordered_flat_map.hpp>
#include <boost/unordered/unordered_flat_set.hpp>
#include <cstddef>
#include <ranges>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "Logger.hh"
#include "Point.hh"
#include "data_manager/constraints/TimingConstraints.hh"
#include "data_manager/design/Clock.hh"
#include "data_manager/design/ClockDAG.hh"
#include "data_manager/design/Inst.hh"
#include "data_manager/design/InstEditAuthority.hh"
#include "data_manager/design/Pin.hh"

namespace icts {
namespace {

template <typename T>
auto collectBorrowedPointers(const std::vector<std::unique_ptr<T>>& objects) -> std::vector<T*>
{
  std::vector<T*> borrowed;
  borrowed.reserve(objects.size());
  for (const auto& object : objects) {
    if (object != nullptr) {
      borrowed.push_back(object.get());
    }
  }
  return borrowed;
}

template <typename ObjectT>
auto eraseNameIndexEntry(std::unordered_map<std::string_view, ObjectT*>& object_by_name, const std::string& name, const ObjectT* object) -> void
{
  if (name.empty()) {
    return;
  }

  const auto object_iter = object_by_name.find(name);
  if (object_iter != object_by_name.end() && object_iter->second == object) {
    object_by_name.erase(object_iter);
  }
}

template <typename ObjectT>
auto eraseRecordedNameIndexEntry(std::unordered_map<std::string_view, ObjectT*>& object_by_name,
                                 std::unordered_map<const ObjectT*, std::string>& name_by_object, const ObjectT* object, const std::string& current_name)
    -> void
{
  const auto name_iter = name_by_object.find(object);
  if (name_iter != name_by_object.end()) {
    eraseNameIndexEntry(object_by_name, name_iter->second, object);
    if (name_iter->second != current_name) {
      eraseNameIndexEntry(object_by_name, current_name, object);
    }
    name_by_object.erase(name_iter);
    return;
  }

  eraseNameIndexEntry(object_by_name, current_name, object);
}

}  // namespace

// Passive ownership storage, not a second live netlist. Active vectors/name
// indexes exclude these objects; only the existing checkpoint can restore them.
struct Design::RetiredClockBuffer
{
  std::unique_ptr<Inst> inst;
  std::unique_ptr<Net> net;
  std::array<std::unique_ptr<Pin>, 2U> pins;
};

auto Pin::set_net(Net* net) -> void
{
  if (_design_slot != kUnowned && _net != net) {
    if (_net != nullptr) {
      --_net->_pin_back_references;
    }
    if (net != nullptr) {
      ++net->_pin_back_references;
    }
  }
  _net = net;
}

auto Pin::set_inst(Inst* inst) -> void
{
  if (_design_slot != kUnowned && _inst != inst) {
    if (_inst != nullptr) {
      --_inst->_pin_back_references;
    }
    if (inst != nullptr) {
      ++inst->_pin_back_references;
    }
  }
  _inst = inst;
}

Design::Design() = default;

Design::~Design() = default;

auto Design::reset() -> void
{
  clearClocks();
  clearTopologyObjects();
  _edit_constraints_resolved = false;
  _dont_touch_insts.clear();
  _size_only_insts.clear();
  _dont_touch_nets.clear();
  _constrained_nets.clear();
  _preexisting_clock_edits = {};
}

auto Design::clone(ClockGraphClone clock_graph) const -> std::unique_ptr<Design>
{
  auto cloned = std::make_unique<Design>();
  cloned->_edit_constraints_resolved = _edit_constraints_resolved;
  cloned->_input_net_bypass = _input_net_bypass;
  cloned->_input_stage_pins = _input_stage_pins;
  cloned->_input_insts = _input_insts;
  cloned->_input_nets = _input_nets;
  cloned->_dont_touch_insts = _dont_touch_insts;
  cloned->_size_only_insts = _size_only_insts;
  cloned->_dont_touch_nets = _dont_touch_nets;
  cloned->_constrained_nets = _constrained_nets;
  cloned->_preexisting_clock_edits = _preexisting_clock_edits;
  boost::unordered_flat_map<const Inst*, Inst*> inst_map;
  boost::unordered_flat_map<const Pin*, Pin*> pin_map;
  boost::unordered_flat_map<const Net*, Net*> net_map;
  inst_map.reserve(_insts.size());
  pin_map.reserve(_pins.size());
  net_map.reserve(_nets.size());
  cloned->_insts.reserve(_insts.size());
  cloned->_pins.reserve(_pins.size());
  cloned->_nets.reserve(_nets.size());
  cloned->_inst_by_name.reserve(_insts.size());
  cloned->_inst_name_by_inst.reserve(_insts.size());
  cloned->_pin_by_full_name.reserve(_pins.size());
  cloned->_pin_full_name_by_pin.reserve(_pins.size());
  cloned->_net_by_name.reserve(_nets.size());
  cloned->_net_name_by_net.reserve(_nets.size());

  for (const auto& inst : _insts) {
    if (inst == nullptr) {
      continue;
    }
    auto* cloned_inst = cloned->makeInst(inst->get_name());
    cloned_inst->set_cell_master(inst->get_cell_master());
    cloned_inst->set_type(inst->get_type());
    cloned_inst->set_boundary_delay(inst->is_boundary_delay());
    cloned_inst->set_location(inst->get_location());
    // The edit authority reads these three, so a clone that dropped them would report a different
    // answer than the original for the same cell.
    cloned_inst->set_placement_status(inst->get_placement_status());
    cloned_inst->set_dont_touch(inst->is_dont_touch());
    cloned_inst->set_size_only(inst->is_size_only());
    cloned_inst->set_pin_geometry(inst->get_pin_geometry());
    cloned_inst->set_orientation(inst->get_orientation());
    inst_map.emplace(inst.get(), cloned_inst);
  }

  for (const auto& pin : _pins) {
    if (pin == nullptr) {
      continue;
    }
    auto* cloned_pin = cloned->makePin(pin->get_name());
    cloned_pin->set_type(pin->get_type());
    cloned_pin->set_location(pin->get_location());
    cloned_pin->set_io(pin->is_io());
    if (const auto inst_iter = inst_map.find(pin->get_inst()); inst_iter != inst_map.end()) {
      cloned_pin->set_inst(inst_iter->second);
    }
    if (!cloned->indexPin(cloned_pin)) {
      CTSLOG.error(Loc::current(), "Design: failed to clone pin \"", getPinFullName(pin.get()), "\".");
    }
    pin_map.emplace(pin.get(), cloned_pin);
  }

  for (const auto& inst : _insts) {
    if (inst == nullptr) {
      continue;
    }
    std::vector<Pin*> cloned_pins;
    cloned_pins.reserve(inst->get_pins().size());
    for (const auto* pin : inst->get_pins()) {
      if (const auto pin_iter = pin_map.find(pin); pin_iter != pin_map.end()) {
        cloned_pins.push_back(pin_iter->second);
      }
    }
    inst_map.at(inst.get())->set_pins(cloned_pins);
  }

  for (const auto& net : _nets) {
    if (net == nullptr) {
      continue;
    }
    auto* cloned_net = cloned->makeNet(net->get_name());
    if (const auto driver_iter = pin_map.find(net->get_driver()); driver_iter != pin_map.end()) {
      cloned_net->set_driver(driver_iter->second);
      driver_iter->second->set_net(cloned_net);
    }
    std::vector<Pin*> cloned_loads;
    cloned_loads.reserve(net->get_loads().size());
    for (const auto* load : net->get_loads()) {
      if (const auto load_iter = pin_map.find(load); load_iter != pin_map.end()) {
        cloned_loads.push_back(load_iter->second);
        load_iter->second->set_net(cloned_net);
      }
    }
    cloned_net->set_loads(std::move(cloned_loads));
    std::vector<Pin*> cloned_ignore_loads;
    cloned_ignore_loads.reserve(net->get_ignore_loads().size());
    for (const auto* ignore_load : net->get_ignore_loads()) {
      if (const auto load_iter = pin_map.find(ignore_load); load_iter != pin_map.end()) {
        cloned_ignore_loads.push_back(load_iter->second);
        load_iter->second->set_net(cloned_net);
      }
    }
    cloned_net->set_ignore_loads(cloned_ignore_loads);
    cloned_net->set_external_pad_terminal_overlap(net->has_external_pad_terminal_overlap());
    net_map.emplace(net.get(), cloned_net);
  }

  for (const auto& clock : _clocks) {
    if (clock == nullptr) {
      continue;
    }
    auto* cloned_clock = cloned->makeClock(clock->get_clock_name(), clock->get_clock_net_name());
    cloned_clock->set_clock_period_ns(clock->get_clock_period_ns());
    cloned_clock->set_clock_period_source(clock->get_clock_period_source());
    if (const auto source_iter = pin_map.find(clock->get_clock_source()); source_iter != pin_map.end()) {
      cloned_clock->set_clock_source(source_iter->second);
    }
    if (const auto source_net_iter = net_map.find(clock->get_clock_source_net()); source_net_iter != net_map.end()) {
      cloned_clock->set_clock_source_net(source_net_iter->second);
    }
    std::vector<Pin*> cloned_loads;
    cloned_loads.reserve(clock->get_loads().size());
    boost::unordered_flat_set<Pin*> seen_loads;
    seen_loads.reserve(clock->get_loads().size());
    for (const auto* load : clock->get_loads()) {
      if (const auto load_iter = pin_map.find(load); load_iter != pin_map.end() && seen_loads.insert(load_iter->second).second) {
        cloned_loads.push_back(load_iter->second);
      }
    }
    cloned_clock->set_loads(std::move(cloned_loads));
    for (const auto* net : clock->get_nets()) {
      if (const auto net_iter = net_map.find(net); net_iter != net_map.end()) {
        cloned_clock->add_net(net_iter->second);
      }
    }
    for (const auto& arc : clock->get_propagation_arcs()) {
      const auto inst_iter = inst_map.find(arc.inst);
      const auto input_iter = pin_map.find(arc.input_pin);
      const auto output_iter = pin_map.find(arc.output_pin);
      if (inst_iter == inst_map.end() || input_iter == pin_map.end() || output_iter == pin_map.end()) {
        CTSLOG.error(Loc::current(), "Design: failed to clone a clock propagation arc for clock \"", clock->get_clock_name(), "\".");
      }
      const auto status = cloned_clock->addPropagationArc(ClockPropagationArc{
          .inst = inst_iter->second,
          .input_pin = input_iter->second,
          .output_pin = output_iter->second,
          .kind = arc.kind,
          .origin = arc.origin,
          .path_buffer_weight = arc.path_buffer_weight,
          .mode_selected_mux = arc.mode_selected_mux,
      });
      if (!status.ok()) {
        CTSLOG.error(Loc::current(), "Design: failed to clone a clock propagation arc for clock \"", clock->get_clock_name(), "\": ", status.message, ".");
      }
    }
  }

  if (clock_graph == ClockGraphClone::kRebuild && _clock_dag.is_built()) {
    (void) cloned->rebuildClockDAG();
  }
  return cloned;
}

auto PreexistingClockEdits::absorbsPin(const std::string& pin_name) const -> bool
{
  const auto separator = pin_name.rfind('/');
  const auto inst = absorbed_insts.find(pin_name.substr(0, separator));
  return separator != std::string::npos && inst != absorbed_insts.end() && inst->second.pin_names.contains(pin_name);
}

void Design::rememberInputObjects(InputNetBypass bypass, InputStagePins stages)
{
  _input_net_bypass = std::move(bypass);
  _input_stage_pins = std::move(stages);
  _input_insts.clear();
  _input_nets.clear();
  for (const auto* inst : get_insts()) {
    _input_insts.insert(inst->get_name());
  }
  for (const auto* net : get_nets()) {
    _input_nets.insert(net->get_name());
  }
}

auto Design::protectsConnections(const Net& net) const -> bool
{
  const auto protected_pin = [&](const Pin* pin) {
    const auto* inst = pin ? pin->get_inst() : nullptr;
    return inst && (_dont_touch_insts.contains(inst->get_name()) || _size_only_insts.contains(inst->get_name()));
  };
  return _dont_touch_nets.contains(net.get_name()) || protected_pin(net.get_driver()) || std::ranges::any_of(net.get_loads(), protected_pin)
         || std::ranges::any_of(net.get_ignore_loads(), protected_pin);
}

auto Design::applyEditConstraints(const SdcClockData& constraints) -> void
{
  _edit_constraints_resolved = constraints.edit_constraints_resolved;
  _dont_touch_insts = constraints.dont_touch_insts;
  _size_only_insts = constraints.size_only_insts;
  _dont_touch_nets = constraints.dont_touch_nets;
  _constrained_nets = constraints.constrained_nets;
  for (auto* inst : get_insts()) {
    inst->set_dont_touch(_dont_touch_insts.contains(inst->get_name()));
    inst->set_size_only(_size_only_insts.contains(inst->get_name()));
  }
}

auto Design::absorbPreexistingClockBuffer(Clock& clock, Inst& inst, Net& retired_net, const InstEditContext& context) -> bool
{
  const auto* arc = clock.findPropagationArc(&inst);
  if (findClock(clock.get_clock_name(), clock.get_clock_net_name()) != &clock || arc == nullptr || arc->origin != ClockPropagationOrigin::kTracedInput
      || arc->kind != ClockPropagationKind::kBuffer || inst.get_pins().size() != 2U || findInst(inst.get_name()) != &inst
      || findNet(retired_net.get_name()) != &retired_net || _input_net_bypass.contains(retired_net.get_name())) {
    return false;
  }
  auto* input = arc->input_pin;
  auto* output = arc->output_pin;
  auto* parent = input->get_net();
  auto* child = output->get_net();
  if (parent == nullptr || child == nullptr || parent == child || child->get_driver() != output || parent->get_driver() == nullptr
      || parent->get_driver()->get_inst() == &inst || parent->get_driver()->get_net() != parent
      || std::ranges::find(parent->get_loads(), input) == parent->get_loads().end() || (&retired_net != parent && &retired_net != child)
      || _dont_touch_nets.contains(parent->get_name()) || _dont_touch_nets.contains(child->get_name())) {
    return false;
  }
  const bool retire_parent = &retired_net == parent;
  if (retire_parent && (parent->get_loads().size() != 1U || !parent->get_ignore_loads().empty())) {
    return false;
  }
  auto policy = context;
  policy.constraints_unresolved = !_edit_constraints_resolved;
  policy.output_net_is_constrained |= _constrained_nets.contains(retired_net.get_name());
  for (const auto* owner : get_clocks()) {
    policy.output_net_is_constrained |= owner->get_clock_source_net() == &retired_net || owner->get_clock_net_name() == retired_net.get_name();
    if ((owner != &clock && (owner->findPropagationArc(&inst) != nullptr || std::ranges::find(owner->get_nets(), &retired_net) != owner->get_nets().end()))
        || owner->get_clock_source() == input || owner->get_clock_source() == output || std::ranges::find(owner->get_loads(), input) != owner->get_loads().end()
        || std::ranges::find(owner->get_loads(), output) != owner->get_loads().end()) {
      return false;
    }
  }
  if (!JudgeInstEdit(inst, InstEditAction::kRemove, policy).allowed) {
    return false;
  }
  // The existing acyclic propagation path is contracted across a non-inverting
  // stage. Its downstream endpoints stay the same. Reject a self-connection
  // explicitly before changing any memberships.
  auto* driver = parent->get_driver();
  const auto safe_load = [&](const Pin* pin) -> bool { return pin != nullptr && pin != driver && pin->get_inst() != &inst; };
  if (!std::ranges::all_of(child->get_loads(), safe_load) || !std::ranges::all_of(child->get_ignore_loads(), safe_load)) {
    return false;
  }
  const auto name = inst.get_name();
  AbsorbedPreexistingInst absorbed{.inst_name = name, .pin_names = {getPinFullName(input), getPinFullName(output)},
                                  .original_master = inst.get_cell_master(), .original_location = inst.get_location()};
  if (retire_parent) {
    child->set_driver(driver);
    driver->set_net(child);
    parent->set_driver(nullptr);
  } else {
    auto loads = parent->get_loads();
    std::erase(loads, input);
    parent->set_loads(loads);
    for (auto* load : child->get_loads()) {
      load->set_net(parent);
      parent->add_load(load);
    }
    for (auto* load : child->get_ignore_loads()) {
      load->set_net(parent);
      parent->add_ignore_load(load);
    }
  }
  input->set_net(nullptr);
  output->set_net(nullptr);
  retired_net.set_driver(nullptr);
  retired_net.set_loads({});
  retired_net.set_ignore_loads({});
  _preexisting_clock_edits.absorbed_insts.emplace(name, std::move(absorbed));
  _preexisting_clock_edits.absorbed_preexisting_net_names.insert(retired_net.get_name());
  _preexisting_clock_edits.rewired_preexisting_net_names.erase(retired_net.get_name());
  _preexisting_clock_edits.rewired_preexisting_net_names.insert((retire_parent ? child : parent)->get_name());
  removeInst(&inst);
  removeNet(&retired_net);
  return true;
}

auto Design::absorbPreexistingInverterPair(Clock& clock, Inst& first, Inst& second, const InstEditContext& context) -> bool
{
  const auto* arc1 = clock.findPropagationArc(&first);
  const auto* arc2 = clock.findPropagationArc(&second);
  if (findClock(clock.get_clock_name(), clock.get_clock_net_name()) != &clock || &first == &second || arc1 == nullptr || arc2 == nullptr
      || arc1->origin != ClockPropagationOrigin::kTracedInput || arc2->origin != ClockPropagationOrigin::kTracedInput
      || arc1->kind != ClockPropagationKind::kInverter || arc2->kind != ClockPropagationKind::kInverter || first.get_pins().size() != 2U
      || second.get_pins().size() != 2U || findInst(first.get_name()) != &first || findInst(second.get_name()) != &second) {
    return false;
  }
  auto* first_in = arc1->input_pin;
  auto* first_out = arc1->output_pin;
  auto* second_in = arc2->input_pin;
  auto* second_out = arc2->output_pin;
  auto* parent = first_in->get_net();
  auto* mid = first_out->get_net();
  auto* child = second_out->get_net();
  if (parent == nullptr || mid == nullptr || child == nullptr || second_in->get_net() != mid || parent == mid || mid == child || parent == child
      || _input_net_bypass.contains(mid->get_name()) || _input_net_bypass.contains(child->get_name())
      || parent->get_driver() == nullptr || parent->get_driver()->get_inst() == &first || parent->get_driver()->get_inst() == &second
      || parent->get_driver()->get_net() != parent || std::ranges::find(parent->get_loads(), first_in) == parent->get_loads().end()
      || mid->get_driver() != first_out || mid->get_loads().size() != 1U || mid->get_loads().front() != second_in || !mid->get_ignore_loads().empty()
      || child->get_driver() != second_out || _dont_touch_nets.contains(parent->get_name()) || _dont_touch_nets.contains(mid->get_name())
      || _dont_touch_nets.contains(child->get_name())) {
    return false;
  }
  auto build_policy = [&](const Net& retired_net) -> InstEditContext {
    auto policy = context;
    policy.constraints_unresolved = !_edit_constraints_resolved;
    policy.inversion_paired = true;
    policy.output_net_is_constrained |= _constrained_nets.contains(retired_net.get_name());
    for (const auto* owner : get_clocks()) {
      policy.output_net_is_constrained |= owner->get_clock_source_net() == &retired_net || owner->get_clock_net_name() == retired_net.get_name();
    }
    return policy;
  };
  for (const auto* owner : get_clocks()) {
    if (owner != &clock
        && (owner->findPropagationArc(&first) != nullptr || owner->findPropagationArc(&second) != nullptr
            || std::ranges::find(owner->get_nets(), mid) != owner->get_nets().end()
            || std::ranges::find(owner->get_nets(), child) != owner->get_nets().end())) {
      return false;
    }
    for (const auto* pin : {first_in, first_out, second_in, second_out}) {
      if (owner->get_clock_source() == pin || std::ranges::find(owner->get_loads(), pin) != owner->get_loads().end()) {
        return false;
      }
    }
  }
  if (!JudgeInstEdit(first, InstEditAction::kRemove, build_policy(*mid)).allowed
      || !JudgeInstEdit(second, InstEditAction::kRemove, build_policy(*child)).allowed) {
    return false;
  }
  auto* driver = parent->get_driver();
  const auto safe_load = [&](const Pin* pin) -> bool { return pin != nullptr && pin != driver && pin->get_inst() != &first && pin->get_inst() != &second; };
  if (!std::ranges::all_of(child->get_loads(), safe_load) || !std::ranges::all_of(child->get_ignore_loads(), safe_load)) {
    return false;
  }
  const std::string first_name = first.get_name();
  const std::string second_name = second.get_name();
  const std::string mid_name = mid->get_name();
  const std::string child_name = child->get_name();
  AbsorbedPreexistingInst absorbed_first{.inst_name = first_name, .pin_names = {getPinFullName(first_in), getPinFullName(first_out)},
                                  .original_master = first.get_cell_master(), .original_location = first.get_location()};
  AbsorbedPreexistingInst absorbed_second{.inst_name = second_name, .pin_names = {getPinFullName(second_in), getPinFullName(second_out)},
                                  .original_master = second.get_cell_master(), .original_location = second.get_location()};

  auto loads = parent->get_loads();
  std::erase(loads, first_in);
  parent->set_loads(loads);
  for (auto* load : child->get_loads()) {
    load->set_net(parent);
    parent->add_load(load);
  }
  for (auto* load : child->get_ignore_loads()) {
    load->set_net(parent);
    parent->add_ignore_load(load);
  }
  first_in->set_net(nullptr);
  first_out->set_net(nullptr);
  second_in->set_net(nullptr);
  second_out->set_net(nullptr);
  mid->set_driver(nullptr);
  mid->set_loads({});
  mid->set_ignore_loads({});
  child->set_driver(nullptr);
  child->set_loads({});
  child->set_ignore_loads({});
  _preexisting_clock_edits.absorbed_insts.emplace(first_name, std::move(absorbed_first));
  _preexisting_clock_edits.absorbed_insts.emplace(second_name, std::move(absorbed_second));
  _preexisting_clock_edits.absorbed_preexisting_net_names.insert(mid_name);
  _preexisting_clock_edits.absorbed_preexisting_net_names.insert(child_name);
  _preexisting_clock_edits.rewired_preexisting_net_names.erase(mid_name);
  _preexisting_clock_edits.rewired_preexisting_net_names.erase(child_name);
  _preexisting_clock_edits.rewired_preexisting_net_names.insert(parent->get_name());
  removeInst(&first);
  removeInst(&second);
  removeNet(mid);
  removeNet(child);
  return true;
}

auto Design::editPreexistingClockMux(Clock& clock, Inst& inst, PreexistingInstEdit edit, const std::map<std::string, Point<int>>& pin_locations,
                                     const InstEditContext& context) -> bool
{
  const auto* arc = clock.findPropagationArc(&inst);
  // Imported pins use world coordinates, so the model can leave orientation
  // unset. Writeback validates the receipt's physical orientation against iDB.
  const auto model_orientation = inst.get_orientation();
  if (findClock(clock.get_clock_name(), clock.get_clock_net_name()) != &clock || arc == nullptr || arc->kind != ClockPropagationKind::kClockMux
      || arc->origin != ClockPropagationOrigin::kTracedInput || !inst.is_mux() || findInst(edit.inst_name) != &inst
      || edit.original_master != inst.get_cell_master() || edit.original_location != inst.get_location()
      || (model_orientation && edit.original_orientation != model_orientation) || !edit.new_orientation
      || _preexisting_clock_edits.inst_edits.contains(edit.inst_name)) {
    return false;
  }
  const bool moved = edit.new_location != edit.original_location || edit.new_orientation != edit.original_orientation;
  const bool resized = edit.new_master != edit.original_master;
  auto policy = context;
  policy.constraints_unresolved = !_edit_constraints_resolved;
  if ((!moved && !resized) || (moved && !JudgeInstEdit(inst, InstEditAction::kMove, policy).allowed)
      || (resized && !JudgeInstEdit(inst, InstEditAction::kResize, policy).allowed)) {
    return false;
  }
  for (const auto* pin : inst.get_pins()) {
    if (pin == nullptr || !pin_locations.contains(pin->get_name())) {
      return false;
    }
  }
  // The clock trace materializes only active pins. Keep geometry for the
  // other signal inputs as well; their connectivity remains owned by iDB.
  for (const auto& [name, location] : pin_locations) {
    if (std::ranges::find_if(inst.get_pins(), [&](const auto* pin) -> bool { return pin->get_name() == name; }) != inst.get_pins().end()) {
      continue;
    }
    if (findPin(inst.get_name() + "/" + name) != nullptr) {
      return false;
    }
  }
  inst.set_cell_master(edit.new_master);
  inst.set_location(edit.new_location);
  inst.set_master_pin_geometry(*edit.new_orientation);
  for (auto* pin : inst.get_pins()) {
    pin->set_location(pin_locations.at(pin->get_name()));
  }
  for (const auto& [name, location] : pin_locations) {
    if (findPin(inst.get_name() + "/" + name) == nullptr) {
      auto* pin = commitPin(std::make_unique<Pin>(name, PinType::kIn, location, &inst));
      inst.add_pin(pin);
    }
  }
  _preexisting_clock_edits.inst_edits.emplace(edit.inst_name, std::move(edit));
  return true;
}

auto Design::stageClockGateResize(const Clock& clock, const PreexistingInstEdit& edit, bool gate, const std::map<std::string, Point<int>>& locations) -> bool
{
  auto* inst = findInst(edit.inst_name);
  const auto* arc = inst == nullptr ? nullptr : clock.findPropagationArc(inst);
  const auto action = gate ? InstEditAction::kResizeClockGate : InstEditAction::kResize;
  if (findClock(clock.get_clock_name(), clock.get_clock_net_name()) != &clock || arc == nullptr || arc->origin != ClockPropagationOrigin::kTracedInput
      || arc->input_pin == nullptr || arc->output_pin == nullptr || edit.resize_input != arc->input_pin->get_name()
      || edit.resize_output != arc->output_pin->get_name() || edit.resize_pin_bindings.empty() || _preexisting_clock_edits.inst_edits.contains(edit.inst_name)
      || !edit.new_orientation || edit.new_orientation != edit.original_orientation || edit.original_master != inst->get_cell_master()
      || edit.original_location != inst->get_location() || edit.placement_only
      || (inst->get_orientation() && inst->get_orientation() != edit.original_orientation) || edit.original_master == edit.new_master || inst->is_size_only()
      || !JudgeInstEdit(*inst, action, {.constraints_unresolved = !_edit_constraints_resolved}).allowed) {
    return false;
  }
  for (const auto* pin : inst->get_pins()) {
    if (pin == nullptr || !locations.contains(pin->get_name()) || !edit.resize_pin_bindings.contains(pin->get_name())) {
      return false;
    }
  }
  inst->set_cell_master(edit.new_master);
  inst->set_location(edit.new_location);
  inst->set_master_pin_geometry(*edit.new_orientation);
  for (auto* pin : inst->get_pins()) {
    pin->set_location(locations.at(pin->get_name()));
  }
  _preexisting_clock_edits.inst_edits.emplace(edit.inst_name, edit);
  return true;
}

auto Design::get_clocks() const -> std::vector<Clock*>
{
  return collectBorrowedPointers(_clocks);
}

auto Design::hasNullClock() const -> bool
{
  return std::ranges::any_of(_clocks, [](const auto& clock) { return clock == nullptr; });
}

auto Design::get_insts() const -> std::vector<Inst*>
{
  return collectBorrowedPointers(_insts);
}

auto Design::get_pins() const -> std::vector<Pin*>
{
  return collectBorrowedPointers(_pins);
}

auto Design::get_nets() const -> std::vector<Net*>
{
  return collectBorrowedPointers(_nets);
}

auto Design::findClock(const std::string& clock_name, const std::string& clock_net_name) const -> Clock*
{
  const auto clock_name_iter = _clock_by_name_and_net.find(clock_name);
  if (clock_name_iter == _clock_by_name_and_net.end()) {
    return nullptr;
  }
  const auto clock_net_iter = clock_name_iter->second.find(clock_net_name);
  return clock_net_iter == clock_name_iter->second.end() ? nullptr : clock_net_iter->second;
}

auto Design::makeClock(const std::string& clock_name, const std::string& clock_net_name) -> Clock*
{
  auto* clock = findClock(clock_name, clock_net_name);
  if (clock == nullptr) {
    auto clock_owner = std::make_unique<Clock>(clock_name, clock_net_name);
    clock = clock_owner.get();
    _clocks.push_back(std::move(clock_owner));
    _clock_by_name_and_net[clock_name][clock_net_name] = clock;
  }
  _clock_dag.invalidate("clock_topology_changed");

  return clock;
}

auto Design::getPinFullName(const Pin* pin) -> std::string
{
  if (pin == nullptr) {
    return "";
  }
  auto* inst = pin->get_inst();
  if (inst == nullptr) {
    return pin->get_name();
  }
  return inst->get_name() + "/" + pin->get_name();
}

auto Design::findInst(const std::string& name) const -> Inst*
{
  const auto iter = _inst_by_name.find(name);
  return iter == _inst_by_name.end() ? nullptr : iter->second;
}

auto Design::makeInst(const std::string& name) -> Inst*
{
  auto* inst = findInst(name);
  if (inst == nullptr) {
    auto inst_owner = std::make_unique<Inst>(name, "", InstType::kUnknown, Point<int>(-1, -1));
    inst = inst_owner.get();
    inst->_design_slot = _insts.size();
    _insts.push_back(std::move(inst_owner));
  }

  const auto record = _inst_name_by_inst.try_emplace(inst, name).first;
  _inst_by_name[record->second] = inst;
  _clock_dag.invalidate("clock_topology_changed");
  return inst;
}

auto Design::commitInst(std::unique_ptr<Inst> inst) -> Inst*
{
  if (inst == nullptr) {
    return nullptr;
  }

  if (findInst(inst->get_name()) != nullptr) {
    CTSLOG.warn(Loc::current(), "Design: reject committing inst \"", inst->get_name(), "\" because a final inst with the same name already exists.");
    return nullptr;
  }
  auto* inst_ptr = inst.get();
  const auto record = _inst_name_by_inst.try_emplace(inst_ptr, inst_ptr->get_name()).first;
  _inst_by_name[record->second] = inst_ptr;
  inst_ptr->_design_slot = _insts.size();
  _insts.push_back(std::move(inst));
  _clock_dag.invalidate("clock_topology_changed");
  return inst_ptr;
}

auto Design::findPin(const std::string& pin_full_name) const -> Pin*
{
  if (pin_full_name.empty()) {
    return nullptr;
  }

  const auto iter = _pin_by_full_name.find(pin_full_name);
  if (iter != _pin_by_full_name.end()) {
    auto* pin = iter->second;
    if (pin != nullptr && getPinFullName(pin) == pin_full_name) {
      return pin;
    }
  }

  return nullptr;
}

auto Design::makePin(const std::string& name) -> Pin*
{
  auto pin_owner = std::make_unique<Pin>(name);
  auto* pin = pin_owner.get();
  pin->_design_slot = _pins.size();
  _pins.push_back(std::move(pin_owner));
  _pin_full_name_by_pin.try_emplace(pin);
  _clock_dag.invalidate("clock_topology_changed");
  return pin;
}

auto Design::indexPin(Pin* pin) -> bool
{
  if (!containsPin(pin)) {
    CTSLOG.warn(Loc::current(), "Design: failed to index a pin outside the design.");
    return false;
  }

  const auto full_name = getPinFullName(pin);
  if (full_name.empty()) {
    CTSLOG.warn(Loc::current(), "Design: failed to index pin with empty full name.");
    return false;
  }

  const auto map_iter = _pin_by_full_name.find(full_name);
  if (map_iter != _pin_by_full_name.end() && map_iter->second != pin) {
    CTSLOG.warn(Loc::current(), "Design: reject indexing pin \"", full_name, "\" because a different final pin already uses that full name.");
    return false;
  }

  auto& recorded_name = _pin_full_name_by_pin[pin];
  if (recorded_name != full_name) {
    eraseNameIndexEntry(_pin_by_full_name, recorded_name, pin);
    recorded_name = full_name;
  }
  _pin_by_full_name[recorded_name] = pin;
  _clock_dag.invalidate("clock_topology_changed");
  return true;
}

auto Design::commitPin(std::unique_ptr<Pin> pin) -> Pin*
{
  if (pin == nullptr) {
    return nullptr;
  }

  auto* existing_pin = findPin(getPinFullName(pin.get()));
  if (existing_pin != nullptr && existing_pin != pin.get()) {
    CTSLOG.warn(Loc::current(), "Design: reject committing pin \"", getPinFullName(pin.get()),
                "\" because a final pin with the same full name already exists.");
    return nullptr;
  }
  auto* pin_ptr = pin.get();
  auto* inst = pin_ptr->get_inst();
  if (inst != nullptr) {
    inst->add_pin(pin_ptr);
  }
  _pin_full_name_by_pin.try_emplace(pin_ptr);
  if (!indexPin(pin_ptr)) {
    _pin_full_name_by_pin.erase(pin_ptr);
    if (inst != nullptr) {
      auto& pins = inst->get_pins();
      std::erase(pins, pin_ptr);
    }
    return nullptr;
  }
  pin_ptr->_design_slot = _pins.size();
  if (inst != nullptr) {
    ++inst->_pin_back_references;
  }
  if (pin_ptr->get_net() != nullptr) {
    ++pin_ptr->get_net()->_pin_back_references;
  }
  _pins.push_back(std::move(pin));
  _clock_dag.invalidate("clock_topology_changed");
  return pin_ptr;
}

auto Design::findNet(const std::string& name) const -> Net*
{
  const auto iter = _net_by_name.find(name);
  return iter == _net_by_name.end() ? nullptr : iter->second;
}

auto Design::makeNet(const std::string& name) -> Net*
{
  auto* net = findNet(name);
  if (net == nullptr) {
    auto net_owner = std::make_unique<Net>(name);
    net = net_owner.get();
    net->_design_slot = _nets.size();
    _nets.push_back(std::move(net_owner));
  }

  const auto record = _net_name_by_net.try_emplace(net, name).first;
  _net_by_name[record->second] = net;
  _clock_dag.invalidate("clock_topology_changed");
  return net;
}

auto Design::commitNet(std::unique_ptr<Net> net) -> Net*
{
  if (net == nullptr) {
    return nullptr;
  }

  if (findNet(net->get_name()) != nullptr) {
    CTSLOG.warn(Loc::current(), "Design: reject committing net \"", net->get_name(), "\" because a final net with the same name already exists.");
    return nullptr;
  }
  auto* net_ptr = net.get();
  if (auto* driver = net_ptr->get_driver(); driver != nullptr) {
    driver->set_net(net_ptr);
  }
  for (auto* load : net_ptr->get_loads()) {
    if (load != nullptr) {
      load->set_net(net_ptr);
    }
  }
  const auto record = _net_name_by_net.try_emplace(net_ptr, net_ptr->get_name()).first;
  _net_by_name[record->second] = net_ptr;
  net_ptr->_design_slot = _nets.size();
  net_ptr->indexPin(net_ptr->get_driver());
  for (auto* load : net_ptr->get_loads()) {
    net_ptr->indexPin(load);
  }
  for (auto* load : net_ptr->get_ignore_loads()) {
    net_ptr->indexPin(load);
  }
  _nets.push_back(std::move(net));
  _clock_dag.invalidate("clock_topology_changed");
  return net_ptr;
}

auto Design::clearTopologyObjects() -> void
{
  _input_net_bypass.clear();
  _input_stage_pins.clear();
  _input_insts.clear();
  _input_nets.clear();
  for (auto* clock : get_clocks()) {
    if (clock == nullptr) {
      continue;
    }
    clock->set_clock_source(nullptr);
    clock->set_clock_source_net(nullptr);
    clock->clear_loads();
    clock->clearMembership();
  }
  _retired_clock_buffers.clear();
  _insts.clear();
  _pins.clear();
  _nets.clear();
  _inst_by_name.clear();
  _inst_name_by_inst.clear();
  _pin_by_full_name.clear();
  _pin_full_name_by_pin.clear();
  _net_by_name.clear();
  _net_name_by_net.clear();
  _clock_dag.invalidate("clock_topology_cleared");
}

auto Design::clearClocks() -> void
{
  _input_net_bypass.clear();
  _input_stage_pins.clear();
  _clock_by_name_and_net.clear();
  _clocks.clear();
  _clock_dag.invalidate("clock_topology_cleared");
}

auto Design::retireDisconnectedClockBuffer(Clock& clock, Inst& inst, Net& output_net, const InstEditContext& constraints) -> DesignTopologyRetirementStatus
{
  const auto* arc = clock.findPropagationArc(&inst);
  if (findClock(clock.get_clock_name(), clock.get_clock_net_name()) != &clock || findInst(inst.get_name()) != &inst
      || findNet(output_net.get_name()) != &output_net || arc == nullptr || arc->origin != ClockPropagationOrigin::kSynthesized
      || arc->kind != ClockPropagationKind::kBuffer || !inst.is_buffer() || inst.get_pins().size() != 2U)
    return {.failure_reason = "topology_retirement_generated_owner_invalid"};
  auto* input = arc->input_pin;
  auto* output = arc->output_pin;
  auto* parent = input == nullptr ? nullptr : input->get_net();
  if (parent == nullptr || findNet(parent->get_name()) != parent || parent == &output_net || output == nullptr || output->get_net() != &output_net
      || output_net.get_driver() != output || parent->get_driver() == nullptr || parent->get_driver()->get_net() != parent
      || findPin(getPinFullName(parent->get_driver())) != parent->get_driver() || !output_net.get_loads().empty() || !output_net.get_ignore_loads().empty())
    return {.failure_reason = "topology_retirement_disconnect_incomplete"};
  auto policy = constraints;
  policy.input_driver_count = 1U;  // Validated actual parent driver above; not a nomination assumption.
  for (const auto* owner : get_clocks()) {
    if (owner->get_clock_source_net() == &output_net || owner->get_clock_net_name() == output_net.get_name())
      policy.output_net_is_constrained = true;
    if (owner != &clock && (owner->findPropagationArc(&inst) != nullptr || owner->containsNet(&output_net)))
      return {.failure_reason = "topology_retirement_shared_clock_owner"};
    for (const auto* pin : inst.get_pins())
      if (owner->get_clock_source() == pin || owner->containsLoad(pin))
        return {.failure_reason = "topology_retirement_declared_clock_terminal"};
  }
  const auto decision = JudgeInstEdit(inst, InstEditAction::kRemove, policy);
  if (!decision.allowed)
    return {.failure_reason = "topology_retirement_edit_forbidden:" + std::string(ToString(decision.reason))};
  for (auto* pin : inst.get_pins()) {
    if (pin == nullptr || findPin(getPinFullName(pin)) != pin || pin->get_inst() != &inst || (pin != input && pin != output))
      return {.failure_reason = "topology_retirement_pin_owner_invalid"};
    const auto allowed_memberships = static_cast<std::size_t>(pin == output);
    if (pin->_net_memberships != allowed_memberships)
      return {.failure_reason = "topology_retirement_pin_still_referenced"};
  }
  if (output_net._pin_back_references != 1U)
    return {.failure_reason = "topology_retirement_output_still_referenced"};
  const auto owns
      = [](const auto& objects, const auto& object) { return object._design_slot < objects.size() && objects[object._design_slot].get() == &object; };
  if (!owns(_insts, inst) || !owns(_nets, output_net) || !clock.containsNet(&output_net))
    return {.failure_reason = "topology_retirement_ownership_unavailable"};
  if (input == output || !owns(_pins, *input) || !owns(_pins, *output) || inst._pin_back_references != inst.get_pins().size()
      || inst.get_pins().front() == inst.get_pins().back())
    return {.failure_reason = "topology_retirement_pin_ownership_unavailable"};
  // All checks precede mutation. Moving unique_ptrs retains the actual objects,
  // but excludes them from every active get_*/find*/clone/export traversal.
  _retired_clock_buffers.push_back(std::make_unique<RetiredClockBuffer>());
  auto& retired = *_retired_clock_buffers.back();
  clock.removePropagationArcsFor(&inst);
  clock.remove_net(&output_net);
  eraseRecordedNameIndexEntry(_inst_by_name, _inst_name_by_inst, &inst, inst.get_name());
  eraseRecordedNameIndexEntry(_net_by_name, _net_name_by_net, &output_net, output_net.get_name());
  output_net.unindexPin(output);
  retired.inst = std::move(_insts[inst._design_slot]);
  retired.net = std::move(_nets[output_net._design_slot]);
  output_net._design_slot = Net::kUnowned;
  for (std::size_t index = 0; index < retired.pins.size(); ++index) {
    auto* pin = inst.get_pins()[index];
    eraseRecordedNameIndexEntry(_pin_by_full_name, _pin_full_name_by_pin, pin, getPinFullName(pin));
    --pin->get_net()->_pin_back_references;
    --inst._pin_back_references;
    retired.pins[index] = std::move(_pins[pin->_design_slot]);
    pin->_design_slot = Pin::kUnowned;
  }
  _clock_dag.invalidate("clock_topology_changed");
  return {.valid = true, .retirement_id = _retired_clock_buffers.size(), .failure_reason = {}};
}

auto Design::removePin(Pin* pin) -> void
{
  if (pin == nullptr) {
    return;
  }

  if (auto* net = pin->get_net(); net != nullptr) {
    if (net->get_driver() == pin) {
      net->set_driver(nullptr);
    }
    auto loads = net->get_loads();
    std::erase(loads, pin);
    net->set_loads(std::move(loads));
    auto ignored = net->get_ignore_loads();
    std::erase(ignored, pin);
    net->set_ignore_loads(std::move(ignored));
    pin->set_net(nullptr);
  }

  if (auto* inst = pin->get_inst(); inst != nullptr) {
    auto& pins = inst->get_pins();
    std::erase(pins, pin);
    pin->set_inst(nullptr);
  }

  for (auto* clock : get_clocks()) {
    if (clock != nullptr) {
      if (clock->get_clock_source() == pin) {
        clock->set_clock_source(nullptr);
      }
      clock->remove_load(pin);
      clock->removePropagationArcsFor(pin);
    }
  }

  const auto full_name_iter = _pin_full_name_by_pin.find(pin);
  if (full_name_iter != _pin_full_name_by_pin.end()) {
    const auto pin_iter = _pin_by_full_name.find(full_name_iter->second);
    if (pin_iter != _pin_by_full_name.end() && pin_iter->second == pin) {
      _pin_by_full_name.erase(pin_iter);
    }
    _pin_full_name_by_pin.erase(full_name_iter);
  }
  if (pin->_design_slot < _pins.size() && _pins[pin->_design_slot].get() == pin) {
    _pins[pin->_design_slot].reset();
  }
  _clock_dag.invalidate("clock_topology_changed");
}

auto Design::removeInst(Inst* inst) -> void
{
  if (inst == nullptr) {
    return;
  }

  for (auto* clock : get_clocks()) {
    if (clock != nullptr) {
      clock->removePropagationArcsFor(inst);
    }
  }
  auto pins = inst->get_pins();
  for (auto* pin : pins) {
    removePin(pin);
  }
  eraseRecordedNameIndexEntry(_inst_by_name, _inst_name_by_inst, inst, inst->get_name());
  if (inst->_design_slot < _insts.size() && _insts[inst->_design_slot].get() == inst) {
    _insts[inst->_design_slot].reset();
  }
  _clock_dag.invalidate("clock_topology_changed");
}

auto Design::removeNet(Net* net) -> void
{
  if (net == nullptr) {
    return;
  }

  auto* driver = net->get_driver();
  const auto loads = net->get_loads();
  const bool driver_still_connected = driver != nullptr && driver->get_net() == net;
  for (auto* clock : get_clocks()) {
    if (clock == nullptr) {
      continue;
    }
    if (clock->get_clock_source_net() == net) {
      clock->set_clock_source_net(nullptr);
    }
    clock->remove_net(net);
    if (driver_still_connected) {
      clock->removePropagationArcsFor(driver);
    }
    for (auto* load : loads) {
      if (load != nullptr && load->get_net() == net) {
        clock->remove_load(load);
        clock->removePropagationArcsFor(load);
      }
    }
  }

  if (driver != nullptr && driver->get_net() == net) {
    driver->set_net(nullptr);
  }
  for (auto* load : loads) {
    if (load != nullptr && load->get_net() == net) {
      load->set_net(nullptr);
    }
  }
  for (auto* load : net->get_ignore_loads()) {
    if (load != nullptr && load->get_net() == net) {
      load->set_net(nullptr);
    }
  }
  eraseRecordedNameIndexEntry(_net_by_name, _net_name_by_net, net, net->get_name());
  if (net->_design_slot < _nets.size() && _nets[net->_design_slot].get() == net) {
    net->set_driver(nullptr);
    net->set_loads({});
    net->set_ignore_loads({});
    _nets[net->_design_slot].reset();
  }
  _clock_dag.invalidate("clock_topology_changed");
}

auto Design::removeClockSynthesizedObjects(Clock& clock) -> void
{
  std::unordered_set<const Pin*> synthesized_outputs;
  std::vector<Inst*> synthesized_insts;
  for (const auto& arc : clock.get_propagation_arcs()) {
    if (arc.origin != ClockPropagationOrigin::kSynthesized) {
      continue;
    }
    if (arc.output_pin != nullptr) {
      synthesized_outputs.insert(arc.output_pin);
    }
    if (arc.inst != nullptr) {
      synthesized_insts.push_back(arc.inst);
    }
  }

  std::vector<Net*> synthesized_nets;
  for (auto* net : clock.get_nets()) {
    if (net != nullptr && synthesized_outputs.contains(net->get_driver())) {
      synthesized_nets.push_back(net);
    }
  }
  for (auto* net : synthesized_nets) {
    removeNet(net);
  }
  for (auto* inst : synthesized_insts) {
    removeInst(inst);
  }
}

auto Design::rebuildClockDAG() -> bool
{
  return _clock_dag.rebuild(get_clocks());
}

}  // namespace icts

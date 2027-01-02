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
// SPDX-License-Identifier: MulanPSL-2.0
#include <algorithm>
#include <map>
#include <numeric>
#include <optional>
#include <ranges>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "ClockGateResizeRestore.hh"
#include "Logger.hh"
#include "config/Config.hh"
#include "design/Clock.hh"
#include "design/Design.hh"
#include "design/Inst.hh"
#include "design/InstEditAuthority.hh"
#include "design/Net.hh"
#include "design/Pin.hh"
#include "io/Wrapper.hh"
#include "routing/legalization/ClockCellPlacement.hh"
#include "synthesis/clustering/ClusterSynthesizer.hh"
#include "synthesis/model/RouteEstimator.hh"
#include "synthesis/model/StageTimingModel.hh"
#include "synthesis/realization/BufferInsertion.hh"
#include "synthesis/realization/ClockLayoutProjection.hh"
#include "synthesis/realization/ClockNetlistOps.hh"
namespace icts {
using ResizeMasterCache = std::map<std::tuple<std::string, std::string, std::string>, std::vector<std::string>>;
namespace {
auto collectMember(const Design& design, const Wrapper& wrapper, const ClockPropagationArc& arc, bool gate, std::map<std::string_view, std::size_t>& rejections)
    -> std::optional<PreexistingInstEdit>
{
  const auto* inst = arc.inst;
  const auto action = gate ? InstEditAction::kResizeClockGate : InstEditAction::kResize;
  if (inst == nullptr || arc.input_pin == nullptr || arc.output_pin == nullptr || arc.origin != ClockPropagationOrigin::kTracedInput
      || design.preexisting_clock_edits().inst_edits.contains(inst->get_name()) || inst->get_placement_status() != PlacementStatus::kPlaced
      || !JudgeInstEdit(
              *inst, action,
              {.constraints_unresolved = !design.edit_constraints_resolved(),
               .locked_connection = wrapper.hasPreexistingRoutedInstConnection(inst->get_name()) || wrapper.hasNonPgSpecialNetConnection(inst->get_name())})
              .allowed) {
    ++rejections["edit_authority"];
    return std::nullopt;
  }
  const auto orientation = wrapper.queryInstOrientation(inst->get_name());
  if (!orientation || (inst->get_orientation() && inst->get_orientation() != orientation)) {
    ++rejections["orientation"];
    return std::nullopt;
  }
  PreexistingInstEdit edit{.inst_name = inst->get_name(),
                           .original_master = inst->get_cell_master(),
                           .new_master = inst->get_cell_master(),
                           .original_location = inst->get_location(),
                           .new_location = inst->get_location(),
                           .original_orientation = orientation,
                           .new_orientation = orientation,
                           .resize_input = arc.input_pin->get_name(),
                           .resize_output = arc.output_pin->get_name()};
  if (!wrapper.captureClockResizePinBindings(edit)) {
    ++rejections["pin_bindings"];
    return std::nullopt;
  }
  const auto active_pin = [&](const std::string& port) -> bool {
    const auto found = edit.resize_pin_bindings.find(port);
    return found != edit.resize_pin_bindings.end() && wrapper.countClockNetDrivers(found->second.net) == 1U;
  };
  if (!active_pin(edit.resize_input) || !active_pin(edit.resize_output)
      || std::ranges::any_of(edit.resize_pin_bindings, [&](const auto& entry) -> bool { return design.dont_touch_nets().contains(entry.second.net); })) {
    ++rejections["locked_or_ambiguous_net"];
    return std::nullopt;
  }
  return edit;
}
}  // namespace
auto ClockGateResize::prepare(Design& design, Wrapper& wrapper, std::span<const ClockPropagationArc> arcs) -> std::map<std::string, Choices>
{
  std::map<std::string, Choices> choices;
  std::map<std::string_view, std::size_t> rejected;
  ResizeMasterCache cache;
  std::vector<PreexistingInstEdit> preload;
  for (const auto& arc : arcs) {
    if (arc.kind != ClockPropagationKind::kClockGate || (arc.inst == nullptr)) {
      continue;
    }
    auto edit = collectMember(design, wrapper, arc, true, rejected);
    if (!edit || !wrapper.queryIntegratedClockGateControls(edit->original_master, edit->resize_input, edit->resize_output)) {
      continue;
    }
    if (cache.try_emplace({edit->original_master, edit->resize_input, edit->resize_output}).second) {
      preload.push_back(*edit);
    }
    choices.emplace(arc.inst->get_name(), Choices{std::move(*edit), {}});
  }
  if (preload.empty()) {
    return {};
  }
  wrapper.preloadClockResizeMasters(preload);
  std::size_t count = 0;
  for (auto& [key, masters] : cache) {
    const auto& [master, input, output] = key;
    masters = wrapper.queryClockResizeMasters(master, input, output);
    count += masters.size();
  }
  for (auto& [name, choice] : choices) {
    const auto& edit = choice.edit;
    choice.masters = cache.at({edit.original_master, edit.resize_input, edit.resize_output});
  }
  CTSLOG.info(Loc::current(), "Clock gate construction: eligible=", choices.size(), ", families=", cache.size(), ", alternatives=", count);
  return choices;
}
namespace {
auto detachLoads(const auto& loads, const std::unordered_set<Inst*>& obsolete_inst_set, std::vector<std::string>& net_loads) -> std::vector<Pin*>
{
  std::vector<Pin*> obsolete_loads;
  for (auto* load : loads) {
    if (load != nullptr && obsolete_inst_set.contains(load->get_inst())) {
      obsolete_loads.push_back(load);
    } else if (load != nullptr) {
      net_loads.push_back(Design::getPinFullName(load));
      load->set_net(nullptr);
    }
  }
  return obsolete_loads;
}
}  // namespace
auto ClockGateResize::detachSynthesizedSubtree(Design& draft, Clock& owner, Net& root) -> std::map<std::string, std::vector<std::string>>
{
  std::vector<Net*> pending_nets{&root};
  std::unordered_set<Net*> visited_nets;
  std::unordered_set<Net*> obsolete_net_set;
  std::unordered_set<Inst*> obsolete_inst_set;
  std::vector<Net*> obsolete_nets;
  std::vector<Inst*> obsolete_insts;
  while (!pending_nets.empty()) {
    auto* net = pending_nets.back();
    pending_nets.pop_back();
    if (net == nullptr || !visited_nets.insert(net).second)
      continue;
    for (const auto& arc : owner.get_propagation_arcs()) {
      if (arc.origin != ClockPropagationOrigin::kSynthesized || arc.input_pin == nullptr || arc.output_pin == nullptr || arc.input_pin->get_net() != net) {
        continue;
      }
      if (arc.inst != nullptr && obsolete_inst_set.insert(arc.inst).second)
        obsolete_insts.push_back(arc.inst);
      auto* output_net = arc.output_pin->get_net();
      if (output_net != nullptr && obsolete_net_set.insert(output_net).second) {
        obsolete_nets.push_back(output_net);
        pending_nets.push_back(output_net);
      }
    }
  }
  std::map<std::string, std::vector<std::string>> preserved_loads;
  for (auto* net : obsolete_nets) {
    auto& net_loads = preserved_loads[net->get_name()];
    net->set_loads(detachLoads(net->get_loads(), obsolete_inst_set, net_loads));
    net->set_ignore_loads(detachLoads(net->get_ignore_loads(), obsolete_inst_set, net_loads));
  }
  std::ranges::reverse(obsolete_nets);
  for (auto* net : obsolete_nets)
    draft.removeNet(net);
  for (auto* inst : obsolete_insts)
    draft.removeInst(inst);
  return preserved_loads;
}
namespace {
auto makeBaselineObject(ClockBuildResult& recovered, const ClockGateResizeBaseline::Branch& branch, const Point<int>& root_origin) -> Pin*
{
  const auto origin = root_origin + branch.origin;
  auto buffer = topology::CreateBufferInstance(recovered.output, branch.instance, branch.master, branch.input, branch.output, origin);
  buffer.inst->set_master_pin_geometry(branch.orientation);
  buffer.input_pin->set_location(origin + branch.input_offset);
  buffer.output_pin->set_location(origin + branch.output_offset);
  if (branch.inverted) {
    buffer.inst->set_type(InstType::kInverter);
    recovered.output.propagation_arcs.back().kind = ClockPropagationKind::kInverter;
  }
  return buffer.input_pin;
}
auto connectBaselinePins(const ClockGateResizeBaseline::Connection& plan, const std::map<std::string, Pin*>& inputs, Design& draft, Net* root,
                         ClockBuildResult& recovered) -> std::optional<std::string>
{
  const auto connect = [&](const auto& names) -> auto {
    std::vector<Pin*> pins;
    pins.reserve(names.size());
    for (const auto& name : names)
      pins.push_back(inputs.contains(name) ? inputs.at(name) : draft.findPin(name));
    return pins;
  };
  auto pins = connect(plan.roots);
  if (std::ranges::find(pins, nullptr) != pins.end())
    return "baseline roots: " + plan.net;
  topology::ReconnectExistingNet({root, root->get_driver(), pins});
  for (std::size_t i = 0; i < plan.branches.size(); ++i) {
    auto loads = connect(plan.branches[i].loads);
    if (std::ranges::find(loads, nullptr) != loads.end())
      return "baseline loads: " + plan.branches[i].net;
    topology::CreateNet(recovered.output, plan.branches[i].net, recovered.output.propagation_arcs[i].output_pin, loads);
  }
  return std::nullopt;
}
}  // namespace
auto ClockGateResize::restoreBaseline(Design& draft, ClockLayout& projection, const ClockGateResizeBaseline::Connection& plan) -> std::optional<std::string>
{
  auto* root = draft.findNet(plan.net);
  const auto clocks = draft.get_clocks();
  const auto owner = std::ranges::find_if(clocks, [&](const auto* clock) -> auto {
    return clock != nullptr && clock->get_clock_name() == plan.clock && clock->get_clock_net_name() == plan.source;
  });
  if (root == nullptr || root->get_driver() == nullptr || owner == clocks.end())
    return "baseline owner or driver: " + plan.net;
  const auto preserved_loads = detachSynthesizedSubtree(draft, **owner, *root);
  auto& layout_clock = projection.get_clocks().at(static_cast<std::size_t>(owner - clocks.begin()));
  std::erase_if(layout_clock.nets, [&](const auto& net) -> auto { return preserved_loads.contains(net.net_name); });
  ClockBuildResult recovered;
  auto& out = recovered.output;
  out.tree_output.root_net = root;
  std::map<std::string, Pin*> inputs;
  for (const auto& branch : plan.branches) {
    auto* input_pin = makeBaselineObject(recovered, branch, root->get_driver()->get_location());
    inputs.emplace(Design::getPinFullName(input_pin), input_pin);
  }
  if (const auto failure = connectBaselinePins(plan, inputs, draft, root, recovered); failure.has_value())
    return failure;
  ClockLayoutProjection::merge(
      projection, ClockLayoutProjection::makeMergeDomainLayout(**owner, static_cast<std::size_t>(owner - clocks.begin()), SinkDomainKind::kRegular, recovered));
  if (!out.inserted_insts.empty() || !out.inserted_pins.empty() || !out.inserted_nets.empty()) {
    std::vector<ClockPropagationArc> attach_arcs;
    for (const auto& arc : out.propagation_arcs) {
      if (std::ranges::any_of(out.inserted_insts, [&](const auto& inst) -> auto { return inst.get() == arc.inst; }))
        attach_arcs.push_back(arc);
    }
    if (!ClockNetlistOps::attachInsertedObjects({&draft, *owner, &out.inserted_insts, &out.inserted_pins, &out.inserted_nets, &attach_arcs}))
      return "baseline attach: " + plan.net;
  }
  return std::nullopt;
}
}  // namespace icts

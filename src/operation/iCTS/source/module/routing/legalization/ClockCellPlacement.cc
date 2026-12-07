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
#include "ClockCellPlacement.hh"

#include <algorithm>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <tuple>
#include <unordered_set>
#include <utility>
#include <vector>

#include "design/Clock.hh"
#include "design/Design.hh"
#include "design/Inst.hh"
#include "design/InstEditAuthority.hh"
#include "design/Pin.hh"
#include "io/Wrapper.hh"

namespace icts {
namespace {
struct CellBinding
{
  Inst* inst;
  Pin* input;
  Pin* output;
};
using CellBindings = std::map<std::string, CellBinding>;

auto Failure(const std::string& reason) -> ClockCellPlacementPlan
{
  return {.success = false, .failure_reason = reason, .updates = {}};
}

auto CollectGeneratedBindings(const Design& design, CellBindings& bindings) -> ClockCellPlacementStatus
{
  for (const auto* clock : design.get_clocks()) {
    if (clock == nullptr)
      continue;
    for (const auto& arc : clock->get_propagation_arcs()) {
      if (arc.origin != ClockPropagationOrigin::kSynthesized)
        continue;
      auto* inst = arc.inst;
      if (arc.kind != ClockPropagationKind::kBuffer || inst == nullptr || !inst->is_buffer() || arc.input_pin == nullptr || arc.output_pin == nullptr
          || inst->get_pins().size() != 2U || arc.input_pin->get_inst() != inst || arc.output_pin->get_inst() != inst
          || arc.input_pin->get_type() != PinType::kIn || arc.output_pin->get_type() != PinType::kOut || design.findInst(inst->get_name()) != inst
          || design.findPin(Design::getPinFullName(arc.input_pin)) != arc.input_pin || design.findPin(Design::getPinFullName(arc.output_pin)) != arc.output_pin)
        return {.failure_reason = "clock_cell_generated_binding_invalid"};
      const auto [found, inserted] = bindings.emplace(inst->get_name(), CellBinding{inst, arc.input_pin, arc.output_pin});
      if (!inserted && (found->second.inst != inst || found->second.input != arc.input_pin || found->second.output != arc.output_pin))
        return {.failure_reason = "clock_cell_generated_binding_ambiguous:" + inst->get_name()};
    }
  }
  return {.valid = true, .failure_reason = {}};
}

auto OffsetMatches(const Point<int>& origin, const Point<int>& offset, const Point<int>& actual) -> bool
{
  return static_cast<std::int64_t>(origin.get_x()) + offset.get_x() == actual.get_x()
         && static_cast<std::int64_t>(origin.get_y()) + offset.get_y() == actual.get_y();
}

auto PinsMatch(const CellBinding& binding, const ClockCellGeometry& geometry, const Point<int>& origin) -> bool
{
  return OffsetMatches(origin, geometry.input_offset_dbu, binding.input->get_location())
         && OffsetMatches(origin, geometry.output_offset_dbu, binding.output->get_location());
}

auto BindingUnchanged(const Design& design, const ClockCellPlacementUpdate& update) -> bool
{
  return update.inst != nullptr && update.input != nullptr && update.output != nullptr && design.findInst(update.inst_name) == update.inst
         && design.findPin(update.inst_name + "/" + update.input_name) == update.input
         && design.findPin(update.inst_name + "/" + update.output_name) == update.output && update.inst->get_cell_master() == update.cell_master
         && update.input->get_inst() == update.inst && update.output->get_inst() == update.inst && update.inst->get_location() == update.original_origin
         && update.input->get_location() == update.original_input && update.output->get_location() == update.original_output
         && update.inst->get_orientation() == update.original_orientation
         && (update.inst->get_pin_geometry() == InstPinGeometry::kMaster) == update.original_master_geometry;
}
}  // namespace

auto PlanClockCellPlacements(const Design& design, const Wrapper& wrapper, const std::vector<ClockCellPlacementTarget>& targets) -> ClockCellPlacementPlan
{
  if (targets.empty())
    return {.success = true, .failure_reason = {}, .updates = {}};
  std::unordered_set<std::string> requested;
  for (const auto& target : targets)
    if (target.inst_name.empty() || !requested.insert(target.inst_name).second)
      return Failure("clock_cell_target_identity_invalid");
  CellBindings bindings;
  const auto collected = CollectGeneratedBindings(design, bindings);
  if (!collected.valid)
    return Failure(collected.failure_reason);
  for (const auto& target : targets)
    if (!bindings.contains(target.inst_name))
      return Failure("clock_cell_target_not_generated:" + target.inst_name);
  auto environment = wrapper.queryClockPlacementEnvironment();
  if (!environment.has_value())
    return Failure("clock_cell_placement_environment_unavailable");
  const auto& source_edits = design.preexisting_clock_edits();
  std::erase_if(environment->placed_instances, [&](const auto& instance) -> bool {
    return source_edits.absorbed_insts.contains(instance.name) || source_edits.inst_edits.contains(instance.name);
  });
  for (const auto& [name, edit] : source_edits.inst_edits) {
    const auto* inst = design.findInst(name);
    const auto geometry = wrapper.queryCellMasterGeometry(edit.new_master);
    const auto oriented = geometry && edit.new_orientation ? geometry->oriented(*edit.new_orientation) : std::nullopt;
    if (inst == nullptr || !oriented || inst->get_cell_master() != edit.new_master || inst->get_location() != edit.new_location
        || inst->get_orientation() != edit.new_orientation) {
      return Failure("clock_cell_preexisting_edit_geometry_invalid:" + name);
    }
    const auto origin = edit.new_location;
    environment->placed_instances.push_back(
        {.name = name,
         .cell_master = edit.new_master,
         .origin = origin,
         .orientation = *edit.new_orientation,
         .bounds = {origin.get_x(), origin.get_y(), origin.get_x() + oriented->footprint.width_dbu, origin.get_y() + oriented->footprint.height_dbu}});
  }
  std::unordered_set<std::string> originals;
  originals.reserve(environment->input_instance_names.size());
  for (const auto& name : environment->input_instance_names)
    if (!originals.insert(name).second)
      return Failure("clock_cell_input_identity_ambiguous:" + name);
  using GeometryKey = std::tuple<std::string, std::string, std::string>;
  std::map<GeometryKey, ClockCellGeometry> geometry_cache;
  const auto geometry_for = [&](const CellBinding& binding) -> const ClockCellGeometry* {
    const GeometryKey key{binding.inst->get_cell_master(), binding.input->get_name(), binding.output->get_name()};
    const auto found = geometry_cache.find(key);
    if (found != geometry_cache.end())
      return &found->second;
    const auto geometry = wrapper.queryClockBufferGeometry(std::get<0>(key), std::get<1>(key), std::get<2>(key));
    if (!geometry.has_value())
      return nullptr;
    return &geometry_cache.emplace(key, *geometry).first->second;
  };
  for (const auto& [name, binding] : bindings) {
    if (originals.contains(name))
      return Failure("clock_cell_input_object_collision:" + name);
    if (requested.contains(name))
      continue;
    const auto* geometry = geometry_for(binding);
    const auto facing = binding.inst->get_orientation();
    if (geometry == nullptr || !facing.has_value() || binding.inst->get_pin_geometry() != InstPinGeometry::kMaster)
      return Failure("clock_cell_obstacle_pose_unavailable:" + name);
    const auto oriented = OrientClockCellGeometry(*geometry, *facing);
    const auto origin = binding.inst->get_location();
    if (!oriented.has_value() || !ClockCellFitsCore(*oriented, environment->core, origin) || !PinsMatch(binding, *oriented, origin))
      return Failure("clock_cell_obstacle_geometry_invalid:" + name);
    environment->placed_instances.push_back(
        {.name = name,
         .cell_master = binding.inst->get_cell_master(),
         .origin = origin,
         .orientation = *facing,
         .bounds = Rect<int>(origin.get_x(), origin.get_y(), origin.get_x() + oriented->width_dbu, origin.get_y() + oriented->height_dbu)});
  }
  LocalLegalization::CellProblem problem{.environment = std::move(*environment), .cells = {}, .prepared_environment = {}, .additional_reserved_rects = {}};
  ClockCellPlacementPlan plan;
  for (const auto& target : targets) {
    const auto& binding = bindings.at(target.inst_name);
    if (!target.required_pose.has_value()) {
      const auto authority = JudgeInstEdit(*binding.inst, InstEditAction::kMove, {});
      if (!authority.allowed)
        return Failure("clock_cell_move_forbidden:" + target.inst_name + ":" + ToString(authority.reason));
    }
    const auto* geometry = geometry_for(binding);
    if (geometry == nullptr)
      return Failure("clock_cell_master_geometry_unavailable:" + target.inst_name);
    problem.cells.push_back({.name = target.inst_name,
                             .desired_output = target.desired_output.value_or(binding.output->get_location()),
                             .geometry = *geometry,
                             .required_pose = target.required_pose,
                             .required_orientation = target.required_orientation});
    plan.updates.push_back({.inst = binding.inst,
                            .input = binding.input,
                            .output = binding.output,
                            .inst_name = target.inst_name,
                            .cell_master = binding.inst->get_cell_master(),
                            .input_name = binding.input->get_name(),
                            .output_name = binding.output->get_name(),
                            .original_origin = binding.inst->get_location(),
                            .original_input = binding.input->get_location(),
                            .original_output = binding.output->get_location(),
                            .original_orientation = binding.inst->get_orientation(),
                            .original_master_geometry = binding.inst->get_pin_geometry() == InstPinGeometry::kMaster,
                            .placement = {}});
  }
  const auto output = LocalLegalization::planCellAnchors(problem);
  if (!output.success)
    return Failure(output.failure_reason);
  if (output.placements.size() != plan.updates.size())
    return Failure("clock_cell_placement_incomplete");
  for (std::size_t i = 0U; i < plan.updates.size(); ++i)
    plan.updates[i].placement = output.placements[i];
  plan.success = true;
  return plan;
}

auto ApplyClockCellPlacementPlan(Design& design, const ClockCellPlacementPlan& plan) -> ClockCellPlacementStatus
{
  if (!plan.success)
    return {.failure_reason = plan.failure_reason};
  CellBindings bindings;
  auto collected = CollectGeneratedBindings(design, bindings);
  if (!collected.valid)
    return collected;
  for (const auto& update : plan.updates) {
    const auto found = bindings.find(update.inst_name);
    if (!BindingUnchanged(design, update) || found == bindings.end() || found->second.inst != update.inst || found->second.input != update.input
        || found->second.output != update.output)
      return {.failure_reason = "clock_cell_plan_binding_changed:" + update.inst_name};
    const auto authority = JudgeInstEdit(*update.inst, InstEditAction::kMove, {});
    if (!authority.allowed)
      return {.failure_reason = "clock_cell_move_forbidden:" + update.inst_name + ":" + ToString(authority.reason)};
  }
  for (const auto& update : plan.updates) {
    const auto& origin = update.placement.origin;
    const auto& geometry = update.placement.geometry;
    update.inst->set_master_pin_geometry(update.placement.orientation);
    update.inst->set_location(origin);
    update.input->set_location({origin.get_x() + geometry.input_offset_dbu.get_x(), origin.get_y() + geometry.input_offset_dbu.get_y()});
    update.output->set_location({origin.get_x() + geometry.output_offset_dbu.get_x(), origin.get_y() + geometry.output_offset_dbu.get_y()});
  }
  return {.valid = true, .failure_reason = {}};
}

auto ValidateClockCellPlacements(const Design& design, const Wrapper& wrapper, const std::vector<std::string>& inst_names) -> ClockCellPlacementStatus
{
  if (inst_names.empty())
    return {.valid = true, .failure_reason = {}};
  auto environment = wrapper.queryClockPlacementEnvironment();
  if (!environment.has_value())
    return {.failure_reason = "clock_cell_placement_environment_unavailable"};
  CellBindings bindings;
  auto collected = CollectGeneratedBindings(design, bindings);
  if (!collected.valid)
    return collected;
  LocalLegalization::CellProblem problem{.environment = std::move(*environment), .cells = {}, .prepared_environment = {}, .additional_reserved_rects = {}};
  problem.cells.reserve(inst_names.size());
  for (const auto& name : inst_names) {
    if (std::ranges::find(problem.environment.input_instance_names, name) != problem.environment.input_instance_names.end())
      return {.failure_reason = "clock_cell_input_object_collision:" + name};
    const auto* inst = design.findInst(name);
    const auto found = bindings.find(name);
    if (inst == nullptr || found == bindings.end() || inst->get_pin_geometry() != InstPinGeometry::kMaster || !inst->get_orientation().has_value())
      return {.failure_reason = "clock_cell_target_pose_unavailable:" + name};
    const auto& binding = found->second;
    const auto geometry = wrapper.queryClockBufferGeometry(inst->get_cell_master(), binding.input->get_name(), binding.output->get_name());
    if (!geometry.has_value())
      return {.failure_reason = "clock_cell_master_geometry_unavailable:" + name};
    // A master edit need not be globally legal at its provisional CTS origin.
    // Check its exact footprint against input hard obstacles. Other generated
    // cells and ordinary placed core cells are resolved by external legalization.
    problem.cells.push_back({.name = name,
                             .desired_output = binding.output->get_location(),
                             .geometry = *geometry,
                             .required_pose = LocalLegalization::CellPose(inst->get_location(), inst->get_orientation())});
  }
  const auto placement = LocalLegalization::checkCellAnchors(problem);
  if (!placement.success)
    return {.failure_reason = placement.failure_reason};
  if (placement.placements.size() != inst_names.size())
    return {.failure_reason = "clock_cell_placement_incomplete"};
  for (std::size_t i = 0U; i < inst_names.size(); ++i)
    if (!PinsMatch(bindings.at(inst_names[i]), placement.placements[i].geometry, placement.placements[i].origin))
      return {.failure_reason = "clock_cell_pin_geometry_mismatch:" + inst_names[i]};
  return {.valid = true, .failure_reason = {}};
}
}  // namespace icts

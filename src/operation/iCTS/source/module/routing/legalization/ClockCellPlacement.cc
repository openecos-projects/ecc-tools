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

#include <omp.h>

#include <algorithm>
#include <boost/geometry.hpp>
#include <boost/geometry/index/rtree.hpp>
#include <boost/unordered/unordered_flat_set.hpp>
#include <cstdint>
#include <exception>
#include <limits>
#include <map>
#include <optional>
#include <ranges>
#include <string>
#include <string_view>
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
using InputInstanceNames = boost::unordered_flat_set<std::string_view>;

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

struct ClockPlacementCache::PlacementIndex
{
  using IndexPoint = boost::geometry::model::point<int, 2U, boost::geometry::cs::cartesian>;
  using Box = boost::geometry::model::box<IndexPoint>;
  using Entry = std::pair<Box, const PlacementInstance*>;
  boost::geometry::index::rtree<Entry, boost::geometry::index::quadratic<16U>> boxes;

  static auto box(const Rect<int>& rect) -> Box { return {{rect.get_min_x(), rect.get_min_y()}, {rect.get_max_x(), rect.get_max_y()}}; }

  explicit PlacementIndex(std::span<const PlacementInstance> instances)
  {
    auto entries = instances | std::views::transform([](const auto& inst) { return Entry{box(inst.bounds), &inst}; });
    boxes = decltype(boxes)(entries.begin(), entries.end());
  }
};

auto ClockPlacementCache::environment(const Wrapper& wrapper) -> std::shared_ptr<const CellPlacementEnvironment>
{
  if (!_environment) {
    if (auto environment = wrapper.queryClockPlacementEnvironment()) {
      _environment = std::make_shared<const CellPlacementEnvironment>(std::move(*environment));
    }
  }
  return _environment;
}

auto ClockPlacementCache::spatialEnvironment(const Wrapper& wrapper) -> std::shared_ptr<const CellPlacementEnvironment>
{
  if (_environment) {
    return _environment;
  }
  if (!_spatial_environment) {
    if (auto environment = wrapper.queryClockPlacementEnvironment(true)) {
      _spatial_environment = std::make_shared<const CellPlacementEnvironment>(std::move(*environment));
    }
  }
  return _spatial_environment;
}

auto ClockPlacementCache::prepared(const Wrapper& wrapper) -> std::shared_ptr<const LocalLegalization::PreparedCellEnvironment>
{
  if (!_prepared) {
    if (const auto input = spatialEnvironment(wrapper)) {
      _prepared = LocalLegalization::prepareCellEnvironment(*input);
    }
  }
  return _prepared;
}

auto ClockPlacementCache::unoccupied(const Wrapper& wrapper) -> std::shared_ptr<const LocalLegalization::PreparedCellEnvironment>
{
  if (!_unoccupied) {
    if (const auto input = environment(wrapper)) {
      _unoccupied = LocalLegalization::prepareCellEnvironment({.core = input->core, .rows = input->rows, .blockages = input->blockages});
    }
  }
  return _unoccupied;
}

auto ClockPlacementCache::nearby(const Wrapper& wrapper, const Rect<int>& bounds) -> std::vector<const PlacementInstance*>
{
  if (!_index) {
    if (const auto input = environment(wrapper)) {
      _index = std::make_shared<PlacementIndex>(input->placed_instances);
    }
  }
  std::vector<const PlacementInstance*> result;
  if (_index) {
    auto item = _index->boxes.qbegin(boost::geometry::index::intersects(PlacementIndex::box(bounds)));
    const auto end = _index->boxes.qend();
    for (; item != end; ++item) {
      result.push_back(item->second);
    }
  }
  return result;
}

struct ClockPlacementCache::GeneratedPlacement
{
  const Design* design = nullptr;
  std::vector<PlacementInstance> instances;
  std::optional<PlacementIndex> index;
  ClockCellPlacementStatus status;
};

auto ClockPlacementCache::nearbyGenerated(const Design& design, const Wrapper& wrapper, std::span<const Rect<int>> bounds,
                                          std::vector<const PlacementInstance*>& overlaps) -> ClockCellPlacementStatus
{
  if (!_generated || _generated->design != &design) {
    auto generated = std::make_shared<GeneratedPlacement>();
    generated->design = &design;
    CellBindings bindings;
    generated->status = CollectGeneratedBindings(design, bindings);
    if (generated->status.valid) {
      generated->instances.reserve(bindings.size());
      for (const auto& [name, binding] : bindings) {
        const auto geometry = wrapper.queryClockBufferGeometry(binding.inst->get_cell_master(), binding.input->get_name(), binding.output->get_name());
        const auto orientation = binding.inst->get_orientation();
        const auto shape = geometry && orientation ? OrientClockCellGeometry(*geometry, *orientation) : std::nullopt;
        const auto origin = binding.inst->get_location();
        if (!shape || !PinsMatch(binding, *shape, origin)) {
          generated->status = {.failure_reason = "clock_gate_neighbor_geometry_unavailable:" + name};
          break;
        }
        generated->instances.push_back({.name = name,
                                        .cell_master = binding.inst->get_cell_master(),
                                        .origin = origin,
                                        .orientation = *orientation,
                                        .bounds = {origin.get_x(), origin.get_y(), origin.get_x() + shape->width_dbu, origin.get_y() + shape->height_dbu}});
      }
    }
    if (generated->status.valid) {
      generated->index.emplace(generated->instances);
    }
    _generated = std::move(generated);
  }
  if (!_generated->status.valid) {
    return _generated->status;
  }
  for (const auto& target : bounds) {
    auto item = _generated->index->boxes.qbegin(boost::geometry::index::intersects(PlacementIndex::box(target)));
    const auto end = _generated->index->boxes.qend();
    for (; item != end; ++item) {
      const auto overlap = target.intersect(item->second->bounds);
      if (overlap && overlap->get_min_x() < overlap->get_max_x() && overlap->get_min_y() < overlap->get_max_y()) {
        overlaps.push_back(item->second);
      }
    }
  }
  std::ranges::sort(overlaps, {}, [](const auto* inst) -> const std::string& { return inst->name; });
  const auto duplicate = std::ranges::unique(overlaps);
  overlaps.erase(duplicate.begin(), duplicate.end());
  return {.valid = true, .failure_reason = {}};
}

auto ClockPlacementCache::release() -> void
{
  _prepared.reset();
  releaseInputInstances();
}

auto ClockPlacementCache::releaseInputInstances() -> void
{
  _index.reset();
  _generated.reset();
  _unoccupied.reset();
  _spatial_environment.reset();
  _environment.reset();
}

auto PlanClockCellPlacements(const Design& design, const Wrapper& wrapper, const std::vector<ClockCellPlacementTarget>& targets, bool reserve_placed_occupancy,
                             ClockPlacementCache* cache) -> ClockCellPlacementPlan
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
  const auto& source_edits = design.preexisting_clock_edits();
  const bool can_use_prepared = cache != nullptr && !reserve_placed_occupancy && targets.size() == bindings.size() && source_edits.absorbed_insts.empty()
                                && source_edits.inst_edits.empty();
  const auto spatial = can_use_prepared ? cache->spatialEnvironment(wrapper) : nullptr;
  const auto cached = !spatial && cache != nullptr ? cache->environment(wrapper) : nullptr;
  const bool use_prepared = spatial != nullptr;
  auto environment
      = use_prepared ? std::optional<CellPlacementEnvironment>{std::in_place} : (cached ? std::optional{*cached} : wrapper.queryClockPlacementEnvironment());
  if (!environment.has_value())
    return Failure("clock_cell_placement_environment_unavailable");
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
  InputInstanceNames originals;
  const auto& input_names = use_prepared ? spatial->input_instance_names : environment->input_instance_names;
  originals.reserve(input_names.size());
  for (const auto& name : input_names)
    if (!originals.insert(name).second)
      return Failure("clock_cell_input_identity_ambiguous:" + name);
  if (reserve_placed_occupancy) {
    for (auto& occupant : environment->placed_instances) {
      occupant.hard_obstacle = true;
    }
  }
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
         .bounds = Rect<int>(origin.get_x(), origin.get_y(), origin.get_x() + oriented->width_dbu, origin.get_y() + oriented->height_dbu),
         .hard_obstacle = reserve_placed_occupancy});
  }
  LocalLegalization::CellProblem problem{.environment = std::move(*environment),
                                         .cells = {},
                                         .prepared_environment = use_prepared ? cache->prepared(wrapper) : nullptr,
                                         .additional_reserved_rects = {}};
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

auto ValidateClockGateResizePlacements(const Design& design, const Wrapper& wrapper, const std::vector<PreexistingInstEdit>& edits,
                                       std::vector<std::string>* overlapping_buffers, ClockPlacementCache* cache) -> ClockCellPlacementStatus
{
  if (overlapping_buffers != nullptr) {
    overlapping_buffers->clear();
  }
  const auto cached = cache == nullptr ? nullptr : cache->environment(wrapper);
  if (edits.empty()) {
    return {.failure_reason = "clock_gate_placement_environment_unavailable"};
  }
  const bool local_occupancy = cached && std::ranges::none_of(cached->blockages, [](const auto& blockage) { return blockage.max_density.has_value(); });
  auto environment
      = local_occupancy ? std::optional<CellPlacementEnvironment>{std::in_place} : (cached ? std::optional{*cached} : wrapper.queryClockPlacementEnvironment());
  if (!environment) {
    return {.failure_reason = "clock_gate_placement_environment_unavailable"};
  }
  const auto& fences = local_occupancy ? cached->fence_regions : environment->fence_regions;
  const auto& existing = design.preexisting_clock_edits();
  const auto is_target = [&](const auto& name) -> bool { return std::ranges::find(edits, name, &PreexistingInstEdit::inst_name) != edits.end(); };
  const auto unchanged_occupant
      = [&](const auto& name) { return !is_target(name) && !existing.absorbed_insts.contains(name) && !existing.inst_edits.contains(name); };
  std::erase_if(environment->placed_instances, [&](const auto& inst) { return !unchanged_occupant(inst.name); });
  for (auto& occupant : environment->placed_instances) {
    occupant.hard_obstacle = true;
  }
  const auto reserve
      = [&](const std::string& name, const std::string& master, const Point<int>& origin, const ClockCellGeometry& shape, CellOrientation orientation) -> void {
    environment->placed_instances.push_back({.name = name,
                                             .cell_master = master,
                                             .origin = origin,
                                             .orientation = orientation,
                                             .bounds = {origin.get_x(), origin.get_y(), origin.get_x() + shape.width_dbu, origin.get_y() + shape.height_dbu},
                                             .hard_obstacle = true});
  };
  for (const auto& [name, edit] : existing.inst_edits) {
    if (is_target(name)) {
      continue;
    }
    const auto geometry = wrapper.queryCellMasterGeometry(edit.new_master);
    const auto oriented = geometry && edit.new_orientation ? geometry->oriented(*edit.new_orientation) : std::nullopt;
    if (!oriented) {
      return {.failure_reason = "clock_gate_neighbor_geometry_unavailable:" + name};
    }
    reserve(name, edit.new_master, edit.new_location, oriented->footprint, *edit.new_orientation);
  }
  std::vector<Rect<int>> target_bounds;
  for (const auto& edit : edits) {
    const auto geometry = wrapper.queryCellMasterGeometry(edit.new_master);
    const auto shape = geometry && edit.new_orientation ? geometry->oriented(*edit.new_orientation) : std::nullopt;
    if (!shape) {
      return {.failure_reason = "clock_gate_target_geometry_unavailable:" + edit.inst_name};
    }
    target_bounds.emplace_back(edit.new_location, edit.new_location + Point<int>{shape->footprint.width_dbu, shape->footprint.height_dbu});
  }
  if (local_occupancy) {
    std::vector<const PlacementInstance*> overlaps;
    if (auto status = cache->nearbyGenerated(design, wrapper, target_bounds, overlaps); !status.valid) {
      return status;
    }
    for (const auto* occupant : overlaps) {
      environment->placed_instances.push_back(*occupant);
      if (overlapping_buffers != nullptr) {
        overlapping_buffers->push_back(occupant->name);
      }
    }
  } else {
    CellBindings bindings;
    if (auto status = CollectGeneratedBindings(design, bindings); !status.valid) {
      return status;
    }
    for (const auto& [name, binding] : bindings) {
      const auto geometry = wrapper.queryClockBufferGeometry(binding.inst->get_cell_master(), binding.input->get_name(), binding.output->get_name());
      const auto orientation = binding.inst->get_orientation();
      const auto shape = geometry && orientation ? OrientClockCellGeometry(*geometry, *orientation) : std::nullopt;
      if (!shape || !PinsMatch(binding, *shape, binding.inst->get_location())) {
        return {.failure_reason = "clock_gate_neighbor_geometry_unavailable:" + name};
      }
      reserve(name, binding.inst->get_cell_master(), binding.inst->get_location(), *shape, *orientation);
      if (overlapping_buffers != nullptr) {
        const auto& bounds = environment->placed_instances.back().bounds;
        if (std::ranges::any_of(target_bounds, [&](const auto& target) -> bool {
              const auto overlap = target.intersect(bounds);
              return overlap && overlap->get_min_x() < overlap->get_max_x() && overlap->get_min_y() < overlap->get_max_y();
            })) {
          overlapping_buffers->push_back(name);
        }
      }
    }
  }
  if (overlapping_buffers != nullptr && !overlapping_buffers->empty()) {
    return {.failure_reason = "clock_gate_generated_overlap"};
  }

  // Each target's own fence is available to it. All other fences and all
  // already placed cells reserve physical space.
  for (std::size_t target = 0U; target < edits.size(); ++target) {
    const auto& edit = edits[target];
    const auto geometry = wrapper.queryCellMasterGeometry(edit.new_master);
    const auto shape = geometry && edit.new_orientation ? geometry->oriented(*edit.new_orientation) : std::nullopt;
    const auto fence = wrapper.queryInstFenceRects(edit.inst_name);
    if (!shape || !fence) {
      return {.failure_reason = "clock_gate_target_geometry_unavailable:" + edit.inst_name};
    }
    std::vector<Rect<int>> reserved;
    for (const auto& region : fences) {
      if (std::ranges::find(region.inst_names, edit.inst_name) == region.inst_names.end()) {
        reserved.insert(reserved.end(), region.rects.begin(), region.rects.end());
      }
    }
    LocalLegalization::CellProblem problem{
        .environment = {},
        .cells = {{.name = edit.inst_name,
                   .desired_output = edit.new_location,
                   .geometry = geometry->footprint,
                   .required_pose = LocalLegalization::CellPose(edit.new_location, edit.new_orientation),
                   .allowed_region_rects = *fence}},
        .prepared_environment = {},
        .additional_reserved_rects = {},
    };
    if (local_occupancy) {
      const auto& bounds = target_bounds[target];
      for (const auto* occupant : cache->nearby(wrapper, bounds)) {
        if (unchanged_occupant(occupant->name)) {
          reserved.push_back(occupant->bounds);
        }
      }
      for (const auto& occupant : environment->placed_instances) {
        if (occupant.bounds.intersect(bounds)) {
          reserved.push_back(occupant.bounds);
        }
      }
      problem.prepared_environment = cache->unoccupied(wrapper);
      problem.additional_reserved_rects = std::move(reserved);
    } else {
      problem.environment = *environment;
      problem.environment.reserved_rects = std::move(reserved);
    }
    const auto plan = LocalLegalization::planCellAnchors(problem);
    if (!plan.success) {
      return {.failure_reason = plan.failure_reason};
    }
    reserve(edit.inst_name, edit.new_master, edit.new_location, shape->footprint, *edit.new_orientation);
  }
  return {.valid = true, .failure_reason = {}};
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
  auto environment = wrapper.queryClockPlacementEnvironment(true);
  if (!environment.has_value())
    return {.failure_reason = "clock_cell_placement_environment_unavailable"};
  CellBindings bindings;
  auto collected = CollectGeneratedBindings(design, bindings);
  if (!collected.valid)
    return collected;
  LocalLegalization::CellProblem problem{.environment = std::move(*environment), .cells = {}, .prepared_environment = {}, .additional_reserved_rects = {}};
  InputInstanceNames originals;
  const auto& input_names = problem.environment.input_instance_names;
  originals.reserve(input_names.size());
  originals.insert(input_names.begin(), input_names.end());
  problem.cells.reserve(inst_names.size());
  for (const auto& name : inst_names) {
    if (originals.contains(name))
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
  const auto workers = static_cast<int>(Wrapper::queryParallelWorkerCount());
  if (workers > 1 && inst_names.size() >= 128U && std::ranges::is_sorted(inst_names) && std::ranges::adjacent_find(inst_names) == inst_names.end()) {
    problem.prepared_environment = LocalLegalization::prepareCellEnvironment(problem.environment);
    std::vector<LocalLegalization::CellOutput> outputs(workers);
    std::vector<std::exception_ptr> errors(workers);
#pragma omp parallel for schedule(static) num_threads(workers) if (!omp_in_parallel())
    for (int worker = 0; worker < workers; ++worker) {
      const auto begin = problem.cells.size() * worker / workers;
      const auto end = problem.cells.size() * (worker + 1) / workers;
      try {
        LocalLegalization::CellProblem batch{.environment = {},
                                             .cells = {problem.cells.begin() + begin, problem.cells.begin() + end},
                                             .prepared_environment = problem.prepared_environment,
                                             .additional_reserved_rects = {}};
        outputs[worker] = LocalLegalization::checkCellAnchors(batch);
      } catch (...) {
        errors[worker] = std::current_exception();
      }
    }
    for (const auto& error : errors) {
      if (error) {
        std::rethrow_exception(error);
      }
    }
    std::size_t checked = 0U;
    auto displacement = decltype(outputs.front().total_displacement){};
    bool valid = true;
    for (const auto& output : outputs) {
      if (!output.success || displacement > std::numeric_limits<decltype(displacement)>::max() - output.total_displacement) {
        valid = false;
        break;
      }
      displacement += output.total_displacement;
      for (const auto& pose : output.placements) {
        if (!PinsMatch(bindings.at(inst_names[checked++]), pose.geometry, pose.origin)) {
          valid = false;
        }
      }
    }
    if (valid && checked == inst_names.size()) {
      return {.valid = true, .failure_reason = {}};
    }
    // Retry through the whole-batch path to keep its diagnostic precedence.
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

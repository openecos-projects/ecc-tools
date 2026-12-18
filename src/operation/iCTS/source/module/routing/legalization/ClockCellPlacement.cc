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
#include "design/Net.hh"
#include "design/Pin.hh"
#include "io/Wrapper.hh"

namespace icts {
namespace {
constexpr int kGatePlacementRowSpan = 8;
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

auto ClockPlacementCache::preparedOccupied(const Wrapper& wrapper) -> std::shared_ptr<const LocalLegalization::PreparedCellEnvironment>
{
  if (!_prepared_occupied) {
    if (auto environment = wrapper.queryClockPlacementEnvironment(true)) {
      for (auto& cell : environment->footprints) {
        cell.hard_obstacle = true;
      }
      _prepared_occupied = LocalLegalization::prepareCellEnvironment(*environment);
    }
  }
  return _prepared_occupied;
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

auto ClockPlacementCache::releaseGenerated() -> void
{
  _generated.reset();
}

auto ClockPlacementCache::release() -> void
{
  _prepared_occupied.reset();
  releaseInputInstances();
}

auto ClockPlacementCache::releaseInputInstances() -> void
{
  _prepared.reset();
  _index.reset();
  _generated.reset();
  _unoccupied.reset();
  _spatial_environment.reset();
  _environment.reset();
}

// A trial owns both its input-cell edits and its replacement row index.
// Publishing just one would make the following optimization see stale holes.
struct ClockRowShiftPlan
{
  std::map<std::string, PreexistingInstEdit> moves;
  std::shared_ptr<const LocalLegalization::PreparedCellEnvironment> before;
  std::shared_ptr<const LocalLegalization::PreparedCellEnvironment> after;
};

namespace {
using Placement = LocalLegalization::CellPlacement;
using Request = LocalLegalization::CellRequest;

auto positiveOverlap(const Rect<int>& a, const Rect<int>& b) -> bool
{
  return a.get_min_x() < b.get_max_x() && b.get_min_x() < a.get_max_x() && a.get_min_y() < b.get_max_y() && b.get_min_y() < a.get_max_y();
}

struct RowSlots
{
  const Design& design;
  const Wrapper& wrapper;
  ClockPlacementCache& cache;
  const CellPlacementEnvironment& input;
  ClockRowShiftPlan& shifts;
  LocalLegalization::OccupiedRows occupied;
  std::map<int, std::vector<const PlacementRow*>> rows;
  std::map<std::string, std::optional<WrapperCellMasterGeometry>> geometry;
  std::size_t serial = 0;

  const LocalLegalization::OccupiedRows* generated = nullptr;
  std::span<const std::size_t> moving;
  std::map<std::string, Rect<int>> revised;

  RowSlots(const Design& d, const Wrapper& w, ClockPlacementCache& c, const CellPlacementEnvironment& e, ClockRowShiftPlan& plan)
      : design(d), wrapper(w), cache(c), input(e), shifts(plan)
  {
    for (const auto& row : input.rows) {
      if (row.count_y == 1)
        rows[row.origin.get_y()].push_back(&row);
    }
  }

  auto reserveEdits() -> bool
  {
    for (const auto& [name, edit] : design.preexisting_clock_edits().inst_edits) {
      auto [g, added] = geometry.try_emplace(edit.new_master);
      if (added)
        g->second = wrapper.queryCellMasterGeometry(edit.new_master);
      const auto body = g->second && edit.new_orientation ? OrientClockCellGeometry(g->second->footprint, *edit.new_orientation) : std::nullopt;
      if (!body)
        return false;
      occupied.insert(serial++, {edit.new_location, *edit.new_orientation, *body});
      revised.emplace(name, Rect<int>{edit.new_location, edit.new_location + Point<int>{body->width_dbu, body->height_dbu}});
    }
    return true;
  }

  auto updatedRows() const -> std::shared_ptr<const LocalLegalization::PreparedCellEnvironment>
  {
    CellPlacementEnvironment adjusted{.core = input.core, .rows = input.rows, .blockages = input.blockages};
    adjusted.footprints.reserve(input.placed_instances.size());
    for (const auto& cell : input.placed_instances) {
      if (design.preexisting_clock_edits().absorbed_insts.contains(cell.name))
        continue;
      auto bounds = cell.bounds;
      if (const auto it = shifts.moves.find(cell.name); it != shifts.moves.end()) {
        const auto change = it->second.new_location - cell.origin;
        bounds = {bounds.get_lower_left() + change, bounds.get_upper_right() + change};
      } else if (const auto old = revised.find(cell.name); old != revised.end()) {
        bounds = old->second;
      }
      adjusted.footprints.push_back({bounds, true});
    }
    return LocalLegalization::prepareCellEnvironment(adjusted);
  }

  auto conflicts(const Placement& pose) const -> bool { return occupied.overlaps(pose) || (generated && generated->overlaps(pose, moving)); }

  auto movableName(const std::string& name) const -> bool
  {
    const auto& edits = design.preexisting_clock_edits();
    return !edits.inst_edits.contains(name) && !edits.absorbed_insts.contains(name) && !shifts.moves.contains(name) && design.findInst(name) == nullptr
           && !design.dont_touch_insts().contains(name) && !design.size_only_insts().contains(name);
  }

  struct Candidate
  {
    Placement inserted;
    std::vector<std::pair<PreexistingInstEdit, Placement>> changes;
    int64_t distance;
  };

  auto offer(const Request& request, const Placement& slot, const PlacementRow& row, int64_t limit) -> std::optional<Candidate>
  {
    const auto width = slot.geometry.width_dbu;
    const auto x = slot.origin.get_x();
    const auto y = slot.origin.get_y();
    const auto top = y + slot.geometry.height_dbu;
    // Bound the local chain even on an entirely packed row. Each site
    // needed by the insertion has one footprint in which to find slack.
    const auto span = int64_t{width} * (width / row.pitch_x_dbu);
    const Rect<int> window(std::max<int64_t>(input.core.get_min_x(), x - span), y, std::min<int64_t>(input.core.get_max_x(), x + width + span), top);
    LocalLegalization::RowReflowProblem reflow{.row = row, .cells = {}, .inserted_name = request.name, .inserted_bounds = {x, y, x + width, top}};
    std::vector<const PlacementInstance*> cells;
    std::vector<Rect<int>> obstacles;
    for (const auto* cell : cache.nearby(wrapper, window)) {
      const auto& box = cell->bounds;
      if (!positiveOverlap(box, window)) {
        continue;
      }
      if (box.get_min_y() != y || box.get_max_y() != top || cell->origin != box.get_lower_left() || box.get_min_x() < row.origin.get_x()
          || box.get_max_x() > int64_t{row.origin.get_x()} + int64_t{row.count_x} * row.pitch_x_dbu || (box.get_min_x() - row.origin.get_x()) % row.pitch_x_dbu
          || (box.get_max_x() - row.origin.get_x()) % row.pitch_x_dbu) {
        obstacles.push_back(box);
        continue;
      }
      cells.push_back(cell);
      reflow.cells.push_back({cell->name, box, !cell->hard_obstacle && movableName(cell->name)});
    }
    const auto result = LocalLegalization::reflowRow(reflow, LocalLegalization::RowInsertion::kNearestBounded);
    if (!result.success || !result.total_displacement) {
      return std::nullopt;
    }
    auto inserted = slot;
    inserted.origin = result.inserted_origin;
    const auto output = inserted.origin + slot.geometry.output_offset_dbu;
    const auto distance
        = std::abs(int64_t{output.get_x()} - request.desired_output.get_x()) + std::abs(int64_t{output.get_y()} - request.desired_output.get_y());
    const Rect<int> footprint(inserted.origin, inserted.origin + Point<int>{width, slot.geometry.height_dbu});
    const auto blocked = [&](const Rect<int>& box) {
      return box.get_min_x() < window.get_min_x() || box.get_max_x() > window.get_max_x()
             || std::ranges::any_of(obstacles, [&](const auto& b) { return positiveOverlap(box, b); })
             || std::ranges::any_of(input.blockages, [&](const auto& b) { return positiveOverlap(box, b.bounds); });
    };
    if (distance >= limit || conflicts(inserted) || blocked(footprint)) {
      return std::nullopt;
    }
    Candidate candidate{inserted, {}, distance};
    for (std::size_t i = 0; i < cells.size(); ++i) {
      const auto& cell = *cells[i];
      const auto next = result.original_origins[i];
      if (next == cell.origin) {
        continue;
      }
      const auto dx = int64_t{next.get_x()} - cell.origin.get_x();
      if (std::abs(dx) > width || next.get_y() != y) {
        return std::nullopt;
      }
      const auto right = cell.bounds.get_max_x() + dx;
      const Rect<int> box(next.get_x(), y, right, top);
      if (blocked(box)) {
        return std::nullopt;
      }
      auto [g, added] = geometry.try_emplace(cell.cell_master);
      if (added) {
        g->second = wrapper.queryCellMasterGeometry(cell.cell_master);
      }
      const auto body = g->second ? OrientClockCellGeometry(g->second->footprint, cell.orientation) : std::nullopt;
      // Preserve horizontal mirrors on the same row, never change the
      // power-rail facing or the orientation of an existing instance.
      const bool mirror = (row.orientation == CellOrientation::kN && cell.orientation == CellOrientation::kFN)
                          || (row.orientation == CellOrientation::kFS && cell.orientation == CellOrientation::kS);
      if (!body || body->site_name != row.site_name || body->width_dbu != right - next.get_x() || body->height_dbu != top - y
          || (cell.orientation != row.orientation && !mirror)) {
        return std::nullopt;
      }
      const Placement pose{next, cell.orientation, *body};
      if (conflicts(pose)) {
        return std::nullopt;
      }
      PreexistingInstEdit move{.inst_name = cell.name,
                               .original_master = cell.cell_master,
                               .new_master = cell.cell_master,
                               .original_location = cell.origin,
                               .new_location = next,
                               .original_orientation = cell.orientation,
                               .new_orientation = cell.orientation,
                               .placement_only = true,
                               .slot_width_dbu = width};
      if (!wrapper.captureClockResizePinBindings(move)
          || std::ranges::any_of(move.resize_pin_bindings, [&](const auto& pin) { return design.dont_touch_nets().contains(pin.second.net); })) {
        return std::nullopt;
      }
      candidate.changes.emplace_back(std::move(move), pose);
    }
    return candidate;
  }

  auto find(const Request& cell, int64_t free_distance) -> std::optional<Candidate>
  {
    const auto& shape = cell.geometry;
    const auto x = cell.desired_output.get_x();
    const auto y = cell.desired_output.get_y();
    const auto h = int64_t{shape.height_dbu};
    // Inspect only the anchor row and adjacent rows. No point farther
    // than the best vacancy can justify displacing a standard cell.
    std::optional<Candidate> best;
    for (auto row = rows.lower_bound(static_cast<int>(std::max<int64_t>(input.core.get_min_y(), y - 2 * h))); row != rows.end() && row->first <= y + h; ++row) {
      for (const auto* band : row->second) {
        if (band->site_name != shape.site_name || band->site_height_dbu != h || band->pitch_x_dbu <= 0 || band->pitch_x_dbu != band->site_width_dbu)
          continue;
        const auto facing = OrientClockCellGeometry(shape, band->orientation);
        if (!facing || facing->height_dbu != h || facing->width_dbu % band->pitch_x_dbu)
          continue;
        const auto origin_x = int64_t{x} - facing->output_offset_dbu.get_x();
        const auto origin_y = int64_t{y} - facing->output_offset_dbu.get_y();
        const auto pitch = band->pitch_x_dbu;
        const auto begin = int64_t{band->origin.get_x()};
        const auto count = int64_t{band->count_x} - facing->width_dbu / pitch;
        if (count < 0 || std::abs(origin_y - row->first) > h + h / 2)
          continue;
        const auto index = std::clamp<int64_t>((origin_x - begin + pitch / 2) / pitch, 0, count);
        const auto px = begin + index * pitch;
        const auto bound = std::abs(origin_y - row->first) + std::abs(origin_x - px);
        if (bound >= free_distance)
          continue;
        Placement slot{{static_cast<int>(px), row->first}, band->orientation, *facing};
        if (auto candidate = offer(cell, slot, *band, free_distance)) {
          free_distance = candidate->distance;
          best = std::move(candidate);
        }
      }
    }
    return best;
  }
};

auto supportsReflow(const CellPlacementEnvironment& input) -> bool
{
  return input.fence_regions.empty() && input.reserved_rects.empty()
         && std::ranges::none_of(input.blockages, [](const auto& b) { return b.max_density.has_value(); });
}

auto allocateRowSlots(const Design& design, const Wrapper& wrapper, ClockPlacementCache& cache, LocalLegalization::CellProblem& problem,
                      ClockCellPlacementPlan& plan) -> LocalLegalization::CellOutput
{
  const auto input = cache.environment(wrapper);
  if (!input || !supportsReflow(*input)) {
    return LocalLegalization::planCellAnchors(problem);
  }
  auto shifts = std::make_shared<ClockRowShiftPlan>();
  shifts->before = cache.preparedOccupied(wrapper);
  RowSlots slots{design, wrapper, cache, *input, *shifts};
  // Clock conditioning can remove input buffers or move a source mux.
  // Price the complete batch against its current footprint, and reserve
  // any relocated input during local reflow as well.
  const bool conditioned = !problem.prepared_environment;
  const auto& current = conditioned ? problem.environment : *input;
  if (conditioned) {
    problem.prepared_environment = LocalLegalization::prepareCellEnvironment(current);
    if (!slots.reserveEdits())
      return {.failure_reason = "clock_slot_obstacle_invalid", .placements = {}};
  }
  for (auto& cell : problem.cells) {
    const auto vacancy = slots.occupied.plan({.cells = {cell}, .prepared_environment = problem.prepared_environment, .additional_reserved_rects = {}});
    const auto distance = vacancy.success ? vacancy.total_displacement : std::numeric_limits<int64_t>::max();
    std::optional<Placement> pose;
    if (distance > cell.geometry.height_dbu) {
      if (auto best = slots.find(cell, distance)) {
        pose = best->inserted;
        for (auto& [move, placed] : best->changes) {
          slots.occupied.insert(slots.serial++, placed);
          shifts->moves.emplace(move.inst_name, std::move(move));
        }
      }
    }
    if (!pose) {
      if (!vacancy.success) {
        return vacancy;
      }
      pose = vacancy.placements.front();
    }
    slots.occupied.insert(slots.serial++, *pose);
    cell.required_pose.emplace(pose->origin, pose->orientation);
  }
  if (!shifts->moves.empty()) {
    shifts->after = slots.updatedRows();
    if (!shifts->after) {
      return {.failure_reason = "clock_slot_environment_invalid", .placements = {}};
    }
    problem.prepared_environment = shifts->after;
  }
  if (conditioned || !shifts->moves.empty()) {
    shifts->after = problem.prepared_environment;
    plan.shifts = std::move(shifts);
  }
  // Simultaneous validation includes every generated pose and the actual
  // final footprints of all displaced input cells.
  return LocalLegalization::planCellAnchors(problem);
}
}  // namespace

struct ClockRowRepair::State
{
  using Key = std::tuple<int, int, int, int>;
  static auto key(const Placement& p) -> Key { return {p.origin.get_x(), p.origin.get_y(), p.geometry.width_dbu, p.geometry.height_dbu}; }

  ClockPlacementCache cache;
  ClockRowShiftPlan shifts;
  std::optional<RowSlots> slots;
  std::map<Key, RowSlots::Candidate> proposals;
};

ClockRowRepair::ClockRowRepair(const Design& design, const Wrapper& wrapper, std::span<const Placement> foreign) : _state(std::make_unique<State>())
{
  const auto input = _state->cache.environment(wrapper);
  if (!input || !design.edit_constraints_resolved() || !supportsReflow(*input)) {
    return;
  }
  auto& slots = _state->slots.emplace(design, wrapper, _state->cache, *input, _state->shifts);
  if (!slots.reserveEdits()) {
    _state->slots.reset();
    return;
  }
  for (const auto& pose : foreign) {
    slots.occupied.insert(slots.serial++, pose);
  }
}

ClockRowRepair::~ClockRowRepair()
{
  if (_staged) {
    for (const auto& name : _names) {
      _staged->_preexisting_clock_edits.inst_edits.erase(name);
    }
  }
}

auto ClockRowRepair::plan(const LocalLegalization::OccupiedRows& occupied, LocalLegalization::CellProblem problem, std::span<const std::size_t> moving)
    -> LocalLegalization::CellOutput
{
  auto vacancy = occupied.plan(problem, moving);
  if (!_state->slots || !vacancy.success)
    return vacancy;
  auto& slots = *_state->slots;
  for (std::size_t i = 0; i < problem.cells.size(); ++i) {
    const auto& cell = problem.cells[i];
    auto& pose = vacancy.placements[i];
    const auto output = pose.origin + pose.geometry.output_offset_dbu;
    const auto distance = std::abs(int64_t{output.get_x()} - cell.desired_output.get_x()) + std::abs(int64_t{output.get_y()} - cell.desired_output.get_y());
    if (distance <= cell.geometry.height_dbu || cell.required_pose || cell.required_orientation || !cell.allowed_region_rects.empty())
      continue;
    slots.generated = &occupied;
    slots.moving = moving;
    auto alternative = slots.find(cell, distance);
    slots.generated = nullptr;
    slots.moving = {};
    if (alternative) {
      pose = alternative->inserted;
      vacancy.total_displacement += alternative->distance - distance;
      _state->proposals.insert_or_assign(State::key(pose), std::move(*alternative));
    }
  }
  return vacancy;
}

auto ClockRowRepair::stage(Design& design, std::span<const Placement> generated) -> bool
{
  if (!_state->slots || _state->proposals.empty())
    return true;
  auto& slots = *_state->slots;
  for (const auto& pose : generated) {
    slots.occupied.insert(slots.serial++, pose);
  }
  // Discard every unused offer. Simultaneous changes may not claim the
  // same input cell or collide with a later clock edit in the batch.
  for (const auto& pose : generated) {
    const auto it = _state->proposals.find(State::key(pose));
    if (it == _state->proposals.end())
      continue;
    for (auto& [move, placed] : it->second.changes) {
      if (slots.occupied.overlaps(placed) || !slots.movableName(move.inst_name))
        return false;
      slots.occupied.insert(slots.serial++, placed);
      slots.shifts.moves.emplace(move.inst_name, std::move(move));
    }
  }
  if (!slots.shifts.moves.empty()) {
    _after = slots.updatedRows();
    if (!_after)
      return false;
    auto& edits = design._preexisting_clock_edits.inst_edits;
    _staged = &design;
    for (auto& [name, move] : slots.shifts.moves) {
      if (edits.contains(name))
        return false;
      _names.push_back(name);
      edits.emplace(name, std::move(move));
    }
  }
  _state.reset();
  return true;
}

auto ClockRowRepair::commit(ClockPlacementCache& cache) -> void
{
  if (_after) {
    cache._prepared_occupied = std::move(_after);
    _staged = nullptr;
  }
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
  const bool can_use_prepared = cache != nullptr && targets.size() == bindings.size() && source_edits.absorbed_insts.empty() && source_edits.inst_edits.empty();
  const auto spatial = can_use_prepared ? cache->spatialEnvironment(wrapper) : nullptr;
  const auto cached = !spatial && cache != nullptr ? cache->environment(wrapper) : nullptr;
  const bool use_prepared = spatial != nullptr;
  // Only a partial repair has stationary generated neighbours. A complete
  // placement needs all free rows and cannot be restricted to a gate window.
  const bool local_occupancy = reserve_placed_occupancy && targets.size() < bindings.size() && cached
                               && std::ranges::none_of(cached->blockages, [](const auto& blockage) { return blockage.max_density.has_value(); });
  auto environment = use_prepared || local_occupancy ? std::optional<CellPlacementEnvironment>{std::in_place}
                                                     : (cached ? std::optional{*cached} : wrapper.queryClockPlacementEnvironment());
  if (!environment.has_value())
    return Failure("clock_cell_placement_environment_unavailable");
  if (local_occupancy) {
    environment->core = cached->core;
  }
  std::erase_if(environment->placed_instances, [&](const auto& instance) -> bool {
    return source_edits.absorbed_insts.contains(instance.name) || source_edits.inst_edits.contains(instance.name);
  });
  for (const auto& [name, edit] : source_edits.inst_edits) {
    const auto* inst = design.findInst(name);
    const auto geometry = wrapper.queryCellMasterGeometry(edit.new_master);
    const auto oriented = geometry && edit.new_orientation ? geometry->oriented(*edit.new_orientation) : std::nullopt;
    if (!oriented
        || (!edit.placement_only
            && (inst == nullptr || inst->get_cell_master() != edit.new_master || inst->get_location() != edit.new_location
                || inst->get_orientation() != edit.new_orientation))) {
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
  const auto& input_names = use_prepared ? spatial->input_instance_names : (local_occupancy ? cached->input_instance_names : environment->input_instance_names);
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
    if (local_occupancy || requested.contains(name))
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
  LocalLegalization::CellProblem problem{
      .environment = std::move(*environment),
      .cells = {},
      .prepared_environment = use_prepared ? (reserve_placed_occupancy ? cache->preparedOccupied(wrapper) : cache->prepared(wrapper)) : nullptr,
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
  const auto legalize = [&]() -> LocalLegalization::CellOutput {
    if (cache && targets.size() == bindings.size() && reserve_placed_occupancy && design.edit_constraints_resolved() && source_edits.gate_resizes.empty()
        && std::ranges::none_of(targets, [](const auto& t) { return t.required_pose || t.required_orientation || t.desired_output; })) {
      return allocateRowSlots(design, wrapper, *cache, problem, plan);
    }
    if (!local_occupancy) {
      return LocalLegalization::planCellAnchors(problem);
    }
    // Gate widening relocates only the intersecting generated cells. Price
    // their nearest free rows from the same occupancy index used for gates.
    const auto& core = problem.environment.core;
    problem.prepared_environment = cache->unoccupied(wrapper);
    LocalLegalization::CellOutput output;
    for (int span = 1; span <= kGatePlacementRowSpan; span *= 2) {
      std::vector<Rect<int>> windows;
      problem.additional_reserved_rects.clear();
      for (auto& cell : problem.cells) {
        const auto radius = std::max<std::int64_t>(cell.geometry.width_dbu, std::int64_t{span} * cell.geometry.height_dbu);
        const auto x = cell.desired_output.get_x();
        const auto y = cell.desired_output.get_y();
        const Rect<int> window(std::max<std::int64_t>(core.get_min_x(), x - radius), std::max<std::int64_t>(core.get_min_y(), y - radius),
                               std::min<std::int64_t>(core.get_max_x(), x + radius), std::min<std::int64_t>(core.get_max_y(), y + radius));
        windows.push_back(window);
        cell.allowed_region_rects = {window};
        for (const auto* occupant : cache->nearby(wrapper, window)) {
          if (!source_edits.absorbed_insts.contains(occupant->name) && !source_edits.inst_edits.contains(occupant->name)) {
            problem.additional_reserved_rects.push_back(occupant->bounds);
          }
        }
      }
      std::vector<const PlacementInstance*> generated;
      if (const auto status = cache->nearbyGenerated(design, wrapper, windows, generated); !status.valid) {
        output.failure_reason = status.failure_reason;
        return output;
      }
      for (const auto* occupant : generated) {
        if (!requested.contains(occupant->name)) {
          problem.additional_reserved_rects.push_back(occupant->bounds);
        }
      }
      for (const auto& occupant : problem.environment.placed_instances) {
        problem.additional_reserved_rects.push_back(occupant.bounds);
      }
      output = LocalLegalization::planCellAnchors(problem);
      if (output.success) {
        break;
      }
    }
    return output;
  };
  const auto output = legalize();
  if (local_occupancy) {
    cache->releaseGenerated();
  }
  if (!output.success)
    return Failure(output.failure_reason);
  if (output.placements.size() != plan.updates.size())
    return Failure("clock_cell_placement_incomplete");
  for (std::size_t i = 0U; i < plan.updates.size(); ++i)
    plan.updates[i].placement = output.placements[i];
  plan.success = true;
  return plan;
}

static auto gatePlacementFence(std::span<const PlacementFenceRegion> fences, const std::string& name) -> std::optional<std::span<const Rect<int>>>
{
  std::span<const Rect<int>> allowed;
  for (const auto& region : fences) {
    if (std::ranges::binary_search(region.inst_names, name)) {
      if (!allowed.empty() || region.rects.empty()) {
        return std::nullopt;
      }
      allowed = region.rects;
    }
  }
  return allowed;
}

static auto planClockGateResizeInWindow(const Design& design, const Wrapper& wrapper, std::span<const PreexistingInstEdit> targets, bool displace_neighbors,
                                        ClockPlacementCache& cache, int row_span) -> std::optional<std::vector<PreexistingInstEdit>>
{
  if (targets.empty() || !design.edit_constraints_resolved()) {
    return std::nullopt;
  }
  std::vector<PreexistingInstEdit> edits(targets.begin(), targets.end());
  const auto& existing = design.preexisting_clock_edits();
  const auto target_bounds = [&](const PreexistingInstEdit& edit) -> std::optional<Rect<int>> {
    const auto master = wrapper.queryCellMasterGeometry(edit.new_master);
    const auto shape = master && edit.new_orientation ? master->oriented(*edit.new_orientation) : std::nullopt;
    if (!shape) {
      return std::nullopt;
    }
    return Rect<int>(edit.new_location, edit.new_location + Point<int>{shape->footprint.width_dbu, shape->footprint.height_dbu});
  };
  const auto overlap = [](const Rect<int>& a, const Rect<int>& b) {
    return a.get_min_x() < b.get_max_x() && b.get_min_x() < a.get_max_x() && a.get_min_y() < b.get_max_y() && b.get_min_y() < a.get_max_y();
  };
  const auto environment = cache.environment(wrapper);
  if (!environment || std::ranges::any_of(environment->blockages, [](const auto& blockage) { return blockage.max_density.has_value(); })) {
    return std::nullopt;
  }
  const bool joint_displacement = displace_neighbors && targets.size() > 1U;
  std::vector<Rect<int>> windows;
  windows.reserve(targets.size());
  std::vector<Rect<int>> neighbor_windows;
  for (const auto& edit : targets) {
    const auto footprint = target_bounds(edit);
    if (!footprint) {
      return std::nullopt;
    }
    const auto width = static_cast<std::int64_t>(footprint->get_max_x()) - footprint->get_min_x();
    const auto height = static_cast<std::int64_t>(footprint->get_max_y()) - footprint->get_min_y();
    const auto radius = std::max(width, height * row_span);
    const auto& core = environment->core;
    const Rect<int> window(
        std::max<std::int64_t>(core.get_min_x(), footprint->get_min_x() - radius), std::max<std::int64_t>(core.get_min_y(), footprint->get_min_y() - radius),
        std::min<std::int64_t>(core.get_max_x(), footprint->get_max_x() + radius), std::min<std::int64_t>(core.get_max_y(), footprint->get_max_y() + radius));
    windows.push_back(window);
    if (!displace_neighbors) {
      continue;
    }
    for (const auto* occupant : cache.nearby(wrapper, *footprint)) {
      const auto& name = occupant->name;
      if (!overlap(occupant->bounds, *footprint) || std::ranges::find(edits, name, &PreexistingInstEdit::inst_name) != edits.end()
          || existing.absorbed_insts.contains(name) || existing.inst_edits.contains(name)) {
        continue;
      }
      if (occupant->hard_obstacle || occupant->origin.get_y() != edit.new_location.get_y() || occupant->bounds.get_max_y() != footprint->get_max_y()
          || design.findInst(name) != nullptr || design.dont_touch_insts().contains(name) || design.size_only_insts().contains(name)) {
        if (!joint_displacement) {
          return std::nullopt;
        }
        continue;
      }
      PreexistingInstEdit move{.inst_name = name,
                               .original_master = occupant->cell_master,
                               .new_master = occupant->cell_master,
                               .original_location = occupant->origin,
                               .new_location = occupant->origin,
                               .original_orientation = occupant->orientation,
                               .new_orientation = occupant->orientation,
                               .placement_only = true};
      if (!wrapper.captureClockResizePinBindings(move)
          || std::ranges::any_of(move.resize_pin_bindings, [&](const auto& pin) { return design.dont_touch_nets().contains(pin.second.net); })) {
        if (!joint_displacement) {
          return std::nullopt;
        }
        continue;
      }
      neighbor_windows.emplace_back(window.get_min_x(), footprint->get_min_y(), window.get_max_x(), footprint->get_max_y());
      edits.push_back(std::move(move));
    }
  }
  if (displace_neighbors && !joint_displacement && edits.size() == targets.size()) {
    return std::nullopt;
  }
  windows.insert(windows.end(), neighbor_windows.begin(), neighbor_windows.end());
  LocalLegalization::CellProblem problem{.prepared_environment = cache.unoccupied(wrapper)};
  const auto reserve = [&](const Rect<int>& bounds) { problem.additional_reserved_rects.push_back(bounds); };
  std::unordered_set<std::string> reserved;
  std::vector<const PlacementInstance*> generated;
  if (!cache.nearbyGenerated(design, wrapper, windows, generated).valid) {
    return std::nullopt;
  }
  for (const auto* occupant : generated) {
    reserve(occupant->bounds);
  }
  for (const auto& window : windows) {
    for (const auto* occupant : cache.nearby(wrapper, window)) {
      const auto& name = occupant->name;
      if (reserved.insert(name).second && !existing.absorbed_insts.contains(name) && !existing.inst_edits.contains(name)
          && std::ranges::find(edits, name, &PreexistingInstEdit::inst_name) == edits.end()) {
        reserve(occupant->bounds);
      }
    }
  }
  for (const auto& [name, edit] : existing.inst_edits) {
    const auto bounds = target_bounds(edit);
    if (!bounds) {
      return std::nullopt;
    }
    reserve(*bounds);
  }
  for (const auto& region : environment->fence_regions) {
    if (std::ranges::none_of(edits, [&](const auto& edit) { return std::ranges::find(region.inst_names, edit.inst_name) != region.inst_names.end(); })) {
      for (const auto& rect : region.rects) {
        reserve(rect);
      }
    }
  }
  for (std::size_t index = 0; index < edits.size(); ++index) {
    const auto& edit = edits[index];
    const auto geometry = wrapper.queryCellMasterGeometry(edit.new_master);
    const auto fence = gatePlacementFence(environment->fence_regions, edit.inst_name);
    if (!geometry || !fence) {
      return std::nullopt;
    }
    std::vector<Rect<int>> allowed;
    if (fence->empty()) {
      allowed.push_back(windows[index]);
    } else {
      for (const auto& rect : *fence) {
        if (overlap(rect, windows[index])) {
          allowed.push_back(*rect.intersect(windows[index]));
        }
      }
    }
    if (allowed.empty()) {
      return std::nullopt;
    }
    problem.cells.push_back({.name = edit.inst_name,
                             .desired_output = edit.original_location,
                             .geometry = geometry->footprint,
                             .required_pose = displace_neighbors && !joint_displacement && !edit.placement_only
                                                  ? std::optional{LocalLegalization::CellPose(edit.original_location, edit.original_orientation)}
                                                  : std::nullopt,
                             .required_orientation = edit.original_orientation,
                             .allowed_region_rects = std::move(allowed)});
  }
  if (displace_neighbors) {
    // Minimize the Abacus squared-displacement objective on the local row
    // lattice. Keeping the original order permits a prefix minimum over the
    // preceding cell's sites, including holes caused by fixed cells and fences.
    std::map<int, std::vector<std::size_t>> rows;
    for (std::size_t id = joint_displacement ? 0U : targets.size(); id < edits.size(); ++id) {
      rows[edits[id].original_location.get_y()].push_back(id);
    }
    std::vector<Rect<int>> obstacles = problem.additional_reserved_rects;
    if (!joint_displacement) {
      for (const auto& target : targets) {
        obstacles.push_back(*target_bounds(target));
      }
    }
    for (const auto& blockage : environment->blockages) {
      if (!blockage.soft) {
        obstacles.push_back(blockage.bounds);
      }
    }
    struct Site
    {
      int x;
      long double cost;
      std::size_t preceding;
    };
    const auto unavailable = std::numeric_limits<long double>::infinity();
    for (auto& [y, ids] : rows) {
      std::ranges::sort(ids, {}, [&](auto id) { return edits[id].original_location.get_x(); });
      std::vector<std::vector<Site>> sites(ids.size());
      std::vector<int> widths;
      for (std::size_t i = 0U; i < ids.size(); ++i) {
        const auto id = ids[i];
        const auto& request = problem.cells[id];
        const auto geometry = OrientClockCellGeometry(request.geometry, *edits[id].original_orientation);
        if (!geometry) {
          return std::nullopt;
        }
        widths.push_back(geometry->width_dbu);
        auto& candidates = sites[i];
        for (const auto& row : environment->rows) {
          const auto dy = static_cast<std::int64_t>(y) - row.origin.get_y();
          const bool same_row = dy == 0 || (dy > 0 && row.pitch_y_dbu > 0 && dy % row.pitch_y_dbu == 0 && dy / row.pitch_y_dbu < row.count_y);
          if (!same_row || row.site_name != geometry->site_name || row.orientation != edits[id].original_orientation
              || row.site_height_dbu < geometry->height_dbu) {
            continue;
          }
          const auto pitch = std::max(1, row.pitch_x_dbu);
          const auto origin = static_cast<std::int64_t>(row.origin.get_x());
          const auto last = origin + static_cast<std::int64_t>(row.count_x - 1) * pitch;
          for (const auto& region : request.allowed_region_rects) {
            if (y < region.get_min_y() || y + geometry->height_dbu > region.get_max_y()) {
              continue;
            }
            const auto low = std::max<std::int64_t>(origin, region.get_min_x());
            const auto high = std::min(last + row.site_width_dbu, static_cast<std::int64_t>(region.get_max_x())) - geometry->width_dbu;
            const auto offset = low - origin;
            for (auto x = origin + ((offset + pitch - 1) / pitch) * pitch; x <= std::min(high, last); x += pitch) {
              const Rect<int> box({static_cast<int>(x), y}, {static_cast<int>(x + geometry->width_dbu), y + geometry->height_dbu});
              if (std::ranges::none_of(obstacles, [&](const auto& obstacle) { return overlap(obstacle, box); })) {
                candidates.push_back({static_cast<int>(x), unavailable, 0U});
              }
            }
          }
        }
        std::ranges::sort(candidates, {}, &Site::x);
        const auto duplicates = std::ranges::unique(candidates, {}, &Site::x);
        candidates.erase(duplicates.begin(), duplicates.end());
        if (candidates.empty()) {
          return std::nullopt;
        }
        std::size_t previous = 0U;
        std::size_t best_index = 0U;
        long double best_cost = i == 0U ? 0.0 : unavailable;
        for (auto& site : candidates) {
          if (i > 0U) {
            const auto& preceding = sites[i - 1U];
            while (previous < preceding.size() && static_cast<std::int64_t>(preceding[previous].x) + widths[i - 1U] <= site.x) {
              if (preceding[previous].cost < best_cost) {
                best_cost = preceding[previous].cost;
                best_index = previous;
              }
              ++previous;
            }
          }
          const long double displacement = static_cast<long double>(site.x) - edits[id].original_location.get_x();
          site.cost = best_cost + displacement * displacement;
          site.preceding = best_index;
        }
      }
      const auto best = std::ranges::min_element(sites.back(), {}, &Site::cost);
      if (best->cost == unavailable) {
        return std::nullopt;
      }
      auto index = static_cast<std::size_t>(best - sites.back().begin());
      for (std::size_t i = ids.size(); i > 0U; --i) {
        const auto& site = sites[i - 1U][index];
        const auto id = ids[i - 1U];
        problem.cells[id].required_pose = LocalLegalization::CellPose({site.x, y}, edits[id].original_orientation);
        index = site.preceding;
      }
    }
  }
  const auto plan = LocalLegalization::planCellAnchors(problem);
  if (!plan.success) {
    return std::nullopt;
  }
  for (std::size_t index = 0U; index < edits.size(); ++index) {
    edits[index].new_location = plan.placements[index].origin;
    edits[index].new_orientation = plan.placements[index].orientation;
  }
  std::erase_if(edits, [](const auto& edit) { return edit.placement_only && edit.original_location == edit.new_location; });
  return edits;
}

auto PlanClockGateResizePlacement(const Design& design, const Wrapper& wrapper, std::span<const PreexistingInstEdit> targets, bool displace_neighbors,
                                  ClockPlacementCache& cache) -> std::optional<std::vector<PreexistingInstEdit>>
{
  // Expand by row heights while preserving each target's orientation and fence.
  for (int row_span = 1; row_span <= kGatePlacementRowSpan; row_span *= 2) {
    if (auto plan = planClockGateResizeInWindow(design, wrapper, targets, displace_neighbors, cache, row_span)) {
      return plan;
    }
  }
  return std::nullopt;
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
  InputInstanceNames targets;
  for (const auto& edit : edits) {
    if (!targets.insert(edit.inst_name).second)
      return {.failure_reason = "clock_gate_duplicate_target:" + edit.inst_name};
  }
  const auto is_target = [&](const auto& name) -> bool { return targets.contains(name); };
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

  LocalLegalization::OccupiedRows confirmed;
  // Each target's own fence is available to it. All other fences and all
  // already placed cells reserve physical space.
  for (std::size_t target = 0U; target < edits.size(); ++target) {
    const auto& edit = edits[target];
    const auto geometry = wrapper.queryCellMasterGeometry(edit.new_master);
    const auto shape = geometry && edit.new_orientation ? geometry->oriented(*edit.new_orientation) : std::nullopt;
    const auto fence = gatePlacementFence(fences, edit.inst_name);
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
                   .allowed_region_rects = {fence->begin(), fence->end()}}},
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
    auto plan = LocalLegalization::planCellAnchors(problem);
    if (!plan.success && edit.slot_width_dbu > 0 && edit.placement_only && edit.original_orientation == edit.new_orientation
        && edit.original_location.get_y() == edit.new_location.get_y()
        && (*edit.new_orientation == CellOrientation::kFN || *edit.new_orientation == CellOrientation::kS)) {
      // The master-specific mirror was verified by oriented() above.
      // Check its identical footprint against the base row facing, without
      // changing the input instance orientation or its actual pin offsets.
      problem.cells.front().required_pose->orientation = *edit.new_orientation == CellOrientation::kFN ? CellOrientation::kN : CellOrientation::kFS;
      plan = LocalLegalization::planCellAnchors(problem);
    }
    if (!plan.success) {
      return {.failure_reason = plan.failure_reason};
    }
    if (local_occupancy) {
      const LocalLegalization::CellPlacement pose{edit.new_location, *edit.new_orientation, shape->footprint};
      if (confirmed.overlaps(pose))
        return {.failure_reason = "clock_gate_target_overlap:" + edit.inst_name};
      confirmed.insert(target, pose);
    } else {
      reserve(edit.inst_name, edit.new_master, edit.new_location, shape->footprint, *edit.new_orientation);
    }
  }
  return {.valid = true, .failure_reason = {}};
}

auto ApplyClockCellPlacementPlan(Design& design, const ClockCellPlacementPlan& plan, ClockPlacementCache* cache) -> ClockCellPlacementStatus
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
  if (plan.shifts) {
    auto& edits = design._preexisting_clock_edits;
    if (cache == nullptr || cache->_prepared_occupied != plan.shifts->before || !edits.gate_resizes.empty() || !design.edit_constraints_resolved()) {
      return {.failure_reason = "clock_slot_stale_occupancy"};
    }
    for (const auto& [name, move] : plan.shifts->moves) {
      if (design.findInst(name) || edits.inst_edits.contains(name) || edits.absorbed_insts.contains(name) || design.dont_touch_insts().contains(name)
          || design.size_only_insts().contains(name)
          || std::ranges::any_of(move.resize_pin_bindings, [&](const auto& pin) { return design.dont_touch_nets().contains(pin.second.net); })) {
        return {.failure_reason = "clock_slot_edit_forbidden:" + name};
      }
    }
    edits.inst_edits.insert(plan.shifts->moves.begin(), plan.shifts->moves.end());
    cache->_prepared_occupied = plan.shifts->after;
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

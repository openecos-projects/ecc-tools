// SPDX-License-Identifier: MulanPSL-2.0
#include <algorithm>
#include <map>
#include <optional>
#include <ranges>
#include <string>
#include <vector>

#include "ClockPlacementCacheDetails.hh"
#include "design/Design.hh"
#include "io/Wrapper.hh"

namespace icts {
namespace {
auto positiveOverlap(const Rect<int>& a, const Rect<int>& b) -> bool
{
  return a.get_min_x() < b.get_max_x() && b.get_min_x() < a.get_max_x() && a.get_min_y() < b.get_max_y() && b.get_min_y() < a.get_max_y();
}
}  // namespace

auto ClockPlacementCache::checkOccupancy(const Design& design, const Wrapper& wrapper, std::vector<ClockCellPlacementTarget>* conflicts)
    -> ClockCellPlacementStatus
{
  releaseGenerated();
  std::vector<const PlacementInstance*> unused;
  if (auto status = nearbyGenerated(design, wrapper, {}, unused); !status.valid)
    return status;
  if (!environment(wrapper))
    return {.failure_reason = "clock_cell_placement_environment_unavailable"};
  const auto& edits = design.preexisting_clock_edits();
  PlacementIndex placed({});
  auto collision = [&](const Rect<int>& bounds) {
    for (const auto* other : nearby(wrapper, bounds)) {
      if (!edits.absorbed_insts.contains(other->name) && !edits.inst_edits.contains(other->name) && positiveOverlap(bounds, other->bounds))
        return true;
    }
    const auto box = PlacementIndex::box(bounds);
    for (auto it = placed.boxes.qbegin(boost::geometry::index::intersects(box)); it != placed.boxes.qend(); ++it)
      if (positiveOverlap(bounds, it->second->bounds))
        return true;
    return false;
  };
  std::vector<PlacementInstance> updated;
  updated.reserve(edits.inst_edits.size());
  for (const auto& [name, edit] : edits.inst_edits) {
    const auto cell = wrapper.queryCellMasterGeometry(edit.new_master);
    const auto geometry = cell && edit.new_orientation ? cell->oriented(*edit.new_orientation) : std::nullopt;
    if (!geometry)
      return {.failure_reason = "clock_cell_edit_geometry_unavailable:" + name};
    const auto& shape = geometry->footprint;
    auto& inst = updated.emplace_back();
    inst.bounds = {edit.new_location, edit.new_location + Point<int>{shape.width_dbu, shape.height_dbu}};
    if (collision(inst.bounds))
      return {.failure_reason = "clock_cell_edit_overlap:" + name};
    placed.boxes.insert({PlacementIndex::box(inst.bounds), &inst});
  }
  for (const auto& inst : _generated->instances) {
    if (collision(inst.bounds)) {
      if (!conflicts)
        return {.failure_reason = "clock_cell_generated_overlap:" + inst.name};
      conflicts->push_back({.inst_name = inst.name});
    } else {
      placed.boxes.insert({PlacementIndex::box(inst.bounds), &inst});
    }
  }
  return {.valid = true, .failure_reason = {}};
}

}  // namespace icts

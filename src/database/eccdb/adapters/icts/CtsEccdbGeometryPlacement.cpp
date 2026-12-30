// SPDX-License-Identifier: MulanPSL-2.0

#include "CtsEccdbAdapter.hh"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <exception>
#include <limits>
#include <optional>
#include <unordered_map>
#include <utility>
#include <vector>

#include "context/DatabaseContext.h"
#include "design/DesignStore.h"
#include "design/GeometryTransform.h"
#include "geometry/PhysicalDesignService.h"
#include "library/LibraryStore.h"

namespace eccdb::adapter::icts {
namespace {

auto readOrientation(DesignOrientation orientation) -> std::optional<::icts::CellOrientation>
{
  using O = ::icts::CellOrientation;
  switch (orientation) {
    case DesignOrientation::kN: return O::kN;
    case DesignOrientation::kS: return O::kS;
    case DesignOrientation::kFN: return O::kFN;
    case DesignOrientation::kFS: return O::kFS;
    case DesignOrientation::kE: return O::kE;
    case DesignOrientation::kW: return O::kW;
    case DesignOrientation::kFE: return O::kFE;
    case DesignOrientation::kFW: return O::kFW;
  }
  return std::nullopt;
}

auto copyRect(Rect rect) -> std::optional<::icts::Rect<int>>
{
  if (!rect.hasArea()) {
    return std::nullopt;
  }
  return ::icts::Rect<int>(rect.ll_x, rect.ll_y, rect.ur_x, rect.ur_y);
}

// Match the row storage's stable ID order. Unsorted registry views normally
// yield newest first, but deletion or reloading may change their order.
template <typename Id>
auto orderedIds(std::vector<Id> ids) -> std::vector<Id>
{
  const auto packed = [](Id id) { return id.packed(); };
  std::ranges::reverse(ids);
  if (!std::ranges::is_sorted(ids, {}, packed)) {
    std::ranges::sort(ids, {}, packed);
  }
  return ids;
}

auto collectFenceRegions(const DesignStore& design) -> std::optional<std::vector<::icts::PlacementFenceRegion>>
{
  const auto& constraints = design.constraintStorage();
  const auto& netlist = design.netlistStorage();
  std::vector<::icts::PlacementFenceRegion> result;
  std::unordered_map<uint64_t, std::size_t> by_region;
  // Even fences without any members reserve space. GUIDE and component
  // inline REGION bounds do not declare exclusive FENCE regions.
  for (const auto id : orderedIds(constraints.regions())) {
    const auto& region = constraints.region(id);
    if (region.type != DesignRegionType::kFence) {
      continue;
    }
    by_region.emplace(id.packed(), result.size());
    auto& entry = result.emplace_back();
    entry.region_name = region.name;
    for (const auto rect : region.rectangles) {
      const auto bounds = copyRect(rect);
      if (!bounds) {
        return std::nullopt;
      }
      entry.rects.push_back(*bounds);
    }
  }
  if (result.empty()) {
    return result;
  }
  for (const auto id : constraints.groups()) {
    const auto& group = constraints.group(id);
    if (!(group.flags & DesignGroupFlag::kHasRegion)) {
      continue;
    }
    if (const auto found = by_region.find(group.region.packed()); found != by_region.end()) {
      for (const auto member : group.instances) {
        result[found->second].inst_names.push_back(netlist.instance(member).name);
      }
    }
  }
  netlist.forEachInstance([&](auto, const DesignInstance& instance, auto) {
    if (!(instance.flags & DesignInstanceFlag::kHasRegion)) {
      return;
    }
    if (const auto found = by_region.find(instance.region.packed()); found != by_region.end()) {
      result[found->second].inst_names.push_back(instance.name);
    }
  });
  for (auto& fence : result) {
    auto& names = fence.inst_names;
    std::ranges::sort(names);
    names.erase(std::unique(names.begin(), names.end()), names.end());
  }
  return result;
}

auto validRowAxis(int origin, uint32_t count, int pitch, int size) -> bool
{
  return count > 0 && count <= std::numeric_limits<int>::max() && size > 0 && (count == 1 || pitch > 0)
         && int64_t{origin} + int64_t{count - 1} * pitch + size <= std::numeric_limits<int>::max();
}

auto readRows(const PhysicalDesignService& physical, ::icts::CellPlacementEnvironment& result) -> bool
{
  const auto& floorplan = physical.design().floorplanStorage();
  for (const auto id : floorplan.rows()) {
    const auto& row = floorplan.row(id);
    const auto& site = physical.site(row.site);
    if (site.site_class != LibrarySiteClass::kCore) {
      continue;
    }
    const auto orientation = readOrientation(row.orientation);
    if (!orientation || row.name.empty() || site.name.empty() || !validRowAxis(row.origin.x, row.repeat_count_x, row.step_x, site.width)
        || !validRowAxis(row.origin.y, row.repeat_count_y, row.step_y, site.height)) {
      return false;
    }
    result.rows.push_back({.name = row.name,
                           .site_name = site.name,
                           .origin = ::icts::Point<int>(row.origin.x, row.origin.y),
                           .count_x = static_cast<int>(row.repeat_count_x),
                           .count_y = static_cast<int>(row.repeat_count_y),
                           .pitch_x_dbu = row.step_x,
                           .pitch_y_dbu = row.step_y,
                           .site_width_dbu = site.width,
                           .site_height_dbu = site.height,
                           .orientation = *orientation});
  }
  return !result.rows.empty();
}

auto readInstances(const PhysicalDesignService& physical, bool footprints_only, ::icts::CellPlacementEnvironment& result) -> bool
{
  const auto instances = orderedIds(physical.design().netlistStorage().instances());
  result.input_instance_names.reserve(instances.size());
  if (footprints_only) {
    result.footprints.reserve(instances.size());
  } else {
    result.placed_instances.reserve(instances.size());
  }
  for (const auto id : instances) {
    const auto& instance = physical.instance(id);
    if (instance.name.empty()) {
      return false;
    }
    result.input_instance_names.push_back(instance.name);
    const auto status = instance.placement_status;
    if (status != DesignPlacementStatus::kPlaced && status != DesignPlacementStatus::kFixed && status != DesignPlacementStatus::kCover) {
      continue;
    }
    const auto& master = physical.master(instance.master);
    const auto orientation = readOrientation(instance.orientation);
    const auto bounds = copyRect(placedMasterBounds(instance.origin, instance.orientation, master.width, master.height));
    if (!orientation || !bounds) {
      return false;
    }
    const auto& halo = instance.halo;
    if ((instance.flags & DesignInstanceFlag::kHasHalo) && !(instance.flags & DesignInstanceFlag::kHaloSoft)
        && (halo.left > 0 || halo.bottom > 0 || halo.right > 0 || halo.top > 0)) {
      const auto min_x = int64_t{bounds->get_min_x()} - halo.left;
      const auto min_y = int64_t{bounds->get_min_y()} - halo.bottom;
      const auto max_x = int64_t{bounds->get_max_x()} + halo.right;
      const auto max_y = int64_t{bounds->get_max_y()} + halo.top;
      if (min_x < std::numeric_limits<int32_t>::min() || min_y < std::numeric_limits<int32_t>::min()
          || max_x > std::numeric_limits<int32_t>::max() || max_y > std::numeric_limits<int32_t>::max()) {
        return false;
      }
      result.blockages.push_back({.bounds = ::icts::Rect<int>(static_cast<int>(min_x), static_cast<int>(min_y), static_cast<int>(max_x), static_cast<int>(max_y)),
                                  .soft = false,
                                  .max_density = std::nullopt});
    }
    const bool core = master.type >= LibraryCellMasterType::kCore && master.type <= LibraryCellMasterType::kEndcapBottomRight;
    const bool hard_obstacle = status != DesignPlacementStatus::kPlaced || !core;
    if (footprints_only) {
      result.footprints.push_back({*bounds, hard_obstacle});
      continue;
    }
    result.placed_instances.push_back({.name = instance.name,
                                       .cell_master = master.name,
                                       .origin = ::icts::Point<int>(instance.origin.x, instance.origin.y),
                                       .orientation = *orientation,
                                       .bounds = *bounds,
                                       .hard_obstacle = hard_obstacle});
  }
  return true;
}

auto readBlockages(const DesignConstraintStorage& constraints, ::icts::CellPlacementEnvironment& result) -> bool
{
  for (const auto id : orderedIds(constraints.blockages())) {
    const auto& blockage = constraints.blockage(id);
    if (blockage.kind != DesignBlockageKind::kPlacement) {
      continue;
    }
    std::optional<double> density;
    if (blockage.flags & DesignBlockageFlag::kHasPartial) {
      if (!std::isfinite(blockage.partial) || blockage.partial < 0 || blockage.partial > 100) {
        return false;
      }
      density = blockage.partial;
    }
    const bool soft = (blockage.flags & DesignBlockageFlag::kSoft) != 0;
    for (const auto rect : blockage.geometry.rects) {
      const auto bounds = copyRect(rect);
      if (!bounds) {
        return false;
      }
      result.blockages.push_back({.bounds = *bounds, .soft = soft, .max_density = density});
    }
  }
  return true;
}

}  // namespace

auto CtsEccdbAdapter::queryInstOrientation(const std::string& name) const -> std::optional<::icts::CellOrientation>
{
  if (!isDesignReady() || name.empty()) {
    return std::nullopt;
  }
  try {
    // Pin-binding validation also calls this under the writeback guard.
    // Read the const store directly, without nesting a read freeze in that transaction.
    const auto& design = _context->design();
    const auto& netlist = design.netlistStorage();
    const auto id = netlist.findInstance(name);
    if (!id) {
      return std::nullopt;
    }
    const auto& instance = netlist.instance(id);
    // UNPLACED has no DEF orientation. The storage default N is not a placement fact.
    return instance.placement_status == DesignPlacementStatus::kUnplaced ? std::nullopt : readOrientation(instance.orientation);
  } catch (const std::exception&) {
    return std::nullopt;
  }
}

auto CtsEccdbAdapter::queryClockPlacementEnvironment(bool footprints_only) const -> std::optional<::icts::CellPlacementEnvironment>
{
  if (!isLayoutReady()) {
    return std::nullopt;
  }
  try {
    const auto guard = _context->freezeReads();
    const PhysicalDesignService physical(*_context);
    ::icts::CellPlacementEnvironment result;
    // DEF has no COREAREA clause. coreBounds() also derives the core from rows.
    const auto core = copyRect(physical.coreBounds());
    if (!core || !readRows(physical, result) || !readInstances(physical, footprints_only, result)
        || !readBlockages(physical.design().constraintStorage(), result)) {
      return std::nullopt;
    }
    result.core = *core;
    auto fences = collectFenceRegions(physical.design());
    if (!fences) {
      return std::nullopt;
    }
    for (const auto& fence : *fences) {
      result.reserved_rects.insert(result.reserved_rects.end(), fence.rects.begin(), fence.rects.end());
    }
    result.fence_regions = std::move(*fences);
    return result;
  } catch (const std::exception&) {
    return std::nullopt;
  }
}

auto CtsEccdbAdapter::queryFenceRegions() const -> std::optional<std::vector<::icts::PlacementFenceRegion>>
{
  if (!isDesignReady()) {
    return std::nullopt;
  }
  try {
    // Writeback revalidates fence membership while holding the design write guard.
    return collectFenceRegions(_context->design());
  } catch (const std::exception&) {
    return std::nullopt;
  }
}

}  // namespace eccdb::adapter::icts

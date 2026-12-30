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
 * @file WrapperPlacement.cc
 * @brief Read-only row/site, placed footprint and placement-constraint extraction.
 */
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

#include "IdbBlockages.h"
#include "IdbCellMaster.h"
#include "IdbCore.h"
#include "IdbDesign.h"
#include "IdbEnum.h"
#include "IdbGroup.h"
#include "IdbHalo.h"
#include "IdbInstance.h"
#include "IdbLayout.h"
#include "IdbRegion.h"
#include "IdbRow.h"
#include "IdbSite.h"
#include "Wrapper.hh"

namespace icts {
namespace {

auto ReadOrientation(idb::IdbOrient orientation) -> std::optional<CellOrientation>
{
  switch (orientation) {
    case idb::IdbOrient::kN_R0:
      return CellOrientation::kN;
    case idb::IdbOrient::kS_R180:
      return CellOrientation::kS;
    case idb::IdbOrient::kFN_MY:
      return CellOrientation::kFN;
    case idb::IdbOrient::kFS_MX:
      return CellOrientation::kFS;
    case idb::IdbOrient::kE_R270:
      return CellOrientation::kE;
    case idb::IdbOrient::kW_R90:
      return CellOrientation::kW;
    case idb::IdbOrient::kFE_MY90:
      return CellOrientation::kFE;
    case idb::IdbOrient::kFW_MX90:
      return CellOrientation::kFW;
    default:
      return std::nullopt;
  }
}

auto CopyRect(idb::IdbRect* rect) -> std::optional<Rect<int>>
{
  if (rect == nullptr || rect->get_low_x() >= rect->get_high_x() || rect->get_low_y() >= rect->get_high_y()) {
    return std::nullopt;
  }
  return Rect<int>(rect->get_low_x(), rect->get_low_y(), rect->get_high_x(), rect->get_high_y());
}

auto CollectFenceRegions(idb::IdbDesign* idb_design) -> std::optional<std::vector<PlacementFenceRegion>>
{
  if (idb_design == nullptr) {
    return std::nullopt;
  }
  std::vector<PlacementFenceRegion> result;
  std::vector<std::set<std::string>> inst_sets;
  std::unordered_map<idb::IdbRegion*, std::size_t> by_region;

  const auto ensure_fence = [&](idb::IdbRegion* region) -> std::optional<std::size_t> {
    if (region == nullptr || region->get_type() != idb::IdbRegionType::kFence) {
      return std::nullopt;
    }
    if (const auto found = by_region.find(region); found != by_region.end()) {
      return found->second;
    }
    PlacementFenceRegion entry;
    entry.region_name = region->get_name();
    for (auto* rect : region->get_boundary()) {
      const auto bounds = CopyRect(rect);
      if (!bounds.has_value()) {
        return std::nullopt;
      }
      entry.rects.push_back(*bounds);
    }
    const std::size_t index = result.size();
    by_region.emplace(region, index);
    result.push_back(std::move(entry));
    inst_sets.emplace_back();
    return index;
  };

  if (auto* regions = idb_design->get_region_list(); regions != nullptr) {
    for (auto* region : regions->get_region_list()) {
      if (region == nullptr) {
        return std::nullopt;
      }
      if (region->get_type() != idb::IdbRegionType::kFence) {
        continue;
      }
      const auto index = ensure_fence(region);
      if (!index.has_value()) {
        return std::nullopt;
      }
      for (auto* inst : region->get_instance_list()) {
        if (inst != nullptr && !inst->get_name().empty()) {
          inst_sets[*index].insert(inst->get_name());
        }
      }
    }
  }

  if (auto* groups = idb_design->get_group_list(); groups != nullptr) {
    for (auto* group : groups->get_group_list()) {
      if (group == nullptr) {
        continue;
      }
      auto* region = group->get_region();
      if (region == nullptr || region->get_type() != idb::IdbRegionType::kFence) {
        continue;
      }
      const auto index = ensure_fence(region);
      if (!index.has_value()) {
        return std::nullopt;
      }
      if (auto* group_insts = group->get_instance_list(); group_insts != nullptr) {
        for (auto* inst : group_insts->get_instance_list()) {
          if (inst != nullptr && !inst->get_name().empty()) {
            inst_sets[*index].insert(inst->get_name());
          }
        }
      }
    }
  }

  if (auto* insts = idb_design->get_instance_list(); insts != nullptr) {
    for (auto* inst : insts->get_instance_list()) {
      if (inst == nullptr || inst->get_name().empty()) {
        continue;
      }
      auto* region = inst->get_region();
      if (region == nullptr || region->get_type() != idb::IdbRegionType::kFence) {
        continue;
      }
      const auto index = ensure_fence(region);
      if (!index.has_value()) {
        return std::nullopt;
      }
      inst_sets[*index].insert(inst->get_name());
    }
  }

  for (std::size_t index = 0U; index < result.size(); ++index) {
    result[index].inst_names.assign(inst_sets[index].begin(), inst_sets[index].end());
  }
  return result;
}

}  // namespace

auto Wrapper::queryInstOrientation(const std::string& name) const -> std::optional<CellOrientation>
{
  auto* inst = _idb_design == nullptr ? nullptr : _idb_design->get_instance_list()->find_instance(name);
  return inst == nullptr ? std::nullopt : ReadOrientation(inst->get_orient());
}

namespace {

auto appendPlacementInstance(idb::IdbInstance* inst, bool footprints_only, CellPlacementEnvironment& result) -> bool
{
  if (inst == nullptr || inst->get_name().empty()) {
    return false;
  }
  result.input_instance_names.push_back(inst->get_name());
  const auto status = inst->get_status();
  if (status != idb::IdbPlacementStatus::kPlaced && status != idb::IdbPlacementStatus::kFixed && status != idb::IdbPlacementStatus::kCover) {
    return true;
  }
  const auto rect = CopyRect(inst->get_bounding_box());
  if (!rect.has_value()) {
    return false;
  }
  const auto orientation = ReadOrientation(inst->get_orient());
  auto* origin = inst->get_coordinate();
  if (!orientation.has_value() || origin == nullptr || inst->get_cell_master() == nullptr) {
    return false;
  }
  const bool hard_obstacle = status != idb::IdbPlacementStatus::kPlaced || !inst->get_cell_master()->is_core();
  auto* halo = inst->get_halo();
  if (halo != nullptr && !halo->is_soft()) {
    const auto left = std::max<int64_t>(0, halo->get_extend_lef());
    const auto bottom = std::max<int64_t>(0, halo->get_extend_bottom());
    const auto right = std::max<int64_t>(0, halo->get_extend_right());
    const auto top = std::max<int64_t>(0, halo->get_extend_top());
    if (left > 0 || bottom > 0 || right > 0 || top > 0) {
      const auto min_x = static_cast<int64_t>(rect->get_min_x()) - left;
      const auto min_y = static_cast<int64_t>(rect->get_min_y()) - bottom;
      const auto max_x = static_cast<int64_t>(rect->get_max_x()) + right;
      const auto max_y = static_cast<int64_t>(rect->get_max_y()) + top;
      if (min_x < std::numeric_limits<int>::min() || min_y < std::numeric_limits<int>::min() || max_x > std::numeric_limits<int>::max()
          || max_y > std::numeric_limits<int>::max() || min_x >= max_x || min_y >= max_y) {
        return false;
      }
      result.blockages.push_back({.bounds = Rect<int>(static_cast<int>(min_x), static_cast<int>(min_y), static_cast<int>(max_x), static_cast<int>(max_y)),
                                  .soft = false,
                                  .max_density = std::nullopt});
    }
  }
  if (footprints_only) {
    result.footprints.push_back({*rect, hard_obstacle});
    return true;
  }
  result.placed_instances.push_back({.name = inst->get_name(),
                                     .cell_master = inst->get_cell_master()->get_name(),
                                     .origin = Point<int>(origin->get_x(), origin->get_y()),
                                     .orientation = *orientation,
                                     .bounds = *rect,
                                     .hard_obstacle = hard_obstacle});
  return true;
}

auto appendPlacementInstances(idb::IdbDesign* design, bool footprints_only, CellPlacementEnvironment& result) -> bool
{
  const auto& instances = design->get_instance_list()->get_instance_list();
  result.input_instance_names.reserve(instances.size());
  if (footprints_only) {
    result.footprints.reserve(instances.size());
  } else {
    result.placed_instances.reserve(instances.size());
  }
  for (auto* inst : instances) {
    if (!appendPlacementInstance(inst, footprints_only, result)) {
      return false;
    }
  }
  return true;
}

}  // namespace

auto Wrapper::queryClockPlacementEnvironment(bool footprints_only) const -> std::optional<CellPlacementEnvironment>
{
  if (_idb_layout == nullptr || _idb_design == nullptr || _idb_layout->get_rows() == nullptr || _idb_design->get_instance_list() == nullptr) {
    return std::nullopt;
  }
  auto* core = _idb_layout->get_core();
  const auto bounds = core == nullptr ? std::nullopt : CopyRect(core->get_bounding_box());
  if (!bounds.has_value()) {
    return std::nullopt;
  }
  CellPlacementEnvironment result;
  result.core = *bounds;
  for (auto* row : _idb_layout->get_rows()->get_row_list()) {
    if (row == nullptr || row->get_site() == nullptr || row->get_original_coordinate() == nullptr) {
      return std::nullopt;
    }
    auto* site = row->get_site();
    if (!site->is_core_site()) {
      continue;
    }
    const auto orientation = ReadOrientation(row->get_orient());
    if (!orientation.has_value() || row->get_name().empty() || site->get_name().empty() || site->get_width() <= 0 || site->get_height() <= 0
        || row->get_row_num_x() <= 0 || row->get_row_num_y() <= 0 || (row->get_row_num_x() > 1 && row->get_step_x() <= 0)
        || (row->get_row_num_y() > 1 && row->get_step_y() <= 0)) {
      return std::nullopt;
    }
    auto* origin = row->get_original_coordinate();
    const auto x_end = static_cast<int64_t>(origin->get_x()) + static_cast<int64_t>(row->get_row_num_x() - 1) * row->get_step_x() + site->get_width();
    const auto y_end = static_cast<int64_t>(origin->get_y()) + static_cast<int64_t>(row->get_row_num_y() - 1) * row->get_step_y() + site->get_height();
    if (x_end > std::numeric_limits<int>::max() || y_end > std::numeric_limits<int>::max()) {
      return std::nullopt;
    }
    result.rows.push_back({.name = row->get_name(),
                           .site_name = site->get_name(),
                           .origin = Point<int>(origin->get_x(), origin->get_y()),
                           .count_x = row->get_row_num_x(),
                           .count_y = row->get_row_num_y(),
                           .pitch_x_dbu = row->get_step_x(),
                           .pitch_y_dbu = row->get_step_y(),
                           .site_width_dbu = site->get_width(),
                           .site_height_dbu = site->get_height(),
                           .orientation = *orientation});
  }
  if (result.rows.empty()) {
    return std::nullopt;
  }
  if (!appendPlacementInstances(_idb_design, footprints_only, result)) {
    return std::nullopt;
  }
  if (auto* blockages = _idb_design->get_blockage_list(); blockages != nullptr) {
    for (auto* blockage : blockages->get_blockage_list()) {
      if (blockage == nullptr) {
        return std::nullopt;
      }
      if (!blockage->is_palcement_blockage()) {
        continue;
      }
      auto* placement = dynamic_cast<idb::IdbPlacementBlockage*>(blockage);
      if (placement == nullptr) {
        return std::nullopt;
      }
      const auto density = placement->get_max_density();
      if (placement->is_partial() && (!std::isfinite(density) || density < 0 || density > 100)) {
        return std::nullopt;
      }
      for (auto* rect : placement->get_rect_list()) {
        const auto bounds = CopyRect(rect);
        if (!bounds.has_value()) {
          return std::nullopt;
        }
        result.blockages.push_back(
            {.bounds = *bounds, .soft = placement->is_soft(), .max_density = placement->is_partial() ? std::optional<double>{density} : std::nullopt});
      }
    }
  }
  // New buffers are not members of an input fence group. Its reserved area is
  // therefore unavailable to them; GUIDE regions are not hard obstacles.
  auto fence_regions = CollectFenceRegions(_idb_design);
  if (!fence_regions.has_value()) {
    return std::nullopt;
  }
  for (const auto& fence : *fence_regions) {
    result.reserved_rects.insert(result.reserved_rects.end(), fence.rects.begin(), fence.rects.end());
  }
  result.fence_regions = std::move(*fence_regions);
  return result;
}

auto Wrapper::queryInstFenceRects(const std::string& inst_name) const -> std::optional<std::vector<Rect<int>>>
{
  const auto fence_regions = CollectFenceRegions(_idb_design);
  if (!fence_regions.has_value()) {
    return std::nullopt;
  }
  const std::vector<Rect<int>>* matched = nullptr;
  for (const auto& fence : *fence_regions) {
    if (!std::ranges::binary_search(fence.inst_names, inst_name)) {
      continue;
    }
    if (matched != nullptr) {
      return std::nullopt;
    }
    matched = &fence.rects;
  }
  if (matched == nullptr) {
    return std::vector<Rect<int>>{};
  }
  if (matched->empty()) {
    return std::nullopt;
  }
  return *matched;
}

}  // namespace icts

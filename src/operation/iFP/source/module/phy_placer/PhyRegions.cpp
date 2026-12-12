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
// MERCHANTABILITY OR FITNESS FOR A PARTICULAR PURPOSE.
// See the Mulan PSL v2 for more details.
// ***************************************************************************************
#include "DataManager.hpp"
#include "PhyPlacer.hpp"
#include "RowBlockage.hpp"
#include "Utility.hpp"

namespace ifp {

void PhyPlacer::occupy(PPModel& model, int32_t y, int32_t start, int32_t end)
{
  auto& occupied = model.get_occupied_region_list();
  _occupied_region_indices[y].push_back(occupied.size());
  auto& region = occupied.emplace_back();
  region.set_y_coord(y);
  region.set_start_coord(start);
  region.set_end_coord(end);
}

void PhyPlacer::seedOccupancy(PPModel& model)
{
  _macro_halos.clear();
  _occupied_region_indices.clear();
  auto& database = FPDM.getDatabase();
  // Multiple fragments at a given y share the same occupancy index.
  std::map<int32_t, int32_t> levels;
  for (const Row& row : database.get_row_list()) {
    auto it = levels.emplace(row.get_y(), row.get_ur_y()).first;
    it->second = std::max(it->second, row.get_ur_y());
  }
  for (const auto& instance : database.get_instance_list()) {
    if (!instance.get_placed() || instance.is_delete_instance()) {
      continue;
    }
    if (instance.get_macro()) {
      _macro_halos.push_back(instance.get_placement_halo_rect());
      continue;
    }
    const auto& rect = instance.get_bounding_rect();
    auto it = levels.upper_bound(rect.get_ll_y());
    if (it != levels.begin()) {
      --it;
    }
    for (; it != levels.end() && it->first < rect.get_ur_y(); ++it) {
      if (rect.get_ll_y() < it->second) {
        occupy(model, it->first, rect.get_ll_x(), rect.get_ur_x());
      }
    }
  }
}

int32_t PhyPlacer::buildPPRegionList(PPModel& pp_model)
{
  Database& database = FPDM.getDatabase();
  for (Row& row : database.get_row_list()) {
    const int32_t height = database.get_site_map().at(row.get_site_name()).get_height();
    if (height <= 0) {
      FPLOG.error(Loc::current(), "Invalid site height on row '", row.get_name(), "'.");
    }
    const int32_t row_idx = (static_cast<int64_t>(row.get_y()) - database.get_core().get_ll_y()) / height;
    buildPPRegionInRow(pp_model, row, row_idx);
    pp_model.set_top_y_coord(std::max(pp_model.get_top_y_coord(), row.get_y()));
    pp_model.set_bottom_y_coord(std::min(pp_model.get_bottom_y_coord(), row.get_y()));
  }
  return static_cast<int32_t>(pp_model.get_pp_region_list().size());
}

void PhyPlacer::buildPPRegionInRow(PPModel& pp_model, Row& row, int32_t row_idx)
{
  for (const auto& [start, end] : freeIntervals(row.get_ll_x(), row.get_ur_x(), rowBlockages(row, _macro_halos))) {
    addPPRegion(pp_model, row, row_idx, start, end);
  }
}

void PhyPlacer::addPPRegion(PPModel& pp_model, Row& row, int32_t row_idx, int32_t start_coord, int32_t end_coord)
{
  Site& site = FPDM.getDatabase().get_site_map()[row.get_site_name()];
  if (site.get_width() <= 0 || site.get_height() <= 0) {
    return;
  }

  int32_t site_origin_x = row.get_site_origin_x();
  int32_t site_start_coord = site_origin_x + FPUTIL.alignUp(start_coord - site_origin_x, site.get_width());
  int32_t site_end_coord = site_origin_x + FPUTIL.alignDown(end_coord - site_origin_x, site.get_width());
  if (site_start_coord >= site_end_coord) {
    return;
  }

  PPRegion pp_region;
  pp_region.set_row_idx(row_idx);
  pp_region.set_start_coord(site_start_coord);
  pp_region.set_end_coord(site_end_coord);
  pp_region.set_site_origin_x(site_origin_x);
  pp_region.set_site_width(site.get_width());
  pp_region.set_site_height(site.get_height());
  pp_region.set_y_coord(row.get_y());
  pp_region.set_orient(row.get_orient());
  pp_model.get_pp_region_list().push_back(pp_region);
}

void PhyPlacer::buildPPBoundaryRegionList(PPModel& pp_model)
{
  std::map<int64_t, std::vector<PPRegion*>> rows;
  for (auto& region : pp_model.get_pp_region_list()) {
    rows[region.get_y_coord()].push_back(&region);
  }
  for (auto& [y_coord, regions] : rows) {
    std::sort(regions.begin(), regions.end(),
              [](const PPRegion* first, const PPRegion* second) { return first->get_start_coord() < second->get_start_coord(); });
  }
  for (auto& [y_coord, regions] : rows) {
    const int32_t site_height = regions.front()->get_site_height();
    if (site_height <= 0) {
      continue;
    }
    for (const auto& [offset, boundary_type] : {std::pair{-site_height, PPBoundaryType::kBottom}, std::pair{site_height, PPBoundaryType::kTop}}) {
      auto adjacent_iter = rows.find(y_coord + offset);
      for (PPRegion* region : regions) {
        int32_t cursor = region->get_start_coord();
        const int32_t region_end = region->get_end_coord();
        if (adjacent_iter != rows.end()) {
          for (const PPRegion* adjacent : adjacent_iter->second) {
            if (adjacent->get_end_coord() <= cursor) {
              continue;
            }
            if (adjacent->get_start_coord() >= region_end) {
              break;
            }
            if (adjacent->get_start_coord() > cursor) {
              addPPBoundaryRegion(pp_model, *region, cursor, std::min(region_end, adjacent->get_start_coord()), boundary_type);
            }
            cursor = std::max(cursor, adjacent->get_end_coord());
            if (cursor >= region_end) {
              break;
            }
          }
        }
        if (cursor < region_end) {
          addPPBoundaryRegion(pp_model, *region, cursor, region_end, boundary_type);
        }
      }
    }
  }
}

void PhyPlacer::addPPBoundaryRegion(PPModel& pp_model, PPRegion& pp_region, int32_t start_coord, int32_t end_coord, PPBoundaryType boundary_type)
{
  if (start_coord >= end_coord || boundary_type == PPBoundaryType::kNone) {
    return;
  }

  int32_t merged_start_coord = start_coord;
  int32_t merged_end_coord = end_coord;
  std::vector<PPRegion>& boundary_region_list = pp_model.get_boundary_region_list();
  for (int32_t region_idx = 0; region_idx < static_cast<int32_t>(boundary_region_list.size());) {
    PPRegion& boundary_region = boundary_region_list[region_idx];
    if (boundary_region.get_y_coord() != pp_region.get_y_coord() || boundary_region.get_orient() != pp_region.get_orient()
        || boundary_region.get_site_origin_x() != pp_region.get_site_origin_x() || boundary_region.get_site_width() != pp_region.get_site_width()
        || boundary_region.get_site_height() != pp_region.get_site_height() || boundary_region.get_boundary_type() != boundary_type
        || merged_end_coord < boundary_region.get_start_coord() || boundary_region.get_end_coord() < merged_start_coord) {
      region_idx++;
      continue;
    }
    merged_start_coord = std::min(merged_start_coord, boundary_region.get_start_coord());
    merged_end_coord = std::max(merged_end_coord, boundary_region.get_end_coord());
    boundary_region_list.erase(boundary_region_list.begin() + region_idx);
  }

  PPRegion boundary_region = pp_region;
  boundary_region.set_start_coord(merged_start_coord);
  boundary_region.set_end_coord(merged_end_coord);
  boundary_region.set_boundary_type(boundary_type);
  boundary_region_list.push_back(boundary_region);
}

bool PhyPlacer::isCellAvailable(PPModel& pp_model, int32_t start_coord, int32_t end_coord, int32_t y_coord)
{
  auto iter = _occupied_region_indices.find(y_coord);
  if (iter == _occupied_region_indices.end()) {
    return true;
  }
  std::vector<PPRegion>& occupied_region_list = pp_model.get_occupied_region_list();
  for (size_t occupied_region_idx : iter->second) {
    PPRegion& occupied_region = occupied_region_list[occupied_region_idx];
    if (end_coord <= occupied_region.get_start_coord() || occupied_region.get_end_coord() <= start_coord) {
      continue;
    }
    return false;
  }
  return true;
}

std::vector<PPRegion> PhyPlacer::getEmptyPPRegionList(PPModel& pp_model, PPRegion& boundary_region)
{
  std::vector<std::pair<int32_t, int32_t>> occupied_interval_list;
  auto iter = _occupied_region_indices.find(boundary_region.get_y_coord());
  if (iter != _occupied_region_indices.end()) {
    std::vector<PPRegion>& occupied_region_list = pp_model.get_occupied_region_list();
    for (size_t occupied_region_idx : iter->second) {
      PPRegion& occupied_region = occupied_region_list[occupied_region_idx];
      if (occupied_region.get_end_coord() <= boundary_region.get_start_coord() || boundary_region.get_end_coord() <= occupied_region.get_start_coord()) {
        continue;
      }
      int32_t start_coord = std::max(occupied_region.get_start_coord(), boundary_region.get_start_coord());
      int32_t end_coord = std::min(occupied_region.get_end_coord(), boundary_region.get_end_coord());
      occupied_interval_list.emplace_back(start_coord, end_coord);
    }
  }
  std::vector<PPRegion> empty;
  for (const auto& [start, end] : freeIntervals(boundary_region.get_start_coord(), boundary_region.get_end_coord(), std::move(occupied_interval_list))) {
    auto& region = empty.emplace_back(boundary_region);
    region.set_start_coord(start);
    region.set_end_coord(end);
  }
  return empty;
}

}  // namespace ifp

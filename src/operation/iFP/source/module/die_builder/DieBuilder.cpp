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
#include "DieBuilder.hpp"

#include "DataManager.hpp"
#include "Logger.hpp"
#include "Monitor.hpp"
#include "ReplayCapture.hpp"
#include "Utility.hpp"

namespace ifp {

// public

void DieBuilder::initInst()
{
  if (_db_instance == nullptr) {
    _db_instance = new DieBuilder();
  }
}

DieBuilder& DieBuilder::getInst()
{
  if (_db_instance == nullptr) {
    FPLOG.error(Loc::current(), "The instance not initialized!");
  }
  return *_db_instance;
}

void DieBuilder::destroyInst()
{
  if (_db_instance != nullptr) {
    delete _db_instance;
    _db_instance = nullptr;
  }
}

// function

namespace {

int32_t checkedDBU(double value)
{
  if (!std::isfinite(value) || value < 0 || value > INT32_MAX) {
    FPLOG.error(Loc::current(), "Die or core dimension is outside the supported DBU range.");
  }
  return static_cast<int32_t>(value);
}

int32_t alignUpChecked(int64_t value, int32_t step)
{
  const int64_t aligned = (value + step - 1) / step * step;
  if (aligned > INT32_MAX) {
    FPLOG.error(Loc::current(), "Aligned core dimension is outside the supported DBU range.");
  }
  return static_cast<int32_t>(aligned);
}

}  // namespace

void DieBuilder::build()
{
  Monitor monitor;
  FPLOG.info(Loc::current(), "Starting...");

  buildFloorplan();
  captureReplay("die_core_rows", "init floorplan");
  buildTrackList();

  FPLOG.info(Loc::current(), "Completed", monitor.getStatsInfo());
}

void DieBuilder::buildFloorplan()
{
  const Config& config = FPDM.getConfig();
  if (config.die_mode != DieMode::kDieUtil && config.die_mode != DieMode::kDieSize) {
    return;
  }
  Database& database = FPDM.getDatabase();
  const int32_t dbu = database.get_micron_dbu();
  const auto site = database.get_site_map().find(config.die_site_name);
  if (dbu <= 0 || site == database.get_site_map().end() || site->second.get_width() <= 0 || site->second.get_height() <= 0) {
    FPLOG.error(Loc::current(), "Invalid micron DBU or site dimensions for '", config.die_site_name, "'.");
  }
  auto to_dbu = [dbu](double micron) {
    if (micron < 0) {
      FPLOG.error(Loc::current(), "Die dimensions and margins must be nonnegative.");
    }
    return checkedDBU(std::round(micron * dbu));
  };
  const int32_t left = to_dbu(config.die_margin_left_micron);
  const int32_t bottom = to_dbu(config.die_margin_bottom_micron);
  const int32_t right = to_dbu(config.die_margin_right_micron);
  const int32_t top = to_dbu(config.die_margin_top_micron);
  int32_t width, height, ux, uy;
  if (config.die_mode == DieMode::kDieUtil) {
    const double utilization = config.die_utilization;
    const double aspect = config.die_aspect_ratio;
    if (!(utilization > 0 && utilization <= 1) || !std::isfinite(aspect) || aspect <= 0) {
      FPLOG.error(Loc::current(), "Expected die utilization in (0, 1] and a finite positive aspect ratio.");
    }
    const double area = database.get_cell_area() / utilization;
    if (!std::isfinite(area) || area <= 0) {
      FPLOG.errorWithCode(Logger::kInfeasible, Loc::current(), "Invalid core area for the requested die utilization.");
    }
    const double h = std::sqrt(area / aspect);
    if (!std::isfinite(h) || h <= 0) {
      FPLOG.error(Loc::current(), "Invalid core height for the requested aspect ratio.");
    }
    const int64_t core_width = alignUpChecked(checkedDBU(std::ceil(area / h * dbu)), site->second.get_width());
    const int64_t core_height = alignUpChecked(checkedDBU(std::ceil(h * dbu)), site->second.get_height());
    if (left + core_width + right > INT32_MAX || bottom + core_height + top > INT32_MAX) {
      FPLOG.error(Loc::current(), "Die size including margins exceeds the supported DBU range.");
    }
    ux = left + core_width;
    uy = bottom + core_height;
    width = ux + right;
    height = uy + top;
  } else {
    width = to_dbu(config.die_width_micron);
    height = to_dbu(config.die_height_micron);
    ux = to_dbu(config.die_width_micron - config.die_margin_right_micron);
    uy = to_dbu(config.die_height_micron - config.die_margin_top_micron);
  }
  buildCore(left, bottom, ux, uy);
  database.get_die().set_rect(0, 0, width, height);
  database.set_die_updated(true);
}

void DieBuilder::buildCore(int32_t requested_lx, int32_t requested_ly, int32_t requested_ux, int32_t requested_uy)
{
  Database& database = FPDM.getDatabase();
  const auto& site_name = FPDM.getConfig().die_site_name;
  const auto& site = database.get_site_map().at(site_name);
  const int32_t grid = std::max(1, database.get_manufacture_grid());
  const int32_t core_lx_int = alignUpChecked(requested_lx, grid);
  const int32_t core_ly_int = alignUpChecked(requested_ly, grid);
  const int32_t site_width = site.get_width();
  const int32_t site_height = site.get_height();
  const int32_t core_width = FPUTIL.alignDown(std::max(0, requested_ux - core_lx_int), site_width);
  const int32_t core_height = FPUTIL.alignDown(std::max(0, requested_uy - core_ly_int), site_height);
  if (core_width < site_width || core_height < site_height) {
    FPLOG.errorWithCode(Logger::kInfeasible, Loc::current(), "Die size leaves less than one site after alignment!");
  }
  if (core_height > site_height && site_height % grid != 0) {
    FPLOG.error(Loc::current(), "Site height would put row origins off the manufacturing grid.");
  }

  Core& core = database.get_core();
  core.set_rect(core_lx_int, core_ly_int, core_lx_int + core_width, core_ly_int + core_height);
  core.set_core_site_name(site_name);
  core.set_io_site_name(site_name);
  core.set_corner_site_name(site_name);
  database.set_core_updated(true);
  buildRowList();
}

void DieBuilder::buildRowList()
{
  Database& database = FPDM.getDatabase();
  Core& core = database.get_core();
  Site& core_site = database.get_site_map()[core.get_core_site_name()];
  std::vector<Row>& new_row_list = database.get_new_row_list();
  std::vector<Row>& row_list = database.get_row_list();

  new_row_list.clear();
  row_list.clear();

  int32_t site_height = core_site.get_height();
  int32_t row_num = std::abs(core.get_height()) / site_height;
  for (int32_t row_idx = 0; row_idx < row_num; row_idx++) {
    int32_t y_coord = core.get_ll_y() + row_idx * site_height;
    Row row;
    row.set_name("ROW_" + std::to_string(row_idx));
    row.set_site_name(core.get_core_site_name());
    row.set_site_origin_x(core.get_ll_x());
    row.set_y(y_coord);
    row.set_orient(row_idx % 2 == 0 ? PlacementOrientation::kFS : PlacementOrientation::kN);
    row.set_rect(core.get_ll_x(), y_coord, core.get_ur_x(), y_coord + site_height);
    new_row_list.push_back(row);
    row_list.push_back(row);
  }
}

void DieBuilder::buildTrackList()
{
  Database& database = FPDM.getDatabase();
  database.get_new_track_list().clear();
  for (RoutingLayer& routing_layer : database.get_routing_layer_list()) {
    int32_t x_pitch = routing_layer.get_pitch_x() > 0 ? routing_layer.get_pitch_x() : routing_layer.get_prefer_track_pitch();
    int32_t y_pitch = routing_layer.get_pitch_y() > 0 ? routing_layer.get_pitch_y() : routing_layer.get_prefer_track_pitch();
    if (x_pitch <= 0 || y_pitch <= 0) {
      continue;
    }

    int32_t fallback_offset = std::max(routing_layer.get_prefer_track_offset(), 0);
    int32_t x_offset = routing_layer.get_offset_x() >= 0 ? routing_layer.get_offset_x() : fallback_offset;
    int32_t y_offset = routing_layer.get_offset_y() >= 0 ? routing_layer.get_offset_y() : fallback_offset;
    buildTrack(routing_layer.get_name(), x_offset, x_pitch, y_offset, y_pitch);
  }
}

void DieBuilder::buildTrack(std::string layer_name, int32_t x_offset, int32_t x_pitch, int32_t y_offset, int32_t y_pitch)
{
  Track track;
  track.set_layer_name(layer_name);
  track.set_x_offset(x_offset);
  track.set_x_pitch(x_pitch);
  track.set_y_offset(y_offset);
  track.set_y_pitch(y_pitch);
  FPDM.getDatabase().get_new_track_list().push_back(track);
  FPDM.getDatabase().set_track_updated(true);
}

// private

DieBuilder* DieBuilder::_db_instance = nullptr;

}  // namespace ifp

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
#include <fstream>

#include "DataManager.hpp"
#include "FPInterface.hpp"
#include "Logger.hpp"
#include "Monitor.hpp"
#include "PDNGenerator.hpp"
#include "PGGeometry.hpp"
#include "PGIntervals.hpp"
#include "Utility.hpp"

namespace ifp {

std::vector<bool> PDNGenerator::getSupplyReachability(const PGModel& pg_model)
{
  const auto& segments = FPDM.getDatabase().get_pg_segment_list();
  PGConnectivity connectivity = buildPGConnectivity();
  std::set<int32_t> supply_root_set;
  const std::string& supply_layer = pg_model.get_power_layer_pair().get_second_layer_name();
  for (int32_t idx = 0; idx < static_cast<int32_t>(segments.size()); idx++) {
    const PGSegment& segment = segments[idx];
    if (segment.get_type() == PGSegmentType::kStripe && (supply_layer.empty() || segment.get_layer_name() == supply_layer)) {
      supply_root_set.insert(connectivity.getRoot(idx));
    }
  }
  std::vector<bool> supplied(segments.size());
  for (size_t index = 0; index < segments.size(); ++index) {
    supplied[index] = supply_root_set.contains(connectivity.getRoot(index));
  }
  return supplied;
}

void PDNGenerator::validatePGConnectivity(PGModel& pg_model)
{
  auto& database = FPDM.getDatabase();
  const auto& segments = database.get_pg_segment_list();
  const bool technology_rules = hasTechnologyViaRules();
  const int32_t bin_size = 10 * database.get_micron_dbu();
  PGGeometryIndex final_geometry(bin_size);
  std::map<std::string, int32_t> net_ids;
  std::vector<std::string> net_names;
  for (auto& segment : database.get_pg_segment_list()) {
    const auto [id, added] = net_ids.try_emplace(segment.get_net_name(), net_names.size());
    if (added) {
      net_names.push_back(segment.get_net_name());
    }
    auto check_shape = [&](const std::string& layer, const PlanarRect& rect) {
      int32_t other = -1;
      if (!final_geometry.clear(layer, rect, id->second, 0, nullptr, -1, &other)) {
        FPLOG.error(Loc::current(), "Cross-net PDN short on ", layer, " between ", segment.get_net_name(), " and ", net_names.at(other), " at rect (",
                    rect.get_ll_x(), ", ", rect.get_ll_y(), ")-(", rect.get_ur_x(), ", ", rect.get_ur_y(), ").");
      }
      final_geometry.add(layer, rect, id->second);
    };
    if (segment.is_line()) {
      check_shape(segment.get_layer_name(), wireRect(segment));
    } else if (segment.get_type() == PGSegmentType::kVia) {
      for (const auto& shape : viaLayerShapes(segment, technology_rules)) {
        check_shape(shape.get_layer_name(), shape);
      }
    }
  }

  const auto supplied = getSupplyReachability(pg_model);
  int32_t isolated_rail_num = 0;
  for (int32_t idx = 0; idx < static_cast<int32_t>(segments.size()); idx++) {
    const PGSegment& segment = segments[idx];
    if (segment.get_type() != PGSegmentType::kFollowPin || supplied[idx]) {
      continue;
    }
    if (isolated_rail_num == 0) {
      FPLOG.warn(Loc::current(), "Unconnected PDN rail: net=", segment.get_net_name(), " layer=", segment.get_layer_name(), " rect=(", segment.get_ll_x(), ",",
                 segment.get_ll_y(), ")-(", segment.get_ur_x(), ",", segment.get_ur_y(), ").");
    }
    isolated_rail_num++;
  }
  if (isolated_rail_num > 0) {
    FPLOG.error(Loc::current(), "Found ", isolated_rail_num,
                " PDN follow-pin rail segment(s) without a physical connection to the supply mesh. Floorplan output is stopped.");
  }

  std::map<int32_t, std::vector<const Row*>> rows_by_y;
  for (const Row& row : database.get_row_list()) {
    rows_by_y[row.get_y()].push_back(&row);
  }
  for (auto& [y, rows] : rows_by_y) {
    std::sort(rows.begin(), rows.end(), [](const Row* first, const Row* second) { return first->get_ll_x() < second->get_ll_x(); });
  }
  std::map<std::pair<std::string, int32_t>, PGIntervals> rails_by_net_y;
  for (const auto& segment : segments) {
    if (segment.get_type() == PGSegmentType::kFollowPin && segment.is_horizontal()) {
      rails_by_net_y[{segment.get_net_name(), segment.get_start_y()}].emplace_back(segment.get_ll_x(), segment.get_ur_x());
    }
  }
  for (auto& [key, intervals] : rails_by_net_y) {
    mergePGIntervals(intervals);
  }

  int32_t missing_rail_num = 0;
  std::string first_missing_instance_name;
  for (const Instance& instance : database.get_instance_list()) {
    if (!instance.get_placed() || instance.get_macro() || instance.is_delete_instance() || instance.get_width() <= 0 || instance.get_height() <= 0) {
      continue;
    }
    const auto master = database.get_cell_master_map().find(instance.get_master_name());
    if (master != database.get_cell_master_map().end() && (master->second.get_pad() || master->second.get_pad_filler() || master->second.get_corner())) {
      continue;
    }
    const int32_t x = instance.get_x();
    const int32_t right = x + instance.get_width();
    const int32_t top = instance.get_y() + instance.get_height();
    auto has_rail = [&](const std::string& net, int32_t y) {
      const auto rail = rails_by_net_y.find({net, y});
      if (rail == rails_by_net_y.end()) {
        return false;
      }
      const auto& intervals = rail->second;
      const auto span = firstOverlappingInterval(intervals, x);
      return span != intervals.end() && span->first <= x && right <= span->second;
    };
    bool covered = false;
    const auto found = rows_by_y.find(instance.get_y());
    if (found != rows_by_y.end()) {
      const auto& rows = found->second;
      auto row = std::upper_bound(rows.begin(), rows.end(), x, [](int32_t x, const Row* r) { return x < r->get_ll_x(); });
      // Fragmented rows at the same y have disjoint legal site intervals.
      if (row != rows.begin()) {
        const Row& site_row = **std::prev(row);
        covered = right <= site_row.get_ur_x() && top <= site_row.get_ur_y() && has_rail(rowRailNet(pg_model, site_row, false), site_row.get_y())
                  && has_rail(rowRailNet(pg_model, site_row, true), site_row.get_ur_y());
      }
    }
    if (!covered && missing_rail_num++ == 0) {
      first_missing_instance_name = instance.get_name();
    }
  }
  if (missing_rail_num > 0) {
    FPLOG.error(Loc::current(), "Found ", missing_rail_num, " placed cells outside usable rows or without complete PDN rail coverage, first ",
                first_missing_instance_name, ". Floorplan output is stopped.");
  }

  const auto& config = FPDM.getConfig();
  if (!config.pg_require_connected_pins || _placed_macro_list.empty()) {
    return;
  }
  PGGeometryIndex supply_geometry(bin_size);
  for (size_t index = 0; index < segments.size(); ++index) {
    if (supplied[index]) {
      addPGSegmentGeometry(supply_geometry, database, database.get_pg_segment_list()[index], technology_rules);
    }
  }
  for (const auto& net : database.get_pg_net_list()) {
    const auto& required_nets = config.pg_required_net_list;
    if (!required_nets.empty() && std::find(required_nets.begin(), required_nets.end(), net.get_name()) == required_nets.end()) {
      continue;
    }
    const int32_t net_id = database.get_pg_net_name_to_idx_map().at(net.get_name());
    for (const auto& [instance_name, pin_name] : net.get_instance_pins()) {
      const auto inst = database.get_instance_name_to_idx_map().find(instance_name);
      if (inst == database.get_instance_name_to_idx_map().end()) {
        continue;
      }
      const auto& instance = database.get_instance_list()[inst->second];
      if (!instance.get_placed() || instance.is_delete_instance() || !instance.get_macro()) {
        continue;
      }
      const auto master = database.get_cell_master_map().find(instance.get_master_name());
      const auto shapes
          = master == database.get_cell_master_map().end() ? instance.get_pin_shape_list() : FPI.getPlacedShapes(instance, master->second.get_pg_pin_shapes());
      const bool connected = std::any_of(shapes.begin(), shapes.end(), [&](const auto& shape) {
        return shape.get_pin_name() == pin_name && supply_geometry.touching(shape.get_layer_name(), shape).contains(net_id);
      });
      if (!connected) {
        FPLOG.error(Loc::current(), "Unconnected macro PG terminal ", instance_name, "/", pin_name, " on net ", net.get_name(), " after mesh cleanup.");
      }
    }
  }
}

PGConnectivity PDNGenerator::buildPGConnectivity()
{
  Database& database = FPDM.getDatabase();
  std::vector<PGSegment>& segments = database.get_pg_segment_list();
  PGConnectivity connectivity(static_cast<int32_t>(segments.size()));
  std::map<std::string, PGGeometryIndex> net_geometry_map;
  const bool technology_rules = hasTechnologyViaRules();
  for (int32_t idx = 0; idx < static_cast<int32_t>(segments.size()); ++idx) {
    PGSegment& segment = segments[idx];
    PGGeometryIndex& geometry = net_geometry_map.try_emplace(segment.get_net_name(), 10 * database.get_micron_dbu()).first->second;
    auto connect = [&](const std::string& layer, const PlanarRect& rect) {
      for (int32_t other : geometry.touching(layer, rect)) {
        connectivity.connect(idx, other);
      }
      geometry.add(layer, rect, idx);
    };
    if (segment.is_line()) {
      connect(segment.get_layer_name(), wireRect(segment));
    } else if (segment.get_type() == PGSegmentType::kVia) {
      for (const auto& shape : viaLayerShapes(segment, technology_rules)) {
        connect(shape.get_layer_name(), shape);
      }
    }
  }
  return connectivity;
}

void PDNGenerator::outputPowerLocation(PGModel& pg_model)
{
  Monitor monitor;
  FPLOG.info(Loc::current(), "Starting...");

  int32_t micron_dbu = FPDM.getDatabase().get_micron_dbu();
  const auto& io_connect = FPDM.getConfig().pg_io_core_connect;
  const auto& pads = pg_model.get_io_power_locations();
  if (io_connect.enabled) {
    for (const auto& net : io_connect.nets) {
      if (std::none_of(pads.begin(), pads.end(), [&](const auto& entry) { return entry.second.net_name == net; })) {
        FPLOG.error(Loc::current(), "Cannot write power.ploc: no connected IO power cell for net '", net, "'.");
      }
    }
  }
  auto& database = FPDM.getDatabase();
  const auto& pair = pg_model.get_power_layer_pair();
  auto& mesh_coords = pg_model.get_power_net_coord_map();
  mesh_coords.clear();
  if (!pair.get_first_layer_name().empty() && !pair.get_second_layer_name().empty()) {
    const bool technology_rules = hasTechnologyViaRules();
    PGGeometryIndex stripes(10 * micron_dbu);
    for (auto& segment : database.get_pg_segment_list()) {
      if (segment.get_type() == PGSegmentType::kStripe
          && (segment.get_layer_name() == pair.get_first_layer_name() || segment.get_layer_name() == pair.get_second_layer_name())) {
        addPGSegmentGeometry(stripes, database, segment, technology_rules);
      }
    }
    for (auto& via : database.get_pg_segment_list()) {
      if (via.get_type() != PGSegmentType::kVia || via.get_bottom_layer_name() != pair.get_first_layer_name()
          || via.get_top_layer_name() != pair.get_second_layer_name()) {
        continue;
      }
      const auto net = database.get_pg_net_name_to_idx_map().find(via.get_net_name());
      if (net == database.get_pg_net_name_to_idx_map().end()) {
        continue;
      }
      const int32_t net_id = net->second;
      bool touches_bottom = false;
      bool touches_top = false;
      for (const auto& shape : viaLayerShapes(via, technology_rules)) {
        if (stripes.touching(shape.get_layer_name(), shape).contains(net_id)) {
          touches_bottom |= shape.get_layer_name() == pair.get_first_layer_name();
          touches_top |= shape.get_layer_name() == pair.get_second_layer_name();
        }
      }
      if (touches_bottom && touches_top) {
        mesh_coords[via.get_net_name()].emplace(via.get_start_x(), via.get_start_y());
      }
    }
  }
  std::ofstream* power_file = FPUTIL.getOutputFileStream(FPUTIL.getString(FPDM.getConfig().pg_temp_directory_path, "power.ploc"));
  power_file->precision(std::numeric_limits<double>::max_digits10);
  FPUTIL.pushStream(power_file, "# name x_um y_um layer net\n");
  for (auto& [net_name, coord_set] : pg_model.get_power_net_coord_map()) {
    int32_t source_idx = 0;
    for (const auto& [x, y] : coord_set) {
      FPUTIL.pushStream(power_file, net_name, "_", source_idx++, " ", x / 1.0 / micron_dbu, " ", y / 1.0 / micron_dbu, " ",
                        pg_model.get_power_layer_pair().get_second_layer_name(), " ", net_name, "\n");
    }
  }
  if (io_connect.enabled) {
    power_file->precision(std::numeric_limits<double>::digits10);
    for (const auto& [name, pad] : pads) {
      FPUTIL.pushStream(power_file, name, " ", static_cast<double>(pad.x) / micron_dbu, " ", static_cast<double>(pad.y) / micron_dbu, " ", pad.layer_name, " ",
                        pad.net_name, "\n");
    }
  }
  power_file->flush();
  if (!power_file->good()) {
    FPLOG.error(Loc::current(), "Failed to write power.ploc.");
  }
  FPUTIL.closeFileStream(power_file);

  FPLOG.info(Loc::current(), "Completed", monitor.getStatsInfo());
}

}  // namespace ifp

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
#include "ViolationReporter.hpp"

#include <numeric>

#include "DRCEngine.hpp"
#include "GDSPlotter.hpp"
#include "RTInterface.hpp"
#include "ReplayCapture.h"
#include "Utility.hpp"

namespace irt {

// public

void ViolationReporter::initInst()
{
  if (_vr_instance == nullptr) {
    _vr_instance = new ViolationReporter();
  }
}

ViolationReporter& ViolationReporter::getInst()
{
  if (_vr_instance == nullptr) {
    RTLOG.error(Loc::current(), "The instance not initialized!");
  }
  return *_vr_instance;
}

void ViolationReporter::destroyInst()
{
  if (_vr_instance != nullptr) {
    delete _vr_instance;
    _vr_instance = nullptr;
  }
}

// function

void ViolationReporter::report()
{
  Monitor monitor;
  RTLOG.info(Loc::current(), "Starting...");
  uploadViolation();
  // debugPlotVRModel("best");
  updateSummary();
  ecc::replay::guarded([&] {
    const auto& summary = RTDM.getDatabase().get_summary().vr_summary;
    ecc::replay::sample("routing_check_complete", "run routing", nlohmann::json::object(), "patch", "analysis_state",
                        {{"check_scope", "router_drc"}, {"violations", summary.within_net_total_violation_num + summary.among_net_total_violation_num}});
  });
  printSummary();
  outputNetCSV();
  outputViolationCSV();
  RTLOG.info(Loc::current(), "Completed", monitor.getStatsInfo());
}

// private

ViolationReporter* ViolationReporter::_vr_instance = nullptr;

namespace {

template <typename Map>
auto netBlocks(Map& map)
{
  constexpr size_t block_size = 2048;
  std::vector<typename Map::iterator> blocks;
  blocks.reserve(map.size() / block_size + 2);
  size_t count = 0;
  for (auto it = map.begin(); it != map.end(); ++it) {
    if (count++ % block_size == 0) {
      blocks.push_back(it);
    }
  }
  blocks.push_back(map.end());
  return blocks;
}

}

void ViolationReporter::uploadViolation()
{
  Monitor monitor;
  RTLOG.info(Loc::current(), "Starting...");
  RTDM.replaceViolationRTree(getViolationList());
  RTLOG.info(Loc::current(), "Completed", monitor.getStatsInfo());
}

std::vector<Violation> ViolationReporter::getViolationList()
{
  auto& db = RTDM.getDatabase();
  std::vector<std::tuple<const Database::FixedRectRTree*, bool, size_t>> fixed_buckets;
  size_t fixed_count = 0;
  for (bool routing : {false, true}) {
    for (const auto& [layer, tree] : db.get_type_layer_fixed_rect_rtree_map()[routing]) {
      fixed_buckets.emplace_back(&tree, routing, fixed_count);
      fixed_count += tree.size();
    }
  }
  std::vector<ids::Shape> env_shapes(fixed_count);
#pragma omp parallel for schedule(dynamic, 1)
  for (size_t i = 0; i < fixed_buckets.size(); ++i) {
    auto [tree, routing, offset] = fixed_buckets[i];
    for (const auto& [box, entry] : *tree) {
      env_shapes[offset++] = RTI.getIDSShape(entry.first, entry.second->getRealLayerRect(), routing);
    }
  }
  if (db.get_net_list().size() <= Database::kMegaScaleNetThreshold) {
    // Emit obstacle shapes first, then net shapes in ascending net-index order.
    std::ranges::stable_sort(env_shapes, {}, &ids::Shape::net_idx);
  }

  const auto routes = netBlocks(db.get_net_detailed_result_map());
  const auto patches = netBlocks(db.get_net_detailed_patch_map());
  const size_t route_blocks = routes.size() - 1;
  const size_t patch_blocks = patches.size() - 1;
  std::vector<size_t> offsets(route_blocks + patch_blocks + 1, 0);
#pragma omp parallel for schedule(dynamic, 1)
  for (size_t i = 0; i < route_blocks + patch_blocks; ++i) {
    size_t count = 0;
    if (i < route_blocks) {
      for (auto it = routes[i]; it != routes[i + 1]; ++it) {
        for (const auto& wire : it->second) {
          count += RTDM.getNetDetailedShapeCount(wire);
        }
      }
    } else {
      const size_t block = i - route_blocks;
      for (auto it = patches[block]; it != patches[block + 1]; ++it) {
        count += it->second.size();
      }
    }
    offsets[i + 1] = count;
  }
  std::partial_sum(offsets.begin(), offsets.end(), offsets.begin());
  std::vector<ids::Shape> result_shapes(offsets.back());
#pragma omp parallel for schedule(dynamic, 1)
  for (size_t i = 0; i < route_blocks + patch_blocks; ++i) {
    size_t out = offsets[i];
    if (i < route_blocks) {
      std::vector<NetShape> shapes;
      for (auto it = routes[i]; it != routes[i + 1]; ++it) {
        for (const auto& wire : it->second) {
          RTDM.getNetDetailedShapeList(it->first, wire, shapes);
          for (const auto& shape : shapes) {
            result_shapes[out++] = RTI.getIDSShape(it->first, LayerRect(shape), shape.get_is_routing());
          }
        }
      }
    } else {
      const size_t block = i - route_blocks;
      for (auto it = patches[block]; it != patches[block + 1]; ++it) {
        for (auto& patch : it->second) {
          result_shapes[out++] = RTI.getIDSShape(it->first, patch.getRealLayerRect(), true);
        }
      }
    }
  }

  std::set<int32_t> checked;
  for (const auto& net : db.get_net_list()) {
    checked.emplace_hint(checked.end(), net.get_net_idx());
  }
  return RTDE.getViolationList(env_shapes, result_shapes, checked, {}, {}, DEProcType::kGet, DENetType::kPatchHybrid);
}

#if 1  // exhibit

void ViolationReporter::updateSummary()
{
  int32_t micron_dbu = RTDM.getDatabase().get_micron_dbu();
  Die& die = RTDM.getDatabase().get_die();
  std::vector<std::vector<ViaMaster>>& layer_via_master_list = RTDM.getDatabase().get_layer_via_master_list();
  Summary& summary = RTDM.getDatabase().get_summary();

  std::map<int32_t, double>& routing_wire_length_map = summary.vr_summary.routing_wire_length_map;
  double& total_wire_length = summary.vr_summary.total_wire_length;
  std::map<int32_t, int32_t>& cut_via_num_map = summary.vr_summary.cut_via_num_map;
  int32_t& total_via_num = summary.vr_summary.total_via_num;
  std::map<int32_t, int32_t>& routing_patch_num_map = summary.vr_summary.routing_patch_num_map;
  int32_t& total_patch_num = summary.vr_summary.total_patch_num;
  std::map<int32_t, std::map<std::string, int32_t>>& within_net_routing_violation_type_num_map = summary.vr_summary.within_net_routing_violation_type_num_map;
  std::map<std::string, int32_t>& within_net_violation_type_num_map = summary.vr_summary.within_net_violation_type_num_map;
  std::map<int32_t, int32_t>& within_net_routing_violation_num_map = summary.vr_summary.within_net_routing_violation_num_map;
  int32_t& within_net_total_violation_num = summary.vr_summary.within_net_total_violation_num;
  std::map<int32_t, std::map<std::string, int32_t>>& among_net_routing_violation_type_num_map = summary.vr_summary.among_net_routing_violation_type_num_map;
  std::map<std::string, int32_t>& among_net_violation_type_num_map = summary.vr_summary.among_net_violation_type_num_map;
  std::map<int32_t, int32_t>& among_net_routing_violation_num_map = summary.vr_summary.among_net_routing_violation_num_map;
  int32_t& among_net_total_violation_num = summary.vr_summary.among_net_total_violation_num;

  routing_wire_length_map.clear();
  total_wire_length = 0;
  cut_via_num_map.clear();
  total_via_num = 0;
  routing_patch_num_map.clear();
  total_patch_num = 0;
  within_net_routing_violation_type_num_map.clear();
  within_net_violation_type_num_map.clear();
  within_net_routing_violation_num_map.clear();
  within_net_total_violation_num = 0;
  among_net_routing_violation_type_num_map.clear();
  among_net_violation_type_num_map.clear();
  among_net_routing_violation_num_map.clear();
  among_net_total_violation_num = 0;

  auto& db = RTDM.getDatabase();
  auto& routes = db.get_net_detailed_result_map();
  if (db.get_net_list().size() <= Database::kMegaScaleNetThreshold) {
    // Accumulate per-segment micron lengths in traversal order to preserve floating-point rounding.
    for (const auto& [net_idx, segments] : routes) {
      for (const auto& segment : segments) {
        const auto& a = segment.get_first();
        const auto& b = segment.get_second();
        const auto [below, above] = std::minmax({a.get_layer_idx(), b.get_layer_idx()});
        if (below == above) {
          const double length = RTUTIL.getManhattanDistance(a, b) / 1.0 / micron_dbu;
          routing_wire_length_map[below] += length;
          total_wire_length += length;
        } else {
          for (int32_t layer = below; layer < above; ++layer) {
            ++cut_via_num_map[layer_via_master_list[layer].front().get_cut_layer_idx()];
            ++total_via_num;
          }
        }
      }
    }
  } else {
    // Sum in DBU so results are independent of the number of workers.
    const auto blocks = netBlocks(routes);
    const size_t routing_count = db.get_routing_layer_list().size();
    const size_t cut_count = db.get_cut_layer_list().size();
    std::vector<int64_t> counts(routing_count + cut_count, 0);
    auto* sums = counts.data();
#pragma omp parallel for schedule(dynamic, 1) reduction(+ : sums[:counts.size()])
    for (size_t i = 0; i < blocks.size() - 1; ++i) {
      for (auto it = blocks[i]; it != blocks[i + 1]; ++it) {
        for (const auto& segment : it->second) {
          const auto& a = segment.get_first();
          const auto& b = segment.get_second();
          const auto [below, above] = std::minmax({a.get_layer_idx(), b.get_layer_idx()});
          if (below == above) {
            sums[below] += RTUTIL.getManhattanDistance(a, b);
          } else {
            for (int32_t layer = below; layer < above; ++layer) {
              ++sums[routing_count + layer_via_master_list[layer].front().get_cut_layer_idx()];
            }
          }
        }
      }
    }
    int64_t length = 0;
    for (size_t i = 0; i < routing_count; ++i) {
      routing_wire_length_map[i] = double(counts[i]) / micron_dbu;
      length += counts[i];
    }
    total_wire_length = double(length) / micron_dbu;
    for (size_t i = 0; i < cut_count; ++i) {
      cut_via_num_map[i] = counts[routing_count + i];
      total_via_num += cut_via_num_map[i];
    }
  }
  for (const auto& [net_idx, patches] : db.get_net_detailed_patch_map()) {
    for (const auto& patch : patches) {
      ++routing_patch_num_map[patch.get_layer_idx()];
      ++total_patch_num;
    }
  }
  for (const Violation& violation : RTDM.getViolationList(die)) {
    if (violation.get_violation_net_set().size() >= 2) {
      continue;
    }
    within_net_routing_violation_type_num_map[violation.get_violation_shape().get_layer_idx()][GetViolationTypeName()(violation.get_violation_type())]++;
    within_net_violation_type_num_map[GetViolationTypeName()(violation.get_violation_type())]++;
    within_net_routing_violation_num_map[violation.get_violation_shape().get_layer_idx()]++;
    within_net_total_violation_num++;
  }
  for (const Violation& violation : RTDM.getViolationList(die)) {
    if (violation.get_violation_net_set().size() < 2) {
      continue;
    }
    among_net_routing_violation_type_num_map[violation.get_violation_shape().get_layer_idx()][GetViolationTypeName()(violation.get_violation_type())]++;
    among_net_violation_type_num_map[GetViolationTypeName()(violation.get_violation_type())]++;
    among_net_routing_violation_num_map[violation.get_violation_shape().get_layer_idx()]++;
    among_net_total_violation_num++;
  }
}

void ViolationReporter::printSummary()
{
  std::vector<RoutingLayer>& routing_layer_list = RTDM.getDatabase().get_routing_layer_list();
  std::vector<CutLayer>& cut_layer_list = RTDM.getDatabase().get_cut_layer_list();
  Summary& summary = RTDM.getDatabase().get_summary();

  std::map<int32_t, double>& routing_wire_length_map = summary.vr_summary.routing_wire_length_map;
  double& total_wire_length = summary.vr_summary.total_wire_length;
  std::map<int32_t, int32_t>& cut_via_num_map = summary.vr_summary.cut_via_num_map;
  int32_t& total_via_num = summary.vr_summary.total_via_num;
  std::map<int32_t, int32_t>& routing_patch_num_map = summary.vr_summary.routing_patch_num_map;
  int32_t& total_patch_num = summary.vr_summary.total_patch_num;
  std::map<int32_t, std::map<std::string, int32_t>>& within_net_routing_violation_type_num_map = summary.vr_summary.within_net_routing_violation_type_num_map;
  std::map<std::string, int32_t>& within_net_violation_type_num_map = summary.vr_summary.within_net_violation_type_num_map;
  std::map<int32_t, int32_t>& within_net_routing_violation_num_map = summary.vr_summary.within_net_routing_violation_num_map;
  int32_t& within_net_total_violation_num = summary.vr_summary.within_net_total_violation_num;
  std::map<int32_t, std::map<std::string, int32_t>>& among_net_routing_violation_type_num_map = summary.vr_summary.among_net_routing_violation_type_num_map;
  std::map<std::string, int32_t>& among_net_violation_type_num_map = summary.vr_summary.among_net_violation_type_num_map;
  std::map<int32_t, int32_t>& among_net_routing_violation_num_map = summary.vr_summary.among_net_routing_violation_num_map;
  int32_t& among_net_total_violation_num = summary.vr_summary.among_net_total_violation_num;

  fort::char_table routing_wire_length_map_table;
  {
    routing_wire_length_map_table.set_cell_text_align(fort::text_align::right);
    routing_wire_length_map_table << fort::header << "routing"
                                  << "wire_length"
                                  << "prop" << fort::endr;
    for (RoutingLayer& routing_layer : routing_layer_list) {
      routing_wire_length_map_table << routing_layer.get_layer_name() << routing_wire_length_map[routing_layer.get_layer_idx()]
                                    << RTUTIL.getPercentage(routing_wire_length_map[routing_layer.get_layer_idx()], total_wire_length) << fort::endr;
    }
    routing_wire_length_map_table << fort::header << "Total" << total_wire_length << RTUTIL.getPercentage(total_wire_length, total_wire_length) << fort::endr;
  }
  fort::char_table cut_via_num_map_table;
  {
    cut_via_num_map_table.set_cell_text_align(fort::text_align::right);
    cut_via_num_map_table << fort::header << "cut"
                          << "#via"
                          << "prop" << fort::endr;
    for (CutLayer& cut_layer : cut_layer_list) {
      cut_via_num_map_table << cut_layer.get_layer_name() << cut_via_num_map[cut_layer.get_layer_idx()]
                            << RTUTIL.getPercentage(cut_via_num_map[cut_layer.get_layer_idx()], total_via_num) << fort::endr;
    }
    cut_via_num_map_table << fort::header << "Total" << total_via_num << RTUTIL.getPercentage(total_via_num, total_via_num) << fort::endr;
  }
  fort::char_table routing_patch_num_map_table;
  {
    routing_patch_num_map_table.set_cell_text_align(fort::text_align::right);
    routing_patch_num_map_table << fort::header << "routing"
                                << "#patch"
                                << "prop" << fort::endr;
    for (RoutingLayer& routing_layer : routing_layer_list) {
      routing_patch_num_map_table << routing_layer.get_layer_name() << routing_patch_num_map[routing_layer.get_layer_idx()]
                                  << RTUTIL.getPercentage(routing_patch_num_map[routing_layer.get_layer_idx()], total_patch_num) << fort::endr;
    }
    routing_patch_num_map_table << fort::header << "Total" << total_patch_num << RTUTIL.getPercentage(total_patch_num, total_patch_num) << fort::endr;
  }
  fort::char_table within_net_routing_violation_map_table;
  {
    within_net_routing_violation_map_table.set_cell_text_align(fort::text_align::right);
    within_net_routing_violation_map_table << fort::header << "within_net";
    for (size_t i = 0; i < within_net_violation_type_num_map.size(); ++i) {
      within_net_routing_violation_map_table << fort::header << " ";
    }
    within_net_routing_violation_map_table << fort::header << " " << fort::endr;
    within_net_routing_violation_map_table << fort::header << "routing";
    for (auto& [type, num] : within_net_violation_type_num_map) {
      within_net_routing_violation_map_table << fort::header << type;
    }
    within_net_routing_violation_map_table << fort::header << "Total" << fort::endr;
    for (RoutingLayer& routing_layer : routing_layer_list) {
      within_net_routing_violation_map_table << routing_layer.get_layer_name();
      for (auto& [type, num] : within_net_violation_type_num_map) {
        within_net_routing_violation_map_table << within_net_routing_violation_type_num_map[routing_layer.get_layer_idx()][type];
      }
      within_net_routing_violation_map_table << within_net_routing_violation_num_map[routing_layer.get_layer_idx()] << fort::endr;
    }
    within_net_routing_violation_map_table << fort::header << "Total";
    for (auto& [type, num] : within_net_violation_type_num_map) {
      within_net_routing_violation_map_table << fort::header << num;
    }
    within_net_routing_violation_map_table << fort::header << within_net_total_violation_num << fort::endr;
  }
  fort::char_table among_net_routing_violation_map_table;
  {
    among_net_routing_violation_map_table.set_cell_text_align(fort::text_align::right);
    among_net_routing_violation_map_table << fort::header << "among_net";
    for (size_t i = 0; i < among_net_violation_type_num_map.size(); ++i) {
      among_net_routing_violation_map_table << fort::header << " ";
    }
    among_net_routing_violation_map_table << fort::header << " " << fort::endr;
    among_net_routing_violation_map_table << fort::header << "routing";
    for (auto& [type, num] : among_net_violation_type_num_map) {
      among_net_routing_violation_map_table << fort::header << type;
    }
    among_net_routing_violation_map_table << fort::header << "Total" << fort::endr;
    for (RoutingLayer& routing_layer : routing_layer_list) {
      among_net_routing_violation_map_table << routing_layer.get_layer_name();
      for (auto& [type, num] : among_net_violation_type_num_map) {
        among_net_routing_violation_map_table << among_net_routing_violation_type_num_map[routing_layer.get_layer_idx()][type];
      }
      among_net_routing_violation_map_table << among_net_routing_violation_num_map[routing_layer.get_layer_idx()] << fort::endr;
    }
    among_net_routing_violation_map_table << fort::header << "Total";
    for (auto& [type, num] : among_net_violation_type_num_map) {
      among_net_routing_violation_map_table << fort::header << num;
    }
    among_net_routing_violation_map_table << fort::header << among_net_total_violation_num << fort::endr;
  }
  RTUTIL.printTableList({routing_wire_length_map_table, cut_via_num_map_table, routing_patch_num_map_table});
  RTUTIL.printTableList({within_net_routing_violation_map_table});
  RTUTIL.printTableList({among_net_routing_violation_map_table});
}

void ViolationReporter::outputNetCSV()
{
  std::vector<RoutingLayer>& routing_layer_list = RTDM.getDatabase().get_routing_layer_list();
  GridMap<PlanarRect>& gcell_map = RTDM.getDatabase().get_gcell_map();
  std::string& vr_temp_directory_path = RTDM.getConfig().vr_temp_directory_path;
  int32_t output_inter_result = RTDM.getConfig().output_inter_result;
  if (!output_inter_result) {
    return;
  }
  Monitor monitor;
  RTLOG.info(Loc::current(), "Starting...");

  std::vector<GridMap<std::set<int32_t>>> layer_net_map;
  layer_net_map.resize(routing_layer_list.size());
  for (GridMap<std::set<int32_t>>& net_map : layer_net_map) {
    net_map.init(gcell_map.get_x_size(), gcell_map.get_y_size());
  }
  Die& die = RTDM.getDatabase().get_die();
  ScaleAxis& gcell_axis = RTDM.getDatabase().get_gcell_axis();
  int32_t detection_distance = RTDM.getDatabase().get_detection_distance();
  for (auto& [net_idx, segment_list] : RTDM.getDatabase().get_net_detailed_result_map()) {
    for (Segment<LayerCoord>& segment : segment_list) {
      for (NetShape& net_shape : RTDM.getNetDetailedShapeList(net_idx, segment)) {
        PlanarRect real_rect = RTUTIL.getEnlargedRect(net_shape, detection_distance);
        if (!RTUTIL.hasRegularRect(real_rect, die.get_real_rect())) {
          continue;
        }
        PlanarRect grid_rect = RTUTIL.getClosedGCellGridRect(RTUTIL.getRegularRect(real_rect, die.get_real_rect()), gcell_axis);
        for (int32_t x = grid_rect.get_ll_x(); x <= grid_rect.get_ur_x(); x++) {
          for (int32_t y = grid_rect.get_ll_y(); y <= grid_rect.get_ur_y(); y++) {
            layer_net_map[net_shape.get_layer_idx()][x][y].insert(net_idx);
          }
        }
      }
    }
  }
  for (auto& [net_idx, patch_list] : RTDM.getDatabase().get_net_detailed_patch_map()) {
    for (EXTLayerRect& patch : patch_list) {
      PlanarRect real_rect = RTUTIL.getEnlargedRect(patch.get_real_rect(), detection_distance);
      if (!RTUTIL.hasRegularRect(real_rect, die.get_real_rect())) {
        continue;
      }
      PlanarRect grid_rect = RTUTIL.getClosedGCellGridRect(RTUTIL.getRegularRect(real_rect, die.get_real_rect()), gcell_axis);
      for (int32_t x = grid_rect.get_ll_x(); x <= grid_rect.get_ur_x(); x++) {
        for (int32_t y = grid_rect.get_ll_y(); y <= grid_rect.get_ur_y(); y++) {
          layer_net_map[patch.get_layer_idx()][x][y].insert(net_idx);
        }
      }
    }
  }
  for (RoutingLayer& routing_layer : routing_layer_list) {
    std::ofstream* net_csv_file = RTUTIL.getOutputFileStream(RTUTIL.getString(vr_temp_directory_path, "net_map_", routing_layer.get_layer_name(), ".csv"));
    GridMap<std::set<int32_t>>& net_map = layer_net_map[routing_layer.get_layer_idx()];
    for (int32_t y = net_map.get_y_size() - 1; y >= 0; y--) {
      for (int32_t x = 0; x < net_map.get_x_size(); x++) {
        RTUTIL.pushStream(net_csv_file, net_map[x][y].size(), ",");
      }
      RTUTIL.pushStream(net_csv_file, "\n");
    }
    RTUTIL.closeFileStream(net_csv_file);
  }
  RTLOG.info(Loc::current(), "Completed", monitor.getStatsInfo());
}

void ViolationReporter::outputViolationCSV()
{
  std::vector<RoutingLayer>& routing_layer_list = RTDM.getDatabase().get_routing_layer_list();
  GridMap<PlanarRect>& gcell_map = RTDM.getDatabase().get_gcell_map();
  std::string& vr_temp_directory_path = RTDM.getConfig().vr_temp_directory_path;
  int32_t output_inter_result = RTDM.getConfig().output_inter_result;
  if (!output_inter_result) {
    return;
  }
  Monitor monitor;
  RTLOG.info(Loc::current(), "Starting...");

  std::vector<GridMap<int32_t>> layer_violation_map;
  layer_violation_map.resize(routing_layer_list.size());
  for (GridMap<int32_t>& violation_map : layer_violation_map) {
    violation_map.init(gcell_map.get_x_size(), gcell_map.get_y_size());
  }
  for (const Violation& violation : RTDM.getViolationList(RTDM.getDatabase().get_die())) {
    const PlanarRect& grid_rect = violation.get_violation_shape().get_grid_rect();
    for (int32_t x = grid_rect.get_ll_x(); x <= grid_rect.get_ur_x(); x++) {
      for (int32_t y = grid_rect.get_ll_y(); y <= grid_rect.get_ur_y(); y++) {
        layer_violation_map[violation.get_violation_shape().get_layer_idx()][x][y]++;
      }
    }
  }
  for (RoutingLayer& routing_layer : routing_layer_list) {
    std::ofstream* violation_csv_file
        = RTUTIL.getOutputFileStream(RTUTIL.getString(vr_temp_directory_path, "violation_map_", routing_layer.get_layer_name(), ".csv"));
    GridMap<int32_t>& violation_map = layer_violation_map[routing_layer.get_layer_idx()];
    for (int32_t y = violation_map.get_y_size() - 1; y >= 0; y--) {
      for (int32_t x = 0; x < violation_map.get_x_size(); x++) {
        RTUTIL.pushStream(violation_csv_file, violation_map[x][y], ",");
      }
      RTUTIL.pushStream(violation_csv_file, "\n");
    }
    RTUTIL.closeFileStream(violation_csv_file);
  }
  RTLOG.info(Loc::current(), "Completed", monitor.getStatsInfo());
}

#endif

#if 1  // debug

void ViolationReporter::debugPlotVRModel(std::string flag)
{
  ScaleAxis& gcell_axis = RTDM.getDatabase().get_gcell_axis();
  Die& die = RTDM.getDatabase().get_die();
  std::vector<RoutingLayer>& routing_layer_list = RTDM.getDatabase().get_routing_layer_list();
  std::string& vr_temp_directory_path = RTDM.getConfig().vr_temp_directory_path;

  int32_t point_size = 5;

  GPGDS gp_gds;

  // base_region
  {
    GPStruct base_region_struct("base_region");
    GPBoundary gp_boundary;
    gp_boundary.set_layer_idx(0);
    gp_boundary.set_data_type(0);
    gp_boundary.set_rect(die.get_real_rect());
    base_region_struct.push(gp_boundary);
    gp_gds.addStruct(base_region_struct);
  }

  // gcell_axis
  {
    GPStruct gcell_axis_struct("gcell_axis");
    std::vector<int32_t> gcell_x_list = RTUTIL.getScaleList(die.get_real_ll_x(), die.get_real_ur_x(), gcell_axis.get_x_grid_list());
    std::vector<int32_t> gcell_y_list = RTUTIL.getScaleList(die.get_real_ll_y(), die.get_real_ur_y(), gcell_axis.get_y_grid_list());
    for (int32_t x : gcell_x_list) {
      GPPath gp_path;
      gp_path.set_layer_idx(0);
      gp_path.set_data_type(1);
      gp_path.set_segment(x, die.get_real_ll_y(), x, die.get_real_ur_y());
      gcell_axis_struct.push(gp_path);
    }
    for (int32_t y : gcell_y_list) {
      GPPath gp_path;
      gp_path.set_layer_idx(0);
      gp_path.set_data_type(1);
      gp_path.set_segment(die.get_real_ll_x(), y, die.get_real_ur_x(), y);
      gcell_axis_struct.push(gp_path);
    }
    gp_gds.addStruct(gcell_axis_struct);
  }

  // track_axis_struct
  {
    GPStruct track_axis_struct("track_axis_struct");
    for (RoutingLayer& routing_layer : routing_layer_list) {
      std::vector<int32_t> x_list = RTUTIL.getScaleList(die.get_real_ll_x(), die.get_real_ur_x(), routing_layer.getXTrackGridList());
      std::vector<int32_t> y_list = RTUTIL.getScaleList(die.get_real_ll_y(), die.get_real_ur_y(), routing_layer.getYTrackGridList());
      for (int32_t x : x_list) {
        GPPath gp_path;
        gp_path.set_data_type(static_cast<int32_t>(GPDataType::kAxis));
        gp_path.set_segment(x, die.get_real_ll_y(), x, die.get_real_ur_y());
        gp_path.set_layer_idx(RTGP.getGDSIdxByRouting(routing_layer.get_layer_idx()));
        track_axis_struct.push(gp_path);
      }
      for (int32_t y : y_list) {
        GPPath gp_path;
        gp_path.set_data_type(static_cast<int32_t>(GPDataType::kAxis));
        gp_path.set_segment(die.get_real_ll_x(), y, die.get_real_ur_x(), y);
        gp_path.set_layer_idx(RTGP.getGDSIdxByRouting(routing_layer.get_layer_idx()));
        track_axis_struct.push(gp_path);
      }
    }
    gp_gds.addStruct(track_axis_struct);
  }

  // fixed_rect
  auto& type_layer_fixed_rect_rtree_map = RTDM.getDatabase().get_type_layer_fixed_rect_rtree_map();
  for (bool is_routing : {false, true}) {
    for (auto& [layer_idx, fixed_rect_rtree] : type_layer_fixed_rect_rtree_map[is_routing]) {
      std::map<int32_t, GPStruct> net_fixed_rect_struct_map;
      for (const auto& [rect, net_fixed_rect] : fixed_rect_rtree) {
        auto [net_idx, fixed_rect] = net_fixed_rect;
        auto struct_iter = net_fixed_rect_struct_map.try_emplace(net_idx, RTUTIL.getString("fixed_rect(net_", net_idx, ")")).first;
        GPBoundary gp_boundary;
        gp_boundary.set_data_type(static_cast<int32_t>(GPDataType::kShape));
        gp_boundary.set_rect(fixed_rect->get_real_rect());
        gp_boundary.set_layer_idx(is_routing ? RTGP.getGDSIdxByRouting(layer_idx) : RTGP.getGDSIdxByCut(layer_idx));
        struct_iter->second.push(gp_boundary);
      }
      for (auto& [net_idx, fixed_rect_struct] : net_fixed_rect_struct_map) {
        gp_gds.addStruct(fixed_rect_struct);
      }
    }
  }

  // access_point
  for (auto& [net_idx, access_point_set] : RTDM.getNetAccessPointMap(die)) {
    GPStruct access_point_struct(RTUTIL.getString("access_point(net_", net_idx, ")"));
    for (AccessPoint* access_point : access_point_set) {
      int32_t x = access_point->get_real_x();
      int32_t y = access_point->get_real_y();

      GPBoundary access_point_boundary;
      access_point_boundary.set_layer_idx(RTGP.getGDSIdxByRouting(access_point->get_layer_idx()));
      access_point_boundary.set_data_type(static_cast<int32_t>(GPDataType::kAccessPoint));
      access_point_boundary.set_rect(x - point_size, y - point_size, x + point_size, y + point_size);
      access_point_struct.push(access_point_boundary);
    }
    gp_gds.addStruct(access_point_struct);
  }

  // routing result
  for (auto& [net_idx, segments] : RTDM.getDatabase().get_net_detailed_result_map()) {
    if (segments.empty()) {
      continue;
    }
    GPStruct detailed_result_struct(RTUTIL.getString("detailed_result(net_", net_idx, ")"));
    for (auto& segment : segments) {
      for (NetShape& net_shape : RTDM.getNetDetailedShapeList(net_idx, segment)) {
        GPBoundary gp_boundary;
        gp_boundary.set_data_type(static_cast<int32_t>(GPDataType::kDetailedPath));
        gp_boundary.set_rect(net_shape.get_rect());
        if (net_shape.get_is_routing()) {
          gp_boundary.set_layer_idx(RTGP.getGDSIdxByRouting(net_shape.get_layer_idx()));
        } else {
          gp_boundary.set_layer_idx(RTGP.getGDSIdxByCut(net_shape.get_layer_idx()));
        }
        detailed_result_struct.push(gp_boundary);
      }
    }
    gp_gds.addStruct(detailed_result_struct);
  }

  // routing patch
  for (const auto& [net_idx, patches] : RTDM.getDatabase().get_net_detailed_patch_map()) {
    if (patches.empty()) {
      continue;
    }
    GPStruct detailed_patch_struct(RTUTIL.getString("detailed_patch(net_", net_idx, ")"));
    for (const auto& patch : patches) {
      GPBoundary gp_boundary;
      gp_boundary.set_data_type(static_cast<int32_t>(GPDataType::kPatch));
      gp_boundary.set_rect(patch.get_real_rect());
      gp_boundary.set_layer_idx(RTGP.getGDSIdxByRouting(patch.get_layer_idx()));
      detailed_patch_struct.push(gp_boundary);
    }
    gp_gds.addStruct(detailed_patch_struct);
  }

  // violation
  {
    for (const Violation& violation : RTDM.getViolationList(die)) {
      if (violation.get_violation_net_set().size() >= 2) {
        continue;
      }
      GPStruct within_net_violation_struct(RTUTIL.getString("within_net_violation_", GetViolationTypeName()(violation.get_violation_type())));
      const EXTLayerRect& violation_shape = violation.get_violation_shape();

      GPBoundary gp_boundary;
      gp_boundary.set_data_type(static_cast<int32_t>(GPDataType::kPatchViolation));
      gp_boundary.set_rect(violation_shape.get_real_rect());
      if (violation.get_is_routing()) {
        gp_boundary.set_layer_idx(RTGP.getGDSIdxByRouting(violation_shape.get_layer_idx()));
      } else {
        gp_boundary.set_layer_idx(RTGP.getGDSIdxByCut(violation_shape.get_layer_idx()));
      }
      within_net_violation_struct.push(gp_boundary);
      gp_gds.addStruct(within_net_violation_struct);
    }
    for (const Violation& violation : RTDM.getViolationList(die)) {
      if (violation.get_violation_net_set().size() < 2) {
        continue;
      }
      GPStruct among_net_violation_struct(RTUTIL.getString("among_net_violation_", GetViolationTypeName()(violation.get_violation_type())));
      const EXTLayerRect& violation_shape = violation.get_violation_shape();

      GPBoundary gp_boundary;
      gp_boundary.set_data_type(static_cast<int32_t>(GPDataType::kPatchViolation));
      gp_boundary.set_rect(violation_shape.get_real_rect());
      if (violation.get_is_routing()) {
        gp_boundary.set_layer_idx(RTGP.getGDSIdxByRouting(violation_shape.get_layer_idx()));
      } else {
        gp_boundary.set_layer_idx(RTGP.getGDSIdxByCut(violation_shape.get_layer_idx()));
      }
      among_net_violation_struct.push(gp_boundary);
      gp_gds.addStruct(among_net_violation_struct);
    }
  }

  std::string gds_file_path = RTUTIL.getString(vr_temp_directory_path, flag, "_vr_model.gds");
  RTGP.plot(gp_gds, gds_file_path);
}

#endif

}  // namespace irt

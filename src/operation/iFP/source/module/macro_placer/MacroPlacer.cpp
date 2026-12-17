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
//
// See the Mulan PSL v2 for more details.
// ***************************************************************************************
#include "MacroPlacer.hpp"

#include <algorithm>
#include <chrono>

#include "DataManager.hpp"
#include "FPInterface.hpp"
#include "Logger.hpp"
#include "MPPlacementUtil.hpp"
#include "Monitor.hpp"
#include "Utility.hpp"

namespace ifp {

// public

void MacroPlacer::initInst()
{
  if (_mp_instance == nullptr) {
    _mp_instance = new MacroPlacer();
  }
}

MacroPlacer& MacroPlacer::getInst()
{
  if (_mp_instance == nullptr) {
    FPLOG.error(Loc::current(), "The instance not initialized!");
  }
  return *_mp_instance;
}

void MacroPlacer::destroyInst()
{
  if (_mp_instance != nullptr) {
    delete _mp_instance;
    _mp_instance = nullptr;
  }
}

// Place movable macros from the analytical seed and snap them to the manufacturing grid.
void MacroPlacer::placeMacros()
{
  auto& database = FPDM.getDatabase();
  const auto& config = FPDM.getConfig();
  const auto& core = database.get_core();
  const double dbu = database.get_micron_dbu();
  auto& instances = database.get_instance_list();
  _placed_macro_list.clear();
  mp::DrcAwareOptions opts;
  auto to_um = [dbu](const PlanarRect& rect) { return mp::Box{rect.get_ll_x() / dbu, rect.get_ll_y() / dbu, rect.get_ur_x() / dbu, rect.get_ur_y() / dbu}; };
  std::vector<mp::MPMacro> macros;
  for (size_t idx = 0; idx < instances.size(); ++idx) {
    auto& cell = instances[idx];
    if (cell.is_delete_instance() || !cell.get_macro() || mp::outsideCore(cell, core)) {
      continue;
    }
    const auto& master = database.get_cell_master_map().at(cell.get_master_name());
    if (mp::isPeripheral(master)) {
      continue;
    }
    if (cell.get_fixed() && cell.get_placed()) {
      _placed_macro_list.push_back(&cell);
      const auto body = to_um(cell.get_bounding_rect());
      const bool has_halo = cell.has_imported_placement_halo();
      opts.fixed_obstacles.push_back({cell.get_name(), body, has_halo ? to_um(cell.get_imported_placement_halo_rect()) : body, has_halo});
      continue;
    }
    if (master.get_width() > core.get_width() || master.get_height() > core.get_height()) {
      FPLOG.error(Loc::current(), "Macro does not fit the input core: ", cell.get_name());
    }
    auto& macro = macros.emplace_back();
    macro.instance_idx = idx;
    macro.name = cell.get_name();
    macro.master_name = cell.get_master_name();
    macro.w = master.get_width() / dbu;
    macro.h = master.get_height() / dbu;
    macro.pin_side = mp::localPinSide(master);
  }
  if (macros.empty()) {
    if (!_placed_macro_list.empty()) {
      checkMacroInCore();
      FPLOG.info(Loc::current(), "All in-core macros are already fixed.");
    } else {
      FPLOG.info(Loc::current(), "No in-core macros to place.");
    }
    return;
  }

  const auto start = std::chrono::steady_clock::now();
  const auto macro_centers_um = mp::solveAnalyticalMacroPrior(database);
  const double solve_seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
  opts.core_um = to_um(core);
  const auto [xl, yl, xh, yh] = opts.core_um;
  for (auto& macro : macros) {
    auto found = macro_centers_um.find(macro.name);
    auto [cx, cy] = found == macro_centers_um.end() ? mp::Point{(xl + xh) / 2, (yl + yh) / 2} : found->second;
    macro.x = std::clamp(cx - macro.w / 2, xl, std::max(xl, xh - macro.w));
    macro.y = std::clamp(cy - macro.h / 2, yl, std::max(yl, yh - macro.h));
  }
  const auto plan = mp::deriveAdaptiveHaloAndSpacing(database, config);
  if (config.macro_adaptive_halo_spacing) {
    opts.halo_um = plan.nonpin_halo_um;
    opts.spacing_um = plan.spacing_um;
    opts.pin_halo_um = plan.pin_halo_ref_um;
    opts.edge_inset_um = plan.edge_inset_um;
  } else {
    opts.halo_um = opts.pin_halo_um = config.macro_placement_halo;
    opts.spacing_um = config.macro_spacing_micron >= 0 ? config.macro_spacing_micron : std::max(plan.row_height_um, 2 * opts.halo_um);
  }
  opts.row_height_um = plan.row_height_um;
  const auto site = database.get_site_map().find(core.get_core_site_name());
  opts.site_width_um = site != database.get_site_map().end() && site->second.get_width() > 0 ? site->second.get_width() / dbu : plan.track_pitch_um;
  opts.spacing_explicit = config.macro_spacing_micron >= 0;
  const auto groups = mp::buildMacroGroups(macros, nullptr);
  const bool has_array = std::any_of(groups.begin(), groups.end(), [&](const auto& group) { return !mp::independentArray(group, macros).empty(); });
  auto conn = mp::extractMacroConnectivity(database, 100, has_array ? 16 : 8);
  if (!opts.fixed_obstacles.empty()) {
    std::map<std::string, mp::Point> fixed_centers;
    for (const auto& obs : opts.fixed_obstacles) {
      const auto& b = obs.body_um;
      fixed_centers[obs.name] = {(b[0] + b[2]) / 2, (b[1] + b[3]) / 2};
    }
    std::set<std::string> movable;
    for (const auto& macro : macros) {
      movable.insert(macro.name);
    }
    auto add_anchor = [&](const std::string& fixed, const std::string& other, double weight) {
      if (auto it = fixed_centers.find(fixed); it != fixed_centers.end() && movable.contains(other)) {
        conn.boundary_anchors[other].push_back({fixed, it->second, 1, weight});
      }
    };
    for (const auto& [names, weight] : mp::effectiveShared(&conn)) {
      add_anchor(names.first, names.second, weight);
      add_anchor(names.second, names.first, weight);
    }
  }
  opts.connectivity = &conn;
  opts.die_um = conn.boundary_die_um;
  opts.has_die = database.get_die().get_width() > 0 && database.get_die().get_height() > 0;
  const auto result = mp::placeDrcAware(macros, opts);

  const int32_t grid = std::max(1, database.get_manufacture_grid());
  auto align = [&](double coord, int32_t low, int32_t high) {
    const int32_t value = static_cast<int32_t>(std::llround(coord * dbu));
    const auto first = static_cast<int64_t>(std::ceil(static_cast<double>(low) / grid));
    const auto last = static_cast<int64_t>(std::floor(static_cast<double>(high) / grid));
    if (first > last) {
      FPLOG.error(Loc::current(), "No legal manufacturing grid point inside core.");
    }
    return static_cast<int32_t>(grid * std::clamp<int64_t>(std::llround(static_cast<double>(value) / grid), first, last));
  };
  for (const auto& macro : result.macros) {
    auto& cell = instances[macro.instance_idx];
    const int32_t width = cell.get_width(), height = cell.get_height();
    const int32_t x_dbu = align(macro.x, core.get_ll_x(), core.get_ur_x() - width);
    const int32_t y_dbu = align(macro.y, core.get_ll_y(), core.get_ur_y() - height);
    // Clear any imported absolute halo before moving the macro.
    cell.set_has_imported_placement_halo(false);
    cell.set_coord(x_dbu, y_dbu);
    cell.set_orient(macro.orient);
    cell.set_bounding_rect(x_dbu, y_dbu, x_dbu + width, y_dbu + height);
    cell.set_placed(true);
    cell.set_fixed(true);
    cell.set_placement_updated(true);
    _placed_macro_list.push_back(&cell);
  }
  checkMacroInCore();
  FPLOG.info(Loc::current(), "Macro placement strategy: ", result.strategy, ", macros: ", macros.size(), ", arrays: ", result.array_count,
             ", regime: ", config.macro_adaptive_halo_spacing ? plan.regime : "static", ", spacing (um): ", result.used_spacing_um,
             ", halo (um): ", opts.halo_um, ", pin halo (um): ", opts.pin_halo_um, ", edge inset (um): ", opts.edge_inset_um,
             ", row aligned: ", result.row_aligned_count, ", solve time (s): ", solve_seconds);
}

// Build halos and routing blockages for placed macros and cut placement rows.
void MacroPlacer::place()
{
  Monitor monitor;
  FPLOG.info(Loc::current(), "Starting...");

  const auto& config = FPDM.getConfig();
  double placement_halo = config.macro_placement_halo;
  const double routing_halo = config.macro_routing_halo;
  FPLOG.info(Loc::current(), "placement_halo_micron: ", placement_halo);
  FPLOG.info(Loc::current(), "routing_halo_micron: ", routing_halo);
  _placed_macro_list.clear();
  for (Instance& instance : FPDM.getDatabase().get_instance_list()) {
    if (instance.get_macro() && instance.get_placed()) {
      _placed_macro_list.push_back(&instance);
    }
  }
  checkMacroPlacement();
  checkMacroInCore();
  buildMacroPlacementHalo(mp_com_param);
  buildMacroRoutingHalo(mp_com_param);
  cutRowList();

  FPLOG.info(Loc::current(), "Completed", monitor.getStatsInfo());
}

void MacroPlacer::checkMacroPlacement()
{
  std::string unplaced_macro_name_list;
  int32_t unplaced_macro_num = 0;
  for (Instance& instance : FPDM.getDatabase().get_instance_list()) {
    if (!instance.get_macro() || instance.get_placed()) {
      continue;
    }
    if (!unplaced_macro_name_list.empty()) {
      unplaced_macro_name_list += ", ";
    }
    unplaced_macro_name_list += instance.get_name();
    unplaced_macro_num++;
  }

  if (unplaced_macro_num > 0) {
    FPLOG.error(Loc::current(), "Found ", unplaced_macro_num, " unplaced macro(s): ", unplaced_macro_name_list,
                ". Please place all macros before running iFP!");
  }
}

void MacroPlacer::checkMacroInCore()
{
  Core& core = FPDM.getDatabase().get_core();
  for (Instance* instance_ptr : _placed_macro_list) {
    Instance& instance = *instance_ptr;
    PlanarRect& macro_rect = instance.get_bounding_rect();
    if (core.get_ll_x() <= macro_rect.get_ll_x() && macro_rect.get_ur_x() <= core.get_ur_x() && core.get_ll_y() <= macro_rect.get_ll_y()
        && macro_rect.get_ur_y() <= core.get_ur_y()) {
      continue;
    }
    FPLOG.error(Loc::current(), "The macro '", instance.get_name(), "' is placed outside core!");
  }
}

void MacroPlacer::buildMacroPlacementHalo(MPComParam& mp_com_param)
{
  Database& database = FPDM.getDatabase();
  int32_t halo = FPUTIL.transMicronToDBU(mp_com_param.get_placement_halo_micron(), database.get_micron_dbu());
  for (Instance* instance_ptr : _placed_macro_list) {
    Instance& instance = *instance_ptr;
    PlanarRect& macro_rect = instance.get_bounding_rect();
    instance.get_placement_halo_rect().set_rect(macro_rect.get_ll_x() - halo, macro_rect.get_ll_y() - halo, macro_rect.get_ur_x() + halo,
                                                macro_rect.get_ur_y() + halo);
  }
}

void MacroPlacer::buildMacroRoutingHalo(MPComParam& mp_com_param)
{
  Database& database = FPDM.getDatabase();
  int32_t halo = FPUTIL.transMicronToDBU(mp_com_param.get_routing_halo_micron(), database.get_micron_dbu());
  for (Instance* instance_ptr : _placed_macro_list) {
    Instance& instance = *instance_ptr;
    PlanarRect& macro_rect = instance.get_bounding_rect();
    instance.get_routing_halo_rect().set_rect(macro_rect.get_ll_x() - halo, macro_rect.get_ll_y() - halo, macro_rect.get_ur_x() + halo,
                                              macro_rect.get_ur_y() + halo);
  }
}

void MacroPlacer::cutRowList()
{
  Database& database = FPDM.getDatabase();
  std::vector<Row> cut_row_list;
  int32_t min_channel_width = getMinPGChannelWidth();
  for (Row& row : database.get_row_list()) {
    cutRow(row, cut_row_list);
  }
  int32_t removed_row_num = 0;
  double removed_area = 0.0;
  std::vector<Row> usable_row_list;
  for (const Row& row : cut_row_list) {
    if (row.get_width() >= min_channel_width) {
      usable_row_list.push_back(row);
      continue;
    }
    for (const Instance& instance : database.get_instance_list()) {
      if (!instance.get_placed() || instance.get_macro() || instance.is_delete_instance()) {
        continue;
      }
      const PlanarRect& rect = instance.get_bounding_rect();
      if (row.get_ll_x() < rect.get_ur_x() && rect.get_ll_x() < row.get_ur_x() && row.get_ll_y() < rect.get_ur_y()
          && rect.get_ll_y() < row.get_ur_y()) {
        FPLOG.error(Loc::current(), "Cannot remove unpowerable row '", row.get_name(), "': it contains placed instance '", instance.get_name(), "'.");
      }
    }
    removed_row_num++;
    removed_area += (row.get_width() / 1.0 / database.get_micron_dbu()) * (row.get_height() / 1.0 / database.get_micron_dbu());
  }
  if (removed_row_num > 0) {
    FPLOG.warn(Loc::current(), "Removed ", removed_row_num, " macro-cut row fragment(s), area=", removed_area,
               " um^2: narrower than the configured two-net PG channel (", min_channel_width, " DBU). No physical cells or rails will be placed there.");
  }
  reportMissingRowIntervals(usable_row_list);
  if (!cut_row_list.empty() && usable_row_list.empty()) {
    FPLOG.error(Loc::current(), "No usable rows remain after reserving the configured PG channel.");
  }
  database.set_row_list(usable_row_list);
  database.set_new_row_list(usable_row_list);
}

int32_t MacroPlacer::getMinPGChannelWidth()
{
  if (_placed_macro_list.empty()) {
    return 0;
  }
  Database& database = FPDM.getDatabase();
  Config& config = FPDM.getConfig();
  int32_t channel_width = INT32_MAX;
  for (const PGStripe& stripe : config.pg_stripe_list) {
    auto layer_iter = database.get_routing_layer_name_to_idx_map().find(stripe.get_layer_name());
    if (layer_iter == database.get_routing_layer_name_to_idx_map().end()) {
      continue;
    }
    const RoutingLayer& layer = database.get_routing_layer_list()[layer_iter->second];
    if (layer.get_prefer_direction() != Direction::kVertical || stripe.get_width_micron() <= 0.0) {
      continue;
    }
    for (const PGRail& rail : config.pg_rail_list) {
      for (const PGLayerPair& pair : config.pg_layer_pair_list) {
        if (!((pair.get_first_layer_name() == rail.get_layer_name() && pair.get_second_layer_name() == layer.get_name())
              || (pair.get_second_layer_name() == rail.get_layer_name() && pair.get_first_layer_name() == layer.get_name()))) {
          continue;
        }
        int32_t width = FPUTIL.transMicronToDBU(stripe.get_width_micron(), database.get_micron_dbu());
        width = std::max(width, FPI.getPGViaMinSize(rail.get_layer_name(), layer.get_name()).first);
        int32_t spacing = std::max(0, layer.get_spacing());
        channel_width = std::min(channel_width, FPUTIL.alignUp(2 * width + spacing, std::max(1, database.get_manufacture_grid())));
      }
    }
  }
  return channel_width == INT32_MAX ? 0 : channel_width;
}

void MacroPlacer::cutRow(Row& row, std::vector<Row>& cut_row_list)
{
  std::vector<std::pair<int32_t, int32_t>> blockage_interval_list = getRowBlockageIntervalList(row);
  if (blockage_interval_list.empty()) {
    cut_row_list.push_back(row);
    return;
  }

  int32_t current_x = row.get_ll_x();
  int32_t cut_row_idx = 0;
  for (std::pair<int32_t, int32_t>& blockage_interval : blockage_interval_list) {
    if (blockage_interval.second <= current_x) {
      continue;
    }
    if (blockage_interval.first > current_x) {
      addCutRow(row, cut_row_list, current_x, blockage_interval.first, cut_row_idx++);
    }
    current_x = std::max(current_x, blockage_interval.second);
    if (current_x >= row.get_ur_x()) {
      return;
    }
  }
  if (current_x < row.get_ur_x()) {
    addCutRow(row, cut_row_list, current_x, row.get_ur_x(), cut_row_idx);
  }
}

std::vector<std::pair<int32_t, int32_t>> MacroPlacer::getRowBlockageIntervalList(Row& row)
{
  Database& database = FPDM.getDatabase();
  Site& site = database.get_site_map()[row.get_site_name()];
  std::vector<std::pair<int32_t, int32_t>> blockage_interval_list;

  int32_t rail_margin = 0;
  for (const PGRail& pg_rail : FPDM.getConfig().pg_rail_list) {
    int32_t rail_width = FPUTIL.transMicronToDBU(pg_rail.get_width_micron(), database.get_micron_dbu());
    if (rail_width > 0) {
      rail_margin = std::max(rail_margin, rail_width / 2 + 1);
    }
  }

  for (Instance* instance_ptr : _placed_macro_list) {
    Instance& instance = *instance_ptr;
    PlanarRect& placement_halo_rect = instance.get_placement_halo_rect();
    if (row.get_ur_y() + rail_margin <= placement_halo_rect.get_ll_y()
        || placement_halo_rect.get_ur_y() <= row.get_ll_y() - rail_margin) {
      continue;
    }
    int32_t site_origin_x = row.get_site_origin_x();
    int32_t start_x = std::max(row.get_ll_x(), site_origin_x + FPUTIL.alignDown(placement_halo_rect.get_ll_x() - site_origin_x, site.get_width()));
    int32_t end_x = std::min(row.get_ur_x(), site_origin_x + FPUTIL.alignUp(placement_halo_rect.get_ur_x() - site_origin_x, site.get_width()));
    if (start_x < end_x) {
      blockage_interval_list.emplace_back(start_x, end_x);
    }
  }
  std::sort(blockage_interval_list.begin(), blockage_interval_list.end(),
            [](const std::pair<int32_t, int32_t>& first, const std::pair<int32_t, int32_t>& second) { return first.first < second.first; });
  return blockage_interval_list;
}

void MacroPlacer::addCutRow(Row& row, std::vector<Row>& cut_row_list, int32_t start_x, int32_t end_x, int32_t cut_row_idx)
{
  Row cut_row;
  cut_row.set_name(row.get_name() + "_" + std::to_string(cut_row_idx));
  cut_row.set_site_name(row.get_site_name());
  cut_row.set_site_origin_x(row.get_site_origin_x());
  cut_row.set_y(row.get_y());
  cut_row.set_orient(row.get_orient());
  cut_row.set_rect(start_x, row.get_ll_y(), end_x, row.get_ur_y());
  cut_row_list.push_back(cut_row);
}

void MacroPlacer::reportMissingRowIntervals(const std::vector<Row>& usable_row_list)
{
  std::map<int32_t, int32_t> missing_row_y_to_ur_y_map;
  for (const Row& row : FPDM.getDatabase().get_row_list()) {
    auto row_iter = missing_row_y_to_ur_y_map.emplace(row.get_y(), row.get_ur_y()).first;
    row_iter->second = std::max(row_iter->second, row.get_ur_y());
  }
  for (const Row& row : usable_row_list) {
    missing_row_y_to_ur_y_map.erase(row.get_y());
  }
  if (missing_row_y_to_ur_y_map.empty()) {
    return;
  }

  std::stringstream missing_y_intervals;
  for (auto row_iter = missing_row_y_to_ur_y_map.begin(); row_iter != missing_row_y_to_ur_y_map.end();) {
    int32_t start_y = row_iter->first;
    int32_t end_y = row_iter->second;
    int32_t row_y_num = 1;
    if (row_iter != missing_row_y_to_ur_y_map.begin()) {
      missing_y_intervals << ", ";
    }
    ++row_iter;
    while (row_iter != missing_row_y_to_ur_y_map.end() && row_iter->first == end_y) {
      end_y = row_iter->second;
      row_y_num++;
      ++row_iter;
    }
    missing_y_intervals << "[" << start_y << "," << end_y << ") (" << row_y_num << " row y-level(s))";
  }
  FPLOG.warn(Loc::current(), "Sparse row grid: ", missing_row_y_to_ur_y_map.size(),
             " original row y-level(s) lost all usable fragments after macro cutting/PG-channel pruning. Missing y intervals (DBU, [begin,end)): ",
             missing_y_intervals.str(),
             ". Downstream placement/sizing must support sparse physical row indices; no dummy rows were inserted and surviving rows were not compacted.");
}

// private

MacroPlacer* MacroPlacer::_mp_instance = nullptr;

}  // namespace ifp

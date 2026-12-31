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
#include "RowBlockage.hpp"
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

void mp::configureMacroSpacing(DrcAwareOptions& opts, const AdaptiveHaloPlan& plan, const Config& config)
{
  if (config.macro_adaptive_halo_spacing) {
    opts.halo_um = plan.nonpin_halo_um;
    opts.spacing_um = plan.spacing_um;
    opts.pin_halo_um = plan.pin_halo_ref_um;
    opts.edge_inset_um = plan.edge_inset_um;
  } else {
    opts.halo_um = opts.pin_halo_um = std::max(0.0, config.macro_placement_halo);
    opts.spacing_um = config.macro_spacing_micron >= 0 ? config.macro_spacing_micron : std::max(plan.row_height_um, 2 * opts.halo_um);
  }
  opts.row_height_um = plan.row_height_um;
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
      FPLOG.errorWithCode(Logger::kInfeasible, Loc::current(), "Macro does not fit the input core: ", cell.get_name());
    }
    auto& macro = macros.emplace_back();
    macro.instance_idx = idx;
    macro.name = cell.get_name();
    macro.master_name = cell.get_master_name();
    macro.w = master.get_width() / dbu;
    macro.h = master.get_height() / dbu;
    macro.pin_side = mp::localPinSide(master);
    macro.pin_count = master.get_signal_pin_count();
    macro.sym_x = master.get_symmetry_x();
    macro.sym_y = master.get_symmetry_y();
    macro.sym_r90 = master.get_symmetry_r90();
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

  opts.core_um = to_um(core);
  const auto plan = mp::deriveAdaptiveHaloAndSpacing(database, config);
  mp::configureMacroSpacing(opts, plan, config);
  opts.grid = mp::PlacementGrid{database.get_micron_dbu(), std::max(1, database.get_manufacture_grid())};
  opts.spacing_explicit = config.macro_spacing_micron >= 0;
  mp::populateMacroRoutingCapacities(database, config, plan, macros, opts);
  double solve_seconds = 0;
  auto conn = mp::prepareMacroPlacement(database, macros, opts.core_um, solve_seconds);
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
        conn.boundary_anchors[other].push_back({fixed, it->second, 1, weight, mp::AnchorKind::kFixedMacro});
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
  const auto buffer_access = mp::buildBufferAccessContext(database, config, plan, mp::minPGChannelWidth(database, config));
  std::string reach_source;
  opts.buffer_reach_um = mp::resolveBufferReach(config, plan, &reach_source);
  opts.buffer_access = buffer_access.get();
  const auto place_start = std::chrono::steady_clock::now();
  mp::DrcAwareResult result;
  try {
    result = mp::placeDrcAware(macros, opts);
  } catch (const mp::InfeasiblePlacement& e) {
    throw ecos::diag::NativeToolError(Logger::kInfeasible, ecc::NativeOperation::nameOr("iFP"), e.what());
  }
  const double place_seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - place_start).count();

  for (size_t i = 0; i < result.macros.size(); ++i) {
    const auto& macro = result.macros[i];
    auto& cell = instances[macro.instance_idx];
    const bool was_placed = cell.get_placed();
    const int32_t width = cell.get_width(), height = cell.get_height();
    const bool rotated_90 = macro.orient == PlacementOrientation::kW || macro.orient == PlacementOrientation::kE
                            || macro.orient == PlacementOrientation::kFW || macro.orient == PlacementOrientation::kFE;
    const int32_t bbox_w = rotated_90 ? height : width;
    const int32_t bbox_h = rotated_90 ? width : height;
    const auto [x_dbu, y_dbu] = result.coordinates_dbu.at(i);
    // Clear any imported absolute halo before moving the macro.
    cell.set_has_imported_placement_halo(false);
    cell.set_coord(x_dbu, y_dbu);
    cell.set_orient(macro.orient);
    cell.set_bounding_rect(x_dbu, y_dbu, x_dbu + bbox_w, y_dbu + bbox_h);
    cell.set_placed(true);
    cell.set_fixed(true);
    cell.set_placement_updated(true);
    FPI.refreshPlacedMacroPinShapes(cell, was_placed);
    _placed_macro_list.push_back(&cell);
  }
  checkMacroInCore();
  const auto eval_start = std::chrono::steady_clock::now();
  const auto access = mp::evaluateBufferAccess(result.macros, *buffer_access, opts.buffer_reach_um.value_or(0.0), true);
  const double eval_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - eval_start).count();
  const std::string worst_name = access.worst_macro_index >= 0 && access.worst_macro_index < static_cast<int>(result.macros.size())
                                     ? result.macros[access.worst_macro_index].name
                                     : "none";
  FPLOG.info(Loc::current(), "Macro placement strategy: ", result.strategy, ", macros: ", macros.size(), ", arrays: ", result.array_count,
             ", regime: ", config.macro_adaptive_halo_spacing ? plan.regime : "static", ", spacing (um): ", result.used_spacing_um,
             ", halo (um): ", opts.halo_um, ", pin halo (um): ", opts.pin_halo_um, ", edge inset (um): ", opts.edge_inset_um,
             ", row aligned: ", result.row_aligned_count, ", solve time (s): ", solve_seconds, ", place time (s): ", place_seconds);
  FPLOG.info(Loc::current(), "Macro buffer access (estimated): reach (um): ", opts.buffer_reach_um.value_or(0.0), " (", reach_source,
             "), max distance (um): ", access.max_distance_um, ", p95 distance (um): ", access.p95_distance_um, ", excess: ", access.excess,
             ", violating: ", access.violating_count, ", worst macro: ", worst_name, ", bands: ", access.band_count,
             ", has capacity: ", access.has_capacity ? "true" : "false", ", eval time (ms): ", eval_ms);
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
    if (instance.get_macro() && instance.get_placed() && !instance.is_delete_instance()) {
      _placed_macro_list.push_back(&instance);
    }
  }
  checkMacroPlacement();
  checkMacroInCore();
  auto& database = FPDM.getDatabase();
  mp::AdaptiveHaloPlan plan;
  if (config.macro_adaptive_halo_spacing || config.macro_dynamic_halo) {
    plan = mp::deriveAdaptiveHaloAndSpacing(database, config);
    if (config.macro_adaptive_halo_spacing) {
      placement_halo = plan.nonpin_halo_um;
      FPLOG.info(Loc::current(), "Macro halo regime: ", plan.regime, ", halo (um): ", plan.nonpin_halo_um, ", spacing (um): ", plan.spacing_um);
    } else {
      plan.nonpin_halo_um = config.macro_placement_halo;
    }
  }
  buildMacroHalos(placement_halo, routing_halo);
  if (config.macro_dynamic_halo) {
    for (const auto& [idx, rect] : mp::computeDynamicMacroHalos(database, config, plan)) {
      database.get_instance_list()[idx].set_placement_halo_rect(rect);
    }
  }
  database.get_macro_routing_blockage_list().clear();
  if (config.macro_sole_layer_blockage) {
    database.get_macro_routing_blockage_list() = mp::computeSoleLayerBlockages(database, config);
  }
  cutRowList(&plan);

  FPLOG.info(Loc::current(), "Completed", monitor.getStatsInfo());
}

void MacroPlacer::checkMacroPlacement()
{
  std::string unplaced_macro_name_list;
  int32_t unplaced_macro_num = 0;
  for (Instance& instance : FPDM.getDatabase().get_instance_list()) {
    if (!instance.get_macro() || instance.get_placed() || instance.is_delete_instance()) {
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
  for (size_t i = 0; i < _placed_macro_list.size(); ++i) {
    const Instance& macro = *_placed_macro_list[i];
    const auto& rect = macro.get_bounding_rect();
    if (rect.get_ll_x() < core.get_ll_x() || rect.get_ur_x() > core.get_ur_x() || rect.get_ll_y() < core.get_ll_y() || rect.get_ur_y() > core.get_ur_y()) {
      FPLOG.error(Loc::current(), "The macro '", macro.get_name(), "' is placed outside core!");
    }
    for (size_t j = 0; j < i; ++j) {
      const auto& other = _placed_macro_list[j]->get_bounding_rect();
      if (rect.get_ll_x() < other.get_ur_x() && other.get_ll_x() < rect.get_ur_x() && rect.get_ll_y() < other.get_ur_y()
          && other.get_ll_y() < rect.get_ur_y()) {
        FPLOG.error(Loc::current(), "Overlapping macros '", macro.get_name(), "' and '", _placed_macro_list[j]->get_name(), "'.");
      }
    }
  }
}

void MacroPlacer::buildMacroHalos(double placement_halo, double routing_halo)
{
  auto halo_dbu = [](double micron) {
    const double dbu = std::round(micron * FPDM.getDatabase().get_micron_dbu());
    if (!std::isfinite(dbu)) {
      FPLOG.error(Loc::current(), "Non-finite macro halo.");
    }
    return static_cast<int64_t>(std::clamp(dbu, 0.0, static_cast<double>(UINT32_MAX)));
  };
  auto expand = [](const PlanarRect& rect, int64_t margin) {
    return PlanarRect(std::max<int64_t>(INT32_MIN, rect.get_ll_x() - margin), std::max<int64_t>(INT32_MIN, rect.get_ll_y() - margin),
                      std::min<int64_t>(INT32_MAX, rect.get_ur_x() + margin), std::min<int64_t>(INT32_MAX, rect.get_ur_y() + margin));
  };
  const auto placement = halo_dbu(placement_halo);
  const auto routing = halo_dbu(routing_halo);
  for (auto* macro : _placed_macro_list) {
    if (macro->has_imported_placement_halo()) {
      macro->set_placement_halo_rect(macro->get_imported_placement_halo_rect());
    } else {
      macro->set_placement_halo_rect(expand(macro->get_bounding_rect(), placement));
    }
    macro->set_routing_halo_rect(expand(macro->get_bounding_rect(), routing));
  }
}

void MacroPlacer::checkPlacedCells(const std::vector<Row>& usable_rows)
{
  // Check continuous coverage over the full cell height, including missing y levels.
  std::map<int32_t, std::vector<const Row*>> rows;
  for (const auto& row : usable_rows) {
    rows[row.get_ll_y()].push_back(&row);
  }
  for (auto& [y, fragments] : rows) {
    std::sort(fragments.begin(), fragments.end(), [](auto* a, auto* b) { return a->get_ll_x() < b->get_ll_x(); });
  }
  const auto& database = FPDM.getDatabase();
  const auto& core = database.get_core();
  for (const auto& cell : database.get_instance_list()) {
    if (!cell.get_placed() || cell.get_macro() || cell.is_delete_instance()) {
      continue;
    }
    const auto& rect = cell.get_bounding_rect();
    // Pads abutting the die outside the core do not require a placement row.
    const bool outside
        = rect.get_ur_x() <= core.get_ll_x() || rect.get_ll_x() >= core.get_ur_x() || rect.get_ur_y() <= core.get_ll_y() || rect.get_ll_y() >= core.get_ur_y();
    if (outside) {
      auto master = database.get_cell_master_map().find(cell.get_master_name());
      if (master != database.get_cell_master_map().end() && (master->second.get_pad() || master->second.get_pad_filler() || master->second.get_corner())) {
        continue;
      }
    }
    auto level = rows.upper_bound(rect.get_ll_y());
    if (level != rows.begin()) {
      --level;
    }
    auto y = rect.get_ll_y();
    for (; level != rows.end() && level->first <= y && y < rect.get_ur_y(); ++level) {
      auto x = rect.get_ll_x();
      for (const Row* fragment : level->second) {
        if (fragment->get_ll_x() > x || fragment->get_ur_y() <= y) {
          break;
        }
        x = std::max(x, fragment->get_ur_x());
        if (x >= rect.get_ur_x()) {
          y = fragment->get_ur_y();
          break;
        }
      }
    }
    if (y < rect.get_ur_y()) {
      FPLOG.error(Loc::current(), "Cannot remove row region at y=", y, " because it contains placed instance '", cell.get_name(), "'.");
    }
  }
}

void MacroPlacer::cutRowList(const mp::AdaptiveHaloPlan* halo_plan)
{
  Database& database = FPDM.getDatabase();
  std::vector<PlanarRect> halos;
  for (auto* macro : _placed_macro_list) {
    halos.push_back(macro->get_placement_halo_rect());
  }
  const int32_t min_channel_width = _placed_macro_list.empty() ? 0 : mp::minPGChannelWidth(database, FPDM.getConfig());
  int32_t removed_row_num = 0;
  double removed_area = 0.0;
  std::vector<Row> usable_row_list;
  for (const auto& row : database.get_row_list()) {
    auto blocked = rowBlockages(row, halos);
    const bool cut = !blocked.empty();
    int32_t index = 0;
    for (const auto& [start, end] : freeIntervals(row.get_ll_x(), row.get_ur_x(), std::move(blocked))) {
      Row fragment = row;
      if (cut) {
        fragment.set_name(row.get_name() + "_" + std::to_string(index++));
        fragment.set_rect(start, row.get_ll_y(), end, row.get_ur_y());
      }
      if (fragment.get_width() >= min_channel_width) {
        usable_row_list.push_back(std::move(fragment));
      } else {
        ++removed_row_num;
        const double dbu = database.get_micron_dbu();
        removed_area += (fragment.get_width() / dbu) * (fragment.get_height() / dbu);
      }
    }
  }
  checkPlacedCells(usable_row_list);
  if (removed_row_num > 0) {
    FPLOG.warn(Loc::current(), "Removed ", removed_row_num, " macro-cut row fragment(s), area=", removed_area,
               " um^2: narrower than the configured two-net PG channel (", min_channel_width, " DBU). No physical cells or rails will be placed there.");
  }
  reportMissingRowIntervals(usable_row_list);
  if (!database.get_row_list().empty() && usable_row_list.empty()) {
    FPLOG.errorWithCode(Logger::kInfeasible, Loc::current(), "No usable rows remain after reserving the configured PG channel.");
  }
  std::shared_ptr<const mp::BufferAccessContext> buffer_access;
  std::optional<double> reach_um;
  std::string reach_source;
  if (!_placed_macro_list.empty() && !usable_row_list.empty() && database.get_micron_dbu() > 0) {
    const auto& config = FPDM.getConfig();
    const double dbu = static_cast<double>(database.get_micron_dbu());
    mp::AdaptiveHaloPlan plan = halo_plan ? *halo_plan : mp::AdaptiveHaloPlan{};
    if (plan.row_height_um <= 0.0) {
      plan.row_height_um = usable_row_list.front().get_height() / dbu;
    }
    // Build buffer-access context from uncut rows before updating database row_list.
    buffer_access = mp::buildBufferAccessContext(database, config, plan, min_channel_width);
    reach_um = mp::resolveBufferReach(config, plan, &reach_source);
  }
  database.set_row_list(usable_row_list);
  database.set_new_row_list(usable_row_list);

  if (buffer_access) {
    const double dbu = static_cast<double>(database.get_micron_dbu());
    mp::Macros placed_macros;
    placed_macros.reserve(_placed_macro_list.size());
    const auto& instances = database.get_instance_list();
    for (const auto* cell : _placed_macro_list) {
      if (mp::outsideCore(*cell, database.get_core())) {
        continue;
      }
      auto master = database.get_cell_master_map().find(cell->get_master_name());
      if (master != database.get_cell_master_map().end() && mp::isPeripheral(master->second)) {
        continue;
      }
      const auto& rect = cell->get_bounding_rect();
      mp::MPMacro macro;
      if (!instances.empty() && cell >= instances.data() && cell < instances.data() + instances.size()) {
        macro.instance_idx = static_cast<int>(cell - instances.data());
      }
      macro.name = cell->get_name();
      macro.master_name = cell->get_master_name();
      macro.x = rect.get_ll_x() / dbu;
      macro.y = rect.get_ll_y() / dbu;
      macro.w = rect.get_width() / dbu;
      macro.h = rect.get_height() / dbu;
      macro.orient = cell->get_orient();
      if (master != database.get_cell_master_map().end()) {
        macro.pin_side = mp::localPinSide(master->second);
        macro.pin_count = master->second.get_signal_pin_count();
      }
      placed_macros.push_back(std::move(macro));
    }
    if (!placed_macros.empty()) {
      const auto actual = mp::evaluateBufferAccessOnRows(placed_macros, usable_row_list, database, *buffer_access, reach_um.value_or(0.0), true);
      const std::string worst_name = actual.worst_macro_index >= 0 && actual.worst_macro_index < static_cast<int>(placed_macros.size())
                                         ? placed_macros[actual.worst_macro_index].name
                                         : "none";
      FPLOG.info(Loc::current(), "Macro buffer access (actual rows): reach (um): ", reach_um.value_or(0.0), " (", reach_source,
                 "), max distance (um): ", actual.max_distance_um, ", p95 distance (um): ", actual.p95_distance_um, ", excess: ", actual.excess,
                 ", violating: ", actual.violating_count, ", worst macro: ", worst_name, ", bands: ", actual.band_count,
                 ", has capacity: ", actual.has_capacity ? "true" : "false");
      if (!actual.has_capacity || actual.violating_count > 0) {
        FPLOG.warn(Loc::current(), actual.violating_count, " macro(s) exceed buffer reach ", reach_um.value_or(0.0),
                   " um on usable rows (max=", actual.max_distance_um, " um, worst=", worst_name, ").");
      }
    }
  }
}

int32_t mp::minPGChannelWidth(const Database& database, const Config& config)
{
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
        const int64_t grid = std::max(1, database.get_manufacture_grid());
        const int64_t channel = (2LL * width + spacing + grid - 1) / grid * grid;
        if (channel >= INT32_MAX) {
          FPLOG.error(Loc::current(), "PG channel exceeds the supported DBU range.");
        }
        channel_width = std::min(channel_width, static_cast<int32_t>(channel));
      }
    }
  }
  return channel_width == INT32_MAX ? 0 : channel_width;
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

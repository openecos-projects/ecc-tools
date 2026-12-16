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

#include "DataManager.hpp"
#include "FPInterface.hpp"
#include "Logger.hpp"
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

// function

void MacroPlacer::place()
{
  Monitor monitor;
  FPLOG.info(Loc::current(), "Starting...");

  MPComParam mp_com_param;
  setMPComParam(mp_com_param);
  _placed_macro_list.clear();
  for (Instance& instance : FPDM.getDatabase().get_instance_list()) {
    if (instance.get_macro() && instance.get_placed() && !instance.is_delete_instance()) {
      _placed_macro_list.push_back(&instance);
    }
  }
  checkMacroPlacement();
  checkMacroInCore();
  buildMacroHalos(mp_com_param);
  cutRowList();

  FPLOG.info(Loc::current(), "Completed", monitor.getStatsInfo());
}

void MacroPlacer::setMPComParam(MPComParam& mp_com_param)
{
  mp_com_param.set_placement_halo_micron(FPDM.getConfig().macro_placement_halo);
  mp_com_param.set_routing_halo_micron(FPDM.getConfig().macro_routing_halo);
  FPLOG.info(Loc::current(), "placement_halo_micron: ", mp_com_param.get_placement_halo_micron());
  FPLOG.info(Loc::current(), "routing_halo_micron: ", mp_com_param.get_routing_halo_micron());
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

void MacroPlacer::buildMacroHalos(const MPComParam& param)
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
  const auto placement = halo_dbu(param.get_placement_halo_micron());
  const auto routing = halo_dbu(param.get_routing_halo_micron());
  for (auto* macro : _placed_macro_list) {
    macro->set_placement_halo_rect(expand(macro->get_bounding_rect(), placement));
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

void MacroPlacer::cutRowList()
{
  Database& database = FPDM.getDatabase();
  std::vector<PlanarRect> halos;
  for (auto* macro : _placed_macro_list) {
    halos.push_back(macro->get_placement_halo_rect());
  }
  const int32_t min_channel_width = getMinPGChannelWidth();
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

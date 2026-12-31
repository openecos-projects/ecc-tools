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
#include "DetailedRouter.hpp"

#include <algorithm>
#include <atomic>
#include <bit>
#include <cassert>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <exception>
#include <limits>
#include <mutex>
#include <span>
#include <string_view>
#include <tuple>
#include <type_traits>

#include "DRBox.hpp"
#include "DRBoxGraph.hpp"
#include "DRBoxId.hpp"
#include "DRCEngine.hpp"
#include "DRConnectivity.hpp"
#include "DRIterParam.hpp"
#include "DRNet.hpp"
#include "DetourStat.hpp"
#include "GDSPlotter.hpp"
#include "Monitor.hpp"
#include "PatchGeometry.hpp"
#include "PlanarCoord.hpp"
#include "RTInterface.hpp"
#include "Utility.hpp"
#include "refinement/DRRefinement.hpp"

namespace irt {

void DRLayerHeuristic::prepare(std::span<const DRLayerGrid> layers, double prefer, double non_prefer, double via)
{
  const std::array rates{prefer, non_prefer, via};
  if (_nz == layers.size() && _rates == rates)
    return;
  _nz = layers.size();
  _rates = rates;
  _table.assign(_nz * _nz, {});
  const bool nonnegative = prefer >= 0 && non_prefer >= 0 && via >= 0;
  _via = nonnegative ? via : 0;
  _min_wire = nonnegative ? std::min(prefer, non_prefer) : 0;
  if (!nonnegative || non_prefer < prefer)
    return;

  // Precompute minimum wire/via costs over every contiguous layer interval.
  for (size_t lo = 0; lo < _nz; ++lo) {
    double cx = non_prefer, cy = non_prefer;
    bool planar = false;
    for (size_t hi = lo; hi < _nz; ++hi) {
      if (layers[hi].param.routing_hv) {
        planar = true;
        if (layers[hi].param.prefer_horizontal)
          cx = prefer;
        if (layers[hi].param.prefer_vertical)
          cy = prefer;
      }
      if (!planar)
        continue;
      for (size_t z = lo; z <= hi; ++z) {
        for (size_t t = z; t <= hi; ++t) {
          _table[z * _nz + t].add({cx, cy, via * (2 * (hi - lo) - (t - z))});
        }
      }
    }
  }
  for (size_t z = 0; z < _nz; ++z) {
    for (size_t t = 0; t < z; ++t)
      _table[z * _nz + t] = _table[t * _nz + z];
  }
}

namespace {

void ensureFixedEnvironment(DRBox& box);

uint64_t nextDRCEnvironmentKey()
{
  static std::atomic<uint64_t> next{1};
  return next.fetch_add(1, std::memory_order_relaxed);
}

}  // namespace

// public

void DetailedRouter::initInst()
{
  if (_dr_instance == nullptr) {
    _dr_instance = new DetailedRouter();
  }
}

DetailedRouter& DetailedRouter::getInst()
{
  if (_dr_instance == nullptr) {
    RTLOG.error(Loc::current(), "The instance not initialized!");
  }
  return *_dr_instance;
}

void DetailedRouter::destroyInst()
{
  if (_dr_instance != nullptr) {
    delete _dr_instance;
    _dr_instance = nullptr;
  }
}

// function

bool DetailedRouter::route()
{
  return route({});
}

bool DetailedRouter::route(const DRCheckpointOptions& checkpoints)
{
  Monitor monitor;
  RTLOG.info(Loc::current(), "Starting...");
  const bool resume = checkpoints.resume_after != DRCheckpointStage::kNone;
  DRModel dr_model = initDRModel(resume);
  bool completed = routeDRModel(dr_model, checkpoints);
  RTLOG.info(Loc::current(), completed ? "Completed" : "Stopped early", monitor.getStatsInfo());
  return completed;
}

// private

DetailedRouter* DetailedRouter::_dr_instance = nullptr;

void DRModel::unlockConflictPin(int32_t net_idx, int32_t pin_idx)
{
  if (net_idx < 0 || size_t(net_idx) >= _dr_net_list.size()) {
    return;
  }
  const auto& pins = _dr_net_list[net_idx].get_dr_pin_list();
  if (pin_idx < 0 || size_t(pin_idx) >= pins.size()) {
    return;
  }
  const auto& conflict = pins[pin_idx].get_conflict_candidate_access_point_list();
  if (conflict.empty() || !_unlocked_conflict_pins.emplace(net_idx, pin_idx).second) {
    return;
  }
  for (const auto& ap : pins[pin_idx].get_candidate_access_point_list()) {
    if (std::ranges::none_of(conflict, [&](const auto& alt) { return alt.getRealLayerCoord() == ap.getRealLayerCoord(); })) {
      auto [it, inserted] = _combined_candidates.try_emplace({net_idx, pin_idx}, conflict);
      it->second.push_back(ap);
    }
  }
}

void DRModel::unlockViolationPins()
{
  for (const auto& violation : get_curr_result().get_route_violation_list()) {
    if (!isPinAccessViolation(violation.get_violation_type()))
      continue;
    const auto pitch = RTDM.getViolationPitch(violation);
    for (int32_t net : violation.get_violation_net_set()) {
      if (net < 0 || size_t(net) >= get_dr_net_list().size())
        continue;
      for (const auto& pin : get_dr_net_list()[net].get_dr_pin_list()) {
        if ((!pin.get_is_core() && !pin.get_is_macro()) || pin.get_conflict_candidate_access_point_list().empty()
            || isConflictPinUnlocked(net, pin.get_pin_idx()))
          continue;
        std::vector<AccessPoint> storage;
        for (const auto& ap : getResultPinCandidates(*this, get_curr_result(), net, pin, storage)) {
          const auto& point = ap.get_real_coord();
          if (nearPinAccess(violation.get_violation_shape().get_real_rect(), {point, point}, pitch)) {
            unlockConflictPin(net, pin.get_pin_idx());
            break;
          }
        }
      }
    }
  }
}

DRModel DetailedRouter::initDRModel(bool resume)
{
  std::vector<Net>& net_list = RTDM.getDatabase().get_net_list();

  if (!resume && RTDM.hasFixedCuts()) {
#pragma omp parallel for schedule(static)
    for (Net& net : net_list) {
      for (Pin& pin : net.get_pin_list()) {
        auto& conflict = pin.get_conflict_candidate_access_point_list();
        if (!conflict.empty()) {
          auto last = std::remove_if(std::next(conflict.begin()), conflict.end(),
                                     [&](AccessPoint& ap) { return !RTDM.filterAccessPointVias(net.get_net_idx(), ap, pin.get_is_core()); });
          conflict.erase(last, conflict.end());
          if (conflict.size() == 1)
            conflict.clear();
        }
        auto& candidates = pin.get_candidate_access_point_list();
        if (candidates.empty()) {
          continue;
        }
        const size_t early = pin.get_early_candidate_access_point_count();
        size_t kept = 1;
        size_t kept_early = early > 0 ? 1 : 0;
        for (size_t i = 1; i < candidates.size(); ++i) {
          if (!RTDM.filterAccessPointVias(net.get_net_idx(), candidates[i], pin.get_is_core())) {
            continue;
          }
          if (kept != i) {
            candidates[kept] = std::move(candidates[i]);
          }
          ++kept;
          kept_early += i < early;
        }
        candidates.resize(kept >= 2 ? kept : 0);
        pin.set_early_candidate_access_point_count(kept >= 2 ? kept_early : 0);
      }
    }
  }

  DRModel dr_model;
  auto& dr_net_list = dr_model.get_dr_net_list();
  dr_net_list.reserve(net_list.size());
  for (Net& net : net_list) {
    dr_net_list.emplace_back();
    DRNet& dr_net = dr_net_list.back();
    dr_net.set_net_idx(net.get_net_idx());
    dr_net.set_connect_type(net.get_connect_type());
    dr_net.get_dr_pin_list().reserve(net.get_pin_list().size());
    for (Pin& pin : net.get_pin_list()) {
      dr_net.get_dr_pin_list().emplace_back(&pin);
      if (pin.get_is_core() && pin.get_pa_conflict_risk() && !pin.get_conflict_candidate_access_point_list().empty()) {
        dr_model.unlockConflictPin(net.get_net_idx(), pin.get_pin_idx());
      }
    }
  }

  if (!resume) {
    auto& db = RTDM.getDatabase();
    dr_model.get_curr_result().bumpGeometryVersion();
    dr_model.get_curr_result().get_net_detailed_result_map() = std::move(db.get_net_detailed_result_map());
    dr_model.get_curr_result().get_net_detailed_patch_map() = std::move(db.get_net_detailed_patch_map());
    dr_model.get_curr_result().get_route_violation_list() = RTDM.getViolationList(db.get_die());
  }
  return dr_model;
}

void DetailedRouter::setDRIterParam(DRModel& dr_model, int32_t iter, DRIterParam& dr_iter_param)
{
  dr_model.set_iter(iter);
  RTLOG.info(Loc::current(), "prefer_wire_unit: ", dr_iter_param.get_prefer_wire_unit());
  RTLOG.info(Loc::current(), "non_prefer_wire_unit: ", dr_iter_param.get_non_prefer_wire_unit());
  RTLOG.info(Loc::current(), "off_track_wire_unit: ", dr_iter_param.get_off_track_wire_unit());
  RTLOG.info(Loc::current(), "bend_unit: ", dr_iter_param.get_bend_unit());
  RTLOG.info(Loc::current(), "via_unit: ", dr_iter_param.get_via_unit());
  RTLOG.info(Loc::current(), "size: ", dr_iter_param.get_size());
  RTLOG.info(Loc::current(), "offset: ", dr_iter_param.get_offset_x());
  if (dr_iter_param.get_offset_y() != dr_iter_param.get_offset_x()) {
    RTLOG.info(Loc::current(), "offset_y: ", dr_iter_param.get_offset_y());
  }
  RTLOG.info(Loc::current(), "schedule_interval: ", dr_iter_param.get_schedule_interval());
  RTLOG.info(Loc::current(), "fixed_rect_unit: ", dr_iter_param.get_fixed_rect_unit());
  RTLOG.info(Loc::current(), "routed_rect_unit: ", dr_iter_param.get_routed_rect_unit());
  RTLOG.info(Loc::current(), "violation_unit: ", dr_iter_param.get_violation_unit());
  RTLOG.info(Loc::current(), "max_routed_times: ", dr_iter_param.get_max_routed_times());
  RTLOG.info(Loc::current(), "max_candidate_patch_num: ", dr_iter_param.get_max_candidate_patch_num());
  RTLOG.info(Loc::current(), "all_violation_update: ", dr_iter_param.get_all_violation_update());
  RTLOG.info(Loc::current(), "reroute_clean_box: ", dr_iter_param.get_reroute_clean_box());
  dr_model.set_dr_iter_param(dr_iter_param);
}

void DetailedRouter::initDRBoxMap(DRModel& dr_model)
{
  ScaleAxis& gcell_axis = RTDM.getDatabase().get_gcell_axis();
  DRIterParam& dr_iter_param = dr_model.get_dr_iter_param();

  int32_t size = dr_iter_param.get_size();
  int32_t offset_x = dr_iter_param.get_offset_x();
  int32_t offset_y = dr_iter_param.get_offset_y();
  if (size <= 0 || offset_x < 0 || offset_y < 0) {
    RTLOG.error(Loc::current(), "The detailed routing box size or offset is invalid! size: ", size, ", offset: ", offset_x, ", offset_y: ", offset_y);
  }
  offset_x %= size;
  offset_y %= size;

  // collect x/y gcell scale list
  int32_t x_gcell_num = 0;
  for (const ScaleGrid& x_grid : gcell_axis.get_x_grid_list()) {
    x_gcell_num += x_grid.get_step_num();
  }
  std::vector<int32_t> x_scale_list;
  x_scale_list.push_back(0);
  for (int32_t x_scale = offset_x; x_scale <= x_gcell_num; x_scale += size) {
    x_scale_list.push_back(x_scale);
  }
  x_scale_list.push_back(x_gcell_num);
  std::ranges::sort(x_scale_list);
  x_scale_list.erase(std::ranges::unique(x_scale_list).begin(), x_scale_list.end());

  int32_t y_gcell_num = 0;
  for (const ScaleGrid& y_grid : gcell_axis.get_y_grid_list()) {
    y_gcell_num += y_grid.get_step_num();
  }
  std::vector<int32_t> y_scale_list;
  y_scale_list.push_back(0);
  for (int32_t y_scale = offset_y; y_scale <= y_gcell_num; y_scale += size) {
    y_scale_list.push_back(y_scale);
  }
  y_scale_list.push_back(y_gcell_num);
  std::ranges::sort(y_scale_list);
  y_scale_list.erase(std::ranges::unique(y_scale_list).begin(), y_scale_list.end());

  // init dr box map
  GridMap<DRBox>& dr_box_map = dr_model.get_dr_box_map();
  int32_t x_box_num = static_cast<int32_t>(x_scale_list.size()) - 1;
  int32_t y_box_num = static_cast<int32_t>(y_scale_list.size()) - 1;
  dr_box_map.init(x_box_num, y_box_num);
  for (int32_t x = 0; x < dr_box_map.get_x_size(); x++) {
    for (int32_t y = 0; y < dr_box_map.get_y_size(); y++) {
      int32_t grid_ll_x = x_scale_list[x];
      int32_t grid_ll_y = y_scale_list[y];
      int32_t grid_ur_x = x_scale_list[x + 1] - 1;
      int32_t grid_ur_y = y_scale_list[y + 1] - 1;

      PlanarRect box_real_rect = RTUTIL.getRealRectByGCell(PlanarCoord(grid_ll_x, grid_ll_y), PlanarCoord(grid_ur_x, grid_ur_y), gcell_axis);

      DRBox& dr_box = dr_box_map[x][y];

      EXTPlanarRect dr_box_rect;
      dr_box_rect.set_real_rect(box_real_rect);
      dr_box_rect.set_grid_rect(RTUTIL.getOpenGCellGridRect(box_real_rect, gcell_axis));
      dr_box.set_box_rect(dr_box_rect);
      dr_box.set_dr_box_id(DRBoxId(x, y));
      dr_box.set_dr_iter_param(&dr_iter_param);
      dr_box.set_initial_routing(dr_model.get_initial_routing());
      dr_box.set_dirty(false);
    }
  }

  // build box idx
  GridMap<PlanarRect>& gcell_map = RTDM.getDatabase().get_gcell_map();
  std::vector<int32_t> gcell_x_box_idx_list(gcell_map.get_x_size(), -1);
  std::vector<int32_t> gcell_y_box_idx_list(gcell_map.get_y_size(), -1);
  for (int32_t x = 0; x < dr_box_map.get_x_size(); x++) {
    for (int32_t grid_x = x_scale_list[x]; grid_x < x_scale_list[x + 1]; grid_x++) {
      gcell_x_box_idx_list[grid_x] = x;
    }
  }
  for (int32_t y = 0; y < dr_box_map.get_y_size(); y++) {
    for (int32_t grid_y = y_scale_list[y]; grid_y < y_scale_list[y + 1]; grid_y++) {
      gcell_y_box_idx_list[grid_y] = y;
    }
  }
  dr_model.set_gcell_x_box_idx_list(gcell_x_box_idx_list);
  dr_model.set_gcell_y_box_idx_list(gcell_y_box_idx_list);
}

void DetailedRouter::buildBoxSchedule(DRModel& dr_model)
{
  GridMap<DRBox>& dr_box_map = dr_model.get_dr_box_map();
  int32_t schedule_interval = dr_model.get_dr_iter_param().get_schedule_interval();
  if (schedule_interval <= 0) {
    RTLOG.error(Loc::current(), "The detailed routing schedule interval is invalid: ", schedule_interval);
  }

  std::vector<std::vector<DRBoxId>>& dr_box_id_list_list = dr_model.get_dr_box_id_list_list();
  dr_box_id_list_list.clear();
  int32_t x_start_num = std::min(schedule_interval, dr_box_map.get_x_size());
  int32_t y_start_num = std::min(schedule_interval, dr_box_map.get_y_size());
  dr_box_id_list_list.reserve(x_start_num * y_start_num);
  for (int32_t start_x = 0; start_x < x_start_num; start_x++) {
    for (int32_t start_y = 0; start_y < y_start_num; start_y++) {
      std::vector<DRBoxId>& dr_box_id_list = dr_box_id_list_list.emplace_back();
      for (int32_t x = start_x; x < dr_box_map.get_x_size(); x += schedule_interval) {
        for (int32_t y = start_y; y < dr_box_map.get_y_size(); y += schedule_interval) {
          dr_box_id_list.emplace_back(x, y);
        }
      }
    }
  }
}

void DetailedRouter::pruneAbnormalPatch(DRModel& dr_model, const DRMiddleRepairScope* scope)
{
  if (dr_model.get_dr_iter_param().get_reroute_clean_box()) {
    return;
  }

  auto& result = dr_model.get_curr_result();
  const bool initial_routing = dr_model.get_initial_routing();
  const auto& violation_list = result.get_route_violation_list();
  if (!initial_routing && violation_list.empty()) {
    return;
  }

  auto& database = RTDM.getDatabase();
  const int32_t detection_distance = database.get_detection_distance();
  const int32_t layer_num = static_cast<int32_t>(database.get_routing_layer_list().size());
  std::vector<bgi::rtree<BGRectInt, bgi::quadratic<16>>> violation_trees;
  if (!initial_routing) {
    std::vector<std::vector<BGRectInt>> layer_rects(layer_num);
    for (const Violation& violation : violation_list) {
      const auto& shape = violation.get_violation_shape();
      const int64_t layer_idx = shape.get_layer_idx();
      const int64_t end_layer = std::min<int64_t>(layer_num, layer_idx + (violation.get_is_routing() ? 1 : 2));
      const BGRectInt query_rect = RTUTIL.convertToBGRectInt(RTUTIL.getEnlargedRect(shape.get_real_rect(), detection_distance));
      for (int64_t layer = std::max<int64_t>(0, layer_idx); layer < end_layer; ++layer) {
        layer_rects[layer].push_back(query_rect);
      }
    }
    if (std::ranges::all_of(layer_rects, [](const auto& rects) { return rects.empty(); })) {
      return;
    }
    violation_trees.reserve(layer_num);
    for (const auto& rects : layer_rects) {
      violation_trees.emplace_back(rects.begin(), rects.end());
    }
  }

  size_t removed_patch_num = 0;
  size_t deferred_patch_num = 0;
  for (auto& [net_idx, patch_list] : result.get_net_detailed_patch_map()) {
    if (!database.get_region_route().isActiveNet(net_idx)) {
      continue;
    }
    removed_patch_num += std::erase_if(patch_list, [&](const EXTLayerRect& patch) {
      const int32_t layer = patch.get_layer_idx();
      if (!initial_routing && (layer < 0 || layer >= layer_num || violation_trees[layer].empty())) {
        return false;
      }
      if (!isAbnormalPatch(patch)) {
        return false;
      }
      if (!initial_routing) {
        const auto& tree = violation_trees[layer];
        if (tree.qbegin(bgi::intersects(RTUTIL.convertToBGRectInt(patch.get_real_rect()))) == tree.qend()) {
          return false;
        }
      }
      if (!touchesMiddleRepairScope(dr_model, patch.get_real_rect(), scope)) {
        ++deferred_patch_num;
        return false;
      }
      PlanarRect dirty_rect = RTUTIL.getEnlargedRect(patch.get_real_rect(), detection_distance);
      for (const DRBoxId& dr_box_id : getDRBoxIdSet(dr_model, dirty_rect)) {
        dr_model.get_dr_box_map()[dr_box_id.get_x()][dr_box_id.get_y()].set_dirty(true);
      }
      return true;
    });
  }
  if (removed_patch_num > 0) {
    result.bumpGeometryVersion();
    result.invalidateFullRouteViolations();
    RTLOG.info(Loc::current(), "Removed ", removed_patch_num, " abnormal patches");
  }
  if (deferred_patch_num > 0) {
    RTLOG.info(Loc::current(), "MiddleRepair preserved ", deferred_patch_num, " outside abnormal patches");
  }
}

bool DetailedRouter::isAbnormalPatch(const EXTLayerRect& patch)
{
  RoutingLayer& routing_layer = RTDM.getDatabase().get_routing_layer_list()[patch.get_layer_idx()];
  const PlanarRect& real_rect = patch.get_real_rect();
  if (real_rect.getWidth() != routing_layer.get_min_width()) {
    return true;
  }
  return real_rect.getRectDirection(routing_layer.get_prefer_direction()) != routing_layer.get_prefer_direction();
}

namespace {

template <typename Map, typename Visit>
void visitNetEntries(Map& map, const std::vector<int32_t>* edited_nets, Visit visit)
{
  if (edited_nets) {
    for (int32_t net_idx : *edited_nets) {
      if (auto entry = map.find(net_idx); entry != map.end()) {
        visit(entry->first, entry->second);
      }
    }
  } else {
    for (auto& [net_idx, entries] : map) {
      visit(net_idx, entries);
    }
  }
}

}  // namespace

void DetailedRouter::collectGCellCuts(const std::vector<ScaleGrid>& grids, int32_t first, int32_t last, std::vector<int32_t>& cuts)
{
  cuts.clear();
  bool needs_sort = false;
  const auto append = [&](int32_t value) {
    if (cuts.empty() || cuts.back() != value) {
      needs_sort |= !cuts.empty() && cuts.back() > value;
      cuts.push_back(value);
    }
  };
  // Skip the first track when it matches the initial sentinel of -1.
  bool initial_line = true;
  for (const auto& grid : grids) {
    const int64_t start = grid.get_start_line();
    const int64_t step = grid.get_step_length();
    const bool skip_first = initial_line && start == -1;
    if (start > last && !skip_first) {
      break;
    }
    if (step == 0) {
      if (start > first && start < last && !skip_first) {
        append(static_cast<int32_t>(start));
      }
      initial_line = skip_first;
      continue;
    }
    const int64_t begin = std::max<int64_t>(skip_first, start > first ? 0 : (int64_t(first) - start) / step + 1);
    const int64_t end = std::min<int64_t>(grid.get_step_num(), (int64_t(last) - 1 - start) / step);
    for (int64_t i = begin; i <= end; ++i) {
      const int64_t cut = start + i * step;
      if (cut < last) {
        append(static_cast<int32_t>(cut));
      }
    }
    if (start + int64_t(grid.get_step_num()) * step > last) {
      break;
    }
    initial_line = skip_first && grid.get_step_num() == 0;
  }
  if (needs_sort) {
    std::ranges::sort(cuts);
    cuts.erase(std::unique(cuts.begin(), cuts.end()), cuts.end());
  }
  cuts.push_back(last);
}

namespace {

template <typename CollectCuts, typename Emit>
void forEachGCellSplitSegment(const Segment<LayerCoord>& segment, const ScaleAxis& axis, std::vector<int32_t>& cuts, CollectCuts collect_cuts, Emit emit)
{
  const auto& first = segment.get_first();
  const auto& second = segment.get_second();
  const bool horizontal = Utility::isHorizontal(first, second);
  if (first.get_layer_idx() != second.get_layer_idx() || (!horizontal && !Utility::isVertical(first, second))) {
    emit(segment);
    return;
  }

  int32_t lo = horizontal ? first.get_x() : first.get_y();
  int32_t hi = horizontal ? second.get_x() : second.get_y();
  Utility::swapByASC(lo, hi);
  collect_cuts(horizontal ? axis.get_x_grid_list() : axis.get_y_grid_list(), lo, hi, cuts);
  LayerCoord from = first;
  LayerCoord to = first;
  for (int32_t cut : cuts) {
    if (horizontal) {
      from.set_x(lo);
      to.set_x(cut);
    } else {
      from.set_y(lo);
      to.set_y(cut);
    }
    emit(Segment<LayerCoord>(from, to));
    lo = cut;
  }
}

}  // namespace

void DetailedRouter::splitNetResultByGCell(DRModel& dr_model, const std::vector<int32_t>* edited_nets)
{
  dr_model.get_curr_result().bumpGeometryVersion();
  dr_model.get_curr_result().invalidateFullRouteViolations();
  const auto& axis = RTDM.getDatabase().get_gcell_axis();
  auto& result_map = dr_model.get_curr_result().get_net_detailed_result_map();
  std::vector<std::vector<Segment<LayerCoord>>*> lists;
  lists.reserve(edited_nets ? edited_nets->size() : result_map.size());
  visitNetEntries(result_map, edited_nets, [&](int32_t, auto& segments) { lists.push_back(&segments); });
#pragma omp parallel
  {
    std::vector<int32_t> cuts;
#pragma omp for schedule(dynamic, 16)
    for (size_t i = 0; i < lists.size(); ++i) {
      auto& segments = *lists[i];
      std::vector<Segment<LayerCoord>> split;
      split.reserve(segments.size());
      for (const auto& segment : segments) {
        forEachGCellSplitSegment(segment, axis, cuts, collectGCellCuts, [&](const auto& piece) { split.push_back(piece); });
      }
      segments = std::move(split);
    }
  }
}

void DetailedRouter::splitNetResult(DRModel& dr_model)
{
  Monitor monitor;
  RTLOG.info(Loc::current(), "Starting...");

  const auto& axis = RTDM.getDatabase().get_gcell_axis();
  auto& boxes = dr_model.get_dr_box_map();
  auto& result = dr_model.get_curr_result();
  result.bumpGeometryVersion();
  result.invalidateFullRouteViolations();
  auto& routes = result.get_net_detailed_result_map();
  auto& patches = result.get_net_detailed_patch_map();
  const auto& x_indices = dr_model.get_gcell_x_box_idx_list();
  const auto& y_indices = dr_model.get_gcell_y_box_idx_list();

  const auto entries = [](auto& map) {
    using Entry = typename std::remove_reference_t<decltype(map)>::value_type;
    std::vector<Entry*> ordered;
    ordered.reserve(map.size());
    for (auto& entry : map) {
      ordered.push_back(&entry);
    }
    return ordered;
  };
  const auto route_entries = entries(routes);
  const auto patch_entries = entries(patches);
  const size_t range_count = std::min<size_t>(omp_get_max_threads(), std::max({size_t{1}, routes.size(), patches.size()}));
  const size_t y_size = boxes.get_y_size();
  const size_t stripe_count = std::min(range_count, std::max<size_t>(1, y_size));
  struct Stripe
  {
    std::vector<std::tuple<size_t, int32_t, Segment<LayerCoord>>> segments;
    std::vector<std::tuple<size_t, int32_t, EXTLayerRect>> patches;
  };
  std::vector<Stripe> buffers(range_count * stripe_count);

#pragma omp parallel for schedule(static) num_threads(range_count) if (range_count > 1)
  for (size_t range = 0; range < range_count; ++range) {
    std::vector<int32_t> cuts;
    const auto distribute = [&](const auto& ordered, auto emit) {
      for (size_t i = ordered.size() * range / range_count; i < ordered.size() * (range + 1) / range_count; ++i) {
        auto& [net, list] = *ordered[i];
        const auto append = [&](const PlanarCoord& center, const auto& piece, auto member) {
          const size_t x = x_indices[Utility::getGCellGridLB(center.get_x(), axis.get_x_grid_list())];
          const size_t y = y_indices[Utility::getGCellGridLB(center.get_y(), axis.get_y_grid_list())];
          auto& buffer = buffers[range * stripe_count + y * stripe_count / y_size].*member;
          buffer.emplace_back(x * y_size + y, net, piece);
        };
        for (const auto& geometry : list) {
          emit(geometry, append);
        }
        // Release each geometry vector while its map entry is still owned by one worker.
        std::remove_reference_t<decltype(list)>().swap(list);
      }
    };
    distribute(route_entries, [&](const auto& segment, auto append) {
      forEachGCellSplitSegment(segment, axis, cuts, collectGCellCuts, [&](const auto& piece) {
        const auto& a = piece.get_first();
        const auto& b = piece.get_second();
        append(PlanarCoord((a.get_x() + b.get_x()) / 2, (a.get_y() + b.get_y()) / 2), piece, &Stripe::segments);
      });
    });
    distribute(patch_entries, [](const auto& patch, auto append) { append(patch.get_real_rect().getMidPoint(), patch, &Stripe::patches); });
  }
  routes.clear();
  patches.clear();

#pragma omp parallel for schedule(static) num_threads(stripe_count) if (stripe_count > 1)
  for (size_t stripe = 0; stripe < stripe_count; ++stripe) {
    const auto insert = [&](auto& items, auto own_map) {
      for (auto& [id, net, geometry] : items) {
        auto& box = boxes[id / y_size][id % y_size];
        auto& own = own_map(box.get_curr_result());
        const auto last = own.empty() ? own.end() : std::prev(own.end());
        const auto entry = last != own.end() && last->first == net ? last : own.try_emplace(own.end(), net);
        box.markDRCCacheNetDirty(net);
        entry->second.push_back(std::move(geometry));
      }
      std::remove_reference_t<decltype(items)>().swap(items);
    };
    for (size_t range = 0; range < range_count; ++range) {
      auto& buffer = buffers[range * stripe_count + stripe];
      insert(buffer.segments, [](auto& result) -> auto& { return result.get_net_own_result_map(); });
      insert(buffer.patches, [](auto& result) -> auto& { return result.get_net_own_patch_map(); });
    }
  }
  RTLOG.info(Loc::current(), "Completed", monitor.getStatsInfo());
}

std::optional<PlanarRect> DetailedRouter::getDRBoxIndexRect(DRModel& model, const PlanarRect& rect)
{
  auto& database = RTDM.getDatabase();
  const auto& die = database.get_die().get_real_rect();
  if (!RTUTIL.hasRegularRect(rect, die)) {
    return std::nullopt;
  }
  const auto grid = RTUTIL.getClosedGCellGridRect(RTUTIL.getRegularRect(rect, die), database.get_gcell_axis());
  const auto& x = model.get_gcell_x_box_idx_list();
  const auto& y = model.get_gcell_y_box_idx_list();
  return PlanarRect(x[grid.get_ll_x()], y[grid.get_ll_y()], x[grid.get_ur_x()], y[grid.get_ur_y()]);
}

std::set<DRBoxId, CmpDRBoxId> DetailedRouter::getDRBoxIdSet(DRModel& dr_model, PlanarRect real_rect)
{
  std::set<DRBoxId, CmpDRBoxId> ids;
  if (auto indices = getDRBoxIndexRect(dr_model, real_rect)) {
    for (int32_t x = indices->get_ll_x(); x <= indices->get_ur_x(); ++x) {
      for (int32_t y = indices->get_ll_y(); y <= indices->get_ur_y(); ++y) {
        ids.emplace(x, y);
      }
    }
  }
  return ids;
}

bool hasIdenticalPinLayerFootprint(const ViaMaster& required, const ViaMaster& candidate, int32_t pin_layer_idx)
{
  const auto same_enclosure = [pin_layer_idx](const LayerRect& a, const LayerRect& b) {
    return a.get_layer_idx() == pin_layer_idx && b.get_layer_idx() == pin_layer_idx && a.get_rect() == b.get_rect();
  };
  if (required.get_cut_layer_idx() != candidate.get_cut_layer_idx()
      || (!same_enclosure(required.get_below_enclosure(), candidate.get_below_enclosure())
          && !same_enclosure(required.get_above_enclosure(), candidate.get_above_enclosure()))) {
    return false;
  }
  const auto& required_cuts = required.get_cut_shape_list();
  const auto& candidate_cuts = candidate.get_cut_shape_list();
  if (required_cuts == candidate_cuts) {
    return true;
  }
  if (required_cuts.size() != candidate_cuts.size()) {
    return false;
  }
  auto sorted_required = required_cuts;
  auto sorted_candidate = candidate_cuts;
  std::ranges::sort(sorted_required, CmpPlanarRectByXASC{});
  std::ranges::sort(sorted_candidate, CmpPlanarRectByXASC{});
  return sorted_required == sorted_candidate;
}

namespace {

bool overlapCheckRegion(int32_t layer_idx, const PlanarRect& real_rect, const std::vector<LayerRect>& check_region_list)
{
  if (check_region_list.empty()) {
    return true;
  }
  for (const LayerRect& check_region : check_region_list) {
    if (layer_idx == check_region.get_layer_idx() && RTUTIL.isClosedOverlap(real_rect, check_region)) {
      return true;
    }
  }
  return false;
}

bool isViaMasterIdxValid(const ViaMasterIdx& via_master_idx, int32_t below_layer_idx)
{
  std::vector<std::vector<ViaMaster>>& layer_via_master_list = RTDM.getDatabase().get_layer_via_master_list();
  int32_t via_idx = via_master_idx.get_via_idx();
  return via_master_idx.isValid() && via_master_idx.get_below_layer_idx() == below_layer_idx && below_layer_idx >= 0
         && below_layer_idx < static_cast<int32_t>(layer_via_master_list.size()) && via_idx >= 0
         && via_idx < static_cast<int32_t>(layer_via_master_list[below_layer_idx].size());
}

bool hasSameUndirectedEndpoints(const Segment<LayerCoord>& segment, const LayerCoord& first, const LayerCoord& second)
{
  return (segment.get_first() == first && segment.get_second() == second) || (segment.get_first() == second && segment.get_second() == first);
}

ViaMasterIdx getRequiredAPViaMasterIdx(int32_t net_idx, const AccessPoint& access_point)
{
  const std::vector<ViaMasterIdx>& candidate_via_list = access_point.get_candidate_via_list();
  if (candidate_via_list.empty()) {
    return ViaMasterIdx();
  }
  if (candidate_via_list.size() != 1) {
    RTLOG.error(Loc::current(), "The access point via master is not unique! net_idx: ", net_idx, ", pin_idx: ", access_point.get_pin_idx());
  }
  const ViaMasterIdx& via_master_idx = candidate_via_list.front();
  int32_t below_layer_idx = via_master_idx.get_below_layer_idx();
  int32_t access_layer_idx = access_point.get_layer_idx();
  if (!isViaMasterIdxValid(via_master_idx, below_layer_idx) || (access_layer_idx != below_layer_idx && access_layer_idx != below_layer_idx + 1)) {
    RTLOG.error(Loc::current(), "The access point via master is invalid or not adjacent to the access layer! net_idx: ", net_idx,
                ", pin_idx: ", access_point.get_pin_idx(), ", access_layer_idx: ", access_layer_idx, ", below_layer_idx: ", below_layer_idx,
                ", via_idx: ", via_master_idx.get_via_idx());
  }
  return via_master_idx;
}

using ViaSiteKey = std::tuple<int32_t, int32_t, int32_t>;

ViaSiteKey viaSiteKey(const LayerCoord& coord, int32_t layer)
{
  return {coord.get_x(), coord.get_y(), layer};
}

void resolveResultViaMasterIdx(const DRModel& model, int32_t net_idx, const std::vector<std::pair<ViaSiteKey, ViaMasterIdx>>& indexed_vias,
                               const std::vector<std::pair<ViaSiteKey, const AccessPoint*>>& indexed_pins, Segment<LayerCoord>& via_segment)
{
  const LayerCoord& first_coord = via_segment.get_first();
  const LayerCoord& second_coord = via_segment.get_second();
  if (first_coord.get_planar_coord() != second_coord.get_planar_coord() || std::abs(first_coord.get_layer_idx() - second_coord.get_layer_idx()) != 1) {
    RTLOG.error(Loc::current(), "The result via is not between adjacent routing layers! net_idx: ", net_idx);
  }
  int32_t below_layer_idx = std::min(first_coord.get_layer_idx(), second_coord.get_layer_idx());
  const auto key = viaSiteKey(first_coord, below_layer_idx);
  for (const auto& [site, master] : std::ranges::equal_range(indexed_vias, key, {}, &std::pair<ViaSiteKey, ViaMasterIdx>::first)) {
    if (via_segment.hasValidViaMaster() && via_segment.get_via_master_idx() != master) {
      RTLOG.error(Loc::current(), "The detailed result has conflicting via master indexes! net_idx: ", net_idx);
    }
    via_segment.set_via_master_idx(master);
  }

  const Config& config = RTDM.getConfig();
  for (const auto& [site, pin] : std::ranges::equal_range(indexed_pins, key, {}, &std::pair<ViaSiteKey, const AccessPoint*>::first)) {
    const AccessPoint& access_point = *pin;
    const auto& candidates = access_point.get_candidate_via_list();
    const auto required = std::ranges::find_if(candidates, [&](const ViaMasterIdx& index) { return index.get_below_layer_idx() == below_layer_idx; });
    if (required == candidates.end()) {
      continue;
    }
    const ViaMasterIdx access_via_master_idx = *required;
    if (!isViaMasterIdxValid(access_via_master_idx, below_layer_idx)) {
      RTLOG.error(Loc::current(), "Invalid access point via master! net_idx: ", net_idx, ", pin_idx: ", access_point.get_pin_idx());
    }
    if (via_segment.hasValidViaMaster() && via_segment.get_via_master_idx() != access_via_master_idx) {
      const auto& index = via_segment.get_via_master_idx();
      const auto& masters = RTDM.getDatabase().get_layer_via_master_list()[below_layer_idx];
      const auto* prior = model.get_curr_result().findPinOverride(net_idx, access_point.get_pin_idx());
      const bool strict = access_point.get_landing_tier() == PALandingTier::kCutInPin || model.isConflictPinUnlocked(net_idx, access_point.get_pin_idx())
                          || (prior && prior->coord == access_point.getRealLayerCoord() && prior->via_master_idx.isValid());
      if (isViaMasterIdxValid(index, below_layer_idx)
          && (std::ranges::find(candidates, index) != candidates.end()
              || (!strict
                  && ((access_point.get_layer_idx() >= config.bottom_routing_layer_idx && access_via_master_idx.get_via_idx() == 0)
                      || hasIdenticalPinLayerFootprint(masters[access_via_master_idx.get_via_idx()], masters[index.get_via_idx()],
                                                       access_point.get_layer_idx()))))) {
        continue;
      }
      RTLOG.error(Loc::current(), "The detailed result violates the access point via master constraint! net_idx: ", net_idx,
                  ", pin_idx: ", access_point.get_pin_idx(), ", below_layer_idx: ", below_layer_idx);
    }
    via_segment.set_via_master_idx(access_via_master_idx);
  }

  if (via_segment.hasValidViaMaster()) {
    return;
  }

  std::vector<std::vector<ViaMaster>>& layer_via_master_list = RTDM.getDatabase().get_layer_via_master_list();
  if (below_layer_idx < 0 || below_layer_idx >= static_cast<int32_t>(layer_via_master_list.size()) || layer_via_master_list[below_layer_idx].empty()) {
    RTLOG.error(Loc::current(), "The legacy via can not be materialized! net_idx: ", net_idx, ", below_layer_idx: ", below_layer_idx);
  }
  via_segment.set_via_master_idx(layer_via_master_list[below_layer_idx].front().get_via_master_idx());
}

}  // namespace

void DetailedRouter::routeDRBoxMap(DRModel& dr_model)
{
  Monitor monitor;
  RTLOG.info(Loc::current(), "Starting...");

  bool routed = false;
  if (dr_model.get_dr_box_id_list_list().size() > 1 && !dr_model.get_dr_iter_param().get_reroute_clean_box()) {
    routed = routeNormalBoxes(dr_model);
    if (!routed) {
      RTLOG.warn(Loc::current(), "Normal routing boundary or violation exceeded its dependencies; replaying the original color schedule");
    }
  }

  if (!routed) {
    size_t total_box_num = 0;
    for (std::vector<DRBoxId>& dr_box_id_list : dr_model.get_dr_box_id_list_list()) {
      total_box_num += dr_box_id_list.size();
    }

    size_t routed_box_num = 0;
    for (std::vector<DRBoxId>& dr_box_id_list : dr_model.get_dr_box_id_list_list()) {
      Monitor stage_monitor;
      routeDRBoxList(dr_model, dr_box_id_list);
      routed_box_num += dr_box_id_list.size();
      RTLOG.info(Loc::current(), "Routed ", routed_box_num, "/", total_box_num, "(", RTUTIL.getPercentage(routed_box_num, total_box_num), ") boxes with ",
                 getRouteViolationNum(dr_model), " violations", stage_monitor.getStatsInfo());
    }
  }

  RTLOG.info(Loc::current(), "Completed", monitor.getStatsInfo());
}

void DetailedRouter::routeDRBoxList(DRModel& dr_model, const std::vector<DRBoxId>& dr_box_id_list)
{
  GridMap<DRBox>& dr_box_map = dr_model.get_dr_box_map();

  buildNetEnvironment(dr_model, dr_box_id_list);
  buildRouteViolation(dr_model, dr_box_id_list);

#pragma omp parallel for schedule(dynamic, 1)
  for (size_t box_idx = 0; box_idx < dr_box_id_list.size(); box_idx++) {
    const DRBoxId& dr_box_id = dr_box_id_list[box_idx];
    DRBox& dr_box = dr_box_map[dr_box_id.get_x()][dr_box_id.get_y()];
    buildAccessPoint(dr_box);
    if (!dr_box.get_dr_iter_param()->get_reroute_clean_box()) {
      initDRTaskList(dr_model, dr_box);
    }
  }

  std::vector<DRBoxId> routing_order = dr_box_id_list;
  std::ranges::sort(routing_order, [&](const DRBoxId& lhs, const DRBoxId& rhs) {
    DRBox& lhs_box = dr_box_map[lhs.get_x()][lhs.get_y()];
    DRBox& rhs_box = dr_box_map[rhs.get_x()][rhs.get_y()];
    const size_t lhs_violations = lhs_box.get_curr_result().get_route_violation_list().size();
    const size_t rhs_violations = rhs_box.get_curr_result().get_route_violation_list().size();
    if (lhs_violations != rhs_violations) {
      return lhs_violations > rhs_violations;
    }
    const size_t lhs_tasks = lhs_box.get_dr_task_list().size();
    const size_t rhs_tasks = rhs_box.get_dr_task_list().size();
    if (lhs_tasks != rhs_tasks) {
      return lhs_tasks > rhs_tasks;
    }
    return CmpDRBoxId()(lhs, rhs);
  });

#pragma omp parallel for schedule(dynamic, 1)
  for (size_t box_idx = 0; box_idx < routing_order.size(); box_idx++) {
    const DRBoxId& dr_box_id = routing_order[box_idx];
    DRBox& dr_box = dr_box_map[dr_box_id.get_x()][dr_box_id.get_y()];
    routeDRBox(dr_model, dr_box);
  }
  updateRouteViolation(dr_model, dr_box_id_list);
}

void DetailedRouter::routeDRBox(DRModel& dr_model, DRBox& dr_box, DRProgressGuard* repair_progress, bool need_route_violations)
{
  if (dr_box.get_dr_iter_param()->get_reroute_clean_box()) {
    rerouteCleanDRBox(dr_model, dr_box, need_route_violations);
  } else {
    if (needRouting(dr_box)) {
      dr_box.set_dirty(true);
      buildFixedRect(dr_box);
      if (!dr_model.get_initial_routing()) {
        dr_box.get_curr_result().get_route_violation_list() = getIncrementalBoxRouteViolationList(dr_box);
        updateBestResult(dr_box);
      }
      buildDRBoxGraph(dr_model, dr_box);
      exemptPinShape(dr_model, dr_box);
      // debugPlotDRBox(dr_box, "before");
      routeDRBox(dr_box, repair_progress);
      // debugPlotDRBox(dr_box, "after");
    }
    updateBestResult(dr_box);
    selectBestResult(dr_box);
  }
  freeDRBox(dr_box);
}

void DetailedRouter::rerouteCleanDRBox(DRModel& dr_model, DRBox& dr_box, bool need_route_violations)
{
  DRBoxResult& curr_result = dr_box.get_curr_result();
  if (curr_result.get_net_own_result_map().empty() && curr_result.get_net_own_patch_map().empty()) {
    return;
  }
  const bool select_candidates = dr_box.get_dr_iter_param()->get_filter_minimal_clean_nets();
  const bool select_first = select_candidates && dr_box.get_dr_iter_param()->is_final_clean() && !need_route_violations;
  std::vector<int32_t> clean_candidates;
  const auto commit = [&](bool full) {
    const bool clean_result = full || retainCleanSubset(dr_box);
    selectBestResult(dr_box);
    if (clean_result)
      dr_box.set_dirty(true);
  };
  if (select_first) {
    initDRTaskList(dr_model, dr_box);
    clean_candidates = selectCleanCandidates(dr_box);
    if (clean_candidates.empty()) {
      dr_box.get_dr_task_list().clear();
      dr_box.get_task_order_list().clear();
      return;
    }
  }
  buildFixedRect(dr_box);
  curr_result.get_route_violation_list() = getIncrementalBoxRouteViolationList(dr_box);
  if (!curr_result.get_route_violation_list().empty()) {
    const auto frozen_nets = collectViolationNets(curr_result.get_route_violation_list());
    if (!select_first) {
      initDRTaskList(dr_model, dr_box);
      if (dr_box.get_dr_task_list().empty()) {
        return;
      }
      clean_candidates = selectCleanCandidates(dr_box);
    }
    std::erase_if(clean_candidates, [&](int32_t net_idx) { return frozen_nets.contains(net_idx); });
    if (clean_candidates.empty()) {
      return;
    }

    updateBestResult(dr_box);
    buildDRBoxGraph(dr_model, dr_box);
    exemptPinShape(dr_model, dr_box);
    for (int32_t net_idx : clean_candidates) {
      routeDRNet(dr_box, net_idx);
    }
    commit(false);
    return;
  }
  if (!select_first) {
    initDRTaskList(dr_model, dr_box);
    if (dr_box.get_dr_task_list().empty()) {
      return;
    }
    if (select_candidates) {
      clean_candidates = selectCleanCandidates(dr_box);
      if (clean_candidates.empty()) {
        return;
      }
    }
  }
  updateBestResult(dr_box);
  const auto* candidates = select_candidates ? &clean_candidates : nullptr;
  buildDRBoxGraph(dr_model, dr_box);
  exemptPinShape(dr_model, dr_box);
  commit(routeDRBox(dr_box, nullptr, candidates));
}

void DetailedRouter::updateRouteViolation(DRModel& dr_model, const std::vector<DRBoxId>& dr_box_id_list)
{
  dr_model.get_curr_result().invalidateFullRouteViolations();
  GridMap<DRBox>& dr_box_map = dr_model.get_dr_box_map();
  std::set<Violation, CmpViolation> route_violation_set(dr_model.get_curr_result().get_route_violation_list().begin(),
                                                        dr_model.get_curr_result().get_route_violation_list().end());
  for (const DRBoxId& dr_box_id : dr_box_id_list) {
    std::vector<Violation>& violation_list = dr_box_map[dr_box_id.get_x()][dr_box_id.get_y()].get_curr_result().get_route_violation_list();
    route_violation_set.insert(violation_list.begin(), violation_list.end());
    std::vector<Violation>().swap(violation_list);
  }
  dr_model.get_curr_result().get_route_violation_list().assign(route_violation_set.begin(), route_violation_set.end());
}

void DetailedRouter::freeDRBoxMap(DRModel& dr_model)
{
  dr_model.get_dr_box_map().free();
  std::vector<std::vector<DRBoxId>>().swap(dr_model.get_dr_box_id_list_list());
}

void DetailedRouter::buildFixedRect(DRBox& dr_box)
{
  dr_box.invalidateDRCCache();
  std::vector<DRFixedShape> shapes;
  RTDM.forEachFixedRect(dr_box.get_box_rect(), [&](bool is_routing, int32_t layer_idx, int32_t net_idx, EXTLayerRect* rect) {
    if (rect == nullptr || rect->get_layer_idx() != layer_idx || rect->get_real_rect().isIncorrect()) {
      RTLOG.error(Loc::current(), "Invalid fixed DR geometry on layer ", layer_idx);
    }
    shapes.push_back({net_idx, rect, is_routing});
  });
  dr_box.get_fixed_geometry().build(std::move(shapes));
}

void DetailedRouter::buildAccessPoint(DRBox& dr_box)
{
  std::map<int32_t, std::set<AccessPoint*, CmpAccessPoint>> net_access_point_map = RTDM.getNetAccessPointMap(dr_box.get_box_rect());
  RegionRoute& region_route = RTDM.getDatabase().get_region_route();
  if (region_route.get_enable()) {
    for (auto net_iter = net_access_point_map.begin(); net_iter != net_access_point_map.end();) {
      if (!region_route.isActiveNet(net_iter->first)) {
        net_iter = net_access_point_map.erase(net_iter);
      } else {
        net_iter++;
      }
    }
  }
  dr_box.set_net_access_point_map(net_access_point_map);
}

void DetailedRouter::buildNetEnvironment(DRModel& dr_model, const std::vector<DRBoxId>& dr_box_id_list)
{
  if (dr_box_id_list.empty()) {
    return;
  }
  GridMap<DRBox>& dr_box_map = dr_model.get_dr_box_map();
  GridMap<bool> active_box_map(dr_box_map.get_x_size(), dr_box_map.get_y_size(), false);
  GridMap<omp_lock_t> environment_lock_map(dr_box_map.get_x_size(), dr_box_map.get_y_size());
  for (const DRBoxId& dr_box_id : dr_box_id_list) {
    active_box_map[dr_box_id.get_x()][dr_box_id.get_y()] = true;
    omp_init_lock(&environment_lock_map[dr_box_id.get_x()][dr_box_id.get_y()]);
    DRBox& dr_box = dr_box_map[dr_box_id.get_x()][dr_box_id.get_y()];
    dr_box.invalidateDRCCache();
    dr_box.get_net_env_result_map().clear();
    dr_box.get_net_env_patch_map().clear();
  }

#pragma omp parallel for collapse(2) schedule(dynamic, 1)
  for (int32_t x = 0; x < dr_box_map.get_x_size(); x++) {
    for (int32_t y = 0; y < dr_box_map.get_y_size(); y++) {
      // Task results of active boxes are mutable and active boxes are independent in one schedule.
      if (active_box_map[x][y]) {
        continue;
      }
      DRBox& owner_box = dr_box_map[x][y];
      for (auto& [net_idx, segment_list] : owner_box.get_curr_result().get_net_own_result_map()) {
        for (Segment<LayerCoord>& segment : segment_list) {
          addNetResultToEnvironment(dr_model, active_box_map, environment_lock_map, net_idx, segment);
        }
      }
      for (auto& [net_idx, patch_list] : owner_box.get_curr_result().get_net_own_patch_map()) {
        for (EXTLayerRect& patch : patch_list) {
          addNetPatchToEnvironment(dr_model, active_box_map, environment_lock_map, net_idx, patch);
        }
      }
    }
  }
  for (const DRBoxId& dr_box_id : dr_box_id_list) {
    omp_destroy_lock(&environment_lock_map[dr_box_id.get_x()][dr_box_id.get_y()]);
  }
}

void DetailedRouter::buildDirtyNetEnvironment(DRModel& dr_model, const std::vector<DRBoxId>& dr_box_id_list)
{
  if (dr_box_id_list.empty()) {
    return;
  }
  GridMap<DRBox>& dr_box_map = dr_model.get_dr_box_map();
  GridMap<bool> active_box_map(dr_box_map.get_x_size(), dr_box_map.get_y_size(), false);
  GridMap<omp_lock_t> environment_lock_map(dr_box_map.get_x_size(), dr_box_map.get_y_size());
  for (const DRBoxId& dr_box_id : dr_box_id_list) {
    active_box_map[dr_box_id.get_x()][dr_box_id.get_y()] = true;
    omp_init_lock(&environment_lock_map[dr_box_id.get_x()][dr_box_id.get_y()]);
    DRBox& dr_box = dr_box_map[dr_box_id.get_x()][dr_box_id.get_y()];
    dr_box.invalidateDRCCache();
    dr_box.get_net_env_result_map().clear();
    dr_box.get_net_env_patch_map().clear();
  }

  std::vector<std::pair<int32_t, std::vector<Segment<LayerCoord>>*>> net_result_list;
  for (auto& [net_idx, segment_list] : dr_model.get_curr_result().get_net_detailed_result_map()) {
    net_result_list.emplace_back(net_idx, &segment_list);
  }
#pragma omp parallel for schedule(dynamic, 256)
  for (size_t i = 0; i < net_result_list.size(); i++) {
    for (Segment<LayerCoord>& segment : *net_result_list[i].second) {
      addNetResultToEnvironment(dr_model, active_box_map, environment_lock_map, net_result_list[i].first, segment);
    }
  }
  std::vector<std::pair<int32_t, std::vector<EXTLayerRect>*>> net_patch_list;
  for (auto& [net_idx, patch_list] : dr_model.get_curr_result().get_net_detailed_patch_map()) {
    net_patch_list.emplace_back(net_idx, &patch_list);
  }
#pragma omp parallel for schedule(dynamic, 256)
  for (size_t i = 0; i < net_patch_list.size(); i++) {
    for (EXTLayerRect& patch : *net_patch_list[i].second) {
      addNetPatchToEnvironment(dr_model, active_box_map, environment_lock_map, net_patch_list[i].first, patch);
    }
  }
  for (const DRBoxId& dr_box_id : dr_box_id_list) {
    omp_destroy_lock(&environment_lock_map[dr_box_id.get_x()][dr_box_id.get_y()]);
  }
}

void DetailedRouter::addNetResultToEnvironment(DRModel& dr_model, GridMap<bool>& active_box_map, GridMap<omp_lock_t>& environment_lock_map, int32_t net_idx,
                                               Segment<LayerCoord>& segment)
{
  int32_t detection_distance = RTDM.getDatabase().get_detection_distance();
  // Count each box once per segment, even when several via shapes overlap it.
  thread_local std::vector<PlanarRect> shape_boxes;
  shape_boxes.clear();
  auto& dr_box_map = dr_model.get_dr_box_map();
  const auto add_shape = [&](const PlanarRect& shape) {
    auto indices = getDRBoxIndexRect(dr_model, RTUTIL.getEnlargedRect(shape, detection_distance));
    if (!indices) {
      return;
    }
    for (int32_t x = indices->get_ll_x(); x <= indices->get_ur_x(); ++x) {
      for (int32_t y = indices->get_ll_y(); y <= indices->get_ur_y(); ++y) {
        if (!active_box_map[x][y] || std::ranges::any_of(shape_boxes, [&](const auto& prior) { return RTUTIL.isInside(prior, PlanarCoord(x, y)); })) {
          continue;
        }
        omp_set_lock(&environment_lock_map[x][y]);
        dr_box_map[x][y].get_net_env_result_map()[net_idx].push_back(&segment);
        omp_unset_lock(&environment_lock_map[x][y]);
      }
    }
    shape_boxes.push_back(*indices);
  };
  const auto& a = segment.get_first();
  const auto& b = segment.get_second();
  if (a.get_layer_idx() == b.get_layer_idx()) {
    const auto& layer = RTDM.getDatabase().get_routing_layer_list()[a.get_layer_idx()];
    add_shape(RTUTIL.getEnlargedRect(a, b, layer.get_min_width() / 2));
  } else {
    for (const auto& shape : RTDM.getNetDetailedShapeList(net_idx, segment)) {
      add_shape(shape.get_rect());
    }
  }
}

void DetailedRouter::addNetPatchToEnvironment(DRModel& dr_model, GridMap<bool>& active_box_map, GridMap<omp_lock_t>& environment_lock_map, int32_t net_idx,
                                              EXTLayerRect& patch)
{
  int32_t detection_distance = RTDM.getDatabase().get_detection_distance();
  PlanarRect real_rect = RTUTIL.getEnlargedRect(patch.get_real_rect(), detection_distance);
  GridMap<DRBox>& dr_box_map = dr_model.get_dr_box_map();
  for (const DRBoxId& dr_box_id : getDRBoxIdSet(dr_model, real_rect)) {
    if (!active_box_map[dr_box_id.get_x()][dr_box_id.get_y()]) {
      continue;
    }
    omp_set_lock(&environment_lock_map[dr_box_id.get_x()][dr_box_id.get_y()]);
    dr_box_map[dr_box_id.get_x()][dr_box_id.get_y()].get_net_env_patch_map()[net_idx].push_back(&patch);
    omp_unset_lock(&environment_lock_map[dr_box_id.get_x()][dr_box_id.get_y()]);
  }
}

namespace {

int32_t getLocalGCellIdx(int32_t real_coord, const std::vector<ScaleGrid>& grid_list, int32_t grid_ll, int32_t grid_ur)
{
  return std::clamp(RTUTIL.getGCellGridLB(real_coord, grid_list), grid_ll, grid_ur) - grid_ll;
}

std::vector<uint64_t> buildHigherSameDirLayerMask(const std::vector<RoutingLayer>& routing_layer_list, int32_t top_routing_layer_idx)
{
  std::vector<uint64_t> higher_same_dir_layer_mask(routing_layer_list.size(), 0);
  const int32_t top_guide_layer_idx
      = std::min({top_routing_layer_idx, static_cast<int32_t>(routing_layer_list.size()) - 1, std::numeric_limits<uint64_t>::digits - 1});
  for (int32_t layer_idx = 0; layer_idx < top_guide_layer_idx; ++layer_idx) {
    const Direction prefer_direction = routing_layer_list[layer_idx].get_prefer_direction();
    for (int32_t higher_layer_idx = layer_idx + 1; higher_layer_idx <= top_guide_layer_idx; ++higher_layer_idx) {
      if (routing_layer_list[higher_layer_idx].get_prefer_direction() == prefer_direction) {
        higher_same_dir_layer_mask[layer_idx] |= uint64_t{1} << higher_layer_idx;
      }
    }
  }
  return higher_same_dir_layer_mask;
}

}  // namespace

void DetailedRouter::initDRTaskList(DRModel& dr_model, DRBox& dr_box)
{
  dr_box.clear_congested_layer_guidance();
  const DRIterParam* iter_param = dr_box.get_dr_iter_param();
  const auto& violations = dr_box.get_curr_result().get_route_violation_list();
  if (iter_param == nullptr || (!dr_box.get_initial_routing() && !iter_param->get_reroute_clean_box() && violations.empty())) {
    return;
  }
  if (!iter_param->get_reroute_clean_box()) {
    dr_box.invalidateDRCCache();
  }
  const auto& config = RTDM.getConfig();
  if (!dr_box.get_initial_routing() && !iter_param->is_final_clean() && !violations.empty()) {
    const auto& routing_layer_list = RTDM.getDatabase().get_routing_layer_list();
    std::vector<size_t> layer_counts(routing_layer_list.size(), 0);
    for (const Violation& violation : violations) {
      const int64_t layer = violation.get_violation_shape().get_layer_idx();
      for (int64_t z = layer; z <= layer + !violation.get_is_routing(); ++z) {
        if (z >= 0 && static_cast<size_t>(z) < layer_counts.size()) {
          ++layer_counts[z];
        }
      }
    }
    const auto higher_same_dir_mask = buildHigherSameDirLayerMask(routing_layer_list, config.top_routing_layer_idx);
    const uint64_t lift_mask
        = selectCongestedSameDirLayerMask(layer_counts, higher_same_dir_mask, config.bottom_routing_layer_idx, config.top_routing_layer_idx);
    if (lift_mask != 0) {
      const PlanarRect& box_grid_rect = dr_box.get_box_rect().get_grid_rect();
      const PlanarRect& box_real_rect = dr_box.get_box_rect().get_real_rect();
      const int32_t gcell_x_size = box_grid_rect.getXSpan() + 1;
      const int32_t gcell_y_size = box_grid_rect.getYSpan() + 1;
      const double gcell_span_dbu
          = std::max(1.0, 0.5 * (static_cast<double>(box_real_rect.getXSpan()) / gcell_x_size + static_cast<double>(box_real_rect.getYSpan()) / gcell_y_size));
      const auto weights
          = drCongestedLayerGuidanceWeights(iter_param->get_routed_rect_unit(), iter_param->get_via_unit(), iter_param->get_prefer_wire_unit(), gcell_span_dbu);
      // Middle cleanup retains layer demotion guidance and disables new lift incentives.
      const bool allow_lift = !iter_param->get_reroute_clean_box();
      const bool use_guidance = weights.demotion_weight > 0.0 || (allow_lift && weights.lift_weight > 0.0);
      if (use_guidance) {
        dr_box.set_guide_demotion_layer_mask(lift_mask);
        dr_box.set_guide_demotion_weight(weights.demotion_weight);
        dr_box.set_gcell_size(gcell_x_size, gcell_y_size);
      }
      if (use_guidance && allow_lift) {
        dr_box.set_congested_lift_weight(weights.lift_weight);
        auto& gcell_mask = dr_box.get_congested_lift_gcell_mask();
        gcell_mask.assign(static_cast<size_t>(gcell_x_size) * gcell_y_size, 0);
        const ScaleAxis& gcell_axis = RTDM.getDatabase().get_gcell_axis();
        for (const Violation& violation : violations) {
          const auto& shape = violation.get_violation_shape();
          const int64_t layer = shape.get_layer_idx();
          uint64_t affected_layers = 0;
          for (int64_t z = layer; z <= layer + !violation.get_is_routing(); ++z) {
            if (0 <= z && z < 64) {
              affected_layers |= uint64_t{1} << z;
            }
          }
          affected_layers &= lift_mask;
          if (affected_layers == 0 || !RTUTIL.isClosedOverlap(box_real_rect, shape.get_real_rect())) {
            continue;
          }
          const PlanarRect rect = RTUTIL.getOverlap(box_real_rect, shape.get_real_rect());
          const int32_t gx1 = getLocalGCellIdx(rect.get_ll_x(), gcell_axis.get_x_grid_list(), box_grid_rect.get_ll_x(), box_grid_rect.get_ur_x());
          const int32_t gx2 = getLocalGCellIdx(rect.get_ur_x(), gcell_axis.get_x_grid_list(), box_grid_rect.get_ll_x(), box_grid_rect.get_ur_x());
          const int32_t gy1 = getLocalGCellIdx(rect.get_ll_y(), gcell_axis.get_y_grid_list(), box_grid_rect.get_ll_y(), box_grid_rect.get_ur_y());
          const int32_t gy2 = getLocalGCellIdx(rect.get_ur_y(), gcell_axis.get_y_grid_list(), box_grid_rect.get_ll_y(), box_grid_rect.get_ur_y());
          for (int32_t gx = gx1; gx <= gx2; ++gx) {
            for (int32_t gy = gy1; gy <= gy2; ++gy) {
              gcell_mask[static_cast<size_t>(gx) * gcell_y_size + gy] |= affected_layers;
            }
          }
        }
      }
    }
  }
  // New conflicts during repair must be able to schedule their other local nets.
  std::set<int32_t> net_idx_set;
  for (const auto& [net_idx, _] : dr_box.get_curr_result().get_net_own_result_map()) {
    net_idx_set.insert(net_idx);
  }
  for (const auto& [net_idx, _] : dr_box.get_curr_result().get_net_own_patch_map()) {
    net_idx_set.insert(net_idx);
  }
  if (dr_box.get_initial_routing()) {
    for (const auto& [net_idx, _] : dr_box.get_net_access_point_map()) {
      net_idx_set.insert(net_idx);
    }
  }
  RegionRoute& region_route = RTDM.getDatabase().get_region_route();
  for (int32_t net_idx : net_idx_set) {
    if (!region_route.isActiveNet(net_idx)) {
      continue;
    }
    buildNetTaskList(dr_model, dr_box, net_idx);
  }
  std::vector<DRTask>& dr_task_list = dr_box.get_dr_task_list();
  std::vector<int32_t>& task_order_list = dr_box.get_task_order_list();
  task_order_list.resize(dr_task_list.size());
  std::iota(task_order_list.begin(), task_order_list.end(), 0);
  std::ranges::sort(task_order_list, [&dr_task_list](int32_t first_task_idx, int32_t second_task_idx) {
    return CmpDRTask()(&dr_task_list[first_task_idx], &dr_task_list[second_task_idx]);
  });
}

namespace {

struct DRTaskComponent
{
  std::vector<DRGroup> group_list;
  std::vector<Segment<LayerCoord>> result_list;
  std::vector<int32_t> stable_key;
};

}  // namespace

void DetailedRouter::buildNetTaskList(DRModel& dr_model, DRBox& dr_box, int32_t net_idx)
{
  const bool initial_routing = dr_box.get_initial_routing();
  PlanarRect& box_rect = dr_box.get_box_rect().get_real_rect();
  PlanarRect& box_grid_rect = dr_box.get_box_rect().get_grid_rect();
  ScaleAxis& gcell_axis = RTDM.getDatabase().get_gcell_axis();
  std::vector<RoutingLayer>& routing_layer_list = RTDM.getDatabase().get_routing_layer_list();
  dr_box.markDRCCacheNetDirty(net_idx);
  const auto& result_map = dr_box.get_curr_result().get_net_own_result_map();
  const auto& patch_map = dr_box.get_curr_result().get_net_own_patch_map();
  const auto result = result_map.find(net_idx);
  const auto patch = patch_map.find(net_idx);
  const std::span<const Segment<LayerCoord>> result_list
      = result == result_map.end() ? std::span<const Segment<LayerCoord>>{} : std::span<const Segment<LayerCoord>>(result->second);
  const std::span<const EXTLayerRect> patch_list = patch == patch_map.end() ? std::span<const EXTLayerRect>{} : std::span<const EXTLayerRect>(patch->second);

  DRConnectivity connectivity;
  // 每个segment/patch作为一个实体，获取连通性。
  std::vector<int32_t> segment_entity_idx_list;
  std::vector<int32_t> patch_entity_idx_list;
  segment_entity_idx_list.reserve(result_list.size());
  patch_entity_idx_list.reserve(patch_list.size());
  std::vector<NetShape> net_shapes;
  for (const auto& segment : result_list) {
    std::vector<LayerRect> shape_list;
    RTDM.getNetDetailedShapeList(net_idx, segment, net_shapes);
    for (const auto& net_shape : net_shapes) {
      if (net_shape.get_is_routing()) {
        shape_list.push_back(net_shape);
      }
    }
    segment_entity_idx_list.push_back(connectivity.addEntity(std::move(shape_list)));
  }
  for (const EXTLayerRect& patch : patch_list) {
    patch_entity_idx_list.push_back(connectivity.addEntity({LayerRect(patch.get_real_rect(), patch.get_layer_idx())}));
  }

  std::map<PlanarCoord, std::vector<int32_t>, CmpPlanarCoordByXASC> gcell_entity_idx_map;
  auto access_iter = dr_box.get_net_access_point_map().find(net_idx);
  if (initial_routing) {
    // 初始布线结果按 gcell 切分，同一 gcell 内的实体需要恢复连通关系。
    for (size_t segment_idx = 0; segment_idx < result_list.size(); segment_idx++) {
      const auto& segment = result_list[segment_idx];
      PlanarCoord midpoint((segment.get_first().get_x() + segment.get_second().get_x()) / 2, (segment.get_first().get_y() + segment.get_second().get_y()) / 2);
      PlanarCoord gcell_coord(RTUTIL.getGCellGridLB(midpoint.get_x(), gcell_axis.get_x_grid_list()),
                              RTUTIL.getGCellGridLB(midpoint.get_y(), gcell_axis.get_y_grid_list()));
      gcell_entity_idx_map[gcell_coord].push_back(segment_entity_idx_list[segment_idx]);
    }
    for (size_t patch_idx = 0; patch_idx < patch_list.size(); patch_idx++) {
      PlanarCoord midpoint = patch_list[patch_idx].get_real_rect().getMidPoint();
      PlanarCoord gcell_coord(RTUTIL.getGCellGridLB(midpoint.get_x(), gcell_axis.get_x_grid_list()),
                              RTUTIL.getGCellGridLB(midpoint.get_y(), gcell_axis.get_y_grid_list()));
      gcell_entity_idx_map[gcell_coord].push_back(patch_entity_idx_list[patch_idx]);
    }
    if (access_iter != dr_box.get_net_access_point_map().end()) {
      for (AccessPoint* access_point : access_iter->second) {
        PlanarCoord& gcell_coord = access_point->get_grid_coord();
        if (!RTUTIL.isInside(box_grid_rect, gcell_coord)) {
          continue;
        }
        std::vector<int32_t>& entity_idx_list = gcell_entity_idx_map[gcell_coord];
        if (entity_idx_list.empty()) {
          entity_idx_list.push_back(connectivity.addEntity({}));
        }
      }
    }
  }
  connectivity.build();
  if (initial_routing) {
    for (auto& [gcell_coord, entity_idx_list] : gcell_entity_idx_map) {
      for (size_t entity_offset = 1; entity_offset < entity_idx_list.size(); entity_offset++) {
        connectivity.merge(entity_idx_list.front(), entity_idx_list[entity_offset]);
      }
    }
  }

  std::map<int32_t, DRTaskComponent> root_component_map;
  if (access_iter != dr_box.get_net_access_point_map().end()) {
    // 初始布线通过 gcell 关联 pin；后续迭代直接按形状包含关系关联。
    std::map<std::pair<int32_t, int32_t>, DRGroup> root_pin_group_map;
    const auto& env_result_map = dr_box.get_net_env_result_map();
    const auto env_iter = !initial_routing ? env_result_map.find(net_idx) : env_result_map.end();
    const auto touchesEnv = [&](const LayerCoord& coord) {
      return env_iter != env_result_map.end() && std::ranges::any_of(env_iter->second, [&](const auto* segment) { return RTUTIL.isInside(*segment, coord); });
    };
    for (AccessPoint* access_point : access_iter->second) {
      if (!RTUTIL.isInside(box_grid_rect, access_point->get_grid_coord()) && (initial_routing || !RTUTIL.isInside(box_rect, access_point->get_real_coord()))) {
        continue;
      }
      LayerCoord coord = access_point->getRealLayerCoord();
      const int32_t pin_idx = access_point->get_pin_idx();
      const auto addPinCoord = [&](int32_t root, const AccessPoint& source_ap) {
        const LayerCoord pin_coord = source_ap.getRealLayerCoord();
        DRGroup& group = root_pin_group_map[{root, pin_idx}];
        group.get_coord_direction_map()[pin_coord].insert(routing_layer_list[pin_coord.get_layer_idx()].get_prefer_direction());
        const ViaMasterIdx required_via = getRequiredAPViaMasterIdx(net_idx, source_ap);
        if (required_via.isValid()) {
          group.get_coord_via_master_map().try_emplace(pin_coord, required_via);
        }
      };
      const DRPin& dr_pin = dr_model.get_dr_net_list()[net_idx].get_dr_pin_list()[pin_idx];
      std::vector<AccessPoint> storage;
      const auto active_candidates = getResultPinCandidates(dr_model, dr_model.get_curr_result(), net_idx, dr_pin, storage);
      if (!initial_routing && active_candidates.size() > 1) {
        std::map<int32_t, std::vector<LayerCoord>> root_to_active_coords;
        for (const AccessPoint& candidate : active_candidates) {
          const LayerCoord candidate_coord = candidate.getRealLayerCoord();
          for (int32_t root : connectivity.getRootSet(candidate_coord)) {
            root_to_active_coords[root].push_back(candidate_coord);
            addPinCoord(root, candidate);
          }
        }
        if (root_to_active_coords.size() == 1) {
          const auto& [root, active_coords] = *root_to_active_coords.begin();
          if (std::ranges::none_of(active_coords, touchesEnv)) {
            for (const AccessPoint& candidate : active_candidates) {
              const LayerCoord candidate_coord = candidate.getRealLayerCoord();
              if (RTUTIL.isInside(box_rect, candidate_coord.get_planar_coord(), /*boundary=*/false) && !touchesEnv(candidate_coord)) {
                addPinCoord(root, candidate);
              }
            }
          }
        }
        continue;
      }
      std::set<int32_t> root_set;
      if (initial_routing) {
        for (int32_t entity_idx : gcell_entity_idx_map[access_point->get_grid_coord()]) {
          root_set.insert(connectivity.getRoot(entity_idx));
        }
      } else {
        root_set = connectivity.getRootSet(coord);
      }
      for (int32_t root : root_set) {
        bool added = false;
        if (!active_candidates.empty()) {
          for (const AccessPoint& candidate : active_candidates) {
            if (candidate.get_real_coord() == coord.get_planar_coord() || RTUTIL.isInside(box_rect, candidate.get_real_coord(), /*boundary=*/false)) {
              addPinCoord(root, candidate);
              added = true;
            }
          }
        }
        if (!added) {
          addPinCoord(root, *access_point);
        }
      }
    }
    for (auto& [root_pin, group] : root_pin_group_map) {
      root_component_map[root_pin.first].group_list.push_back(std::move(group));
    }
  }

  std::map<int32_t, std::map<LayerCoord, std::set<Direction>, CmpLayerCoordByXASC>> root_terminal_coord_direction_map;
  if (initial_routing) {
    // 初始布线没有已完成的物理拓扑，只能按切分边界生成终端。
    std::map<LayerCoord, std::set<Direction>, CmpLayerCoordByXASC> boundary_coord_direction_map;
    for (const auto& segment : result_list) {
      const auto& first = segment.get_first();
      const auto& second = segment.get_second();
      if (first.get_layer_idx() != second.get_layer_idx()) {
        continue;
      }
      if (RTUTIL.isHorizontal(first, second)) {
        if (first.get_y() < box_rect.get_ll_y() || box_rect.get_ur_y() < first.get_y()) {
          continue;
        }
        int32_t first_x = first.get_x();
        int32_t second_x = second.get_x();
        RTUTIL.swapByASC(first_x, second_x);
        for (int32_t boundary_x : {box_rect.get_ll_x(), box_rect.get_ur_x()}) {
          if (first_x <= boundary_x && boundary_x <= second_x) {
            boundary_coord_direction_map[LayerCoord(boundary_x, first.get_y(), first.get_layer_idx())].insert(Direction::kHorizontal);
          }
        }
      } else if (RTUTIL.isVertical(first, second)) {
        if (first.get_x() < box_rect.get_ll_x() || box_rect.get_ur_x() < first.get_x()) {
          continue;
        }
        int32_t first_y = first.get_y();
        int32_t second_y = second.get_y();
        RTUTIL.swapByASC(first_y, second_y);
        for (int32_t boundary_y : {box_rect.get_ll_y(), box_rect.get_ur_y()}) {
          if (first_y <= boundary_y && boundary_y <= second_y) {
            boundary_coord_direction_map[LayerCoord(first.get_x(), boundary_y, first.get_layer_idx())].insert(Direction::kVertical);
          }
        }
      }
    }
    for (auto& [coord, direction_set] : boundary_coord_direction_map) {
      for (int32_t root : connectivity.getRootSet(coord)) {
        root_terminal_coord_direction_map[root][coord].insert(direction_set.begin(), direction_set.end());
      }
    }
  } else {
    // repair 阶段的跨 box 接口必须来自相邻 owner 的实际线段端点。
    auto env_iter = dr_box.get_net_env_result_map().find(net_idx);
    if (env_iter != dr_box.get_net_env_result_map().end()) {
      for (Segment<LayerCoord>* segment : env_iter->second) {
        LayerCoord& first = segment->get_first();
        LayerCoord& second = segment->get_second();
        bool is_same_layer = first.get_layer_idx() == second.get_layer_idx();
        bool is_horizontal = RTUTIL.isHorizontal(first, second);
        bool is_vertical = RTUTIL.isVertical(first, second);
        if ((is_same_layer && !is_horizontal && !is_vertical && !RTUTIL.isProximal(first, second))
            || (!is_same_layer && first.get_planar_coord() != second.get_planar_coord())) {
          continue;
        }
        for (LayerCoord* coord : {&first, &second}) {
          if (!RTUTIL.isInside(box_rect, coord->get_planar_coord())) {
            continue;
          }
          Direction direction = routing_layer_list[coord->get_layer_idx()].get_prefer_direction();
          if (is_horizontal) {
            direction = Direction::kHorizontal;
          } else if (is_vertical) {
            direction = Direction::kVertical;
          }
          for (int32_t root : connectivity.getRootSet(*coord)) {
            root_terminal_coord_direction_map[root][*coord].insert(direction);
          }
        }
      }
    }
  }
  for (auto& [root, coord_direction_map] : root_terminal_coord_direction_map) {
    for (auto& [coord, direction_set] : coord_direction_map) {
      DRGroup group;
      group.get_coord_direction_map()[coord] = direction_set;
      root_component_map[root].group_list.push_back(std::move(group));
    }
  }

  std::vector<std::vector<LayerRect>>& shape_list_list = connectivity.get_shape_list_list();
  for (size_t entity_idx = 0; entity_idx < shape_list_list.size(); entity_idx++) {
    int32_t root = connectivity.getRoot(static_cast<int32_t>(entity_idx));
    DRTaskComponent& component = root_component_map[root];
    for (LayerRect& shape : shape_list_list[entity_idx]) {
      std::vector<int32_t> key = {shape.get_layer_idx(), shape.get_ll_x(), shape.get_ll_y(), shape.get_ur_x(), shape.get_ur_y()};
      if (component.stable_key.empty() || key < component.stable_key) {
        component.stable_key = std::move(key);
      }
    }
  }
  for (size_t segment_idx = 0; segment_idx < result_list.size(); segment_idx++) {
    int32_t root = connectivity.getRoot(segment_entity_idx_list[segment_idx]);
    root_component_map[root].result_list.push_back(result_list[segment_idx]);
  }

  std::vector<DRTaskComponent> component_list;
  component_list.reserve(root_component_map.size());
  for (auto& [root, component] : root_component_map) {
    if (component.stable_key.empty()) {
      for (DRGroup& group : component.group_list) {
        for (auto& [coord, direction_set] : group.get_coord_direction_map()) {
          std::vector<int32_t> key = {coord.get_layer_idx(), coord.get_x(), coord.get_y(), coord.get_x(), coord.get_y()};
          if (component.stable_key.empty() || key < component.stable_key) {
            component.stable_key = std::move(key);
          }
        }
      }
    }
    component_list.push_back(std::move(component));
  }
  // 固定 component_idx，保证跨迭代的任务顺序稳定。
  std::ranges::sort(component_list, [](const DRTaskComponent& first, const DRTaskComponent& second) { return first.stable_key < second.stable_key; });

  std::map<int32_t, std::vector<Segment<LayerCoord>>>& component_result_map = dr_box.get_net_component_result_map()[net_idx];
  std::vector<DRTask>& dr_task_list = dr_box.get_dr_task_list();
  const size_t first_task_idx = dr_task_list.size();
  component_result_map.clear();
  for (size_t component_idx = 0; component_idx < component_list.size(); component_idx++) {
    DRTaskComponent& component = component_list[component_idx];
    std::vector<Segment<LayerCoord>>& component_result_list = component_result_map[static_cast<int32_t>(component_idx)];
    if (component.group_list.size() < 2) {
      component_result_list = std::move(component.result_list);
      continue;
    }
    int32_t task_idx = static_cast<int32_t>(dr_task_list.size());
    DRTask* dr_task = &dr_task_list.emplace_back();
    dr_task->set_task_idx(task_idx);
    dr_task->set_net_idx(net_idx);
    dr_task->set_component_idx(static_cast<int32_t>(component_idx));
    dr_task->set_connect_type(dr_model.get_dr_net_list()[net_idx].get_connect_type());
    if (initial_routing) {
      // Capture the component's guide before routing removes its segments.
      const int32_t gcell_x_size = box_grid_rect.getXSpan() + 1;
      const int32_t gcell_y_size = box_grid_rect.getYSpan() + 1;
      uint64_t task_ta_layer_mask = 0;
      std::vector<uint64_t> gcell_layer_mask(static_cast<size_t>(gcell_x_size) * gcell_y_size, 0);
      for (const Segment<LayerCoord>& segment : component.result_list) {
        const LayerCoord& first = segment.get_first();
        const LayerCoord& second = segment.get_second();
        const int32_t layer_idx = first.get_layer_idx();
        if (layer_idx < 0 || layer_idx >= 64 || layer_idx != second.get_layer_idx() || first.get_planar_coord() == second.get_planar_coord()) {
          continue;
        }
        const auto [ll_x, ur_x] = std::minmax({first.get_x(), second.get_x()});
        const auto [ll_y, ur_y] = std::minmax({first.get_y(), second.get_y()});
        const int32_t gx1 = getLocalGCellIdx(ll_x, gcell_axis.get_x_grid_list(), box_grid_rect.get_ll_x(), box_grid_rect.get_ur_x());
        const int32_t gx2 = getLocalGCellIdx(ur_x, gcell_axis.get_x_grid_list(), box_grid_rect.get_ll_x(), box_grid_rect.get_ur_x());
        const int32_t gy1 = getLocalGCellIdx(ll_y, gcell_axis.get_y_grid_list(), box_grid_rect.get_ll_y(), box_grid_rect.get_ur_y());
        const int32_t gy2 = getLocalGCellIdx(ur_y, gcell_axis.get_y_grid_list(), box_grid_rect.get_ll_y(), box_grid_rect.get_ur_y());
        const uint64_t layer_bit = uint64_t{1} << layer_idx;
        task_ta_layer_mask |= layer_bit;
        for (int32_t gx = gx1; gx <= gx2; ++gx) {
          for (int32_t gy = gy1; gy <= gy2; ++gy) {
            gcell_layer_mask[static_cast<size_t>(gx) * gcell_y_size + gy] |= layer_bit;
          }
        }
      }
      std::vector<std::pair<uint32_t, uint64_t>> task_gcell_layer_mask_list;
      task_gcell_layer_mask_list.reserve(std::ranges::count_if(gcell_layer_mask, [](uint64_t mask) { return mask != 0; }));
      for (size_t flat_idx = 0; flat_idx < gcell_layer_mask.size(); ++flat_idx) {
        if (gcell_layer_mask[flat_idx] != 0) {
          task_gcell_layer_mask_list.emplace_back(static_cast<uint32_t>(flat_idx), gcell_layer_mask[flat_idx]);
        }
      }
      dr_task->set_ta_layer_masks(task_ta_layer_mask, std::move(task_gcell_layer_mask_list));
    }
    component_result_list = std::move(component.result_list);
    std::vector<PlanarCoord> coord_list;
    for (DRGroup& group : component.group_list) {
      for (auto& [coord, direction_set] : group.get_coord_direction_map()) {
        coord_list.push_back(coord);
      }
    }
    dr_task->set_bounding_box(RTUTIL.getBoundingBox(coord_list));
    dr_task->set_dr_group_list(std::move(component.group_list));
  }
  if (initial_routing || dr_box.get_guide_demotion_layer_mask() == 0 || first_task_idx == dr_task_list.size()) {
    return;
  }

  // GR guides use grid coordinates and stay immutable while DR boxes route in parallel.
  const auto& net_global_result_map = RTDM.getDatabase().get_net_global_result_map();
  const auto guide_iter = net_global_result_map.find(net_idx);
  if (guide_iter == net_global_result_map.end()) {
    return;
  }
  const int32_t gcell_y_size = dr_box.get_gcell_y_size();
  std::vector<uint64_t> gcell_layer_mask(static_cast<size_t>(dr_box.get_gcell_x_size()) * gcell_y_size, 0);
  uint64_t task_ta_layer_mask = 0;
  for (const auto& segment : guide_iter->second) {
    const LayerCoord& first = segment.get_first();
    const LayerCoord& second = segment.get_second();
    const int32_t layer = first.get_layer_idx();
    if (layer < 0 || layer >= 64 || layer != second.get_layer_idx() || first.get_planar_coord() == second.get_planar_coord()) {
      continue;
    }
    const auto [ll_x, ur_x] = std::minmax({first.get_x(), second.get_x()});
    const auto [ll_y, ur_y] = std::minmax({first.get_y(), second.get_y()});
    const int32_t gx1 = std::max(ll_x, box_grid_rect.get_ll_x());
    const int32_t gx2 = std::min(ur_x, box_grid_rect.get_ur_x());
    const int32_t gy1 = std::max(ll_y, box_grid_rect.get_ll_y());
    const int32_t gy2 = std::min(ur_y, box_grid_rect.get_ur_y());
    if (gx1 > gx2 || gy1 > gy2) {
      continue;
    }
    const uint64_t layer_bit = uint64_t{1} << layer;
    task_ta_layer_mask |= layer_bit;
    for (int32_t gx = gx1; gx <= gx2; ++gx) {
      for (int32_t gy = gy1; gy <= gy2; ++gy) {
        const size_t flat_idx = static_cast<size_t>(gx - box_grid_rect.get_ll_x()) * gcell_y_size + (gy - box_grid_rect.get_ll_y());
        gcell_layer_mask[flat_idx] |= layer_bit;
      }
    }
  }
  if (task_ta_layer_mask != 0) {
    std::vector<std::pair<uint32_t, uint64_t>> task_gcell_layer_mask_list;
    task_gcell_layer_mask_list.reserve(std::ranges::count_if(gcell_layer_mask, [](uint64_t mask) { return mask != 0; }));
    for (size_t flat_idx = 0; flat_idx < gcell_layer_mask.size(); ++flat_idx) {
      if (gcell_layer_mask[flat_idx] != 0) {
        task_gcell_layer_mask_list.emplace_back(static_cast<uint32_t>(flat_idx), gcell_layer_mask[flat_idx]);
      }
    }
    for (size_t task_idx = first_task_idx; task_idx + 1 < dr_task_list.size(); ++task_idx) {
      dr_task_list[task_idx].set_ta_layer_masks(task_ta_layer_mask, task_gcell_layer_mask_list);
    }
    dr_task_list.back().set_ta_layer_masks(task_ta_layer_mask, std::move(task_gcell_layer_mask_list));
  }
}

void DetailedRouter::buildRouteViolation(DRModel& dr_model, const std::vector<DRBoxId>& dr_box_id_list)
{
  if (dr_model.get_curr_result().get_route_violation_list().empty()) {
    return;
  }
  dr_model.get_curr_result().invalidateFullRouteViolations();
  GridMap<DRBox>& dr_box_map = dr_model.get_dr_box_map();
  std::set<DRBoxId, CmpDRBoxId> active_box_id_set(dr_box_id_list.begin(), dr_box_id_list.end());

  std::vector<Violation>& route_violation_list = dr_model.get_curr_result().get_route_violation_list();
  std::vector<Violation> remaining_violation_list;
  remaining_violation_list.reserve(route_violation_list.size());
  for (Violation& violation : route_violation_list) {
    DRBoxId owner_box_id = getViolationOwnerBoxId(dr_model, violation);
    if (!RTUTIL.exist(active_box_id_set, owner_box_id)) {
      remaining_violation_list.push_back(std::move(violation));
      continue;
    }
    dr_box_map[owner_box_id.get_x()][owner_box_id.get_y()].get_curr_result().get_route_violation_list().push_back(std::move(violation));
  }
  route_violation_list = std::move(remaining_violation_list);
}

bool DetailedRouter::needRouting(DRBox& dr_box)
{
  if (dr_box.get_dr_task_list().empty()) {
    return false;
  }
  if (!dr_box.get_initial_routing() && dr_box.get_curr_result().get_route_violation_list().empty()) {
    return false;
  }
  return true;
}

void DetailedRouter::buildDRBoxGraph(DRModel& model, DRBox& dr_box)
{
  buildLayerNodeMap(model, dr_box);
  dr_box.get_env_shape_index().clear();
  dr_box.get_routed_shape_index().clear();
  buildOrientNetMap(dr_box);
}

namespace {

void sortUniqueAxis(std::vector<int32_t>& axis)
{
  std::ranges::sort(axis);
  axis.erase(std::ranges::unique(axis).begin(), axis.end());
}

std::map<LayerCoord, const AccessPoint*, CmpLayerCoordByXASC> indexAccessPointsWithVias(DRBox& box, int32_t net_idx)
{
  std::map<LayerCoord, const AccessPoint*, CmpLayerCoordByXASC> points;
  const auto& by_net = box.get_net_access_point_map();
  if (auto it = by_net.find(net_idx); it != by_net.end()) {
    for (const auto* ap : it->second) {
      if (!ap->get_candidate_via_list().empty())
        points[ap->getRealLayerCoord()] = ap;
    }
  }
  return points;
}

}  // namespace

DRPendingAccessGuard::DRPendingAccessGuard(DetailedRouter& router, DRBox& box, std::span<const int32_t> nets) : _router(router), _box(box)
{
  const auto& graph = box.get_box_graph();
  const auto& env = box.get_net_env_result_map();
  const int32_t bottom = RTDM.getConfig().bottom_routing_layer_idx;
  constexpr auto above = DRBoxGraph::orientationIndex(Orientation::kAbove);
  for (int32_t net : nets)
    _pending.try_emplace(net);

  for (const auto& task : box.get_dr_task_list()) {
    const int32_t net = task.get_net_idx();
    const auto pending = _pending.find(net);
    const auto& groups = task.get_dr_group_list();
    if (pending == _pending.end() || groups.size() < 2)
      continue;

    const auto sources = indexAccessPointsWithVias(box, net);
    const auto fixed = env.find(net);
    for (const auto& group : groups) {
      const auto& coords = group.get_coord_direction_map();
      if (coords.size() != 1)
        continue;
      const auto& coord = coords.begin()->first;
      const int32_t z = coord.get_layer_idx();
      if (z < 0 || z >= bottom || z + 1 >= graph.nz() || graph.layerParam(z).routing_hv)
        continue;
      if (std::ranges::all_of(groups, [&](const DRGroup& other) { return other.get_coord_direction_map().contains(coord); }))
        continue;
      const auto lower = graph.findNodeId(z, coord.get_x(), coord.get_y());
      if (lower == kInvalidDRNodeId || graph.neighborId(lower, above) == kInvalidDRNodeId)
        continue;
      const LayerCoord upper(coord.get_x(), coord.get_y(), z + 1);
      if (fixed != env.end() && std::ranges::any_of(fixed->second, [&](const auto* seg) { return hasSameUndirectedEndpoints(*seg, coord, upper); }))
        continue;

      ViaMasterIdx master;
      const auto& group_vias = group.get_coord_via_master_map();
      if (auto it = group_vias.find(coord); it != group_vias.end())
        master = it->second;
      if (!isViaMasterIdxValid(master, z)) {
        if (auto it = sources.find(coord); it != sources.end())
          master = getRequiredAPViaMasterIdx(net, *it->second);
      }
      if (!isViaMasterIdxValid(master, z))
        master = ViaMasterIdx(z, 0);
      if (isViaMasterIdxValid(master, z))
        pending->second.try_emplace(ViaKey{lower, master.get_via_idx()}, coord, upper, master);
    }
  }

  std::erase_if(_pending, [](const auto& entry) { return entry.second.empty(); });
  for (auto& [net, vias] : _pending)
    for (auto& [key, via] : vias)
      _router.updateRoutedRectToGraph(_box, ChangeType::kAdd, net, via);
  if (!_pending.empty()) {
    assert(_box.get_pending_access() == nullptr);
    _box.set_pending_access(this);
  }
}

const DRShapeIndex& DRPendingAccessGuard::shapeIndex()
{
  if (!_shape_index) {
    _shape_index.emplace();
    for (auto& [net, vias] : _pending)
      for (auto& [key, via] : vias)
        _shape_index->addSegment(net, &via, RTDM.getNetDetailedShapeList(net, via));
    _shape_index->build(/*immutable=*/false);
  }
  return *_shape_index;
}

void DRPendingAccessGuard::retire(int32_t net_idx)
{
  auto it = _pending.find(net_idx);
  if (it == _pending.end())
    return;
  if (_shape_index)
    _shape_index->removeNet(net_idx);
  for (auto& [key, via] : it->second)
    _router.updateRoutedRectToGraph(_box, ChangeType::kDel, net_idx, via);
  _pending.erase(it);
  if (_pending.empty() && _box.get_pending_access() == this)
    _box.set_pending_access(nullptr);
}

DRPendingAccessGuard::~DRPendingAccessGuard()
{
  while (!_pending.empty())
    retire(_pending.begin()->first);
  if (_box.get_pending_access() == this)
    _box.set_pending_access(nullptr);
}

std::vector<DetailedRouter::LayerTracks> DetailedRouter::buildBoxTrackAxis(DRBox& box, std::vector<DRLayerGrid>& layers, int32_t highest)
{
  auto& db = RTDM.getDatabase();
  const auto& routing = db.get_routing_layer_list();
  const auto& rect = box.get_box_rect().get_real_rect();
  const int64_t step = std::max(1, db.get_manufacture_grid());
  const auto axis = [&](int64_t lo, int64_t hi, const auto& grids) {
    lo += (step - lo % step) % step;
    hi -= (hi % step + step) % step;
    return lo <= hi ? RTUTIL.getScaleList(lo, hi, grids) : std::vector<int32_t>{};
  };
  const auto merge = [](auto& dst, const auto& src) { dst.insert(dst.end(), src.begin(), src.end()); };
  const int32_t active = layers.size();
  std::vector<LayerTracks> tracks(active);
  for (int32_t z = 0; z < active; ++z) {
    auto& grid = tracks[z];
    grid.x_coords = axis(rect.get_ll_x(), rect.get_ur_x(), routing[z].getXTrackGridList());
    grid.y_coords = axis(rect.get_ll_y(), rect.get_ur_y(), routing[z].getYTrackGridList());
  }

  // Projection-only layers retain their own axes but cannot contribute crossings to the routing band.
  const int32_t last = std::min(highest, active - 1);
  for (int32_t z = 0; z <= last; ++z) {
    const bool horizontal = routing[z].isPreferH();
    std::vector<int32_t> crossings;
    for (int32_t other : {z - 1, z + 1}) {
      if (other >= 0 && other <= last && routing[other].isPreferH() != horizontal)
        merge(crossings, horizontal ? tracks[other].x_coords : tracks[other].y_coords);
    }
    if (!crossings.empty()) {
      sortUniqueAxis(crossings);
      auto& cross = horizontal ? tracks[z].x_coords : tracks[z].y_coords;
      tracks[z].physical_cross = std::move(cross);
      cross = std::move(crossings);
    }
  }

  // A parallel pair may have no common phase. Share one landing from each side
  // on disjoint axes, keeping the physical track flags and other interfaces independent.
  const auto bridge = [](const auto& a, const auto& b, auto& lower, auto& upper) {
    auto i = a.begin(), j = b.begin();
    while (i != a.end() && j != b.end()) {
      if (*i == *j)
        return;
      if (*i < *j)
        ++i;
      else
        ++j;
    }
    if (!a.empty())
      upper.push_back(a.front());
    if (!b.empty())
      lower.push_back(b.front());
  };
  const auto& masters = db.get_layer_via_master_list();
  for (int32_t z = 0; z < last; ++z) {
    if (routing[z].isPreferH() == routing[z + 1].isPreferH() && size_t(z) < masters.size() && !masters[z].empty()) {
      bridge(tracks[z].x_coords, tracks[z + 1].x_coords, layers[z].x_coords, layers[z + 1].x_coords);
      bridge(tracks[z].y_coords, tracks[z + 1].y_coords, layers[z].y_coords, layers[z + 1].y_coords);
    }
  }
  for (int32_t z = 0; z < active; ++z) {
    merge(layers[z].x_coords, tracks[z].x_coords);
    merge(layers[z].y_coords, tracks[z].y_coords);
    sortUniqueAxis(layers[z].x_coords);
    sortUniqueAxis(layers[z].y_coords);
  }
  return tracks;
}

int32_t DetailedRouter::collectLayerCoords(DRModel& model, DRBox& box, std::vector<DRLayerGrid>& layers, int32_t bottom, int32_t top)
{
  const auto& rect = box.get_box_rect().get_real_rect();
  int32_t highest = top;
  const auto add = [&](const LayerCoord& coord, int32_t lo, int32_t hi) {
    highest = std::max(highest, hi);
    if (!RTUTIL.isInside(rect, coord.get_planar_coord()))
      return;
    for (int32_t z = std::max(0, lo); z <= hi && size_t(z) < layers.size(); ++z) {
      layers[z].x_coords.push_back(coord.get_x());
      layers[z].y_coords.push_back(coord.get_y());
    }
  };
  const auto via = [&](const LayerCoord& coord, const ViaMasterIdx& master) {
    if (master.isValid())
      add(coord, master.get_below_layer_idx(), master.get_below_layer_idx() + 1);
  };
  for (const auto& task : box.get_dr_task_list()) {
    const auto sources = indexAccessPointsWithVias(box, task.get_net_idx());
    for (const auto& group : task.get_dr_group_list()) {
      const auto& group_vias = group.get_coord_via_master_map();
      for (const auto& [coord, _] : group.get_coord_direction_map()) {
        const int32_t z = coord.get_layer_idx();
        add(coord, std::min(z, top), std::max(z, bottom));
        if (auto source = sources.find(coord); source != sources.end() && !group_vias.contains(coord))
          via(coord, getRequiredAPViaMasterIdx(task.get_net_idx(), *source->second));
      }
      for (const auto& [coord, master] : group_vias)
        via(coord, master);
    }
  }

  // Unused pin candidates and existing routes retain layers without extending the axes.
  const auto keep_ap = [&](const AccessPoint& ap) {
    highest = std::max({highest, ap.get_layer_idx(), bottom});
    for (const auto& master : ap.get_candidate_via_list()) {
      if (master.isValid())
        highest = std::max(highest, master.get_below_layer_idx() + 1);
    }
  };
  for (const auto& [net, points] : box.get_net_access_point_map()) {
    for (const auto* point : points) {
      keep_ap(*point);
      const auto& pin = model.get_dr_net_list().at(net).get_dr_pin_list().at(point->get_pin_idx());
      if (pin.get_is_core()) {
        std::vector<AccessPoint> storage;
        for (const auto& ap : getResultPinCandidates(model, model.get_curr_result(), net, pin, storage))
          keep_ap(ap);
      }
    }
  }
  const auto keep_segment
      = [&](const Segment<LayerCoord>& segment) { highest = std::max({highest, segment.get_first().get_layer_idx(), segment.get_second().get_layer_idx()}); };
  for (const auto& [_, list] : box.get_net_env_result_map()) {
    for (const auto* segment : list)
      keep_segment(*segment);
  }
  for (const auto& [net, components] : box.get_net_component_result_map()) {
    for (const auto& [component, list] : components) {
      for (const auto& segment : list)
        keep_segment(segment);
    }
  }
  for (const auto& [_, list] : box.get_curr_result().get_net_own_result_map()) {
    for (const auto& segment : list)
      keep_segment(segment);
  }
  return highest;
}

int32_t DetailedRouter::getActiveLayerCount(DRBox& box, int32_t highest, int32_t total, const std::vector<std::vector<DRCutSpacingTarget>>& cuts)
{
  if (highest < 0 || highest >= total - 1)
    return total;
  const auto keep = [&](int32_t z) { highest = std::max(highest, z); };
  for (const auto& [_, list] : box.get_net_env_patch_map()) {
    for (const auto* patch : list)
      keep(patch->get_layer_idx());
  }
  const auto& result = box.get_curr_result();
  for (const auto& [_, list] : result.get_net_own_patch_map()) {
    for (const auto& patch : list)
      keep(patch.get_layer_idx());
  }
  for (const auto& violation : result.get_route_violation_list()) {
    keep(violation.get_violation_shape().get_layer_idx());
    const auto origin = violation.get_origin_layer_idx();
    keep(origin);
    if (!violation.get_origin_is_routing() && origin >= 0 && origin < total - 1) {
      keep(origin + (violation.get_violation_type() == ViolationType::kDifferentLayerCutSpacing ? 2 : 1));
    }
  }
  // Spacing projections above the routed band do not induce higher vias.
  const int32_t highest_route = highest;
  const auto keep_cut = [&](int32_t cut) {
    if (cut < 0 || size_t(cut) >= cuts.size()) {
      highest = total - 1;
      return;
    }
    for (const auto& target : cuts[cut]) {
      keep(target.below_routing_layer_idx);
      keep(target.above_routing_layer_idx);
    }
  };
  for (const auto& shape : box.get_fixed_geometry().get_shape_list()) {
    const int32_t z = shape.rect->get_layer_idx();
    if (shape.is_routing) {
      keep(z);
    } else {
      keep_cut(z);
    }
  }
  for (const auto* macro : RTDM.getMacroObsLayerList(box.get_box_rect())) {
    if (macro->is_routing) {
      keep(macro->layer_idx);
    } else {
      keep_cut(macro->layer_idx);
    }
  }
  // Include cut spacing targets for all reachable via masters.
  const auto& masters = RTDM.getDatabase().get_layer_via_master_list();
  for (int32_t below = 0; below < highest_route && size_t(below) < masters.size(); ++below) {
    for (const auto& via : masters[below]) {
      keep_cut(via.get_cut_layer_idx());
    }
  }
  return highest >= total - 1 ? total : highest + 1;
}

namespace {

DRViaHardObsSide viaHardObsSide(std::span<const ViaMaster> masters, bool upper)
{
  DRViaHardObsSide side;
  for (const auto& master : masters) {
    const auto& rect = upper ? master.get_above_enclosure() : master.get_below_enclosure();
    if (rect.get_ll_x() >= rect.get_ur_x() || rect.get_ll_y() >= rect.get_ur_y())
      return {};
    if (!side.valid) {
      side = {true, rect.get_ur_x(), rect.get_ll_x(), rect.get_ur_y(), rect.get_ll_y()};
    } else {
      side.min_r = std::min(side.min_r, rect.get_ur_x());
      side.max_l = std::max(side.max_l, rect.get_ll_x());
      side.min_t = std::min(side.min_t, rect.get_ur_y());
      side.max_b = std::max(side.max_b, rect.get_ll_y());
    }
  }
  return side;
}

}  // namespace

void DetailedRouter::buildLayerNodeMap(DRModel& model, DRBox& dr_box)
{
  std::vector<RoutingLayer>& routing_layer_list = RTDM.getDatabase().get_routing_layer_list();

  const PlanarRect& box_grid_rect = dr_box.get_box_rect().get_grid_rect();
  dr_box.set_gcell_size(box_grid_rect.getXSpan() + 1, box_grid_rect.getYSpan() + 1);
  dr_box.get_higher_same_dir_layer_mask() = buildHigherSameDirLayerMask(routing_layer_list, RTDM.getConfig().top_routing_layer_idx);

  ScaleAxis& gcell_axis = RTDM.getDatabase().get_gcell_axis();
  const int32_t bottom_routing_layer_idx = RTDM.getConfig().bottom_routing_layer_idx;
  const int32_t top_routing_layer_idx = RTDM.getConfig().top_routing_layer_idx;
  std::vector<DRLayerGrid> layers(routing_layer_list.size());
  const auto highest = collectLayerCoords(model, dr_box, layers, bottom_routing_layer_idx, top_routing_layer_idx);
  const auto& cut_layers = RTDM.getDatabase().get_cut_layer_list();
  const auto& adjacent_layers = RTDM.getDatabase().get_cut_to_adjacent_routing_map();
  auto& via_masters = RTDM.getDatabase().get_layer_via_master_list();
  const int32_t cut_layer_count = static_cast<int32_t>(cut_layers.size());
  std::vector<std::vector<DRCutSpacingTarget>> cut_spacing_table(cut_layer_count);
  for (int32_t cut_idx = 0; cut_idx < cut_layer_count; ++cut_idx) {
    const CutLayer& layer = cut_layers[cut_idx];
    auto& targets = cut_spacing_table[cut_idx];
    for (int32_t target_idx = std::max(0, cut_idx - 1); target_idx <= std::min(cut_layer_count - 1, cut_idx + 1); ++target_idx) {
      auto iter = adjacent_layers.find(target_idx);
      if (iter == adjacent_layers.end() || iter->second.size() != 2) {
        continue;
      }
      const auto [below, above] = std::minmax(iter->second.front(), iter->second.back());
      if (below < 0 || static_cast<size_t>(below) >= via_masters.size() || via_masters[below].empty()
          || via_masters[below].front().get_cut_shape_list().empty()) {
        continue;
      }
      const CutSpacingRules rules = getCutSpacingRules(layer, target_idx - cut_idx);
      if (rules.reach() > 0) {
        auto cuts = via_masters[below].front().get_cut_shape_list();
        deduplicateCutRects(cuts);
        targets.push_back({below, above, rules, std::move(cuts)});
      }
    }
  }

  const auto active = getActiveLayerCount(dr_box, highest, static_cast<int32_t>(layers.size()), cut_spacing_table);
  layers.resize(active);
  const auto tracks = buildBoxTrackAxis(dr_box, layers, highest);
  const auto mark_on_track = [](const std::vector<int32_t>& coords, const std::vector<int32_t>& tracks, std::span<uint8_t> on_track) {
    if (coords.empty() || tracks.empty()) {
      return;
    }
    auto track = std::lower_bound(tracks.begin(), tracks.end(), coords.front());
    for (size_t i = 0; i < coords.size(); ++i) {
      while (track != tracks.end() && *track < coords[i]) {
        ++track;
      }
      if (track == tracks.end()) {
        break;
      }
      on_track[i] |= *track == coords[i];
    }
  };
  for (int32_t z = 0; z < active; ++z) {
    RoutingLayer& routing_layer = routing_layer_list[z];
    auto& grid = layers[z];
    auto& x_list = grid.x_coords;
    auto& y_list = grid.y_coords;
    grid.x_local_gcell.resize(x_list.size());
    grid.y_local_gcell.resize(y_list.size());
    for (size_t x = 0; x < x_list.size(); ++x) {
      grid.x_local_gcell[x]
          = static_cast<int16_t>(getLocalGCellIdx(x_list[x], gcell_axis.get_x_grid_list(), box_grid_rect.get_ll_x(), box_grid_rect.get_ur_x()));
    }
    for (size_t y = 0; y < y_list.size(); ++y) {
      grid.y_local_gcell[y]
          = static_cast<int16_t>(getLocalGCellIdx(y_list[y], gcell_axis.get_y_grid_list(), box_grid_rect.get_ll_y(), box_grid_rect.get_ur_y()));
    }
    DRLayerSearchParam& param = grid.param;
    param.prefer_horizontal = routing_layer.isPreferH();
    param.prefer_vertical = routing_layer.get_prefer_direction() == Direction::kVertical;
    param.routing_hv = bottom_routing_layer_idx <= z && z <= top_routing_layer_idx;
    param.is_pin_access_layer = z <= bottom_routing_layer_idx;
    param.track_pitch = RTDM.getLayerPitch(z);
    constexpr int64_t max_length = std::numeric_limits<int32_t>::max();
    const auto* iter_param = dr_box.get_dr_iter_param();
    const bool allow_pin_short_jog = iter_param != nullptr && iter_param->get_allow_pin_short_jog() && param.is_pin_access_layer;
    const int64_t tracked_pitches = allow_pin_short_jog ? 5 : 2;
    param.max_tracked_non_prefer_len = static_cast<int32_t>(std::min(max_length, tracked_pitches * static_cast<int64_t>(param.track_pitch)));
    const int32_t min_width = routing_layer.get_min_width();
    param.target_self_wire_len = std::max(routing_layer.getPRLSpacing(min_width), routing_layer.get_notch_spacing()) + min_width;
    param.non_prefer_clamp
        = static_cast<int32_t>(std::min(max_length, static_cast<int64_t>(std::max(param.max_tracked_non_prefer_len, param.target_self_wire_len)) + 1));
    param.higher_same_dir_mask = dr_box.getHigherSameDirLayerMask(z);

    grid.x_on_track.resize(x_list.size());
    grid.y_on_track.resize(y_list.size());
    mark_on_track(x_list, tracks[z].x_coords, grid.x_on_track);
    mark_on_track(y_list, tracks[z].y_coords, grid.y_on_track);
    // A terminal can reintroduce a physical non-preferred track outside the crossing set.
    if (param.prefer_horizontal)
      mark_on_track(x_list, tracks[z].physical_cross, grid.x_on_track);
    else
      mark_on_track(y_list, tracks[z].physical_cross, grid.y_on_track);
  }
  auto& graph = dr_box.get_box_graph();
  std::vector<uint8_t> valid_via_interface(active);
  for (int32_t below = 0; below + 1 < active && size_t(below) < via_masters.size(); ++below)
    valid_via_interface[below] = !via_masters[below].empty();
  graph.init(std::move(layers), dr_box.getInnerThreadBudget(), valid_via_interface);
  graph.setCutSpacingTable(std::move(cut_spacing_table));
  const auto enclosure = [&](int32_t z, const PlanarRect& rect) {
    const int64_t x = int64_t{rect.get_ur_x()} - rect.get_ll_x();
    const int64_t y = int64_t{rect.get_ur_y()} - rect.get_ll_y();
    const int32_t width = std::min<int64_t>({x, y, std::numeric_limits<int32_t>::max()});
    return DRViaEnclosure{static_cast<int32_t>(x / 2), static_cast<int32_t>(y / 2), routing_layer_list[z].getPRLSpacing(width)};
  };
  for (int32_t below = 0; below + 1 < graph.nz() && size_t(below) < via_masters.size(); ++below) {
    const auto& masters = via_masters[below];
    if (masters.empty())
      continue;
    const auto& via = masters.front();
    graph.setViaGeometry(below, {enclosure(below, via.get_below_enclosure()), enclosure(below + 1, via.get_above_enclosure())},
                         {viaHardObsSide(masters, false), viaHardObsSide(masters, true)});
  }
}

void DetailedRouter::buildOrientNetMap(DRBox& dr_box)
{
  for (const DRFixedShape& shape : dr_box.get_fixed_geometry().get_shape_list()) {
    updateFixedRectToGraph(dr_box, ChangeType::kAdd, shape.net_idx, shape.rect, shape.is_routing);
  }
  updateMacroRectToGraph(dr_box);
  for (auto& [net_idx, segment_list] : dr_box.get_net_env_result_map()) {
    for (Segment<LayerCoord>* segment : segment_list) {
      updateFixedRectToGraph(dr_box, ChangeType::kAdd, net_idx, segment);
    }
  }
  for (auto& [net_idx, segment_list] : dr_box.get_curr_result().get_net_own_result_map()) {
    for (Segment<LayerCoord>& segment : segment_list) {
      updateRoutedRectToGraph(dr_box, ChangeType::kAdd, net_idx, segment);
    }
  }
  for (auto& [net_idx, patch_list] : dr_box.get_net_env_patch_map()) {
    for (EXTLayerRect* patch : patch_list) {
      updateFixedRectToGraph(dr_box, ChangeType::kAdd, net_idx, patch, true);
    }
  }
  for (auto& [net_idx, patch_list] : dr_box.get_curr_result().get_net_own_patch_map()) {
    for (EXTLayerRect& patch : patch_list) {
      updateRoutedRectToGraph(dr_box, ChangeType::kAdd, net_idx, patch, true);
    }
  }
  const bool allow_multi_net = dr_box.get_dr_iter_param()->get_reroute_clean_box();
  for (Violation& violation : dr_box.get_curr_result().get_route_violation_list()) {
    addRouteViolationToGraph(dr_box, violation, allow_multi_net);
  }
}

void DetailedRouter::updateMacroRectToGraph(DRBox& dr_box)
{
  PlanarRect& box_rect = dr_box.get_box_rect().get_real_rect();
  for (MacroObsLayer* macro_obs_layer : RTDM.getMacroObsLayerList(dr_box.get_box_rect())) {
    if (!macro_obs_layer->is_routing) {
      continue;
    }
    PlanarRect enlarged_box_rect = RTUTIL.getEnlargedRect(box_rect, macro_obs_layer->min_spacing);
    const std::array spacing_pair_list{std::pair{macro_obs_layer->min_spacing, macro_obs_layer->min_spacing}};
    for (const PlanarRect& obs_rect : macro_obs_layer->obs_rect_list) {
      if (!RTUTIL.isClosedOverlap(obs_rect, enlarged_box_rect)) {
        continue;
      }
      NetShape net_shape(-1, LayerRect(obs_rect, macro_obs_layer->layer_idx), true);
      updateRoutingNetShapeToGraph(dr_box, ChangeType::kAdd, net_shape, true, spacing_pair_list);
    }
  }
}

void DetailedRouter::ensureEnvShapeIndex(DRBox& dr_box)
{
  DRShapeIndex& env_shape_index = dr_box.get_env_shape_index();
  if (env_shape_index.isBuilt()) {
    return;
  }
  for (const DRFixedShape& shape : dr_box.get_fixed_geometry().get_shape_list()) {
    env_shape_index.addFixedRect(shape.net_idx, shape.rect, shape.is_routing);
  }
  for (auto& [net_idx, segment_list] : dr_box.get_net_env_result_map()) {
    for (Segment<LayerCoord>* segment : segment_list) {
      env_shape_index.addSegment(net_idx, segment, RTDM.getNetDetailedShapeList(net_idx, *segment));
    }
  }
  for (auto& [net_idx, patch_list] : dr_box.get_net_env_patch_map()) {
    for (EXTLayerRect* patch : patch_list) {
      env_shape_index.addPatch(net_idx, patch);
    }
  }
  env_shape_index.build(/*immutable=*/true);
}

void DetailedRouter::ensureRoutedShapeIndex(DRBox& dr_box)
{
  DRShapeIndex& routed_shape_index = dr_box.get_routed_shape_index();
  if (routed_shape_index.isBuilt()) {
    return;
  }
  for (auto& [net_idx, segment_list] : dr_box.get_curr_result().get_net_own_result_map()) {
    for (Segment<LayerCoord>& segment : segment_list) {
      routed_shape_index.addSegment(net_idx, &segment, RTDM.getNetDetailedShapeList(net_idx, segment));
    }
  }
  for (auto& [net_idx, patch_list] : dr_box.get_curr_result().get_net_own_patch_map()) {
    for (EXTLayerRect& patch : patch_list) {
      routed_shape_index.addPatch(net_idx, &patch);
    }
  }
  routed_shape_index.build();
}

void DetailedRouter::updateNetShapeIndex(DRBox& dr_box, int32_t net_idx)
{
  dr_box.markDRCCacheNetDirty(net_idx);
  DRShapeIndex& routed_shape_index = dr_box.get_routed_shape_index();
  if (!routed_shape_index.isBuilt()) {
    return;
  }
  routed_shape_index.removeNet(net_idx);
  auto& result = dr_box.get_curr_result();
  if (auto segments = result.get_net_own_result_map().find(net_idx); segments != result.get_net_own_result_map().end()) {
    for (auto& segment : segments->second) {
      routed_shape_index.addSegment(net_idx, &segment, RTDM.getNetDetailedShapeList(net_idx, segment));
    }
  }
  if (auto patches = result.get_net_own_patch_map().find(net_idx); patches != result.get_net_own_patch_map().end()) {
    for (auto& patch : patches->second) {
      routed_shape_index.addPatch(net_idx, &patch);
    }
  }
}

PlanarRect getPinExemptionRect(const DRPin& pin, const AccessPoint& ap, int32_t min_width, int32_t detection_distance)
{
  const auto& coord = ap.get_real_coord();
  const auto edge = pin.get_macro_pin_edge();
  if (!pin.get_is_macro() || edge == MacroPinEdge::kNone) {
    return RTUTIL.getEnlargedRect(coord, detection_distance);
  }

  std::optional<PlanarRect> containing;
  std::optional<PlanarRect> fallback;
  for (const auto& shape : pin.get_routing_shape_list()) {
    if (shape.get_layer_idx() != ap.get_layer_idx()) {
      continue;
    }
    const auto& rect = shape.get_real_rect();
    auto& bounds = RTUTIL.isInside(rect, coord) ? containing : fallback;
    if (bounds) {
      ids::extendRegionBounds(*bounds, rect);
    } else {
      bounds = rect;
    }
  }

  const auto rect = containing.value_or(fallback.value_or(PlanarRect(coord, coord)));
  const bool vertical = edge == MacroPinEdge::kNorth || edge == MacroPinEdge::kSouth;
  const int32_t transverse = vertical ? coord.get_x() : coord.get_y();
  const int32_t half_width = min_width / 2;
  const int32_t lo = (vertical ? rect.get_ll_x() : rect.get_ll_y()) + half_width;
  const int32_t hi = (vertical ? rect.get_ur_x() : rect.get_ur_y()) - half_width;
  const int32_t safe_lo = lo <= hi ? std::min(lo, transverse) : transverse;
  const int32_t safe_hi = lo <= hi ? std::max(hi, transverse) : transverse;
  const int32_t start = vertical ? coord.get_y() : coord.get_x();
  const bool positive = edge == MacroPinEdge::kNorth || edge == MacroPinEdge::kEast;
  const int32_t escape_lo = positive ? start : start - detection_distance;
  const int32_t escape_hi = positive ? start + detection_distance : start;
  return vertical ? PlanarRect(safe_lo, escape_lo, safe_hi, escape_hi) : PlanarRect(escape_lo, safe_lo, escape_hi, safe_hi);
}

void DetailedRouter::exemptPinShape(DRModel& dr_model, DRBox& dr_box)
{
  int32_t detection_distance = RTDM.getDatabase().get_detection_distance();
  std::vector<RoutingLayer>& routing_layer_list = RTDM.getDatabase().get_routing_layer_list();
  std::vector<DRNet>& dr_net_list = dr_model.get_dr_net_list();
  DRBoxGraph& graph = dr_box.get_box_graph();
  auto& routing_fixed_rect_rtree_map = RTDM.getDatabase().get_type_layer_fixed_rect_rtree_map()[true];
  const auto overlapsFixedMetal = [&](const DRPin& pin, const AccessPoint& ap, int32_t below) {
    const auto& layers = RTDM.getDatabase().get_layer_via_master_list();
    if (below < 0 || size_t(below) >= layers.size() || layers[below].empty())
      return true;
    const auto& candidates = ap.get_candidate_via_list();
    const auto match = std::ranges::find(candidates, below, &ViaMasterIdx::get_below_layer_idx);
    if (!pin.get_is_core() && match == candidates.end())
      return true;
    const int32_t idx = match == candidates.end() ? 0 : match->get_via_idx();
    if (idx < 0 || size_t(idx) >= layers[below].size())
      return true;
    const auto& via = layers[below][idx];
    for (const auto* enclosure : {&via.get_below_enclosure(), &via.get_above_enclosure()}) {
      const int32_t layer = enclosure->get_layer_idx();
      if (layer == ap.get_layer_idx() && ap.get_landing_tier() == PALandingTier::kEnclosureInPin)
        continue;
      auto found = routing_fixed_rect_rtree_map.find(layer);
      if (found == routing_fixed_rect_rtree_map.end())
        continue;
      const auto metal = RTUTIL.getOffsetRect(*enclosure, ap.get_real_coord());
      const bool covered_by_pin = !pin.get_is_core()
                                  && std::ranges::any_of(pin.get_routing_shape_list(), [&](const EXTLayerRect& pin_shape) {
                                       return pin_shape.get_layer_idx() == layer && RTUTIL.isInside(pin_shape.get_real_rect(), metal);
                                     });
      const int32_t check_margin = (!pin.get_is_core() && !covered_by_pin) ? routing_layer_list[layer].getPRLSpacing(metal) : 0;
      const auto query_box = RTUTIL.convertToBGRectInt(check_margin > 0 ? RTUTIL.getEnlargedRect(metal, check_margin) : metal);
      const auto& tree = found->second;
      for (auto hit = tree.qbegin(bgi::intersects(query_box)); hit != tree.qend(); ++hit) {
        if (hit->second.first != -1) {
          continue;
        }
        const PlanarRect& obs_rect = hit->second.second->get_real_rect();
        if (RTUTIL.isOpenOverlap(metal, obs_rect)) {
          return true;
        }
        if (check_margin > 0) {
          int32_t req = check_margin;
          if (const Obstacle* obs_meta = RTDM.findObstacle(hit->second.second, true); obs_meta != nullptr && obs_meta->is_keepout_blockage()) {
            req = obs_meta->get_min_spacing() > 0
                      ? obs_meta->get_min_spacing()
                      : (obs_meta->get_effective_width() > 0 ? routing_layer_list[layer].getPRLSpacing(obs_meta->get_effective_width()) : 0);
          }
          if (req > 0 && RTUTIL.getEuclideanDistance(metal, obs_rect) < req) {
            return true;
          }
        }
      }
    }
    return false;
  };
  // An edge can serve several pins with different masters. Delay exemptions
  // until every enclosure sharing that edge has been checked.
  constexpr auto above = DRBoxGraph::orientationIndex(Orientation::kAbove);
  std::vector<uint32_t> exempt_edges;
  std::unordered_set<uint32_t> protected_edges;
  const auto exemptCoreAP = [&](int32_t net_idx, const DRPin& pin, const AccessPoint& access_point, bool is_primary) {
    const auto& coord = access_point.get_real_coord();
    const uint32_t id = graph.findNodeId(access_point.get_layer_idx(), coord.get_x(), coord.get_y());
    if (id == kInvalidDRNodeId)
      return;
    for (Orientation orient : {Orientation::kAbove, Orientation::kBelow}) {
      const uint8_t o = DRBoxGraph::orientationIndex(orient);
      const int32_t fixed = graph.edges()[id].fixed_net[o];
      const bool hard_obs = graph.hasHardObs(id, o);
      if (fixed != -1 && fixed != kDRManyNetIdx && !hard_obs)
        continue;
      const uint32_t neighbor = graph.neighborId(id, o);
      if (neighbor == kInvalidDRNodeId)
        continue;
      const uint32_t lower = o == above ? id : neighbor;
      const int32_t below_layer = orient == Orientation::kAbove ? access_point.get_layer_idx() : access_point.get_layer_idx() - 1;
      if (((!is_primary || !pin.get_is_core()) && RTDM.hasFixedCutObstacleConflict(net_idx, access_point, below_layer))
          || overlapsFixedMetal(pin, access_point, below_layer))
        protected_edges.insert(lower);
      else
        exempt_edges.push_back(lower);
    }
  };

  for (auto& [dr_net_idx, access_point_set] : dr_box.get_net_access_point_map()) {
    std::vector<DRPin>& dr_pin_list = dr_net_list[dr_net_idx].get_dr_pin_list();
    for (AccessPoint* access_point : access_point_set) {
      DRPin& dr_pin = dr_pin_list[access_point->get_pin_idx()];
      std::vector<AccessPoint> storage;
      const auto active_candidates = getResultPinCandidates(dr_model, dr_model.get_curr_result(), dr_net_idx, dr_pin, storage);
      if (dr_pin.get_is_core()) {
        if (!active_candidates.empty()) {
          for (size_t i = 0; i < active_candidates.size(); ++i) {
            exemptCoreAP(dr_net_idx, dr_pin, active_candidates[i], i == 0);
          }
        } else {
          exemptCoreAP(dr_net_idx, dr_pin, *access_point, true);
        }
      } else {
        const auto exemptNonCoreAP = [&](const AccessPoint& ap, bool is_primary) {
          if (!ap.get_candidate_via_list().empty()) {
            exemptCoreAP(dr_net_idx, dr_pin, ap, is_primary);
          }
          const int32_t layer_idx = ap.get_layer_idx();
          if (layer_idx < 0 || layer_idx >= graph.nz()) {
            return;
          }
          const auto& layer = routing_layer_list[layer_idx];
          const int32_t half_min_width = layer.get_min_width() / 2;
          const auto exempt_orientation_list = getExemptOrientationList(dr_pin, layer.isPreferH());
          auto rtree_iter = routing_fixed_rect_rtree_map.find(layer_idx);
          const auto real_rect = getPinExemptionRect(dr_pin, ap, layer.get_min_width(), detection_distance);
          const auto& grid = graph.layer(layer_idx);
          const auto grid_rect = Utility::getTrackGrid(real_rect, grid.x_coords, grid.y_coords);
          if (grid_rect.get_ll_x() < 0)
            return;
          for (int32_t x = grid_rect.get_ll_x(); x <= grid_rect.get_ur_x(); x++) {
            for (int32_t y = grid_rect.get_ll_y(); y <= grid_rect.get_ur_y(); y++) {
              const uint32_t id = graph.nodeId(layer_idx, x, y);
              const PlanarCoord coord = graph.getPlanarCoord(id);
              bool within_other_pin = false;
              if (rtree_iter != routing_fixed_rect_rtree_map.end()) {
                PlanarRect query_rect(coord, coord);
                for (auto query_iter = rtree_iter->second.qbegin(bgi::intersects(RTUTIL.convertToBGRectInt(query_rect)));
                     query_iter != rtree_iter->second.qend(); query_iter++) {
                  if (query_iter->second.first == dr_net_idx) {
                    continue;
                  }
                  within_other_pin = true;
                  break;
                }
              }
              if (within_other_pin) {
                continue;
              }
              for (Orientation orientation : exempt_orientation_list) {
                const uint8_t o = DRBoxGraph::orientationIndex(orientation);
                const uint32_t neighbor_id = graph.neighborId(id, o);
                if (neighbor_id == kInvalidDRNodeId) {
                  continue;
                }
                bool wire_overlaps_obs = false;
                if (rtree_iter != routing_fixed_rect_rtree_map.end()) {
                  const PlanarCoord neighbor_coord = graph.getPlanarCoord(neighbor_id);
                  const PlanarRect wire_rect = RTUTIL.getEnlargedRect(RTUTIL.getRect(coord, neighbor_coord), half_min_width);
                  for (auto hit = rtree_iter->second.qbegin(bgi::intersects(RTUTIL.convertToBGRectInt(wire_rect))); hit != rtree_iter->second.qend(); ++hit) {
                    if (hit->second.first == dr_net_idx) {
                      continue;
                    }
                    if (RTUTIL.isOpenOverlap(wire_rect, hit->second.second->get_real_rect())) {
                      wire_overlaps_obs = true;
                      break;
                    }
                  }
                }
                if (wire_overlaps_obs) {
                  continue;
                }
                graph.delFixedRectNet(id, o, -1);
                graph.delFixedRectNet(neighbor_id, o ^ 1U, -1);
                graph.delHardObsEdge(id, o);
                graph.delHardObsEdge(neighbor_id, o ^ 1U);
              }
            }
          }
        };
        if (!active_candidates.empty()) {
          for (size_t i = 0; i < active_candidates.size(); ++i) {
            exemptNonCoreAP(active_candidates[i], i == 0);
          }
        } else {
          exemptNonCoreAP(*access_point, true);
        }
      }
    }
  }
  for (uint32_t lower : exempt_edges) {
    if (!protected_edges.contains(lower)) {
      const uint32_t upper = graph.neighborId(lower, above);
      graph.delFixedRectNet(lower, above, -1);
      graph.delFixedRectNet(upper, above ^ 1U, -1);
      graph.delHardObsEdge(lower, above);
      graph.delHardObsEdge(upper, above ^ 1U);
    }
  }
}

std::vector<Orientation> DetailedRouter::getExemptOrientationList(DRPin& dr_pin, bool prefer_horizontal)
{
  if (dr_pin.get_is_macro()) {
    switch (dr_pin.get_macro_pin_edge()) {
      case MacroPinEdge::kNorth:
        return {Orientation::kNorth};
      case MacroPinEdge::kSouth:
        return {Orientation::kSouth};
      case MacroPinEdge::kEast:
        return {Orientation::kEast};
      case MacroPinEdge::kWest:
        return {Orientation::kWest};
      default:
        break;
    }
  }
  if (prefer_horizontal) {
    return {Orientation::kEast, Orientation::kWest};
  }
  return {Orientation::kSouth, Orientation::kNorth};
}

namespace {

std::vector<DRTask*> collectNetTasks(DRBox& dr_box, int32_t net_idx)
{
  std::vector<DRTask*> net_task_list;
  for (int32_t task_idx : dr_box.get_task_order_list()) {
    DRTask* dr_task = &dr_box.get_dr_task_list()[task_idx];
    if (dr_task->get_net_idx() == net_idx) {
      net_task_list.push_back(dr_task);
    }
  }
  return net_task_list;
}

}  // namespace

bool DetailedRouter::routeDRBox(DRBox& dr_box, DRProgressGuard* repair_progress, const std::vector<int32_t>* clean_candidates)
{
  DRCleanProgress clean_progress;
  const bool rank_by_physical_drc = repair_progress && repair_progress->rank_by_physical_drc;
  const bool prune_clean = dr_box.get_dr_iter_param()->get_reroute_clean_box();
  std::vector<int32_t> net_route_order_list;
  std::vector<int32_t> routing_net_list = initTaskSchedule(dr_box, net_route_order_list);
  std::optional<DRPendingAccessGuard> pending_access;
  if (dr_box.get_repair_joint_initial()) {
    scheduleJointRepair(dr_box, net_route_order_list, routing_net_list);
    pending_access.emplace(*this, dr_box, routing_net_list);
    for (int32_t net_idx : routing_net_list) {
      resetDRNetResult(dr_box, net_idx, collectNetTasks(dr_box, net_idx));
    }
  }
  bool clean_result = false;
  if (dr_box.get_dr_iter_param()->get_reroute_clean_box()) {
    routing_net_list = clean_candidates ? *clean_candidates : net_route_order_list;
  }
  if (dr_box.get_initial_routing() && !pending_access)
    pending_access.emplace(*this, dr_box, routing_net_list);
  if (repair_progress) {
    repair_progress->first_schedule = routing_net_list;
    observeRepairProgress(*repair_progress, dr_box, 0, !routing_net_list.empty());
  }
  std::set<ViolationHistoryKey> prev_batch_violation_keys;
  auto& curr_violations = dr_box.get_curr_result().get_route_violation_list();
  while (!routing_net_list.empty()) {
    const int completed_work = static_cast<int>(routing_net_list.size());
    for (int32_t net_idx : routing_net_list) {
      routeDRNet(dr_box, net_idx);
      if (pending_access)
        pending_access->retire(net_idx);
    }
    pending_access.reset();
    // Untouched routes predate this batch; record the actual order independently of task priority.
    std::set<int32_t> routing_net_set(routing_net_list.begin(), routing_net_list.end());
    std::vector<int32_t> next_net_route_order_list;
    next_net_route_order_list.reserve(net_route_order_list.size());
    for (int32_t net_idx : net_route_order_list) {
      if (!RTUTIL.exist(routing_net_set, net_idx)) {
        next_net_route_order_list.push_back(net_idx);
      }
    }
    next_net_route_order_list.insert(next_net_route_order_list.end(), routing_net_list.begin(), routing_net_list.end());
    net_route_order_list.swap(next_net_route_order_list);
    updateRouteViolationList(dr_box, getIncrementalBoxRouteViolationList(dr_box), prev_batch_violation_keys);
    const bool saved = updateBestResult(dr_box, rank_by_physical_drc);
    // Retain zero-DRC final-window candidates for profitable subset recovery even when the full edit fails acceptance.
    if (curr_violations.empty() && (!dr_box.get_dr_iter_param()->is_final_clean() || saved)) {
      clean_result = true;
    }
    updateTaskSchedule(dr_box, net_route_order_list, routing_net_list);
    if (prune_clean && observeCleanProgress(clean_progress, dr_box, completed_work, !routing_net_list.empty()))
      break;
    if (repair_progress && observeRepairProgress(*repair_progress, dr_box, completed_work, !routing_net_list.empty()))
      break;
    if (dr_box.get_refinement() && observeMiddleBatch(dr_box, completed_work, !routing_net_list.empty()))
      break;
  }
  return clean_result;
}

std::vector<int32_t> DetailedRouter::initTaskSchedule(DRBox& dr_box, std::vector<int32_t>& net_route_order_list)
{
  net_route_order_list.clear();
  std::set<int32_t> visited_net_set;
  for (int32_t task_idx : dr_box.get_task_order_list()) {
    int32_t net_idx = dr_box.get_dr_task_list()[task_idx].get_net_idx();
    if (visited_net_set.insert(net_idx).second) {
      net_route_order_list.push_back(net_idx);
    }
  }
  std::vector<int32_t> routing_net_list;
  if (dr_box.get_initial_routing()) {
    std::ranges::sort(net_route_order_list);
    routing_net_list = net_route_order_list;
  } else {
    // A newly built repair box has no local routing history yet.
    updateTaskSchedule(dr_box, net_route_order_list, routing_net_list);
  }
  return routing_net_list;
}

void DetailedRouter::updateGraph(DRBox& dr_box, ChangeType change_type, int32_t net_idx, std::vector<Segment<LayerCoord>>& segment_list,
                                 std::vector<EXTLayerRect>& patch_list)
{
  for (Segment<LayerCoord>& segment : segment_list) {
    updateRoutedRectToGraph(dr_box, change_type, net_idx, segment);
  }
  for (EXTLayerRect& patch : patch_list) {
    updateRoutedRectToGraph(dr_box, change_type, net_idx, patch, true);
  }
}

void DetailedRouter::resetDRNetResult(DRBox& dr_box, int32_t net_idx, const std::vector<DRTask*>& net_task_list)
{
  dr_box.markDRCCacheNetDirty(net_idx);
  if (dr_box.get_routed_shape_index().isBuilt()) {
    dr_box.get_routed_shape_index().removeNet(net_idx);
  }
  std::set<int32_t> routing_component_set;
  for (DRTask* dr_task : net_task_list) {
    routing_component_set.insert(dr_task->get_component_idx());
  }
  std::vector<Segment<LayerCoord>>& result_list = dr_box.get_curr_result().get_net_own_result_map()[net_idx];
  std::vector<EXTLayerRect>& patch_list = dr_box.get_curr_result().get_net_own_patch_map()[net_idx];
  std::vector<Segment<LayerCoord>> empty_result_list;
  updateGraph(dr_box, ChangeType::kDel, net_idx, empty_result_list, patch_list);
  patch_list.clear();

  std::vector<EXTLayerRect> empty_patch_list;
  std::map<int32_t, std::vector<Segment<LayerCoord>>>& component_result_map = dr_box.get_net_component_result_map()[net_idx];
  result_list.clear();
  for (auto component_iter = component_result_map.begin(); component_iter != component_result_map.end();) {
    auto& [component_idx, component_result_list] = *component_iter;
    if (RTUTIL.exist(routing_component_set, component_idx)) {
      updateGraph(dr_box, ChangeType::kDel, net_idx, component_result_list, empty_patch_list);
      component_iter = component_result_map.erase(component_iter);
      continue;
    }
    component_iter++;
  }
}

void DetailedRouter::routeDRNet(DRBox& dr_box, int32_t net_idx)
{
  const auto net_task_list = collectNetTasks(dr_box, net_idx);
  if (net_task_list.empty()) {
    RTLOG.error(Loc::current(), "The routing net has no task! net_idx: ", net_idx);
  }
  resetDRNetResult(dr_box, net_idx, net_task_list);
  std::vector<Segment<LayerCoord>>& result_list = dr_box.get_curr_result().get_net_own_result_map()[net_idx];
  std::map<int32_t, std::vector<Segment<LayerCoord>>>& component_result_map = dr_box.get_net_component_result_map()[net_idx];
  for (DRTask* dr_task : net_task_list) {
    routeDRTask(dr_box, dr_task);
  }
  for (const auto& [component_idx, component_result_list] : component_result_map) {
    result_list.insert(result_list.end(), component_result_list.begin(), component_result_list.end());
  }
  updateNetShapeIndex(dr_box, net_idx);
  patchDRTask(dr_box, net_task_list.front());
  dr_box.markDRCCacheNetDirty(net_idx);
  dr_box.get_net_routed_times_map()[net_idx]++;
}

void DetailedRouter::routeDRTask(DRBox& dr_box, DRTask* dr_task)
{
  initSingleRouteTask(dr_box, dr_task);
  while (!isConnectedAllEnd(dr_box)) {
    if (!routeSinglePath(dr_box)) {
      if (dr_box.get_repair_strict_obstacles()) {
        dr_box.get_route_state().resetFailedTask(dr_box.get_box_graph());
        throw DRRepairNoPath(dr_task->get_net_idx());
      }
      RTLOG.error(Loc::current(), "No DR path in box (", dr_box.get_dr_box_id().get_x(), ",", dr_box.get_dr_box_id().get_y(), "), net ", dr_task->get_net_idx(),
                  ", component ", dr_task->get_component_idx(), ", task ", dr_task->get_task_idx(), "!");
    }
    updatePathResult(dr_box);
    updateDirectionSet(dr_box);
    resetStartAndEnd(dr_box);
    dr_box.get_route_state().resetPath();
  }
  updateTaskResult(dr_box);
  dr_box.get_route_state().resetTask(dr_box.get_box_graph());
}

void DetailedRouter::initSingleRouteTask(DRBox& dr_box, DRTask* dr_task)
{
  DRRouteState& route_state = dr_box.get_route_state();
  DRBoxGraph& graph = dr_box.get_box_graph();
  const auto source_access_point_map = indexAccessPointsWithVias(dr_box, dr_task->get_net_idx());

  route_state.set_curr_route_task(dr_task);
  if ((dr_box.get_initial_routing() || dr_box.get_guide_demotion_layer_mask() != 0) && dr_task->get_ta_layer_mask() != 0) {
    route_state.initTAGuide(dr_box.get_gcell_x_size(), dr_box.get_gcell_y_size());
  }
  route_state.get_open_queue().prepareNodeIds(graph.size());
  const std::vector<DRGroup>& dr_group_list = dr_task->get_dr_group_list();
  for (size_t group_idx = 0; group_idx < dr_group_list.size(); group_idx++) {
    std::vector<uint32_t> node_list;
    const DRGroup& group = dr_group_list[group_idx];
    const auto& group_vias = group.get_coord_via_master_map();
    for (const auto& [coord, direction_set] : group.get_coord_direction_map()) {
      const uint32_t id = graph.findNodeId(coord.get_layer_idx(), coord.get_x(), coord.get_y());
      if (id == kInvalidDRNodeId)
        RTLOG.error(Loc::current(), "Missing DR terminal on layer ", coord.get_layer_idx());
      route_state.setDirtyDirection(graph, id, direction_set);
      node_list.push_back(id);
      if ((graph.edges()[id].flags & kDRFlagHasAPVia) != 0) {
        continue;
      }
      ViaMasterIdx required_via;
      // The group includes the committed master, which can supersede the PA choice.
      if (auto via = group_vias.find(coord); via != group_vias.end()) {
        required_via = via->second;
      } else if (auto source = source_access_point_map.find(coord); source != source_access_point_map.end()) {
        required_via = getRequiredAPViaMasterIdx(dr_task->get_net_idx(), *source->second);
      }
      if (required_via.isValid()) {
        route_state.addAPViaConstraint(graph, id, required_via);
      }
    }
    if (group_idx == 0) {
      route_state.get_start_node_list_list().push_back(std::move(node_list));
    } else {
      route_state.get_end_node_list_list().push_back(std::move(node_list));
    }
  }
  route_state.get_path_node_list().clear();
  route_state.get_routing_segment_list().clear();
}

bool DetailedRouter::isConnectedAllEnd(DRBox& dr_box)
{
  DRRouteState& route_state = dr_box.get_route_state();
  return route_state.get_end_node_list_list().empty();
}

namespace {

struct DRSearchContext
{
  DRSearchContext(DRBox& box, DRBoxGraph& graph, DRRouteState& state, int32_t route_net_idx)
      : targets(state.get_active_targets()),
        prefer_wire_unit(box.get_dr_iter_param()->get_prefer_wire_unit()),
        non_prefer_wire_unit(box.get_dr_iter_param()->get_non_prefer_wire_unit()),
        off_track_wire_unit(box.get_dr_iter_param()->get_off_track_wire_unit()),
        via_unit(box.get_dr_iter_param()->get_via_unit()),
        heuristic(graph.heuristic(prefer_wire_unit, non_prefer_wire_unit, via_unit)),
        bend_unit(box.get_dr_iter_param()->get_bend_unit()),
        fixed_rect_unit(box.get_dr_iter_param()->get_fixed_rect_unit()),
        routed_rect_unit(box.get_dr_iter_param()->get_routed_rect_unit()),
        self_wire_unit(box.get_dr_iter_param()->get_effective_self_wire_unit()),
        violation_unit(0.25 * box.get_dr_iter_param()->get_violation_unit()),
        net_idx(route_net_idx),
        allow_pin_short_jog(box.get_dr_iter_param()->get_allow_pin_short_jog()),
        strict_obstacles(box.get_repair_strict_obstacles()),
        hard_obs_mask(graph.hardObsMask()),
        check_ta_guide((box.get_initial_routing() || box.get_guide_demotion_layer_mask() != 0) && state.hasTAGuide()),
        ta_guide_fallback_to_task_mask(box.get_initial_routing()),
        guide_demotion_layer_mask(box.get_initial_routing() ? ~uint64_t{0} : box.get_guide_demotion_layer_mask()),
        guide_demotion_weight(box.get_initial_routing() ? 1.5 : box.get_guide_demotion_weight()),
        ta_guide_ptr(state.getTAGuideData()),
        ta_guide_size(state.getTAGuideSize()),
        ta_guide_gcell_y_size(state.getTAGuideGCellYSize()),
        ta_guide_task_mask(state.getTAGuideTaskMask()),
        evacuation_penalty(box.get_evacuation_core_penalty()),
        evacuation_layer_mask(box.get_evacuation_layer_mask()),
        has_evac_core(evacuation_penalty > 0.0),
        congested_lift_ptr(box.get_congested_lift_gcell_mask().data()),
        congested_lift_size(box.get_congested_lift_gcell_mask().size()),
        congested_lift_gcell_y_size(box.get_gcell_y_size()),
        congested_lift_weight(box.get_congested_lift_weight()),
        has_congested_lift(!box.get_initial_routing() && !has_evac_core && congested_lift_size > 0 && congested_lift_weight > 0.0),
        via_masters(RTDM.getDatabase().get_layer_via_master_list())
  {
    if (has_evac_core) {
      const PlanarRect& core = box.get_evacuation_core_rect();
      x_in_evac.resize(graph.nz());
      y_in_evac.resize(graph.nz());
      for (int32_t z = 0; z < graph.nz(); ++z) {
        const auto& grid = graph.layer(z);
        x_in_evac[z].resize(grid.nx);
        y_in_evac[z].resize(grid.ny);
        for (int32_t x = 0; x < grid.nx; ++x)
          x_in_evac[z][x] = core.get_ll_x() <= grid.x_coords[x] && grid.x_coords[x] <= core.get_ur_x();
        for (int32_t y = 0; y < grid.ny; ++y)
          y_in_evac[z][y] = core.get_ll_y() <= grid.y_coords[y] && grid.y_coords[y] <= core.get_ur_y();
      }
    }
  }

  bool monotone() const
  {
    return prefer_wire_unit >= 0 && non_prefer_wire_unit >= prefer_wire_unit && off_track_wire_unit >= 0 && via_unit >= 0 && bend_unit >= 0
           && self_wire_unit >= 0 && fixed_rect_unit >= 0 && routed_rect_unit >= 0 && violation_unit >= 0 && guide_demotion_weight >= 0
           && congested_lift_weight >= 0 && evacuation_penalty >= 0;
  }

  bool isHardObsEdge(uint32_t u, uint32_t v, uint8_t o, uint8_t opposite) const
  {
    return (((hard_obs_mask[u] >> o) | (hard_obs_mask[v] >> opposite)) & 1U) != 0;
  }

  bool inEvacuationCore(int32_t z, int32_t x, int32_t y) const
  {
    return z < 64 && (evacuation_layer_mask & (uint64_t{1} << z)) != 0 && x_in_evac[z][x] && y_in_evac[z][y];
  }

  uint64_t getTAGuideMask(int16_t local_gx, int16_t local_gy) const
  {
    if (local_gx < 0 || local_gy < 0 || local_gy >= ta_guide_gcell_y_size)
      return 0;
    const size_t flat_idx = static_cast<size_t>(local_gx) * ta_guide_gcell_y_size + local_gy;
    return flat_idx < ta_guide_size ? ta_guide_ptr[flat_idx] : 0;
  }

  uint64_t getCongestedLiftMask(int16_t local_gx, int16_t local_gy) const
  {
    if (local_gx < 0 || local_gy < 0 || local_gy >= congested_lift_gcell_y_size)
      return 0;
    const size_t flat_idx = static_cast<size_t>(local_gx) * congested_lift_gcell_y_size + local_gy;
    return flat_idx < congested_lift_size ? congested_lift_ptr[flat_idx] : 0;
  }

  template <bool strict>
  double nodeCost(const DRNodeEdgeState& edge, uint8_t o, bool in_evacuation_core) const
  {
    const int32_t fixed_net = edge.fixed_net[o];
    const int32_t routed_net = edge.routed_net[o];
    const double fixed_cost = (fixed_net == kDRNoNetIdx || fixed_net == net_idx) ? 0.0 : fixed_rect_unit;
    const double routed_cost = (routed_net == kDRNoNetIdx || routed_net == net_idx) ? 0.0 : routed_rect_unit;
    if (strict && (fixed_cost > 0.0 || routed_cost > 0.0))
      return std::numeric_limits<double>::infinity();
    double cost = 0.0;
    cost += fixed_cost;
    cost += routed_cost;
    const int32_t count = edge.violation_cnt[o];
    cost += count > 0 ? std::min(count, kDRMaxViolationAccum) * violation_unit : 0.0;
    if (in_evacuation_core)
      cost += evacuation_penalty;
    return cost;
  }

  double targetBase(const DREndTarget& t, int32_t z, int32_t x, int32_t y) const
  {
    return heuristic.estimate(z, t.z, std::abs(int64_t{x} - t.x), std::abs(int64_t{y} - t.y));
  }

  bool prepareApproach(const DRBoxGraph& graph, const DRRouteState& state);
  uint32_t prepareReverse(const DRBoxGraph& graph, DRRouteState& state, uint32_t budget);
  double estimate(const DRBoxGraph& graph, uint32_t id, int32_t z, int32_t x, int32_t y) const;

  std::span<DREndTarget> targets;
  const DRReverseSearch* reverse = nullptr;
  double frontier = 0;
  bool approach = false;
  const double prefer_wire_unit;
  const double non_prefer_wire_unit;
  const double off_track_wire_unit;
  const double via_unit;
  const DRLayerHeuristic& heuristic;
  const double bend_unit;
  const double fixed_rect_unit;
  const double routed_rect_unit;
  const double self_wire_unit;
  const double violation_unit;
  const int32_t net_idx;
  const bool allow_pin_short_jog;
  const bool strict_obstacles;
  const uint8_t* const hard_obs_mask;
  bool forbid_hard_obs = true;
  const bool check_ta_guide;
  const bool ta_guide_fallback_to_task_mask;
  const uint64_t guide_demotion_layer_mask;
  const double guide_demotion_weight;
  const uint64_t* const ta_guide_ptr;
  const size_t ta_guide_size;
  const int32_t ta_guide_gcell_y_size;
  const uint64_t ta_guide_task_mask;
  const double evacuation_penalty;
  const uint64_t evacuation_layer_mask;
  const bool has_evac_core;
  const uint64_t* const congested_lift_ptr;
  const size_t congested_lift_size;
  const int32_t congested_lift_gcell_y_size;
  const double congested_lift_weight;
  const bool has_congested_lift;
  const std::vector<std::vector<ViaMaster>>& via_masters;
  std::vector<std::vector<uint8_t>> x_in_evac;
  std::vector<std::vector<uint8_t>> y_in_evac;
};

constexpr int16_t kWideParentViaIdx = -2;
constexpr uint32_t kDRDefaultReverseBudget = 32;
constexpr double kDRHardObsPenaltyScale = 10.0;

int32_t selectDieLegalViaIdx(const std::vector<ViaMaster>& masters, const PlanarCoord& site)
{
  for (size_t i = 0; i < masters.size(); ++i) {
    if (masters[i].fitsInDie(site)) {
      return static_cast<int32_t>(i);
    }
  }
  return -1;
}

double addWirePenalties(double wire_cost, double wire_length, bool is_h, bool is_prefer, int32_t zu, int32_t xu, int32_t yu, int32_t xv, int32_t yv,
                        const DRSearchContext& ctx, const DRBoxGraph& graph)
{
  const auto& grid = graph.layer(zu);
  const auto& layer = grid.param;
  if (!(is_h ? graph.yOnTrack(zu, yu) : graph.xOnTrack(zu, xu))) {
    wire_cost += wire_length * ctx.off_track_wire_unit;
  }
  bool demoted = false;
  if (is_prefer && ctx.check_ta_guide && layer.higher_same_dir_mask != 0 && zu < 64 && (ctx.guide_demotion_layer_mask & (uint64_t{1} << zu)) != 0) {
    const uint64_t gcell_mask
        = ctx.getTAGuideMask(grid.x_local_gcell[xu], grid.y_local_gcell[yu]) | ctx.getTAGuideMask(grid.x_local_gcell[xv], grid.y_local_gcell[yv]);
    const uint64_t higher_mask = layer.higher_same_dir_mask;
    demoted = gcell_mask != 0 ? ((gcell_mask & (uint64_t{1} << zu)) == 0 && (gcell_mask & higher_mask) != 0)
                              : (ctx.ta_guide_fallback_to_task_mask && (ctx.ta_guide_task_mask & higher_mask) != 0);
    if (demoted) {
      wire_cost += wire_length * (ctx.guide_demotion_weight * ctx.prefer_wire_unit);
    }
  }
  if (is_prefer && ctx.has_congested_lift && !demoted && zu < 64) {
    const uint64_t gcell_mask
        = ctx.getCongestedLiftMask(grid.x_local_gcell[xu], grid.y_local_gcell[yu]) | ctx.getCongestedLiftMask(grid.x_local_gcell[xv], grid.y_local_gcell[yv]);
    if ((gcell_mask & (uint64_t{1} << zu)) != 0) {
      wire_cost += wire_length * (ctx.congested_lift_weight * ctx.prefer_wire_unit);
    }
  }

  return wire_cost;
}

double viaEdgeCost(uint32_t u, uint32_t v, int32_t zu, int32_t zv, int32_t xu, int32_t yu, int32_t xv, int32_t yv, const DRSearchContext& ctx,
                   const DRBoxGraph& graph, const DRRouteState& route_state, int16_t& parent_via_idx)
{
  const auto& layer = graph.layerParam(zu);
  const auto& edges = graph.edges();
  const auto& eu = edges[u];
  const auto& ev = edges[v];
  double via_cost = ctx.via_unit;
  if (ctx.off_track_wire_unit > 0.0) {
    const DRLayerSearchParam& v_layer = graph.layerParam(zv);
    if (layer.routing_hv && v_layer.routing_hv && !graph.isViaOnTrack(zu, xu, yu, zv, xv, yv)) {
      const int32_t via_pitch = std::max(layer.track_pitch, v_layer.track_pitch);
      if (via_pitch > 0) {
        double off_track_via_penalty = 3.0 * ctx.off_track_wire_unit * static_cast<double>(via_pitch);
        if (ctx.routed_rect_unit > 0.0) {
          off_track_via_penalty = std::min(off_track_via_penalty, 0.75 * ctx.routed_rect_unit);
        }
        via_cost += off_track_via_penalty;
      }
    }
  }
  const int32_t below_layer_idx = std::min(zu, zv);
  if (below_layer_idx < 0 || static_cast<size_t>(below_layer_idx) >= ctx.via_masters.size()) {
    RTLOG.error(Loc::current(), "The via edge has an invalid below layer! layer_idx: ", below_layer_idx);
  }
  const auto& masters = ctx.via_masters[below_layer_idx];
  if (masters.empty()) {
    return std::numeric_limits<double>::infinity();
  }
  const PlanarCoord site(graph.xCoord(zu, xu), graph.yCoord(zu, yu));
  if (((eu.flags | ev.flags) & kDRFlagHasAPVia) != 0) {
    int32_t via_idx = -1;
    for (uint32_t id : {u, v}) {
      if ((edges[id].flags & kDRFlagHasAPVia) == 0) {
        continue;
      }
      const ViaMasterIdx& required = *route_state.findAPViaConstraint(id);
      if (required.get_below_layer_idx() != below_layer_idx || (via_idx >= 0 && via_idx != required.get_via_idx())) {
        // No single via can satisfy both endpoint constraints.
        return std::numeric_limits<double>::infinity();
      }
      via_idx = required.get_via_idx();
    }
    if (via_idx < 0 || static_cast<size_t>(via_idx) >= masters.size() || !masters[via_idx].fitsInDie(site)) {
      return std::numeric_limits<double>::infinity();
    }
    parent_via_idx = via_idx <= std::numeric_limits<int16_t>::max() ? static_cast<int16_t>(via_idx) : kWideParentViaIdx;
  } else if (!masters.front().fitsInDie(site)) {
    const int32_t via_idx = selectDieLegalViaIdx(masters, site);
    if (via_idx < 0) {
      return std::numeric_limits<double>::infinity();
    }
    parent_via_idx = via_idx <= std::numeric_limits<int16_t>::max() ? static_cast<int16_t>(via_idx) : kWideParentViaIdx;
  }
  return via_cost;
}

// Include only path-independent lower-bound edge charges.
template <bool strict_obstacles>
double lowerBoundEdgeCost(uint32_t u, uint32_t v, uint8_t o, uint8_t opposite, const DRSearchContext& ctx, const DRBoxGraph& graph, const DRRouteState& state)
{
  constexpr double inf = std::numeric_limits<double>::infinity();
  const bool hard = ctx.isHardObsEdge(u, v, o, opposite);
  if (hard && ctx.forbid_hard_obs)
    return inf;
  const auto& edges = graph.edges();
  int32_t z, x, y;
  graph.decodeEdge(edges[u], u, z, x, y);
  int32_t zv, xv, yv;
  graph.decodeEdge(edges[v], v, zv, xv, yv);
  double cost = hard ? kDRHardObsPenaltyScale * ctx.fixed_rect_unit : 0.0;
  cost += ctx.nodeCost<strict_obstacles>(edges[u], o, ctx.has_evac_core && ctx.inEvacuationCore(z, x, y));
  cost += ctx.nodeCost<strict_obstacles>(edges[v], opposite, ctx.has_evac_core && ctx.inEvacuationCore(zv, xv, yv));
  if (!std::isfinite(cost))
    return inf;
  if (o >= 4) {
    int16_t ignored = -1;
    return cost + viaEdgeCost(u, v, z, zv, x, y, xv, yv, ctx, graph, state, ignored);
  }
  const bool horizontal = o < 2;
  const bool preferred = horizontal ? graph.layerParam(z).prefer_horizontal : graph.layerParam(z).prefer_vertical;
  const double length = horizontal ? graph.layer(z).dx_step[std::min(x, xv)] : graph.layer(z).dy_step[std::min(y, yv)];
  const double wire = length * (preferred ? ctx.prefer_wire_unit : ctx.non_prefer_wire_unit);
  return cost + addWirePenalties(wire, length, horizontal, preferred, z, x, y, xv, yv, ctx, graph);
}

bool DRSearchContext::prepareApproach(const DRBoxGraph& graph, const DRRouteState& state)
{
  reverse = nullptr;
  frontier = 0;
  approach = false;
  // Per-goal lower-bound offset from the cheapest incoming edge excess.
  for (auto& t : targets) {
    t.delta = std::numeric_limits<double>::infinity();
    for (uint8_t o = 0; o < 6; ++o) {
      if (!graph.hasNeighbor(t.id, o))
        continue;
      const auto w = graph.neighborId(t.id, o);
      const double cost = strict_obstacles ? lowerBoundEdgeCost<true>(w, t.id, o ^ 1U, o, *this, graph, state)
                                           : lowerBoundEdgeCost<false>(w, t.id, o ^ 1U, o, *this, graph, state);
      if (!std::isfinite(cost))
        continue;
      int32_t z, x, y;
      graph.decodeEdge(graph.edges()[w], w, z, x, y);
      const double h = targetBase(t, z, graph.xCoord(z, x), graph.yCoord(z, y));
      t.delta = std::min(t.delta, std::max(0.0, cost - h));
      if (t.delta == 0)
        break;
    }
    approach |= t.delta > 0;
  }
  return approach;
}

uint32_t DRSearchContext::prepareReverse(const DRBoxGraph& graph, DRRouteState& state, uint32_t budget)
{
  if (!budget) {
    frontier = 0;
    reverse = nullptr;
    return 0;
  }
  auto& scratch = state.get_reverse_search();
  scratch.begin(graph.size(), targets.size(), budget);
  for (const auto& t : targets)
    scratch.relax(t.id, 0);
  const auto base = [&](uint32_t id) {
    int32_t z, x, y;
    graph.decodeEdge(graph.edges()[id], id, z, x, y);
    double h = std::numeric_limits<double>::infinity();
    for (const auto& t : targets)
      h = std::min(h, targetBase(t, z, graph.xCoord(z, x), graph.yCoord(z, y)));
    return h;
  };

  uint32_t settled = 0;
  while (!scratch.heap.empty()) {
    const auto [dist, v] = scratch.heap.front();
    auto& label = scratch.labels[v];
    if (label.settled == scratch.epoch || dist != label.dist) {
      scratch.pop();
      continue;
    }
    if (settled == budget)
      break;
    scratch.pop();
    label.settled = scratch.epoch;
    ++settled;
    const double hv = base(v);
    for (uint8_t o = 0; o < 6; ++o) {
      if (!graph.hasNeighbor(v, o))
        continue;
      const auto w = graph.neighborId(v, o);
      if (scratch.labels[w].settled == scratch.epoch)
        continue;
      const double cost
          = strict_obstacles ? lowerBoundEdgeCost<true>(w, v, o ^ 1U, o, *this, graph, state) : lowerBoundEdgeCost<false>(w, v, o ^ 1U, o, *this, graph, state);
      if (!std::isfinite(cost))
        continue;
      scratch.relax(w, dist + std::max(0.0, cost + hv - base(w)));
    }
  }
  // Capping the exact reduced distances at the first unsettled key preserves
  // the triangle inequality. An exhausted frontier certifies unreachability.
  frontier = scratch.heap.empty() ? std::numeric_limits<double>::infinity() : scratch.heap.front().dist;
  reverse = frontier > 0 ? &scratch : nullptr;
  return settled;
}

double DRSearchContext::estimate(const DRBoxGraph& graph, uint32_t id, int32_t z, int32_t x, int32_t y) const
{
  if (graph.edges()[id].end_group_idx >= 0)
    return 0;
  const int32_t px = graph.xCoord(z, x), py = graph.yCoord(z, y);
  double base = std::numeric_limits<double>::infinity(), last = base;
  for (const auto& t : targets) {
    const double h = targetBase(t, z, px, py);
    base = std::min(base, h);
    if (approach)
      last = std::min(last, h + t.delta);
  }
  if (!reverse)
    return approach ? last : base;
  const auto& label = reverse->labels[id];
  const double bound = base + (label.settled == reverse->epoch ? label.dist : frontier);
  return approach ? std::max(last, bound) : bound;
}

template <bool strict_obstacles, bool uniform_grid>
bool searchDRPath(DRRouteState& route_state, DRBoxGraph& graph, DRSearchContext& ctx, uint32_t budget)
{
  const uint32_t cur_epoch = graph.nextEpoch();
  const bool monotone = ctx.monotone();
  if (monotone) {
    ctx.prepareApproach(graph, route_state);
    if (budget) {
      ctx.prepareReverse(graph, route_state, budget);
    }
  }
  const DRNodeEdgeState* edges = graph.edges().data();
  DRNodeSearchState* search = graph.search().data();
  auto& open_queue = route_state.get_open_queue();
  constexpr uint8_t open = static_cast<uint8_t>(DRNodeState::kOpen);
  constexpr uint8_t close = static_cast<uint8_t>(DRNodeState::kClose);
  const auto seed = [&](uint32_t id) {
    DRNodeSearchState& state = search[id];
    if (state.epoch == cur_epoch) {
      // Update duplicate seeds in place to preserve heap ordering for equal costs.
      const double h = state.estimated_cost;
      open_queue.update({0.0 + h, h, id, edges[id].neighbor_num});
      return;
    }
    int32_t z, x, y;
    graph.decodeEdge(edges[id], id, z, x, y);
    const double h = ctx.estimate(graph, id, z, x, y);
    route_state.markVisitedDirection(graph, id);
    if (!std::isfinite(h))
      return;
    state = {0.0, h, kInvalidDRNodeId, cur_epoch, 0, -1, open, 0};
    open_queue.push({0.0 + h, h, id, edges[id].neighbor_num});
  };
  for (const auto& start_group : route_state.get_start_node_list_list()) {
    for (uint32_t id : start_group) {
      seed(id);
    }
  }
  for (uint32_t id : route_state.get_path_node_list()) {
    seed(id);
  }

  while (!open_queue.empty()) {
    const uint32_t u = open_queue.popNonEmpty().node_id;
    DRNodeSearchState& su = search[u];
    su.state_pdir = static_cast<uint8_t>((su.state_pdir & ~0x3U) | close);
    const DRNodeEdgeState& eu = edges[u];
    int32_t zu, xu, yu;
    graph.decodeEdge(eu, u, zu, xu, yu);
    const auto& grid = graph.layer(zu);
    if (eu.end_group_idx >= 0) {
      route_state.set_path_head_node_id(u);
      route_state.set_end_node_list_idx(route_state.getActiveEndGroup(u, eu.end_group_idx));
      return true;
    }

    const DRLayerSearchParam& layer = grid.param;
    const double u_g = su.known_cost;
    const bool u_has_parent = su.parent_id != kInvalidDRNodeId;
    const uint8_t u_pdir = (su.state_pdir >> 2) & 0x3U;
    const int32_t u_np_len = su.non_prefer_len;
    const uint8_t u_dmask = eu.direction_mask;
    const bool u_evac = ctx.has_evac_core && ctx.inEvacuationCore(zu, xu, yu);

    uint8_t mask = eu.neighbor_mask;
    while (mask != 0) {
      const uint8_t o = static_cast<uint8_t>(std::countr_zero(mask));
      mask &= static_cast<uint8_t>(mask - 1);
      int32_t zv, xv, yv;
      const uint32_t v = graph.neighbor<uniform_grid>(u, zu, xu, yu, o, zv, xv, yv);
      DRNodeSearchState& sv = search[v];
      const bool v_visited = sv.epoch == cur_epoch;
      if (v_visited && (sv.state_pdir & 0x3U) == close) {
        continue;
      }
      const DRNodeEdgeState& ev = edges[v];
      const uint8_t opposite = o ^ 1U;
      // Skip degree-1 nodes whose only neighbor is the closed parent.
      if (ev.end_group_idx < 0 && ev.neighbor_mask == static_cast<uint8_t>(1U << opposite)) {
        continue;
      }

      const bool hard_obs = ctx.isHardObsEdge(u, v, o, opposite);
      if (ctx.forbid_hard_obs && hard_obs)
        continue;
      double via_cost = 0.0;
      int16_t parent_via_idx = -1;
      if (o >= 4) {
        via_cost = viaEdgeCost(u, v, zu, zv, xu, yu, xv, yv, ctx, graph, route_state, parent_via_idx);
        if (!std::isfinite(via_cost))
          continue;
      }

      // Preserve floating-point addition order to keep route costs reproducible.
      const bool v_evac = ctx.has_evac_core && ctx.inEvacuationCore(zv, xv, yv);
      double known_cost = 0.0;
      known_cost += u_g;
      if (hard_obs)
        known_cost += kDRHardObsPenaltyScale * ctx.fixed_rect_unit;
      known_cost += ctx.nodeCost<strict_obstacles>(eu, o, u_evac);
      known_cost += ctx.nodeCost<strict_obstacles>(ev, opposite, v_evac);
      if (strict_obstacles && !std::isfinite(known_cost)) {
        continue;
      }

      // Prune relaxations that cannot improve the incumbent cost.
      if (v_visited && monotone && sv.known_cost <= (o < 4 ? known_cost : known_cost + via_cost)) {
        continue;
      }

      double wire_cost = 0.0;
      double bend_cost = 0.0;
      int32_t next_np_len = 0;
      uint8_t next_pdir = 0;
      int32_t self_wire_len = u_np_len;
      if (o < 4) {
        const bool is_h = o < 2;
        const int32_t step_len = is_h ? grid.dx_step[xu - (o == 1)] : grid.dy_step[yu - (o == 2)];
        const double wire_length = step_len;
        const bool is_prefer = is_h ? layer.prefer_horizontal : layer.prefer_vertical;
        if (is_prefer) {
          wire_cost = wire_length * ctx.prefer_wire_unit;
        } else {
          const int32_t prev_for_wire = layer.track_pitch > 0 ? std::min(u_np_len, layer.max_tracked_non_prefer_len) : 0;
          wire_cost
              = drNonPreferWireCost(prev_for_wire, step_len, layer.track_pitch, ctx.non_prefer_wire_unit, layer.is_pin_access_layer, ctx.allow_pin_short_jog);
          next_np_len = static_cast<int32_t>(std::min<int64_t>(layer.non_prefer_clamp, static_cast<int64_t>(u_np_len) + step_len));
          self_wire_len = ev.end_group_idx >= 0 ? next_np_len : 0;
        }
        wire_cost = addWirePenalties(wire_cost, wire_length, is_h, is_prefer, zu, xu, yu, xv, yv, ctx, graph);

        next_pdir = static_cast<uint8_t>(is_h ? Direction::kHorizontal : Direction::kVertical);
        const uint8_t direction_bit = static_cast<uint8_t>(1U << next_pdir);
        if (u_has_parent ? (u_pdir != 0 && u_pdir != next_pdir) : (u_dmask != 0 && (u_dmask & direction_bit) == 0)) {
          bend_cost += ctx.bend_unit;
        }
        if (ev.direction_mask != 0 && (ev.direction_mask & direction_bit) == 0) {
          bend_cost += ctx.bend_unit;
        }
      }
      double self_cost = 0.0;
      if (0 < self_wire_len && self_wire_len < layer.target_self_wire_len) {
        self_cost += ctx.self_wire_unit;
      }

      known_cost += wire_cost;
      known_cost += via_cost;
      known_cost += bend_cost;
      known_cost += self_cost;
      if (strict_obstacles && !std::isfinite(known_cost)) {
        continue;
      }

      if (!v_visited || known_cost < sv.known_cost) {
        const double h = v_visited ? sv.estimated_cost : ctx.estimate(graph, v, zv, xv, yv);
        if (!std::isfinite(h))
          continue;
        sv = {known_cost, h, u, cur_epoch, next_np_len, parent_via_idx, static_cast<uint8_t>((next_pdir << 2) | open), 0};
        const DRHeapItem item{known_cost + h, h, v, ev.neighbor_num};
        if (v_visited) {
          open_queue.update(item);
          continue;
        }
        open_queue.push(item);
        if (ev.direction_mask != 0) [[unlikely]] {
          route_state.markVisitedDirection(graph, v);
        }
      }
    }
  }
  return false;
}

}  // namespace

bool DetailedRouter::routeSinglePath(DRBox& dr_box, std::optional<uint32_t> reverse_budget)
{
  DRRouteState& route_state = dr_box.get_route_state();
  DRBoxGraph& graph = dr_box.get_box_graph();
  route_state.syncActiveEnds(graph);
  DRSearchContext ctx(dr_box, graph, route_state, route_state.get_curr_route_task()->get_net_idx());
  const uint32_t budget = reverse_budget.value_or(kDRDefaultReverseBudget);
  const auto run = [&]<bool strict>() {
    return graph.isUniformGrid() ? searchDRPath<strict, true>(route_state, graph, ctx, budget) : searchDRPath<strict, false>(route_state, graph, ctx, budget);
  };
  if (ctx.strict_obstacles) {
    return run.operator()<true>();
  }
  if (run.operator()<false>())
    return true;
  // Retry the same terminals with a fresh graph epoch and a finite overlap cost.
  route_state.resetPath();
  ctx.forbid_hard_obs = false;
  return run.operator()<false>();
}

void DetailedRouter::updatePathResult(DRBox& dr_box)
{
  DRRouteState& route_state = dr_box.get_route_state();
  for (Segment<LayerCoord>& routing_segment : getRoutingSegmentListByNode(dr_box, route_state.get_path_head_node_id())) {
    route_state.get_routing_segment_list().push_back(routing_segment);
  }
}

std::vector<Segment<LayerCoord>> DetailedRouter::getRoutingSegmentListByNode(DRBox& dr_box, uint32_t node_id)
{
  const DRBoxGraph& graph = dr_box.get_box_graph();
  const DRRouteState& route_state = dr_box.get_route_state();
  const auto& search = graph.search();
  std::vector<Segment<LayerCoord>> routing_segment_list;
  uint32_t curr_id = node_id;
  LayerCoord curr_coord = graph.getCoord(curr_id);
  LayerCoord planar_first_coord;
  LayerCoord planar_second_coord;
  Orientation planar_orientation = Orientation::kNone;

  for (uint32_t parent_id = search[curr_id].parent_id; parent_id != kInvalidDRNodeId; parent_id = search[curr_id].parent_id) {
    const LayerCoord parent_coord = graph.getCoord(parent_id);
    const Orientation curr_orientation = RTUTIL.getOrientation(curr_coord, parent_coord);
    if (curr_coord.get_layer_idx() != parent_coord.get_layer_idx()) {
      if (planar_orientation != Orientation::kNone) {
        routing_segment_list.emplace_back(planar_first_coord, planar_second_coord);
        planar_orientation = Orientation::kNone;
      }
      const int16_t via_idx = search[curr_id].parent_via_idx;
      ViaMasterIdx via_master_idx;
      if (via_idx >= 0) {
        via_master_idx = ViaMasterIdx(std::min(curr_coord.get_layer_idx(), parent_coord.get_layer_idx()), via_idx);
      } else if (via_idx == kWideParentViaIdx) {
        const ViaMasterIdx* required = route_state.findAPViaConstraint(curr_id);
        if (required == nullptr) {
          required = route_state.findAPViaConstraint(parent_id);
        }
        if (required != nullptr) {
          via_master_idx = *required;
        } else {
          const int32_t below = std::min(curr_coord.get_layer_idx(), parent_coord.get_layer_idx());
          via_master_idx = ViaMasterIdx(below, selectDieLegalViaIdx(RTDM.getDatabase().get_layer_via_master_list()[below], curr_coord.get_planar_coord()));
        }
      }
      routing_segment_list.emplace_back(curr_coord, parent_coord, via_master_idx);
    } else if (curr_orientation == planar_orientation) {
      planar_second_coord = parent_coord;
    } else {
      if (planar_orientation != Orientation::kNone) {
        routing_segment_list.emplace_back(planar_first_coord, planar_second_coord);
      }
      planar_first_coord = curr_coord;
      planar_second_coord = parent_coord;
      planar_orientation = curr_orientation;
    }
    curr_id = parent_id;
    curr_coord = parent_coord;
  }
  if (planar_orientation != Orientation::kNone) {
    routing_segment_list.emplace_back(planar_first_coord, planar_second_coord);
  }
  return routing_segment_list;
}

void DetailedRouter::updateDirectionSet(DRBox& dr_box)
{
  DRRouteState& route_state = dr_box.get_route_state();
  DRBoxGraph& graph = dr_box.get_box_graph();
  const auto& search = graph.search();
  uint32_t curr_id = route_state.get_path_head_node_id();
  PlanarCoord curr_coord = graph.getPlanarCoord(curr_id);
  for (uint32_t parent_id = search[curr_id].parent_id; parent_id != kInvalidDRNodeId; parent_id = search[curr_id].parent_id) {
    const PlanarCoord parent_coord = graph.getPlanarCoord(parent_id);
    route_state.markDirtyDirection(graph, curr_id, DRNode::getDirectionMask(RTUTIL.getDirection(curr_coord, parent_coord)));
    route_state.markDirtyDirection(graph, parent_id, DRNode::getDirectionMask(RTUTIL.getDirection(parent_coord, curr_coord)));
    curr_id = parent_id;
    curr_coord = parent_coord;
  }
}

void DetailedRouter::resetStartAndEnd(DRBox& dr_box)
{
  DRRouteState& route_state = dr_box.get_route_state();
  const auto& search = dr_box.get_box_graph().search();
  auto& start_node_list_list = route_state.get_start_node_list_list();
  auto& end_node_list_list = route_state.get_end_node_list_list();
  auto& path_node_list = route_state.get_path_node_list();
  const uint32_t path_head_id = route_state.get_path_head_node_id();
  const int32_t end_group_idx = route_state.get_end_node_list_idx();

  end_node_list_list[end_group_idx].assign(1, path_head_id);
  uint32_t path_node_id = search[path_head_id].parent_id;
  if (path_node_id == kInvalidDRNodeId) {
    path_node_id = path_head_id;
  } else {
    while (search[path_node_id].parent_id != kInvalidDRNodeId) {
      path_node_list.push_back(path_node_id);
      path_node_id = search[path_node_id].parent_id;
    }
  }
  if (start_node_list_list.size() == 1) {
    start_node_list_list.front().assign(1, path_node_id);
  }
  start_node_list_list.push_back(end_node_list_list[end_group_idx]);
  end_node_list_list.erase(end_node_list_list.begin() + end_group_idx);
}

void DetailedRouter::updateTaskResult(DRBox& dr_box)
{
  DRRouteState& route_state = dr_box.get_route_state();
  DRTask* dr_task = route_state.get_curr_route_task();
  int32_t curr_net_idx = dr_task->get_net_idx();
  std::vector<Segment<LayerCoord>>& routing_segment_list = dr_box.get_net_component_result_map()[curr_net_idx][dr_task->get_component_idx()];
  routing_segment_list = getRoutingSegmentList(dr_box);
  // 新结果添加到graph
  for (Segment<LayerCoord>& routing_segment : routing_segment_list) {
    updateRoutedRectToGraph(dr_box, ChangeType::kAdd, curr_net_idx, routing_segment);
  }
}

std::vector<Segment<LayerCoord>> DetailedRouter::getRoutingSegmentList(DRBox& dr_box)
{
  DRRouteState& route_state = dr_box.get_route_state();
  DRTask* curr_route_task = route_state.get_curr_route_task();

  std::vector<Segment<LayerCoord>> via_segment_list;
  for (Segment<LayerCoord>& routing_segment : route_state.get_routing_segment_list()) {
    if (routing_segment.get_first().get_planar_coord() == routing_segment.get_second().get_planar_coord()
        && std::abs(routing_segment.get_first().get_layer_idx() - routing_segment.get_second().get_layer_idx()) == 1) {
      int32_t below_layer_idx = std::min(routing_segment.get_first().get_layer_idx(), routing_segment.get_second().get_layer_idx());
      if (routing_segment.hasValidViaMaster() && !isViaMasterIdxValid(routing_segment.get_via_master_idx(), below_layer_idx)) {
        RTLOG.error(Loc::current(), "The routed via has an invalid via master index! below_layer_idx: ", below_layer_idx,
                    ", via_idx: ", routing_segment.get_via_master_idx().get_via_idx());
      }
      via_segment_list.push_back(routing_segment);
    }
  }

  std::vector<LayerCoord> candidate_root_coord_list;
  std::map<LayerCoord, std::set<int32_t>, CmpLayerCoordByXASC> key_coord_pin_map;
  const std::vector<DRGroup>& dr_group_list = curr_route_task->get_dr_group_list();
  for (size_t i = 0; i < dr_group_list.size(); i++) {
    for (auto& [coord, _] : dr_group_list[i].get_coord_direction_map()) {
      candidate_root_coord_list.push_back(coord);
      key_coord_pin_map[coord].insert(static_cast<int32_t>(i));
    }
  }
  const auto merged = RTUTIL.getMergedSegmentListByFullFlow(candidate_root_coord_list, route_state.get_routing_segment_list(), key_coord_pin_map);

  std::vector<Segment<LayerCoord>> routing_segment_list;
  routing_segment_list.reserve(merged.size());
  for (const auto& segment : merged) {
    const auto& first = segment.get_first();
    const auto& second = segment.get_second();
    if (first.get_planar_coord() != second.get_planar_coord() || first.get_layer_idx() == second.get_layer_idx()) {
      routing_segment_list.emplace_back(first, second);
      continue;
    }
    int32_t below_layer_idx = std::min(first.get_layer_idx(), second.get_layer_idx());
    int32_t above_layer_idx = std::max(first.get_layer_idx(), second.get_layer_idx());
    for (int32_t layer_idx = below_layer_idx; layer_idx < above_layer_idx; layer_idx++) {
      Segment<LayerCoord> unit_via_segment(LayerCoord(first.get_planar_coord(), layer_idx), LayerCoord(first.get_planar_coord(), layer_idx + 1));
      for (Segment<LayerCoord>& via_segment : via_segment_list) {
        if (!hasSameUndirectedEndpoints(unit_via_segment, via_segment.get_first(), via_segment.get_second()) || !via_segment.hasValidViaMaster()) {
          continue;
        }
        if (unit_via_segment.hasValidViaMaster() && unit_via_segment.get_via_master_idx() != via_segment.get_via_master_idx()) {
          RTLOG.error(Loc::current(), "The routed tree has conflicting via master indexes! below_layer_idx: ", layer_idx);
        }
        unit_via_segment.set_via_master_idx(via_segment.get_via_master_idx());
      }
      routing_segment_list.push_back(unit_via_segment);
    }
  }
  return routing_segment_list;
}

// manager open list

void DetailedRouter::patchDRTask(DRBox& dr_box, DRTask* dr_task)
{
  initSinglePatchTask(dr_box, dr_task);
  patchDRTask(dr_box);
}

void DetailedRouter::patchDRTask(DRBox& dr_box, bool update_graph)
{
  GTLPolyInt patch_poly;
  while (searchViolation(dr_box, patch_poly)) {
    patchSingleViolation(dr_box, patch_poly);
    resetSingleViolation(dr_box);
  }
  updateTaskPatch(dr_box, update_graph);
  dr_box.get_patch_state().resetTask();
}

void DetailedRouter::initSinglePatchTask(DRBox& dr_box, DRTask* dr_task)
{
  const int32_t detection_distance = RTDM.getDatabase().get_detection_distance();
  const int32_t curr_net_idx = dr_task->get_net_idx();
  dr_box.markDRCCacheNetDirty(curr_net_idx);
  const auto& routing_layers = RTDM.getDatabase().get_routing_layer_list();
  std::vector<LayerRect> check_region_list;
  std::vector<std::vector<PlanarRect>> layer_result_rects(routing_layers.size());
  const auto add_check_region
      = [&](const PlanarRect& rect, int32_t layer_idx) { check_region_list.emplace_back(RTUTIL.getEnlargedRect(rect, detection_distance), layer_idx); };
  for (auto& segment : dr_box.get_curr_result().get_net_own_result_map()[curr_net_idx]) {
    for (const NetShape& shape : RTDM.getNetDetailedShapeList(curr_net_idx, segment)) {
      if (shape.get_is_routing()) {
        add_check_region(shape.get_rect(), shape.get_layer_idx());
        layer_result_rects[shape.get_layer_idx()].push_back(shape.get_rect());
      }
    }
  }
  auto env_patch_iter = dr_box.get_net_env_patch_map().find(curr_net_idx);
  if (env_patch_iter != dr_box.get_net_env_patch_map().end()) {
    for (const EXTLayerRect* patch : env_patch_iter->second) {
      add_check_region(patch->get_real_rect(), patch->get_layer_idx());
      layer_result_rects[patch->get_layer_idx()].push_back(patch->get_real_rect());
    }
  }
  for (const EXTLayerRect& patch : dr_box.get_curr_result().get_net_own_patch_map()[curr_net_idx]) {
    // Use local patches to locate check regions and omit them from the initial DRC input.
    add_check_region(patch.get_real_rect(), patch.get_layer_idx());
  }

  auto env_result_iter = dr_box.get_net_env_result_map().find(curr_net_idx);
  const bool has_env_segments = env_result_iter != dr_box.get_net_env_result_map().end() && !env_result_iter->second.empty();
  if (check_region_list.empty() && has_env_segments) {
    // An empty check region list means an unscoped RTDE check.
    initSinglePatchTask(dr_box, dr_task, check_region_list);
    return;
  }
  std::set<int32_t> layers_needing_check;
  if (!check_region_list.empty()) {
    const int32_t cluster_pitch = RTI.getDRCClusterPitch();
    const int32_t cluster_size = ids::kRuleClusterPitchCount * cluster_pitch;
    const int32_t expand_size = ids::kRuleClusterHaloPitchCount * cluster_pitch;
    PlanarRect bounds(INT32_MAX, INT32_MAX, INT32_MIN, INT32_MIN);
    std::vector<std::vector<PlanarRect>> layer_search_rects(routing_layers.size());
    for (const LayerRect& region : check_region_list) {
      const PlanarRect expanded = RTUTIL.getEnlargedRect(region, expand_size);
      bounds.set_ll(std::min(bounds.get_ll_x(), expanded.get_ll_x()), std::min(bounds.get_ll_y(), expanded.get_ll_y()));
      bounds.set_ur(std::max(bounds.get_ur_x(), expanded.get_ur_x()), std::max(bounds.get_ur_y(), expanded.get_ur_y()));
      const int32_t layer = region.get_layer_idx();
      for (int32_t idx = std::max(0, layer - 1); idx <= std::min(static_cast<int32_t>(routing_layers.size()) - 1, layer + 1); ++idx) {
        layer_search_rects[idx].push_back(expanded);
      }
    }
    if (has_env_segments) {
      for (Segment<LayerCoord>* segment : env_result_iter->second) {
        const auto shapes = RTDM.getNetDetailedShapeList(curr_net_idx, *segment);
        if (!std::ranges::any_of(shapes,
                                 [&](const NetShape& shape) { return overlapCheckRegion(shape.get_layer_idx(), shape.get_rect(), check_region_list); })) {
          continue;
        }
        for (const NetShape& shape : shapes) {
          const int32_t layer = shape.get_layer_idx();
          if (shape.get_is_routing()
              && std::ranges::any_of(layer_search_rects[layer], [&](const PlanarRect& region) { return RTUTIL.isClosedOverlap(region, shape.get_rect()); })) {
            layer_result_rects[layer].push_back(shape.get_rect());
          }
        }
      }
    }

    std::vector<std::vector<PlanarRect>> layer_pin_rects(routing_layers.size());
    const DRFixedGeometry& fixed = dr_box.get_fixed_geometry();
    if (const auto* indices = fixed.getNetShapeIdxList(curr_net_idx)) {
      const auto& shapes = fixed.get_shape_list();
      for (size_t idx : *indices) {
        const auto& shape = shapes[idx];
        if (!shape.is_routing) {
          continue;
        }
        const int32_t layer = shape.rect->get_layer_idx();
        if (layer_result_rects[layer].empty() || routing_layers[layer].get_min_area() <= 0) {
          continue;
        }
        const PlanarRect& rect = shape.rect->get_real_rect();
        if (overlapCheckRegion(layer, rect, check_region_list)
            && std::ranges::any_of(layer_search_rects[layer], [&](const PlanarRect& region) { return RTUTIL.isClosedOverlap(region, rect); })) {
          layer_pin_rects[layer].push_back(rect);
        }
      }
    }

    // A witness must be present in every cluster that sees the small rectangle.
    const auto to_area_rect = [&](const PlanarRect& rect, bool is_env) {
      const PlanarRect clipped = RTUTIL.getRegularRect(RTUTIL.getEnlargedRect(rect, expand_size), bounds);
      return PatchGeometry::AreaRect{
          rect,
          PlanarRect((clipped.get_ll_x() - bounds.get_ll_x()) / cluster_size, (clipped.get_ll_y() - bounds.get_ll_y()) / cluster_size,
                     (clipped.get_ur_x() - bounds.get_ll_x()) / cluster_size, (clipped.get_ur_y() - bounds.get_ll_y()) / cluster_size),
          is_env};
    };
    for (size_t layer = 0; layer < routing_layers.size(); ++layer) {
      const int64_t min_area = routing_layers[layer].get_min_area();
      if (min_area <= 0 || layer_result_rects[layer].empty()) {
        continue;
      }
      std::vector<PatchGeometry::AreaRect> rects;
      rects.reserve(layer_result_rects[layer].size() + layer_pin_rects[layer].size());
      for (const PlanarRect& rect : layer_result_rects[layer]) {
        rects.push_back(to_area_rect(rect, false));
      }
      for (const PlanarRect& rect : layer_pin_rects[layer]) {
        rects.push_back(to_area_rect(rect, true));
      }
      if (!PatchGeometry::hasMinimumAreaWitnesses(rects, min_area) && !PatchGeometry::hasMinimumAreaInClusters(rects, min_area)) {
        layers_needing_check.insert(static_cast<int32_t>(layer));
      }
    }
  }

  if (layers_needing_check.empty()) {
    DRPatchState& patch_state = dr_box.get_patch_state();
    patch_state.resetTask();
    patch_state.set_curr_patch_task(dr_task);
    return;
  }
  const auto* state = dr_box.get_refinement();
  const bool scoped_repair = state && state->watch.kind == DRMiddlePassKind::kRepair;
  // Keep check regions intact so cluster boundaries and neighboring shapes stay fixed.
  initSinglePatchTask(dr_box, dr_task, check_region_list, scoped_repair, &layers_needing_check);
}

void DetailedRouter::initSinglePatchTask(DRBox& dr_box, DRTask* dr_task, const std::vector<LayerRect>& check_region_list, bool scoped_repair,
                                         const std::set<int32_t>* layers_needing_check)
{
  DRPatchState& patch_state = dr_box.get_patch_state();
  patch_state.resetTask();
  patch_state.set_curr_patch_task(dr_task);
  if (scoped_repair) {
    patch_state.set_patch_violation_list(getMiddleRepairAreaViolations(dr_box, dr_task->get_net_idx(), check_region_list, layers_needing_check));
  } else {
    patch_state.set_patch_violation_list(checkPatchArea(dr_box, check_region_list, layers_needing_check, false));
  }
}

std::vector<Violation> DetailedRouter::checkPatchArea(DRBox& box, const std::vector<LayerRect>& regions, const std::set<int32_t>* layers, bool current_net_only)
{
  const int32_t net = box.get_patch_state().get_curr_patch_task()->get_net_idx();
  auto input = buildPatchInput(box, regions, current_net_only);
  ids::VerificationOptions options;
  options.minimum_area_net = net;
  options.minimum_area_layers = layers;
  options.max_threads = 1;
  options.env_cache_key = input.env_key;
  options.env_cluster_cache = &box.get_drc_cluster_cache();
  return RTDE.getViolationList(input.environment(), input.results, {net}, {ViolationType::kMinimumArea}, regions, DEProcType::kGet, DENetType::kPatchHybrid,
                               &options);
}

DetailedRouter::PatchInput DetailedRouter::buildPatchInput(DRBox& box, const std::vector<LayerRect>& regions, bool current_net_only)
{
  ensureFixedEnvironment(box);
  const auto& cache = box.get_drc_cache();
  PatchInput input;
  auto slots = box.get_fixed_geometry().query(regions);
  // The key identifies ordered, unfiltered input. Region filtering by the validator
  // happens later and cannot replace the fixed geometry query.
  if (slots.size() == cache.env_ids_shapes.size()) {
    input.env_key = cache.env_cache_key;
    input.full_environment = &cache.env_ids_shapes;
  } else {
    input.env_key = nextDRCEnvironmentKey();
    for (size_t& slot : slots) {
      slot = cache.fixed_to_env_slot[slot];
    }
    std::ranges::sort(slots);
    input.subset.reserve(slots.size());
    for (size_t slot : slots) {
      input.subset.push_back(cache.env_ids_shapes[slot]);
    }
  }

  ensureEnvShapeIndex(box);
  ensureRoutedShapeIndex(box);
  auto& state = box.get_patch_state();
  const int32_t net = state.get_curr_patch_task()->get_net_idx();
  // Within each net, preserve environment, routed, then reserved segment order.
  // A sentinel places pending patches after the existing patches.
  using Entry = std::tuple<int32_t, size_t, const DRShapeIndex::Shape*>;
  std::vector<Entry> segments, patches;
  for (const auto* index : {&box.get_env_shape_index(), &box.get_routed_shape_index()}) {
    for (const auto* shape : index->query(regions)) {
      if (!current_net_only || shape->net_idx == net) {
        auto& entries = shape->segment ? segments : patches;
        entries.emplace_back(shape->net_idx, entries.size(), shape);
      }
    }
  }
  if (!current_net_only) {
    if (auto* pending = box.get_pending_access()) {
      for (const auto* shape : pending->shapeIndex().query(regions)) {
        if (shape->net_idx != net)
          segments.emplace_back(shape->net_idx, segments.size(), shape);
      }
    }
  }
  const auto append = [&](const auto* shape) {
    auto& converted = shape->ids_shapes;
    if (converted.empty()) {
      if (shape->segment) {
        RTI.appendIDSShapes(shape->net_idx, *shape->segment, converted);
      } else {
        converted.push_back(RTI.getIDSShape(shape->net_idx, shape->patch->getRealLayerRect(), true));
      }
    }
    input.results.insert(input.results.end(), converted.begin(), converted.end());
  };
  patches.emplace_back(net, patches.size(), nullptr);
  std::ranges::sort(segments);
  std::ranges::sort(patches);
  input.results.reserve(segments.size() + patches.size() + state.get_routing_patch_list().size());
  for (const auto& entry : segments)
    append(std::get<2>(entry));
  for (const auto& entry : patches) {
    if (const auto* shape = std::get<2>(entry)) {
      append(shape);
    } else {
      for (auto& patch : state.get_routing_patch_list()) {
        if (overlapCheckRegion(patch.get_layer_idx(), patch.get_real_rect(), regions)) {
          input.results.push_back(RTI.getIDSShape(net, patch.getRealLayerRect(), true));
        }
      }
      input.candidate_slot = input.results.size();
    }
  }
  return input;
}

bool DetailedRouter::searchViolation(DRBox& dr_box, GTLPolyInt& patch_poly)
{
  DRPatchState& patch_state = dr_box.get_patch_state();
  for (Violation& violation : patch_state.get_patch_violation_list()) {
    if (!isBoxMinAreaViolation(dr_box, violation)) {
      continue;
    }
    if (RTUTIL.exist(patch_state.get_tried_fix_violation_set(), violation)) {
      continue;
    }
    int32_t net_idx = *violation.get_violation_net_set().begin();
    if (patch_state.get_curr_patch_task()->get_net_idx() != net_idx) {
      continue;
    }
    patch_poly = getViolationOverlapPoly(dr_box, violation);
    if (patch_poly.size() == 0) {
      continue;
    }
    patch_state.set_curr_patch_violation(violation);
    return true;
  }
  return false;
}

bool DetailedRouter::isBoxMinAreaViolation(DRBox& dr_box, const Violation& violation)
{
  return violation.get_violation_type() == ViolationType::kMinimumArea
         && RTUTIL.isOpenOverlap(dr_box.get_box_rect().get_real_rect(), violation.get_violation_shape().get_real_rect());
}

GTLPolyInt DetailedRouter::getViolationOverlapPoly(DRBox& dr_box, Violation& violation)
{
  DRPatchState& patch_state = dr_box.get_patch_state();
  int32_t curr_net_idx = patch_state.get_curr_patch_task()->get_net_idx();
  EXTLayerRect& violation_shape = violation.get_violation_shape();
  PlanarRect violation_real_rect = violation_shape.get_real_rect();
  int32_t violation_layer_idx = violation_shape.get_layer_idx();

  GTLPolySetInt gtl_poly_set;
  {
    const DRFixedGeometry& fixed_geometry = dr_box.get_fixed_geometry();
    if (const auto* shape_indices = fixed_geometry.getNetShapeIdxList(curr_net_idx)) {
      const auto& shapes = fixed_geometry.get_shape_list();
      for (size_t shape_idx : *shape_indices) {
        const DRFixedShape& shape = shapes[shape_idx];
        if (shape.is_routing && shape.rect->get_layer_idx() == violation_layer_idx
            && RTUTIL.isClosedOverlap(violation_real_rect, shape.rect->get_real_rect())) {
          gtl_poly_set += RTUTIL.convertToGTLRectInt(shape.rect->get_real_rect());
        }
      }
    }
    auto env_result_iter = dr_box.get_net_env_result_map().find(curr_net_idx);
    if (env_result_iter != dr_box.get_net_env_result_map().end()) {
      for (Segment<LayerCoord>* segment : env_result_iter->second) {
        for (NetShape& net_shape : RTDM.getNetDetailedShapeList(curr_net_idx, *segment)) {
          if (!net_shape.get_is_routing()) {
            continue;
          }
          if (violation_layer_idx == net_shape.get_layer_idx() && RTUTIL.isClosedOverlap(violation_real_rect, net_shape.get_rect())) {
            gtl_poly_set += RTUTIL.convertToGTLRectInt(net_shape.get_rect());
          }
        }
      }
    }
    if (auto it = dr_box.get_curr_result().get_net_own_result_map().find(curr_net_idx); it != dr_box.get_curr_result().get_net_own_result_map().end()) {
      for (Segment<LayerCoord>& segment : it->second) {
        for (NetShape& net_shape : RTDM.getNetDetailedShapeList(curr_net_idx, segment)) {
          if (!net_shape.get_is_routing()) {
            continue;
          }
          if (violation_layer_idx == net_shape.get_layer_idx() && RTUTIL.isClosedOverlap(violation_real_rect, net_shape.get_rect())) {
            gtl_poly_set += RTUTIL.convertToGTLRectInt(net_shape.get_rect());
          }
        }
      }
    }
    if (auto it = dr_box.get_curr_result().get_net_own_patch_map().find(curr_net_idx); it != dr_box.get_curr_result().get_net_own_patch_map().end()) {
      for (const auto& patch : it->second) {
        if (violation_layer_idx == patch.get_layer_idx() && RTUTIL.isClosedOverlap(violation_real_rect, patch.get_real_rect())) {
          gtl_poly_set += RTUTIL.convertToGTLRectInt(patch.get_real_rect());
        }
      }
    }
    auto env_patch_iter = dr_box.get_net_env_patch_map().find(curr_net_idx);
    if (env_patch_iter != dr_box.get_net_env_patch_map().end()) {
      for (EXTLayerRect* patch : env_patch_iter->second) {
        if (violation_layer_idx == patch->get_layer_idx() && RTUTIL.isClosedOverlap(violation_real_rect, patch->get_real_rect())) {
          gtl_poly_set += RTUTIL.convertToGTLRectInt(patch->get_real_rect());
        }
      }
    }
  }
  std::vector<GTLPolyInt> gtl_poly_list;
  gtl_poly_set.get_polygons(gtl_poly_list);
  if (gtl_poly_list.empty()) {
    return {};
  }
  GTLPolyInt best_gtl_poly = gtl_poly_list.front();
  {
    int32_t max_overlap_area = INT32_MIN;
    for (GTLPolyInt& gtl_poly : gtl_poly_list) {
      int32_t overlap_area = static_cast<int32_t>(gtl::area(gtl_poly & RTUTIL.convertToGTLRectInt(violation_real_rect)));
      if (max_overlap_area < overlap_area) {
        max_overlap_area = overlap_area;
        best_gtl_poly = gtl_poly;
      }
    }
  }
  return best_gtl_poly;
}

void DetailedRouter::patchSingleViolation(DRBox& dr_box, const GTLPolyInt& patch_poly)
{
  std::vector<DRPatch> candidate_patch_list = getCandidatePatchList(dr_box, patch_poly);
  const std::set<int32_t> checked{dr_box.get_patch_state().get_curr_patch_task()->get_net_idx()};
  const auto verify = [&](const PatchInput& input, const std::vector<LayerRect>& regions, const ids::VerificationOptions& options) {
    return RTDE.getViolationList(input.environment(), input.results, checked, {}, regions, DEProcType::kGet, DENetType::kPatchHybrid, &options);
  };
  std::optional<int32_t> candidate_idx = selectPatch(dr_box, patch_poly, candidate_patch_list, verify);
  if (candidate_idx) {
    dr_box.get_patch_state().get_routing_patch_list().push_back(candidate_patch_list[*candidate_idx].get_patch());
  }
  dr_box.get_patch_state().get_tried_fix_violation_set().insert(dr_box.get_patch_state().get_curr_patch_violation());
}

namespace {

// A spacing marker may describe only one end of a long polygon. Include
// all metal that could join a remaining patch before applying the rule halo.
PlanarRect patchInfluence(PlanarRect bounds, int32_t net, int32_t layer, const std::vector<ids::Shape>& environment, const std::vector<ids::Shape>& results,
                          size_t candidate_slot)
{
  int32_t distance = RTDM.getDatabase().get_detection_distance();
  PlanarRect previous;
  do {
    previous = bounds;
    for (const auto* shapes : {&environment, &results}) {
      for (const auto& shape : *shapes) {
        if (&shape == &results[candidate_slot])
          continue;
        distance = std::max(distance, shape.ndr_spacing);
        if (!shape.is_routing || shape.layer_idx != layer || shape.net_idx != net)
          continue;
        const PlanarRect rect(shape.ll_x, shape.ll_y, shape.ur_x, shape.ur_y);
        if (RTUTIL.isClosedOverlap(bounds, rect))
          ids::extendRegionBounds(bounds, rect);
      }
    }
  } while (previous != bounds);
  const int64_t reach = 2LL * distance;
  const auto clip = [](int64_t value) { return static_cast<int32_t>(std::clamp<int64_t>(value, INT32_MIN, INT32_MAX)); };
  return {clip(bounds.get_ll_x() - reach), clip(bounds.get_ll_y() - reach), clip(bounds.get_ur_x() + reach), clip(bounds.get_ur_y() + reach)};
}

}  // namespace

std::optional<int32_t> DetailedRouter::selectPatch(DRBox& dr_box, const GTLPolyInt& patch_poly, std::vector<DRPatch>& candidate_patch_list,
                                                   const PatchVerifier& verify)
{
  int32_t layer_idx = dr_box.get_patch_state().get_curr_patch_violation().get_violation_shape().get_layer_idx();
  RoutingLayer& routing_layer = RTDM.getDatabase().get_routing_layer_list()[layer_idx];
  if (routing_layer.get_min_area() <= static_cast<int64_t>(gtl::area(patch_poly))) {
    return {};
  }
  const int32_t curr_net_idx = dr_box.get_patch_state().get_curr_patch_task()->get_net_idx();
  ids::RVClusterCache patch_cluster_cache;
  ids::VerificationOptions options;
  options.max_threads = 1;
  options.cluster_cache = &patch_cluster_cache;
  options.env_cluster_cache = &dr_box.get_drc_cluster_cache();
  std::optional<int32_t> best_improving_idx;
  size_t best_violation_num = std::numeric_limits<size_t>::max();
  Direction layer_direction = routing_layer.get_prefer_direction();
  for (bool is_compact : {false, true}) {
    if (is_compact && best_improving_idx.has_value()) {
      break;
    }
    size_t patch_begin_idx = 0;
    if (is_compact) {
      patch_begin_idx = candidate_patch_list.size();
      std::vector<DRPatch> compact_patch_list = getCompactPatchList(dr_box, patch_poly, candidate_patch_list);
      candidate_patch_list.insert(candidate_patch_list.end(), compact_patch_list.begin(), compact_patch_list.end());
    }
    if (patch_begin_idx == candidate_patch_list.size()) {
      continue;
    }
    auto bounds = dr_box.get_patch_state().get_curr_patch_violation().get_violation_shape().get_real_rect();
    for (size_t idx = patch_begin_idx; idx < candidate_patch_list.size(); ++idx) {
      ids::extendRegionBounds(bounds, candidate_patch_list[idx].get_patch().get_real_rect());
    }
    const std::vector<LayerRect> regions{LayerRect(RTUTIL.getEnlargedRect(bounds, RTDM.getDatabase().get_detection_distance()), layer_idx)};
    auto input = buildPatchInput(dr_box, regions);
    options.env_cache_key = input.env_key;
    const auto origin_patch_violation_list = verify(input, regions, options);
    const auto origin_min_area_count = std::ranges::count_if(origin_patch_violation_list, [&](const auto& v) { return isBoxMinAreaViolation(dr_box, v); });
    if (origin_min_area_count == 0) {
      continue;
    }
    // Track suffix bounding boxes and best ranking keys for exact early exit.
    struct Suffix
    {
      PlanarRect bounds;
      size_t best;
    };
    std::vector<Suffix> suffix(candidate_patch_list.size() - patch_begin_idx);
    const auto better = [&](size_t a, size_t b) { return CmpDRPatch()(candidate_patch_list[a], candidate_patch_list[b], layer_direction); };
    for (size_t i = candidate_patch_list.size(); i-- > patch_begin_idx;) {
      auto& current = suffix[i - patch_begin_idx];
      current = {candidate_patch_list[i].get_patch().get_real_rect(), i};
      if (i + 1 < candidate_patch_list.size()) {
        const auto& next = suffix[i + 1 - patch_begin_idx];
        ids::extendRegionBounds(current.bounds, next.bounds);
        if (better(next.best, i))
          current.best = next.best;
      }
    }
    input.results.insert(input.results.begin() + input.candidate_slot, ids::Shape{});
    for (size_t patch_idx = patch_begin_idx; patch_idx < candidate_patch_list.size(); patch_idx++) {
      EXTLayerRect& patch = candidate_patch_list[patch_idx].get_patch();
      bool check_patch = overlapCheckRegion(patch.get_layer_idx(), patch.get_real_rect(), regions);
      std::vector<Violation> checked_candidate;
      if (check_patch) {
        input.results[input.candidate_slot] = RTI.getIDSShape(curr_net_idx, patch.getRealLayerRect(), true);
        checked_candidate = verify(input, regions, options);
      }
      const auto& curr_patch_violation_list = check_patch ? checked_candidate : origin_patch_violation_list;
      if (!isPatchImprovement(dr_box, origin_patch_violation_list, curr_patch_violation_list)) {
        continue;
      }
      const size_t curr_violation_num = curr_patch_violation_list.size();
      if (!best_improving_idx || curr_violation_num < best_violation_num
          || (curr_violation_num == best_violation_num && better(patch_idx, *best_improving_idx))) {
        best_improving_idx = static_cast<int32_t>(patch_idx);
        best_violation_num = curr_violation_num;
      }
      if (patch_idx + 1 == candidate_patch_list.size())
        break;
      const auto& remaining = suffix[patch_idx + 1 - patch_begin_idx];
      if (better(remaining.best, *best_improving_idx))
        continue;

      // Verify residual markers are a strict subset of baseline markers.
      std::optional<PlanarRect> influence;
      const auto unaffected = [&](const Violation& v) {
        if (std::ranges::find(origin_patch_violation_list, v) == origin_patch_violation_list.end() || std::ranges::count(curr_patch_violation_list, v) != 1)
          return false;
        const auto& rect = v.get_violation_shape().get_real_rect();
        const auto type = v.get_violation_type();
        if (type == ViolationType::kMinimumArea) {
          // Only candidates touching a residual minimum-area extent can resolve it.
          return v.get_origin_layer_idx() != layer_idx || !RTUTIL.isClosedOverlap(rect, remaining.bounds);
        }
        // Enclosure markers use the lower routing layer even when the upper
        // metal matters. Apply the spatial test to them and to projected cuts.
        if (v.get_origin_is_routing() && v.get_origin_layer_idx() != layer_idx && type != ViolationType::kEnclosureEdge
            && type != ViolationType::kEnclosureParallel && type != ViolationType::kCutEOLSpacing)
          return true;
        if (!influence)
          influence = patchInfluence(remaining.bounds, curr_net_idx, layer_idx, input.environment(), input.results, input.candidate_slot);
        return !RTUTIL.isClosedOverlap(rect, *influence);
      };
      if (std::ranges::all_of(curr_patch_violation_list, unaffected)) {
        return best_improving_idx;
      }
    }
  }
  return best_improving_idx;
}

std::vector<DRPatch> DetailedRouter::getCandidatePatchList(DRBox& dr_box, const GTLPolyInt& patch_poly)
{
  int32_t manufacture_grid = RTDM.getDatabase().get_manufacture_grid();
  Die& die = RTDM.getDatabase().get_die();
  std::vector<RoutingLayer>& routing_layer_list = RTDM.getDatabase().get_routing_layer_list();
  int32_t max_candidate_patch_num = dr_box.get_dr_iter_param()->get_max_candidate_patch_num();
  if (max_candidate_patch_num <= 0) {
    RTLOG.error(Loc::current(), "The max_candidate_patch_num must be positive!");
  }

  Violation& curr_patch_violation = dr_box.get_patch_state().get_curr_patch_violation();
  int32_t violation_layer_idx = curr_patch_violation.get_violation_shape().get_layer_idx();

  RoutingLayer& routing_layer = routing_layer_list[violation_layer_idx];
  int32_t min_area = routing_layer.get_min_area();
  int32_t wire_width = routing_layer.get_min_width();

  if (manufacture_grid <= 0 || wire_width <= 0) {
    RTLOG.error(Loc::current(), "Invalid patch manufacture grid or wire width!");
  }
  if (min_area <= static_cast<int64_t>(gtl::area(patch_poly))) {
    return {};
  }
  std::vector<GTLRectInt> h_gtl_rect_list;
  std::vector<GTLRectInt> v_gtl_rect_list;
  gtl::get_rectangles(h_gtl_rect_list, patch_poly, gtl::HORIZONTAL);
  gtl::get_rectangles(v_gtl_rect_list, patch_poly, gtl::VERTICAL);
  PlanarRect h_cutting_rect = PatchGeometry::getCuttingRect(h_gtl_rect_list, Direction::kHorizontal);
  PlanarRect v_cutting_rect = PatchGeometry::getCuttingRect(v_gtl_rect_list, Direction::kVertical);
  std::vector<DRPatch> dr_patch_list;
  std::set<PlanarRect, CmpPlanarRectByXASC> patch_rect_set;
  {
    const int64_t v_area = static_cast<int64_t>(v_cutting_rect.getXSpan()) * v_cutting_rect.getYSpan();
    const int64_t h_area = static_cast<int64_t>(h_cutting_rect.getXSpan()) * h_cutting_rect.getYSpan();
    const int32_t h_wire_length = PatchGeometry::getMinAreaWireLength(min_area, v_area, v_cutting_rect.getXSpan(), wire_width, manufacture_grid);
    const int32_t v_wire_length = PatchGeometry::getMinAreaWireLength(min_area, h_area, h_cutting_rect.getYSpan(), wire_width, manufacture_grid);
    int32_t h_start_x = v_cutting_rect.get_ur_x() - h_wire_length;
    int32_t v_start_y = h_cutting_rect.get_ur_y() - v_wire_length;
    int32_t h_position_num = ((v_cutting_rect.get_ll_x() - h_start_x) / manufacture_grid) + 1;
    int32_t v_position_num = ((h_cutting_rect.get_ll_y() - v_start_y) / manufacture_grid) + 1;

    int32_t initial_sample_step = 1;
    int32_t patch_position_num = 3 * (h_position_num + v_position_num);
    int32_t initial_patch_num = std::max(1, 4 * max_candidate_patch_num);
    while ((patch_position_num + initial_sample_step - 1) / initial_sample_step > initial_patch_num) {
      initial_sample_step *= 2;
    }
    dr_patch_list.reserve(initial_patch_num + 6);

    int32_t zero_cost_patch_num = 0;
    for (int32_t sample_step = initial_sample_step; sample_step >= 1; sample_step /= 2) {
      bool is_initial_sample = (sample_step == initial_sample_step);
      size_t patch_begin_idx = dr_patch_list.size();
      std::vector<int32_t> h_x_list = PatchGeometry::getSampleCoordList(h_start_x, v_cutting_rect.get_ll_x(), manufacture_grid, sample_step, is_initial_sample);
      for (int32_t patch_y : {h_cutting_rect.get_ll_y(), v_cutting_rect.get_ll_y(), v_cutting_rect.get_ur_y() - wire_width}) {
        for (int32_t patch_x : h_x_list) {
          PlanarRect h_real_rect = RTUTIL.getEnlargedRect(PlanarCoord(patch_x, patch_y), 0, 0, h_wire_length, wire_width);
          if (RTUTIL.isInside(die.get_real_rect(), h_real_rect) && patch_rect_set.insert(h_real_rect).second) {
            dr_patch_list.emplace_back(h_real_rect, violation_layer_idx);
          }
        }
      }
      std::vector<int32_t> v_y_list = PatchGeometry::getSampleCoordList(v_start_y, h_cutting_rect.get_ll_y(), manufacture_grid, sample_step, is_initial_sample);
      for (int32_t patch_x : {v_cutting_rect.get_ll_x(), h_cutting_rect.get_ll_x(), h_cutting_rect.get_ur_x() - wire_width}) {
        for (int32_t patch_y : v_y_list) {
          PlanarRect v_real_rect = RTUTIL.getEnlargedRect(PlanarCoord(patch_x, patch_y), 0, 0, wire_width, v_wire_length);
          if (RTUTIL.isInside(die.get_real_rect(), v_real_rect) && patch_rect_set.insert(v_real_rect).second) {
            dr_patch_list.emplace_back(v_real_rect, violation_layer_idx);
          }
        }
      }
      for (size_t patch_idx = patch_begin_idx; patch_idx < dr_patch_list.size(); patch_idx++) {
        DRPatch& dr_patch = dr_patch_list[patch_idx];
        updatePatchCost(dr_box, dr_patch, h_gtl_rect_list);
        if (dr_patch.getTotalCost() == 0) {
          zero_cost_patch_num++;
        }
      }
      if (zero_cost_patch_num >= max_candidate_patch_num || sample_step == 1) {
        break;
      }
    }
  }
  return selectCandidatePatchList(dr_box, dr_patch_list);
}

namespace {

int64_t floorToGrid(int64_t value, int32_t grid)
{
  const int64_t remainder = value % grid;
  return value - remainder - (remainder < 0 ? grid : 0);
}

int64_t ceilToGrid(int64_t value, int32_t grid)
{
  return -floorToGrid(-value, grid);
}

PlanarRect snapOutwardToGrid(const PlanarRect& rect, int32_t grid, const PlanarRect& bounds)
{
  return {static_cast<int32_t>(std::max<int64_t>(bounds.get_ll_x(), floorToGrid(rect.get_ll_x(), grid))),
          static_cast<int32_t>(std::max<int64_t>(bounds.get_ll_y(), floorToGrid(rect.get_ll_y(), grid))),
          static_cast<int32_t>(std::min<int64_t>(bounds.get_ur_x(), ceilToGrid(rect.get_ur_x(), grid))),
          static_cast<int32_t>(std::min<int64_t>(bounds.get_ur_y(), ceilToGrid(rect.get_ur_y(), grid)))};
}

bool enlargeToMinAreaSymmetric(const GTLPolyInt& poly, int32_t min_area, int32_t grid, const PlanarRect& die, Direction span_direction, PlanarRect& rect)
{
  const bool horizontal = span_direction == Direction::kHorizontal;
  const int32_t span = horizontal ? rect.getXSpan() : rect.getYSpan();
  const int64_t poly_area = gtl::area(poly);
  rect = snapOutwardToGrid(rect, grid, die);
  while (rect.getXSpan() > 0 && rect.getYSpan() > 0) {
    const int64_t overlap = gtl::area(poly & RTUTIL.convertToGTLRectInt(rect));
    const int64_t missing = min_area - (poly_area + int64_t{rect.getXSpan()} * rect.getYSpan() - overlap);
    if (missing <= 0) {
      return overlap > 0;
    }
    const int64_t growth = ceilToGrid((missing + 2LL * span - 1) / (2LL * span), grid);
    const auto previous = rect;
    if (horizontal) {
      rect.set_ll_y(static_cast<int32_t>(std::max<int64_t>(die.get_ll_y(), int64_t{rect.get_ll_y()} - growth)));
      rect.set_ur_y(static_cast<int32_t>(std::min<int64_t>(die.get_ur_y(), int64_t{rect.get_ur_y()} + growth)));
    } else {
      rect.set_ll_x(static_cast<int32_t>(std::max<int64_t>(die.get_ll_x(), int64_t{rect.get_ll_x()} - growth)));
      rect.set_ur_x(static_cast<int32_t>(std::min<int64_t>(die.get_ur_x(), int64_t{rect.get_ur_x()} + growth)));
    }
    if (rect == previous) {
      break;
    }
  }
  return false;
}

}  // namespace

std::vector<DRPatch> DetailedRouter::getCompactPatchList(DRBox& dr_box, const GTLPolyInt& patch_poly, const std::vector<DRPatch>& candidate_patch_list)
{
  int32_t manufacture_grid = RTDM.getDatabase().get_manufacture_grid();
  PlanarRect& die_rect = RTDM.getDatabase().get_die().get_real_rect();
  int32_t layer_idx = dr_box.get_patch_state().get_curr_patch_violation().get_violation_shape().get_layer_idx();
  RoutingLayer& routing_layer = RTDM.getDatabase().get_routing_layer_list()[layer_idx];
  int32_t min_area = routing_layer.get_min_area();
  int32_t wire_width = routing_layer.get_min_width();
  int32_t max_candidate_patch_num = dr_box.get_dr_iter_param()->get_max_candidate_patch_num();
  if (manufacture_grid <= 0 || wire_width <= 0 || max_candidate_patch_num <= 0) {
    RTLOG.error(Loc::current(), "Invalid compact patch grid, wire width or candidate limit!");
  }
  if (min_area <= static_cast<int64_t>(gtl::area(patch_poly))) {
    return {};
  }
  std::vector<GTLRectInt> h_gtl_rect_list;
  std::vector<GTLRectInt> v_gtl_rect_list;
  gtl::get_rectangles(h_gtl_rect_list, patch_poly, gtl::HORIZONTAL);
  gtl::get_rectangles(v_gtl_rect_list, patch_poly, gtl::VERTICAL);
  PlanarRect h_cutting_rect = PatchGeometry::getCuttingRect(h_gtl_rect_list, Direction::kHorizontal);
  PlanarRect v_cutting_rect = PatchGeometry::getCuttingRect(v_gtl_rect_list, Direction::kVertical);
  std::vector<DRPatch> dr_patch_list;
  std::vector<DRPatch> flush_patches;
  std::set<PlanarRect, CmpPlanarRectByXASC> patch_rect_set;
  for (const DRPatch& dr_patch : candidate_patch_list) {
    patch_rect_set.insert(dr_patch.get_patch().get_real_rect());
  }
  const auto add = [&](const PlanarRect& rect, bool flush) {
    if (patch_rect_set.insert(rect).second) {
      auto& patch = (flush ? flush_patches : dr_patch_list).emplace_back(rect, layer_idx);
      updatePatchCost(dr_box, patch, h_gtl_rect_list);
    }
  };
  const auto sample_at = [&](const PlanarRect& cutting_rect, int32_t span, Direction direction, int32_t pos, bool flush) {
    const bool horizontal = direction == Direction::kHorizontal;
    const int32_t cross_ll = horizontal ? cutting_rect.get_ll_y() : cutting_rect.get_ll_x();
    const int32_t cross_ur = horizontal ? cutting_rect.get_ur_y() : cutting_rect.get_ur_x();
    const int32_t center = static_cast<int32_t>(floorToGrid((int64_t{cross_ll} + cross_ur - wire_width) / 2, manufacture_grid));
    const auto make_rect = [&](int32_t cross) {
      return horizontal ? PlanarRect(pos, cross, pos + span, cross + wire_width) : PlanarRect(cross, pos, cross + wire_width, pos + span);
    };
    auto positive = make_rect(cross_ur - wire_width);
    auto negative = make_rect(cross_ll);
    auto symmetric = make_rect(center);
    if (PatchGeometry::enlargeToMinArea(patch_poly, min_area, manufacture_grid, die_rect, horizontal ? Orientation::kNorth : Orientation::kEast, positive)) {
      add(positive, flush);
    }
    if (PatchGeometry::enlargeToMinArea(patch_poly, min_area, manufacture_grid, die_rect, horizontal ? Orientation::kSouth : Orientation::kWest, negative)) {
      add(negative, flush);
    }
    if (enlargeToMinAreaSymmetric(patch_poly, min_area, manufacture_grid, die_rect, direction, symmetric)) {
      add(symmetric, flush);
    }
  };

  const int64_t fallback_span = 2LL * wire_width;
  std::set<int64_t> h_spans{fallback_span};
  std::set<int64_t> v_spans{fallback_span};
  const auto collect_span = [&](const PlanarRect& rect, Direction direction) {
    const bool horizontal = direction == Direction::kHorizontal;
    const int32_t span = horizontal ? rect.getXSpan() : rect.getYSpan();
    const int64_t aligned = ceilToGrid(span, manufacture_grid);
    if (span <= wire_width || aligned > fallback_span) {
      return;
    }
    (horizontal ? h_spans : v_spans).insert(aligned);
    const int32_t lower = horizontal ? rect.get_ll_x() : rect.get_ll_y();
    if (aligned == span && lower % manufacture_grid == 0 && RTUTIL.isInside(die_rect, rect)) {
      sample_at(rect, span, direction, lower, /*flush=*/true);
    }
  };
  for (auto* rect_list : {&h_gtl_rect_list, &v_gtl_rect_list}) {
    for (auto& rect : *rect_list) {
      const auto metal = RTUTIL.convertToPlanarRect(rect);
      collect_span(metal, Direction::kHorizontal);
      collect_span(metal, Direction::kVertical);
    }
  }
  const auto sample = [&](const PlanarRect& cutting_rect, int32_t span, Direction direction) {
    const bool horizontal = direction == Direction::kHorizontal;
    const int32_t lower = horizontal ? cutting_rect.get_ll_x() : cutting_rect.get_ll_y();
    const int32_t upper = horizontal ? cutting_rect.get_ur_x() : cutting_rect.get_ur_y();
    const int32_t die_lower = horizontal ? die_rect.get_ll_x() : die_rect.get_ll_y();
    const int32_t die_upper = horizontal ? die_rect.get_ur_x() : die_rect.get_ur_y();
    const int64_t start = ceilToGrid(std::max<int64_t>(die_lower, int64_t{lower} - span + manufacture_grid), manufacture_grid);
    const int64_t end = floorToGrid(std::min<int64_t>(int64_t{die_upper} - span, int64_t{upper} - manufacture_grid), manufacture_grid);
    if (end < start) {
      return;
    }
    const int64_t position_num = (end - start) / manufacture_grid + 1;
    int32_t sample_step = 1;
    while ((position_num + sample_step - 1) / sample_step > max_candidate_patch_num) {
      sample_step *= 2;
    }
    for (const int32_t pos : PatchGeometry::getSampleCoordList(start, end, manufacture_grid, sample_step, true)) {
      sample_at(cutting_rect, span, direction, pos, /*flush=*/false);
    }
  };
  for (const auto span : h_spans) {
    if (span <= std::numeric_limits<int32_t>::max()) {
      sample(h_cutting_rect, static_cast<int32_t>(span), Direction::kHorizontal);
    }
  }
  for (const auto span : v_spans) {
    if (span <= std::numeric_limits<int32_t>::max()) {
      sample(v_cutting_rect, static_cast<int32_t>(span), Direction::kVertical);
    }
  }
  auto candidates = selectCandidatePatchList(dr_box, dr_patch_list);
  const bool candidates_zero = !candidates.empty() && candidates.front().getTotalCost() == 0;
  if (!flush_patches.empty()) {
    auto flush = selectCandidatePatchList(dr_box, flush_patches);
    const bool flush_zero = !flush.empty() && flush.front().getTotalCost() == 0;
    if (flush_zero || !candidates_zero) {
      candidates.resize(std::min(candidates.size(), static_cast<size_t>(max_candidate_patch_num) - flush.size()));
      candidates.insert(candidates.begin(), flush.begin(), flush.end());
    }
  }
  return candidates;
}

void DetailedRouter::updatePatchCost(DRBox& dr_box, DRPatch& dr_patch, const std::vector<GTLRectInt>& poly_rect_list)
{
  int32_t curr_net_idx = dr_box.get_patch_state().get_curr_patch_task()->get_net_idx();
  EXTLayerRect& patch = dr_patch.get_patch();
  PlanarRect& patch_rect = patch.get_real_rect();
  auto& database = RTDM.getDatabase();
  Direction layer_direction = database.get_routing_layer_list()[patch.get_layer_idx()].get_prefer_direction();
  patch.set_grid_rect(RTUTIL.getClosedGCellGridRect(patch_rect, database.get_gcell_axis()));
  dr_patch.set_fixed_rect_cost(getFixedRectCost(dr_box, curr_net_idx, patch));
  dr_patch.set_routed_rect_cost(getRoutedRectCost(dr_box, curr_net_idx, patch));
  double evacuation_cost = 0.0;
  const int32_t layer = patch.get_layer_idx();
  if (dr_box.get_evacuation_core_penalty() > 0.0 && layer >= 0 && layer < 64 && (dr_box.get_evacuation_layer_mask() & (uint64_t{1} << layer)) != 0) {
    const PlanarRect overlap = RTUTIL.getOverlap(dr_box.get_evacuation_core_rect(), patch_rect);
    if (overlap.getXSpan() > 0 && overlap.getYSpan() > 0) {
      evacuation_cost = static_cast<double>(static_cast<int64_t>(overlap.getXSpan()) * overlap.getYSpan());
    }
  }
  dr_patch.set_evacuation_cost(evacuation_cost);
  dr_patch.set_direction(patch_rect.getRectDirection(layer_direction));
  int64_t overlap_area = 0;
  for (const GTLRectInt& gtl_rect : poly_rect_list) {
    int32_t x_span = std::min(gtl::xh(gtl_rect), patch_rect.get_ur_x()) - std::max(gtl::xl(gtl_rect), patch_rect.get_ll_x());
    int32_t y_span = std::min(gtl::yh(gtl_rect), patch_rect.get_ur_y()) - std::max(gtl::yl(gtl_rect), patch_rect.get_ll_y());
    if (x_span > 0 && y_span > 0) {
      overlap_area += static_cast<int64_t>(x_span) * y_span;
    }
  }
  dr_patch.set_overlap_area(static_cast<int32_t>(overlap_area));
}

double DetailedRouter::getFixedRectCost(DRBox& dr_box, int32_t net_idx, EXTLayerRect& patch)
{
  double fixed_rect_unit = dr_box.get_dr_iter_param()->get_fixed_rect_unit();
  ensureEnvShapeIndex(dr_box);
  return dr_box.get_env_shape_index().getOverlapCost(net_idx, patch.get_layer_idx(), patch.get_real_rect(), fixed_rect_unit);
}

double DetailedRouter::getRoutedRectCost(DRBox& dr_box, int32_t net_idx, EXTLayerRect& patch)
{
  double routed_rect_unit = dr_box.get_dr_iter_param()->get_routed_rect_unit();
  ensureRoutedShapeIndex(dr_box);
  double cost = dr_box.get_routed_shape_index().getOverlapCost(net_idx, patch.get_layer_idx(), patch.get_real_rect(), routed_rect_unit);
  if (auto* pending = dr_box.get_pending_access())
    cost += pending->shapeIndex().getOverlapCost(net_idx, patch.get_layer_idx(), patch.get_real_rect(), routed_rect_unit);
  return cost;
}

std::vector<DRPatch> DetailedRouter::selectCandidatePatchList(DRBox& dr_box, std::vector<DRPatch>& dr_patch_list)
{
  if (dr_patch_list.empty()) {
    return {};
  }
  int32_t layer_idx = dr_box.get_patch_state().get_curr_patch_violation().get_violation_shape().get_layer_idx();
  Direction layer_direction = RTDM.getDatabase().get_routing_layer_list()[layer_idx].get_prefer_direction();
  int32_t max_candidate_patch_num = dr_box.get_dr_iter_param()->get_max_candidate_patch_num();
  std::vector<DRPatch> zero_cost_patch_list;
  zero_cost_patch_list.reserve(dr_patch_list.size());
  for (DRPatch& dr_patch : dr_patch_list) {
    if (dr_patch.getTotalCost() == 0) {
      zero_cost_patch_list.push_back(dr_patch);
    }
  }
  auto cmp_dr_patch
      = [&layer_direction](const DRPatch& first_patch, const DRPatch& second_patch) { return CmpDRPatch()(first_patch, second_patch, layer_direction); };
  if (zero_cost_patch_list.empty()) {
    std::ranges::stable_sort(dr_patch_list, cmp_dr_patch);
    const size_t count = std::min(static_cast<size_t>(max_candidate_patch_num), dr_patch_list.size());
    return {dr_patch_list.begin(), dr_patch_list.begin() + count};
  }
  std::ranges::sort(zero_cost_patch_list, cmp_dr_patch);
  int32_t patch_size = static_cast<int32_t>(zero_cost_patch_list.size());
  if (patch_size <= max_candidate_patch_num) {
    return zero_cost_patch_list;
  }
  if (max_candidate_patch_num == 1) {
    return {zero_cost_patch_list.front()};
  }
  std::vector<DRPatch> candidate_patch_list;
  candidate_patch_list.reserve(max_candidate_patch_num);
  if (max_candidate_patch_num > 1 && zero_cost_patch_list.front().get_evacuation_cost() < zero_cost_patch_list.back().get_evacuation_cost()) {
    const int32_t prefix = std::min(patch_size, (max_candidate_patch_num + 1) / 2);
    candidate_patch_list.insert(candidate_patch_list.end(), zero_cost_patch_list.begin(), zero_cost_patch_list.begin() + prefix);
    const int32_t remaining = max_candidate_patch_num - prefix;
    if (remaining == 1) {
      candidate_patch_list.push_back(zero_cost_patch_list.back());
      return candidate_patch_list;
    }
    for (int32_t i = 0; i < remaining; ++i) {
      const int32_t idx = prefix + static_cast<int32_t>(static_cast<int64_t>(i) * (patch_size - 1 - prefix) / (remaining - 1));
      candidate_patch_list.push_back(zero_cost_patch_list[idx]);
    }
    return candidate_patch_list;
  }
  for (int32_t sample_idx = 0; sample_idx < max_candidate_patch_num; sample_idx++) {
    int32_t candidate_idx = static_cast<int32_t>(static_cast<int64_t>(sample_idx) * (patch_size - 1) / (max_candidate_patch_num - 1));
    candidate_patch_list.push_back(zero_cost_patch_list[candidate_idx]);
  }
  return candidate_patch_list;
}

bool DetailedRouter::isPatchImprovement(DRBox& dr_box, const std::vector<Violation>& origin_patch_violation_list,
                                        const std::vector<Violation>& curr_patch_violation_list)
{
  struct ViolationCount
  {
    int32_t origin_num = 0;
    int32_t curr_num = 0;
  };
  constexpr size_t kRuleCount = static_cast<size_t>(ViolationType::kCount);
  ViolationCount min_area_count;
  std::array<ViolationCount, kRuleCount> env_type_counts{};
  std::array<ViolationCount, kRuleCount> inter_net_type_counts{};
  for (const Violation& origin_violation : origin_patch_violation_list) {
    const size_t type = static_cast<size_t>(origin_violation.get_violation_type());
    if (type >= kRuleCount) {
      RTLOG.error(Loc::current(), "Invalid patch violation type ", type);
    }
    if (isBoxMinAreaViolation(dr_box, origin_violation)) {
      min_area_count.origin_num++;
    } else {
      env_type_counts[type].origin_num++;
    }
    if (origin_violation.get_violation_net_set().size() > 1) {
      inter_net_type_counts[type].origin_num++;
    }
  }
  for (const Violation& curr_violation : curr_patch_violation_list) {
    const size_t type = static_cast<size_t>(curr_violation.get_violation_type());
    if (type >= kRuleCount) {
      RTLOG.error(Loc::current(), "Invalid patch violation type ", type);
    }
    if (isBoxMinAreaViolation(dr_box, curr_violation)) {
      min_area_count.curr_num++;
    } else {
      env_type_counts[type].curr_num++;
    }
    if (curr_violation.get_violation_net_set().size() > 1) {
      inter_net_type_counts[type].curr_num++;
    }
  }
  for (const ViolationCount& count : env_type_counts) {
    if (count.curr_num > count.origin_num) {
      return false;
    }
  }
  if (min_area_count.curr_num >= min_area_count.origin_num) {
    return false;
  }
  for (const ViolationCount& count : inter_net_type_counts) {
    if (count.curr_num > count.origin_num) {
      return false;
    }
  }
  return true;
}

void DetailedRouter::resetSingleViolation(DRBox& dr_box)
{
  DRPatchState& patch_state = dr_box.get_patch_state();
  patch_state.set_curr_patch_violation(Violation());
}

void DetailedRouter::updateTaskPatch(DRBox& dr_box, bool update_graph)
{
  DRPatchState& patch_state = dr_box.get_patch_state();
  int32_t curr_net_idx = patch_state.get_curr_patch_task()->get_net_idx();
  dr_box.markDRCCacheNetDirty(curr_net_idx);
  if (patch_state.get_routing_patch_list().empty()) {
    // Ensure both result entries exist because final patch boxes can bypass resetDRNetResult.
    dr_box.get_curr_result().get_net_own_result_map().try_emplace(curr_net_idx);
    dr_box.get_curr_result().get_net_own_patch_map().try_emplace(curr_net_idx);
    return;
  }
  if (dr_box.get_routed_shape_index().isBuilt()) {
    dr_box.get_routed_shape_index().removeNet(curr_net_idx);
  }
  dr_box.get_curr_result().get_net_own_result_map().try_emplace(curr_net_idx);
  std::vector<EXTLayerRect>& routing_patch_list = dr_box.get_curr_result().get_net_own_patch_map()[curr_net_idx];
  routing_patch_list.insert(routing_patch_list.end(), patch_state.get_routing_patch_list().begin(), patch_state.get_routing_patch_list().end());
  if (update_graph && dr_box.get_box_graph().size() > 0) {
    for (EXTLayerRect& routing_patch : patch_state.get_routing_patch_list()) {
      updateRoutedRectToGraph(dr_box, ChangeType::kAdd, curr_net_idx, routing_patch, true);
    }
  }
  updateNetShapeIndex(dr_box, curr_net_idx);
}

void DetailedRouter::updateRouteViolationList(DRBox& dr_box, std::vector<Violation> violation_list, std::set<ViolationHistoryKey>& prev_batch_violation_keys)
{
  dr_box.get_curr_result().get_route_violation_list() = std::move(violation_list);
  const bool multi_net_eligible = !dr_box.get_initial_routing() && !dr_box.get_dr_iter_param()->get_reroute_clean_box();
  std::set<ViolationHistoryKey> current_keys;
  for (Violation& violation : dr_box.get_curr_result().get_route_violation_list()) {
    const auto& nets = violation.get_violation_net_set();
    ViolationHistoryKey key{violation.get_origin_is_routing(), violation.get_origin_layer_idx(), {nets.begin(), nets.end()}};
    const bool allow_multi_net = multi_net_eligible && prev_batch_violation_keys.contains(key);
    addRouteViolationToGraph(dr_box, violation, allow_multi_net);
    current_keys.insert(std::move(key));
  }
  prev_batch_violation_keys.swap(current_keys);
}

namespace {

std::vector<Violation> filterBoxRouteViolations(const PlanarRect& box_rect, std::vector<Violation> violation_list)
{
  if (violation_list.empty()) {
    return violation_list;
  }
  std::erase_if(violation_list, [&](const Violation& violation) {
    const PlanarRect violation_rect = RTUTIL.getEnlargedRect(violation.get_violation_shape().get_real_rect(), RTDM.getViolationPitch(violation));
    return !RTUTIL.isOpenOverlap(box_rect, violation_rect);
  });
  return violation_list;
}

}  // namespace

std::vector<Violation> DetailedRouter::getBoxRouteViolationList(DRBox& dr_box)
{
  return getIncrementalBoxRouteViolationList(dr_box);
}

std::vector<Violation> DetailedRouter::getIncrementalBoxRouteViolationList(DRBox& dr_box)
{
  return filterBoxRouteViolations(dr_box.get_box_rect().get_real_rect(), getRouteViolationList(dr_box));
}

void DetailedRouter::buildFixedDETask(DETask& de_task,
                                      const std::map<bool, std::map<int32_t, std::map<int32_t, std::set<EXTLayerRect*>>>>& type_layer_net_fixed_rect_map)
{
  auto& env_shape_list = de_task.get_env_shape_list();
  auto& net_pin_shape_map = de_task.get_net_pin_shape_map();
  for (const auto& [is_routing, layer_net_fixed_rect_map] : type_layer_net_fixed_rect_map) {
    for (const auto& [layer_idx, net_fixed_rect_map] : layer_net_fixed_rect_map) {
      for (const auto& [net_idx, fixed_rect_set] : net_fixed_rect_map) {
        for (EXTLayerRect* fixed_rect : fixed_rect_set) {
          if (net_idx == -1) {
            env_shape_list.emplace_back(fixed_rect, is_routing);
          } else {
            net_pin_shape_map[net_idx].emplace_back(fixed_rect, is_routing);
          }
        }
      }
    }
  }
}

void DetailedRouter::buildFixedDETask(DETask& de_task, const DRFixedGeometry& fixed_geometry)
{
  buildFixedDETask(de_task, fixed_geometry, fixed_geometry.query(de_task.get_check_region_list()));
}

void DetailedRouter::buildFixedDETask(DETask& de_task, const DRFixedGeometry& fixed_geometry, const std::vector<size_t>& shape_idx_list)
{
  auto& env_shape_list = de_task.get_env_shape_list();
  auto& net_pin_shape_map = de_task.get_net_pin_shape_map();
  const auto& shape_list = fixed_geometry.get_shape_list();
  for (size_t shape_idx : shape_idx_list) {
    const DRFixedShape& shape = shape_list[shape_idx];
    if (shape.net_idx == -1) {
      env_shape_list.emplace_back(shape.rect, shape.is_routing);
    } else {
      net_pin_shape_map[shape.net_idx].emplace_back(shape.rect, shape.is_routing);
    }
  }
}

namespace {

// Patch-only boxes can have no iteration parameters or task schedule yet.
void ensureFixedEnvironment(DRBox& box)
{
  auto& cache = box.get_drc_cache();
  if (cache.env_cache_key) {
    return;
  }
  const auto& fixed = box.get_fixed_geometry().get_shape_list();
  cache.fixed_to_env_slot.resize(fixed.size());
  cache.env_ids_shapes.reserve(fixed.size());
  const auto append = [&](size_t i) {
    const auto& shape = fixed[i];
    cache.fixed_to_env_slot[i] = cache.env_ids_shapes.size();
    cache.env_ids_shapes.push_back(RTI.getIDSShape(shape.net_idx, shape.rect, shape.is_routing));
  };
  std::map<int32_t, std::vector<size_t>> pins;
  for (size_t i = 0; i < fixed.size(); ++i) {
    if (fixed[i].net_idx == -1) {
      append(i);
    } else {
      pins[fixed[i].net_idx].push_back(i);
    }
  }
  for (const auto& [_, indices] : pins) {
    for (size_t i : indices) {
      append(i);
    }
  }
  cache.env_cache_key = nextDRCEnvironmentKey();
}

}  // namespace

void DetailedRouter::initDRCCache(DRBox& dr_box)
{
  ensureFixedEnvironment(dr_box);
  auto& cache = dr_box.get_drc_cache();
  for (const auto& [net_idx, segments] : dr_box.get_net_env_result_map()) {
    auto& shapes = cache.env_result_ids_by_net[net_idx];
    for (Segment<LayerCoord>* segment : segments) {
      RTI.appendIDSShapes(net_idx, *segment, shapes);
    }
  }
  for (const auto& [net_idx, patches] : dr_box.get_net_env_patch_map()) {
    auto& shapes = cache.env_patch_ids_by_net[net_idx];
    shapes.reserve(patches.size());
    for (EXTLayerRect* patch : patches) {
      shapes.push_back(RTI.getIDSShape(net_idx, patch->getRealLayerRect(), true));
    }
  }
  cache.flattenEnvironmentResults();

  if (dr_box.get_dr_iter_param()->get_reroute_clean_box()) {
    for (const auto& [net_idx, _] : cache.env_result_ids_by_net) {
      cache.checked_net_set.insert(net_idx);
    }
    for (const auto& [net_idx, _] : cache.env_patch_ids_by_net) {
      cache.checked_net_set.insert(net_idx);
    }
    for (const auto& shape : cache.env_ids_shapes) {
      if (shape.net_idx >= 0) {
        cache.checked_net_set.insert(shape.net_idx);
      }
    }
  } else {
    for (int32_t task_idx : dr_box.get_task_order_list()) {
      cache.checked_net_set.insert(dr_box.get_dr_task_list()[task_idx].get_net_idx());
    }
  }
  cache.initialized = true;
}

void DetailedRouter::refreshDRCCacheOwn(DRBox& dr_box)
{
  auto& cache = dr_box.get_drc_cache();
  auto& result = dr_box.get_curr_result();
  auto& own_results = result.get_net_own_result_map();
  auto& own_patches = result.get_net_own_patch_map();
  const auto update_shapes
      = [](auto& source, auto& table, const auto& dirty_nets, bool all_dirty, DRBoxDRCCache::BoundsByNet* bounds, const auto& append_shape) {
          const auto refresh_net = [&](int32_t net_idx, auto& geometry) {
            auto& shapes = table[net_idx];
            shapes.clear();
            for (auto& item : geometry) {
              append_shape(net_idx, item, shapes);
            }
            if (bounds) {
              (*bounds)[net_idx] = DRBoxDRCCache::getBounds(shapes);
            }
          };
          if (all_dirty) {
            table.clear();
            if (bounds) {
              bounds->clear();
            }
            for (auto& [net_idx, geometry] : source) {
              refresh_net(net_idx, geometry);
            }
          } else {
            for (int32_t net_idx : dirty_nets) {
              if (auto it = source.find(net_idx); it != source.end()) {
                refresh_net(net_idx, it->second);
              } else {
                table.erase(net_idx);
                if (bounds) {
                  bounds->erase(net_idx);
                }
              }
            }
          }
        };
  update_shapes(own_results, cache.own_result_ids_by_net, cache.dirty_own_nets, cache.own_all_dirty,
                cache.result_bounds ? &cache.result_bounds->own_segments : nullptr,
                [](int32_t net_idx, Segment<LayerCoord>& segment, std::vector<ids::Shape>& shapes) { RTI.appendIDSShapes(net_idx, segment, shapes); });
  update_shapes(own_patches, cache.own_patch_ids_by_net, cache.dirty_own_nets, cache.own_all_dirty,
                cache.result_bounds ? &cache.result_bounds->own_patches : nullptr, [](int32_t net_idx, EXTLayerRect& patch, std::vector<ids::Shape>& shapes) {
                  shapes.push_back(RTI.getIDSShape(net_idx, patch.getRealLayerRect(), true));
                });
  cache.dirty_own_nets.clear();
  cache.own_all_dirty = false;
}

std::vector<Violation> DetailedRouter::getRouteViolationList(DRBox& dr_box)
{
  ids::VerificationOptions options;
  options.cluster_cache = &dr_box.get_drc_cluster_cache();
  options.max_threads = dr_box.getInnerThreadBudget();
  auto& cache = dr_box.get_drc_cache();
  if (!cache.initialized) {
    initDRCCache(dr_box);
  }
  options.env_cache_key = cache.env_cache_key;
  refreshDRCCacheOwn(dr_box);
  const auto& shapes = cache.buildResultShapeList();
  if (!dr_box.get_dr_iter_param()->get_reroute_clean_box()) {
    return RTDE.getViolationList(cache.env_ids_shapes, shapes, cache.checked_net_set, {}, {}, DEProcType::kGet, DENetType::kRouteHybrid, &options);
  }
  // Clean rerouting can add or remove own map keys, including empty entries.
  auto checked_nets = cache.checked_net_set;
  for (const auto& [net_idx, _] : cache.own_result_ids_by_net) {
    checked_nets.insert(net_idx);
  }
  for (const auto& [net_idx, _] : cache.own_patch_ids_by_net) {
    checked_nets.insert(net_idx);
  }
  return RTDE.getViolationList(cache.env_ids_shapes, shapes, checked_nets, {}, {}, DEProcType::kGet, DENetType::kRouteHybrid, &options);
}

std::vector<Violation> DetailedRouter::getCachedSubsetRouteViolationList(DRBox& dr_box, const std::set<int32_t>& subset_nets,
                                                                         const std::vector<LayerRect>& check_region_list,
                                                                         const ids::VerificationOptions* options)
{
  auto& cache = dr_box.get_drc_cache();
  if (!cache.initialized) {
    initDRCCache(dr_box);
  }
  refreshDRCCacheOwn(dr_box);
  ids::VerificationOptions scoped_options = options ? *options : ids::VerificationOptions{};
  scoped_options.cluster_cache = nullptr;
  if (check_region_list.empty()) {
    return RTDE.getViolationList(cache.env_ids_shapes, cache.buildResultShapeList(), subset_nets, {}, {}, DEProcType::kGet, DENetType::kRouteHybrid,
                                 &scoped_options);
  }
  if (!cache.result_bounds) {
    cache.initResultBounds();
  }

  const int32_t expand_size = ids::kRuleClusterHaloPitchCount * RTI.getDRCClusterPitch();
  const auto& adjacent_layers = RTDM.getDatabase().get_routing_to_adjacent_cut_map();
  const auto overlaps = [](const PlanarRect& a, const PlanarRect& b) { return RTUTIL.isClosedOverlap(a, b); };
  ids::RuleRegionFilter<PlanarRect> filter(check_region_list.size());
  for (const LayerRect& region : check_region_list) {
    const int32_t layer = region.get_layer_idx();
    filter.add(RTUTIL.getEnlargedRect(region, expand_size), layer, adjacent_layers.at(layer));
  }
  filter.buildIndex();
  const auto rule_match = [&](const ids::Shape& shape, const PlanarRect& rect) { return filter.matches(rect, shape.is_routing, shape.layer_idx, overlaps); };

  // Macro spacing uses its own regions and runs separately from the rule clusters.
  struct MacroRegion
  {
    PlanarRect rect;
    int32_t layer;
    bool is_routing;
  };
  std::vector<MacroRegion> macro_regions;
  PlanarRect result_bounds = filter.bounds();
  for (const auto& macro : RTDM.getDatabase().get_macro_obs_list()) {
    for (const auto& layer : macro.obs_layer_list) {
      const PlanarRect rect = RTUTIL.getEnlargedRect(layer.bounding_box, layer.min_spacing);
      if (std::ranges::any_of(check_region_list, [&](const LayerRect& region) { return overlaps(rect, region); })) {
        macro_regions.push_back({rect, layer.layer_idx, layer.is_routing});
        ids::extendRegionBounds(result_bounds, rect);
      }
    }
  }
  const auto macro_match = [&](const ids::Shape& shape, const PlanarRect& rect) {
    return std::ranges::any_of(macro_regions, [&](const MacroRegion& region) {
      return shape.layer_idx == region.layer && shape.is_routing == region.is_routing && overlaps(rect, region.rect);
    });
  };

  std::vector<ids::Shape> filtered_env;
  for (const ids::Shape& shape : cache.env_ids_shapes) {
    const PlanarRect rect(shape.ll_x, shape.ll_y, shape.ur_x, shape.ur_y);
    if (rule_match(shape, rect) || (shape.net_idx >= 0 && macro_match(shape, rect))) {
      filtered_env.push_back(shape);
    }
  }

  std::vector<ids::Shape> filtered_result;
  cache.visitResultShapeLists(
      [&](const auto& shapes, const PlanarRect* bounds) {
        if (shapes.empty() || !overlaps(result_bounds, *bounds)) {
          return;
        }
        for (const ids::Shape& shape : shapes) {
          const PlanarRect rect(shape.ll_x, shape.ll_y, shape.ur_x, shape.ur_y);
          if (rule_match(shape, rect) || macro_match(shape, rect)) {
            filtered_result.push_back(shape);
          }
        }
      },
      &*cache.result_bounds);
  return RTDE.getViolationList(filtered_env, filtered_result, subset_nets, {}, check_region_list, DEProcType::kGet, DENetType::kRouteHybrid, &scoped_options);
}

bool DetailedRouter::isBetterBoxResult(DRBox& dr_box, const DRBoxResult& candidate, const DRBoxResult& best, bool rank_by_physical_drc)
{
  if (!best.get_valid()) {
    return true;
  }
  const auto score = [&](const std::vector<Violation>& violations) {
    return std::pair{rank_by_physical_drc ? countPhysicalViolations(violations) : violations.size(), violations.size()};
  };
  const auto candidate_score = score(candidate.get_route_violation_list());
  const auto best_score = score(best.get_route_violation_list());
  if (candidate_score != best_score) {
    return candidate_score < best_score;
  }
  const auto& previous_routes = best.get_net_own_result_map();
  const auto& candidate_routes = candidate.get_net_own_result_map();
  const auto& param = *dr_box.get_dr_iter_param();
  if (param.is_final_clean()) {
    if (!cleanGeometrySaving(routeGeometry(previous_routes), routeGeometry(candidate_routes), param))
      return false;
  } else if (routeGeometry(previous_routes).dominates(routeGeometry(candidate_routes))) {
    return false;
  }
  return true;
}

bool DetailedRouter::updateBestResult(DRBox& dr_box, bool rank_by_physical_drc)
{
  DRBoxResult& curr_result = dr_box.get_curr_result();
  DRBoxResult& best_result = dr_box.get_best_result();
  if (!isBetterBoxResult(dr_box, curr_result, best_result, rank_by_physical_drc)) {
    return false;
  }
  best_result = curr_result;
  best_result.set_valid(true);
  return true;
}

void DetailedRouter::updateTaskSchedule(DRBox& dr_box, const std::vector<int32_t>& net_route_order_list, std::vector<int32_t>& routing_net_list)
{
  const int32_t max_routed_times = dr_box.get_dr_iter_param()->get_max_routed_times();
  const auto& dr_task_list = dr_box.get_dr_task_list();
  std::set<int32_t> routing_net_set;
  routing_net_list.clear();
  const auto overlaps_box = [&dr_box](const Violation& violation) {
    return RTUTIL.isOpenOverlap(dr_box.get_box_rect().get_real_rect(),
                                RTUTIL.getEnlargedRect(violation.get_violation_shape().get_real_rect(), RTDM.getViolationPitch(violation)));
  };
  for (const Violation& violation : dr_box.get_curr_result().get_route_violation_list()) {
    if (!overlaps_box(violation)) {
      continue;
    }
    for (int32_t net_idx : net_route_order_list) {
      if (!RTUTIL.exist(violation.get_violation_net_set(), net_idx)) {
        continue;
      }
      if (dr_box.get_net_routed_times_map()[net_idx] < max_routed_times) {
        routing_net_set.insert(net_idx);
        break;
      }
    }
  }
  for (int32_t net_idx : net_route_order_list) {
    if (RTUTIL.exist(routing_net_set, net_idx)) {
      routing_net_list.push_back(net_idx);
    }
  }

  std::vector<int32_t>& task_order_list = dr_box.get_task_order_list();
  std::stable_partition(task_order_list.begin(), task_order_list.end(),
                        [&dr_task_list, &routing_net_set](int32_t task_idx) { return RTUTIL.exist(routing_net_set, dr_task_list[task_idx].get_net_idx()); });
}

void DetailedRouter::selectBestResult(DRBox& dr_box)
{
  DRBoxResult& best_result = dr_box.get_best_result();
  if (!best_result.get_valid()) {
    RTLOG.error(Loc::current(), "No saved DR box result to restore!");
  }
  dr_box.get_routed_shape_index().clear();
  dr_box.get_curr_result() = std::move(best_result);
  dr_box.invalidateDRCCacheOwn();
  best_result = DRBoxResult();
}

void DetailedRouter::freeDRBox(DRBox& dr_box)
{
  dr_box.set_active_box_counter(nullptr);
  dr_box.clear_evacuation_core();
  dr_box.clear_repair_extra_joint_nets();
  // Release references before their tasks and graph nodes. Local results survive until model assembly.
  dr_box.get_route_state().release();
  dr_box.get_patch_state().release();
  if (auto* state = dr_box.get_refinement())
    state->area.clear();
  dr_box.get_env_shape_index().clear();
  dr_box.get_routed_shape_index().clear();
  std::vector<int32_t>().swap(dr_box.get_task_order_list());
  std::vector<DRTask>().swap(dr_box.get_dr_task_list());

  dr_box.get_fixed_geometry() = DRFixedGeometry();
  dr_box.clearDRCCache();
  dr_box.get_net_access_point_map().clear();
  dr_box.get_net_env_result_map().clear();
  dr_box.get_net_env_patch_map().clear();
  dr_box.get_net_component_result_map().clear();
  dr_box.get_net_routed_times_map().clear();
  dr_box.get_box_graph().release();
  std::vector<uint64_t>().swap(dr_box.get_higher_same_dir_layer_mask());
  std::vector<uint64_t>().swap(dr_box.get_congested_lift_gcell_mask());
  dr_box.clear_congested_layer_guidance();
  dr_box.set_gcell_size(0, 0);
  dr_box.get_best_result() = DRBoxResult();
}

void DetailedRouter::updateDRModel(DRModel& dr_model)
{
  dr_model.get_curr_result().bumpGeometryVersion();
  dr_model.get_curr_result().invalidateFullRouteViolations();
  auto& boxes = dr_model.get_dr_box_map();
  const size_t x_size = boxes.get_x_size();
  const size_t y_size = boxes.get_y_size();
  const size_t row_ranges = std::min<size_t>(std::max<size_t>(1, x_size), omp_get_max_threads());
  const size_t net_count = std::max<size_t>(1, dr_model.get_dr_net_list().size());
  const size_t shard_count = std::min<size_t>(net_count, omp_get_max_threads());
  using Wires = std::vector<Segment<LayerCoord>>;
  using Patches = std::vector<EXTLayerRect>;
  struct Contributions
  {
    std::vector<std::tuple<int32_t, size_t, Wires*>> wires;
    std::vector<std::tuple<int32_t, size_t, Patches*>> patches;
  };
  std::vector<Contributions> buckets(row_ranges * shard_count);
  const auto shard_for = [&](int32_t net) { return std::min<size_t>(std::max(0, net), net_count - 1) * shard_count / net_count; };
#pragma omp parallel for schedule(static) num_threads(row_ranges) if (row_ranges > 1)
  for (size_t range = 0; range < row_ranges; ++range) {
    for (size_t x = x_size * range / row_ranges; x < x_size * (range + 1) / row_ranges; ++x) {
      for (size_t y = 0; y < y_size; ++y) {
        auto& result = boxes[x][y].get_curr_result();
        for (auto& [net, wires] : result.get_net_own_result_map()) {
          buckets[range * shard_count + shard_for(net)].wires.emplace_back(net, x * y_size + y, &wires);
        }
        for (auto& [net, patches] : result.get_net_own_patch_map()) {
          buckets[range * shard_count + shard_for(net)].patches.emplace_back(net, x * y_size + y, &patches);
        }
      }
    }
  }

  auto& result = dr_model.get_curr_result();
  auto& wires = result.get_net_detailed_result_map();
  auto& patches = result.get_net_detailed_patch_map();
  struct Shard
  {
    std::map<int32_t, Wires> wires;
    std::map<int32_t, Patches> patches;
  };
  std::vector<Shard> shards(shard_count);
  // Existing model entries precede contributions from all boxes.
  const auto shard_existing = [&](auto& map, auto member) {
    while (!map.empty()) {
      auto node = map.extract(map.begin());
      auto& shard = shards[shard_for(node.key())].*member;
      shard.insert(shard.end(), std::move(node));
    }
  };
  shard_existing(wires, &Shard::wires);
  shard_existing(patches, &Shard::patches);

#pragma omp parallel for schedule(static) num_threads(shard_count) if (shard_count > 1)
  for (size_t shard = 0; shard < shard_count; ++shard) {
    const auto assemble = [&](auto member, auto& destination) {
      using List = std::remove_reference_t<decltype(buckets[0].*member)>;
      List input;
      size_t count = 0;
      for (size_t range = 0; range < row_ranges; ++range) {
        count += (buckets[range * shard_count + shard].*member).size();
      }
      input.reserve(count);
      for (size_t range = 0; range < row_ranges; ++range) {
        auto& list = buckets[range * shard_count + shard].*member;
        input.insert(input.end(), list.begin(), list.end());
        List().swap(list);
      }
      // Each (net, box) pair is unique. Box order is x-major, then y.
      std::ranges::sort(input);
      auto entry = destination.begin();
      for (size_t first = 0; first < input.size();) {
        const int32_t net = std::get<0>(input[first]);
        while (entry != destination.end() && entry->first < net) {
          ++entry;
        }
        entry = destination.try_emplace(entry, net);
        auto& output = entry->second;
        size_t size = output.size();
        size_t end = first;
        while (end < input.size() && std::get<0>(input[end]) == net) {
          size += std::get<2>(input[end++])->size();
        }
        output.reserve(size);
        for (; first < end; ++first) {
          auto& source = *std::get<2>(input[first]);
          output.insert(output.end(), std::make_move_iterator(source.begin()), std::make_move_iterator(source.end()));
        }
      }
    };
    assemble(&Contributions::wires, shards[shard].wires);
    assemble(&Contributions::patches, shards[shard].patches);
  }
  const auto append_shard = [](auto& destination, auto& shard) {
    if (destination.empty()) {
      destination.swap(shard);
      return;
    }
    while (!shard.empty()) {
      destination.insert(destination.end(), shard.extract(shard.begin()));
    }
  };
  for (auto& shard : shards) {
    append_shard(wires, shard.wires);
    append_shard(patches, shard.patches);
  }

#pragma omp parallel for schedule(static) num_threads(row_ranges) if (row_ranges > 1)
  for (size_t x = 0; x < x_size; ++x) {
    for (size_t y = 0; y < y_size; ++y) {
      auto& box = boxes[x][y];
      box.invalidateDRCCacheOwn();
      box.get_curr_result().get_net_own_result_map().clear();
      box.get_curr_result().get_net_own_patch_map().clear();
    }
  }
}

int32_t DetailedRouter::getRouteViolationNum(DRModel& dr_model)
{
  return static_cast<int32_t>(dr_model.get_curr_result().get_route_violation_list().size());
}

void DetailedRouter::resolveResultViaMasters(int32_t net_idx, std::vector<DRPin>& pins, const std::vector<Segment<LayerCoord>>& via_segments,
                                             std::vector<Segment<LayerCoord>>& output, const DRModel& model)
{
  std::vector<std::pair<ViaSiteKey, ViaMasterIdx>> indexed_vias;
  indexed_vias.reserve(via_segments.size());
  for (const auto& segment : via_segments) {
    const auto& first = segment.get_first();
    const auto& second = segment.get_second();
    const int32_t below = std::min(first.get_layer_idx(), second.get_layer_idx());
    indexed_vias.emplace_back(viaSiteKey(first, below), segment.get_via_master_idx());
  }
  std::vector<std::pair<ViaSiteKey, const AccessPoint*>> indexed_pins;
  if (std::ranges::any_of(output, [](const auto& segment) {
        return segment.get_first().get_layer_idx() != segment.get_second().get_layer_idx()
               && segment.get_first().get_planar_coord() == segment.get_second().get_planar_coord();
      })) {
    indexed_pins.reserve(2 * pins.size());
    const auto indexAP = [&](const AccessPoint& ap) {
      const auto coord = ap.getRealLayerCoord();
      indexed_pins.emplace_back(viaSiteKey(coord, coord.get_layer_idx() - 1), &ap);
      indexed_pins.emplace_back(viaSiteKey(coord, coord.get_layer_idx()), &ap);
    };
    // Keep the reconstructed APs alive until all via sites have been resolved.
    std::vector<std::vector<AccessPoint>> committed;
    for (const auto& pin : pins) {
      std::vector<AccessPoint> storage;
      for (const auto& candidate : getResultPinCandidates(model, model.get_curr_result(), net_idx, pin, storage)) {
        if (!candidate.get_candidate_via_list().empty())
          indexAP(candidate);
      }
      if (!storage.empty())
        committed.push_back(std::move(storage));
    }
    std::ranges::stable_sort(indexed_pins, {}, &std::pair<ViaSiteKey, const AccessPoint*>::first);
    std::ranges::stable_sort(indexed_vias, {}, &std::pair<ViaSiteKey, ViaMasterIdx>::first);
    for (auto& segment : output) {
      if (segment.get_first().get_layer_idx() != segment.get_second().get_layer_idx()
          && segment.get_first().get_planar_coord() == segment.get_second().get_planar_coord()) {
        resolveResultViaMasterIdx(model, net_idx, indexed_vias, indexed_pins, segment);
      }
    }
  }
}

namespace {
std::vector<DRPinAccessOverride> collectPinOverrides(const DRModel& model, int32_t net, const std::vector<DRPin>& pins,
                                                     const std::map<LayerCoord, std::set<int32_t>, CmpLayerCoordByXASC>& terminals,
                                                     const std::vector<Segment<LayerCoord>>& segments)
{
  // Resolve pin access overrides by preferring a touching via, then an existing override.
  struct Landing
  {
    const LayerCoord* coord = nullptr;
    ViaMasterIdx via;
    std::tuple<bool, bool, bool, bool> rank{};
  };
  std::vector<Landing> landings(pins.size());
  for (const auto& segment : segments) {
    const auto via = segment.get_via_master_idx();
    for (const auto* coord : {&segment.get_first(), &segment.get_second()}) {
      const auto found = terminals.find(*coord);
      if (found == terminals.end())
        continue;
      for (int32_t idx : found->second) {
        const auto& pin = pins[idx];
        const auto* prior = model.get_curr_result().findPinOverride(net, pin.get_pin_idx());
        const bool same = prior && prior->coord == *coord;
        const auto rank = std::tuple{via.isValid(), same && prior->via_master_idx == via, same, *coord == pin.get_access_point().getRealLayerCoord()};
        if (!landings[idx].coord || rank > landings[idx].rank)
          landings[idx] = {coord, via, rank};
      }
    }
  }
  std::vector<DRPinAccessOverride> overrides;
  for (size_t idx = 0; idx < pins.size(); ++idx) {
    const auto& pin = pins[idx];
    const auto& primary = pin.get_access_point();
    const auto& [coord, via, rank] = landings[idx];
    if (!coord)
      continue;
    const auto& choices = primary.get_candidate_via_list();
    const bool explicit_change = via.isValid() && (choices.empty() ? via.get_via_idx() != 0 : choices.size() != 1 || choices.front() != via);
    if (*coord != primary.getRealLayerCoord() || explicit_change)
      overrides.push_back({pin.get_pin_idx(), *coord, via});
  }
  std::ranges::sort(overrides, {}, &DRPinAccessOverride::pin_idx);
  return overrides;
}
}  // namespace

void DetailedRouter::updateNetResult(DRModel& dr_model, const std::vector<int32_t>* edited_nets)
{
  dr_model.get_curr_result().bumpGeometryVersion();
  dr_model.get_curr_result().invalidateFullRouteViolations();
  Monitor monitor;
  RTLOG.info(Loc::current(), "Starting...");

  auto& dr_net_list = dr_model.get_dr_net_list();
  const auto& region_route = RTDM.getDatabase().get_region_route();
  auto& net_detailed_result_map = dr_model.get_curr_result().get_net_detailed_result_map();
  std::vector<std::pair<int32_t, std::vector<Segment<LayerCoord>>*>> net_result_list;
  net_result_list.reserve(edited_nets ? edited_nets->size() : net_detailed_result_map.size());
  visitNetEntries(net_detailed_result_map, edited_nets, [&](int32_t net_idx, auto& segments) {
    if (!segments.empty() && region_route.isActiveNet(net_idx)) {
      net_result_list.emplace_back(net_idx, &segments);
    }
  });
  // Collect overrides separately so concurrent readers see an immutable map.
  std::vector<std::map<int32_t, std::vector<DRPinAccessOverride>>> pending(omp_get_max_threads());
#pragma omp parallel for schedule(dynamic, 16)
  for (size_t result_idx = 0; result_idx < net_result_list.size(); ++result_idx) {
    auto& [net_idx, detailed_result_list_ptr] = net_result_list[result_idx];
    auto& detailed_result_list = *detailed_result_list_ptr;
    auto& dr_pin_list = dr_net_list[net_idx].get_dr_pin_list();

    // Save via master assignments before merging segments because the merge drops them.
    std::vector<Segment<LayerCoord>> via_segments;
    for (const auto& segment : detailed_result_list) {
      const auto& first = segment.get_first();
      const auto& second = segment.get_second();
      if (first.get_planar_coord() != second.get_planar_coord() || std::abs(first.get_layer_idx() - second.get_layer_idx()) != 1
          || !segment.hasValidViaMaster()) {
        continue;
      }
      const int32_t below = std::min(first.get_layer_idx(), second.get_layer_idx());
      if (!isViaMasterIdxValid(segment.get_via_master_idx(), below)) {
        RTLOG.error(Loc::current(), "The detailed result has an invalid via master index! net_idx: ", net_idx, ", below_layer_idx: ", below,
                    ", via_idx: ", segment.get_via_master_idx().get_via_idx());
      }
      via_segments.push_back(segment);
    }

    std::vector<LayerCoord> candidate_root_coord_list;
    std::map<LayerCoord, std::set<int32_t>, CmpLayerCoordByXASC> key_coord_pin_map;
    candidate_root_coord_list.reserve(dr_pin_list.size());
    for (size_t pin_idx = 0; pin_idx < dr_pin_list.size(); pin_idx++) {
      std::vector<AccessPoint> storage;
      for (const auto& ap : getResultPinCandidates(dr_model, dr_model.get_curr_result(), net_idx, dr_pin_list[pin_idx], storage)) {
        const auto coord = ap.getRealLayerCoord();
        candidate_root_coord_list.push_back(coord);
        key_coord_pin_map[coord].insert(static_cast<int32_t>(pin_idx));
      }
    }
    const auto merged = RTUTIL.getMergedSegmentListByFullFlow(candidate_root_coord_list, detailed_result_list, key_coord_pin_map);

    std::vector<Segment<LayerCoord>> new_detailed_result_list;
    new_detailed_result_list.reserve(merged.size());
    for (const auto& segment : merged) {
      const auto& first = segment.get_first();
      const auto& second = segment.get_second();
      if (first.get_planar_coord() != second.get_planar_coord() || first.get_layer_idx() == second.get_layer_idx()) {
        new_detailed_result_list.emplace_back(first, second);
        continue;
      }
      int32_t below_layer_idx = std::min(first.get_layer_idx(), second.get_layer_idx());
      int32_t above_layer_idx = std::max(first.get_layer_idx(), second.get_layer_idx());
      for (int32_t layer_idx = below_layer_idx; layer_idx < above_layer_idx; layer_idx++) {
        Segment<LayerCoord> unit_via_segment(LayerCoord(first.get_planar_coord(), layer_idx), LayerCoord(first.get_planar_coord(), layer_idx + 1));
        new_detailed_result_list.push_back(unit_via_segment);
      }
    }
    resolveResultViaMasters(net_idx, dr_pin_list, via_segments, new_detailed_result_list, dr_model);
    auto overrides = collectPinOverrides(dr_model, net_idx, dr_pin_list, key_coord_pin_map, new_detailed_result_list);
    if (!overrides.empty())
      pending[omp_get_thread_num()].emplace(net_idx, std::move(overrides));
    detailed_result_list = std::move(new_detailed_result_list);
  }

  auto& committed = dr_model.get_curr_result().get_net_pin_access_override_map();
  if (edited_nets) {
    for (int32_t net : *edited_nets)
      if (region_route.isActiveNet(net))
        committed.erase(net);
  } else {
    std::erase_if(committed, [&](const auto& entry) { return region_route.isActiveNet(entry.first); });
  }
  for (auto& updates : pending)
    committed.merge(updates);

  RTLOG.info(Loc::current(), "Completed", monitor.getStatsInfo());
}

void DetailedRouter::updateNetPatch(DRModel& dr_model, const std::vector<int32_t>* edited_nets)
{
  dr_model.get_curr_result().bumpGeometryVersion();
  dr_model.get_curr_result().invalidateFullRouteViolations();
  // 仅保留与同 net、同层的线段展开金属形状直接相交或接触的 patch
  Monitor monitor;
  RTLOG.info(Loc::current(), "Starting...");

  std::map<int32_t, std::vector<Segment<LayerCoord>>>& net_detailed_result_map = dr_model.get_curr_result().get_net_detailed_result_map();
  RegionRoute& region_route = RTDM.getDatabase().get_region_route();
  using PatchJob = std::tuple<int32_t, std::vector<EXTLayerRect>*, std::vector<Segment<LayerCoord>>*>;
  std::vector<PatchJob> jobs;
  visitNetEntries(dr_model.get_curr_result().get_net_detailed_patch_map(), edited_nets, [&](int32_t net_idx, auto& patches) {
    if (patches.empty() || !region_route.isActiveNet(net_idx)) {
      return;
    }
    jobs.emplace_back(net_idx, &patches, &net_detailed_result_map[net_idx]);
  });
#pragma omp parallel for schedule(dynamic, 16)
  for (size_t i = 0; i < jobs.size(); ++i) {
    auto [net_idx, patches, segments] = jobs[i];
    auto& patch_list = *patches;
    std::map<int32_t, std::vector<PlanarRect>> layer_routing_rect_map;
    for (auto& segment : *segments) {
      for (NetShape& net_shape : RTDM.getNetDetailedShapeList(net_idx, segment)) {
        if (!net_shape.get_is_routing()) {
          continue;
        }
        layer_routing_rect_map[net_shape.get_layer_idx()].push_back(net_shape.get_rect());
      }
    }
    std::vector<EXTLayerRect> connected_patch_list;
    connected_patch_list.reserve(patch_list.size());
    for (EXTLayerRect& patch : patch_list) {
      for (PlanarRect& routing_rect : layer_routing_rect_map[patch.get_layer_idx()]) {
        if (!RTUTIL.isClosedOverlap(patch.get_real_rect(), routing_rect)) {
          continue;
        }
        connected_patch_list.push_back(patch);
        break;
      }
    }
    patch_list = std::move(connected_patch_list);
  }

  RTLOG.info(Loc::current(), "Completed", monitor.getStatsInfo());
}

void DetailedRouter::updateViolation(DRModel& dr_model)
{
  Monitor monitor;
  RTLOG.info(Loc::current(), "Starting...");

  GridMap<DRBox>& dr_box_map = dr_model.get_dr_box_map();
  if (dr_box_map.empty()) {
    dr_model.get_curr_result().set_full_route_violation_list(getFullRouteViolationList(dr_model));
    RTLOG.info(Loc::current(), "Completed", monitor.getStatsInfo());
    return;
  }

  GridMap<bool> dirty_box_map(dr_box_map.get_x_size(), dr_box_map.get_y_size(), false);
  int32_t detection_distance = RTDM.getDatabase().get_detection_distance();
  size_t routed_box_num = 0;
  for (int32_t x = 0; x < dr_box_map.get_x_size(); x++) {
    for (int32_t y = 0; y < dr_box_map.get_y_size(); y++) {
      DRBox& dr_box = dr_box_map[x][y];
      if (!dr_box.get_dirty()) {
        continue;
      }
      routed_box_num++;
      for (const DRBoxId& dr_box_id : getDRBoxIdSet(dr_model, RTUTIL.getEnlargedRect(dr_box.get_box_rect().get_real_rect(), detection_distance))) {
        dirty_box_map[dr_box_id.get_x()][dr_box_id.get_y()] = true;
      }
    }
  }
  updateViolationForDirtyBoxes(dr_model, dirty_box_map, routed_box_num);
  RTLOG.info(Loc::current(), "Completed", monitor.getStatsInfo());
}

void DetailedRouter::updateViolationForRegions(DRModel& dr_model, const std::vector<PlanarRect>& modified_rects, const RouteViolationCheck& check)
{
  auto& database = RTDM.getDatabase();
  const auto& die = database.get_die().get_real_rect();
  const int32_t distance = database.get_detection_distance();
  std::vector<PlanarRect> regions;
  regions.reserve(modified_rects.size());
  boost::polygon::polygon_90_set_data<int32_t> coverage;
  for (const auto& rect : modified_rects) {
    const auto expanded = RTUTIL.getEnlargedRect(rect, distance);
    if (RTUTIL.hasRegularRect(expanded, die)) {
      const auto clipped = RTUTIL.getRegularRect(expanded, die);
      regions.push_back(clipped);
      coverage.insert(RTUTIL.convertToGTLRectInt(clipped));
    }
  }
  if (regions.empty()) {
    return;
  }

  auto& result = dr_model.get_curr_result();
  const auto die_area = static_cast<long double>(die.getXSpan()) * die.getYSpan();
  if (4.0L * boost::polygon::area(coverage) >= die_area) {
    result.set_full_route_violation_list(check ? check(dr_model, {}) : getFullRouteViolationList(dr_model));
    return;
  }

  using Entry = std::pair<BGRectInt, size_t>;
  bgi::rtree<Entry, bgi::quadratic<16>> region_index;
  for (size_t i = 0; i < regions.size(); ++i) {
    region_index.insert({RTUTIL.convertToBGRectInt(regions[i]), i});
  }
  // Check nearby edits together while retaining ownership in the exact dirty union.
  mergeAdjacentRepairBoxes(regions);
  long double merged_area = 0.0L;
  for (const auto& region : regions) {
    merged_area += static_cast<long double>(region.getXSpan()) * region.getYSpan();
  }
  if (4.0L * merged_area >= die_area) {
    result.set_full_route_violation_list(check ? check(dr_model, {}) : getFullRouteViolationList(dr_model));
    return;
  }
  auto checked = check ? check(dr_model, regions) : getRegionRouteViolationList(dr_model, regions);

  const auto in_regions = [&](const Violation& violation) {
    const auto point = violation.get_violation_shape().get_real_rect().getMidPoint();
    const auto bounds = RTUTIL.convertToBGRectInt(PlanarRect(point, point));
    return region_index.qbegin(bgi::intersects(bounds)) != region_index.qend();
  };
  std::set<Violation, CmpViolation> merged;
  for (const auto& violation : result.get_route_violation_list()) {
    if (!in_regions(violation)) {
      merged.insert(violation);
    }
  }
  for (const auto& violation : checked) {
    if (in_regions(violation)) {
      merged.insert(violation);
    }
  }
  result.invalidateFullRouteViolations();
  result.get_route_violation_list().assign(merged.begin(), merged.end());
}

std::vector<Violation> DetailedRouter::getRegionRouteViolationList(DRModel& dr_model, const std::vector<PlanarRect>& regions)
{
  auto& database = RTDM.getDatabase();
  const int32_t distance = database.get_detection_distance();
  std::vector<DRBox> boxes(regions.size());
  for (size_t i = 0; i < regions.size(); ++i) {
    boxes[i].get_box_rect().set_real_rect(regions[i]);
  }
  const int32_t halo = ids::kRuleClusterHaloPitchCount * RTI.getDRCClusterPitch();
  buildRepairNetEnvironmentBatch(dr_model, boxes, halo);

  const auto& active = database.get_region_route();
  std::vector<std::vector<Violation>> checked(regions.size());
#pragma omp parallel for schedule(dynamic, 1)
  for (size_t i = 0; i < boxes.size(); ++i) {
    DETask task;
    auto query = boxes[i].get_box_rect();
    query.set_real_rect(RTUTIL.getEnlargedRect(regions[i], std::max(0, halo - distance)));
    const auto fixed = RTDM.getTypeLayerNetFixedRectMap(query);
    buildFixedDETask(task, fixed);
    const auto mark_checked = [&](int32_t net) {
      if (net >= 0 && static_cast<size_t>(net) < dr_model.get_dr_net_list().size() && active.isActiveNet(net)) {
        task.get_need_checked_net_set().insert(net);
      }
    };
    for (const auto& [type, layers] : fixed) {
      for (const auto& [layer, nets] : layers) {
        for (const auto& [net, rects] : nets) {
          mark_checked(net);
        }
      }
    }
    task.get_net_result_map() = std::move(boxes[i].get_net_env_result_map());
    task.set_net_patch_map(std::move(boxes[i].get_net_env_patch_map()));
    for (const auto& [net, segments] : task.get_net_result_map()) {
      mark_checked(net);
    }
    for (const auto& [net, patches] : task.get_net_patch_map()) {
      mark_checked(net);
    }
    for (const auto& layer : database.get_routing_layer_list()) {
      task.get_check_region_list().emplace_back(regions[i], layer.get_layer_idx());
    }
    ids::VerificationOptions options;
    options.max_threads = 1;
    task.set_verification_options(&options);
    task.set_proc_type(DEProcType::kGet);
    task.set_net_type(DENetType::kRouteHybrid);
    task.set_top_name("dr_dirty_region");
    checked[i] = RTDE.getViolationList(task);
  }

  std::vector<Violation> violations;
  for (auto& list : checked) {
    violations.insert(violations.end(), std::make_move_iterator(list.begin()), std::make_move_iterator(list.end()));
  }
  return violations;
}

void DetailedRouter::updateViolationForDirtyBoxes(DRModel& dr_model, GridMap<bool>& dirty_box_map, size_t routed_box_num)
{
  auto& dr_box_map = dr_model.get_dr_box_map();
  std::vector<DRBoxId> dirty_box_id_list;
  for (int32_t x = 0; x < dr_box_map.get_x_size(); x++) {
    for (int32_t y = 0; y < dr_box_map.get_y_size(); y++) {
      if (dirty_box_map[x][y]) {
        dirty_box_id_list.emplace_back(x, y);
      }
    }
  }
  RTLOG.info(Loc::current(), "Checking ", dirty_box_id_list.size(), " dirty boxes from ", routed_box_num, " routed boxes");
  if (dirty_box_id_list.empty()) {
    return;
  }

  size_t total_box_num = static_cast<size_t>(dr_box_map.get_x_size()) * dr_box_map.get_y_size();
  if (dirty_box_id_list.size() * 4 >= total_box_num) {
    RTLOG.info(Loc::current(), "Dirty box ratio reached 25%, using full DRC");
    dr_model.get_curr_result().set_full_route_violation_list(getFullRouteViolationList(dr_model));
    return;
  }

  dr_model.get_curr_result().invalidateFullRouteViolations();
  buildDirtyNetEnvironment(dr_model, dirty_box_id_list);
  std::vector<std::vector<Violation>> violation_list_list(dirty_box_id_list.size());
#pragma omp parallel for schedule(dynamic, 1)
  for (size_t i = 0; i < dirty_box_id_list.size(); i++) {
    DRBoxId& dr_box_id = dirty_box_id_list[i];
    violation_list_list[i] = getDirtyRouteViolationList(dr_model, dr_box_map[dr_box_id.get_x()][dr_box_id.get_y()]);
  }
  std::set<Violation, CmpViolation> violation_set;
  for (Violation& violation : dr_model.get_curr_result().get_route_violation_list()) {
    DRBoxId owner_box_id = getViolationOwnerBoxId(dr_model, violation);
    if (owner_box_id.get_x() < 0 || owner_box_id.get_y() < 0) {
      RTLOG.error(Loc::current(), "The route violation has no owning detailed routing box!");
    }
    if (!dirty_box_map[owner_box_id.get_x()][owner_box_id.get_y()]) {
      violation_set.insert(violation);
    }
  }
  for (std::vector<Violation>& violation_list : violation_list_list) {
    violation_set.insert(violation_list.begin(), violation_list.end());
  }
  dr_model.get_curr_result().get_route_violation_list().assign(violation_set.begin(), violation_set.end());
}

DRBoxId DetailedRouter::getViolationOwnerBoxId(DRModel& dr_model, const Violation& violation)
{
  ScaleAxis& gcell_axis = RTDM.getDatabase().get_gcell_axis();
  PlanarCoord midpoint = violation.get_violation_shape().get_real_rect().getMidPoint();
  int32_t grid_x = RTUTIL.getGCellGridLB(midpoint.get_x(), gcell_axis.get_x_grid_list());
  int32_t grid_y = RTUTIL.getGCellGridLB(midpoint.get_y(), gcell_axis.get_y_grid_list());
  return DRBoxId(dr_model.get_gcell_x_box_idx_list()[grid_x], dr_model.get_gcell_y_box_idx_list()[grid_y]);
}

std::vector<Violation> DetailedRouter::getFullRouteViolationList(DRModel& dr_model)
{
  auto& cache = dr_model.get_drc_cache();
  if (!cache.initialized) {
    std::vector<ids::Shape> env_shapes;
    std::map<int32_t, std::vector<ids::Shape>> pin_shapes;
    auto& fixed_rect_map = RTDM.getDatabase().get_type_layer_fixed_rect_rtree_map();
    for (bool is_routing : {false, true}) {
      for (const auto& [layer_idx, fixed_rect_rtree] : fixed_rect_map[is_routing]) {
        for (const auto& [rect, net_fixed_rect] : fixed_rect_rtree) {
          const auto [net_idx, fixed_rect] = net_fixed_rect;
          auto& shapes = net_idx == -1 ? env_shapes : pin_shapes[net_idx];
          shapes.push_back(RTI.getIDSShape(net_idx, fixed_rect, is_routing));
        }
      }
    }
    for (const auto& [net_idx, shapes] : pin_shapes) {
      env_shapes.insert(env_shapes.end(), shapes.begin(), shapes.end());
    }
    std::set<int32_t> checked_nets;
    const auto& region_route = RTDM.getDatabase().get_region_route();
    for (const DRNet& net : dr_model.get_dr_net_list()) {
      if (region_route.isActiveNet(net.get_net_idx())) {
        checked_nets.insert(net.get_net_idx());
      }
    }
    cache.env_cache_key = nextDRCEnvironmentKey();
    cache.env_ids_shapes = std::move(env_shapes);
    cache.checked_net_set = std::move(checked_nets);
    cache.initialized = true;
  }

  using Shapes = std::vector<ids::Shape>;
  std::vector<const Shapes*> shape_lists;
  const auto sync_shapes = [&](auto& source, auto& table, auto fingerprint, auto append) {
    using Geometry = typename std::remove_reference_t<decltype(source)>::mapped_type;
    using Cached = typename std::remove_reference_t<decltype(table)>::mapped_type;
    struct Job
    {
      int32_t net;
      bool inserted;
      Geometry* geometry;
      Cached* cached;
    };
    std::vector<Job> jobs;
    jobs.reserve(source.size());
    auto entry = table.begin();
    for (auto& [net, geometry] : source) {
      if (geometry.empty()) {
        continue;
      }
      while (entry != table.end() && entry->first < net) {
        entry = table.erase(entry);
      }
      const bool inserted = entry == table.end() || entry->first != net;
      if (inserted) {
        entry = table.try_emplace(entry, net);
      }
      jobs.push_back({net, inserted, &geometry, &entry->second});
      shape_lists.push_back(&entry->second.second);
      ++entry;
    }
    table.erase(entry, table.end());
#pragma omp parallel for schedule(dynamic, 64)
    for (size_t i = 0; i < jobs.size(); ++i) {
      const auto& job = jobs[i];
      auto& [previous, shapes] = *job.cached;
      const auto current = fingerprint(*job.geometry);
      if (job.inserted || current != previous) {
        Shapes updated;
        updated.reserve(shapes.size());
        for (auto& item : *job.geometry) {
          append(job.net, item, updated);
        }
        shapes = std::move(updated);
        previous = current;
      }
    }
  };

  auto& result = dr_model.get_curr_result();
  sync_shapes(result.get_net_detailed_result_map(), cache.net_result_cache, DRModelDRCCache::fingerprintSegments,
              [](int32_t net_idx, auto& segment, auto& shapes) { RTI.appendIDSShapes(net_idx, segment, shapes); });
  sync_shapes(result.get_net_detailed_patch_map(), cache.net_patch_cache, DRModelDRCCache::fingerprintPatches,
              [](int32_t net_idx, auto& patch, auto& shapes) { shapes.push_back(RTI.getIDSShape(net_idx, patch.getRealLayerRect(), true)); });
  std::vector<size_t> offsets(shape_lists.size() + 1);
  for (size_t i = 0; i < shape_lists.size(); ++i) {
    offsets[i + 1] = offsets[i] + shape_lists[i]->size();
  }
  Shapes result_shapes(offsets.back());
#pragma omp parallel for schedule(dynamic, 64)
  for (size_t i = 0; i < shape_lists.size(); ++i) {
    std::ranges::copy(*shape_lists[i], result_shapes.begin() + offsets[i]);
  }
  ids::VerificationOptions options;
  options.cluster_cache = &cache.cluster_cache;
  options.env_cache_key = cache.env_cache_key;
  options.max_threads = omp_in_parallel() ? 1 : 0;
  return RTDE.getViolationList(cache.env_ids_shapes, result_shapes, cache.checked_net_set, {}, {}, DEProcType::kGet, DENetType::kRouteHybrid, &options);
}

std::vector<Violation> DetailedRouter::getDirtyRouteViolationList(DRModel& dr_model, DRBox& dr_box)
{
  std::string top_name = RTUTIL.getString("dr_box_", dr_box.get_dr_box_id().get_x(), "_", dr_box.get_dr_box_id().get_y(), "_dirty");
  DETask de_task;
  auto type_layer_net_fixed_rect_map = RTDM.getTypeLayerNetFixedRectMap(dr_box.get_box_rect());
  buildFixedDETask(de_task, type_layer_net_fixed_rect_map);

  auto& net_result_map = de_task.get_net_result_map();
  auto& net_patch_map = de_task.get_net_patch_map();
  std::set<int32_t>& need_checked_net_set = de_task.get_need_checked_net_set();
  for (auto& [net_idx, segment_list] : dr_box.get_net_env_result_map()) {
    net_result_map[net_idx] = segment_list;
    need_checked_net_set.insert(net_idx);
  }
  for (auto& [net_idx, patch_list] : dr_box.get_net_env_patch_map()) {
    net_patch_map[net_idx] = patch_list;
    need_checked_net_set.insert(net_idx);
  }

  std::vector<LayerRect>& check_region_list = de_task.get_check_region_list();
  for (RoutingLayer& routing_layer : RTDM.getDatabase().get_routing_layer_list()) {
    check_region_list.emplace_back(dr_box.get_box_rect().get_real_rect(), routing_layer.get_layer_idx());
  }

  de_task.set_proc_type(DEProcType::kGet);
  de_task.set_net_type(DENetType::kRouteHybrid);
  de_task.set_top_name(top_name);
  std::vector<Violation> owned_violation_list;
  for (Violation& violation : RTDE.getViolationList(de_task)) {
    DRBoxId owner_box_id = getViolationOwnerBoxId(dr_model, violation);
    if (owner_box_id == dr_box.get_dr_box_id()) {
      owned_violation_list.push_back(std::move(violation));
    }
  }
  return owned_violation_list;
}

void DetailedRouter::updateBestResult(DRModel& dr_model)
{
  Monitor monitor;
  RTLOG.info(Loc::current(), "Starting...");

  DRModelResult& curr_result = dr_model.get_curr_result();
  DRModelResult& best_result = dr_model.get_best_result();
  if (best_result.get_valid() && best_result.get_route_violation_list().size() < curr_result.get_route_violation_list().size()) {
    return;
  }
  const bool same_geometry = curr_result.get_geometry_version() != 0 && curr_result.get_geometry_version() == best_result.get_geometry_version();
  if (!same_geometry && best_result.get_valid() && best_result.get_route_violation_list().size() == curr_result.get_route_violation_list().size()
      && routeGeometry(best_result).dominates(routeGeometry(curr_result))) {
    return;
  }
  assignResultParallel(best_result, curr_result);
  best_result.set_valid(true);
  RTLOG.info(Loc::current(), "Completed", monitor.getStatsInfo());
}

bool DetailedRouter::stopIteration(DRModel& dr_model)
{
  if (getRouteViolationNum(dr_model) == 0) {
    RTLOG.info(Loc::current(), "***** Iteration stopped early *****");
    return true;
  }
  return false;
}

void DetailedRouter::selectBestResult(DRModel& dr_model, bool retain_best)
{
  DRModelResult& best_result = dr_model.get_best_result();
  if (!best_result.get_valid()) {
    RTLOG.error(Loc::current(), "No saved DR model result to restore!");
  }
  if (retain_best) {
    dr_model.get_curr_result() = best_result;
    return;
  }
  dr_model.get_curr_result() = std::move(best_result);
  best_result = DRModelResult();
}

namespace {

std::vector<PlanarRect> buildRepairBoxRects(const std::vector<Violation>& violation_list, int32_t expand_size)
{
  GridMap<PlanarRect>& gcell_map = RTDM.getDatabase().get_gcell_map();
  ScaleAxis& gcell_axis = RTDM.getDatabase().get_gcell_axis();
  if (gcell_map.empty() || expand_size <= 0) {
    RTLOG.error(Loc::current(), "The GCell map or repair box expansion is invalid!");
  }

  std::vector<PlanarRect> repair_box_rect_list;
  for (const Violation& violation : violation_list) {
    PlanarRect grid_rect = RTUTIL.getClosedGCellGridRect(violation.get_violation_shape().get_real_rect(), gcell_axis);
    grid_rect.set_ll(std::max(0, grid_rect.get_ll_x() - expand_size), std::max(0, grid_rect.get_ll_y() - expand_size));
    grid_rect.set_ur(std::min(gcell_map.get_x_size() - 1, grid_rect.get_ur_x() + expand_size),
                     std::min(gcell_map.get_y_size() - 1, grid_rect.get_ur_y() + expand_size));
    repair_box_rect_list.push_back(grid_rect);
  }
  mergeAdjacentRepairBoxes(repair_box_rect_list);
  return repair_box_rect_list;
}

}  // namespace

std::vector<PlanarRect> DetailedRouter::getRepairBoxRectList(const std::vector<Violation>& violation_list, int32_t expand_size)
{
  return buildRepairBoxRects(violation_list, expand_size);
}

void DetailedRouter::initRepairDRBox(DRModel& dr_model, DRBox& dr_box, const PlanarRect& grid_rect, int32_t repair_iter, int32_t box_idx)
{
  ScaleAxis& gcell_axis = RTDM.getDatabase().get_gcell_axis();
  EXTPlanarRect box_rect;
  box_rect.set_grid_rect(grid_rect);
  box_rect.set_real_rect(RTUTIL.getRealRectByGCell(grid_rect, gcell_axis));
  dr_box.set_box_rect(box_rect);
  dr_box.set_dr_box_id(DRBoxId(repair_iter, box_idx));
  dr_box.set_dr_iter_param(&dr_model.get_dr_iter_param());
  dr_box.set_initial_routing(false);
  dr_box.set_dirty(false);
}

void DetailedRouter::splitRepairBoxResult(DRModel& dr_model, DRBox& dr_box)
{
  splitRepairBoxResultBatch(dr_model, std::span(&dr_box, 1));
}

void DetailedRouter::buildRepairNetEnvironment(DRModel& dr_model, DRBox& dr_box)
{
  buildRepairNetEnvironmentBatch(dr_model, std::span(&dr_box, 1));
}

namespace {

class RepairBoxGrid
{
 public:
  explicit RepairBoxGrid(const std::vector<PlanarRect>& rects)
      : _bounds(rects.front()), _side(static_cast<size_t>(std::ceil(std::sqrt(rects.size())))), _buckets(_side * _side)
  {
    for (const auto& rect : rects) {
      _bounds.set_ll(std::min(_bounds.get_ll_x(), rect.get_ll_x()), std::min(_bounds.get_ll_y(), rect.get_ll_y()));
      _bounds.set_ur(std::max(_bounds.get_ur_x(), rect.get_ur_x()), std::max(_bounds.get_ur_y(), rect.get_ur_y()));
    }
    _step_x = (int64_t(_bounds.get_ur_x()) - _bounds.get_ll_x()) / _side + 1;
    _step_y = (int64_t(_bounds.get_ur_y()) - _bounds.get_ll_y()) / _side + 1;
    for (size_t i = 0; i < rects.size(); ++i) {
      for (size_t x = bucketX(rects[i].get_ll_x()); x <= bucketX(rects[i].get_ur_x()); ++x) {
        for (size_t y = bucketY(rects[i].get_ll_y()); y <= bucketY(rects[i].get_ur_y()); ++y) {
          _buckets[x * _side + y].push_back(i);
        }
      }
    }
  }

  const std::vector<size_t>& at(const PlanarCoord& coord) const { return _buckets[bucketX(coord.get_x()) * _side + bucketY(coord.get_y())]; }

  bool contains(const PlanarCoord& coord) const { return RTUTIL.isInside(_bounds, coord); }
  bool overlaps(const PlanarRect& rect) const { return RTUTIL.isClosedOverlap(_bounds, rect); }

  template <typename Visit>
  void forCandidates(const PlanarRect& rect, Visit visit) const
  {
    if (!RTUTIL.hasRegularRect(rect, _bounds)) {
      return;
    }
    const auto clipped = RTUTIL.getRegularRect(rect, _bounds);
    const size_t x_hi = bucketX(clipped.get_ur_x());
    const size_t y_hi = bucketY(clipped.get_ur_y());
    for (size_t x = bucketX(clipped.get_ll_x()); x <= x_hi; ++x) {
      for (size_t y = bucketY(clipped.get_ll_y()); y <= y_hi; ++y) {
        for (size_t i : _buckets[x * _side + y]) {
          visit(i);
        }
      }
    }
  }

 private:
  size_t bucketX(int32_t x) const { return (int64_t(x) - _bounds.get_ll_x()) / _step_x; }
  size_t bucketY(int32_t y) const { return (int64_t(y) - _bounds.get_ll_y()) / _step_y; }

  PlanarRect _bounds;
  size_t _side;
  int64_t _step_x;
  int64_t _step_y;
  std::vector<std::vector<size_t>> _buckets;
};

}  // namespace

int32_t DetailedRouter::getMaxViaShapeReach()
{
  int32_t reach = 0;
  const auto include = [&](const PlanarRect& rect) {
    reach = std::max({reach, std::abs(rect.get_ll_x()), std::abs(rect.get_ll_y()), std::abs(rect.get_ur_x()), std::abs(rect.get_ur_y())});
  };
  for (auto& layer : RTDM.getDatabase().get_layer_via_master_list()) {
    for (auto& master : layer) {
      include(master.get_above_enclosure());
      include(master.get_below_enclosure());
      for (const auto& cut : master.get_cut_shape_list()) {
        include(cut);
      }
    }
  }
  return reach;
}

std::vector<int32_t> DetailedRouter::collectRepairWaveNets(DRModel& dr_model, std::span<DRBox> boxes)
{
  if (boxes.empty()) {
    return {};
  }
  std::vector<PlanarRect> rects;
  rects.reserve(boxes.size());
  for (auto& box : boxes) {
    rects.push_back(box.get_box_rect().get_real_rect());
  }
  const RepairBoxGrid grid(rects);
  auto& result = dr_model.get_curr_result();
  std::vector<int32_t> candidates;
  const auto collect = [&](const auto& nets, auto overlaps) {
    using Entry = typename std::remove_reference_t<decltype(nets)>::value_type;
    std::vector<const Entry*> jobs;
    jobs.reserve(nets.size());
    for (const auto& entry : nets) {
      if (!entry.second.empty()) {
        jobs.push_back(&entry);
      }
    }
    std::vector<uint8_t> selected(jobs.size());
#pragma omp parallel for schedule(dynamic, 64)
    for (size_t i = 0; i < jobs.size(); ++i) {
      selected[i] = std::ranges::any_of(jobs[i]->second, overlaps);
    }
    for (size_t i = 0; i < jobs.size(); ++i) {
      if (selected[i]) {
        candidates.push_back(jobs[i]->first);
      }
    }
  };
  collect(result.get_net_detailed_result_map(), [&](const auto& segment) {
    const auto& a = segment.get_first();
    const auto& b = segment.get_second();
    const PlanarRect bounds(std::min(a.get_x(), b.get_x()), std::min(a.get_y(), b.get_y()), std::max(a.get_x(), b.get_x()), std::max(a.get_y(), b.get_y()));
    bool overlaps = false;
    grid.forCandidates(bounds, [&](size_t i) { overlaps |= RTUTIL.isClosedOverlap(rects[i], bounds); });
    return overlaps;
  });
  collect(result.get_net_detailed_patch_map(), [&](const auto& patch) {
    const auto center = patch.get_real_rect().getMidPoint();
    return grid.contains(center) && std::ranges::any_of(grid.at(center), [&](size_t i) { return RTUTIL.isInside(rects[i], center); });
  });
  std::ranges::sort(candidates);
  candidates.erase(std::unique(candidates.begin(), candidates.end()), candidates.end());
  return candidates;
}

void DetailedRouter::splitRepairBoxResultBatch(DRModel& dr_model, std::span<DRBox> dr_box_list, const std::vector<int32_t>* candidates)
{
  if (dr_box_list.empty()) {
    return;
  }
  auto& model_result = dr_model.get_curr_result();
  model_result.bumpGeometryVersion();
  model_result.invalidateFullRouteViolations();
  std::vector<PlanarRect> rects;
  rects.reserve(dr_box_list.size());
  for (auto& box : dr_box_list) {
    box.invalidateDRCCacheOwn();
    rects.push_back(box.get_box_rect().get_real_rect());
  }
  const RepairBoxGrid grid(rects);
  std::vector<std::mutex> locks(dr_box_list.size());
  const auto split = [&](auto& nets, auto midpoint, auto get_owned) {
    using List = typename std::remove_reference_t<decltype(nets)>::mapped_type;
    std::vector<std::pair<int32_t, List*>> jobs;
    jobs.reserve(candidates ? candidates->size() : nets.size());
    visitNetEntries(nets, candidates, [&](int32_t net, auto& list) { jobs.emplace_back(net, &list); });
#pragma omp parallel for schedule(dynamic, 64)
    for (size_t k = 0; k < jobs.size(); ++k) {
      auto [net, list] = jobs[k];
      auto retained = list->begin();
      for (auto item = list->begin(); item != list->end(); ++item) {
        const auto center = midpoint(*item);
        bool moved = false;
        if (grid.contains(center)) {
          // Visit boxes in index order so a midpoint on a shared boundary has one deterministic owner.
          for (size_t i : grid.at(center)) {
            if (RTUTIL.isInside(rects[i], center)) {
              std::lock_guard lock(locks[i]);
              get_owned(dr_box_list[i].get_curr_result())[net].push_back(std::move(*item));
              moved = true;
              break;
            }
          }
        }
        if (!moved) {
          if (retained != item) {
            *retained = std::move(*item);
          }
          ++retained;
        }
      }
      list->erase(retained, list->end());
    }
    for (auto [net, list] : jobs) {
      if (list->empty()) {
        nets.erase(net);
      }
    }
  };
  split(
      model_result.get_net_detailed_result_map(),
      [](const auto& segment) {
        const auto& a = segment.get_first();
        const auto& b = segment.get_second();
        return PlanarCoord((a.get_x() + b.get_x()) / 2, (a.get_y() + b.get_y()) / 2);
      },
      [](DRBoxResult& result) -> auto& { return result.get_net_own_result_map(); });
  split(
      model_result.get_net_detailed_patch_map(), [](const auto& patch) { return patch.get_real_rect().getMidPoint(); },
      [](DRBoxResult& result) -> auto& { return result.get_net_own_patch_map(); });
}

void DetailedRouter::buildRepairNetEnvironmentBatch(DRModel& dr_model, std::span<DRBox> dr_box_list, int32_t minimum_halo, bool exact_query)
{
  if (dr_box_list.empty()) {
    return;
  }
  auto& database = RTDM.getDatabase();
  const auto& die = database.get_die().get_real_rect();
  const int32_t distance = std::max(minimum_halo, database.get_detection_distance());
  const int32_t via_reach = getMaxViaShapeReach();
  const auto& routing_layers = database.get_routing_layer_list();
  std::vector<PlanarRect> queries;
  queries.reserve(dr_box_list.size());
  for (auto& box : dr_box_list) {
    box.invalidateDRCCache();
    const auto& rect = box.get_box_rect().get_real_rect();
    queries.push_back(exact_query ? rect : RTUTIL.getRegularRect(RTUTIL.getEnlargedRect(rect, distance), die));
  }
  const RepairBoxGrid grid(queries);
  std::vector<std::mutex> locks(dr_box_list.size());
  auto& result = dr_model.get_curr_result();
  const auto collect = [&](auto& nets, auto gather, auto env_map) {
    using Entry = typename std::remove_reference_t<decltype(nets)>::value_type;
    std::vector<Entry*> jobs;
    jobs.reserve(nets.size());
    for (auto& entry : nets) {
      if (!entry.second.empty()) {
        jobs.push_back(&entry);
      }
    }
#pragma omp parallel
    {
      std::vector<size_t> matches;
#pragma omp for schedule(dynamic, 64)
      for (size_t k = 0; k < jobs.size(); ++k) {
        auto& [net, geometry] = *jobs[k];
        for (auto& item : geometry) {
          matches.clear();
          gather(net, item, [&](const PlanarRect& shape) {
            grid.forCandidates(shape, [&](size_t i) {
              const bool overlaps = exact_query || minimum_halo > 0 ? RTUTIL.isClosedOverlap(queries[i], shape) : RTUTIL.isOpenOverlap(queries[i], shape);
              if (overlaps) {
                matches.push_back(i);
              }
            });
          });
          std::ranges::sort(matches);
          for (size_t i : std::ranges::subrange(matches.begin(), std::unique(matches.begin(), matches.end()))) {
            std::lock_guard lock(locks[i]);
            env_map(dr_box_list[i])[net].push_back(&item);
          }
        }
      }
    }
  };
  collect(
      result.get_net_detailed_result_map(),
      [&](int32_t net, auto& segment, auto add_shape) {
        const auto& a = segment.get_first();
        const auto& b = segment.get_second();
        if (a.get_layer_idx() == b.get_layer_idx()) {
          add_shape(RTUTIL.getEnlargedRect(a, b, routing_layers[a.get_layer_idx()].get_min_width() / 2));
        } else if (grid.overlaps(RTUTIL.getEnlargedRect(a, a, via_reach))) {
          for (const auto& shape : RTDM.getNetDetailedShapeList(net, segment)) {
            add_shape(shape.get_rect());
          }
        }
      },
      [](DRBox& box) -> auto& { return box.get_net_env_result_map(); });
  collect(
      result.get_net_detailed_patch_map(), [](int32_t, const auto& patch, auto add_shape) { add_shape(patch.get_real_rect()); },
      [](DRBox& box) -> auto& { return box.get_net_env_patch_map(); });
}

void DetailedRouter::buildRepairRouteViolation(DRModel& dr_model, DRBox& dr_box)
{
  PlanarRect& box_rect = dr_box.get_box_rect().get_real_rect();
  std::vector<Violation>& box_violation_list = dr_box.get_curr_result().get_route_violation_list();
  for (Violation& violation : dr_model.get_curr_result().get_route_violation_list()) {
    bool is_inside = RTUTIL.isInside(box_rect, violation.get_violation_shape().get_real_rect().getMidPoint());
    if (is_inside) {
      box_violation_list.push_back(violation);
    }
  }
}

void DetailedRouter::updateRepairDRModel(DRModel& dr_model, DRBoxResult& box_result)
{
  DRModelResult& model_result = dr_model.get_curr_result();
  if (!box_result.get_net_own_result_map().empty() || !box_result.get_net_own_patch_map().empty()) {
    model_result.bumpGeometryVersion();
    model_result.invalidateFullRouteViolations();
  }
  for (auto& [net_idx, segment_list] : box_result.get_net_own_result_map()) {
    std::vector<Segment<LayerCoord>>& model_segment_list = model_result.get_net_detailed_result_map()[net_idx];
    model_segment_list.insert(model_segment_list.end(), std::make_move_iterator(segment_list.begin()), std::make_move_iterator(segment_list.end()));
  }
  for (auto& [net_idx, patch_list] : box_result.get_net_own_patch_map()) {
    std::vector<EXTLayerRect>& model_patch_list = model_result.get_net_detailed_patch_map()[net_idx];
    model_patch_list.insert(model_patch_list.end(), std::make_move_iterator(patch_list.begin()), std::make_move_iterator(patch_list.end()));
  }
  box_result.get_net_own_result_map().clear();
  box_result.get_net_own_patch_map().clear();
}

namespace {

struct PatchBoxPlan
{
  std::vector<PlanarRect> boxes;
  std::vector<std::vector<Violation>> box_violations;
  size_t oversized_merged_count = 0;
  size_t tiled_box_count = 0;
  int32_t max_box_x = 0;
  int32_t max_box_y = 0;
};

PatchBoxPlan buildFinalPatchBoxPlan(const std::vector<Violation>& min_area_violation_list, int32_t expand_size)
{
  PatchBoxPlan plan;
  auto& database = RTDM.getDatabase();
  const auto& gcell_map = database.get_gcell_map();
  if (gcell_map.empty() || min_area_violation_list.empty()) {
    return plan;
  }

  auto& gcell_axis = database.get_gcell_axis();
  const auto& routing_layers = database.get_routing_layer_list();
  const int32_t gcell_x_size = gcell_map.get_x_size();
  const int32_t gcell_y_size = gcell_map.get_y_size();
  const int64_t manufacture_grid = database.get_manufacture_grid();
  const int64_t dist = std::max<int64_t>(0, database.get_detection_distance());
  constexpr int64_t kTargetTileTracks = 192;
  constexpr int32_t kDefaultCoreGCells = 12;
  constexpr int32_t kMaxCoreGCells = 64;
  constexpr size_t kTargetViolationsPerTile = 64;
  const int32_t margin = 2 * expand_size + 2;
  const auto core_bounds = [&](bool x_axis, int32_t gcell_size) {
    const auto track_grids = [x_axis](const RoutingLayer& layer) -> const auto& { return x_axis ? layer.getXTrackGridList() : layer.getYTrackGridList(); };
    const auto& config = RTDM.getConfig();
    const int32_t bottom = std::max(0, config.bottom_routing_layer_idx);
    const int32_t top = std::min(config.top_routing_layer_idx, static_cast<int32_t>(routing_layers.size()) - 1);
    bool has_tracks = false;
    int64_t min_gcell = std::numeric_limits<int64_t>::max();
    int64_t max_tracks = 1;
    int32_t previous = -1;
    for (int32_t index : {0, gcell_size / 2, gcell_size - 1}) {
      if (index == previous) {
        continue;
      }
      previous = index;
      const auto rect = RTUTIL.getRealRectByGCell(x_axis ? index : 0, x_axis ? 0 : index, gcell_axis);
      int64_t lo = x_axis ? rect.get_ll_x() : rect.get_ll_y();
      int64_t hi = x_axis ? rect.get_ur_x() : rect.get_ur_y();
      if (hi > lo) {
        min_gcell = std::min(min_gcell, hi - lo);
      }
      if (manufacture_grid > 0) {
        lo += (manufacture_grid - lo % manufacture_grid) % manufacture_grid;
        hi -= (hi % manufacture_grid + manufacture_grid) % manufacture_grid;
      }
      if (lo > hi) {
        continue;
      }
      for (int32_t z = bottom; z <= top; ++z) {
        const auto& grids = track_grids(routing_layers[z]);
        if (!grids.empty()) {
          has_tracks = true;
          auto coords = RTUTIL.getScaleList(static_cast<int32_t>(lo), static_cast<int32_t>(hi), grids);
          sortUniqueAxis(coords);
          max_tracks = std::max<int64_t>(max_tracks, coords.size());
        }
      }
    }
    if (min_gcell == std::numeric_limits<int64_t>::max()) {
      min_gcell = 1;
    }
    const int64_t halo_gcells = dist > 0 ? std::max<int64_t>(1, (2 * dist + min_gcell - 1) / min_gcell) : 0;
    const int32_t min_core = static_cast<int32_t>(std::max<int64_t>(2LL * expand_size + halo_gcells + 1, 4LL * expand_size));
    const int32_t phys_core
        = has_tracks
              ? static_cast<int32_t>(std::clamp<int64_t>((kTargetTileTracks + max_tracks / 2) / max_tracks, min_core, std::max(min_core, kMaxCoreGCells)))
              : std::max(min_core, kDefaultCoreGCells);
    return std::pair{min_core, phys_core};
  };
  const auto [min_core_x, phys_core_x] = core_bounds(true, gcell_x_size);
  const auto [min_core_y, phys_core_y] = core_bounds(false, gcell_y_size);
  plan.max_box_x = phys_core_x + margin;
  plan.max_box_y = phys_core_y + margin;

  const auto merged_boxes = buildRepairBoxRects(min_area_violation_list, expand_size);
  using Entry = std::pair<BGRectInt, size_t>;
  std::vector<Entry> entries;
  entries.reserve(merged_boxes.size());
  for (size_t i = 0; i < merged_boxes.size(); ++i) {
    entries.emplace_back(RTUTIL.convertToBGRectInt(merged_boxes[i]), i);
  }
  const bgi::rtree<Entry, bgi::quadratic<16>> box_index(entries.begin(), entries.end());

  std::vector<PlanarRect> violation_rects;
  violation_rects.reserve(min_area_violation_list.size());
  std::vector<std::vector<size_t>> merged_violations(merged_boxes.size());
  for (size_t i = 0; i < min_area_violation_list.size(); ++i) {
    const auto& shape = min_area_violation_list[i].get_violation_shape();
    const auto& rect = violation_rects.emplace_back(RTUTIL.getClosedGCellGridRect(shape.get_real_rect(), gcell_axis));
    const auto bounds = RTUTIL.convertToBGRectInt(rect);
    size_t owner = merged_boxes.size();
    for (auto hit = box_index.qbegin(bgi::intersects(bounds)); hit != box_index.qend(); ++hit) {
      if (RTUTIL.isInside(merged_boxes[hit->second], rect)) {
        owner = std::min(owner, hit->second);
      }
    }
    if (owner == merged_boxes.size()) {
      RTLOG.error(Loc::current(), "Minimum-area violation has no merged patch box at index ", i);
    }
    merged_violations[owner].push_back(i);
  }

  const auto emit_box = [&](const PlanarRect& box, const std::vector<size_t>& indices) {
    plan.boxes.push_back(box);
    auto& violations = plan.box_violations.emplace_back();
    violations.reserve(indices.size());
    for (size_t i : indices) {
      violations.push_back(min_area_violation_list[i]);
    }
  };
  const auto tile_bounds = [&](int32_t lo, int32_t hi, int32_t size, int32_t limit, int32_t center) -> std::pair<int32_t, int32_t> {
    lo = static_cast<int32_t>(std::max<int64_t>(0, static_cast<int64_t>(lo) - expand_size));
    hi = static_cast<int32_t>(std::min<int64_t>(size - 1, static_cast<int64_t>(hi) + expand_size));
    if (hi - lo + 1 > limit) {
      lo = std::clamp(center - limit / 2, 0, size - limit);
      hi = lo + limit - 1;
    }
    return {lo, hi};
  };
  for (size_t m_idx = 0; m_idx < merged_boxes.size(); ++m_idx) {
    const auto& box = merged_boxes[m_idx];
    const auto& indices = merged_violations[m_idx];
    if (indices.empty()) {
      continue;
    }
    const int32_t box_w = box.getXSpan() + 1;
    const int32_t box_h = box.getYSpan() + 1;
    if ((box_w <= min_core_x && box_h <= min_core_y)
        || (box_w <= plan.max_box_x && box_h <= plan.max_box_y && indices.size() <= 2 * kTargetViolationsPerTile)) {
      emit_box(box, indices);
      continue;
    }

    ++plan.oversized_merged_count;
    const double box_area = std::max(1.0, static_cast<double>(box_w) * static_cast<double>(box_h));
    const double rho = static_cast<double>(indices.size()) / box_area;
    const int32_t density_core = static_cast<int32_t>(std::floor(std::sqrt(static_cast<double>(kTargetViolationsPerTile) / std::max(rho, 1e-12))));
    const int32_t core_x = std::clamp(density_core, min_core_x, phys_core_x);
    const int32_t core_y = std::clamp(density_core, min_core_y, phys_core_y);
    const int32_t tile_limit_x = core_x + margin;
    const int32_t tile_limit_y = core_y + margin;
    std::map<std::pair<int32_t, int32_t>, std::vector<size_t>> buckets;
    for (size_t i : indices) {
      const auto& rect = violation_rects[i];
      const int32_t mid_gx = rect.get_ll_x() + rect.getXSpan() / 2;
      const int32_t mid_gy = rect.get_ll_y() + rect.getYSpan() / 2;
      buckets[{(mid_gx - box.get_ll_x()) / core_x, (mid_gy - box.get_ll_y()) / core_y}].push_back(i);
    }
    for (const auto& [tile, tile_indices] : buckets) {
      auto grid = violation_rects[tile_indices.front()];
      for (size_t i : tile_indices) {
        ids::extendRegionBounds(grid, violation_rects[i]);
      }
      const int32_t center_x = box.get_ll_x() + tile.first * core_x + core_x / 2;
      const int32_t center_y = box.get_ll_y() + tile.second * core_y + core_y / 2;
      const auto [ll_x, ur_x] = tile_bounds(grid.get_ll_x(), grid.get_ur_x(), gcell_x_size, tile_limit_x, center_x);
      const auto [ll_y, ur_y] = tile_bounds(grid.get_ll_y(), grid.get_ur_y(), gcell_y_size, tile_limit_y, center_y);
      emit_box(PlanarRect(ll_x, ll_y, ur_x, ur_y), tile_indices);
      ++plan.tiled_box_count;
    }
  }
  return plan;
}

}  // namespace

void DetailedRouter::patchFinalMinArea(DRModel& dr_model, const DRMiddleRepairScope* scope, const std::function<void(int32_t)>& before_patch)
{
  Monitor monitor;
  RTLOG.info(Loc::current(), "Starting...");

  std::vector<Violation> min_area_violation_list;
  for (const Violation& violation : dr_model.get_curr_result().get_route_violation_list()) {
    if (violation.get_violation_type() == ViolationType::kMinimumArea
        && touchesMiddleRepairScope(dr_model, violation.get_violation_shape().get_real_rect(), scope)) {
      min_area_violation_list.push_back(violation);
    }
  }
  if (min_area_violation_list.empty()) {
    RTLOG.info(Loc::current(), "Completed", monitor.getStatsInfo());
    return;
  }

  constexpr int32_t expand_size = 1;
  const auto plan = buildFinalPatchBoxPlan(deduplicatePhysicalViolations(min_area_violation_list), expand_size);
  if (plan.oversized_merged_count > 0) {
    RTLOG.info(Loc::current(), "Tiled ", plan.oversized_merged_count, " oversized or dense minimum-area boxes into ", plan.tiled_box_count,
               " bounded tiles (limit ", plan.max_box_x, "x", plan.max_box_y, " GCells)");
  }
  const auto& patch_box_rect_list = plan.boxes;
  const auto& box_violations = plan.box_violations;
  std::vector<std::vector<size_t>> patch_box_wave_list = buildPatchBoxWaveList(patch_box_rect_list);
  RTLOG.info(Loc::current(), "Patching ", patch_box_rect_list.size(), " minimum-area boxes in ", patch_box_wave_list.size(), " waves with ", expand_size,
             " GCell expansion");

  const bool regional = dr_model.get_dr_net_list().size() > kDRMegaNetThreshold;
  std::vector<PlanarRect> modified_rects;
  size_t new_patch_num = 0;
  for (std::vector<size_t>& patch_box_idx_list : patch_box_wave_list) {
    std::vector<DRBoxResult> box_result_list(patch_box_idx_list.size());
    std::vector<DRBox> boxes(patch_box_idx_list.size());
    for (size_t box_pos = 0; box_pos < boxes.size(); ++box_pos) {
      const size_t box_idx = patch_box_idx_list[box_pos];
      initRepairDRBox(dr_model, boxes[box_pos], patch_box_rect_list[box_idx], dr_model.get_iter(), static_cast<int32_t>(box_idx));
    }
    // Original segments and patches remain in the model and are borrowed for the wave.
    buildRepairNetEnvironmentBatch(dr_model, boxes);
#pragma omp parallel for schedule(dynamic, 1)
    for (size_t box_pos = 0; box_pos < boxes.size(); ++box_pos) {
      DRBox& dr_box = boxes[box_pos];
      const auto& violations = box_violations[patch_box_idx_list[box_pos]];
      buildFinalPatchBox(dr_model, dr_box, violations);
      if (!dr_box.get_dr_task_list().empty()) {
        buildFixedRect(dr_box);
        dr_box.get_env_shape_index().clear();
        dr_box.get_routed_shape_index().clear();
        patchFinalMinArea(dr_box, violations);
      }
      box_result_list[box_pos] = std::move(dr_box.get_curr_result());
      freeDRBox(dr_box);
    }
    for (size_t box_pos = 0; box_pos < box_result_list.size(); ++box_pos) {
      DRBoxResult& box_result = box_result_list[box_pos];
      const size_t previous_patch_num = new_patch_num;
      for (const auto& [net_idx, patch_list] : box_result.get_net_own_patch_map()) {
        new_patch_num += patch_list.size();
        if (before_patch && !patch_list.empty()) {
          before_patch(net_idx);
        }
      }
      if (regional && new_patch_num > previous_patch_num) {
        for (const auto& [net_idx, patches] : box_result.get_net_own_patch_map()) {
          for (const auto& patch : patches) {
            modified_rects.push_back(patch.get_real_rect());
          }
        }
      }
      updateRepairDRModel(dr_model, box_result);
    }
  }

  if (new_patch_num > 0) {
    if (regional) {
      updateViolationForRegions(dr_model, modified_rects);
    } else {
      updateViolation(dr_model);
    }
  }

  RTLOG.info(Loc::current(), "Completed", monitor.getStatsInfo());
}

namespace {

bool isSameNetSpacing(const Violation& violation)
{
  const auto type = violation.get_violation_type();
  return violation.get_is_routing() && violation.get_violation_net_set().size() == 1 && *violation.get_violation_net_set().begin() >= 0
         && (type == ViolationType::kParallelRunLengthSpacing || type == ViolationType::kNotchSpacing);
}

bool improvesSpacingPatch(const std::vector<Violation>& before, const std::vector<Violation>& after)
{
  if (after.size() >= before.size()) {
    return false;
  }
  std::map<std::pair<ViolationType, bool>, size_t> remaining;
  for (const auto& violation : before) {
    ++remaining[{violation.get_violation_type(), violation.get_violation_net_set().size() > 1}];
  }
  for (const auto& violation : after) {
    auto& count = remaining[{violation.get_violation_type(), violation.get_violation_net_set().size() > 1}];
    if (count == 0) {
      return false;
    }
    --count;
  }
  return true;
}

std::vector<PlanarRect> getSpacingFillCandidates(const PlanarRect& marker, int32_t min_width, int32_t grid, const PlanarRect& die, const PlanarRect& box,
                                                 const std::set<PlanarRect, CmpPlanarRectByXASC>& metal)
{
  std::set<PlanarRect, CmpPlanarRectByXASC> candidates;
  const auto add = [&](const PlanarRect& rect) {
    const auto snapped = snapOutwardToGrid(rect, grid, die);
    if (snapped.getXSpan() > 0 && snapped.getYSpan() > 0 && RTUTIL.isInside(box, snapped)) {
      candidates.insert(snapped);
    }
  };
  const auto expand_axis = [min_width](int32_t lo, int32_t hi) {
    std::vector<std::pair<int32_t, int32_t>> bounds{{lo, hi}};
    const int64_t missing = int64_t{min_width} - (int64_t{hi} - lo);
    if (missing > 0) {
      for (const int64_t grow_lo : {int64_t{0}, missing, missing / 2}) {
        const int64_t lower = int64_t{lo} - grow_lo;
        const int64_t upper = int64_t{hi} + missing - grow_lo;
        if (lower >= std::numeric_limits<int32_t>::min() && upper <= std::numeric_limits<int32_t>::max()) {
          bounds.emplace_back(lower, upper);
        }
      }
    }
    return bounds;
  };
  const auto add_variants = [&](const PlanarRect& rect) {
    for (const auto& [ll_x, ur_x] : expand_axis(rect.get_ll_x(), rect.get_ur_x())) {
      for (const auto& [ll_y, ur_y] : expand_axis(rect.get_ll_y(), rect.get_ur_y())) {
        add({ll_x, ll_y, ur_x, ur_y});
      }
    }
  };
  const int32_t half_width = std::max(grid, min_width / 2);
  for (const int32_t x_pad : {0, half_width}) {
    for (const int32_t y_pad : {0, half_width}) {
      add_variants({marker.get_ll_x() - x_pad, marker.get_ll_y() - y_pad, marker.get_ur_x() + x_pad, marker.get_ur_y() + y_pad});
    }
  }

  for (const auto& a : metal) {
    for (const auto& b : metal) {
      const int32_t ll_x = std::max({a.get_ll_x(), b.get_ll_x(), marker.get_ll_x()});
      const int32_t ur_x = std::min({a.get_ur_x(), b.get_ur_x(), marker.get_ur_x()});
      if (ll_x < ur_x && a.get_ur_y() < b.get_ll_y() && a.get_ur_y() <= marker.get_ur_y() && marker.get_ll_y() <= b.get_ll_y()) {
        add_variants({ll_x, a.get_ur_y(), ur_x, b.get_ll_y()});
      }
      const int32_t ll_y = std::max({a.get_ll_y(), b.get_ll_y(), marker.get_ll_y()});
      const int32_t ur_y = std::min({a.get_ur_y(), b.get_ur_y(), marker.get_ur_y()});
      if (ll_y < ur_y && a.get_ur_x() < b.get_ll_x() && a.get_ur_x() <= marker.get_ur_x() && marker.get_ll_x() <= b.get_ll_x()) {
        add_variants({a.get_ur_x(), ll_y, b.get_ll_x(), ur_y});
      }
    }
  }
  std::erase_if(candidates, [&](const PlanarRect& candidate) {
    return std::ranges::none_of(metal, [&](const PlanarRect& rect) {
      const auto overlap_x = int64_t{std::min(rect.get_ur_x(), candidate.get_ur_x())} - std::max(rect.get_ll_x(), candidate.get_ll_x());
      const auto overlap_y = int64_t{std::min(rect.get_ur_y(), candidate.get_ur_y())} - std::max(rect.get_ll_y(), candidate.get_ll_y());
      return overlap_x >= 0 && overlap_y >= 0 && (overlap_x > 0 || overlap_y > 0);
    });
  });
  constexpr size_t kMaxSpacingFillCandidates = 64;
  std::vector<PlanarRect> ranked(std::min(candidates.size(), kMaxSpacingFillCandidates));
  const auto rank = [](const PlanarRect& rect) {
    return std::tuple{int64_t{rect.getXSpan()} * rect.getYSpan(), rect.get_ll_x(), rect.get_ll_y(), rect.get_ur_x(), rect.get_ur_y()};
  };
  std::ranges::partial_sort_copy(candidates, ranked, {}, rank, rank);
  return ranked;
}

}  // namespace

void DetailedRouter::patchFinalSameNetSpacing(DRBox& dr_box, const std::vector<Violation>& violations)
{
  auto& database = RTDM.getDatabase();
  const auto& die = database.get_die().get_real_rect();
  const auto& box = dr_box.get_box_rect().get_real_rect();
  const int32_t grid = database.get_manufacture_grid();
  const int32_t detection_distance = database.get_detection_distance();
  if (grid <= 0) {
    return;
  }
  initDRCCache(dr_box);
  auto& cache = dr_box.get_drc_cache();
  ids::RVClusterCache cluster_cache;
  ids::VerificationOptions options;
  options.max_threads = 1;
  options.env_cache_key = cache.env_cache_key;
  options.cluster_cache = &cluster_cache;
  for (const auto& violation : violations) {
    const int32_t net = *violation.get_violation_net_set().begin();
    const auto& marker = violation.get_violation_shape();
    const int32_t layer = marker.get_layer_idx();
    const int32_t width = database.get_routing_layer_list()[layer].get_min_width();
    const std::set<int32_t> checked_nets{net};
    refreshDRCCacheOwn(dr_box);
    auto shapes = cache.buildResultShapeList();
    const auto check = [&](const PlanarRect& bounds) {
      return deduplicatePhysicalViolations(RTDE.getViolationList(cache.env_ids_shapes, shapes, checked_nets, {},
                                                                 {LayerRect(RTUTIL.getEnlargedRect(bounds, detection_distance), layer)}, DEProcType::kGet,
                                                                 DENetType::kPatchHybrid, &options));
    };
    const auto exact_markers = check(marker.get_real_rect());
    for (const auto& exact : exact_markers) {
      const auto& shape = exact.get_violation_shape();
      const auto& rect = shape.get_real_rect();
      if (!isSameNetSpacing(exact) || exact.get_violation_net_set() != checked_nets || shape.get_layer_idx() != layer
          || !RTUTIL.isClosedOverlap(rect, marker.get_real_rect())) {
        continue;
      }
      const auto vicinity = RTUTIL.getEnlargedRect(rect, std::max(width, exact.get_required_size()));
      std::set<PlanarRect, CmpPlanarRectByXASC> metal;
      for (const auto* geometry : {&cache.env_ids_shapes, &shapes}) {
        for (const auto& item : *geometry) {
          if (item.is_routing && item.layer_idx == layer && item.net_idx == net) {
            const PlanarRect metal_rect(item.ll_x, item.ll_y, item.ur_x, item.ur_y);
            if (RTUTIL.isClosedOverlap(metal_rect, vicinity)) {
              metal.insert(metal_rect);
            }
          }
        }
      }

      const auto candidates = getSpacingFillCandidates(rect, width, grid, die, box, metal);
      if (candidates.empty()) {
        continue;
      }
      auto bounds = rect;
      for (const auto& candidate : candidates) {
        ids::extendRegionBounds(bounds, candidate);
      }
      const auto before = check(bounds);
      std::optional<PlanarRect> best;
      auto best_score = std::pair{before.size(), std::numeric_limits<int64_t>::max()};
      shapes.emplace_back();
      for (const auto& candidate : candidates) {
        shapes.back() = RTI.getIDSShape(net, LayerRect(candidate, layer), true);
        const auto after = check(bounds);
        const auto score = std::pair{after.size(), int64_t{candidate.getXSpan()} * candidate.getYSpan()};
        if (score < best_score && improvesSpacingPatch(before, after)) {
          best_score = score;
          best = candidate;
          if (after.empty()) {
            break;
          }
        }
      }
      shapes.pop_back();
      if (best) {
        EXTLayerRect patch;
        patch.set_layer_idx(layer);
        patch.set_real_rect(*best);
        patch.set_grid_rect(RTUTIL.getClosedGCellGridRect(*best, database.get_gcell_axis()));
        dr_box.get_curr_result().get_net_own_patch_map()[net].push_back(patch);
        dr_box.markDRCCacheNetDirty(net);
        break;
      }
    }
  }
}

void DetailedRouter::patchFinalSameNetSpacing(DRModel& dr_model, const DRMiddleRepairScope* scope, RepairSnapshot* snapshot)
{
  auto& result = dr_model.get_curr_result();
  std::vector<Violation> targets;
  const auto& region = RTDM.getDatabase().get_region_route();
  for (const auto& violation : result.get_route_violation_list()) {
    if (isSameNetSpacing(violation)) {
      const auto& shape = violation.get_violation_shape();
      if (shape.get_layer_idx() == violation.get_origin_layer_idx() && region.isActiveNet(*violation.get_violation_net_set().begin())
          && touchesMiddleRepairScope(dr_model, shape.get_real_rect(), scope)) {
        targets.push_back(violation);
      }
    }
  }
  if (targets.empty()) {
    return;
  }

  const auto plan = buildFinalPatchBoxPlan(deduplicatePhysicalViolations(targets), /*expand_size=*/1);
  for (const auto& wave : buildPatchBoxWaveList(plan.boxes)) {
    std::vector<DRBox> boxes(wave.size());
    for (size_t i = 0; i < wave.size(); ++i) {
      initRepairDRBox(dr_model, boxes[i], plan.boxes[wave[i]], dr_model.get_iter(), static_cast<int32_t>(wave[i]));
    }
    buildRepairNetEnvironmentBatch(dr_model, boxes);
    std::vector<std::exception_ptr> failures(wave.size());
#pragma omp parallel for schedule(dynamic, 1)
    for (size_t i = 0; i < wave.size(); ++i) {
      try {
        buildFixedRect(boxes[i]);
        patchFinalSameNetSpacing(boxes[i], plan.box_violations[wave[i]]);
      } catch (...) {
        failures[i] = std::current_exception();
      }
    }
    for (auto& box : boxes) {
      freeDRBox(box);
    }
    for (const auto& failure : failures) {
      if (failure) {
        std::rethrow_exception(failure);
      }
    }

    std::map<int32_t, std::optional<size_t>> old_sizes;
    std::vector<PlanarRect> modified;
    auto& patches = result.get_net_detailed_patch_map();
    for (auto& box : boxes) {
      for (const auto& [net, added] : box.get_curr_result().get_net_own_patch_map()) {
        if (!old_sizes.contains(net)) {
          const auto it = patches.find(net);
          old_sizes.emplace(net, it == patches.end() ? std::nullopt : std::optional{it->second.size()});
          if (snapshot) {
            savePatchNet(*snapshot, net);
          }
        }
        for (const auto& patch : added) {
          modified.push_back(patch.get_real_rect());
        }
      }
    }
    if (modified.empty()) {
      continue;
    }

    auto before = result.get_route_violation_list();
    const auto rollback = [&] {
      for (const auto& [net, size] : old_sizes) {
        if (size) {
          patches.at(net).resize(*size);
        } else {
          patches.erase(net);
        }
      }
      result.bumpGeometryVersion();
      result.invalidateFullRouteViolations();
      result.get_route_violation_list() = std::move(before);
    };
    try {
      for (auto& box : boxes) {
        updateRepairDRModel(dr_model, box.get_curr_result());
      }
      updateViolationForRegions(dr_model, modified);
      if (!improvesSpacingPatch(deduplicatePhysicalViolations(before), deduplicatePhysicalViolations(result.get_route_violation_list()))) {
        rollback();
      }
    } catch (...) {
      rollback();
      throw;
    }
  }
}

std::vector<std::vector<size_t>> DetailedRouter::buildPatchBoxWaveList(const std::vector<PlanarRect>& patch_box_rect_list)
{
  auto& database = RTDM.getDatabase();
  auto& gcell_axis = database.get_gcell_axis();
  const bool use_real_rect = !gcell_axis.get_x_grid_list().empty() && !gcell_axis.get_y_grid_list().empty();
  const int64_t wave_pad = use_real_rect ? std::max<int64_t>(1, database.get_detection_distance()) : 1;
  std::vector<std::vector<size_t>> patch_box_wave_list;
  using Point = boost::geometry::model::point<int64_t, 2, boost::geometry::cs::cartesian>;
  using Box = boost::geometry::model::box<Point>;
  using Entry = std::pair<Box, size_t>;
  bgi::rtree<Entry, bgi::quadratic<16>> assigned;
  std::vector<size_t> blocked;
  for (size_t box_idx = 0; box_idx < patch_box_rect_list.size(); ++box_idx) {
    const auto rect = use_real_rect ? RTUTIL.getRealRectByGCell(patch_box_rect_list[box_idx], gcell_axis) : patch_box_rect_list[box_idx];
    const Box bounds(Point(rect.get_ll_x() - wave_pad, rect.get_ll_y() - wave_pad), Point(rect.get_ur_x() + wave_pad, rect.get_ur_y() + wave_pad));
    blocked.clear();
    for (auto hit = assigned.qbegin(bgi::intersects(bounds)); hit != assigned.qend(); ++hit) {
      blocked.push_back(hit->second);
    }
    std::ranges::sort(blocked);
    size_t wave = 0;
    for (size_t used : blocked) {
      if (used > wave) {
        break;
      }
      wave += used == wave;
    }
    if (wave == patch_box_wave_list.size()) {
      patch_box_wave_list.emplace_back();
    }
    patch_box_wave_list[wave].push_back(box_idx);
    assigned.insert({bounds, wave});
  }
  return patch_box_wave_list;
}

void DetailedRouter::patchFinalMinArea(DRBox& dr_box, const std::vector<Violation>& min_area_violation_list)
{
  int32_t detection_distance = RTDM.getDatabase().get_detection_distance();
  std::unordered_map<int32_t, std::map<int32_t, PlanarRect>> regions_by_net;
  for (const auto& violation : min_area_violation_list) {
    if (!isBoxMinAreaViolation(dr_box, violation)) {
      continue;
    }
    const auto& shape = violation.get_violation_shape();
    const auto region = RTUTIL.getEnlargedRect(shape.get_real_rect(), detection_distance);
    for (int32_t net : violation.get_violation_net_set()) {
      auto [entry, inserted] = regions_by_net[net].emplace(shape.get_layer_idx(), region);
      if (!inserted) {
        ids::extendRegionBounds(entry->second, region);
      }
    }
  }
  for (int32_t task_idx : dr_box.get_task_order_list()) {
    DRTask* dr_task = &dr_box.get_dr_task_list()[task_idx];
    const auto& layer_region_map = regions_by_net[dr_task->get_net_idx()];
    if (layer_region_map.empty()) {
      RTLOG.error(Loc::current(), "The final minimum-area patch task has no matching violation, net_idx: ", dr_task->get_net_idx());
    }
    std::vector<LayerRect> check_region_list;
    check_region_list.reserve(layer_region_map.size());
    for (auto& [layer_idx, bbox] : layer_region_map) {
      check_region_list.emplace_back(bbox, layer_idx);
    }
    // Recheck the actual box geometry, including model patches and earlier tasks' results.
    initSinglePatchTask(dr_box, dr_task, check_region_list);
    patchDRTask(dr_box);
  }
}

void DetailedRouter::buildFinalPatchBox(DRModel& dr_model, DRBox& dr_box, const std::vector<Violation>& violation_list)
{
  PlanarRect& box_real_rect = dr_box.get_box_rect().get_real_rect();
  std::vector<DRNet>& dr_net_list = dr_model.get_dr_net_list();
  RegionRoute& region_route = RTDM.getDatabase().get_region_route();

  std::set<int32_t> patch_net_set;
  for (const Violation& violation : violation_list) {
    if (!isBoxMinAreaViolation(dr_box, violation)) {
      continue;
    }
    for (int32_t net_idx : violation.get_violation_net_set()) {
      if (net_idx == -1) {
        continue;
      }
      if (net_idx < 0 || net_idx >= static_cast<int32_t>(dr_net_list.size())) {
        RTLOG.error(Loc::current(), "The minimum-area violation has an invalid net index: ", net_idx);
      }
      if (region_route.isActiveNet(net_idx)) {
        patch_net_set.insert(net_idx);
      }
    }
  }
  for (int32_t net_idx : patch_net_set) {
    std::vector<DRTask>& dr_task_list = dr_box.get_dr_task_list();
    int32_t task_idx = static_cast<int32_t>(dr_task_list.size());
    DRTask* dr_task = &dr_task_list.emplace_back();
    dr_task->set_task_idx(task_idx);
    dr_task->set_net_idx(net_idx);
    dr_task->set_connect_type(dr_net_list[net_idx].get_connect_type());
    dr_task->set_bounding_box(box_real_rect);
    dr_box.get_task_order_list().push_back(task_idx);
  }
}

void DetailedRouter::uploadDRModel(DRModel& dr_model)
{
  auto& result = dr_model.get_curr_result();
  result.invalidateFullRouteViolations();
  result.bumpGeometryVersion();
  RTDM.getDatabase().get_net_detailed_result_map() = std::move(result.get_net_detailed_result_map());
  RTDM.getDatabase().get_net_detailed_patch_map() = std::move(result.get_net_detailed_patch_map());
  RTDM.replaceViolationRTree(result.get_route_violation_list());
}

#if 1  // update graph

void DetailedRouter::updateFixedRectToGraph(DRBox& dr_box, ChangeType change_type, int32_t net_idx, EXTLayerRect* fixed_rect, bool is_routing)
{
  NetShape net_shape(net_idx, fixed_rect->getRealLayerRect(), is_routing);
  if (is_routing && net_idx == -1) {
    if (const Obstacle* obs = RTDM.findObstacle(fixed_rect, true); obs != nullptr && obs->is_keepout_blockage()) {
      int32_t sp = 0;
      if (obs->get_min_spacing() > 0) {
        sp = obs->get_min_spacing();
      } else if (obs->get_effective_width() > 0) {
        const int32_t layer_idx = net_shape.get_layer_idx();
        if (layer_idx >= 0 && static_cast<size_t>(layer_idx) < RTDM.getDatabase().get_routing_layer_list().size()) {
          sp = RTDM.getDatabase().get_routing_layer_list()[layer_idx].getPRLSpacing(obs->get_effective_width());
        }
      }
      const std::array<std::pair<int32_t, int32_t>, 1> keepout_pairs{std::make_pair(sp, sp)};
      updateRoutingNetShapeToGraph(dr_box, change_type, net_shape, true, keepout_pairs, /*is_keepout_blockage=*/true);
      return;
    }
  }
  updateNetShapeToGraph(dr_box, change_type, net_shape, true);
}

void DetailedRouter::updateFixedRectToGraph(DRBox& dr_box, ChangeType change_type, int32_t net_idx, Segment<LayerCoord>* segment)
{
  for (NetShape& net_shape : RTDM.getNetDetailedShapeList(net_idx, *segment)) {
    updateNetShapeToGraph(dr_box, change_type, net_shape, true);
  }
}

void DetailedRouter::updateRoutedRectToGraph(DRBox& dr_box, ChangeType change_type, int32_t net_idx, Segment<LayerCoord>& segment)
{
  for (NetShape& net_shape : RTDM.getNetDetailedShapeList(net_idx, segment)) {
    updateNetShapeToGraph(dr_box, change_type, net_shape, false);
  }
}

void DetailedRouter::updateRoutedRectToGraph(DRBox& dr_box, ChangeType change_type, int32_t net_idx, EXTLayerRect& routed_rect, bool is_routing)
{
  NetShape net_shape(net_idx, routed_rect.getRealLayerRect(), is_routing);
  updateNetShapeToGraph(dr_box, change_type, net_shape, false);
}

namespace {

void penalizeViaCuts(DRBox& box, const Segment<LayerCoord>& segment, const std::map<int32_t, int32_t>& cut_to_below)
{
  const auto& first = segment.get_first();
  const auto& second = segment.get_second();
  const auto& coord = first.get_planar_coord();
  auto& graph = box.get_box_graph();
  const int32_t low = std::min(first.get_layer_idx(), second.get_layer_idx());
  const int32_t high = std::max(first.get_layer_idx(), second.get_layer_idx());
  for (int32_t below = std::max(0, low); below < high && below + 1 < graph.nz(); ++below) {
    if (std::ranges::any_of(cut_to_below, [below](const auto& entry) { return entry.second == below; })) {
      const auto lower = graph.findNodeId(below, coord.get_x(), coord.get_y());
      const auto upper = graph.findNodeId(below + 1, coord.get_x(), coord.get_y());
      constexpr auto above = DRBoxGraph::orientationIndex(Orientation::kAbove);
      if (lower == kInvalidDRNodeId || upper == kInvalidDRNodeId || graph.neighborId(lower, above) != upper)
        continue;
      graph.addViolationNumber(lower, above);
      graph.addViolationNumber(upper, above ^ 1U);
    }
  }
}

}  // namespace

void DetailedRouter::addRouteViolationToGraph(DRBox& dr_box, Violation& violation, bool allow_multi_net)
{
  const auto& nets = violation.get_violation_net_set();
  const size_t signal_net_count = nets.size() - nets.count(-1);
  if (!allow_multi_net && signal_net_count != 1) {
    return;
  }
  const auto& own_result_map = dr_box.get_curr_result().get_net_own_result_map();
  std::set<int32_t> target_net_set;
  for (int32_t net_idx : nets) {
    if (net_idx != -1 && own_result_map.contains(net_idx)) {
      target_net_set.insert(net_idx);
    }
  }
  if (target_net_set.empty()) {
    return;
  }

  LayerRect searched_rect = violation.get_violation_shape().getRealLayerRect();
  const bool routing = violation.get_origin_is_routing();
  std::map<int32_t, int32_t> cut_to_below;
  if (!routing) {
    const int32_t origin_below = violation.get_origin_layer_idx();
    if (violation.get_is_routing() && searched_rect.get_layer_idx() != origin_below) {
      return;
    }
    const auto& masters = RTDM.getDatabase().get_layer_via_master_list();
    const int32_t levels = violation.get_violation_type() == ViolationType::kDifferentLayerCutSpacing ? 2 : 1;
    for (int32_t offset = 0; offset < levels; ++offset) {
      const int64_t below = int64_t{origin_below} + offset;
      if (0 <= below && below + 1 < dr_box.get_box_graph().nz() && static_cast<size_t>(below) < masters.size()) {
        for (const ViaMaster& master : masters[below]) {
          cut_to_below.emplace(master.get_cut_layer_idx(), below);
        }
      }
    }
    if (cut_to_below.empty()) {
      return;
    }
  }

  std::vector<Segment<LayerCoord>> overlap_segment_list;
  std::vector<NetShape> shapes;
  const int32_t max_searched_times = dr_box.get_dr_iter_param()->get_all_violation_update() ? 2 : 1;
  const int32_t pitch = RTDM.getViolationPitch(violation);
  for (int32_t search = 0; search < max_searched_times; ++search) {
    searched_rect.set_rect(RTUTIL.getEnlargedRect(searched_rect, pitch));
    for (auto it = target_net_set.begin(); it != target_net_set.end();) {
      const int32_t net_idx = *it;
      bool found = false;
      for (const auto& segment : own_result_map.at(net_idx)) {
        if (!routing && segment.get_first().get_layer_idx() == segment.get_second().get_layer_idx()) {
          continue;
        }
        RTDM.getNetDetailedShapeList(net_idx, segment, shapes);
        const bool overlap = std::ranges::any_of(shapes, [&](const NetShape& shape) {
          return shape.get_is_routing() == routing
                 && (routing ? shape.get_layer_idx() == searched_rect.get_layer_idx() : cut_to_below.contains(shape.get_layer_idx()))
                 && RTUTIL.isClosedOverlap(searched_rect, shape.get_rect());
        });
        if (overlap) {
          found = true;
          if (routing) {
            overlap_segment_list.push_back(segment);
          } else {
            penalizeViaCuts(dr_box, segment, cut_to_below);
          }
        }
      }
      it = found ? target_net_set.erase(it) : std::next(it);
    }
    if (target_net_set.empty() || !RTUTIL.isInside(dr_box.get_box_rect().get_real_rect(), searched_rect)) {
      break;
    }
  }
  if (routing) {
    addRouteViolationToGraph(dr_box, searched_rect, overlap_segment_list);
  }
}

void DetailedRouter::addRouteViolationToGraph(DRBox& dr_box, LayerRect& searched_rect, std::vector<Segment<LayerCoord>>& overlap_segment_list)
{
  DRBoxGraph& graph = dr_box.get_box_graph();

  for (Segment<LayerCoord>& overlap_segment : overlap_segment_list) {
    LayerCoord& first_coord = overlap_segment.get_first();
    LayerCoord& second_coord = overlap_segment.get_second();
    if (first_coord == second_coord) {
      continue;
    }
    PlanarRect real_rect = RTUTIL.getRect(first_coord, second_coord);
    const int32_t layer_idx = searched_rect.get_layer_idx();
    const auto [lo, hi] = std::minmax({first_coord.get_layer_idx(), second_coord.get_layer_idx()});
    if (layer_idx < 0 || layer_idx >= graph.nz() || layer_idx < lo || layer_idx > hi)
      continue;
    const auto& grid = graph.layer(layer_idx);
    const auto grid_rect = Utility::getTrackGrid(real_rect, grid.x_coords, grid.y_coords);
    if (grid_rect.get_ll_x() < 0)
      continue;
    std::map<int32_t, std::set<uint32_t>> distance_node_map;
    for (int32_t x = grid_rect.get_ll_x(); x <= grid_rect.get_ur_x(); ++x) {
      for (int32_t y = grid_rect.get_ll_y(); y <= grid_rect.get_ur_y(); ++y) {
        const uint32_t id = grid.nodeId(x, y);
        const PlanarCoord coord(grid.x_coords[x], grid.y_coords[y]);
        const int32_t distance = RTUTIL.isInside(searched_rect.get_rect(), coord) ? 0 : RTUTIL.getManhattanDistance(searched_rect.getMidPoint(), coord);
        distance_node_map[distance].insert(id);
      }
    }
    std::set<uint32_t> valid_node_set;
    if (!distance_node_map[0].empty()) {
      valid_node_set = distance_node_map[0];
    } else {
      for (auto& [distance, node_set] : distance_node_map) {
        valid_node_set.insert(node_set.begin(), node_set.end());
        if (valid_node_set.size() >= 2) {
          break;
        }
      }
    }
    const Orientation orientation = RTUTIL.getOrientation(first_coord, second_coord);
    const uint8_t o = DRBoxGraph::orientationIndex(orientation);
    const uint8_t opposite = DRBoxGraph::orientationIndex(RTUTIL.getOppositeOrientation(orientation));
    for (uint32_t id : valid_node_set) {
      const LayerCoord coord = graph.getCoord(id);
      if (coord != first_coord) {
        graph.addViolationNumber(id, opposite);
        const uint32_t neighbor = graph.neighborId(id, opposite);
        if (neighbor != kInvalidDRNodeId) {
          graph.addViolationNumber(neighbor, o);
        }
      }
      if (coord != second_coord) {
        graph.addViolationNumber(id, o);
        const uint32_t neighbor = graph.neighborId(id, o);
        if (neighbor != kInvalidDRNodeId) {
          graph.addViolationNumber(neighbor, opposite);
        }
      }
    }
  }
}

void DetailedRouter::updateNetShapeToGraph(DRBox& dr_box, ChangeType change_type, NetShape& net_shape, bool is_fixed)
{
  if (net_shape.get_is_routing()) {
    updateRoutingNetShapeToGraph(dr_box, change_type, net_shape, is_fixed);
  } else {
    updateCutNetShapeToGraph(dr_box, change_type, net_shape, is_fixed);
  }
}

namespace {

template <typename UpdateRect>
void dispatchGraphNetUpdate(DRBoxGraph& graph, ChangeType change_type, int32_t net_idx, bool is_fixed, const UpdateRect& update_rect)
{
  if (change_type == ChangeType::kAdd) {
    if (is_fixed) {
      update_rect([&](uint32_t id, uint8_t o) { graph.addFixedRectNet(id, o, net_idx); });
    } else {
      update_rect([&](uint32_t id, uint8_t o) { graph.addRoutedRectNet(id, o, net_idx); });
    }
  } else if (change_type == ChangeType::kDel) {
    if (is_fixed) {
      update_rect([&](uint32_t id, uint8_t o) { graph.delFixedRectNet(id, o, net_idx); });
    } else {
      update_rect([&](uint32_t id, uint8_t o) { graph.delRoutedRectNet(id, o, net_idx); });
    }
  }
}

template <typename UpdateNet>
void updatePlanarRectEdges(const DRBoxGraph& graph, int32_t layer_idx, const PlanarRect& grid_rect, uint8_t o, const UpdateNet& update_net)
{
  if (grid_rect.get_ll_x() < 0 || grid_rect.get_ll_y() < 0 || grid_rect.isIncorrect()) {
    return;
  }
  const uint32_t row_stride = static_cast<uint32_t>(graph.layer(layer_idx).ny);
  const uint32_t stride = o == DRBoxGraph::orientationIndex(Orientation::kEast) ? row_stride : 1U;
  const uint32_t row_width = static_cast<uint32_t>(grid_rect.getYSpan()) + 1;
  uint32_t row_id = graph.nodeId(layer_idx, grid_rect.get_ll_x(), grid_rect.get_ll_y());
  const uint32_t last_row_id = graph.nodeId(layer_idx, grid_rect.get_ur_x(), grid_rect.get_ll_y());
  for (;;) {
    const uint32_t end_id = row_id + row_width;
    for (uint32_t id = row_id; id != end_id; ++id) {
      update_net(id, o);
      update_net(id + stride, o ^ 1U);
    }
    if (row_id == last_row_id) {
      break;
    }
    row_id += row_stride;
  }
}

template <typename UpdateNet>
void visitViaColumn(const DRBoxGraph& graph, int32_t below, int32_t cx, int32_t lo, int32_t hi, const UpdateNet& update_net)
{
  constexpr auto above = DRBoxGraph::orientationIndex(Orientation::kAbove);
  const auto& iface = graph.interface(below);
  for (int32_t cy = lo; cy <= hi; ++cy) {
    update_net(graph.nodeId(below, iface.lower_x[cx], iface.lower_y[cy]), above);
    update_net(graph.nodeId(below + 1, iface.upper_x[cx], iface.upper_y[cy]), above ^ 1U);
  }
}

template <typename UpdateNet>
void visitHardViaEdges(const DRBoxGraph& graph, int32_t below, bool upper, const PlanarRect& shape, int32_t spacing,
                       const std::vector<std::vector<ViaMaster>>& via_masters, const UpdateNet& update_net)
{
  if (below < 0 || below >= graph.nz() - 1 || size_t(below) >= via_masters.size() || via_masters[below].empty() || spacing < 0
      || shape.get_ll_x() >= shape.get_ur_x() || shape.get_ll_y() >= shape.get_ur_y())
    return;
  const auto& bounds = graph.viaHardObsBounds(below);
  const auto& side = upper ? bounds.upper : bounds.lower;
  if (!side.valid)
    return;

  // Each master's forbidden cross requires open overlap on one axis and a gap
  // strictly less than s on the other. Start with their common expanded bounds.
  const int64_t s = spacing;
  const int64_t x_lo = int64_t{shape.get_ll_x()} - side.min_r;
  const int64_t x_hi = int64_t{shape.get_ur_x()} - side.max_l;
  const int64_t y_lo = int64_t{shape.get_ll_y()} - side.min_t - s;
  const int64_t y_hi = int64_t{shape.get_ur_y()} - side.max_b + s;
  const auto& iface = graph.interface(below);
  const auto& xs = iface.common_x;
  const auto& ys = iface.common_y;
  const auto x_begin = std::upper_bound(xs.begin(), xs.end(), x_lo - s);
  const auto x_end = std::lower_bound(x_begin, xs.end(), x_hi + s);
  const auto y_begin = std::upper_bound(ys.begin(), ys.end(), y_lo);
  const auto y_end = std::lower_bound(y_begin, ys.end(), y_hi);
  if (y_begin == y_end)
    return;

  for (auto it = x_begin; it != x_end; ++it) {
    const int64_t x = *it;
    const bool all_overlap_x = x_lo < x && x < x_hi;
    auto first = y_begin;
    auto last = y_end;
    if (s != 0 && !all_overlap_x) {
      // Masters without x overlap require open y overlap in this column.
      int64_t lo = y_lo;
      int64_t hi = y_hi;
      for (const auto& master : via_masters[below]) {
        const auto& rect = upper ? master.get_above_enclosure() : master.get_below_enclosure();
        if (x + rect.get_ur_x() <= shape.get_ll_x() || x + rect.get_ll_x() >= shape.get_ur_x()) {
          lo = std::max(lo, int64_t{shape.get_ll_y()} - rect.get_ur_y());
          hi = std::min(hi, int64_t{shape.get_ur_y()} - rect.get_ll_y());
        }
      }
      first = std::upper_bound(y_begin, y_end, lo);
      last = std::lower_bound(first, y_end, hi);
    }
    visitViaColumn(graph, below, static_cast<int32_t>(it - xs.begin()), static_cast<int32_t>(first - ys.begin()), static_cast<int32_t>(last - ys.begin()) - 1,
                   update_net);
  }
}

template <typename UpdateNet>
void visitPlanarEdges(const DRBoxGraph& graph, int32_t layer_idx, const PlanarRect& rect, const UpdateNet& update_net)
{
  const auto& grid = graph.layer(layer_idx);
  const auto x = Utility::getTrackIndexRange(grid.x_coords, rect.get_ll_x(), rect.get_ur_x());
  const auto y = Utility::getTrackIndexRange(grid.y_coords, rect.get_ll_y(), rect.get_ur_y());
  const int32_t last_east = grid.nx - 2;
  const int32_t last_north = grid.ny - 2;
  constexpr uint8_t east = DRBoxGraph::orientationIndex(Orientation::kEast);
  constexpr uint8_t north = DRBoxGraph::orientationIndex(Orientation::kNorth);
  updatePlanarRectEdges(graph, layer_idx, PlanarRect(x[0], y[1], std::min(x[0], last_east), y[2]), east, update_net);
  updatePlanarRectEdges(graph, layer_idx, PlanarRect(x[1], y[0], x[2], std::min(y[0], last_north)), north, update_net);
  updatePlanarRectEdges(graph, layer_idx, PlanarRect(x[1], y[1], std::min(x[2], last_east), y[2]), east, update_net);
  updatePlanarRectEdges(graph, layer_idx, PlanarRect(x[1], y[1], x[2], std::min(y[2], last_north)), north, update_net);
}

}  // namespace

void DetailedRouter::updateRoutingNetShapeToGraph(DRBox& dr_box, ChangeType change_type, NetShape& net_shape, bool is_fixed)
{
  const auto spacing_pair_list = getRoutingSpacingPairList(net_shape);
  updateRoutingNetShapeToGraph(dr_box, change_type, net_shape, is_fixed, spacing_pair_list);
}

void DetailedRouter::updateRoutingNetShapeToGraph(DRBox& dr_box, ChangeType change_type, NetShape& net_shape, bool is_fixed,
                                                  std::span<const std::pair<int32_t, int32_t>> spacing_pair_list, bool is_keepout_blockage)
{
  if (!net_shape.get_is_routing()) {
    RTLOG.error(Loc::current(), "The type of net_shape is cut!");
  }
  const int32_t layer_idx = net_shape.get_layer_idx();
  const int32_t net_idx = net_shape.get_net_idx();
  const PlanarRect& shape_rect = net_shape.get_rect();
  DRBoxGraph& graph = dr_box.get_box_graph();
  if (layer_idx < 0 || layer_idx >= graph.nz()) {
    return;
  }
  const auto& routing_layer = RTDM.getDatabase().get_routing_layer_list()[layer_idx];
  const bool routing_hv = graph.layerParam(layer_idx).routing_hv;
  const int32_t half_wire_width = routing_layer.get_min_width() / 2;
  if (is_fixed && net_idx == -1) {
    const auto update_hard_obs = [&](uint32_t id, uint8_t o) {
      if (change_type == ChangeType::kAdd)
        graph.addHardObsEdge(id, o);
      else if (change_type == ChangeType::kDel)
        graph.delHardObsEdge(id, o);
    };
    const auto& via_masters = RTDM.getDatabase().get_layer_via_master_list();
    const int32_t spacing = is_keepout_blockage ? (spacing_pair_list.empty() ? 0 : spacing_pair_list.front().first) : routing_layer.getBasePRLSpacing();
    visitHardViaEdges(graph, layer_idx, false, shape_rect, spacing, via_masters, update_hard_obs);
    visitHardViaEdges(graph, layer_idx - 1, true, shape_rect, spacing, via_masters, update_hard_obs);
    if (routing_hv && half_wire_width > 0) {
      const int32_t planar_hard_expand = is_keepout_blockage ? (half_wire_width + spacing - 1) : (half_wire_width - 1);
      const auto overlap = RTUTIL.getEnlargedRect(shape_rect, planar_hard_expand);
      visitPlanarEdges(graph, layer_idx, overlap, update_hard_obs);
    }
  }

  const auto pruned_pairs = pruneRoutingSpacingPairs(spacing_pair_list);
  if (routing_hv) {
    auto planar_pairs = pruned_pairs;
    if (pruned_pairs.size() < spacing_pair_list.size()) {
      const auto& [x, y] = pruned_pairs.data() == spacing_pair_list.data() ? spacing_pair_list.back() : spacing_pair_list.front();
      const int32_t ex = half_wire_width + x - 1;
      const int32_t ey = half_wire_width + y - 1;
      // The planar track lookup can emit a predecessor edge even for an inverted rectangle.
      if (RTUTIL.getEnlargedRect(shape_rect, ex, ey, ex, ey).isIncorrect()) {
        planar_pairs = spacing_pair_list;
      }
    }
    for (const auto& [x_spacing, y_spacing] : planar_pairs) {
      int32_t enlarged_x_size = half_wire_width + x_spacing - 1;
      int32_t enlarged_y_size = half_wire_width + y_spacing - 1;
      const PlanarRect planar_enlarged_rect = RTUTIL.getEnlargedRect(shape_rect, enlarged_x_size, enlarged_y_size, enlarged_x_size, enlarged_y_size);
      updatePlanarRectToGraph(dr_box, change_type, net_idx, layer_idx, planar_enlarged_rect, is_fixed);
    }
  }
  dispatchGraphNetUpdate(graph, change_type, net_idx, is_fixed, [&](const auto& update_net) {
    const auto project = [&](int32_t below, const DRViaEnclosure& enclosure) {
      const auto& iface = graph.interface(below);
      for (const auto& [x_spacing, y_spacing] : pruned_pairs) {
        const int32_t eff_x_spacing = is_keepout_blockage ? x_spacing : std::max(x_spacing, enclosure.prl_spacing);
        const int32_t eff_y_spacing = is_keepout_blockage ? y_spacing : std::max(y_spacing, enclosure.prl_spacing);
        const int32_t dx = enclosure.half_x + eff_x_spacing - 1;
        const int32_t dy = enclosure.half_y + eff_y_spacing - 1;
        const auto range = Utility::getTrackGrid(RTUTIL.getEnlargedRect(shape_rect, dx, dy, dx, dy), iface.common_x, iface.common_y);
        for (int32_t cx = range.get_ll_x(); range.get_ll_x() >= 0 && cx <= range.get_ur_x(); ++cx)
          visitViaColumn(graph, below, cx, range.get_ll_y(), range.get_ur_y(), update_net);
      }
    };
    if (layer_idx + 1 < graph.nz()) {
      if (const auto& via = graph.interface(layer_idx).enclosures)
        project(layer_idx, via->below);
    }
    if (layer_idx > 0) {
      if (const auto& via = graph.interface(layer_idx - 1).enclosures)
        project(layer_idx - 1, via->above);
    }
  });
}

void DetailedRouter::updatePlanarRectToGraph(DRBox& dr_box, ChangeType change_type, int32_t net_idx, int32_t layer_idx, const PlanarRect& rect, bool is_fixed)
{
  DRBoxGraph& graph = dr_box.get_box_graph();
  if (layer_idx < 0 || layer_idx >= graph.nz() || !graph.layerParam(layer_idx).routing_hv) {
    return;
  }
  dispatchGraphNetUpdate(graph, change_type, net_idx, is_fixed, [&](const auto& update_net) { visitPlanarEdges(graph, layer_idx, rect, update_net); });
}

void DetailedRouter::updateCutNetShapeToGraph(DRBox& dr_box, ChangeType change_type, NetShape& net_shape, bool is_fixed)
{
  if (net_shape.get_is_routing()) {
    RTLOG.error(Loc::current(), "The type of net_shape is routing!");
  }
  DRBoxGraph& graph = dr_box.get_box_graph();
  dispatchGraphNetUpdate(graph, change_type, net_shape.get_net_idx(), is_fixed, [&](const auto& update_net) {
    for (const DRCutSpacingTarget& target : graph.cutSpacingTargets(net_shape.get_layer_idx())) {
      const int32_t below_layer = target.below_routing_layer_idx;
      if (below_layer < 0 || below_layer >= graph.nz() - 1 || target.above_routing_layer_idx != below_layer + 1) {
        continue;
      }
      const auto& iface = graph.interface(below_layer);
      projectCutSpacingColumns(net_shape.get_rect(), target.cuts, target.rules, iface.common_x, iface.common_y,
                               [&](int32_t gx, int32_t gy_lo, int32_t gy_hi) { visitViaColumn(graph, below_layer, gx, gy_lo, gy_hi, update_net); });
    }
  });
}

std::array<std::pair<int32_t, int32_t>, 2> DetailedRouter::getRoutingSpacingPairList(const NetShape& net_shape)
{
  RoutingLayer& routing_layer = RTDM.getDatabase().get_routing_layer_list()[net_shape.get_layer_idx()];
  int32_t prl_spacing = routing_layer.getPRLSpacing(net_shape.get_rect());
  int32_t max_eol_spacing = std::max(routing_layer.get_eol_spacing(), routing_layer.get_eol_ete());
  std::pair<int32_t, int32_t> eol_spacing = {max_eol_spacing, routing_layer.get_eol_within()};
  if (!routing_layer.isPreferH()) {
    std::swap(eol_spacing.first, eol_spacing.second);
  }
  return {std::make_pair(prl_spacing, prl_spacing), eol_spacing};
}

#endif

#if 1  // exhibit

void DetailedRouter::updateSummary(DRModel& dr_model)
{
  int32_t micron_dbu = RTDM.getDatabase().get_micron_dbu();
  std::vector<std::vector<ViaMaster>>& layer_via_master_list = RTDM.getDatabase().get_layer_via_master_list();
  Summary& summary = RTDM.getDatabase().get_summary();

  std::map<int32_t, double>& routing_wire_length_map = summary.iter_dr_summary_map[dr_model.get_iter()].routing_wire_length_map;
  double& total_wire_length = summary.iter_dr_summary_map[dr_model.get_iter()].total_wire_length;
  std::map<int32_t, int32_t>& cut_via_num_map = summary.iter_dr_summary_map[dr_model.get_iter()].cut_via_num_map;
  int32_t& total_via_num = summary.iter_dr_summary_map[dr_model.get_iter()].total_via_num;
  std::map<int32_t, int32_t>& routing_patch_num_map = summary.iter_dr_summary_map[dr_model.get_iter()].routing_patch_num_map;
  int32_t& total_patch_num = summary.iter_dr_summary_map[dr_model.get_iter()].total_patch_num;
  std::map<int32_t, int32_t>& routing_violation_num_map = summary.iter_dr_summary_map[dr_model.get_iter()].routing_violation_num_map;
  int32_t& total_violation_num = summary.iter_dr_summary_map[dr_model.get_iter()].total_violation_num;

  routing_wire_length_map.clear();
  total_wire_length = 0;
  cut_via_num_map.clear();
  total_via_num = 0;
  routing_patch_num_map.clear();
  total_patch_num = 0;
  routing_violation_num_map.clear();
  total_violation_num = 0;

  for (auto& [net_idx, segment_list] : dr_model.get_curr_result().get_net_detailed_result_map()) {
    for (Segment<LayerCoord>& segment : segment_list) {
      LayerCoord& first_coord = segment.get_first();
      int32_t first_layer_idx = first_coord.get_layer_idx();
      LayerCoord& second_coord = segment.get_second();
      int32_t second_layer_idx = second_coord.get_layer_idx();

      if (first_layer_idx == second_layer_idx) {
        double wire_length = RTUTIL.getManhattanDistance(first_coord, second_coord) / 1.0 / micron_dbu;
        routing_wire_length_map[first_layer_idx] += wire_length;
        total_wire_length += wire_length;
      } else {
        RTUTIL.swapByASC(first_layer_idx, second_layer_idx);
        for (int32_t layer_idx = first_layer_idx; layer_idx < second_layer_idx; layer_idx++) {
          cut_via_num_map[layer_via_master_list[layer_idx].front().get_cut_layer_idx()]++;
          total_via_num++;
        }
      }
    }
  }
  for (auto& [net_idx, patch_list] : dr_model.get_curr_result().get_net_detailed_patch_map()) {
    for (EXTLayerRect& patch : patch_list) {
      routing_patch_num_map[patch.get_layer_idx()]++;
      total_patch_num++;
    }
  }
  for (Violation& violation : dr_model.get_curr_result().get_route_violation_list()) {
    routing_violation_num_map[violation.get_violation_shape().get_layer_idx()]++;
    total_violation_num++;
  }
}

void DetailedRouter::printSummary(DRModel& dr_model, std::string_view phase)
{
  std::vector<RoutingLayer>& routing_layer_list = RTDM.getDatabase().get_routing_layer_list();
  std::vector<CutLayer>& cut_layer_list = RTDM.getDatabase().get_cut_layer_list();
  Summary& summary = RTDM.getDatabase().get_summary();

  std::map<int32_t, double>& routing_wire_length_map = summary.iter_dr_summary_map[dr_model.get_iter()].routing_wire_length_map;
  double& total_wire_length = summary.iter_dr_summary_map[dr_model.get_iter()].total_wire_length;
  std::map<int32_t, int32_t>& cut_via_num_map = summary.iter_dr_summary_map[dr_model.get_iter()].cut_via_num_map;
  int32_t& total_via_num = summary.iter_dr_summary_map[dr_model.get_iter()].total_via_num;
  std::map<int32_t, int32_t>& routing_patch_num_map = summary.iter_dr_summary_map[dr_model.get_iter()].routing_patch_num_map;
  int32_t& total_patch_num = summary.iter_dr_summary_map[dr_model.get_iter()].total_patch_num;
  std::map<int32_t, int32_t>& routing_violation_num_map = summary.iter_dr_summary_map[dr_model.get_iter()].routing_violation_num_map;
  int32_t& total_violation_num = summary.iter_dr_summary_map[dr_model.get_iter()].total_violation_num;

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
  fort::char_table routing_violation_num_map_table;
  {
    routing_violation_num_map_table.set_cell_text_align(fort::text_align::right);
    routing_violation_num_map_table << fort::header << "routing"
                                    << "#violation"
                                    << "prop" << fort::endr;
    for (RoutingLayer& routing_layer : routing_layer_list) {
      routing_violation_num_map_table << routing_layer.get_layer_name() << routing_violation_num_map[routing_layer.get_layer_idx()]
                                      << RTUTIL.getPercentage(routing_violation_num_map[routing_layer.get_layer_idx()], total_violation_num) << fort::endr;
    }
    routing_violation_num_map_table << fort::header << "Total" << total_violation_num << RTUTIL.getPercentage(total_violation_num, total_violation_num)
                                    << fort::endr;
  }
  RTUTIL.printTableList({routing_wire_length_map_table, cut_via_num_map_table, routing_patch_num_map_table});
  RTUTIL.printTableList({routing_violation_num_map_table});
  printViolationBreakdown(dr_model, phase);
  reportDetourStat(dr_model, RTUTIL.getString("DR iter ", dr_model.get_iter()));
}

void DetailedRouter::printViolationBreakdown(DRModel& dr_model, std::string_view phase)
{
  RTLOG.info(Loc::current(), phase, " physical DRC iter=", dr_model.get_iter(), " ",
             formatPhysicalViolationBreakdown(dr_model.get_curr_result().get_route_violation_list(), RTDM.getDatabase()));
}

void DetailedRouter::reportDetourStat(DRModel& dr_model, const std::string& stage)
{
  int32_t micron_dbu = RTDM.getDatabase().get_micron_dbu();
  auto& result_map = dr_model.get_curr_result().get_net_detailed_result_map();
  std::vector<const std::vector<Segment<LayerCoord>>*> segments;
  std::vector<std::pair<int32_t, double>> routed_lengths;
  segments.reserve(result_map.size());
  routed_lengths.reserve(result_map.size());
  for (const auto& [net_idx, segment_list] : result_map) {
    segments.push_back(&segment_list);
    routed_lengths.emplace_back(net_idx, 0);
  }
#pragma omp parallel for schedule(dynamic, 64)
  for (size_t i = 0; i < segments.size(); ++i) {
    double routed_length = 0;
    for (const auto& segment : *segments[i]) {
      if (segment.get_first().get_layer_idx() != segment.get_second().get_layer_idx()) {
        continue;
      }
      const auto distance = RTUTIL.getManhattanDistance(segment.get_first(), segment.get_second());
      routed_length += static_cast<double>(distance) / static_cast<double>(micron_dbu);
    }
    routed_lengths[i].second = routed_length;
  }
  std::erase_if(routed_lengths, [](const auto& length) { return length.second <= 0; });
  DetourStat::reportLengths(routed_lengths, RTDM.getDatabase().get_net_steiner_length_map(), RTDM.getDatabase().get_net_list(), stage);
}

void DetailedRouter::outputNetCSV(DRModel& dr_model)
{
  std::vector<RoutingLayer>& routing_layer_list = RTDM.getDatabase().get_routing_layer_list();
  Die& die = RTDM.getDatabase().get_die();
  ScaleAxis& gcell_axis = RTDM.getDatabase().get_gcell_axis();
  GridMap<PlanarRect>& gcell_map = RTDM.getDatabase().get_gcell_map();
  std::string& dr_temp_directory_path = RTDM.getConfig().dr_temp_directory_path;
  int32_t output_inter_result = RTDM.getConfig().output_inter_result;
  if (!output_inter_result) {
    return;
  }
  Monitor monitor;
  RTLOG.info(Loc::current(), "Starting...");

  int32_t detection_distance = RTDM.getDatabase().get_detection_distance();
  std::vector<GridMap<std::set<int32_t>>> layer_net_map(routing_layer_list.size());
  for (GridMap<std::set<int32_t>>& net_map : layer_net_map) {
    net_map.init(gcell_map.get_x_size(), gcell_map.get_y_size());
  }
  for (auto& [net_idx, segment_list] : dr_model.get_curr_result().get_net_detailed_result_map()) {
    for (Segment<LayerCoord>& segment : segment_list) {
      int32_t first_layer_idx = segment.get_first().get_layer_idx();
      int32_t second_layer_idx = segment.get_second().get_layer_idx();
      RTUTIL.swapByASC(first_layer_idx, second_layer_idx);
      for (NetShape& net_shape : RTDM.getNetDetailedShapeList(net_idx, segment)) {
        PlanarRect real_rect = RTUTIL.getEnlargedRect(net_shape, detection_distance);
        if (!RTUTIL.hasRegularRect(real_rect, die.get_real_rect())) {
          continue;
        }
        PlanarRect grid_rect = RTUTIL.getClosedGCellGridRect(RTUTIL.getRegularRect(real_rect, die.get_real_rect()), gcell_axis);
        for (int32_t x = grid_rect.get_ll_x(); x <= grid_rect.get_ur_x(); x++) {
          for (int32_t y = grid_rect.get_ll_y(); y <= grid_rect.get_ur_y(); y++) {
            for (int32_t layer_idx = first_layer_idx; layer_idx <= second_layer_idx; layer_idx++) {
              layer_net_map[layer_idx][x][y].insert(net_idx);
            }
          }
        }
      }
    }
  }
  for (auto& [net_idx, patch_list] : dr_model.get_curr_result().get_net_detailed_patch_map()) {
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
    std::ofstream* net_csv_file
        = RTUTIL.getOutputFileStream(RTUTIL.getString(dr_temp_directory_path, "net_map_", routing_layer.get_layer_name(), "_", dr_model.get_iter(), ".csv"));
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

void DetailedRouter::outputViolationCSV(DRModel& dr_model)
{
  std::vector<RoutingLayer>& routing_layer_list = RTDM.getDatabase().get_routing_layer_list();
  GridMap<PlanarRect>& gcell_map = RTDM.getDatabase().get_gcell_map();
  std::string& dr_temp_directory_path = RTDM.getConfig().dr_temp_directory_path;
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
  for (Violation& violation : dr_model.get_curr_result().get_route_violation_list()) {
    EXTLayerRect& violation_shape = violation.get_violation_shape();
    PlanarRect& grid_rect = violation_shape.get_grid_rect();
    for (int32_t x = grid_rect.get_ll_x(); x <= grid_rect.get_ur_x(); x++) {
      for (int32_t y = grid_rect.get_ll_y(); y <= grid_rect.get_ur_y(); y++) {
        layer_violation_map[violation_shape.get_layer_idx()][x][y]++;
      }
    }
  }
  for (RoutingLayer& routing_layer : routing_layer_list) {
    std::ofstream* violation_csv_file = RTUTIL.getOutputFileStream(
        RTUTIL.getString(dr_temp_directory_path, "violation_map_", routing_layer.get_layer_name(), "_", dr_model.get_iter(), ".csv"));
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

void DetailedRouter::debugPlotDRModel(DRModel& dr_model, std::string flag)
{
  ScaleAxis& gcell_axis = RTDM.getDatabase().get_gcell_axis();
  Die& die = RTDM.getDatabase().get_die();
  std::vector<RoutingLayer>& routing_layer_list = RTDM.getDatabase().get_routing_layer_list();
  std::string& dr_temp_directory_path = RTDM.getConfig().dr_temp_directory_path;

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
  for (auto& [net_idx, segment_set] : RTDM.getNetGlobalResultMap(die)) {
    GPStruct global_result_struct(RTUTIL.getString("global_result(net_", net_idx, ")"));
    for (Segment<LayerCoord>& segment_value : segment_set) {
      Segment<LayerCoord>* segment = &segment_value;
      for (NetShape& net_shape : RTDM.getNetGlobalShapeList(net_idx, *segment)) {
        GPBoundary gp_boundary;
        gp_boundary.set_data_type(static_cast<int32_t>(GPDataType::kGlobalPath));
        gp_boundary.set_rect(net_shape.get_rect());
        if (net_shape.get_is_routing()) {
          gp_boundary.set_layer_idx(RTGP.getGDSIdxByRouting(net_shape.get_layer_idx()));
        } else {
          gp_boundary.set_layer_idx(RTGP.getGDSIdxByCut(net_shape.get_layer_idx()));
        }
        global_result_struct.push(gp_boundary);
      }
    }
    gp_gds.addStruct(global_result_struct);
  }

  // routing result
  for (auto& [net_idx, segment_list] : dr_model.get_curr_result().get_net_detailed_result_map()) {
    GPStruct detailed_result_struct(RTUTIL.getString("detailed_result(net_", net_idx, ")"));
    for (Segment<LayerCoord>& segment : segment_list) {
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
  for (auto& [net_idx, patch_list] : dr_model.get_curr_result().get_net_detailed_patch_map()) {
    GPStruct detailed_patch_struct(RTUTIL.getString("detailed_patch(net_", net_idx, ")"));
    for (EXTLayerRect& patch : patch_list) {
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
    for (Violation& violation : dr_model.get_curr_result().get_route_violation_list()) {
      GPStruct violation_struct(RTUTIL.getString("violation_", GetViolationTypeName()(violation.get_violation_type())));
      EXTLayerRect& violation_shape = violation.get_violation_shape();

      GPBoundary gp_boundary;
      gp_boundary.set_data_type(static_cast<int32_t>(GPDataType::kRouteViolation));
      gp_boundary.set_rect(violation_shape.get_real_rect());
      if (violation.get_is_routing()) {
        gp_boundary.set_layer_idx(RTGP.getGDSIdxByRouting(violation_shape.get_layer_idx()));
      } else {
        gp_boundary.set_layer_idx(RTGP.getGDSIdxByCut(violation_shape.get_layer_idx()));
      }
      violation_struct.push(gp_boundary);
      gp_gds.addStruct(violation_struct);
    }
  }

  std::string gds_file_path = RTUTIL.getString(dr_temp_directory_path, flag, "_dr_model.gds");
  RTGP.plot(gp_gds, gds_file_path);
}

void DetailedRouter::debugPlotDRBox(DRBox& dr_box, std::string flag)
{
  DRPatchState& patch_state = dr_box.get_patch_state();
  ScaleAxis& gcell_axis = RTDM.getDatabase().get_gcell_axis();
  std::string& dr_temp_directory_path = RTDM.getConfig().dr_temp_directory_path;

  PlanarRect box_real_rect = dr_box.get_box_rect().get_real_rect();

  int32_t point_size = 5;

  GPGDS gp_gds;

  // base_region
  {
    GPStruct base_region_struct("base_region");
    GPBoundary gp_boundary;
    gp_boundary.set_layer_idx(0);
    gp_boundary.set_data_type(0);
    gp_boundary.set_rect(box_real_rect);
    base_region_struct.push(gp_boundary);
    gp_gds.addStruct(base_region_struct);
  }

  // gcell_axis
  {
    GPStruct gcell_axis_struct("gcell_axis");
    for (int32_t x : RTUTIL.getScaleList(box_real_rect.get_ll_x(), box_real_rect.get_ur_x(), gcell_axis.get_x_grid_list())) {
      GPPath gp_path;
      gp_path.set_layer_idx(0);
      gp_path.set_data_type(1);
      gp_path.set_segment(x, box_real_rect.get_ll_y(), x, box_real_rect.get_ur_y());
      gcell_axis_struct.push(gp_path);
    }
    for (int32_t y : RTUTIL.getScaleList(box_real_rect.get_ll_y(), box_real_rect.get_ur_y(), gcell_axis.get_y_grid_list())) {
      GPPath gp_path;
      gp_path.set_layer_idx(0);
      gp_path.set_data_type(1);
      gp_path.set_segment(box_real_rect.get_ll_x(), y, box_real_rect.get_ur_x(), y);
      gcell_axis_struct.push(gp_path);
    }
    gp_gds.addStruct(gcell_axis_struct);
  }

  // box_track_axis
  {
    GPStruct box_track_axis_struct("box_track_axis");
    PlanarCoord& real_ll = box_real_rect.get_ll();
    PlanarCoord& real_ur = box_real_rect.get_ur();
    const auto& graph = dr_box.get_box_graph();
    for (int32_t layer_idx = 0; layer_idx < graph.nz(); ++layer_idx) {
      const auto& x_list = graph.layer(layer_idx).x_coords;
      const auto& y_list = graph.layer(layer_idx).y_coords;
      for (int32_t x : x_list) {
        GPPath gp_path;
        gp_path.set_data_type(static_cast<int32_t>(GPDataType::kAxis));
        gp_path.set_segment(x, real_ll.get_y(), x, real_ur.get_y());
        gp_path.set_layer_idx(RTGP.getGDSIdxByRouting(layer_idx));
        box_track_axis_struct.push(gp_path);
      }
      for (int32_t y : y_list) {
        GPPath gp_path;
        gp_path.set_data_type(static_cast<int32_t>(GPDataType::kAxis));
        gp_path.set_segment(real_ll.get_x(), y, real_ur.get_x(), y);
        gp_path.set_layer_idx(RTGP.getGDSIdxByRouting(layer_idx));
        box_track_axis_struct.push(gp_path);
      }
    }
    gp_gds.addStruct(box_track_axis_struct);
  }

  // fixed_rect
  if (dr_box.get_fixed_geometry().get_built()) {
    std::map<std::tuple<bool, int32_t, int32_t>, GPStruct> fixed_rect_struct_map;
    for (const DRFixedShape& shape : dr_box.get_fixed_geometry().get_shape_list()) {
      int32_t layer_idx = shape.rect->get_layer_idx();
      auto [struct_iter, inserted] = fixed_rect_struct_map.try_emplace(std::make_tuple(shape.is_routing, layer_idx, shape.net_idx),
                                                                       RTUTIL.getString("fixed_rect(net_", shape.net_idx, ")"));
      int32_t gds_layer_idx = shape.is_routing ? RTGP.getGDSIdxByRouting(layer_idx) : RTGP.getGDSIdxByCut(layer_idx);
      struct_iter->second.push(GPBoundary(shape.rect->get_real_rect(), gds_layer_idx, static_cast<int32_t>(GPDataType::kShape)));
    }
    for (auto& [shape_key, fixed_rect_struct] : fixed_rect_struct_map) {
      gp_gds.addStruct(fixed_rect_struct);
    }
  }

  // access_point
  for (auto& [net_idx, access_point_set] : dr_box.get_net_access_point_map()) {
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

  // net_detailed_result
  for (auto& [net_idx, segment_list] : dr_box.get_net_env_result_map()) {
    GPStruct detailed_result_struct(RTUTIL.getString("detailed_result(net_", net_idx, ")"));
    for (Segment<LayerCoord>* segment : segment_list) {
      for (NetShape& net_shape : RTDM.getNetDetailedShapeList(net_idx, *segment)) {
        GPBoundary gp_boundary;
        gp_boundary.set_data_type(static_cast<int32_t>(GPDataType::kShape));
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

  // net_detailed_patch
  for (auto& [net_idx, patch_list] : dr_box.get_net_env_patch_map()) {
    GPStruct detailed_patch_struct(RTUTIL.getString("detailed_patch(net_", net_idx, ")"));
    for (EXTLayerRect* patch : patch_list) {
      GPBoundary gp_boundary;
      gp_boundary.set_data_type(static_cast<int32_t>(GPDataType::kShape));
      gp_boundary.set_rect(patch->get_real_rect());
      gp_boundary.set_layer_idx(RTGP.getGDSIdxByRouting(patch->get_layer_idx()));
      detailed_patch_struct.push(gp_boundary);
    }
    gp_gds.addStruct(detailed_patch_struct);
  }

  {
    const DRBoxGraph& graph = dr_box.get_box_graph();
    // dr_node_map
    {
      GPStruct dr_node_map_struct("dr_node_map");
      for (int32_t layer_idx = 0; layer_idx < graph.nz(); ++layer_idx) {
        for (int32_t grid_x = 0; grid_x < graph.layer(layer_idx).nx; ++grid_x) {
          for (int32_t grid_y = 0; grid_y < graph.layer(layer_idx).ny; ++grid_y) {
            const uint32_t id = graph.nodeId(layer_idx, grid_x, grid_y);
            PlanarRect real_rect = RTUTIL.getEnlargedRect(graph.getPlanarCoord(id), point_size);
            int32_t y_reduced_span = std::max(1, real_rect.getYSpan() / 12);
            int32_t y = real_rect.get_ur_y();

            GPBoundary gp_boundary;
            switch (graph.getNodeState(id)) {
              case DRNodeState::kNone:
                gp_boundary.set_data_type(static_cast<int32_t>(GPDataType::kNone));
                break;
              case DRNodeState::kOpen:
                gp_boundary.set_data_type(static_cast<int32_t>(GPDataType::kOpen));
                break;
              case DRNodeState::kClose:
                gp_boundary.set_data_type(static_cast<int32_t>(GPDataType::kClose));
                break;
              default:
                RTLOG.error(Loc::current(), "The type is error!");
                break;
            }
            gp_boundary.set_rect(real_rect);
            gp_boundary.set_layer_idx(RTGP.getGDSIdxByRouting(layer_idx));
            dr_node_map_struct.push(gp_boundary);

            y -= y_reduced_span;
            GPText gp_text_node_real_coord;
            gp_text_node_real_coord.set_coord(real_rect.get_ll_x(), y);
            gp_text_node_real_coord.set_text_type(static_cast<int32_t>(GPDataType::kInfo));
            gp_text_node_real_coord.set_message(
                RTUTIL.getString("(", graph.xCoord(layer_idx, grid_x), " , ", graph.yCoord(layer_idx, grid_y), " , ", layer_idx, ")"));
            gp_text_node_real_coord.set_layer_idx(RTGP.getGDSIdxByRouting(layer_idx));
            gp_text_node_real_coord.set_presentation(GPTextPresentation::kLeftMiddle);
            dr_node_map_struct.push(gp_text_node_real_coord);

            y -= y_reduced_span;
            GPText gp_text_node_grid_coord;
            gp_text_node_grid_coord.set_coord(real_rect.get_ll_x(), y);
            gp_text_node_grid_coord.set_text_type(static_cast<int32_t>(GPDataType::kInfo));
            gp_text_node_grid_coord.set_message(RTUTIL.getString("(", grid_x, " , ", grid_y, " , ", layer_idx, ")"));
            gp_text_node_grid_coord.set_layer_idx(RTGP.getGDSIdxByRouting(layer_idx));
            gp_text_node_grid_coord.set_presentation(GPTextPresentation::kLeftMiddle);
            dr_node_map_struct.push(gp_text_node_grid_coord);

            y -= y_reduced_span;
            GPText gp_text_orient_fixed_rect_map;
            gp_text_orient_fixed_rect_map.set_coord(real_rect.get_ll_x(), y);
            gp_text_orient_fixed_rect_map.set_text_type(static_cast<int32_t>(GPDataType::kInfo));
            gp_text_orient_fixed_rect_map.set_message("orient_fixed_rect_map: ");
            gp_text_orient_fixed_rect_map.set_layer_idx(RTGP.getGDSIdxByRouting(layer_idx));
            gp_text_orient_fixed_rect_map.set_presentation(GPTextPresentation::kLeftMiddle);
            dr_node_map_struct.push(gp_text_orient_fixed_rect_map);

            DRNode::OrientNetList orient_fixed_rect_list = graph.getOrientFixedRectList(id);
            if (!orient_fixed_rect_list.empty()) {
              y -= y_reduced_span;
              GPText gp_text_orient_fixed_rect_map_info;
              gp_text_orient_fixed_rect_map_info.set_coord(real_rect.get_ll_x(), y);
              gp_text_orient_fixed_rect_map_info.set_text_type(static_cast<int32_t>(GPDataType::kInfo));
              std::string orient_fixed_rect_map_info_message = "--";
              for (auto& [orient, net_idx] : orient_fixed_rect_list) {
                orient_fixed_rect_map_info_message += RTUTIL.getString("(", GetOrientationName()(orient), ",", net_idx, ")");
              }
              gp_text_orient_fixed_rect_map_info.set_message(orient_fixed_rect_map_info_message);
              gp_text_orient_fixed_rect_map_info.set_layer_idx(RTGP.getGDSIdxByRouting(layer_idx));
              gp_text_orient_fixed_rect_map_info.set_presentation(GPTextPresentation::kLeftMiddle);
              dr_node_map_struct.push(gp_text_orient_fixed_rect_map_info);
            }

            y -= y_reduced_span;
            GPText gp_text_orient_routed_rect_map;
            gp_text_orient_routed_rect_map.set_coord(real_rect.get_ll_x(), y);
            gp_text_orient_routed_rect_map.set_text_type(static_cast<int32_t>(GPDataType::kInfo));
            gp_text_orient_routed_rect_map.set_message("orient_routed_rect_map: ");
            gp_text_orient_routed_rect_map.set_layer_idx(RTGP.getGDSIdxByRouting(layer_idx));
            gp_text_orient_routed_rect_map.set_presentation(GPTextPresentation::kLeftMiddle);
            dr_node_map_struct.push(gp_text_orient_routed_rect_map);

            DRNode::OrientNetList orient_routed_rect_list = graph.getOrientRoutedRectList(id);
            if (!orient_routed_rect_list.empty()) {
              y -= y_reduced_span;
              GPText gp_text_orient_routed_rect_map_info;
              gp_text_orient_routed_rect_map_info.set_coord(real_rect.get_ll_x(), y);
              gp_text_orient_routed_rect_map_info.set_text_type(static_cast<int32_t>(GPDataType::kInfo));
              std::string orient_routed_rect_map_info_message = "--";
              for (auto& [orient, net_idx] : orient_routed_rect_list) {
                orient_routed_rect_map_info_message += RTUTIL.getString("(", GetOrientationName()(orient), ",", net_idx, ")");
              }
              gp_text_orient_routed_rect_map_info.set_message(orient_routed_rect_map_info_message);
              gp_text_orient_routed_rect_map_info.set_layer_idx(RTGP.getGDSIdxByRouting(layer_idx));
              gp_text_orient_routed_rect_map_info.set_presentation(GPTextPresentation::kLeftMiddle);
              dr_node_map_struct.push(gp_text_orient_routed_rect_map_info);
            }

            y -= y_reduced_span;
            GPText gp_text_orient_violation_number_map;
            gp_text_orient_violation_number_map.set_coord(real_rect.get_ll_x(), y);
            gp_text_orient_violation_number_map.set_text_type(static_cast<int32_t>(GPDataType::kInfo));
            gp_text_orient_violation_number_map.set_message("orient_violation_number_map: ");
            gp_text_orient_violation_number_map.set_layer_idx(RTGP.getGDSIdxByRouting(layer_idx));
            gp_text_orient_violation_number_map.set_presentation(GPTextPresentation::kLeftMiddle);
            dr_node_map_struct.push(gp_text_orient_violation_number_map);

            if (graph.hasViolation(id)) {
              y -= y_reduced_span;
              GPText gp_text_orient_violation_number_map_info;
              gp_text_orient_violation_number_map_info.set_coord(real_rect.get_ll_x(), y);
              gp_text_orient_violation_number_map_info.set_text_type(static_cast<int32_t>(GPDataType::kInfo));
              std::string orient_violation_number_map_info_message = "--";
              for (Orientation orient : DRNode::kOrientationList) {
                int32_t violation_number = graph.getViolationNumber(id, DRBoxGraph::orientationIndex(orient));
                if (violation_number > 0) {
                  orient_violation_number_map_info_message += RTUTIL.getString("(", GetOrientationName()(orient), ",", violation_number != 0, ")");
                }
              }
              gp_text_orient_violation_number_map_info.set_message(orient_violation_number_map_info_message);
              gp_text_orient_violation_number_map_info.set_layer_idx(RTGP.getGDSIdxByRouting(layer_idx));
              gp_text_orient_violation_number_map_info.set_presentation(GPTextPresentation::kLeftMiddle);
              dr_node_map_struct.push(gp_text_orient_violation_number_map_info);
            }

            y -= y_reduced_span;
            GPText gp_text_direction_set;
            gp_text_direction_set.set_coord(real_rect.get_ll_x(), y);
            gp_text_direction_set.set_text_type(static_cast<int32_t>(GPDataType::kInfo));
            gp_text_direction_set.set_message("direction_set: ");
            gp_text_direction_set.set_layer_idx(RTGP.getGDSIdxByRouting(layer_idx));
            gp_text_direction_set.set_presentation(GPTextPresentation::kLeftMiddle);
            dr_node_map_struct.push(gp_text_direction_set);

            const uint8_t direction_mask = graph.edges()[id].direction_mask;
            if (direction_mask != 0) {
              y -= y_reduced_span;
              GPText gp_text_direction_set_info;
              gp_text_direction_set_info.set_coord(real_rect.get_ll_x(), y);
              gp_text_direction_set_info.set_text_type(static_cast<int32_t>(GPDataType::kInfo));
              std::string direction_set_info_message = "--";
              for (Direction direction : {Direction::kNone, Direction::kHorizontal, Direction::kVertical, Direction::kOblique, Direction::kProximal}) {
                if ((direction_mask & DRNode::getDirectionMask(direction)) != 0) {
                  direction_set_info_message += RTUTIL.getString("(", GetDirectionName()(direction), ")");
                }
              }
              gp_text_direction_set_info.set_message(direction_set_info_message);
              gp_text_direction_set_info.set_layer_idx(RTGP.getGDSIdxByRouting(layer_idx));
              gp_text_direction_set_info.set_presentation(GPTextPresentation::kLeftMiddle);
              dr_node_map_struct.push(gp_text_direction_set_info);
            }
          }
        }
      }
      gp_gds.addStruct(dr_node_map_struct);
    }

    // neighbor_map
    {
      GPStruct neighbor_map_struct("neighbor_map");
      for (int32_t layer_idx = 0; layer_idx < graph.nz(); ++layer_idx) {
        for (int32_t grid_x = 0; grid_x < graph.layer(layer_idx).nx; ++grid_x) {
          for (int32_t grid_y = 0; grid_y < graph.layer(layer_idx).ny; ++grid_y) {
            const uint32_t id = graph.nodeId(layer_idx, grid_x, grid_y);
            PlanarRect real_rect = RTUTIL.getEnlargedRect(graph.getPlanarCoord(id), point_size);

            int32_t ll_x = real_rect.get_ll_x();
            int32_t ll_y = real_rect.get_ll_y();
            int32_t ur_x = real_rect.get_ur_x();
            int32_t ur_y = real_rect.get_ur_y();
            int32_t mid_x = (ll_x + ur_x) / 2;
            int32_t mid_y = (ll_y + ur_y) / 2;
            int32_t x_reduced_span = (ur_x - ll_x) / 4;
            int32_t y_reduced_span = (ur_y - ll_y) / 4;

            for (Orientation orientation : DRNode::kOrientationList) {
              if (!graph.hasNeighbor(id, DRBoxGraph::orientationIndex(orientation))) {
                continue;
              }
              GPPath gp_path;
              switch (orientation) {
                case Orientation::kEast:
                  gp_path.set_segment(ur_x - x_reduced_span, mid_y, ur_x, mid_y);
                  break;
                case Orientation::kSouth:
                  gp_path.set_segment(mid_x, ll_y, mid_x, ll_y + y_reduced_span);
                  break;
                case Orientation::kWest:
                  gp_path.set_segment(ll_x, mid_y, ll_x + x_reduced_span, mid_y);
                  break;
                case Orientation::kNorth:
                  gp_path.set_segment(mid_x, ur_y - y_reduced_span, mid_x, ur_y);
                  break;
                case Orientation::kAbove:
                  gp_path.set_segment(ur_x - x_reduced_span, ur_y - y_reduced_span, ur_x, ur_y);
                  break;
                case Orientation::kBelow:
                  gp_path.set_segment(ll_x, ll_y, ll_x + x_reduced_span, ll_y + y_reduced_span);
                  break;
                default:
                  RTLOG.error(Loc::current(), "The orientation is oblique!");
                  break;
              }
              gp_path.set_layer_idx(RTGP.getGDSIdxByRouting(layer_idx));
              gp_path.set_width(std::min(x_reduced_span, y_reduced_span) / 2);
              gp_path.set_data_type(static_cast<int32_t>(GPDataType::kNeighbor));
              neighbor_map_struct.push(gp_path);
            }
          }
        }
      }
      gp_gds.addStruct(neighbor_map_struct);
    }
  }

  // shape index halo
  ensureEnvShapeIndex(dr_box);
  ensureRoutedShapeIndex(dr_box);
  for (auto& [shape_index, shadow_name] : {std::pair<DRShapeIndex*, std::string>{&dr_box.get_env_shape_index(), "shadow_fixed_rect"},
                                           std::pair<DRShapeIndex*, std::string>{&dr_box.get_routed_shape_index(), "shadow_routed_rect"}}) {
    const auto& halo_rtrees = shape_index->get_layer_halo_rtrees();
    for (int32_t layer_idx = 0; layer_idx < static_cast<int32_t>(halo_rtrees.size()); ++layer_idx) {
      const auto& halo_rtree = halo_rtrees[layer_idx];
      std::map<int32_t, std::set<PlanarRect, CmpPlanarRectByXASC>> net_rect_map;
      for (const auto& [bg_rect, net_idx] : halo_rtree) {
        BGRectInt rect = bg_rect;
        net_rect_map[net_idx].insert(RTUTIL.convertToPlanarRect(rect));
      }
      for (const auto& [net_idx, rect_set] : net_rect_map) {
        GPStruct shadow_struct(RTUTIL.getString(shadow_name, "(net_", net_idx, ")"));
        for (const PlanarRect& rect : rect_set) {
          GPBoundary gp_boundary;
          gp_boundary.set_data_type(static_cast<int32_t>(GPDataType::kShadow));
          gp_boundary.set_rect(rect);
          gp_boundary.set_layer_idx(RTGP.getGDSIdxByRouting(layer_idx));
          shadow_struct.push(gp_boundary);
        }
        gp_gds.addStruct(shadow_struct);
      }
    }
  }

  // task
  for (int32_t task_idx : dr_box.get_task_order_list()) {
    DRTask* dr_task = &dr_box.get_dr_task_list()[task_idx];
    GPStruct task_struct(RTUTIL.getString("task(net_", dr_task->get_net_idx(), ")"));

    for (const DRGroup& dr_group : dr_task->get_dr_group_list()) {
      for (auto& [coord, _] : dr_group.get_coord_direction_map()) {
        GPBoundary gp_boundary;
        gp_boundary.set_data_type(static_cast<int32_t>(GPDataType::kKey));
        gp_boundary.set_rect(RTUTIL.getEnlargedRect(coord, point_size));
        gp_boundary.set_layer_idx(RTGP.getGDSIdxByRouting(coord.get_layer_idx()));
        task_struct.push(gp_boundary);
      }
    }
    {
      // bounding_box
      GPBoundary gp_boundary;
      gp_boundary.set_layer_idx(0);
      gp_boundary.set_data_type(2);
      gp_boundary.set_rect(dr_task->get_bounding_box());
      task_struct.push(gp_boundary);
    }
    dr_box.markDRCCacheNetDirty(dr_task->get_net_idx());
    for (Segment<LayerCoord>& segment : dr_box.get_curr_result().get_net_own_result_map()[dr_task->get_net_idx()]) {
      for (NetShape& net_shape : RTDM.getNetDetailedShapeList(dr_task->get_net_idx(), segment)) {
        GPBoundary gp_boundary;
        gp_boundary.set_data_type(static_cast<int32_t>(GPDataType::kDetailedPath));
        gp_boundary.set_rect(net_shape.get_rect());
        if (net_shape.get_is_routing()) {
          gp_boundary.set_layer_idx(RTGP.getGDSIdxByRouting(net_shape.get_layer_idx()));
        } else {
          gp_boundary.set_layer_idx(RTGP.getGDSIdxByCut(net_shape.get_layer_idx()));
        }
        task_struct.push(gp_boundary);
      }
    }
    for (EXTLayerRect& patch : dr_box.get_curr_result().get_net_own_patch_map()[dr_task->get_net_idx()]) {
      GPBoundary gp_boundary;
      gp_boundary.set_data_type(static_cast<int32_t>(GPDataType::kPatch));
      gp_boundary.set_rect(patch.get_real_rect());
      gp_boundary.set_layer_idx(RTGP.getGDSIdxByRouting(patch.get_layer_idx()));
      task_struct.push(gp_boundary);
    }
    gp_gds.addStruct(task_struct);
  }

  // violation
  {
    for (Violation& violation : dr_box.get_curr_result().get_route_violation_list()) {
      GPStruct violation_struct(RTUTIL.getString("violation_", GetViolationTypeName()(violation.get_violation_type())));
      EXTLayerRect& violation_shape = violation.get_violation_shape();

      GPBoundary gp_boundary;
      gp_boundary.set_data_type(static_cast<int32_t>(GPDataType::kRouteViolation));
      gp_boundary.set_rect(violation_shape.get_real_rect());
      if (violation.get_is_routing()) {
        gp_boundary.set_layer_idx(RTGP.getGDSIdxByRouting(violation_shape.get_layer_idx()));
      } else {
        gp_boundary.set_layer_idx(RTGP.getGDSIdxByCut(violation_shape.get_layer_idx()));
      }
      violation_struct.push(gp_boundary);
      gp_gds.addStruct(violation_struct);
    }
    for (Violation& violation : patch_state.get_patch_violation_list()) {
      GPStruct violation_struct(RTUTIL.getString("violation_", GetViolationTypeName()(violation.get_violation_type())));
      EXTLayerRect& violation_shape = violation.get_violation_shape();

      GPBoundary gp_boundary;
      gp_boundary.set_data_type(static_cast<int32_t>(GPDataType::kPatchViolation));
      gp_boundary.set_rect(violation_shape.get_real_rect());
      if (violation.get_is_routing()) {
        gp_boundary.set_layer_idx(RTGP.getGDSIdxByRouting(violation_shape.get_layer_idx()));
      } else {
        gp_boundary.set_layer_idx(RTGP.getGDSIdxByCut(violation_shape.get_layer_idx()));
      }
      violation_struct.push(gp_boundary);
      gp_gds.addStruct(violation_struct);
    }
  }

  std::string gds_file_path
      = RTUTIL.getString(dr_temp_directory_path, flag, "_dr_box_", dr_box.get_dr_box_id().get_x(), "_", dr_box.get_dr_box_id().get_y(), ".gds");
  RTGP.plot(gp_gds, gds_file_path);
}

#endif

}  // namespace irt

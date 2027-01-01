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
#include "DataManager.hpp"

#include <array>
#include <boost/iterator/function_output_iterator.hpp>
#include <cstdlib>
#include <numeric>
#include <span>

#include "CutSpacingGeometry.hpp"
#include "Monitor.hpp"
#include "RTHeader.hpp"
#include "RTInterface.hpp"
#include "ReplayCapture.h"
#include "Utility.hpp"

namespace irt {

// public

void DataManager::initInst()
{
  ecc::replay::invalidateRoutingCache();
  if (_dm_instance == nullptr) {
    _dm_instance = new DataManager();
  }
}

DataManager& DataManager::getInst()
{
  if (_dm_instance == nullptr) {
    RTLOG.error(Loc::current(), "The instance not initialized!");
  }
  return *_dm_instance;
}

void DataManager::destroyInst()
{
  ecc::replay::invalidateRoutingCache();
  if (_dm_instance != nullptr) {
    delete _dm_instance;
    _dm_instance = nullptr;
  }
}

// function

void DataManager::input(std::map<std::string, std::any>& config_map)
{
  Monitor monitor;
  RTLOG.info(Loc::current(), "Starting...");
  RTI.input(config_map);
  buildConfig();
  buildDatabase();
  printConfig();
  printDatabase();
  outputScript();
  RTLOG.info(Loc::current(), "Completed", monitor.getStatsInfo());
}

void DataManager::output()
{
  Monitor monitor;
  RTLOG.info(Loc::current(), "Starting...");
  releaseAfterVR();
  RTI.output(true);
  destroyDatabaseResult();
  RTLOG.info(Loc::current(), "Completed", monitor.getStatsInfo());
}

#if 1  // 更新Database

namespace {

int32_t fixedCutEOLReach(const CutLayer& layer)
{
  return std::max({layer.get_curr_eol_spacing(), layer.get_curr_eol_prl_spacing(), std::abs(layer.get_curr_eol_prl())});
}

// Resolve CutEOLSpacing against fixed metal context via iDRC.
bool violatesFixedCutEOL(const Database& db, int32_t net_idx, const PlanarCoord& coord, const ViaMaster& via, const PlanarRect& cut, int32_t obs_net,
                         const PlanarRect& obs)
{
  const auto& upper = via.get_above_enclosure();
  const int32_t layer = upper.get_layer_idx();
  const int32_t cut_layer = via.get_cut_layer_idx();
  const LayerRect enclosure(RTUTIL.getOffsetRect(upper, coord), layer);
  const auto& trees = db.get_type_layer_fixed_rect_rtree_map()[true];
  const auto it = trees.find(layer);
  if (it == trees.end()) {
    return false;
  }
  std::vector<ids::Shape> env;
  const int32_t reach = std::max(db.get_detection_distance(), fixedCutEOLReach(db.get_cut_layer_list()[cut_layer]));
  const auto query = RTUTIL.convertToBGRectInt(RTUTIL.getEnlargedRect(RTUTIL.getBoundingBox({enclosure, obs}), reach));
  for (auto hit = it->second.qbegin(bgi::intersects(query)); hit != it->second.qend(); ++hit) {
    env.push_back(RTI.getIDSShape(hit->second.first, hit->second.second, true));
  }
  if (env.empty()) {
    return false;
  }
  env.push_back(RTI.getIDSShape(obs_net, LayerRect(obs, cut_layer), false));
  const std::vector<ids::Shape> shapes{RTI.getIDSShape(net_idx, enclosure, true), RTI.getIDSShape(net_idx, LayerRect(cut, cut_layer), false)};
  ids::VerificationOptions options;
  options.max_threads = 1;
  return !RTI.getViolationList(env, shapes, {ViolationType::kCutEOLSpacing}, {}, &options).empty();
}

}  // namespace

bool DataManager::hasFixedCutObstacleConflict(int32_t net_idx, const PlanarCoord& coord, const ViaMaster& via) const
{
  if (via.get_cut_shape_list().empty() || !hasFixedCuts()) {
    return false;
  }
  const int32_t idx = via.get_cut_layer_idx();
  const auto& layers = _database.get_cut_layer_list();
  if (idx < 0 || static_cast<size_t>(idx) >= layers.size()) {
    return false;
  }
  const CutLayer& layer = layers[idx];
  const auto& trees = _database.get_type_layer_fixed_rect_rtree_map()[false];
  const auto same = trees.find(idx);
  const CutSpacingRules same_base{layer.get_curr_spacing(), layer.get_curr_prl(), layer.get_curr_prl_spacing()};
  const CutSpacingRules same_eol{layer.get_curr_eol_spacing(), 0, 0, std::abs(int64_t{layer.get_curr_eol_prl()}), layer.get_curr_eol_prl_spacing()};
  const int32_t radius = std::max({layer.get_curr_spacing(), layer.get_curr_prl(), layer.get_curr_prl_spacing(), fixedCutEOLReach(layer)});
  for (const PlanarRect& shape : via.get_cut_shape_list()) {
    const PlanarRect cut = RTUTIL.getOffsetRect(shape, coord);
    const auto conflicts = [&](const Database::FixedRectRTree& tree, int32_t reach, const auto& test) {
      const auto query = RTUTIL.convertToBGRectInt(RTUTIL.getEnlargedRect(cut, reach));
      for (auto hit = tree.qbegin(bgi::intersects(query)); hit != tree.qend(); ++hit) {
        const auto& box = hit->first;
        const PlanarRect obs(box.min_corner().x(), box.min_corner().y(), box.max_corner().x(), box.max_corner().y());
        if (test(hit->second.first, obs, hit->second.second)) {
          return true;
        }
      }
      return false;
    };
    const auto same_layer = [&](int32_t obs_net, const PlanarRect& obs, const EXTLayerRect* obs_ptr) {
      const CutGaps gap(cut, obs);
      if (obs_net == net_idx) {
        return gap.overlap() && cut != obs;
      }
      if (obs_net == -1) {
        if (const Obstacle* def_obs = findObstacle(obs_ptr, false); def_obs != nullptr && def_obs->is_def_blockage()) {
          return gap.overlap() || (def_obs->get_min_spacing() > 0 && gap.closerThan(def_obs->get_min_spacing()));
        }
      }
      if (gap.overlap() || hasCutSpacingConflict(cut, obs, same_base)) {
        return true;
      }
      return obs_net >= 0 && hasCutSpacingConflict(cut, obs, same_eol) && violatesFixedCutEOL(_database, net_idx, coord, via, cut, obs_net, obs);
    };
    if (same != trees.end() && conflicts(same->second, radius, same_layer)) {
      return true;
    }
    const auto adjacent = [&](int32_t delta) {
      const CutSpacingRules rules = getCutSpacingRules(layer, delta);
      const int64_t reach = rules.reach();
      if (reach <= 0) {
        return false;
      }
      const auto tree = trees.find(idx + delta);
      if (tree == trees.end()) {
        return false;
      }
      return conflicts(tree->second, static_cast<int32_t>(std::min<int64_t>(reach, INT32_MAX)),
                       [&](int32_t obs_net, const PlanarRect& obs, const EXTLayerRect* obs_ptr) {
                         if (obs_net == -1) {
                           if (const Obstacle* def_obs = findObstacle(obs_ptr, false); def_obs != nullptr && def_obs->is_def_blockage()) {
                             return false;
                           }
                         }
                         return obs_net != net_idx && hasCutSpacingConflict(cut, obs, rules);
                       });
    };
    if (adjacent(-1) || adjacent(1)) {
      return true;
    }
    if (const auto macro = _macro_cut_trees.find(idx); macro != _macro_cut_trees.end()) {
      const auto query = RTUTIL.convertToBGRectInt(cut);
      const auto close = [&](const MacroCutTree::value_type& hit) {
        const auto& layer_obs = *hit.second;
        return std::ranges::any_of(layer_obs.obs_rect_list, [&](const PlanarRect& obs) { return CutGaps(cut, obs).closerThan(layer_obs.min_spacing); });
      };
      if (macro->second.qbegin(bgi::intersects(query) && bgi::satisfies(close)) != macro->second.qend()) {
        ids::VerificationOptions options;
        options.max_threads = 1;
        const std::vector<ids::Shape> result{RTI.getIDSShape(net_idx, LayerRect(cut, idx), false)};
        const auto violations = RTI.getViolationList({}, result, {ViolationType::kMacroObsSpacing}, {}, &options, true);
        if (std::ranges::any_of(violations, [](const Violation& v) { return v.get_violation_type() == ViolationType::kMacroObsSpacing; })) {
          return true;
        }
      }
    }
  }
  return false;
}

const ViaMaster* DataManager::findViaMaster(int32_t below_layer, int32_t via_idx) const
{
  const auto& masters = _database.get_layer_via_master_list();
  if (static_cast<size_t>(below_layer) >= masters.size() || static_cast<size_t>(via_idx) >= masters[below_layer].size()) {
    return nullptr;
  }
  return &masters[below_layer][via_idx];
}

bool DataManager::hasFixedCutObstacleConflict(int32_t net_idx, const AccessPoint& ap, int32_t below_layer) const
{
  const auto& vias = ap.get_candidate_via_list();
  bool matched = false;
  bool any_clean = false;
  for (const ViaMasterIdx& index : vias) {
    if (index.get_below_layer_idx() == below_layer) {
      matched = true;
      if (const auto* via = findViaMaster(below_layer, index.get_via_idx()); via && !hasFixedCutObstacleConflict(net_idx, ap.get_real_coord(), *via)) {
        any_clean = true;
        break;
      }
    }
  }
  if (matched) {
    return !any_clean;
  }
  if (!vias.empty()) {
    return true;
  }
  const auto* via = findViaMaster(below_layer, 0);
  return via && hasFixedCutObstacleConflict(net_idx, ap.get_real_coord(), *via);
}

bool DataManager::hasEscapeCutObstacleConflict(int32_t net_idx, const LayerCoord& coord, const ViaMaster& first_via) const
{
  if (hasFixedCutObstacleConflict(net_idx, coord, first_via))
    return true;

  // The first master may be non-default. Only the remaining mandatory steps use default vias.
  const int32_t below = first_via.get_below_enclosure().get_layer_idx();
  const int32_t outer = below == coord.get_layer_idx() ? first_via.get_above_enclosure().get_layer_idx() : below;
  if (outer >= _config.bottom_routing_layer_idx && outer <= _config.top_routing_layer_idx)
    return false;
  const auto plan
      = selectPinEscapePlan(false, outer, _config.bottom_routing_layer_idx, _config.top_routing_layer_idx, _database.get_routing_layer_list().size());
  for (int32_t step = std::min(outer, plan.target_layer_idx); step < std::max(outer, plan.target_layer_idx); ++step) {
    const auto* via = findViaMaster(step, 0);
    if (!via || hasFixedCutObstacleConflict(net_idx, coord, *via))
      return true;
  }
  return false;
}

bool DataManager::filterAccessPointVias(int32_t net_idx, AccessPoint& candidate, bool is_core) const
{
  if (!hasFixedCuts()) {
    return true;
  }
  const auto coord = candidate.getRealLayerCoord();
  const auto clean = [&](int32_t below, int32_t index = 0) {
    const auto* via = findViaMaster(below, index);
    return via && !hasEscapeCutObstacleConflict(net_idx, coord, *via);
  };
  auto& vias = candidate.get_candidate_via_list();
  if (!vias.empty()) {
    std::erase_if(vias, [&](const ViaMasterIdx& index) { return !clean(index.get_below_layer_idx(), index.get_via_idx()); });
    return !vias.empty();
  }

  const int32_t layer = candidate.get_layer_idx();
  const auto plan
      = selectPinEscapePlan(is_core, layer, _config.bottom_routing_layer_idx, _config.top_routing_layer_idx, _database.get_routing_layer_list().size());
  if (plan.isPlanar())
    return true;
  if (layer <= _config.bottom_routing_layer_idx || layer >= _config.top_routing_layer_idx || *plan.first_via_below_layer_idx < layer)
    return clean(*plan.first_via_below_layer_idx);
  const bool up = clean(layer);
  const bool down = clean(layer - 1);
  if (up != down) {
    vias.emplace_back(up ? layer : layer - 1, 0);
  }
  return up || down;
}

void DataManager::rebuildAccessPointRTree()
{
  auto& nets = _database.get_net_list();
  std::vector<size_t> offsets(nets.size() + 1);
#pragma omp parallel for schedule(static)
  for (size_t i = 0; i < nets.size(); ++i) {
    offsets[i + 1] = std::ranges::count_if(nets[i].get_pin_list(), [](Pin& pin) { return pin.get_access_point().get_layer_idx() >= 0; });
  }
  std::partial_sum(offsets.begin(), offsets.end(), offsets.begin());
  std::vector<Database::AccessPointRTree::value_type> value_list(offsets.back());
#pragma omp parallel for schedule(static)
  for (size_t i = 0; i < nets.size(); ++i) {
    Net& net = nets[i];
    size_t next = offsets[i];
    for (Pin& pin : net.get_pin_list()) {
      AccessPoint& access_point = pin.get_access_point();
      if (access_point.get_layer_idx() >= 0) {
        const auto& coord = access_point.get_real_coord();
        value_list[next++] = {RTUTIL.convertToBGRectInt(PlanarRect(coord, coord)), {net.get_net_idx(), &access_point}};
      }
    }
  }
  _database.get_access_point_rtree() = Database::AccessPointRTree(value_list);
}

void DataManager::rebuildGlobalResultRTree()
{
  _database.get_global_result_rtree().clear();
  _global_result_rtree_dirty = true;
}

void DataManager::ensureGlobalResultRTree()
{
  if (!_global_result_rtree_dirty.load(std::memory_order_acquire)) {
    return;
  }
  const std::lock_guard lock(_global_result_rtree_mutex);
  if (!_global_result_rtree_dirty.load(std::memory_order_relaxed)) {
    return;
  }
  size_t segment_count = 0;
  for (const auto& [net_idx, segments] : _database.get_net_global_result_map()) {
    segment_count += segments.size();
  }
  std::vector<Database::GlobalResultRTree::value_type> value_list;
  value_list.reserve(segment_count);
  for (auto& [net_idx, segment_list] : _database.get_net_global_result_map()) {
    for (int32_t segment_idx = 0; segment_idx < static_cast<int32_t>(segment_list.size()); segment_idx++) {
      Segment<LayerCoord>& segment = segment_list[segment_idx];
      PlanarRect segment_rect(
          std::min(segment.get_first().get_x(), segment.get_second().get_x()), std::min(segment.get_first().get_y(), segment.get_second().get_y()),
          std::max(segment.get_first().get_x(), segment.get_second().get_x()), std::max(segment.get_first().get_y(), segment.get_second().get_y()));
      value_list.emplace_back(RTUTIL.convertToBGRectInt(segment_rect), std::make_pair(net_idx, segment_idx));
    }
  }
  _database.get_global_result_rtree() = Database::GlobalResultRTree(value_list);
  _global_result_rtree_dirty.store(false, std::memory_order_release);
}

void DataManager::updateViolationToRTree(ChangeType change_type, const Violation& violation)
{
  Database::ViolationRTree& violation_rtree = _database.get_violation_rtree();
  Database::ViolationRTree::value_type violation_value(RTUTIL.convertToBGRectInt(violation.get_violation_shape().get_real_rect()), violation);
  if (change_type == ChangeType::kAdd) {
    std::vector<Database::ViolationRTree::value_type> value_list;
    violation_rtree.query(bgi::intersects(violation_value.first), std::back_inserter(value_list));
    for (auto& [rect, stored_violation] : value_list) {
      if (stored_violation == violation) {
        return;
      }
    }
    violation_rtree.insert(violation_value);
  } else if (change_type == ChangeType::kDel) {
    violation_rtree.remove(violation_value);
  }
}

void DataManager::replaceViolationRTree(const std::vector<Violation>& violation_list)
{
  std::set<Violation, CmpViolation> unique_violation_set(violation_list.begin(), violation_list.end());
  std::vector<Database::ViolationRTree::value_type> value_list;
  value_list.reserve(unique_violation_set.size());
  for (const Violation& violation : unique_violation_set) {
    value_list.emplace_back(RTUTIL.convertToBGRectInt(violation.get_violation_shape().get_real_rect()), violation);
  }
  _database.get_violation_rtree() = Database::ViolationRTree(value_list.begin(), value_list.end());
}

std::map<bool, std::map<int32_t, std::map<int32_t, std::set<EXTLayerRect*>>>> DataManager::getTypeLayerNetFixedRectMap(EXTPlanarRect& region)
{
  std::map<bool, std::map<int32_t, std::map<int32_t, std::set<EXTLayerRect*>>>> type_layer_net_fixed_rect_map;
  BGRectInt query_rect = RTUTIL.convertToBGRectInt(RTUTIL.getEnlargedRect(region.get_real_rect(), _database.get_detection_distance()));
  auto& type_layer_fixed_rect_rtree_map = _database.get_type_layer_fixed_rect_rtree_map();
  for (bool is_routing : {false, true}) {
    for (auto& [layer_idx, fixed_rect_rtree] : type_layer_fixed_rect_rtree_map[is_routing]) {
      std::vector<Database::FixedRectRTree::value_type> value_list;
      fixed_rect_rtree.query(bgi::intersects(query_rect), std::back_inserter(value_list));
      for (auto& [rect, net_fixed_rect] : value_list) {
        type_layer_net_fixed_rect_map[is_routing][layer_idx][net_fixed_rect.first].insert(net_fixed_rect.second);
      }
    }
  }
  return type_layer_net_fixed_rect_map;
}

std::map<int32_t, std::set<EXTLayerRect*>> DataManager::getNetFixedRectMap(bool is_routing, EXTLayerRect& region)
{
  std::map<int32_t, std::set<EXTLayerRect*>> net_fixed_rect_map;
  forEachFixedRect(is_routing, LayerRect(region.get_real_rect(), region.get_layer_idx()),
                   [&](int32_t net_idx, EXTLayerRect* rect) { net_fixed_rect_map[net_idx].insert(rect); });
  return net_fixed_rect_map;
}

std::vector<MacroObsLayer*> DataManager::getMacroObsLayerList(EXTPlanarRect& region)
{
  std::vector<MacroObsLayer*> macro_obs_layer_list;
  PlanarRect& region_rect = region.get_real_rect();
  for (MacroObs& macro_obs : _database.get_macro_obs_list()) {
    for (MacroObsLayer& macro_obs_layer : macro_obs.obs_layer_list) {
      PlanarRect enlarged_region_rect = RTUTIL.getEnlargedRect(region_rect, macro_obs_layer.min_spacing);
      if (!RTUTIL.isClosedOverlap(macro_obs_layer.bounding_box, enlarged_region_rect)) {
        continue;
      }
      macro_obs_layer_list.push_back(&macro_obs_layer);
    }
  }
  return macro_obs_layer_list;
}

std::vector<Violation> DataManager::getViolationList(EXTPlanarRect& region)
{
  std::vector<Violation> violation_list;
  if (region == _database.get_die()) {
    violation_list.reserve(_database.get_violation_rtree().size());
    for (const auto& [rect, violation] : _database.get_violation_rtree()) {
      violation_list.push_back(violation);
    }
    std::sort(violation_list.begin(), violation_list.end(), CmpViolation());
    return violation_list;
  }
  BGRectInt query_rect = RTUTIL.convertToBGRectInt(region.get_real_rect());
  std::vector<Database::ViolationRTree::value_type> value_list;
  _database.get_violation_rtree().query(bgi::intersects(query_rect), std::back_inserter(value_list));
  for (auto& [rect, violation] : value_list) {
    violation_list.push_back(std::move(violation));
  }
  std::sort(violation_list.begin(), violation_list.end(), CmpViolation());
  return violation_list;
}

std::vector<Violation> DataManager::getViolationList(EXTLayerRect& region)
{
  std::vector<Violation> violation_list;
  BGRectInt query_rect = RTUTIL.convertToBGRectInt(region.get_real_rect());
  std::vector<Database::ViolationRTree::value_type> value_list;
  _database.get_violation_rtree().query(bgi::intersects(query_rect), std::back_inserter(value_list));
  for (auto& [rect, violation] : value_list) {
    if (violation.get_violation_shape().get_layer_idx() == region.get_layer_idx()) {
      violation_list.push_back(std::move(violation));
    }
  }
  std::sort(violation_list.begin(), violation_list.end(), CmpViolation());
  return violation_list;
}

std::map<int32_t, std::set<AccessPoint*, CmpAccessPoint>> DataManager::getNetAccessPointMap(EXTPlanarRect& region)
{
  std::map<int32_t, std::set<AccessPoint*, CmpAccessPoint>> net_access_point_map;
  PlanarRect query_rect = RTUTIL.getEnlargedRect(region.get_real_rect(), _database.get_detection_distance());
  std::vector<Database::AccessPointRTree::value_type> value_list;
  _database.get_access_point_rtree().query(bgi::intersects(RTUTIL.convertToBGRectInt(query_rect)), std::back_inserter(value_list));
  for (auto& [rect, net_access_point] : value_list) {
    net_access_point_map[net_access_point.first].insert(net_access_point.second);
  }
  return net_access_point_map;
}

std::map<int32_t, std::vector<Segment<LayerCoord>>> DataManager::getNetGlobalResultMap(EXTPlanarRect& region)
{
  if (region == _database.get_die()) {
    return _database.get_net_global_result_map();
  }
  ensureGlobalResultRTree();
  std::map<int32_t, std::vector<Segment<LayerCoord>>> net_global_result_map;
  std::vector<Database::GlobalResultRTree::value_type> value_list;
  _database.get_global_result_rtree().query(bgi::intersects(RTUTIL.convertToBGRectInt(region.get_grid_rect())), std::back_inserter(value_list));
  for (auto& [rect, net_segment_idx] : value_list) {
    net_global_result_map[net_segment_idx.first].push_back(_database.get_net_global_result_map().at(net_segment_idx.first).at(net_segment_idx.second));
  }
  return net_global_result_map;
}

std::map<int32_t, std::set<Segment<LayerCoord>*>> DataManager::getNetDetailedResultMap(EXTPlanarRect& region)
{
  std::map<int32_t, std::set<Segment<LayerCoord>*>> net_detailed_result_map;
  Die& die = _database.get_die();
  if (region == die) {
    for (auto& [net_idx, segment_list] : _database.get_net_detailed_result_map()) {
      for (Segment<LayerCoord>& segment : segment_list) {
        net_detailed_result_map[net_idx].insert(&segment);
      }
    }
    return net_detailed_result_map;
  }
  int32_t detection_distance = _database.get_detection_distance();
  for (auto& [net_idx, segment_list] : _database.get_net_detailed_result_map()) {
    for (Segment<LayerCoord>& segment : segment_list) {
      for (NetShape& net_shape : getNetDetailedShapeList(net_idx, segment)) {
        PlanarRect real_rect = RTUTIL.getEnlargedRect(net_shape, detection_distance);
        if (!RTUTIL.hasRegularRect(real_rect, die.get_real_rect())) {
          continue;
        }
        PlanarRect grid_rect = RTUTIL.getClosedGCellGridRect(RTUTIL.getRegularRect(real_rect, die.get_real_rect()), _database.get_gcell_axis());
        if (RTUTIL.isClosedOverlap(grid_rect, region.get_grid_rect())) {
          net_detailed_result_map[net_idx].insert(&segment);
          break;
        }
      }
    }
  }
  return net_detailed_result_map;
}

std::map<int32_t, std::set<EXTLayerRect*>> DataManager::getNetDetailedPatchMap(EXTPlanarRect& region)
{
  std::map<int32_t, std::set<EXTLayerRect*>> net_detailed_patch_map;
  Die& die = _database.get_die();
  if (region == die) {
    for (auto& [net_idx, patch_list] : _database.get_net_detailed_patch_map()) {
      for (EXTLayerRect& patch : patch_list) {
        net_detailed_patch_map[net_idx].insert(&patch);
      }
    }
    return net_detailed_patch_map;
  }
  int32_t detection_distance = _database.get_detection_distance();
  for (auto& [net_idx, patch_list] : _database.get_net_detailed_patch_map()) {
    for (EXTLayerRect& patch : patch_list) {
      PlanarRect real_rect = RTUTIL.getEnlargedRect(patch.get_real_rect(), detection_distance);
      if (!RTUTIL.hasRegularRect(real_rect, die.get_real_rect())) {
        continue;
      }
      PlanarRect grid_rect = RTUTIL.getClosedGCellGridRect(RTUTIL.getRegularRect(real_rect, die.get_real_rect()), _database.get_gcell_axis());
      if (RTUTIL.isClosedOverlap(grid_rect, region.get_grid_rect())) {
        net_detailed_patch_map[net_idx].insert(&patch);
      }
    }
  }
  return net_detailed_patch_map;
}

#endif

#if 1  // 获得NetShapeList

std::vector<NetShape> DataManager::getNetGlobalShapeList(int32_t net_idx, Segment<LayerCoord>& segment)
{
  std::vector<NetShape> net_shape_list;
  for (NetShape& net_shape : getNetGlobalShapeList(net_idx, segment.get_first(), segment.get_second())) {
    net_shape_list.push_back(net_shape);
  }
  return net_shape_list;
}

std::vector<NetShape> DataManager::getNetGlobalShapeList(int32_t net_idx, LayerCoord& first_coord, LayerCoord& second_coord)
{
  ScaleAxis& gcell_axis = _database.get_gcell_axis();
  std::map<int32_t, std::vector<int32_t>>& routing_to_adjacent_cut_map = _database.get_routing_to_adjacent_cut_map();

  PlanarRect first_gcell = RTUTIL.getRealRectByGCell(first_coord, gcell_axis);
  int32_t first_layer_idx = first_coord.get_layer_idx();
  PlanarRect second_gcell = RTUTIL.getRealRectByGCell(second_coord, gcell_axis);
  int32_t second_layer_idx = second_coord.get_layer_idx();

  std::vector<NetShape> net_shape_list;
  if (first_layer_idx != second_layer_idx) {
    RTUTIL.swapByASC(first_layer_idx, second_layer_idx);
    for (int32_t routing_layer_idx = first_layer_idx; routing_layer_idx < second_layer_idx; routing_layer_idx++) {
      int32_t cut_layer_idx = -1;
      {
        std::vector<int32_t>& cut_layer_idx_list = routing_to_adjacent_cut_map[routing_layer_idx];
        cut_layer_idx = *std::max_element(cut_layer_idx_list.begin(), cut_layer_idx_list.end());
      }
      LayerRect gcell_rect(first_gcell, cut_layer_idx);
      net_shape_list.emplace_back(net_idx, gcell_rect, false);
    }
  } else {
    LayerRect gcell_rect(RTUTIL.getBoundingBox({first_gcell, second_gcell}), first_layer_idx);
    net_shape_list.emplace_back(net_idx, gcell_rect, true);
  }
  return net_shape_list;
}

namespace {

void forEachDetailedVia(Database& database, const Segment<LayerCoord>& segment, const auto& visit)
{
  const auto& first = segment.get_first();
  const auto& second = segment.get_second();
  const auto below = std::min(first.get_layer_idx(), second.get_layer_idx());
  const auto above = std::max(first.get_layer_idx(), second.get_layer_idx());
  auto& masters = database.get_layer_via_master_list();
  const auto& via = segment.get_via_master_idx();
  if (above - below == 1 && first.get_planar_coord() == second.get_planar_coord() && via.isValid() && via.get_below_layer_idx() == below
      && size_t(below) < masters.size() && size_t(via.get_via_idx()) < masters[below].size()) {
    visit(masters[below][via.get_via_idx()]);
    return;
  }
  for (int32_t layer = below; layer < above; ++layer) {
    visit(masters[layer].front());
  }
}

}  // namespace

size_t DataManager::getNetDetailedShapeCount(const Segment<LayerCoord>& segment)
{
  if (segment.get_first().get_layer_idx() == segment.get_second().get_layer_idx()) {
    return 1;
  }
  size_t count = 0;
  forEachDetailedVia(_database, segment, [&](ViaMaster& via) { count += 2 + via.get_cut_shape_list().size(); });
  return count;
}

#ifdef IRT_REPLAY_TEST_COUNTERS
thread_local size_t replay_shape_expansions = 0;
#endif

void DataManager::getNetDetailedShapeList(int32_t net_idx, const Segment<LayerCoord>& segment, std::vector<NetShape>& shapes)
{
#ifdef IRT_REPLAY_TEST_COUNTERS
  ++replay_shape_expansions;
#endif
  shapes.clear();
  const auto& first = segment.get_first();
  const auto& second = segment.get_second();
  if (first.get_layer_idx() == second.get_layer_idx()) {
    const auto layer = first.get_layer_idx();
    const auto half_width = _database.get_routing_layer_list()[layer].get_min_width() / 2;
    shapes.emplace_back(net_idx, LayerRect(RTUTIL.getEnlargedRect(first, second, half_width), layer), true);
    return;
  }
  forEachDetailedVia(_database, segment, [&](ViaMaster& via) {
    for (const auto* enclosure : {&via.get_above_enclosure(), &via.get_below_enclosure()}) {
      shapes.emplace_back(net_idx, LayerRect(RTUTIL.getOffsetRect(*enclosure, first), enclosure->get_layer_idx()), true);
    }
    for (const auto& cut : via.get_cut_shape_list()) {
      shapes.emplace_back(net_idx, LayerRect(RTUTIL.getOffsetRect(cut, first), via.get_cut_layer_idx()), false);
    }
  });
}

std::vector<NetShape> DataManager::getNetDetailedShapeList(int32_t net_idx, Segment<LayerCoord>& segment)
{
  std::vector<NetShape> shapes;
  getNetDetailedShapeList(net_idx, segment, shapes);
  return shapes;
}

#endif

namespace {

// Count track intervals across all runs of a pitch. Ordered keys break ties toward finer tracks.
struct TrackRun
{
  int64_t count = 0;
  int32_t start = std::numeric_limits<int32_t>::max();
};

std::pair<int32_t, int32_t> representativeTrack(const std::vector<ScaleGrid>& grids)
{
  if (grids.size() == 1 && grids.front().get_step_length() > 0)
    return {grids.front().get_step_length(), grids.front().get_start_line()};
  std::map<int32_t, TrackRun> runs;
  for (const auto& grid : grids) {
    const auto pitch = grid.get_step_length();
    if (pitch <= 0)
      continue;
    auto& run = runs[pitch];
    const int64_t span = int64_t{grid.get_end_line()} - grid.get_start_line();
    run.count += grid.get_step_num() > 0 ? grid.get_step_num() : std::max<int64_t>(1, span / pitch);
    run.start = std::min(run.start, grid.get_start_line());
  }
  if (!runs.empty()) {
    const auto& [pitch, run] = *std::ranges::max_element(runs, {}, [](const auto& entry) { return entry.second.count; });
    return {pitch, run.start};
  }
  return {};
}

std::pair<int32_t, int32_t> representativeTrack(RoutingLayer& layer)
{
  auto preferred = representativeTrack(layer.getPreferTrackGridList());
  return preferred.first > 0 ? preferred : representativeTrack(layer.getNonPreferTrackGridList());
}

std::span<RoutingLayer> activeRoutingLayers(std::span<RoutingLayer> layers, const Config& config)
{
  const auto bottom = config.bottom_routing_layer_idx;
  const auto top = config.top_routing_layer_idx;
  if (bottom < 0 || top < bottom || size_t(bottom) >= layers.size())
    return layers;
  return layers.first(std::min(layers.size(), size_t(top) + 1)).subspan(bottom);
}

}  // namespace

DataManager::TrackSources DataManager::getLandingTrackSources(int32_t layer_idx, bool is_x, int32_t bottom_layer_idx, int32_t top_layer_idx)
{
  auto& layers = _database.get_routing_layer_list();
  const auto tracks = [&](int32_t z) {
    auto& axis = layers[z].get_track_axis();
    return is_x ? &axis.get_x_scale_list() : &axis.get_y_scale_list();
  };
  TrackSources sources{};
  if (layers[layer_idx].isPreferH() == is_x) {
    // Outside the routing window, follow the pin escape path toward it.
    if (bottom_layer_idx < 0) {
      bottom_layer_idx = _config.bottom_routing_layer_idx;
      top_layer_idx = _config.top_routing_layer_idx;
      if (bottom_layer_idx < 0 || top_layer_idx < bottom_layer_idx) {
        bottom_layer_idx = 0;
        top_layer_idx = static_cast<int32_t>(layers.size()) - 1;
      }
      if (bottom_layer_idx == top_layer_idx) {
        const auto escape = selectPinEscapePlan(true, layer_idx, bottom_layer_idx, top_layer_idx, layers.size());
        bottom_layer_idx = std::min(bottom_layer_idx, escape.target_layer_idx);
        top_layer_idx = std::max(top_layer_idx, escape.target_layer_idx);
      }
      bottom_layer_idx = std::min(bottom_layer_idx, layer_idx);
      top_layer_idx = std::max(top_layer_idx, layer_idx);
    }
    size_t n = 0;
    for (int32_t z : {layer_idx - 1, layer_idx + 1}) {
      if (z >= bottom_layer_idx && z <= top_layer_idx && size_t(z) < layers.size() && layers[z].isPreferH() != is_x && !tracks(z)->empty()) {
        sources[n++] = tracks(z);
      }
    }
  }
  if (!sources[0]) {
    sources[0] = tracks(layer_idx);
  }
  return sources;
}

std::vector<int32_t> DataManager::getLandingTracks(int32_t layer_idx, bool is_x, int32_t low_coord, int32_t high_coord, int32_t bottom_layer_idx,
                                                   int32_t top_layer_idx)
{
  std::vector<int32_t> result;
  if (low_coord > high_coord) {
    return result;
  }
  for (const auto* tracks : getLandingTrackSources(layer_idx, is_x, bottom_layer_idx, top_layer_idx)) {
    if (!tracks) {
      break;
    }
    const auto first = std::lower_bound(tracks->begin(), tracks->end(), low_coord);
    const auto last = std::upper_bound(first, tracks->end(), high_coord);
    const auto split = result.size();
    result.insert(result.end(), first, last);
    if (split) {
      std::inplace_merge(result.begin(), result.begin() + split, result.end());
      result.erase(std::unique(result.begin(), result.end()), result.end());
    }
  }
  return result;
}

int32_t DataManager::getNearestLandingTrack(int32_t layer_idx, bool is_x, int32_t coord)
{
  std::pair<int64_t, int32_t> best{INT64_MAX, coord};
  const auto consider = [&](int32_t track) { best = std::min(best, std::pair{std::abs(int64_t{track} - coord), track}); };
  for (const auto* tracks : getLandingTrackSources(layer_idx, is_x, -1, -1)) {
    if (!tracks) {
      break;
    }
    const auto it = std::lower_bound(tracks->begin(), tracks->end(), coord);
    if (it != tracks->end()) {
      consider(*it);
    }
    if (it != tracks->begin()) {
      consider(*std::prev(it));
    }
  }
  return best.second;
}

std::vector<LayerRect> DataManager::getCrossingWireList(const EXTLayerRect& region)
{
  const auto z = region.get_layer_idx();
  auto& layer = _database.get_routing_layer_list()[z];
  const auto& die = _database.get_die();
  const bool horizontal = layer.isPreferH();
  const auto& axis = layer.get_track_axis();
  const auto& tracks = horizontal ? axis.get_y_scale_list() : axis.get_x_scale_list();
  const auto lo = horizontal ? region.get_real_ll_y() : region.get_real_ll_x();
  const auto hi = horizontal ? region.get_real_ur_y() : region.get_real_ur_x();
  const auto boundary = horizontal ? die.get_real_ur_y() : die.get_real_ur_x();
  const int32_t half = layer.get_min_width() / 2;
  std::vector<LayerRect> wires;
  for (auto it = std::lower_bound(tracks.begin(), tracks.end(), lo); it != tracks.end() && (*it < hi || (*it == hi && hi == boundary)); ++it) {
    if (horizontal)
      wires.emplace_back(region.get_real_ll_x(), *it - half, region.get_real_ur_x(), *it + half, z);
    else
      wires.emplace_back(*it - half, region.get_real_ll_y(), *it + half, region.get_real_ur_y(), z);
  }
  return wires;
}

int32_t DataManager::getReferencePitch()
{
  std::map<int32_t, int32_t> votes;
  for (auto& layer : activeRoutingLayers(_database.get_routing_layer_list(), _config)) {
    const auto pitch = representativeTrack(layer).first;
    if (pitch > 0)
      ++votes[pitch];
  }
  // A positive step also guarantees progress for empty or singleton track grids.
  return votes.empty() ? 1 : std::ranges::max_element(votes, {}, [](const auto& vote) { return vote.second; })->first;
}

int32_t DataManager::getReferenceOffset(Direction direction)
{
  const auto reference = getReferencePitch();
  int best_rank = 3;
  std::map<int32_t, int32_t> starts;
  for (auto& layer : activeRoutingLayers(_database.get_routing_layer_list(), _config)) {
    const auto [pitch, start] = representativeTrack(direction == Direction::kVertical ? layer.getXTrackGridList() : layer.getYTrackGridList());
    if (pitch <= 0)
      continue;
    const int rank = layer.get_prefer_direction() != direction ? 2 : pitch != reference ? 1 : 0;
    if (rank < best_rank) {
      best_rank = rank;
      starts.clear();
    }
    if (rank == best_rank)
      ++starts[start];
  }
  return starts.empty() ? 0 : std::ranges::max_element(starts, {}, [](const auto& vote) { return vote.second; })->first;
}

int32_t DataManager::getLayerPitch(int32_t layer_idx)
{
  auto& layers = _database.get_routing_layer_list();
  if (layer_idx >= 0 && size_t(layer_idx) < layers.size()) {
    const auto pitch = representativeTrack(layers[layer_idx]).first;
    if (pitch > 0)
      return pitch;
  }
  return getReferencePitch();
}

int32_t DataManager::getViolationPitch(const Violation& violation)
{
  const auto& adjacent = _database.get_cut_to_adjacent_routing_map();
  auto& layers = _database.get_routing_layer_list();
  int32_t pitch = 0;
  const auto include = [&](int32_t z) {
    if (z >= 0 && size_t(z) < layers.size())
      pitch = std::max(pitch, representativeTrack(layers[z]).first);
  };
  const auto visit = [&](int32_t idx, bool routing) {
    if (routing) {
      include(idx);
    } else if (auto it = adjacent.find(idx); it != adjacent.end()) {
      for (auto z : it->second)
        include(z);
    }
  };
  const auto shape = violation.get_violation_shape().get_layer_idx();
  visit(shape, violation.get_is_routing());
  if (shape != violation.get_origin_layer_idx() || violation.get_is_routing() != violation.get_origin_is_routing())
    visit(violation.get_origin_layer_idx(), violation.get_origin_is_routing());
  if (!violation.get_origin_is_routing() && violation.get_violation_type() == ViolationType::kDifferentLayerCutSpacing) {
    const auto origin = violation.get_origin_layer_idx();
    if (origin >= 0 && origin < std::numeric_limits<int32_t>::max())
      visit(origin + 1, false);
  }
  return pitch > 0 ? pitch : getReferencePitch();
}

// private

DataManager* DataManager::_dm_instance = nullptr;

#if 1  // build

void DataManager::buildConfig()
{
  /////////////////////////////////////////////
  // **********        RT         ********** //
  _config.temp_directory_path = std::filesystem::absolute(_config.temp_directory_path);
  _config.temp_directory_path += "/";
  _config.log_file_path = _config.temp_directory_path + "rt.log";
  if (_config.bottom_routing_layer.empty()) {
    _config.bottom_routing_layer = _database.get_routing_layer_list().front().get_layer_name();
  }
  if (_config.top_routing_layer.empty()) {
    _config.top_routing_layer = _database.get_routing_layer_list().back().get_layer_name();
  }
  _config.bottom_routing_layer_idx = _database.get_routing_layer_name_to_idx_map()[_config.bottom_routing_layer];
  _config.top_routing_layer_idx = _database.get_routing_layer_name_to_idx_map()[_config.top_routing_layer];
  if (_config.bottom_routing_layer_idx >= _config.top_routing_layer_idx) {
    RTLOG.error(Loc::current(), "The routing layer should be at least two layers!");
  }
  // **********    DataManager    ********** //
  _config.dm_temp_directory_path = _config.temp_directory_path + "data_manager/";
  // **********     DRCEngine     ********** //
  _config.de_temp_directory_path = _config.temp_directory_path + "drc_engine/";
  // **********     GDSPlotter    ********** //
  _config.gp_temp_directory_path = _config.temp_directory_path + "gds_plotter/";
  // **********    PinAccessor    ********** //
  _config.pa_temp_directory_path = _config.temp_directory_path + "pin_accessor/";
  // ********     SupplyAnalyzer    ******** //
  _config.sa_temp_directory_path = _config.temp_directory_path + "supply_analyzer/";
  // ********     PlanarRouter     ******** //
  _config.pr_temp_directory_path = _config.temp_directory_path + "planar_router/";
  // **********   LayerAssigner   ********** //
  _config.la_temp_directory_path = _config.temp_directory_path + "layer_assigner/";
  // **********    SpaceRouter    ********** //
  _config.sr_temp_directory_path = _config.temp_directory_path + "space_router/";
  // **********   TrackAssigner   ********** //
  _config.ta_temp_directory_path = _config.temp_directory_path + "track_assigner/";
  // **********  DetailedRouter   ********** //
  _config.dr_temp_directory_path = _config.temp_directory_path + "detailed_router/";
  // ********** ViolationReporter ********** //
  _config.vr_temp_directory_path = _config.temp_directory_path + "violation_reporter/";
  // **********    EarlyRouter    ********** //
  _config.er_temp_directory_path = _config.temp_directory_path + "early_router/";
  /////////////////////////////////////////////
  // **********        RT         ********** //
  // A resume may store its checkpoints inside the routing work directory.
  const char* resume = std::getenv("ECC_RT_RESUME_FROM");
  const char* checkpoint = std::getenv("ECC_RT_CHECKPOINT_DIR");
  bool keep_work_directory = false;
  if (resume && *resume && checkpoint && *checkpoint) {
    const auto work = std::filesystem::weakly_canonical(std::filesystem::path(_config.temp_directory_path).parent_path());
    const auto saved = std::filesystem::weakly_canonical(checkpoint);
    keep_work_directory = std::ranges::mismatch(work, saved).in1 == work.end();
  }
  if (!keep_work_directory) {
    RTUTIL.removeDir(_config.temp_directory_path);
  }
  RTUTIL.createDir(_config.temp_directory_path);
  RTUTIL.createDirByFile(_config.log_file_path);
  // **********    DataManager    ********** //
  RTUTIL.createDir(_config.dm_temp_directory_path);
  // **********     DRCEngine     ********** //
  RTUTIL.createDir(_config.de_temp_directory_path);
  // **********    GDSPlotter     ********** //
  RTUTIL.createDir(_config.gp_temp_directory_path);
  // **********    PinAccessor    ********** //
  RTUTIL.createDir(_config.pa_temp_directory_path);
  // **********  SupplyAnalyzer   ********** //
  RTUTIL.createDir(_config.sa_temp_directory_path);
  // **********    PlanarRouter    ********** //
  RTUTIL.createDir(_config.pr_temp_directory_path);
  // **********   LayerAssigner   ********** //
  RTUTIL.createDir(_config.la_temp_directory_path);
  // **********    SpaceRouter    ********** //
  RTUTIL.createDir(_config.sr_temp_directory_path);
  // **********   TrackAssigner   ********** //
  RTUTIL.createDir(_config.ta_temp_directory_path);
  // **********  DetailedRouter   ********** //
  RTUTIL.createDir(_config.dr_temp_directory_path);
  // ********** ViolationReporter ********** //
  RTUTIL.createDir(_config.vr_temp_directory_path);
  // **********    EarlyRouter    ********** //
  RTUTIL.createDir(_config.er_temp_directory_path);
  /////////////////////////////////////////////
  RTLOG.openLogFileStream(_config.log_file_path);
}

void DataManager::buildDatabase()
{
  buildLayerList();
  buildLayerInfo();
  buildGCellAxis();
  buildDie();
  buildMacroList();
  buildMacroObsList();
  buildLayerViaMasterList();
  buildLayerViaMasterInfo();
  buildObstacleList();
  buildNetList();
  buildDetectionDistance();
  buildGCellMap();
  buildFixRectMap();
}

void DataManager::buildLayerList()
{
  transLayerList();
  makeLayerList();
  checkLayerList();
}

void DataManager::transLayerList()
{
  std::map<int32_t, int32_t>& routing_idb_layer_id_to_idx_map = _database.get_routing_idb_layer_id_to_idx_map();
  std::map<int32_t, int32_t>& cut_idb_layer_id_to_idx_map = _database.get_cut_idb_layer_id_to_idx_map();

  for (RoutingLayer& routing_layer : _database.get_routing_layer_list()) {
    routing_layer.set_layer_idx(routing_idb_layer_id_to_idx_map[routing_layer.get_layer_idx()]);
  }
  for (CutLayer& cut_layer_list : _database.get_cut_layer_list()) {
    cut_layer_list.set_layer_idx(cut_idb_layer_id_to_idx_map[cut_layer_list.get_layer_idx()]);
  }
}

void DataManager::makeLayerList()
{
  makeRoutingLayerList();
  makeCutLayerList();
}

void DataManager::makeRoutingLayerList()
{
  Die& die = _database.get_die();
  std::vector<RoutingLayer>& routing_layer_list = _database.get_routing_layer_list();

  for (auto& layer : routing_layer_list) {
    const auto& source = layer.get_track_axis();
    const auto normalize = [&](bool x, int64_t lo, int64_t hi) {
      std::vector<ScaleGrid> grids;
      for (const auto& grid : x ? source.get_x_grid_list() : source.get_y_grid_list()) {
        const int64_t step = grid.get_step_length();
        if (step <= 0)
          continue;
        int64_t start = grid.get_start_line();
        int64_t limit = hi;
        if (source.isFinite(x)) {
          const int64_t half_width = std::max<int64_t>(0, layer.get_min_width() / 2);
          const int64_t min_center = lo + half_width;
          const int64_t max_center = hi - half_width;
          limit = std::min(max_center, start + grid.get_step_num() * step);
          if (start < min_center) {
            start += ((min_center - start + step - 1) / step) * step;
          }
        } else {
          // Keep the die-relative phase and one pitch of clearance at each edge.
          start = lo + step + (start % step + step) % step;
          limit -= step;
        }
        if (start > limit)
          continue;
        const int64_t intervals = (limit - start) / step;
        if (intervals > INT32_MAX)
          throw std::overflow_error("Track count exceeds grid range");
        auto& run = grids.emplace_back();
        run.set_start_line(start);
        run.set_step_length(step);
        run.set_step_num(intervals);
        run.set_end_line(start + intervals * step);
      }
      const auto key = [](const ScaleGrid& g) { return std::tuple{g.get_start_line(), g.get_step_length(), g.get_step_num()}; };
      std::ranges::sort(grids, {}, key);
      grids.erase(std::ranges::unique(grids, {}, key).begin(), grids.end());
      return grids;
    };
    ScaleAxis axis;
    axis.set_x_grid_list(normalize(true, die.get_real_ll_x(), die.get_real_ur_x()));
    axis.set_y_grid_list(normalize(false, die.get_real_ll_y(), die.get_real_ur_y()));
    layer.set_track_axis(axis);
  }
}

void DataManager::makeCutLayerList()
{
  std::vector<CutLayer>& cut_layer_list = _database.get_cut_layer_list();

  if (cut_layer_list.empty())
    return;
  for (auto& layer : cut_layer_list) {
    if (layer.get_below_spacing() > 0 && layer.get_below_prl_spacing() <= 0)
      layer.set_below_prl_spacing(layer.get_below_spacing());
  }
  for (size_t i = 1; i < cut_layer_list.size(); i++) {
    CutLayer& pre_cut_layer = cut_layer_list[i - 1];
    CutLayer& curr_cut_layer = cut_layer_list[i];
    pre_cut_layer.set_above_spacing(curr_cut_layer.get_below_spacing());
    pre_cut_layer.set_above_prl(curr_cut_layer.get_below_prl());
    pre_cut_layer.set_above_prl_spacing(curr_cut_layer.get_below_prl_spacing());
  }
  cut_layer_list.back().set_above_spacing(0);
  cut_layer_list.back().set_above_prl(0);
  cut_layer_list.back().set_above_prl_spacing(0);
}

void DataManager::checkLayerList()
{
  std::vector<RoutingLayer>& routing_layer_list = _database.get_routing_layer_list();
  std::vector<CutLayer>& cut_layer_list = _database.get_cut_layer_list();

  if (routing_layer_list.empty()) {
    RTLOG.error(Loc::current(), "The routing_layer_list is empty!");
  }
  if (cut_layer_list.empty() && _config.bottom_routing_layer_idx < _config.top_routing_layer_idx) {
    RTLOG.error(Loc::current(), "The cut_layer_list is empty!");
  }
  const auto active = activeRoutingLayers(routing_layer_list, _config);
  for (auto& routing_layer : active) {
    std::string& layer_name = routing_layer.get_layer_name();
    if (routing_layer.getPreferTrackGridList().empty())
      RTLOG.error(Loc::current(), "No preferred tracks on active layer ", layer_name);
    if (routing_layer.get_prefer_direction() == Direction::kNone) {
      RTLOG.error(Loc::current(), "The layer '", layer_name, "' prefer_direction is none!");
    }
    for (ScaleGrid& x_track_grid : routing_layer.getXTrackGridList()) {
      if (x_track_grid.get_step_length() <= 0 || x_track_grid.get_step_num() < 0) {
        RTLOG.error(Loc::current(), "The layer '", layer_name, "' x_track_grid step length '", x_track_grid.get_step_length(), "' is wrong!");
      }
    }
    for (ScaleGrid& y_track_grid : routing_layer.getYTrackGridList()) {
      if (y_track_grid.get_step_length() <= 0 || y_track_grid.get_step_num() < 0) {
        RTLOG.error(Loc::current(), "The layer '", layer_name, "' y_track_grid step length '", y_track_grid.get_step_length(), "' is wrong!");
      }
    }
    SpacingTable& prl_spacing_table = routing_layer.get_prl_spacing_table();
    if (prl_spacing_table.get_width_list().empty()) {
      RTLOG.error(Loc::current(), "The layer '", layer_name, "' spacing width_list is empty!");
    }
    if (routing_layer.get_notch_spacing() == -1) {
      RTLOG.error(Loc::current(), "The layer '", layer_name, "' notch_spacing == -1!");
    }
    if (prl_spacing_table.get_parallel_length_list().empty()) {
      RTLOG.error(Loc::current(), "The layer '", layer_name, "' spacing parallel_length_list is empty!");
    }
    if (routing_layer.get_eol_spacing() == -1) {
      RTLOG.error(Loc::current(), "The layer '", layer_name, "' eol_spacing == -1!");
    }
    if (routing_layer.get_eol_within() == -1) {
      RTLOG.error(Loc::current(), "The layer '", layer_name, "' eol_within == -1!");
    }
  }
  for (CutLayer& cut_layer : cut_layer_list) {
    if (cut_layer.get_layer_order() <= active.front().get_layer_order() || cut_layer.get_layer_order() >= active.back().get_layer_order())
      continue;
    std::string& layer_name = cut_layer.get_layer_name();
    if (cut_layer.get_curr_spacing() == -1) {
      RTLOG.error(Loc::current(), "The layer '", layer_name, "' curr_spacing == -1!");
    }
    if (cut_layer.get_curr_prl() == -1) {
      RTLOG.error(Loc::current(), "The layer '", layer_name, "' curr_prl == -1!");
    }
    if (cut_layer.get_curr_prl_spacing() == -1) {
      RTLOG.error(Loc::current(), "The layer '", layer_name, "' curr_prl_spacing == -1!");
    }
    if (cut_layer.get_curr_eol_spacing() == -1) {
      RTLOG.error(Loc::current(), "The layer '", layer_name, "' curr_eol_spacing == -1!");
    }
    if (cut_layer.get_above_spacing() == -1) {
      RTLOG.error(Loc::current(), "The layer '", layer_name, "' above_spacing == -1!");
    }
    if (cut_layer.get_above_prl() == -1) {
      RTLOG.error(Loc::current(), "The layer '", layer_name, "' above_prl == -1!");
    }
    if (cut_layer.get_above_prl_spacing() == -1) {
      RTLOG.error(Loc::current(), "The layer '", layer_name, "' above_prl_spacing == -1!");
    }
    if (cut_layer.get_below_spacing() == -1) {
      RTLOG.error(Loc::current(), "The layer '", layer_name, "' below_spacing == -1!");
    }
    if (cut_layer.get_below_prl() == -1) {
      RTLOG.error(Loc::current(), "The layer '", layer_name, "' below_prl == -1!");
    }
    if (cut_layer.get_below_prl_spacing() == -1) {
      RTLOG.error(Loc::current(), "The layer '", layer_name, "' below_prl_spacing == -1!");
    }
  }
}

void DataManager::buildLayerInfo()
{
  std::map<int32_t, std::vector<int32_t>>& routing_to_adjacent_cut_map = _database.get_routing_to_adjacent_cut_map();
  std::map<int32_t, std::vector<int32_t>>& cut_to_adjacent_routing_map = _database.get_cut_to_adjacent_routing_map();

  std::vector<std::tuple<int32_t, bool, int32_t>> order_routing_layer_list;
  for (RoutingLayer& routing_layer : _database.get_routing_layer_list()) {
    order_routing_layer_list.emplace_back(routing_layer.get_layer_order(), true, routing_layer.get_layer_idx());
  }
  for (CutLayer& cut_layer : _database.get_cut_layer_list()) {
    order_routing_layer_list.emplace_back(cut_layer.get_layer_order(), false, cut_layer.get_layer_idx());
  }
  std::sort(order_routing_layer_list.begin(), order_routing_layer_list.end(),
            [](std::tuple<int32_t, bool, int32_t>& a, std::tuple<int32_t, bool, int32_t>& b) { return std::get<0>(a) < std::get<0>(b); });
  for (int32_t i = 0; i < static_cast<int32_t>(order_routing_layer_list.size()); i++) {
    if (std::get<1>(order_routing_layer_list[i]) == true) {
      if (i - 1 >= 0) {
        routing_to_adjacent_cut_map[std::get<2>(order_routing_layer_list[i])].push_back(std::get<2>(order_routing_layer_list[i - 1]));
      }
      if (i + 1 < static_cast<int32_t>(order_routing_layer_list.size())) {
        routing_to_adjacent_cut_map[std::get<2>(order_routing_layer_list[i])].push_back(std::get<2>(order_routing_layer_list[i + 1]));
      }
    } else {
      if (i - 1 >= 0) {
        cut_to_adjacent_routing_map[std::get<2>(order_routing_layer_list[i])].push_back(std::get<2>(order_routing_layer_list[i - 1]));
      }
      if (i + 1 < static_cast<int32_t>(order_routing_layer_list.size())) {
        cut_to_adjacent_routing_map[std::get<2>(order_routing_layer_list[i])].push_back(std::get<2>(order_routing_layer_list[i + 1]));
      }
    }
  }
}

void DataManager::buildGCellAxis()
{
  makeGCellAxis();
  checkGCellAxis();
}

void DataManager::makeGCellAxis()
{
  ScaleAxis& gcell_axis = _database.get_gcell_axis();

  gcell_axis.set_x_grid_list(makeGCellGridList(Direction::kVertical));
  gcell_axis.set_y_grid_list(makeGCellGridList(Direction::kHorizontal));
}

std::vector<ScaleGrid> DataManager::makeGCellGridList(Direction direction)
{
  Die& die = _database.get_die();
  int32_t only_offset = getReferenceOffset(direction);
  int32_t only_pitch = getReferencePitch();

  constexpr int32_t kGCellPitchNum = 15;
  int32_t die_start_scale = (direction == Direction::kVertical ? die.get_real_ll_x() : die.get_real_ll_y());
  int32_t die_end_scale = (direction == Direction::kVertical ? die.get_real_ur_x() : die.get_real_ur_y());
  const int64_t step_length = int64_t{kGCellPitchNum} * only_pitch;

  std::vector<int32_t> gcell_scale_list;
  gcell_scale_list.push_back(die_start_scale);
  const int64_t phase = int64_t{only_offset} - only_pitch / 2 - die_start_scale;
  const int64_t first = die_start_scale + (phase % step_length + step_length) % step_length;
  for (int64_t gcell_scale = first; gcell_scale < die_end_scale; gcell_scale += step_length) {
    if (gcell_scale > die_start_scale)
      gcell_scale_list.push_back(gcell_scale);
  }
  gcell_scale_list.push_back(die_end_scale);

  std::sort(gcell_scale_list.begin(), gcell_scale_list.end());
  // 删除小于step_length的
  for (int32_t i = 2; i < static_cast<int32_t>(gcell_scale_list.size()); i++) {
    if (std::abs(gcell_scale_list[i - 2] - gcell_scale_list[i - 1]) < step_length || std::abs(gcell_scale_list[i - 1] - gcell_scale_list[i]) < step_length) {
      gcell_scale_list[i - 1] = gcell_scale_list[i - 2];
    }
  }
  gcell_scale_list.erase(std::unique(gcell_scale_list.begin(), gcell_scale_list.end()), gcell_scale_list.end());
  return RTUTIL.makeScaleGridList(gcell_scale_list);
}

void DataManager::checkGCellAxis()
{
  ScaleAxis& gcell_axis = _database.get_gcell_axis();
  std::vector<ScaleGrid>& x_grid_list = gcell_axis.get_x_grid_list();
  std::vector<ScaleGrid>& y_grid_list = gcell_axis.get_y_grid_list();

  if (x_grid_list.empty() || y_grid_list.empty()) {
    RTLOG.error(Loc::current(), "The gcell grid list is empty!");
  }
  for (size_t i = 0; i < x_grid_list.size(); i++) {
    if (x_grid_list[i].get_step_length() <= 0) {
      RTLOG.error(Loc::current(), "The step length of x grid '", x_grid_list[i].get_step_length(), "' is wrong!");
    }
  }
  for (size_t i = 0; i < y_grid_list.size(); i++) {
    if (y_grid_list[i].get_step_length() <= 0) {
      RTLOG.error(Loc::current(), "The step length of y grid '", y_grid_list[i].get_step_length(), "' is wrong!");
    }
  }
  for (size_t i = 1; i < x_grid_list.size(); i++) {
    if (x_grid_list[i - 1].get_end_line() < x_grid_list[i].get_start_line()) {
      RTLOG.error(Loc::current(), "The x grid with gap '", x_grid_list[i - 1].get_end_line(), " < ", x_grid_list[i].get_start_line(), "'!");
    } else if (x_grid_list[i - 1].get_end_line() > x_grid_list[i].get_start_line()) {
      RTLOG.error(Loc::current(), "The x grid with overlapping '", x_grid_list[i - 1].get_end_line(), " < ", x_grid_list[i].get_start_line(), "'!");
    }
  }
  for (size_t i = 1; i < y_grid_list.size(); i++) {
    if (y_grid_list[i - 1].get_end_line() < y_grid_list[i].get_start_line()) {
      RTLOG.error(Loc::current(), "The y grid with gap '", y_grid_list[i - 1].get_end_line(), " < ", y_grid_list[i].get_start_line(), "'!");
    } else if (y_grid_list[i - 1].get_end_line() > y_grid_list[i].get_start_line()) {
      RTLOG.error(Loc::current(), "The y grid with overlapping '", y_grid_list[i - 1].get_end_line(), " > ", y_grid_list[i].get_start_line(), "'!");
    }
  }
}

void DataManager::buildDie()
{
  makeDie();
  checkDie();
}

void DataManager::makeDie()
{
  Die& die = _database.get_die();
  ScaleAxis& gcell_axis = _database.get_gcell_axis();
  die.set_grid_rect(RTUTIL.getOpenGCellGridRect(die.get_real_rect(), gcell_axis));
}

void DataManager::checkDie()
{
  Die& die = _database.get_die();

  if (die.get_real_ll_x() < 0 || die.get_real_ll_y() < 0 || die.get_real_ur_x() < 0 || die.get_real_ur_y() < 0) {
    RTLOG.error(Loc::current(), "The die '(", die.get_real_ll_x(), " , ", die.get_real_ll_y(), ") - (", die.get_real_ur_x(), " , ", die.get_real_ur_y(),
                ")' is wrong!");
  }
  if ((die.get_real_ur_x() <= die.get_real_ll_x()) || (die.get_real_ur_y() <= die.get_real_ll_y())) {
    RTLOG.error(Loc::current(), "The die '(", die.get_real_ll_x(), " , ", die.get_real_ll_y(), ") - (", die.get_real_ur_x(), " , ", die.get_real_ur_y(),
                ")' is wrong!");
  }
}

void DataManager::buildMacroList()
{
  makeMacroList();
  checkMacroList();
}

void DataManager::makeMacroList()
{
  Die& die = _database.get_die();
  std::vector<Macro>& macro_list = _database.get_macro_list();
  std::vector<Macro> valid_macro_list;
  valid_macro_list.reserve(macro_list.size());

  for (Macro& macro : macro_list) {
    if (!RTUTIL.hasRegularRect(macro.get_body_rect(), die.get_real_rect())) {
      continue;
    }
    macro.set_body_rect(RTUTIL.getRegularRect(macro.get_body_rect(), die.get_real_rect()));
    valid_macro_list.push_back(macro);
  }
  macro_list = valid_macro_list;
}

void DataManager::checkMacroList()
{
  Die& die = _database.get_die();
  std::vector<Macro>& macro_list = _database.get_macro_list();

  for (Macro& macro : macro_list) {
    if (!RTUTIL.hasRegularRect(macro.get_body_rect(), die.get_real_rect())) {
      RTLOG.error(Loc::current(), "The macro is outside die for instance ", macro.get_inst_name());
    }
  }
}

void DataManager::buildMacroObsList()
{
  transMacroObsList();
  _macro_cut_trees.clear();
  for (const auto& macro : _database.get_macro_obs_list()) {
    for (const auto& layer : macro.obs_layer_list) {
      if (!layer.is_routing && layer.min_spacing > 0) {
        const auto bounds = RTUTIL.getEnlargedRect(layer.bounding_box, layer.min_spacing);
        _macro_cut_trees[layer.layer_idx].insert({RTUTIL.convertToBGRectInt(bounds), &layer});
      }
    }
  }
}

void DataManager::transMacroObsList()
{
  std::map<int32_t, int32_t>& routing_idb_layer_id_to_idx_map = _database.get_routing_idb_layer_id_to_idx_map();
  std::map<int32_t, int32_t>& cut_idb_layer_id_to_idx_map = _database.get_cut_idb_layer_id_to_idx_map();
  std::vector<MacroObs>& macro_obs_list = _database.get_macro_obs_list();

  for (MacroObs& macro_obs : macro_obs_list) {
    for (MacroObsLayer& macro_obs_layer : macro_obs.obs_layer_list) {
      if (macro_obs_layer.is_routing) {
        macro_obs_layer.layer_idx = routing_idb_layer_id_to_idx_map[macro_obs_layer.layer_idx];
      } else {
        macro_obs_layer.layer_idx = cut_idb_layer_id_to_idx_map[macro_obs_layer.layer_idx];
      }
    }
  }
}

void DataManager::buildLayerViaMasterList()
{
  transLayerViaMasterList();
  makeLayerViaMasterList();
}

void DataManager::transLayerViaMasterList()
{
  std::map<int32_t, int32_t>& routing_idb_layer_id_to_idx_map = _database.get_routing_idb_layer_id_to_idx_map();
  std::map<int32_t, int32_t>& cut_idb_layer_id_to_idx_map = _database.get_cut_idb_layer_id_to_idx_map();
  std::vector<std::vector<ViaMaster>>& layer_via_master_list = _database.get_layer_via_master_list();

  for (std::vector<ViaMaster>& via_master_list : layer_via_master_list) {
    for (ViaMaster& via_master : via_master_list) {
      // above
      LayerRect& above_enclosure = via_master.get_above_enclosure();
      above_enclosure.set_layer_idx(routing_idb_layer_id_to_idx_map[above_enclosure.get_layer_idx()]);
      // below
      LayerRect& below_enclosure = via_master.get_below_enclosure();
      below_enclosure.set_layer_idx(routing_idb_layer_id_to_idx_map[below_enclosure.get_layer_idx()]);
      // cut
      via_master.set_cut_layer_idx(cut_idb_layer_id_to_idx_map[via_master.get_cut_layer_idx()]);
    }
  }
}

void DataManager::makeLayerViaMasterList()
{
  std::vector<std::vector<ViaMaster>>& layer_via_master_list = _database.get_layer_via_master_list();
  std::vector<RoutingLayer>& routing_layer_list = _database.get_routing_layer_list();
  std::vector<Net>& net_list = _database.get_net_list();
  if (!layer_via_master_list.empty()) {
    std::vector<ViaMaster> first_via_master_list;
    for (ViaMaster& via_master : layer_via_master_list.front()) {
      int32_t below_layer_idx = via_master.get_below_enclosure().get_layer_idx();
      if (below_layer_idx == 0) {
        first_via_master_list.push_back(via_master);
      } else {
        layer_via_master_list[below_layer_idx].push_back(via_master);
      }
    }
    layer_via_master_list[0] = first_via_master_list;
  }
  for (size_t layer_idx = 0; layer_idx < layer_via_master_list.size(); layer_idx++) {
    std::vector<ViaMaster>& via_master_list = layer_via_master_list[layer_idx];
    for (ViaMaster& via_master : via_master_list) {
      // above
      LayerRect& above_enclosure = via_master.get_above_enclosure();
      via_master.set_above_direction(above_enclosure.getRectDirection(Direction::kNone));
      // below
      LayerRect& below_enclosure = via_master.get_below_enclosure();
      via_master.set_below_direction(below_enclosure.getRectDirection(Direction::kNone));
    }
  }
  std::vector<Direction> direction_list;
  {
    for (RoutingLayer& routing_layer : routing_layer_list) {
      direction_list.push_back(routing_layer.get_prefer_direction());
    }
    // Pin shapes still carry their IDB layer IDs here.
    const Direction default_direction = direction_list.front();
    size_t horizontal_count = 0;
    size_t vertical_count = 0;
    size_t default_count = 0;
    if (const auto bottom_idb_layer_id = _database.findRoutingIDBLayerId(0)) {
#pragma omp parallel for schedule(static) reduction(+ : horizontal_count, vertical_count, default_count)
      for (Net& net : net_list) {
        for (Pin& pin : net.get_pin_list()) {
          for (const EXTLayerRect& routing_shape : pin.get_routing_shape_list()) {
            if (routing_shape.get_layer_idx() != *bottom_idb_layer_id) {
              continue;
            }
            const Direction direction = routing_shape.get_real_rect().getRectDirection(default_direction);
            if (direction == Direction::kHorizontal) {
              ++horizontal_count;
            } else if (direction == Direction::kVertical) {
              ++vertical_count;
            } else {
              ++default_count;
            }
          }
        }
      }
    }
    // Break direction-count ties by the lowest enum value.
    Direction first_direction = default_direction;
    size_t max_count = default_count;
    const std::array counts = {std::pair{Direction::kHorizontal, horizontal_count}, std::pair{Direction::kVertical, vertical_count}};
    for (const auto& [direction, count] : counts) {
      if (count > max_count || (count != 0 && count == max_count && direction < first_direction)) {
        first_direction = direction;
        max_count = count;
      }
    }
    direction_list.front() = first_direction;
  }
  const PlanarRect& die_rect = _database.get_die().get_real_rect();
  for (int32_t layer_idx = 0; layer_idx < static_cast<int32_t>(layer_via_master_list.size()); layer_idx++) {
    std::vector<ViaMaster>& via_master_list = layer_via_master_list[layer_idx];
    std::sort(via_master_list.begin(), via_master_list.end(), [&direction_list](ViaMaster& a, ViaMaster& b) { return CmpViaMaster()(a, b, direction_list); });
    for (int32_t i = 0; i < static_cast<int32_t>(via_master_list.size()); i++) {
      ViaMaster& via_master = via_master_list[i];
      via_master.set_via_master_idx(layer_idx, i);
      const LayerRect& below = via_master.get_below_enclosure();
      const LayerRect& above = via_master.get_above_enclosure();
      int32_t ll_x = std::min(below.get_ll_x(), above.get_ll_x());
      int32_t ll_y = std::min(below.get_ll_y(), above.get_ll_y());
      int32_t ur_x = std::max(below.get_ur_x(), above.get_ur_x());
      int32_t ur_y = std::max(below.get_ur_y(), above.get_ur_y());
      for (const PlanarRect& cut : via_master.get_cut_shape_list()) {
        ll_x = std::min(ll_x, cut.get_ll_x());
        ll_y = std::min(ll_y, cut.get_ll_y());
        ur_x = std::max(ur_x, cut.get_ur_x());
        ur_y = std::max(ur_y, cut.get_ur_y());
      }
      via_master.set_die_valid_rect(PlanarRect(die_rect.get_ll_x() - ll_x, die_rect.get_ll_y() - ll_y, die_rect.get_ur_x() - ur_x, die_rect.get_ur_y() - ur_y));
    }
  }
}

void DataManager::buildLayerViaMasterInfo()
{
  std::vector<RoutingLayer>& routing_layer_list = _database.get_routing_layer_list();
  std::vector<std::vector<ViaMaster>>& layer_via_master_list = _database.get_layer_via_master_list();
  std::map<int32_t, PlanarRect>& layer_enclosure_map = _database.get_layer_enclosure_map();
  std::map<int32_t, PlanarRect>& layer_cut_shape_map = _database.get_layer_cut_shape_map();

  layer_enclosure_map.clear();
  layer_cut_shape_map.clear();
  for (int32_t z = 0; z + 1 < static_cast<int32_t>(routing_layer_list.size()); ++z) {
    if (size_t(z) >= layer_via_master_list.size() || layer_via_master_list[z].empty()) {
      if (_config.bottom_routing_layer_idx <= z && z < _config.top_routing_layer_idx)
        RTLOG.error(Loc::current(), "Missing via between active layers ", z, " and ", z + 1);
      continue;
    }
    auto& via = layer_via_master_list[z].front();
    auto [it, inserted] = layer_enclosure_map.emplace(z, via.get_below_enclosure());
    // Keep the active enclosure from below when the next interface is outside the routing range.
    if (!inserted && (_config.top_routing_layer_idx < 0 || z < _config.top_routing_layer_idx)) {
      std::vector<PlanarRect> rects{it->second, via.get_below_enclosure()};
      it->second = RTUTIL.getBoundingBox(rects);
    }
    layer_enclosure_map[z + 1] = via.get_above_enclosure();
    if (!via.get_cut_shape_list().empty())
      layer_cut_shape_map[via.get_cut_layer_idx()] = via.get_cut_shape_list().front();
  }
}

void DataManager::buildObstacleList()
{
  Monitor monitor;
  RTLOG.info(Loc::current(), "Starting...");
  transObstacleList();
  makeObstacleList();
  checkObstacleList();
  RTLOG.info(Loc::current(), "Completed", monitor.getStatsInfo());
}

DataManager::LayerIndexLookup::LayerIndexLookup(const std::map<int32_t, int32_t>& id_to_idx)
{
  if (id_to_idx.empty()) {
    return;
  }
  _first_id = id_to_idx.begin()->first;
  _indices.resize(int64_t{id_to_idx.rbegin()->first} - _first_id + 1, -1);
  for (const auto& [id, index] : id_to_idx) {
    _indices[int64_t{id} - _first_id] = index;
  }
}

int32_t DataManager::LayerIndexLookup::find(int32_t id) const
{
  const auto offset = static_cast<size_t>(int64_t{id} - _first_id);
  return offset < _indices.size() ? _indices[offset] : -1;
}

void DataManager::transObstacleList()
{
  const LayerIndexLookup routing_layer_indices(_database.get_routing_idb_layer_id_to_idx_map());
  const LayerIndexLookup cut_layer_indices(_database.get_cut_idb_layer_id_to_idx_map());
  std::vector<Obstacle>& routing_obstacle_list = _database.get_routing_obstacle_list();
  std::vector<Obstacle>& cut_obstacle_list = _database.get_cut_obstacle_list();

#pragma omp parallel for
  for (Obstacle& obstacle : routing_obstacle_list) {
    obstacle.set_layer_idx(std::max(0, routing_layer_indices.find(obstacle.get_layer_idx())));
  }
#pragma omp parallel for
  for (Obstacle& obstacle : cut_obstacle_list) {
    obstacle.set_layer_idx(std::max(0, cut_layer_indices.find(obstacle.get_layer_idx())));
  }
}

void DataManager::makeObstacleList()
{
  ScaleAxis& gcell_axis = _database.get_gcell_axis();
  Die& die = _database.get_die();
  std::map<int32_t, std::vector<int32_t>>& cut_to_adjacent_routing_map = _database.get_cut_to_adjacent_routing_map();
  std::vector<Obstacle>& routing_obstacle_list = _database.get_routing_obstacle_list();
  std::vector<Obstacle>& cut_obstacle_list = _database.get_cut_obstacle_list();

#pragma omp parallel for
  for (Obstacle& routing_obstacle : routing_obstacle_list) {
    if (!RTUTIL.hasRegularRect(routing_obstacle.get_real_rect(), die.get_real_rect())) {
      RTLOG.error(Loc::current(), "This shape is outside the die!");
    }
    routing_obstacle.set_real_rect(RTUTIL.getRegularRect(routing_obstacle.get_real_rect(), die.get_real_rect()));
    routing_obstacle.set_grid_rect(RTUTIL.getClosedGCellGridRect(routing_obstacle.get_real_rect(), gcell_axis));
  }
#pragma omp parallel for
  for (Obstacle& cut_obstacle : cut_obstacle_list) {
    if (!RTUTIL.hasRegularRect(cut_obstacle.get_real_rect(), die.get_real_rect())) {
      RTLOG.error(Loc::current(), "This shape is outside the die!");
    }
    cut_obstacle.set_real_rect(RTUTIL.getRegularRect(cut_obstacle.get_real_rect(), die.get_real_rect()));
    cut_obstacle.set_grid_rect(RTUTIL.getClosedGCellGridRect(cut_obstacle.get_real_rect(), gcell_axis));
  }
  std::set<int32_t> ignore_cut_layer_idx_set;
  for (auto& [cut_layer_idx, routing_layer_idx_list] : cut_to_adjacent_routing_map) {
    if (routing_layer_idx_list.size() == 1) {
      ignore_cut_layer_idx_set.insert(cut_layer_idx);
    }
  }
  std::vector<Obstacle> cut_obstacle_list_temp;
  for (Obstacle& cut_obstacle : cut_obstacle_list) {
    if (!RTUTIL.exist(ignore_cut_layer_idx_set, cut_obstacle.get_layer_idx())) {
      cut_obstacle_list_temp.push_back(cut_obstacle);
    }
  }
  cut_obstacle_list = cut_obstacle_list_temp;
}

void DataManager::checkObstacleList()
{
  Die& die = _database.get_die();
  std::vector<RoutingLayer>& routing_layer_list = _database.get_routing_layer_list();
  std::vector<CutLayer>& cut_layer_list = _database.get_cut_layer_list();
  std::vector<Obstacle>& routing_obstacle_list = _database.get_routing_obstacle_list();
  std::vector<Obstacle>& cut_obstacle_list = _database.get_cut_obstacle_list();

#pragma omp parallel for
  for (Obstacle& obstacle : routing_obstacle_list) {
    if (obstacle.get_real_ll_x() < die.get_real_ll_x() || obstacle.get_real_ll_y() < die.get_real_ll_y() || die.get_real_ur_x() < obstacle.get_real_ur_x()
        || die.get_real_ur_y() < obstacle.get_real_ur_y()) {
      // log
      RTLOG.error(Loc::current(), "The obstacle '(", obstacle.get_real_ll_x(), " , ", obstacle.get_real_ll_y(), ") - (", obstacle.get_real_ur_x(), " , ",
                  obstacle.get_real_ur_y(), ") ", routing_layer_list[obstacle.get_layer_idx()].get_layer_name(), "' is wrong! Die '(", die.get_real_ll_x(),
                  " , ", die.get_real_ll_y(), ") - (", die.get_real_ur_x(), " , ", die.get_real_ur_y(), ")'");
    }
  }
#pragma omp parallel for
  for (Obstacle& obstacle : cut_obstacle_list) {
    if (obstacle.get_real_ll_x() < die.get_real_ll_x() || obstacle.get_real_ll_y() < die.get_real_ll_y() || die.get_real_ur_x() < obstacle.get_real_ur_x()
        || die.get_real_ur_y() < obstacle.get_real_ur_y()) {
      // log
      RTLOG.error(Loc::current(), "The obstacle '(", obstacle.get_real_ll_x(), " , ", obstacle.get_real_ll_y(), ") - (", obstacle.get_real_ur_x(), " , ",
                  obstacle.get_real_ur_y(), ") ", cut_layer_list[obstacle.get_layer_idx()].get_layer_name(), "' is wrong! Die '(", die.get_real_ll_x(),
                  " , ", die.get_real_ll_y(), ") - (", die.get_real_ur_x(), " , ", die.get_real_ur_y(), ")'");
    }
  }
}

void DataManager::buildNetList()
{
  Monitor monitor;
  RTLOG.info(Loc::current(), "Starting...");
  std::vector<Net>& net_list = _database.get_net_list();
  const LayerIndexLookup routing_layer_indices(_database.get_routing_idb_layer_id_to_idx_map());
  const LayerIndexLookup cut_layer_indices(_database.get_cut_idb_layer_id_to_idx_map());
#pragma omp parallel for
  for (size_t net_idx = 0; net_idx < net_list.size(); net_idx++) {
    Net& net = net_list[net_idx];
    net.set_net_idx(static_cast<int32_t>(net_idx));
    buildPinList(net, routing_layer_indices, cut_layer_indices);
  }
  RTLOG.info(Loc::current(), "Completed", monitor.getStatsInfo());
}

void DataManager::buildPinList(Net& net, const LayerIndexLookup& routing_layer_indices, const LayerIndexLookup& cut_layer_indices)
{
  transPinList(net, routing_layer_indices, cut_layer_indices);
  makePinList(net);
  checkPinList(net);
}

void DataManager::transPinList(Net& net, const LayerIndexLookup& routing_layer_indices, const LayerIndexLookup& cut_layer_indices)
{
  for (Pin& pin : net.get_pin_list()) {
    for (EXTLayerRect& routing_shape : pin.get_routing_shape_list()) {
      routing_shape.set_layer_idx(std::max(0, routing_layer_indices.find(routing_shape.get_layer_idx())));
    }
    for (EXTLayerRect& cut_shape : pin.get_cut_shape_list()) {
      cut_shape.set_layer_idx(std::max(0, cut_layer_indices.find(cut_shape.get_layer_idx())));
    }
    if (pin.get_preferred_conn_layer_idx() != -1) {
      pin.set_preferred_conn_layer_idx(routing_layer_indices.find(pin.get_preferred_conn_layer_idx()));
    }
  }
}

void DataManager::makePinList(Net& net)
{
  Die& die = _database.get_die();
  ScaleAxis& gcell_axis = _database.get_gcell_axis();
  std::vector<Pin>& pin_list = net.get_pin_list();

  for (size_t pin_idx = 0; pin_idx < pin_list.size(); pin_idx++) {
    Pin& pin = pin_list[pin_idx];
    pin.set_pin_idx(static_cast<int32_t>(pin_idx));
    for (EXTLayerRect& routing_shape : pin.get_routing_shape_list()) {
      if (!RTUTIL.hasRegularRect(routing_shape.get_real_rect(), die.get_real_rect())) {
        RTLOG.error(Loc::current(), "This shape is outside the die!");
      }
      routing_shape.set_real_rect(RTUTIL.getRegularRect(routing_shape.get_real_rect(), die.get_real_rect()));
      routing_shape.set_grid_rect(RTUTIL.getClosedGCellGridRect(routing_shape.get_real_rect(), gcell_axis));
    }
    for (EXTLayerRect& cut_shape : pin.get_cut_shape_list()) {
      if (!RTUTIL.hasRegularRect(cut_shape.get_real_rect(), die.get_real_rect())) {
        RTLOG.error(Loc::current(), "This shape is outside the die!");
      }
      cut_shape.set_real_rect(RTUTIL.getRegularRect(cut_shape.get_real_rect(), die.get_real_rect()));
      cut_shape.set_grid_rect(RTUTIL.getClosedGCellGridRect(cut_shape.get_real_rect(), gcell_axis));
    }
  }
}

void DataManager::checkPinList(Net& net)
{
  Die& die = _database.get_die();
  std::vector<RoutingLayer>& routing_layer_list = _database.get_routing_layer_list();
  std::vector<CutLayer>& cut_layer_list = _database.get_cut_layer_list();

  for (Pin& pin : net.get_pin_list()) {
    for (EXTLayerRect& routing_shape : pin.get_routing_shape_list()) {
      if (routing_shape.get_real_ll_x() < die.get_real_ll_x() || routing_shape.get_real_ll_y() < die.get_real_ll_y()
          || die.get_real_ur_x() < routing_shape.get_real_ur_x() || die.get_real_ur_y() < routing_shape.get_real_ur_y()) {
        RTLOG.error(Loc::current(), "The pin_shape '(", routing_shape.get_real_ll_x(), " , ", routing_shape.get_real_ll_y(), ") - (",
                    routing_shape.get_real_ur_x(), " , ", routing_shape.get_real_ur_y(), ") ",
                    routing_layer_list[routing_shape.get_layer_idx()].get_layer_name(), "' is wrong! Die '(", die.get_real_ll_x(), " , ", die.get_real_ll_y(),
                    ") - (", die.get_real_ur_x(), " , ", die.get_real_ur_y(), ")'");
      }
    }
    for (EXTLayerRect& cut_shape : pin.get_cut_shape_list()) {
      if (cut_shape.get_real_ll_x() < die.get_real_ll_x() || cut_shape.get_real_ll_y() < die.get_real_ll_y() || die.get_real_ur_x() < cut_shape.get_real_ur_x()
          || die.get_real_ur_y() < cut_shape.get_real_ur_y()) {
        RTLOG.error(Loc::current(), "The pin_shape '(", cut_shape.get_real_ll_x(), " , ", cut_shape.get_real_ll_y(), ") - (", cut_shape.get_real_ur_x(), " , ",
                    cut_shape.get_real_ur_y(), ") ", cut_layer_list[cut_shape.get_layer_idx()].get_layer_name(), "' is wrong! Die '(", die.get_real_ll_x(),
                    " , ", die.get_real_ll_y(), ") - (", die.get_real_ur_x(), " , ", die.get_real_ur_y(), ")'");
      }
    }
  }
}

void DataManager::buildDetectionDistance()
{
  auto& layers = _database.get_routing_layer_list();
  auto active = activeRoutingLayers(layers, _config);
  int64_t reach = 0;
  for (auto& layer : active) {
    for (const auto* grids : {&layer.getXTrackGridList(), &layer.getYTrackGridList()}) {
      for (const auto& grid : *grids)
        reach = std::max(reach, int64_t{5} * grid.get_step_length());
    }
    int32_t spacing = std::max({layer.get_notch_spacing(), layer.get_eol_spacing(), layer.get_eol_ete(), layer.get_eol_within()});
    const auto& table = layer.get_prl_spacing_table().get_width_parallel_length_map();
    for (int i = 0; i < table.get_x_size(); ++i)
      for (int j = 0; j < table.get_y_size(); ++j)
        spacing = std::max(spacing, table[i][j]);
    reach = std::max(reach, int64_t{spacing} + layer.get_min_width());
  }

  const auto extent = [](const PlanarRect& rect) {
    return std::max(
        {std::abs(int64_t{rect.get_ll_x()}), std::abs(int64_t{rect.get_ll_y()}), std::abs(int64_t{rect.get_ur_x()}), std::abs(int64_t{rect.get_ur_y()})});
  };
  const auto& cuts = _database.get_cut_layer_list();
  const auto& vias = _database.get_layer_via_master_list();
  const size_t bottom = active.empty() ? 0 : active.data() - layers.data();
  std::map<int32_t, int64_t> cut_extents;
  for (size_t z = bottom; z + 1 < bottom + active.size() && z < vias.size(); ++z) {
    for (const auto& via : vias[z]) {
      reach = std::max({reach, 2 * extent(via.get_below_enclosure()), 2 * extent(via.get_above_enclosure())});
      auto& cut_extent = cut_extents[via.get_cut_layer_idx()];
      for (const auto& shape : via.get_cut_shape_list())
        cut_extent = std::max(cut_extent, extent(shape));
    }
  }

  // Cut indices can differ from the indices of the routing layers below them.
  const auto& adjacent = _database.get_cut_to_adjacent_routing_map();
  for (int32_t idx = 0; idx < static_cast<int32_t>(cuts.size()); ++idx) {
    const auto it = adjacent.find(idx);
    if (it != adjacent.end()) {
      const auto& endpoints = it->second;
      if (endpoints.size() == 2 && size_t(endpoints.front()) >= bottom && size_t(endpoints.back()) < bottom + active.size())
        cut_extents.try_emplace(idx, 0);
    } else if (adjacent.empty() && size_t(idx) >= bottom && size_t(idx + 1) < bottom + active.size()) {
      cut_extents.try_emplace(idx, 0);
    }
  }
  for (const auto& [idx, cut_extent] : cut_extents) {
    if (size_t(idx) >= cuts.size())
      continue;
    const auto& cut = cuts[idx];
    int32_t spacing = std::max({cut.get_curr_spacing(), cut.get_curr_prl(), cut.get_curr_prl_spacing(), fixedCutEOLReach(cut)});
    if (cut_extents.contains(idx - 1))
      spacing = std::max({spacing, cut.get_below_spacing(), cut.get_below_prl(), cut.get_below_prl_spacing()});
    if (cut_extents.contains(idx + 1))
      spacing = std::max({spacing, cut.get_above_spacing(), cut.get_above_prl(), cut.get_above_prl_spacing()});
    reach = std::max(reach, spacing + 2 * cut_extent);
  }
  _database.set_detection_distance(std::min<int64_t>(reach, INT32_MAX));
}

void DataManager::buildGCellMap()
{
  Monitor monitor;
  RTLOG.info(Loc::current(), "Starting...");
  initGCellMap();
  RTLOG.info(Loc::current(), "Completed", monitor.getStatsInfo());
}

void DataManager::initGCellMap()
{
  ScaleAxis& gcell_axis = _database.get_gcell_axis();
  Die& die = _database.get_die();

  GridMap<PlanarRect>& gcell_map = _database.get_gcell_map();
  gcell_map.init(die.getXSize(), die.getYSize());

#pragma omp parallel for collapse(2)
  for (int32_t x = 0; x < gcell_map.get_x_size(); x++) {
    for (int32_t y = 0; y < gcell_map.get_y_size(); y++) {
      PlanarRect real_rect = RTUTIL.getRealRectByGCell(PlanarCoord(x, y), gcell_axis);
      gcell_map[x][y].set_ll(real_rect.get_ll());
      gcell_map[x][y].set_ur(real_rect.get_ur());
    }
  }
}

void DataManager::buildFixRectMap()
{
  Monitor monitor;
  RTLOG.info(Loc::current(), "Starting...");
  Die& die = _database.get_die();
  std::vector<Obstacle>& routing_obstacle_list = _database.get_routing_obstacle_list();
  std::vector<Obstacle>& cut_obstacle_list = _database.get_cut_obstacle_list();
  std::vector<Net>& net_list = _database.get_net_list();
  int32_t detection_distance = _database.get_detection_distance();
  const size_t cut_layer_count = _database.get_cut_layer_list().size();
  const size_t bucket_count = cut_layer_count + _database.get_routing_layer_list().size();
  const size_t cut_begin = routing_obstacle_list.size();
  const size_t net_begin = cut_begin + cut_obstacle_list.size();
  const size_t input_count = net_begin + net_list.size();
  constexpr size_t chunk_size = 4096;
  const size_t chunk_count = (input_count + chunk_size - 1) / chunk_size;
  const auto visit_chunk = [&](size_t chunk, const auto& visit) {
    const size_t begin = chunk * chunk_size;
    const size_t end = std::min(begin + chunk_size, input_count);
    const auto add = [&](bool is_routing, int32_t net_idx, EXTLayerRect& shape) {
      const auto& rect = shape.get_real_rect();
      if (RTUTIL.hasRegularRect(RTUTIL.getEnlargedRect(rect, detection_distance), die.get_real_rect())) {
        const size_t bucket = (is_routing ? cut_layer_count : 0) + shape.get_layer_idx();
        visit(bucket, net_idx, shape, rect);
      }
    };
    for (size_t i = begin; i < std::min(end, cut_begin); ++i) {
      add(true, routing_obstacle_list[i].get_net_idx(), routing_obstacle_list[i]);
    }
    for (size_t i = std::max(begin, cut_begin); i < std::min(end, net_begin); ++i) {
      auto& obstacle = cut_obstacle_list[i - cut_begin];
      add(false, obstacle.get_net_idx(), obstacle);
    }
    for (size_t i = std::max(begin, net_begin); i < end; ++i) {
      Net& net = net_list[i - net_begin];
      for (Pin& pin : net.get_pin_list()) {
        for (EXTLayerRect& shape : pin.get_routing_shape_list()) {
          add(true, net.get_net_idx(), shape);
        }
        for (EXTLayerRect& shape : pin.get_cut_shape_list()) {
          add(false, net.get_net_idx(), shape);
        }
      }
    }
  };

  // Give each source chunk a disjoint slice of each layer's packed input.
  std::vector<std::vector<size_t>> offsets(chunk_count, std::vector<size_t>(bucket_count));
  std::vector<std::vector<bool>> worker_has_cut_pin(omp_get_max_threads(), std::vector<bool>(cut_layer_count));
#pragma omp parallel for schedule(dynamic, 1)
  for (size_t chunk = 0; chunk < chunk_count; ++chunk) {
    visit_chunk(chunk, [&](size_t bucket, int32_t net_idx, EXTLayerRect&, const PlanarRect&) {
      ++offsets[chunk][bucket];
      if (bucket < cut_layer_count && net_idx >= 0) {
        worker_has_cut_pin[omp_get_thread_num()][bucket] = true;
      }
    });
  }
  auto& cut_layer_has_fixed_pin = _database.get_cut_layer_has_fixed_pin();
  cut_layer_has_fixed_pin.assign(cut_layer_count, false);
  for (const auto& worker : worker_has_cut_pin) {
    for (size_t cut = 0; cut < cut_layer_count; ++cut) {
      cut_layer_has_fixed_pin[cut] = cut_layer_has_fixed_pin[cut] || worker[cut];
    }
  }
  std::vector<size_t> totals(bucket_count);
  for (auto& chunk_offsets : offsets) {
    for (size_t bucket = 0; bucket < bucket_count; ++bucket) {
      const size_t count = chunk_offsets[bucket];
      chunk_offsets[bucket] = totals[bucket];
      totals[bucket] += count;
    }
  }
  using ValueList = std::vector<Database::FixedRectRTree::value_type>;
  std::vector<ValueList> values(bucket_count);
#pragma omp parallel for schedule(dynamic, 1)
  for (size_t bucket = 0; bucket < bucket_count; ++bucket) {
    values[bucket].resize(totals[bucket]);
  }
#pragma omp parallel for schedule(dynamic, 1)
  for (size_t chunk = 0; chunk < chunk_count; ++chunk) {
    visit_chunk(chunk, [&](size_t bucket, int32_t net_idx, EXTLayerRect& shape, const PlanarRect& rect) {
      values[bucket][offsets[chunk][bucket]++] = {RTUTIL.convertToBGRectInt(rect), {net_idx, &shape}};
    });
  }

  auto& trees = _database.get_type_layer_fixed_rect_rtree_map();
  std::vector<Database::FixedRectRTree*> tree_list(bucket_count);
  for (size_t bucket = 0; bucket < bucket_count; ++bucket) {
    if (!values[bucket].empty()) {
      const bool is_routing = bucket >= cut_layer_count;
      const int32_t layer_idx = static_cast<int32_t>(is_routing ? bucket - cut_layer_count : bucket);
      tree_list[bucket] = &trees[is_routing][layer_idx];
    }
  }
#pragma omp parallel for schedule(dynamic, 1)
  for (size_t bucket = 0; bucket < bucket_count; ++bucket) {
    if (auto* tree = tree_list[bucket]) {
      auto& layer_values = values[bucket];
      *tree = Database::FixedRectRTree(layer_values.begin(), layer_values.end());
      ValueList().swap(layer_values);
    }
  }
  RTLOG.info(Loc::current(), "Completed", monitor.getStatsInfo());
}

void DataManager::printConfig()
{
  /////////////////////////////////////////////
  // **********        RT         ********** //
  RTLOG.info(Loc::current(), RTUTIL.getSpaceByTabNum(0), "RT_CONFIG_INPUT");
  RTLOG.info(Loc::current(), RTUTIL.getSpaceByTabNum(1), "temp_directory_path");
  RTLOG.info(Loc::current(), RTUTIL.getSpaceByTabNum(2), _config.temp_directory_path);
  RTLOG.info(Loc::current(), RTUTIL.getSpaceByTabNum(1), "thread_number");
  RTLOG.info(Loc::current(), RTUTIL.getSpaceByTabNum(2), _config.thread_number);
  RTLOG.info(Loc::current(), RTUTIL.getSpaceByTabNum(1), "bottom_routing_layer");
  RTLOG.info(Loc::current(), RTUTIL.getSpaceByTabNum(2), _config.bottom_routing_layer);
  RTLOG.info(Loc::current(), RTUTIL.getSpaceByTabNum(1), "top_routing_layer");
  RTLOG.info(Loc::current(), RTUTIL.getSpaceByTabNum(2), _config.top_routing_layer);
  RTLOG.info(Loc::current(), RTUTIL.getSpaceByTabNum(1), "output_inter_result");
  RTLOG.info(Loc::current(), RTUTIL.getSpaceByTabNum(2), _config.output_inter_result);
  // **********        RT         ********** //
  RTLOG.info(Loc::current(), RTUTIL.getSpaceByTabNum(0), "RT_CONFIG_BUILD");
  RTLOG.info(Loc::current(), RTUTIL.getSpaceByTabNum(1), "log_file_path");
  RTLOG.info(Loc::current(), RTUTIL.getSpaceByTabNum(2), _config.log_file_path);
  RTLOG.info(Loc::current(), RTUTIL.getSpaceByTabNum(1), "bottom_routing_layer_idx");
  RTLOG.info(Loc::current(), RTUTIL.getSpaceByTabNum(2), _config.bottom_routing_layer_idx);
  RTLOG.info(Loc::current(), RTUTIL.getSpaceByTabNum(1), "top_routing_layer_idx");
  RTLOG.info(Loc::current(), RTUTIL.getSpaceByTabNum(2), _config.top_routing_layer_idx);
  // **********     DataManager     ********** //
  RTLOG.info(Loc::current(), RTUTIL.getSpaceByTabNum(1), "DataManager");
  RTLOG.info(Loc::current(), RTUTIL.getSpaceByTabNum(2), "dm_temp_directory_path");
  RTLOG.info(Loc::current(), RTUTIL.getSpaceByTabNum(3), _config.dm_temp_directory_path);
  // **********     DRCEngine     ********** //
  RTLOG.info(Loc::current(), RTUTIL.getSpaceByTabNum(1), "DRCEngine");
  RTLOG.info(Loc::current(), RTUTIL.getSpaceByTabNum(2), "de_temp_directory_path");
  RTLOG.info(Loc::current(), RTUTIL.getSpaceByTabNum(3), _config.de_temp_directory_path);
  // **********    GDSPlotter     ********** //
  RTLOG.info(Loc::current(), RTUTIL.getSpaceByTabNum(1), "GDSPlotter");
  RTLOG.info(Loc::current(), RTUTIL.getSpaceByTabNum(2), "gp_temp_directory_path");
  RTLOG.info(Loc::current(), RTUTIL.getSpaceByTabNum(3), _config.gp_temp_directory_path);
  // **********    PinAccessor    ********** //
  RTLOG.info(Loc::current(), RTUTIL.getSpaceByTabNum(1), "PinAccessor");
  RTLOG.info(Loc::current(), RTUTIL.getSpaceByTabNum(2), "pa_temp_directory_path");
  RTLOG.info(Loc::current(), RTUTIL.getSpaceByTabNum(3), _config.pa_temp_directory_path);
  // **********  SupplyAnalyzer   ********** //
  RTLOG.info(Loc::current(), RTUTIL.getSpaceByTabNum(1), "SupplyAnalyzer");
  RTLOG.info(Loc::current(), RTUTIL.getSpaceByTabNum(2), "sa_temp_directory_path");
  RTLOG.info(Loc::current(), RTUTIL.getSpaceByTabNum(3), _config.sa_temp_directory_path);
  // **********    PlanarRouter    ********** //
  RTLOG.info(Loc::current(), RTUTIL.getSpaceByTabNum(1), "PlanarRouter");
  RTLOG.info(Loc::current(), RTUTIL.getSpaceByTabNum(2), "pr_temp_directory_path");
  RTLOG.info(Loc::current(), RTUTIL.getSpaceByTabNum(3), _config.pr_temp_directory_path);
  // **********   LayerAssigner   ********** //
  RTLOG.info(Loc::current(), RTUTIL.getSpaceByTabNum(1), "LayerAssigner");
  RTLOG.info(Loc::current(), RTUTIL.getSpaceByTabNum(2), "la_temp_directory_path");
  RTLOG.info(Loc::current(), RTUTIL.getSpaceByTabNum(3), _config.la_temp_directory_path);
  // **********    SpaceRouter    ********** //
  RTLOG.info(Loc::current(), RTUTIL.getSpaceByTabNum(1), "SpaceRouter");
  RTLOG.info(Loc::current(), RTUTIL.getSpaceByTabNum(2), "sr_temp_directory_path");
  RTLOG.info(Loc::current(), RTUTIL.getSpaceByTabNum(3), _config.sr_temp_directory_path);
  // **********   TrackAssigner   ********** //
  RTLOG.info(Loc::current(), RTUTIL.getSpaceByTabNum(1), "TrackAssigner");
  RTLOG.info(Loc::current(), RTUTIL.getSpaceByTabNum(2), "ta_temp_directory_path");
  RTLOG.info(Loc::current(), RTUTIL.getSpaceByTabNum(3), _config.ta_temp_directory_path);
  // **********  DetailedRouter   ********** //
  RTLOG.info(Loc::current(), RTUTIL.getSpaceByTabNum(1), "DetailedRouter");
  RTLOG.info(Loc::current(), RTUTIL.getSpaceByTabNum(2), "dr_temp_directory_path");
  RTLOG.info(Loc::current(), RTUTIL.getSpaceByTabNum(3), _config.dr_temp_directory_path);
  // ********** ViolationReporter ********** //
  RTLOG.info(Loc::current(), RTUTIL.getSpaceByTabNum(1), "ViolationReporter");
  RTLOG.info(Loc::current(), RTUTIL.getSpaceByTabNum(2), "vr_temp_directory_path");
  RTLOG.info(Loc::current(), RTUTIL.getSpaceByTabNum(3), _config.vr_temp_directory_path);
  // **********    EarlyRouter    ********** //
  RTLOG.info(Loc::current(), RTUTIL.getSpaceByTabNum(1), "EarlyRouter");
  RTLOG.info(Loc::current(), RTUTIL.getSpaceByTabNum(2), "er_temp_directory_path");
  RTLOG.info(Loc::current(), RTUTIL.getSpaceByTabNum(3), _config.er_temp_directory_path);
  /////////////////////////////////////////////
}

void DataManager::printDatabase()
{
  /////////////////////////////////////////////
  // **********        RT         ********** //
  RTLOG.info(Loc::current(), RTUTIL.getSpaceByTabNum(0), "RT_DATABASE");
  RTLOG.info(Loc::current(), RTUTIL.getSpaceByTabNum(1), "design_name");
  RTLOG.info(Loc::current(), RTUTIL.getSpaceByTabNum(2), _database.get_design_name());
  RTLOG.info(Loc::current(), RTUTIL.getSpaceByTabNum(1), "lef_file_path_list");
  for (std::string& lef_file_path : _database.get_lef_file_path_list()) {
    RTLOG.info(Loc::current(), RTUTIL.getSpaceByTabNum(2), lef_file_path);
  }
  RTLOG.info(Loc::current(), RTUTIL.getSpaceByTabNum(1), "def_file_path");
  RTLOG.info(Loc::current(), RTUTIL.getSpaceByTabNum(2), _database.get_def_file_path());
  // **********     MicronDBU     ********** //
  RTLOG.info(Loc::current(), RTUTIL.getSpaceByTabNum(1), "micron_dbu");
  RTLOG.info(Loc::current(), RTUTIL.getSpaceByTabNum(2), _database.get_micron_dbu());
  // **********  ManufactureGrid  ********** //
  RTLOG.info(Loc::current(), RTUTIL.getSpaceByTabNum(1), "manufacture_grid");
  RTLOG.info(Loc::current(), RTUTIL.getSpaceByTabNum(2), _database.get_manufacture_grid());
  // **********     GCellAxis     ********** //
  ScaleAxis& gcell_axis = _database.get_gcell_axis();
  RTLOG.info(Loc::current(), RTUTIL.getSpaceByTabNum(1), "gcell_axis");
  std::vector<ScaleGrid>& x_grid_list = gcell_axis.get_x_grid_list();
  RTLOG.info(Loc::current(), RTUTIL.getSpaceByTabNum(2), "x_grid_list");
  for (ScaleGrid& x_grid : x_grid_list) {
    RTLOG.info(Loc::current(), RTUTIL.getSpaceByTabNum(3), "start:", x_grid.get_start_line(), " step_length:", x_grid.get_step_length(),
               " step_num:", x_grid.get_step_num(), " end:", x_grid.get_end_line());
  }
  std::vector<ScaleGrid>& y_grid_list = gcell_axis.get_y_grid_list();
  RTLOG.info(Loc::current(), RTUTIL.getSpaceByTabNum(2), "y_grid_list");
  for (ScaleGrid& y_grid : y_grid_list) {
    RTLOG.info(Loc::current(), RTUTIL.getSpaceByTabNum(3), "start:", y_grid.get_start_line(), " step_length:", y_grid.get_step_length(),
               " step_num:", y_grid.get_step_num(), " end:", y_grid.get_end_line());
  }
  // **********        Die        ********** //
  Die& die = _database.get_die();
  RTLOG.info(Loc::current(), RTUTIL.getSpaceByTabNum(1), "die");
  RTLOG.info(Loc::current(), RTUTIL.getSpaceByTabNum(2), "real:(", die.get_real_ll_x(), ",", die.get_real_ll_y(), ")-(", die.get_real_ur_x(), ",",
             die.get_real_ur_y(), ")");
  RTLOG.info(Loc::current(), RTUTIL.getSpaceByTabNum(2), "grid:(", die.get_grid_ll_x(), ",", die.get_grid_ll_y(), ")-(", die.get_grid_ur_x(), ",",
             die.get_grid_ur_y(), ")");
  // **********    RoutingLayer   ********** //
  std::vector<RoutingLayer>& routing_layer_list = _database.get_routing_layer_list();
  RTLOG.info(Loc::current(), RTUTIL.getSpaceByTabNum(1), "routing_layer_num");
  RTLOG.info(Loc::current(), RTUTIL.getSpaceByTabNum(2), routing_layer_list.size());
  RTLOG.info(Loc::current(), RTUTIL.getSpaceByTabNum(1), "routing_layer");
  for (RoutingLayer& routing_layer : routing_layer_list) {
    RTLOG.info(Loc::current(), RTUTIL.getSpaceByTabNum(2), "idx:", routing_layer.get_layer_idx(), " order:", routing_layer.get_layer_order(),
               " name:", routing_layer.get_layer_name(), " prefer_direction:", GetDirectionName()(routing_layer.get_prefer_direction()));

    ScaleAxis& track_axis = routing_layer.get_track_axis();
    RTLOG.info(Loc::current(), RTUTIL.getSpaceByTabNum(2), "track_axis");
    std::vector<ScaleGrid>& x_grid_list = track_axis.get_x_grid_list();
    RTLOG.info(Loc::current(), RTUTIL.getSpaceByTabNum(3), "x_grid_list");
    for (ScaleGrid& x_grid : x_grid_list) {
      RTLOG.info(Loc::current(), RTUTIL.getSpaceByTabNum(4), "start:", x_grid.get_start_line(), " step_length:", x_grid.get_step_length(),
                 " step_num:", x_grid.get_step_num(), " end:", x_grid.get_end_line());
    }
    std::vector<ScaleGrid>& y_grid_list = track_axis.get_y_grid_list();
    RTLOG.info(Loc::current(), RTUTIL.getSpaceByTabNum(3), "y_grid_list");
    for (ScaleGrid& y_grid : y_grid_list) {
      RTLOG.info(Loc::current(), RTUTIL.getSpaceByTabNum(4), "start:", y_grid.get_start_line(), " step_length:", y_grid.get_step_length(),
                 " step_num:", y_grid.get_step_num(), " end:", y_grid.get_end_line());
    }
  }
  // **********      CutLayer     ********** //
  std::vector<CutLayer>& cut_layer_list = _database.get_cut_layer_list();
  RTLOG.info(Loc::current(), RTUTIL.getSpaceByTabNum(1), "cut_layer_num");
  RTLOG.info(Loc::current(), RTUTIL.getSpaceByTabNum(2), cut_layer_list.size());
  RTLOG.info(Loc::current(), RTUTIL.getSpaceByTabNum(1), "cut_layer");
  for (CutLayer& cut_layer : cut_layer_list) {
    RTLOG.info(Loc::current(), RTUTIL.getSpaceByTabNum(2), "idx:", cut_layer.get_layer_idx(), " order:", cut_layer.get_layer_order(),
               " name:", cut_layer.get_layer_name());
  }
  // **********      ViaMaster    ********** //
  std::vector<std::vector<ViaMaster>>& layer_via_master_list = _database.get_layer_via_master_list();
  RTLOG.info(Loc::current(), RTUTIL.getSpaceByTabNum(1), "layer_via_master_list");
  for (size_t below_layer_idx = 0; below_layer_idx < layer_via_master_list.size(); below_layer_idx++) {
    std::string via_master_name_string = (routing_layer_list[below_layer_idx].get_layer_name() + ": ");
    for (ViaMaster& via_master : layer_via_master_list[below_layer_idx]) {
      via_master_name_string += (via_master.get_via_name() + " ");
    }
    RTLOG.info(Loc::current(), RTUTIL.getSpaceByTabNum(2), via_master_name_string);
  }
  // **********      Obstacle     ********** //
  RTLOG.info(Loc::current(), RTUTIL.getSpaceByTabNum(1), "routing_obstacle_num");
  RTLOG.info(Loc::current(), RTUTIL.getSpaceByTabNum(2), _database.get_routing_obstacle_list().size());
  RTLOG.info(Loc::current(), RTUTIL.getSpaceByTabNum(1), "cut_obstacle_num");
  RTLOG.info(Loc::current(), RTUTIL.getSpaceByTabNum(2), _database.get_cut_obstacle_list().size());
  // **********       Macro       ********** //
  std::vector<Macro>& macro_list = _database.get_macro_list();
  RTLOG.info(Loc::current(), RTUTIL.getSpaceByTabNum(1), "macro_num");
  RTLOG.info(Loc::current(), RTUTIL.getSpaceByTabNum(2), macro_list.size());
  // **********        Net        ********** //
  std::vector<Net>& net_list = _database.get_net_list();
  RTLOG.info(Loc::current(), RTUTIL.getSpaceByTabNum(1), "net_num");
  RTLOG.info(Loc::current(), RTUTIL.getSpaceByTabNum(2), net_list.size());
  size_t total_pin_num = 0;
  for (Net& net : net_list) {
    total_pin_num += net.get_pin_list().size();
  }
  RTLOG.info(Loc::current(), RTUTIL.getSpaceByTabNum(1), "pin_num");
  RTLOG.info(Loc::current(), RTUTIL.getSpaceByTabNum(2), total_pin_num);
  RTLOG.info(Loc::current(), RTUTIL.getSpaceByTabNum(1), "pin_num_ratio");

  size_t pin_num_upper_limit = 100;
  std::map<size_t, size_t> pin_net_map;
  for (Net& net : net_list) {
    pin_net_map[std::min(net.get_pin_list().size(), pin_num_upper_limit)]++;
  }
  for (auto& [pin_num, net_num] : pin_net_map) {
    std::string head_info = "net with ";
    if (pin_num == pin_num_upper_limit) {
      head_info += ">=";
    }
    RTLOG.info(Loc::current(), RTUTIL.getSpaceByTabNum(2), head_info, pin_num, " pins: ", net_num, "(", RTUTIL.getPercentage(net_num, net_list.size()), ")");
  }
  /////////////////////////////////////////////
}

void DataManager::outputScript()
{
  std::string& dm_temp_directory_path = _config.dm_temp_directory_path;

  std::ofstream* python_file = RTUTIL.getOutputFileStream(RTUTIL.getString(dm_temp_directory_path, "plot.py"));
  RTUTIL.pushStream(python_file, "import os", "\n");
  RTUTIL.pushStream(python_file, "import pandas as pd", "\n");
  RTUTIL.pushStream(python_file, "import matplotlib.pyplot as plt", "\n");
  RTUTIL.pushStream(python_file, "import seaborn as sns", "\n");
  RTUTIL.pushStream(python_file, "import numpy as np", "\n");
  RTUTIL.pushStream(python_file, "from multiprocessing import Pool", "\n");
  RTUTIL.pushStream(python_file, "directory = os.getcwd()", "\n");
  RTUTIL.pushStream(python_file, "output_dir = os.path.join(directory, 'output_png')", "\n");
  RTUTIL.pushStream(python_file, "os.makedirs(output_dir, exist_ok=True)", "\n");
  RTUTIL.pushStream(python_file, "def process_csv(filename):", "\n");
  RTUTIL.pushStream(python_file, "    output_name = os.path.basename(os.path.dirname(filename)) + \"_\" + os.path.splitext(os.path.basename(filename))[0]",
                    "\n");
  RTUTIL.pushStream(python_file, "    plt.figure()  ", "\n");
  RTUTIL.pushStream(python_file, "    temp = sns.heatmap(np.array(pd.read_csv(filename)), cmap='hot_r')", "\n");
  RTUTIL.pushStream(python_file, "    temp.set_title(output_name)", "\n");
  RTUTIL.pushStream(python_file, "    plt.savefig(os.path.join(output_dir, output_name + \".png\"), dpi=300, bbox_inches='tight')", "\n");
  RTUTIL.pushStream(python_file, "    plt.close()  ", "\n");
  RTUTIL.pushStream(python_file, "csv_files = [os.path.join(root, file) for root, _, files in os.walk(directory) for file in files if file.endswith(\".csv\")]",
                    "\n");
  RTUTIL.pushStream(python_file, "with Pool() as pool:", "\n");
  RTUTIL.pushStream(python_file, "    pool.map(process_csv, csv_files)", "\n");
  RTUTIL.closeFileStream(python_file);
}

#endif

#if 1  // destroy

void DataManager::releaseAfterDR()
{
  _database.get_net_global_result_map().clear();
  rebuildGlobalResultRTree();
  _database.get_net_steiner_length_map().clear();
}

void DataManager::releaseAfterVR()
{
  releaseAfterDR();
  _macro_cut_trees.clear();
  for (auto& layer_trees : _database.get_type_layer_fixed_rect_rtree_map()) {
    layer_trees.clear();
  }
  std::vector<Obstacle>().swap(_database.get_routing_obstacle_list());
  std::vector<Obstacle>().swap(_database.get_cut_obstacle_list());
  _database.get_violation_rtree().clear();
  _database.get_access_point_rtree().clear();
}

void DataManager::destroyDatabaseResult()
{
  _database.get_net_detailed_result_map().clear();
  _database.get_net_detailed_patch_map().clear();
}

#endif

}  // namespace irt

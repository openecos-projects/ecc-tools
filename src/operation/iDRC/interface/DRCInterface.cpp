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

#include "DRCInterface.hpp"

#include <array>
#include <cstdlib>
#include <cstring>
#include <type_traits>

#include "DataManager.hpp"
#include "GDSPlotter.hpp"
#include "IdbBlockages.h"
#include "IdbViaMaster.h"
#include "Monitor.hpp"
#include "ReplayCapture.h"
#include "RuleValidator.hpp"
#include "Utility.hpp"
#include "feature_manager.h"
#include "idm.h"
#include "utility/logger/Logger.hpp"
namespace idrc {

// public

DRCInterface& DRCInterface::getInst()
{
  if (_drc_interface_instance == nullptr) {
    _drc_interface_instance = new DRCInterface();
  }
  return *_drc_interface_instance;
}

void DRCInterface::destroyInst()
{
  if (_drc_interface_instance != nullptr) {
    delete _drc_interface_instance;
    _drc_interface_instance = nullptr;
  }
}

#if 1  // 外部调用DRC的API

#if 1  // iDRC

void DRCInterface::initDRC(std::map<std::string, std::any> config_map, bool enable_quiet)
{
  Logger::initInst();
  DRCLOG.setQuiet(enable_quiet);
  // clang-format off
  DRCLOG.info(Loc::current(), ">>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>");
  DRCLOG.info(Loc::current(), "______________________________   _____________________________________   ");
  DRCLOG.info(Loc::current(), "___(_)__  __ \\__  __ \\_  ____/   __  ___/__  __/__    |__  __ \\__  __/");
  DRCLOG.info(Loc::current(), "__  /__  / / /_  /_/ /  /        _____ \\__  /  __  /| |_  /_/ /_  /     ");
  DRCLOG.info(Loc::current(), "_  / _  /_/ /_  _, _// /___      ____/ /_  /   _  ___ |  _, _/_  /       ");
  DRCLOG.info(Loc::current(), "/_/  /_____/ /_/ |_| \\____/      /____/ /_/    /_/  |_/_/ |_| /_/       ");
  DRCLOG.info(Loc::current(), ">>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>");
  // clang-format on
  DRCLOG.printLogFilePath();
  //////////////////////////////////////////////////////
  //////////////////////////////////////////////////////
  //////////////////////////////////////////////////////
  Monitor monitor;
  DRCLOG.info(Loc::current(), "Starting...");

  DataManager::initInst();
  DRCDM.input(config_map);
  GDSPlotter::initInst();
  DRCGP.init();
  RuleValidator::initInst();

  DRCLOG.info(Loc::current(), "Completed", monitor.getStatsInfo());
}

void DRCInterface::runDRC()
{
  bool origin_quiet = DRCLOG.isQuiet();
  DRCLOG.disableQuiet();

  ecc::replay::analysisPhase("drc_shapes_started", "run DRC");
  std::vector<DRCShape> env_shape_list = buildEnvShapeList();
  std::vector<DRCShape> result_shape_list = buildResultShapeList();
  ecc::replay::analysisPhase("drc_shapes_completed", "run DRC");
  std::vector<ids::Violation> violation_list = getViolationList(std::move(env_shape_list), std::move(result_shape_list), {}, {});

  std::map<std::string, std::vector<ids::Violation>> type_violation_map;
  ecc::replay::analysisPhase("drc_checks_completed", "run DRC");
  for (ids::Violation& violation : violation_list) {
    type_violation_map[violation.violation_type].push_back(std::move(violation));
  }
  printSummary(type_violation_map);
  outputViolationJson(type_violation_map);
  outputViolationFile(type_violation_map);
  outputTofeature(type_violation_map);
  ecc::replay::analysisPhase("drc_report_completed", "run DRC");

  DRCLOG.setQuiet(origin_quiet);
}

void DRCInterface::destroyDRC()
{
  Monitor monitor;
  DRCLOG.info(Loc::current(), "Starting...");

  RuleValidator::destroyInst();
  DRCGP.destroy();
  GDSPlotter::destroyInst();
  DataManager::destroyInst();

  DRCLOG.info(Loc::current(), "Completed", monitor.getStatsInfo());

  DRCLOG.printLogFilePath();
  // clang-format off
  DRCLOG.info(Loc::current(), ">>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>");
  DRCLOG.info(Loc::current(), "______________________________   _____________________   _____________________  __  ");
  DRCLOG.info(Loc::current(), "___(_)__  __ \\__  __ \\_  ____/   ___  ____/___  _/__  | / /___  _/_  ___/__  / / /");
  DRCLOG.info(Loc::current(), "__  /__  / / /_  /_/ /  /        __  /_    __  / __   |/ / __  / _____ \\__  /_/ /  ");
  DRCLOG.info(Loc::current(), "_  / _  /_/ /_  _, _// /___      _  __/   __/ /  _  /|  / __/ /  ____/ /_  __  /    ");
  DRCLOG.info(Loc::current(), "/_/  /_____/ /_/ |_| \\____/      /_/      /___/  /_/ |_/  /___/  /____/ /_/ /_/    ");
  DRCLOG.info(Loc::current(), ">>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>");
  // clang-format on
  Logger::destroyInst();
}

int32_t DRCInterface::getClusterPitch()
{
  return DRCDM.getOnlyPitch();
}

std::vector<int32_t> DRCInterface::getEnvOnlyRoutingLayers()
{
  auto& database = DRCDM.getDatabase();
  const auto& enabled = database.get_exist_rule_set();
  std::vector<int32_t> layers;
  for (auto& layer : database.get_routing_layer_list()) {
    const auto& step = layer.get_min_step_rule();
    const auto& notch = layer.get_notch_spacing_rule();
    if ((enabled.contains(ViolationType::kCornerFillSpacing) && layer.get_corner_fill_spacing_rule().has_corner_fill)
        || (enabled.contains(ViolationType::kCornerSpacing) && !layer.get_corner_spacing_rule_list().empty())
        || (enabled.contains(ViolationType::kMinHole) && layer.get_min_hole_rule().min_hole_area > 0)
        || (enabled.contains(ViolationType::kMinStep) && (step.min_step > 0 || step.lef58_min_step > 0))
        || (enabled.contains(ViolationType::kNotchSpacing) && notch.notch_spacing > 0 && notch.notch_length > 0)) {
      layers.push_back(layer.get_layer_idx());
    }
  }
  return layers;
}

std::vector<ids::Violation> DRCInterface::getViolationList(const std::vector<ids::Shape>& ids_env_shape_list,
                                                           const std::vector<ids::Shape>& ids_result_shape_list,
                                                           const std::set<std::string>& ids_check_type_set,
                                                           const std::vector<ids::Shape>& ids_check_region_list, const ids::VerificationOptions* options,
                                                           bool check_default_macro)
{
  std::shared_ptr<std::vector<DRCShape>> shared_env_shapes;
  if (options && options->env_cache_key != 0) {
    for (const auto* source : {static_cast<const ids::RVClusterCache*>(options->cluster_cache), options->env_cluster_cache}) {
      if (source && *source && (*source)->get_env_cache_key() == options->env_cache_key
          && (*source)->get_database_revision() == DRCDM.getDatabaseRevision() && (*source)->get_shared_env_shapes()) {
        shared_env_shapes = (*source)->get_shared_env_shapes();
        break;
      }
    }
  }
  const bool allow_parallel = !omp_in_parallel() && (!options || options->max_threads != 1);
  const int threads = options && options->max_threads > 0 ? options->max_threads : omp_get_max_threads();
  const auto convert = [&](const auto& ids_shapes, auto transform) {
    std::vector<DRCShape> shapes(ids_shapes.size());
    if (allow_parallel && shapes.size() >= 8192) {
#pragma omp parallel for schedule(static) num_threads(threads)
      for (size_t i = 0; i < shapes.size(); ++i) {
        shapes[i] = transform(ids_shapes[i]);
      }
    } else {
      std::ranges::transform(ids_shapes, shapes.begin(), transform);
    }
    return shapes;
  };
  auto drc_env_shape_list
      = shared_env_shapes ? std::vector<DRCShape>{} : convert(ids_env_shape_list, [&](const auto& shape) { return convertToDRCShape(shape); });
  if (!shared_env_shapes) {
    std::erase_if(drc_env_shape_list, [](const DRCShape& shape) { return shape.get_layer_idx() < 0; });
  }
  const int32_t regular_net_num = static_cast<int32_t>(dmInst->get_idb_def_service()->get_design()->get_net_list()->get_net_list().size());
  auto drc_result_shape_list = convert(ids_result_shape_list, [&](const auto& shape) {
    auto converted = convertToDRCShape(shape);
    converted.set_is_special_net(shape.net_idx >= regular_net_num);
    return converted;
  });
  std::set<ViolationType> drc_check_type_set;
  for (const std::string& ids_check_type : ids_check_type_set) {
    drc_check_type_set.insert(GetViolationTypeByName()(ids_check_type));
  }
  std::vector<DRCShape> drc_check_region_list;
  drc_check_region_list.reserve(ids_check_region_list.size());
  for (const ids::Shape& ids_check_region : ids_check_region_list) {
    drc_check_region_list.push_back(convertToDRCShape(ids_check_region));
  }
  return getViolationList(std::move(drc_env_shape_list), std::move(drc_result_shape_list), std::move(drc_check_type_set), std::move(drc_check_region_list),
                          options, check_default_macro, std::move(shared_env_shapes));
}

// 1. assume no instance is placed within "spacing" distance, only check routing shapes
// 2. assume macros are seperated at least "spacing" distance, parallel check each macro
std::vector<Violation> DRCInterface::getMacroViolationList(const std::vector<DRCShape>& drc_result_shape_list,
                                                           const std::vector<DRCShape>& drc_env_shape_list,
                                                           const std::vector<DRCShape>& drc_check_region_list, bool allow_parallel, int max_threads)
{
  const auto& macro_obs_list = DRCDM.getDatabase().get_macro_obs_list();
  const auto& indexes = DRCDM.getMacroObsLayerIndexes();
  const auto& pin_indexes = DRCDM.getMacroObsPinIndexes();
  if (indexes.empty()) {
    return {};
  }
  std::array<std::vector<const DataManager::MacroObsLayerRTree*>, 2> layer_indexes;
  for (const auto& [layer, index] : indexes) {
    const auto [is_routing, layer_idx] = layer;
    if (layer_idx >= 0) {
      auto& by_layer = layer_indexes[is_routing];
      by_layer.resize(static_cast<size_t>(layer_idx) + 1);
      by_layer[layer_idx] = &index;
    }
  }

  using MacroLayerShapes = std::map<DataManager::MacroObsLayerId, std::vector<const DRCShape*>>;
  const auto collect = [&](const std::vector<DRCShape>& source_shapes, bool only_net_pins, const MacroLayerShapes* active_layers, size_t begin,
                           size_t end, MacroLayerShapes& buckets) {
    for (size_t i = begin; i < end; ++i) {
      const DRCShape& shape = source_shapes[i];
      if (only_net_pins && shape.get_net_idx() < 0) {
        continue;
      }
      const auto& by_layer = layer_indexes[shape.get_is_routing()];
      const auto layer = static_cast<size_t>(shape.get_layer_idx());
      if (layer >= by_layer.size() || !by_layer[layer]) {
        continue;
      }
      const auto& index = *by_layer[layer];
      const auto query_rect = DataManager::getMacroObsIndexBox(shape.get_rect());
      for (auto it = index.qbegin(bgi::intersects(query_rect)); it != index.qend(); ++it) {
        if (active_layers != nullptr && !active_layers->contains(it->second)) {
          continue;
        }
        const auto& [macro_idx, obs_layer_idx] = it->second;
        const MacroObsLayer& obs_layer = macro_obs_list[macro_idx].obs_layer_list[obs_layer_idx];
        const PlanarRect check_rect = DRCUTIL.getEnlargedRect(obs_layer.bounding_box, obs_layer.min_spacing);
        if (DRCUTIL.isClosedOverlap(check_rect, shape.get_rect())) {
          buckets[it->second].push_back(&shape);
        }
      }
    }
  };
  const auto collect_all = [&](const std::vector<DRCShape>& source_shapes, bool only_net_pins, const MacroLayerShapes* active_layers) {
    MacroLayerShapes result;
    const size_t shape_count = source_shapes.size();
    if (allow_parallel && shape_count >= 16384 && max_threads > 1) {
      const int chunks = static_cast<int>(std::min<size_t>(max_threads, shape_count / 8192));
      std::vector<MacroLayerShapes> chunk_buckets(chunks);
#pragma omp parallel for schedule(static) num_threads(chunks)
      for (int chunk = 0; chunk < chunks; ++chunk) {
        collect(source_shapes, only_net_pins, active_layers, shape_count * chunk / chunks, shape_count * (chunk + 1) / chunks, chunk_buckets[chunk]);
      }
      result = std::move(chunk_buckets.front());
      for (int chunk = 1; chunk < chunks; ++chunk) {
        for (auto& [id, shapes] : chunk_buckets[chunk]) {
          auto [entry, inserted] = result.try_emplace(id, std::move(shapes));
          if (!inserted) {
            entry->second.insert(entry->second.end(), shapes.begin(), shapes.end());
          }
        }
      }
    } else {
      collect(source_shapes, only_net_pins, active_layers, 0, shape_count, result);
    }
    return result;
  };
  MacroLayerShapes shapes_by_macro_layer = collect_all(drc_result_shape_list, false, nullptr);
  if (shapes_by_macro_layer.empty()) {
    return {};
  }
  // When the caller provides environment shapes (e.g. iRT API mode or runDRC), resolve macro pin ownership
  // in the caller's own net_idx namespace rather than assuming caller net_idx == idb_net->get_id().
  const bool use_caller_env_pins = !drc_env_shape_list.empty();
  MacroLayerShapes env_shapes_by_macro_layer;
  if (use_caller_env_pins) {
    env_shapes_by_macro_layer = collect_all(drc_env_shape_list, true, &shapes_by_macro_layer);
  }

  struct MacroLayerCheck
  {
    DataManager::MacroObsLayerId layer_id;
    const MacroObsLayer* obs_layer;
    const std::vector<const DRCShape*>* shapes;
    const std::vector<const DRCShape*>* env_shapes;
  };
  std::vector<MacroLayerCheck> checks;
  checks.reserve(shapes_by_macro_layer.size());
  for (const auto& [id, shapes] : shapes_by_macro_layer) {
    const auto& [macro_idx, obs_layer_idx] = id;
    const MacroObsLayer& obs_layer = macro_obs_list[macro_idx].obs_layer_list[obs_layer_idx];
    if (!drc_check_region_list.empty()) {
      const PlanarRect check_rect = DRCUTIL.getEnlargedRect(obs_layer.bounding_box, obs_layer.min_spacing);
      bool is_in_check_region = false;
      for (const DRCShape& drc_check_region : drc_check_region_list) {
        if (DRCUTIL.isClosedOverlap(check_rect, drc_check_region.get_rect())) {
          is_in_check_region = true;
          break;
        }
      }
      if (!is_in_check_region) {
        continue;
      }
    }
    const std::vector<const DRCShape*>* env_shapes = nullptr;
    if (use_caller_env_pins) {
      if (auto env_it = env_shapes_by_macro_layer.find(id); env_it != env_shapes_by_macro_layer.end()) {
        env_shapes = &env_it->second;
      }
    }
    checks.push_back({id, &obs_layer, &shapes, env_shapes});
  }
  if (checks.empty()) {
    return {};
  }

  const int32_t thread_num = static_cast<int32_t>(std::min(checks.size(), static_cast<size_t>(max_threads)));
  std::vector<std::vector<Violation>> violation_list_list(checks.size());
#pragma omp parallel for if (allow_parallel) num_threads(thread_num)
  for (size_t i = 0; i < checks.size(); ++i) {
    const MacroObsLayer& macro_obs_layer = *checks[i].obs_layer;
    std::vector<Violation>& violation_list = violation_list_list[i];
    std::map<int32_t, GTLPolySetInt> net_polyset_map;
    for (const DRCShape* shape : *checks[i].shapes) {
      net_polyset_map[shape->get_net_idx()] += DRCUTIL.convertToGTLRectInt(shape->get_rect());
    }

    std::map<int32_t, std::vector<PlanarRect>> caller_net_pin_rect_map;
    if (use_caller_env_pins && checks[i].env_shapes != nullptr) {
      if (auto pin_tree_it = pin_indexes.find(checks[i].layer_id); pin_tree_it != pin_indexes.end()) {
        const auto& pin_rtree = pin_tree_it->second;
        for (const DRCShape* env_shape : *checks[i].env_shapes) {
          const int32_t env_net_idx = env_shape->get_net_idx();
          if (!net_polyset_map.contains(env_net_idx)) {
            continue;
          }
          const PlanarRect& env_rect = env_shape->get_rect();
          const auto query_box = DataManager::getMacroObsIndexBox(env_rect);
          for (auto it = pin_rtree.qbegin(bgi::intersects(query_box)); it != pin_rtree.qend(); ++it) {
            const PlanarRect& pin_rect = macro_obs_layer.pin_rect_list[it->second];
            if (DRCUTIL.isOpenOverlap(env_rect, pin_rect)) {
              caller_net_pin_rect_map[env_net_idx].push_back(pin_rect);
            }
          }
        }
        for (auto& [env_net_idx, pin_rects] : caller_net_pin_rect_map) {
          (void) env_net_idx;
          if (pin_rects.size() > 1) {
            std::sort(pin_rects.begin(), pin_rects.end(), CmpPlanarRectByXASC());
            pin_rects.erase(std::unique(pin_rects.begin(), pin_rects.end()), pin_rects.end());
          }
        }
      }
    }
    const auto& active_net_pin_rect_map = use_caller_env_pins ? caller_net_pin_rect_map : macro_obs_layer.net_pin_rect_map;

    for (auto& [net_idx, net_polyset] : net_polyset_map) {
      const auto pin_it = active_net_pin_rect_map.find(net_idx);
      const bool has_same_net_pins = pin_it != active_net_pin_rect_map.end() && !pin_it->second.empty();
      GTLPolySetInt checked_polyset = net_polyset;
      if (has_same_net_pins) {
        GTLPolySetInt same_net_pin_polyset;
        for (const PlanarRect& pin_rect : pin_it->second) {
          same_net_pin_polyset += DRCUTIL.convertToGTLRectInt(pin_rect);
        }
        // Only exempt geometry inside same-net macro pins, never entire wires or foreign-net pins.
        checked_polyset -= same_net_pin_polyset;
      }

      std::vector<GTLRectInt> max_rect_list;
      gtl::get_max_rectangles(max_rect_list, checked_polyset);
      std::vector<PlanarRect> violation_rect_list;
      for (const GTLRectInt& max_rect : max_rect_list) {
        PlanarRect result_rect = DRCUTIL.convertToPlanarRect(max_rect);
        for (const PlanarRect& obs_rect : macro_obs_layer.obs_rect_list) {
          if (macro_obs_layer.min_spacing <= DRCUTIL.getEuclideanDistance(obs_rect, result_rect)) {
            continue;
          }
          PlanarRect spacing_rect = DRCUTIL.getSpacingRect(obs_rect, result_rect);
          if (has_same_net_pins && isShieldedBySameNetMacroPin(pin_it->second, obs_rect, result_rect, spacing_rect)) {
            continue;
          }
          violation_rect_list.push_back(std::move(spacing_rect));
        }
      }

      // polygon_90_set only keeps areas, zero-area violations (line/point) are dropped by clean()
      GTLPolySetInt violation_polyset;
      std::vector<PlanarRect> zero_area_violation_rect_list;
      for (PlanarRect& violation_rect : violation_rect_list) {
        if (violation_rect.getArea() == 0) {
          zero_area_violation_rect_list.push_back(violation_rect);
        } else {
          violation_polyset += DRCUTIL.convertToGTLRectInt(violation_rect);
        }
      }
      std::vector<GTLRectInt> merged_rect_list;
      gtl::get_max_rectangles(merged_rect_list, violation_polyset);

      std::vector<PlanarRect> final_violation_rect_list;
      final_violation_rect_list.reserve(merged_rect_list.size() + zero_area_violation_rect_list.size());
      for (const GTLRectInt& merged_rect : merged_rect_list) {
        final_violation_rect_list.push_back(DRCUTIL.convertToPlanarRect(merged_rect));
      }
      final_violation_rect_list.insert(final_violation_rect_list.end(), zero_area_violation_rect_list.begin(), zero_area_violation_rect_list.end());

      // zero-area violations can not be merged by polygon set, remove duplicated ones at last
      std::vector<PlanarRect> unique_violation_rect_list;
      unique_violation_rect_list.reserve(final_violation_rect_list.size());
      for (const PlanarRect& violation_rect : final_violation_rect_list) {
        if (violation_rect.getArea() != 0) {
          unique_violation_rect_list.push_back(violation_rect);
          continue;
        }
        bool is_duplicated = false;
        for (const PlanarRect& kept_rect : unique_violation_rect_list) {
          if (DRCUTIL.isInside(kept_rect, violation_rect)) {
            is_duplicated = true;
            break;
          }
        }
        if (!is_duplicated) {
          unique_violation_rect_list.push_back(violation_rect);
        }
      }

      for (const PlanarRect& violation_rect : unique_violation_rect_list) {
        Violation violation;
        violation.set_violation_type(ViolationType::kMacroObsSpacing);
        violation.set_is_routing(macro_obs_layer.is_routing);
        violation.set_violation_net_set({net_idx});
        violation.set_required_size(macro_obs_layer.min_spacing);
        violation.set_layer_idx(macro_obs_layer.layer_idx);
        violation.set_rect(violation_rect);
        violation_list.push_back(std::move(violation));
      }
    }
  }

  std::vector<Violation> violation_list;
  for (std::vector<Violation>& sub_violation_list : violation_list_list) {
    violation_list.insert(violation_list.end(), sub_violation_list.begin(), sub_violation_list.end());
  }
  std::sort(violation_list.begin(), violation_list.end(), CmpViolation());
  violation_list.erase(std::unique(violation_list.begin(), violation_list.end()), violation_list.end());
  return violation_list;
}

bool DRCInterface::isShieldedBySameNetMacroPin(const std::vector<PlanarRect>& same_net_pin_list, const PlanarRect& obs_rect,
                                               const PlanarRect& result_rect, const PlanarRect& spacing_rect)
{
  const double result_dist = DRCUTIL.getEuclideanDistance(obs_rect, result_rect);
  const bool closed_overlap = DRCUTIL.isClosedOverlap(obs_rect, result_rect);
  for (const PlanarRect& pin_rect : same_net_pin_list) {
    // Only a same-net pin directly touching/abutting this checked piece can shield its escape.
    if (!DRCUTIL.isClosedOverlap(pin_rect, result_rect)) {
      continue;
    }
    // Never exempt a shape touching or overlapping OBS unless that contact lies entirely on the pin itself.
    if (closed_overlap) {
      if (DRCUTIL.isInside(pin_rect, spacing_rect)) {
        return true;
      }
      continue;
    }
    // Never exempt a shape placed closer to OBS than the same-net pin itself.
    if (result_dist < DRCUTIL.getEuclideanDistance(obs_rect, pin_rect)) {
      continue;
    }
    if (DRCUTIL.isInside(pin_rect, spacing_rect)) {
      return true;
    }
    const PlanarRect pin_obs_gap = DRCUTIL.getSpacingRect(obs_rect, pin_rect);
    if (DRCUTIL.isInside(pin_obs_gap, spacing_rect)) {
      return true;
    }
    GTLPolySetInt shield_polyset;
    shield_polyset += DRCUTIL.convertToGTLRectInt(pin_rect);
    if (pin_obs_gap.getArea() > 0) {
      shield_polyset += DRCUTIL.convertToGTLRectInt(pin_obs_gap);
    }
    std::vector<GTLRectInt> shield_rects;
    gtl::get_max_rectangles(shield_rects, shield_polyset);
    for (const GTLRectInt& shield_rect : shield_rects) {
      if (DRCUTIL.isInside(DRCUTIL.convertToPlanarRect(shield_rect), spacing_rect)) {
        return true;
      }
    }
  }
  return false;
}

std::vector<ids::Violation> DRCInterface::convertToIDSViolationList(const std::vector<Violation>& violation_list)
{
  std::vector<ids::Violation> ids_violation_list;
  ids_violation_list.reserve(violation_list.size());
  for (const Violation& violation : violation_list) {
    ids::Violation ids_violation;
    ids_violation.violation_type = GetViolationTypeName()(violation.get_violation_type());
    ids_violation.ll_x = violation.get_ll_x();
    ids_violation.ll_y = violation.get_ll_y();
    ids_violation.ur_x = violation.get_ur_x();
    ids_violation.ur_y = violation.get_ur_y();
    ids_violation.layer_idx = violation.get_layer_idx();
    ids_violation.is_routing = violation.get_is_routing();
    ids_violation.violation_net_set = violation.get_violation_net_set();
    ids_violation.required_size = violation.get_required_size();
    ids_violation.soft_spacing = violation.is_soft_spacing();
    ids_violation_list.push_back(std::move(ids_violation));
  }
  return ids_violation_list;
}

std::vector<ids::Violation> DRCInterface::getViolationList(std::vector<DRCShape> drc_env_shape_list, std::vector<DRCShape> drc_result_shape_list,
                                                           std::set<ViolationType> drc_check_type_set, std::vector<DRCShape> drc_check_region_list,
                                                           const ids::VerificationOptions* options, bool check_default_macro,
                                                           std::shared_ptr<std::vector<DRCShape>> shared_env_shapes)
{
  const std::vector<DRCShape>& active_env_shapes = shared_env_shapes ? *shared_env_shapes : drc_env_shape_list;
  // Check macro-obstruction spacing directly because rule-name conversion omits it.
  const bool need_check_macro = (check_default_macro || drc_check_type_set.empty() || drc_check_type_set.contains(ViolationType::kMacroObsSpacing))
                                && !DRCDM.getDatabase().get_macro_obs_list().empty();
  std::vector<Violation> macro_violation_list;
  if (need_check_macro) {
    // Finish reading the borrowed shapes before moving their vectors into rule validation.
    const bool allow_macro_parallel = !omp_in_parallel() && (!options || options->max_threads != 1);
    const int max_threads = options && options->max_threads > 0 ? options->max_threads : omp_get_max_threads();
    macro_violation_list = getMacroViolationList(drc_result_shape_list, active_env_shapes, drc_check_region_list, allow_macro_parallel, max_threads);
  }
  std::vector<Violation> def_blockage_violation_list
      = getDefBlockageViolationList(drc_result_shape_list, active_env_shapes, drc_check_type_set, drc_check_region_list);
  std::vector<Violation> violation_list = DRCRV.verify(std::move(drc_env_shape_list), std::move(drc_result_shape_list), std::move(drc_check_type_set),
                                                       std::move(drc_check_region_list), options, std::move(shared_env_shapes));
  violation_list.insert(violation_list.end(), macro_violation_list.begin(), macro_violation_list.end());
  violation_list.insert(violation_list.end(), std::make_move_iterator(def_blockage_violation_list.begin()),
                        std::make_move_iterator(def_blockage_violation_list.end()));
  return convertToIDSViolationList(violation_list);
}

#endif

#endif

#if 1  // DRC调用外部的API

#if 1  // TopData

#if 1  // input

void DRCInterface::input(std::map<std::string, std::any>& config_map)
{
  DRCDM.input(config_map);
}

void DRCInterface::wrapConfig(std::map<std::string, std::any>& config_map)
{
  DRCDM.wrapConfig(config_map);
}

void DRCInterface::wrapDatabase()
{
  DRCDM.wrapDatabase();
}

void DRCInterface::wrapDBInfo()
{
  DRCDM.wrapDBInfo();
}

void DRCInterface::wrapMicronDBU()
{
  DRCDM.wrapMicronDBU();
}

void DRCInterface::wrapManufactureGrid()
{
  DRCDM.wrapManufactureGrid();
}

void DRCInterface::wrapDie()
{
  DRCDM.wrapDie();
}

void DRCInterface::wrapDesignRule()
{
  DRCDM.wrapDesignRule();
}

void DRCInterface::wrapLayerList()
{
  DRCDM.wrapLayerList();
}

void DRCInterface::wrapTrackAxis(RoutingLayer& routing_layer, idb::IdbLayerRouting* idb_layer)
{
  DRCDM.wrapTrackAxis(routing_layer, idb_layer);
}

void DRCInterface::wrapRoutingDesignRule(RoutingLayer& routing_layer, idb::IdbLayerRouting* idb_layer)
{
  DRCDM.wrapRoutingDesignRule(routing_layer, idb_layer);
}

void DRCInterface::wrapCutDesignRule(CutLayer& cut_layer, idb::IdbLayerCut* idb_layer)
{
  DRCDM.wrapCutDesignRule(cut_layer, idb_layer);
}

void DRCInterface::wrapLayerInfo()
{
  DRCDM.wrapLayerInfo();
}

Direction DRCInterface::getDRCDirectionByDB(idb::IdbLayerDirection idb_direction)
{
  return DRCDM.getDRCDirectionByDB(idb_direction);
}

#endif

#if 1  // output

void DRCInterface::output()
{
}

#endif

#endif

#if 1  // check

namespace {

void appendPinViaShapeList(std::vector<DRCShape>& shape_list, idb::IdbVia* idb_via, int32_t net_idx);
void appendWireViaShapeList(std::vector<DRCShape>& shape_list, idb::IdbVia* idb_via, int32_t net_idx,
                            ids::Shape::SourceType source_type);

}  // namespace

std::vector<DRCShape> DRCInterface::buildEnvShapeList()
{
  std::vector<DRCShape> env_shape_list;
  Monitor monitor;
  DRCLOG.info(Loc::current(), "Starting...");

  auto* idb_design = dmInst->get_idb_def_service()->get_design();
  std::vector<idb::IdbInstance*>& idb_instance_list = idb_design->get_instance_list()->get_instance_list();
  std::vector<idb::IdbNet*>& idb_net_list = idb_design->get_net_list()->get_net_list();
  std::vector<idb::IdbSpecialNet*>& idb_special_net_list = idb_design->get_special_net_list()->get_net_list();
  std::vector<idb::IdbPin*>& idb_io_pin_list = idb_design->get_io_pin_list()->get_pin_list();
  std::map<idb::IdbSpecialNet*, int32_t> special_net_idx_map;
  int32_t regular_net_num = static_cast<int32_t>(idb_net_list.size());
  for (size_t i = 0; i < idb_special_net_list.size(); ++i) {
    special_net_idx_map[idb_special_net_list[i]] = regular_net_num + static_cast<int32_t>(i);
  }
  auto get_pin_net_idx = [&](idb::IdbPin* idb_pin) {
    if (idb_pin == nullptr) {
      return -1;
    }
    idb::IdbSpecialNet* special_net = idb_pin->is_io_pin() ? idb_pin->get_special_net()
                                                            : idb_design->findSpecialNetForInstancePin(idb_pin);
    auto special_net_it = special_net_idx_map.find(special_net);
    if (special_net_it != special_net_idx_map.end()) {
      return special_net_it->second;
    }

    if (!isSkipping(idb_pin->get_net())) {
      return static_cast<int32_t>(idb_pin->get_net()->get_id());
    }
    return -1;
  };
  auto should_skip_instance_shape
      = [](idb::IdbInstance* idb_instance) { return idb_instance->is_unplaced() || idb_instance->get_status() == idb::IdbPlacementStatus::kNone; };

  size_t total_env_shape_num = 0;
  {
    // instance
    for (idb::IdbInstance* idb_instance : idb_instance_list) {
      if (should_skip_instance_shape(idb_instance)) {
        continue;
      }
      // instance obs
      idb_instance->visit_obs_shapes([&](const auto& obs) { total_env_shape_num += obs.shape->get_rect_list().size(); });
      // instance pin without net
      for (idb::IdbPin* idb_pin : idb_instance->get_pin_list()->get_pin_list()) {
        idb_pin->visit_port_shapes([&](const auto& port) { total_env_shape_num += port.shape->get_rect_list().size(); });
        for (idb::IdbVia* idb_via : idb_pin->get_via_list()) {
          total_env_shape_num += 2;
          total_env_shape_num += idb_via->get_instance()->get_cut_layer_shape()->get_rect_list_num();
        }
      }
    }

    // io pin without net
    for (idb::IdbPin* idb_io_pin : idb_io_pin_list) {
      for (idb::IdbLayerShape* port_box : idb_io_pin->get_port_box_list()) {
        total_env_shape_num += port_box->get_rect_list().size();
      }
    }
  }
  env_shape_list.reserve(total_env_shape_num);
  {
    // instance
    for (idb::IdbInstance* idb_instance : idb_instance_list) {
      if (should_skip_instance_shape(idb_instance)) {
        continue;
      }
      // Cell shapes are placed one by one, so the design does not keep a copy for every instance.
      // instance obs
      idb_instance->visit_obs_shapes([&](const auto& obs) {
        idb::IdbLayer* layer = obs.shape->get_layer();
        if (layer == nullptr) {
          return;
        }
        for (idb::IdbRect* source : obs.shape->get_rect_list()) {
          idb::IdbRect rect = obs.transform(source);
          const LayerRect layer_rect(rect.get_low_x(), rect.get_low_y(), rect.get_high_x(), rect.get_high_y(), layer->get_id());
          DRCShape& drc_shape = env_shape_list.emplace_back(-1, layer_rect, layer->is_routing());
          drc_shape.set_source_type(ids::Shape::SourceType::kInstanceObs);
        }
      });
      // instance pin without net
      for (idb::IdbPin* idb_pin : idb_instance->get_pin_list()->get_pin_list()) {
        int32_t net_idx = get_pin_net_idx(idb_pin);
        idb_pin->visit_port_shapes([&](const auto& port) {
          idb::IdbLayer* layer = port.shape->get_layer();
          for (idb::IdbRect* source : port.shape->get_rect_list()) {
            idb::IdbRect rect = port.transform(source);
            const LayerRect layer_rect(rect.get_low_x(), rect.get_low_y(), rect.get_high_x(), rect.get_high_y(), layer->get_id());
            DRCShape& drc_shape = env_shape_list.emplace_back(net_idx, layer_rect, layer->is_routing());
            drc_shape.set_source_type(ids::Shape::SourceType::kInstancePin);
          }
        });
        for (idb::IdbVia* idb_via : idb_pin->get_via_list()) {
          appendPinViaShapeList(env_shape_list, idb_via, net_idx);
        }
      }
    }

    // io pin without net
    for (idb::IdbPin* idb_io_pin : idb_io_pin_list) {
      int32_t net_idx = get_pin_net_idx(idb_io_pin);
      for (idb::IdbLayerShape* port_box : idb_io_pin->get_port_box_list()) {
        for (idb::IdbRect* rect : port_box->get_rect_list()) {
          DRCShape drc_shape(net_idx,
                             LayerRect(rect->get_low_x(), rect->get_low_y(), rect->get_high_x(), rect->get_high_y(),
                                       port_box->get_layer()->get_id()),
                             port_box->get_layer()->is_routing());
          drc_shape.set_source_type(ids::Shape::SourceType::kIOPin);
          env_shape_list.push_back(std::move(drc_shape));
        }
      }
    }
  }
  DRCLOG.info(Loc::current(), "Completed", monitor.getStatsInfo());
  return env_shape_list;
}

bool DRCInterface::isSkipping(idb::IdbNet* idb_net)
{
  if (idb_net == nullptr) {
    return true;
  }
  bool has_io_pin = false;
  if (idb_net->has_io_pins() && idb_net->get_io_pins()->get_pin_num() == 1) {
    has_io_pin = true;
  }
  bool has_io_cell = false;
  std::vector<idb::IdbInstance*>& instance_list = idb_net->get_instance_list()->get_instance_list();
  if (instance_list.size() == 1 && instance_list.front()->get_cell_master()->is_pad()) {
    has_io_cell = true;
  }
  if (has_io_pin && has_io_cell) {
    return true;
  }

  int32_t pin_num = 0;
  for (idb::IdbPin* idb_pin : idb_net->get_instance_pin_list()->get_pin_list()) {
    if (idb_pin->get_term()->get_port_number() <= 0) {
      continue;
    }
    pin_num++;
  }
  for (idb::IdbPin* idb_pin : idb_net->get_io_pins()->get_pin_list()) {
    if (idb_pin->get_term()->get_port_number() <= 0) {
      continue;
    }
    pin_num++;
  }
  if (pin_num <= 1) {
    return true;
  }
  return false;
}

std::vector<DRCShape> DRCInterface::buildResultShapeList()
{
  std::vector<DRCShape> result_shape_list;
  Monitor monitor;
  DRCLOG.info(Loc::current(), "Starting...");

  std::vector<idb::IdbNet*>& idb_net_list = dmInst->get_idb_def_service()->get_design()->get_net_list()->get_net_list();
  std::vector<idb::IdbSpecialNet*>& idb_special_net_list = dmInst->get_idb_def_service()->get_design()->get_special_net_list()->get_net_list();

  size_t estimated_shapes = 0;
  for (auto* net : idb_net_list) {
    estimated_shapes += net->get_segment_num() + 2 * net->get_via_num();
  }
  result_shape_list.reserve(estimated_shapes);

  std::map<int32_t, idb::IdbLayer*> routing_layers;
  for (auto* layer : dmInst->get_idb_layout()->get_layers()->get_routing_layers()) {
    routing_layers[layer->get_id()] = layer;
  }
  using Source = ids::Shape::SourceType;
  auto append_metal = [&](int32_t net_id, idb::IdbLayer* layer, const idb::IdbRect& rect, Source source) {
    if (layer != nullptr) {
      auto& shape = result_shape_list.emplace_back(
          net_id, LayerRect(rect.get_low_x(), rect.get_low_y(), rect.get_high_x(), rect.get_high_y(), layer->get_id()), true);
      shape.set_source_type(source);
    }
  };
  auto append_special = [&](idb::IdbSpecialWireSegment* segment, int32_t net_id, Source source) {
    for (const auto& rect : segment->get_metal_rects()) {
      append_metal(net_id, segment->get_layer(), rect, source);
    }
    for (auto* via : segment->get_via_list()) {
      appendWireViaShapeList(result_shape_list, via, net_id, source);
    }
  };

  for (auto* net : idb_net_list) {
    const auto net_id = static_cast<int32_t>(net->get_id());
    net->for_each_segment([&](auto* segment) {
      if constexpr (std::is_same_v<decltype(segment), idb::IdbSpecialWireSegment*>) {
        // kSpecialWire changes the OBS short rule and is reserved for independent PG nets.
        append_special(segment, net_id, Source::kRegularWire);
      } else {
        const auto begin = result_shape_list.size();
        auto* layer = segment->get_layer();
        if (dynamic_cast<idb::IdbLayerRouting*>(layer)) {
          segment->for_each_wire_rect([&](size_t, const idb::IdbRect& rect) { append_metal(net_id, layer, rect, Source::kRegularWire); });
        }
        for (auto* via : segment->get_via_list()) {
          appendWireViaShapeList(result_shape_list, via, net_id, Source::kRegularWire);
        }
        if (segment->is_rect() && segment->get_delta_rect()) {
          append_metal(net_id, layer, segment->get_segment_rect(), Source::kPatch);
        }
        if (const auto* rule = segment->get_effective_rule()) {
          // Via enclosures can be on a different layer from the path.
          for (auto i = begin; i < result_shape_list.size(); ++i) {
            auto& shape = result_shape_list[i];
            if (!shape.get_is_routing()) {
              continue;
            }
            auto* metal = layer;
            if (!layer || layer->get_id() != shape.get_layer_idx()) {
              auto it = routing_layers.find(shape.get_layer_idx());
              metal = it == routing_layers.end() ? nullptr : it->second;
            }
            if (metal) {
              if (const auto* entry = rule->find_layer(metal->get_name())) {
                shape.set_ndr_spacing(entry->spacing.value_or(0), rule->hard_spacing);
              }
            }
          }
        }
      }
    });
  }
  for (size_t i = 0; i < idb_special_net_list.size(); ++i) {
    const auto net_id = static_cast<int32_t>(idb_net_list.size() + i);
    for (auto* wire : idb_special_net_list[i]->get_wire_list()->get_wire_list()) {
      for (auto* segment : wire->segments()) {
        append_special(segment, net_id, Source::kSpecialWire);
      }
    }
  }
  DRCLOG.info(Loc::current(), "Completed", monitor.getStatsInfo());
  return result_shape_list;
}

std::vector<Violation> DRCInterface::getDefBlockageViolationList(const std::vector<DRCShape>& drc_result_shape_list,
                                                                 const std::vector<DRCShape>& drc_env_shape_list,
                                                                 const std::set<ViolationType>& drc_check_type_set,
                                                                 const std::vector<DRCShape>& drc_check_region_list)
{
  const auto& layer_entries = DRCDM.getDefBlockageLayerEntries();
  const auto& layer_rtrees = DRCDM.getDefBlockageLayerIndexes();
  if (layer_entries.empty() || layer_rtrees.empty() || drc_result_shape_list.empty()) {
    return {};
  }

  const bool check_metal_short = drc_check_type_set.empty() || drc_check_type_set.contains(ViolationType::kMetalShort);
  const bool check_prl_spacing = drc_check_type_set.empty() || drc_check_type_set.contains(ViolationType::kParallelRunLengthSpacing);
  const bool check_cut_short = drc_check_type_set.empty() || drc_check_type_set.contains(ViolationType::kCutShort);
  const bool check_cut_spacing = drc_check_type_set.empty() || drc_check_type_set.contains(ViolationType::kSameLayerCutSpacing);
  if (!check_metal_short && !check_prl_spacing && !check_cut_short && !check_cut_spacing) {
    return {};
  }

  auto* def_service = dmInst->get_idb_def_service();
  auto* idb_design = def_service != nullptr ? def_service->get_design() : nullptr;
  const int32_t regular_net_num
      = idb_design != nullptr && idb_design->get_net_list() != nullptr
            ? static_cast<int32_t>(idb_design->get_net_list()->get_net_list().size())
            : INT32_MAX;
  auto is_pg_net = [&](const DRCShape& shape) {
    const int32_t net_idx = shape.get_net_idx();
    if (net_idx < 0) {
      return false;
    }
    if (idb_design == nullptr || idb_design->get_net_list() == nullptr) {
      return shape.get_is_special_net();
    }
    const auto& idb_net_list = idb_design->get_net_list()->get_net_list();
    if (net_idx >= regular_net_num) {
      if (idb_design->get_special_net_list() != nullptr) {
        const auto& idb_special_net_list = idb_design->get_special_net_list()->get_net_list();
        const size_t special_idx = static_cast<size_t>(net_idx - regular_net_num);
        if (special_idx < idb_special_net_list.size()) {
          const auto connect_type = idb_special_net_list[special_idx]->get_connect_type();
          return connect_type == idb::IdbConnectType::kPower || connect_type == idb::IdbConnectType::kGround
                 || connect_type == idb::IdbConnectType::kNone;
        }
      }
      return shape.get_is_special_net();
    }
    return idb_net_list[net_idx]->is_pdn();
  };

  auto cut_report_layer_idx = [](int32_t cut_layer_idx) {
    const std::vector<int32_t>& adj_layers = DRCDM.getAdjacentRoutingLayerIdxList(cut_layer_idx);
    if (adj_layers.empty()) {
      return cut_layer_idx;
    }
    return *std::min_element(adj_layers.begin(), adj_layers.end());
  };

  auto in_check_regions = [&](bool is_routing, int32_t layer_idx, const PlanarRect& rect) {
    if (drc_check_region_list.empty()) {
      return true;
    }
    if (is_routing) {
      for (const DRCShape& region : drc_check_region_list) {
        if ((!region.get_is_routing() || region.get_layer_idx() == layer_idx) && DRCUTIL.isClosedOverlap(rect, region.get_rect())) {
          return true;
        }
      }
      return false;
    }
    const std::vector<int32_t>& adj_routing = DRCDM.getAdjacentRoutingLayerIdxList(layer_idx);
    for (const DRCShape& region : drc_check_region_list) {
      if (!DRCUTIL.isClosedOverlap(rect, region.get_rect())) {
        continue;
      }
      if (!region.get_is_routing()) {
        if (region.get_layer_idx() == layer_idx) {
          return true;
        }
      } else if (std::ranges::find(adj_routing, region.get_layer_idx()) != adj_routing.end()) {
        return true;
      }
    }
    return false;
  };

  auto& routing_layer_list = DRCDM.getDatabase().get_routing_layer_list();
  auto compute_required_spacing = [&](const DataManager::DefBlockageEntry& entry, const PlanarRect& shape_rect) -> int32_t {
    if (entry.min_spacing > 0) {
      return entry.min_spacing;
    }
    if (entry.effective_width > 0 && entry.is_routing && entry.layer_idx >= 0
        && static_cast<size_t>(entry.layer_idx) < routing_layer_list.size()) {
      auto& prl_rule = routing_layer_list[static_cast<size_t>(entry.layer_idx)].get_parallel_run_length_spacing_rule();
      const int32_t max_w = std::max(shape_rect.getWidth(), entry.effective_width);
      int32_t req = 0;
      if (prl_rule.has_spacing_table) {
        const int32_t prl = DRCUTIL.getParallelLength(shape_rect, entry.rect);
        req = std::max(req, prl_rule.getSpacing(max_w, prl));
      }
      if (prl_rule.has_spacing_list) {
        req = std::max(req, prl_rule.getSpacingWithWidth(max_w));
      }
      return req;
    }
    return 0;
  };

  std::map<std::pair<int32_t, int32_t>, std::vector<PlanarRect>> metal_short_overlaps;
  std::map<std::pair<int32_t, int32_t>, std::vector<PlanarRect>> cut_short_overlaps;
  std::vector<Violation> violation_list;
  std::vector<DataManager::DefBlockageRTreeValue> hits;

  for (const DRCShape& shape : drc_result_shape_list) {
    const int32_t net_idx = shape.get_net_idx();
    if (net_idx < 0) {
      continue;
    }
    const bool is_routing = shape.get_is_routing();
    if (is_routing ? (!check_metal_short && !check_prl_spacing) : (!check_cut_short && !check_cut_spacing)) {
      continue;
    }
    const auto key = std::make_pair(is_routing, shape.get_layer_idx());
    const auto rtree_it = layer_rtrees.find(key);
    if (rtree_it == layer_rtrees.end()) {
      continue;
    }
    const PlanarRect shape_rect = shape.get_rect();
    if (!drc_check_region_list.empty() && !in_check_regions(is_routing, shape.get_layer_idx(), DRCUTIL.getEnlargedRect(shape_rect, DRCDM.getOnlyPitch()))) {
      continue;
    }
    const bool shape_is_pg = is_pg_net(shape);
    const auto& entries = layer_entries.at(key);
    const auto query_box = DataManager::getMacroObsIndexBox(shape_rect);
    hits.clear();
    rtree_it->second.query(bgi::intersects(query_box), std::back_inserter(hits));
    for (const auto& [box, entry_idx] : hits) {
      (void) box;
      const DataManager::DefBlockageEntry& entry = entries[entry_idx];
      if (entry.is_except_pgnet && shape_is_pg) {
        continue;
      }
      if (DRCUTIL.isClosedOverlap(shape_rect, entry.rect)) {
        if (shape.get_is_special_net() && !DRCUTIL.isOpenOverlap(shape_rect, entry.rect)) {
          continue;
        }
        const PlanarRect overlap = DRCUTIL.getOverlap(shape_rect, entry.rect);
        if (!in_check_regions(is_routing, shape.get_layer_idx(), overlap)) {
          continue;
        }
        if (is_routing) {
          if (check_metal_short) {
            metal_short_overlaps[{shape.get_layer_idx(), net_idx}].push_back(overlap);
          }
        } else if (check_cut_short) {
          cut_short_overlaps[{shape.get_layer_idx(), net_idx}].push_back(overlap);
        }
      } else if (is_routing ? check_prl_spacing : check_cut_spacing) {
        const int32_t req_spacing = compute_required_spacing(entry, shape_rect);
        if (req_spacing > 0 && DRCUTIL.getEuclideanDistance(entry.rect, shape_rect) < req_spacing) {
          const PlanarRect spacing_rect = DRCUTIL.getSpacingRect(entry.rect, shape_rect);
          if (!in_check_regions(is_routing, shape.get_layer_idx(), spacing_rect)) {
            continue;
          }
          Violation violation;
          violation.set_violation_type(is_routing ? ViolationType::kParallelRunLengthSpacing : ViolationType::kSameLayerCutSpacing);
          violation.set_is_routing(true);
          violation.set_violation_net_set({net_idx, -1});
          violation.set_layer_idx(is_routing ? shape.get_layer_idx() : cut_report_layer_idx(shape.get_layer_idx()));
          violation.set_rect(spacing_rect);
          violation.set_required_size(req_spacing);
          violation_list.push_back(std::move(violation));
        }
      }
    }
  }

  auto emit_exempted_shorts = [&](const std::map<std::pair<int32_t, int32_t>, std::vector<PlanarRect>>& short_overlaps, bool is_routing,
                                  ViolationType vtype) {
    if (short_overlaps.empty()) {
      return;
    }
    std::map<std::pair<int32_t, int32_t>, std::vector<PlanarRect>> fixed_env_by_layer_net;
    for (const DRCShape& env_shape : drc_env_shape_list) {
      if (env_shape.get_is_routing() != is_routing || env_shape.get_net_idx() < 0) {
        continue;
      }
      const auto key = std::make_pair(env_shape.get_layer_idx(), env_shape.get_net_idx());
      if (short_overlaps.contains(key)) {
        fixed_env_by_layer_net[key].push_back(env_shape.get_rect());
      }
    }

    for (const auto& [layer_net, overlaps] : short_overlaps) {
      const auto [layer_idx, net_idx] = layer_net;
      GTLPolySetInt overlap_polyset;
      std::vector<PlanarRect> zero_area_overlaps;
      for (const PlanarRect& overlap : overlaps) {
        if (overlap.getArea() == 0) {
          zero_area_overlaps.push_back(overlap);
        } else {
          overlap_polyset += DRCUTIL.convertToGTLRectInt(overlap);
        }
      }
      const auto fixed_it = fixed_env_by_layer_net.find(layer_net);
      if (fixed_it != fixed_env_by_layer_net.end()) {
        const auto& blk_entries = layer_entries.at({is_routing, layer_idx});
        const auto& blk_rtree = layer_rtrees.at({is_routing, layer_idx});
        GTLPolySetInt fixed_overlap_polyset;
        std::vector<PlanarRect> fixed_zero_area;
        for (const PlanarRect& fixed_rect : fixed_it->second) {
          hits.clear();
          blk_rtree.query(bgi::intersects(DataManager::getMacroObsIndexBox(fixed_rect)), std::back_inserter(hits));
          for (const auto& [box, entry_idx] : hits) {
            (void) box;
            const DataManager::DefBlockageEntry& entry = blk_entries[entry_idx];
            if (!DRCUTIL.isClosedOverlap(fixed_rect, entry.rect)) {
              continue;
            }
            const PlanarRect fixed_overlap = DRCUTIL.getOverlap(fixed_rect, entry.rect);
            if (fixed_overlap.getArea() == 0) {
              fixed_zero_area.push_back(fixed_overlap);
            } else {
              fixed_overlap_polyset += DRCUTIL.convertToGTLRectInt(fixed_overlap);
            }
          }
        }
        if (!gtl::empty(fixed_overlap_polyset)) {
          overlap_polyset -= fixed_overlap_polyset;
        }
        std::vector<GTLRectInt> fixed_rects;
        gtl::get_max_rectangles(fixed_rects, fixed_overlap_polyset);
        std::erase_if(zero_area_overlaps, [&](const PlanarRect& zr) {
          for (const GTLRectInt& fr : fixed_rects) {
            if (DRCUTIL.isInside(DRCUTIL.convertToPlanarRect(fr), zr)) {
              return true;
            }
          }
          for (const PlanarRect& fz : fixed_zero_area) {
            if (DRCUTIL.isInside(fz, zr)) {
              return true;
            }
          }
          return false;
        });
      }
      std::vector<GTLRectInt> merged_rects;
      gtl::get_max_rectangles(merged_rects, overlap_polyset);
      std::vector<PlanarRect> final_rects;
      final_rects.reserve(merged_rects.size() + zero_area_overlaps.size());
      for (const GTLRectInt& mr : merged_rects) {
        final_rects.push_back(DRCUTIL.convertToPlanarRect(mr));
      }
      for (const PlanarRect& zr : zero_area_overlaps) {
        bool covered = false;
        for (const PlanarRect& kept : final_rects) {
          if (DRCUTIL.isInside(kept, zr)) {
            covered = true;
            break;
          }
        }
        if (!covered) {
          final_rects.push_back(zr);
        }
      }
      const int32_t report_layer_idx = is_routing ? layer_idx : cut_report_layer_idx(layer_idx);
      for (const PlanarRect& rect : final_rects) {
        if (!in_check_regions(is_routing, layer_idx, rect)) {
          continue;
        }
        Violation violation;
        violation.set_violation_type(vtype);
        violation.set_is_routing(true);
        violation.set_violation_net_set({net_idx, -1});
        violation.set_layer_idx(report_layer_idx);
        violation.set_rect(rect);
        violation.set_required_size(0);
        violation_list.push_back(std::move(violation));
      }
    }
  };

  emit_exempted_shorts(metal_short_overlaps, true, ViolationType::kMetalShort);
  emit_exempted_shorts(cut_short_overlaps, false, ViolationType::kCutShort);

  std::sort(violation_list.begin(), violation_list.end(), CmpViolation());
  violation_list.erase(std::unique(violation_list.begin(), violation_list.end()), violation_list.end());
  return violation_list;
}



void DRCInterface::printSummary(std::map<std::string, std::vector<ids::Violation>>& type_violation_map)
{
  int32_t total_violation_num = 0;
  for (auto& [type, violation_list] : type_violation_map) {
    total_violation_num += static_cast<int32_t>(violation_list.size());
  }
  fort::char_table type_violation_map_table;
  {
    type_violation_map_table.set_cell_text_align(fort::text_align::right);
    type_violation_map_table << fort::header << "violation_type"
                             << "violation_num" << "prop" << fort::endr;
    for (auto& [type, violation_list] : type_violation_map) {
      type_violation_map_table << type << violation_list.size() << DRCUTIL.getPercentage(violation_list.size(), total_violation_num) << fort::endr;
    }
    type_violation_map_table << fort::header << "Total" << total_violation_num << DRCUTIL.getPercentage(total_violation_num, total_violation_num) << fort::endr;
  }
  DRCUTIL.printTableList({type_violation_map_table});
}

namespace {

std::string getNetName(int32_t net_idx, const std::vector<idb::IdbNet*>& net_list,
                       const std::vector<idb::IdbSpecialNet*>& special_net_list, const std::string& fallback_name);

}  // namespace

void DRCInterface::outputViolationJson(std::map<std::string, std::vector<ids::Violation>>& type_violation_map)
{
  std::vector<RoutingLayer>& routing_layer_list = DRCDM.getDatabase().get_routing_layer_list();
  std::string& temp_directory_path = DRCDM.getConfig().temp_directory_path;

  std::vector<idb::IdbNet*>& idb_net_list = dmInst->get_idb_def_service()->get_design()->get_net_list()->get_net_list();
  std::vector<idb::IdbSpecialNet*>& idb_special_net_list = dmInst->get_idb_def_service()->get_design()->get_special_net_list()->get_net_list();
  std::string violation_json_file_path = DRCUTIL.getString(temp_directory_path, "violation_map.json");
  std::ofstream* violation_json_file = DRCUTIL.getOutputFileStream(violation_json_file_path);
  *violation_json_file << '[';
  nlohmann::json sample_violation;
  size_t total_violations = 0;
  std::map<std::string, std::map<std::string, int64_t>> distribution_counts;
  for (auto& [type, violation_list] : type_violation_map) {
    for (ids::Violation& violation : violation_list) {
      nlohmann::json violation_json;
      violation_json["type"] = violation.violation_type;
      if (violation.soft_spacing) {
        violation_json["soft_spacing"] = true;
      }
      violation_json["required_size"] = violation.required_size;
      violation_json["is_routing"] = violation.is_routing;
      violation_json["original_layer"] = violation.is_routing ? routing_layer_list.at(violation.layer_idx).get_layer_name()
                                                              : DRCDM.getDatabase().get_cut_layer_list().at(violation.layer_idx).get_layer_name();

      int32_t layer_idx = violation.layer_idx;
      if (!violation.is_routing) {
        const std::vector<int32_t>& routing_layer_idx_list = DRCDM.getAdjacentRoutingLayerIdxList(layer_idx);
        layer_idx = *std::min_element(routing_layer_idx_list.begin(), routing_layer_idx_list.end());
      }
      const std::string& mapped_layer = routing_layer_list[layer_idx].get_layer_name();
      violation_json["shape"] = {violation.ll_x, violation.ll_y, violation.ur_x, violation.ur_y, mapped_layer};
      for (int32_t net_idx : violation.violation_net_set) {
        violation_json["net"].push_back(getNetName(net_idx, idb_net_list, idb_special_net_list, "obs"));
      }
      if (total_violations == 0) {
        sample_violation = {{"rule", violation.violation_type},
                            {"layer", mapped_layer},
                            {"x", (int64_t{violation.ll_x} + violation.ur_x) / 2},
                            {"y", (int64_t{violation.ll_y} + violation.ur_y) / 2}};
      } else {
        *violation_json_file << ',';
      }
      *violation_json_file << violation_json;
      ++total_violations;
      ++distribution_counts[violation.violation_type][mapped_layer];
    }
  }
  *violation_json_file << ']';
  DRCUTIL.closeFileStream(violation_json_file);

  // Also emit an O(rules * layers) summary so ECC can publish drc.step.json without parsing violation_map.json.
  nlohmann::json distribution = nlohmann::json::object();
  for (const auto& [type_name, layers] : distribution_counts) {
    nlohmann::json layer_obj = nlohmann::json::object();
    for (const auto& [layer_name, count] : layers) {
      layer_obj[layer_name] = {{"number", count}};
    }
    distribution[type_name] = {{"layers", std::move(layer_obj)}};
  }
  std::string summary_file_path = DRCUTIL.getString(temp_directory_path, "drc_summary.json");
  std::ofstream* summary_file = DRCUTIL.getOutputFileStream(summary_file_path);
  nlohmann::json summary = {{"drc", {{"number", total_violations}, {"distribution", std::move(distribution)}}}};
  if (total_violations > 0)
    summary["drc"]["sample_violation"] = std::move(sample_violation);
  *summary_file << summary.dump() << '\n';
  DRCUTIL.closeFileStream(summary_file);
}

void DRCInterface::outputViolationFile(std::map<std::string, std::vector<ids::Violation>>& type_violation_map)
{
  const char* export_text = std::getenv("ECC_DRC_EXPORT_TEXT");
  if (export_text == nullptr || (std::strcmp(export_text, "1") != 0 && std::strcmp(export_text, "true") != 0 && std::strcmp(export_text, "TRUE") != 0)) {
    return;
  }
  Monitor monitor;
  DRCLOG.info(Loc::current(), "Starting...");

  std::vector<RoutingLayer>& routing_layer_list = DRCDM.getDatabase().get_routing_layer_list();
  std::vector<CutLayer>& cut_layer_list = DRCDM.getDatabase().get_cut_layer_list();
  std::string& temp_directory_path = DRCDM.getConfig().temp_directory_path;

  std::vector<idb::IdbNet*>& idb_net_list = dmInst->get_idb_def_service()->get_design()->get_net_list()->get_net_list();
  std::vector<idb::IdbSpecialNet*>& idb_special_net_list = dmInst->get_idb_def_service()->get_design()->get_special_net_list()->get_net_list();
  for (auto& [type, violation_list] : type_violation_map) {
    std::ofstream* violation_file = DRCUTIL.getOutputFileStream(DRCUTIL.getString(temp_directory_path, type, ".txt"));
    for (ids::Violation& violation : violation_list) {
      DRCUTIL.pushStream(violation_file, violation.ll_x, " ", violation.ll_y, " ", violation.ur_x, " ", violation.ur_y, " ");
      if (violation.is_routing) {
        DRCUTIL.pushStream(violation_file, routing_layer_list[violation.layer_idx].get_layer_name(), " ");
      } else {
        DRCUTIL.pushStream(violation_file, cut_layer_list[violation.layer_idx].get_layer_name(), " ");
      }
      DRCUTIL.pushStream(violation_file, violation.is_routing ? "true" : "false", " ");

      DRCUTIL.pushStream(violation_file, "{ ");
      for (int32_t net_idx : violation.violation_net_set) {
        DRCUTIL.pushStream(violation_file, getNetName(net_idx, idb_net_list, idb_special_net_list, "-1"), " ");
      }
      DRCUTIL.pushStream(violation_file, "}", " ");

      DRCUTIL.pushStream(violation_file, violation.required_size, " ");
      DRCUTIL.pushStream(violation_file, "\n");
    }
    DRCUTIL.closeFileStream(violation_file);
  }

  DRCLOG.info(Loc::current(), "Completed", monitor.getStatsInfo());
}

void DRCInterface::outputTofeature(std::map<std::string, std::vector<ids::Violation>>& type_violation_map)
{
  std::vector<RoutingLayer>& routing_layer_list = DRCDM.getDatabase().get_routing_layer_list();
  featureInst->get_type_layer_violation_map().clear();
  for (auto& [type, violation_list] : type_violation_map) {
    for (ids::Violation& violation : violation_list) {
      int32_t layer_idx = violation.layer_idx;
      if (!violation.is_routing) {
        const auto& adjacent_layers = DRCDM.getAdjacentRoutingLayerIdxList(layer_idx);
        layer_idx = *std::min_element(adjacent_layers.begin(), adjacent_layers.end());
      }
      const std::string& layer_name = routing_layer_list[layer_idx].get_layer_name();
      featureInst->get_type_layer_violation_map()[type][layer_name].push_back(violation);
    }
  }
}

DRCShape DRCInterface::convertToDRCShape(const ids::Shape& ids_shape)
{
  DRCShape drc_shape;
  drc_shape.set_net_idx(ids_shape.net_idx);
  drc_shape.set_ll(ids_shape.ll_x, ids_shape.ll_y);
  drc_shape.set_ur(ids_shape.ur_x, ids_shape.ur_y);
  drc_shape.set_layer_idx(ids_shape.layer_idx);
  drc_shape.set_is_routing(ids_shape.is_routing);
  drc_shape.set_source_type(ids_shape.source_type);
  drc_shape.set_ndr_spacing(ids_shape.ndr_spacing, ids_shape.hard_spacing);
  return drc_shape;
}

namespace {

std::string getNetName(int32_t net_idx, const std::vector<idb::IdbNet*>& net_list,
                       const std::vector<idb::IdbSpecialNet*>& special_net_list, const std::string& fallback_name)
{
  if (0 <= net_idx && net_idx < static_cast<int32_t>(net_list.size())) {
    return net_list[net_idx]->get_net_name();
  }
  int32_t special_net_idx = net_idx - static_cast<int32_t>(net_list.size());
  if (0 <= special_net_idx && special_net_idx < static_cast<int32_t>(special_net_list.size())) {
    return special_net_list[special_net_idx]->get_net_name();
  }
  return fallback_name;
}

void appendLayerShapeRects(std::vector<DRCShape>& shape_list, idb::IdbLayerShape* layer_shape, int32_t net_idx, int32_t offset_x,
                           int32_t offset_y, bool is_routing, ids::Shape::SourceType source_type)
{
  for (idb::IdbRect* rect : layer_shape->get_rect_list()) {
    DRCShape& drc_shape = shape_list.emplace_back(
        net_idx,
        LayerRect(rect->get_low_x() + offset_x, rect->get_low_y() + offset_y, rect->get_high_x() + offset_x,
                  rect->get_high_y() + offset_y, layer_shape->get_layer()->get_id()),
        is_routing);
    drc_shape.set_source_type(source_type);
  }
}

void appendLayerShapeBoundingBox(std::vector<DRCShape>& shape_list, idb::IdbLayerShape* layer_shape, int32_t net_idx, int32_t offset_x,
                                 int32_t offset_y, ids::Shape::SourceType source_type)
{
  idb::IdbRect rect = layer_shape->get_bounding_box();
  DRCShape& drc_shape = shape_list.emplace_back(
      net_idx,
      LayerRect(rect.get_low_x() + offset_x, rect.get_low_y() + offset_y, rect.get_high_x() + offset_x, rect.get_high_y() + offset_y,
                layer_shape->get_layer()->get_id()),
      true);
  drc_shape.set_source_type(source_type);
}

void appendPinViaShapeList(std::vector<DRCShape>& shape_list, idb::IdbVia* idb_via, int32_t net_idx)
{
  idb::IdbViaMaster* via_master = idb_via->get_instance();
  idb::IdbCoordinate<int32_t>* offset = idb_via->get_coordinate();
  appendLayerShapeBoundingBox(shape_list, via_master->get_top_layer_shape(), net_idx, offset->get_x(), offset->get_y(),
                              ids::Shape::SourceType::kInstancePin);
  appendLayerShapeBoundingBox(shape_list, via_master->get_bottom_layer_shape(), net_idx, offset->get_x(), offset->get_y(),
                              ids::Shape::SourceType::kInstancePin);
  appendLayerShapeRects(shape_list, via_master->get_cut_layer_shape(), net_idx, offset->get_x(), offset->get_y(), false,
                        ids::Shape::SourceType::kInstancePin);
}

void appendWireViaShapeList(std::vector<DRCShape>& shape_list, idb::IdbVia* idb_via, int32_t net_idx,
                            ids::Shape::SourceType source_type)
{
  if (idb_via == nullptr) {
    return;
  }
  auto top = idb_via->get_top_layer_shape();
  auto bottom = idb_via->get_bottom_layer_shape();
  auto cut = idb_via->get_cut_layer_shape();
  appendLayerShapeRects(shape_list, &top, net_idx, 0, 0, true, source_type);
  appendLayerShapeRects(shape_list, &bottom, net_idx, 0, 0, true, source_type);
  appendLayerShapeRects(shape_list, &cut, net_idx, 0, 0, false, source_type);
}

}  // namespace

#endif

#endif

// private

DRCInterface* DRCInterface::_drc_interface_instance = nullptr;

}  // namespace idrc

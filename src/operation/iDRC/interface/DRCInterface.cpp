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
#include "ReplayCapture.h"

#include <algorithm>
#include <array>
#include <type_traits>
#include <cstdint>
#include <map>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include <cstdlib>
#include <cstring>

#include "DataManager.hpp"
#include "GDSPlotter.hpp"
#include "Monitor.hpp"
#include "RuleValidator.hpp"
#include "Utility.hpp"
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
  if (!_design_source) {
    throw std::logic_error("iDRC requires an EccDB design source");
  }
  _design_source->beginRun();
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
  input(config_map);
  GDSPlotter::initInst();
  DRCGP.init();
  RuleValidator::initInst();
  _drc_initialized = true;

  DRCLOG.info(Loc::current(), "Completed", monitor.getStatsInfo());
}

void DRCInterface::runDRC()
{
  bool origin_quiet = DRCLOG.isQuiet();
  DRCLOG.disableQuiet();

  std::map<std::string, std::vector<ids::Violation>> type_violation_map;
  ecc::replay::analysisPhase("drc_shapes_started", "run DRC");
  std::set<size_t> obs_shape_idx_set;
  std::vector<ExceptPgNetBlockage> except_pgnet;
  auto env_shapes = _design_source->environmentShapes(&obs_shape_idx_set, &except_pgnet);
  auto result_shapes = _design_source->resultShapes();
  ecc::replay::analysisPhase("drc_shapes_completed", "run DRC");
  std::vector<DRCShape> drc_env_shapes;
  drc_env_shapes.reserve(env_shapes.size());
  for (size_t i = 0; i < env_shapes.size(); ++i) {
    drc_env_shapes.push_back(convertToDRCShape(env_shapes[i]));
    drc_env_shapes.back().set_is_obs(obs_shape_idx_set.contains(i));
  }
  std::vector<DRCShape> drc_result_shapes;
  drc_result_shapes.reserve(result_shapes.size());
  const auto regular_net_count = _design_source->regularNetCount();
  for (const auto& shape : result_shapes) {
    drc_result_shapes.push_back(convertToDRCShape(shape));
    drc_result_shapes.back().set_is_special_net(shape.net_idx >= regular_net_count);
  }
  auto blockage_violations = getExceptPgNetBlockageViolationList(except_pgnet, drc_result_shapes, drc_env_shapes);
  for (auto& violation : getViolationList(std::move(drc_env_shapes), std::move(drc_result_shapes), {}, {})) {
    type_violation_map[violation.violation_type].push_back(std::move(violation));
  }
  for (auto& violation : blockage_violations) {
    type_violation_map[violation.violation_type].push_back(std::move(violation));
  }
  ecc::replay::analysisPhase("drc_checks_completed", "run DRC");
  printSummary(type_violation_map);
  outputViolationJson(type_violation_map);
  ecc::replay::analysisPhase("drc_report_completed", "run DRC");
  outputViolationFile(type_violation_map);

  DRCLOG.setQuiet(origin_quiet);
}

void DRCInterface::abortDRC()
{
  // An initDRC failure can happen before _drc_initialized is published.  The
  // normal finish path intentionally stays guarded, while abort must release
  // every singleton that may have been constructed by a partial init.
  RuleValidator::destroyInst();
  GDSPlotter::destroyInst();
  DataManager::destroyInst();
  _drc_initialized = false;
  if (_design_source) {
    _design_source->endRun();
  }
  Logger::destroyInst();
}

void DRCInterface::destroyDRC()
{
  if (!_drc_initialized) {
    return;
  }

  auto monitor = Monitor::create();
  DRCLOG.info(Loc::current(), "Starting...");

  RuleValidator::destroyInst();
  DRCGP.destroy();
  GDSPlotter::destroyInst();
  DataManager::destroyInst();
  _drc_initialized = false;
  if (_design_source) {
    _design_source->endRun();
  }

  DRCLOG.info(Loc::current(), "Completed", monitor ? monitor->getStatsInfo() : "");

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
  const int32_t regular_net_num = _design_source->regularNetCount();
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
                                                           const std::vector<DRCShape>& drc_check_region_list, bool allow_parallel, int max_threads)
{
  const auto& macro_obs_list = DRCDM.getDatabase().get_macro_obs_list();
  const auto& indexes = DRCDM.getMacroObsLayerIndexes();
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
  const auto collect = [&](size_t begin, size_t end, MacroLayerShapes& buckets) {
    for (size_t i = begin; i < end; ++i) {
      const DRCShape& shape = drc_result_shape_list[i];
      const auto& by_layer = layer_indexes[shape.get_is_routing()];
      const auto layer = static_cast<size_t>(shape.get_layer_idx());
      if (layer >= by_layer.size() || !by_layer[layer]) {
        continue;
      }
      const auto& index = *by_layer[layer];
      const auto query_rect = DataManager::getMacroObsIndexBox(shape.get_rect());
      for (auto it = index.qbegin(bgi::intersects(query_rect)); it != index.qend(); ++it) {
        const auto& [macro_idx, obs_layer_idx] = it->second;
        const MacroObsLayer& obs_layer = macro_obs_list[macro_idx].obs_layer_list[obs_layer_idx];
        const PlanarRect check_rect = DRCUTIL.getEnlargedRect(obs_layer.bounding_box, obs_layer.min_spacing);
        if (DRCUTIL.isClosedOverlap(check_rect, shape.get_rect())) {
          buckets[it->second].push_back(&shape);
        }
      }
    }
  };
  MacroLayerShapes shapes_by_macro_layer;
  const size_t shape_count = drc_result_shape_list.size();
  if (allow_parallel && shape_count >= 16384 && max_threads > 1) {
    const int chunks = static_cast<int>(std::min<size_t>(max_threads, shape_count / 8192));
    std::vector<MacroLayerShapes> chunk_buckets(chunks);
#pragma omp parallel for schedule(static) num_threads(chunks)
    for (int chunk = 0; chunk < chunks; ++chunk) {
      collect(shape_count * chunk / chunks, shape_count * (chunk + 1) / chunks, chunk_buckets[chunk]);
    }
    shapes_by_macro_layer = std::move(chunk_buckets.front());
    for (int chunk = 1; chunk < chunks; ++chunk) {
      for (auto& [id, shapes] : chunk_buckets[chunk]) {
        auto [entry, inserted] = shapes_by_macro_layer.try_emplace(id, std::move(shapes));
        if (!inserted) {
          entry->second.insert(entry->second.end(), shapes.begin(), shapes.end());
        }
      }
    }
  } else {
    collect(0, shape_count, shapes_by_macro_layer);
  }
  if (shapes_by_macro_layer.empty()) {
    return {};
  }

  struct MacroLayerCheck
  {
    const MacroObsLayer* obs_layer;
    const std::vector<const DRCShape*>* shapes;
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
    checks.push_back({&obs_layer, &shapes});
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

    for (auto& [net_idx, net_polyset] : net_polyset_map) {
      std::vector<GTLRectInt> max_rect_list;
      gtl::get_max_rectangles(max_rect_list, net_polyset);
      std::vector<PlanarRect> violation_rect_list;
      for (const GTLRectInt& max_rect : max_rect_list) {
        PlanarRect result_rect = DRCUTIL.convertToPlanarRect(max_rect);
        // exempt wires which are overlapped with macro pin
        if (isMacroPinOverlapped(macro_obs_layer.pin_rect_list, result_rect)) {
          continue;
        }
        for (const PlanarRect& obs_rect : macro_obs_layer.obs_rect_list) {
          if (macro_obs_layer.min_spacing <= DRCUTIL.getEuclideanDistance(obs_rect, result_rect)) {
            continue;
          }
          violation_rect_list.push_back(DRCUTIL.getSpacingRect(obs_rect, result_rect));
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
        violation.set_is_routing(true);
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

bool DRCInterface::isMacroPinOverlapped(const std::vector<PlanarRect>& pin_rect_list, const PlanarRect& rect)
{
  for (const PlanarRect& pin_rect : pin_rect_list) {
    if (DRCUTIL.isOpenOverlap(pin_rect, rect)) {
      return true;
    }
  }
  return false;
}

std::vector<ids::Violation> DRCInterface::getExceptPgNetBlockageViolationList(const std::vector<ExceptPgNetBlockage>& blockages,
                                                                              const std::vector<DRCShape>& drc_result_shape_list,
                                                                              const std::vector<DRCShape>& drc_env_shape_list)
{
  struct BlockageRectEntry
  {
    PlanarRect rect;
    int32_t min_spacing = 0;
  };
  using BlockageRTreeValue = std::pair<DataManager::MacroObsIndexBox, size_t>;
  using BlockageRTree = bgi::rtree<BlockageRTreeValue, bgi::quadratic<16>>;

  std::map<std::pair<bool, int32_t>, std::vector<BlockageRectEntry>> layer_entries;
  for (const auto& [shape, min_spacing] : blockages) {
    layer_entries[{shape.is_routing, shape.layer_idx}].push_back({PlanarRect(shape.ll_x, shape.ll_y, shape.ur_x, shape.ur_y), min_spacing});
  }
  if (layer_entries.empty()) {
    return {};
  }

  std::map<std::pair<bool, int32_t>, BlockageRTree> layer_rtrees;
  for (const auto& [key, entries] : layer_entries) {
    std::vector<BlockageRTreeValue> rtree_values;
    rtree_values.reserve(entries.size());
    for (size_t idx = 0; idx < entries.size(); ++idx) {
      const PlanarRect query_rect = entries[idx].min_spacing > 0 ? DRCUTIL.getEnlargedRect(entries[idx].rect, entries[idx].min_spacing) : entries[idx].rect;
      rtree_values.emplace_back(DataManager::getMacroObsIndexBox(query_rect), idx);
    }
    layer_rtrees.emplace(key, BlockageRTree(rtree_values));
  }

  std::map<std::pair<int32_t, int32_t>, std::vector<PlanarRect>> metal_short_overlaps;
  std::map<std::pair<int32_t, int32_t>, std::vector<PlanarRect>> cut_short_overlaps;
  std::vector<Violation> violation_list;
  std::vector<BlockageRTreeValue> hits;

  auto cut_report_layer_idx = [](int32_t cut_layer_idx) {
    const std::vector<int32_t>& adj_layers = DRCDM.getAdjacentRoutingLayerIdxList(cut_layer_idx);
    if (adj_layers.empty()) {
      return cut_layer_idx;
    }
    return *std::min_element(adj_layers.begin(), adj_layers.end());
  };

  for (const DRCShape& shape : drc_result_shape_list) {
    const int32_t net_idx = shape.get_net_idx();
    if (net_idx < 0 || _design_source->isPgNet(net_idx)) {
      continue;
    }
    const auto key = std::make_pair(shape.get_is_routing(), shape.get_layer_idx());
    const auto rtree_it = layer_rtrees.find(key);
    if (rtree_it == layer_rtrees.end()) {
      continue;
    }
    const auto& entries = layer_entries.at(key);
    const PlanarRect shape_rect = shape.get_rect();
    const auto query_box = DataManager::getMacroObsIndexBox(shape_rect);
    hits.clear();
    rtree_it->second.query(bgi::intersects(query_box), std::back_inserter(hits));
    for (const auto& [box, entry_idx] : hits) {
      (void) box;
      const BlockageRectEntry& entry = entries[entry_idx];
      if (DRCUTIL.isClosedOverlap(shape_rect, entry.rect)) {
        const PlanarRect overlap = DRCUTIL.getOverlap(shape_rect, entry.rect);
        if (shape.get_is_routing()) {
          metal_short_overlaps[{shape.get_layer_idx(), net_idx}].push_back(overlap);
        } else {
          cut_short_overlaps[{shape.get_layer_idx(), net_idx}].push_back(overlap);
        }
      } else if (entry.min_spacing > 0 && DRCUTIL.getEuclideanDistance(entry.rect, shape_rect) < entry.min_spacing) {
        Violation violation;
        violation.set_violation_type(shape.get_is_routing() ? ViolationType::kParallelRunLengthSpacing : ViolationType::kSameLayerCutSpacing);
        violation.set_is_routing(true);
        violation.set_violation_net_set({net_idx, -1});
        violation.set_layer_idx(shape.get_is_routing() ? shape.get_layer_idx() : cut_report_layer_idx(shape.get_layer_idx()));
        violation.set_rect(DRCUTIL.getSpacingRect(entry.rect, shape_rect));
        violation.set_required_size(entry.min_spacing);
        violation_list.push_back(std::move(violation));
      }
    }
  }

  // Exempt overlaps already covered by fixed pin geometry on the same signal net.
  std::map<std::pair<int32_t, int32_t>, std::vector<PlanarRect>> fixed_env_by_layer_net;
  if (!metal_short_overlaps.empty()) {
    for (const DRCShape& env_shape : drc_env_shape_list) {
      if (!env_shape.get_is_routing() || env_shape.get_net_idx() < 0) {
        continue;
      }
      const auto key = std::make_pair(env_shape.get_layer_idx(), env_shape.get_net_idx());
      if (metal_short_overlaps.contains(key)) {
        fixed_env_by_layer_net[key].push_back(env_shape.get_rect());
      }
    }
  }

  for (const auto& [layer_net, overlaps] : metal_short_overlaps) {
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
      const auto& blk_entries = layer_entries.at({true, layer_idx});
      GTLPolySetInt fixed_overlap_polyset;
      std::vector<PlanarRect> fixed_zero_area;
      for (const PlanarRect& fixed_rect : fixed_it->second) {
        for (const BlockageRectEntry& entry : blk_entries) {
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
    for (const PlanarRect& rect : final_rects) {
      Violation violation;
      violation.set_violation_type(ViolationType::kMetalShort);
      violation.set_is_routing(true);
      violation.set_violation_net_set({net_idx, -1});
      violation.set_layer_idx(layer_idx);
      violation.set_rect(rect);
      violation.set_required_size(0);
      violation_list.push_back(std::move(violation));
    }
  }

  for (const auto& [cut_net, overlaps] : cut_short_overlaps) {
    const auto [cut_layer_idx, net_idx] = cut_net;
    const int32_t report_layer_idx = cut_report_layer_idx(cut_layer_idx);
    for (const PlanarRect& rect : overlaps) {
      Violation violation;
      violation.set_violation_type(ViolationType::kCutShort);
      violation.set_is_routing(true);
      violation.set_violation_net_set({net_idx, -1});
      violation.set_layer_idx(report_layer_idx);
      violation.set_rect(rect);
      violation.set_required_size(0);
      violation_list.push_back(std::move(violation));
    }
  }

  std::sort(violation_list.begin(), violation_list.end(), CmpViolation());
  violation_list.erase(std::unique(violation_list.begin(), violation_list.end()), violation_list.end());
  return convertToIDSViolationList(violation_list);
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
  // Check macro-obstruction spacing directly because rule-name conversion omits it.
  const bool need_check_macro = (check_default_macro || drc_check_type_set.empty() || drc_check_type_set.contains(ViolationType::kMacroObsSpacing))
                                && !DRCDM.getDatabase().get_macro_obs_list().empty();
  std::vector<Violation> macro_violation_list;
  if (need_check_macro) {
    // Finish reading the borrowed shapes before moving their vectors into rule validation.
    const bool allow_macro_parallel = !omp_in_parallel() && (!options || options->max_threads != 1);
    const int max_threads = options && options->max_threads > 0 ? options->max_threads : omp_get_max_threads();
    macro_violation_list = getMacroViolationList(drc_result_shape_list, drc_check_region_list, allow_macro_parallel, max_threads);
  }
  std::vector<Violation> violation_list = DRCRV.verify(std::move(drc_env_shape_list), std::move(drc_result_shape_list), std::move(drc_check_type_set),
                                                       std::move(drc_check_region_list), options, std::move(shared_env_shapes));
  violation_list.insert(violation_list.end(), macro_violation_list.begin(), macro_violation_list.end());
  return convertToIDSViolationList(violation_list);
}

#endif

#endif

#if 1  // DRC调用外部的API

#if 1  // TopData

#if 1  // input

void DRCInterface::input(std::map<std::string, std::any>& config_map)
{
  DRCDM.input(config_map, [this] { _design_source->wrapDatabase(); });
}

void DRCInterface::wrapConfig(std::map<std::string, std::any>& config_map)
{
  DRCDM.wrapConfig(config_map);
}

void DRCInterface::setDesignSource(std::shared_ptr<DRCDesignSource> source)
{
  if (_design_source) {
    _design_source->endRun();
  }
  _design_source = std::move(source);
}

void DRCInterface::wrapLayerInfo()
{
  DRCDM.wrapLayerInfo();
}


#endif

#if 1  // output

void DRCInterface::output()
{
}

#endif

#endif

#if 1  // check
std::string DRCInterface::getNetName(int32_t net_idx)
{
  if (net_idx == -1) {
    return "obs";
  }
  return _design_source->netName(net_idx, _drc_initialized);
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


}  // namespace

void DRCInterface::outputViolationJson(std::map<std::string, std::vector<ids::Violation>>& type_violation_map)
{
  std::vector<RoutingLayer>& routing_layer_list = DRCDM.getDatabase().get_routing_layer_list();
  std::string& temp_directory_path = DRCDM.getConfig().temp_directory_path;

  auto& cut_layer_list = DRCDM.getDatabase().get_cut_layer_list();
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
      violation_json["is_routing"] = violation.is_routing;
      violation_json["required_size"] = violation.required_size;
      violation_json["layer"] = violation.is_routing ? routing_layer_list[violation.layer_idx].get_layer_name()
                                                      : cut_layer_list[violation.layer_idx].get_layer_name();

      int32_t layer_idx = violation.layer_idx;
      if (!violation.is_routing) {
        const std::vector<int32_t>& routing_layer_idx_list = DRCDM.getAdjacentRoutingLayerIdxList(layer_idx);
        layer_idx = *std::min_element(routing_layer_idx_list.begin(), routing_layer_idx_list.end());
      }
      const std::string& mapped_layer = routing_layer_list[layer_idx].get_layer_name();
      violation_json["shape"] = {violation.ll_x, violation.ll_y, violation.ur_x, violation.ur_y, mapped_layer};
      for (int32_t net_idx : violation.violation_net_set) {
        violation_json["net"].push_back(getNetName(net_idx));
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
        if (net_idx != -1) {
          DRCUTIL.pushStream(violation_file, getNetName(net_idx), " ");
        } else {
          DRCUTIL.pushStream(violation_file, "-1", " ");
        }
      }
      DRCUTIL.pushStream(violation_file, "}", " ");

      DRCUTIL.pushStream(violation_file, violation.required_size, " ");
      DRCUTIL.pushStream(violation_file, "\n");
    }
    DRCUTIL.closeFileStream(violation_file);
  }

  DRCLOG.info(Loc::current(), "Completed", monitor.getStatsInfo());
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

#endif

#endif

// private

DRCInterface* DRCInterface::_drc_interface_instance = nullptr;

}  // namespace idrc

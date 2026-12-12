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
#include <algorithm>
#include <climits>

#include "DataManager.hpp"
#include "FPCoreViaClearance.hpp"
#include "FPInterface.hpp"
#include "FPPGViaEnclosure.hpp"
#include "IdbSpecialWire.h"
#include "IdbViaMaster.h"
#include "IdbVias.h"
#include "Utility.hpp"
#include "idm.h"

namespace ifp {

namespace {

std::vector<idb::IdbLayerCut*> resolvePGViaCutLayers(const PGSegment& pg_segment)
{
  auto* idb_layout = dmInst->get_idb_layout();
  if (idb_layout == nullptr || idb_layout->get_layers() == nullptr) {
    return {};
  }
  auto* layers = idb_layout->get_layers();
  auto* bottom = layers->find_layer(pg_segment.get_bottom_layer_name());
  auto* top = layers->find_layer(pg_segment.get_top_layer_name());
  if (bottom == nullptr || top == nullptr || !bottom->is_routing() || !top->is_routing() || bottom == top) {
    return {};
  }
  if (bottom->get_order() > top->get_order()) {
    std::swap(bottom, top);
  }
  auto cuts = layers->find_cut_layer_list(bottom->get_name(), top->get_name());
  if (!pg_segment.get_cut_layer_name().empty() && (cuts.size() != 1 || cuts.front()->get_name() != pg_segment.get_cut_layer_name())) {
    return {};
  }
  idb::IdbLayer* current = bottom;
  for (auto* cut : cuts) {
    auto* rule = cut->get_via_rule();
    if (rule == nullptr || rule->get_layer_bottom() != current || rule->get_layer_top() == nullptr) {
      return {};
    }
    current = rule->get_layer_top();
  }
  if (current != top) {
    return {};
  }
  return cuts;
}

std::pair<int32_t, int32_t> resolveCutPitch(idb::IdbLayerCut* idb_cut_layer, idb::IdbViaRuleGenerate* idb_via_rule)
{
  if (idb_via_rule == nullptr || idb_via_rule->get_cut_rect() == nullptr) {
    return {0, 0};
  }
  const int32_t cut_size_x = idb_via_rule->get_cut_rect()->get_width();
  const int32_t cut_size_y = idb_via_rule->get_cut_rect()->get_height();
  int32_t cut_pitch_x = idb_via_rule->get_spacing_x();
  int32_t cut_pitch_y = idb_via_rule->get_spacing_y();
  const std::vector<idb::IdbLayerCutSpacing*> idb_cut_spacing_list = idb_cut_layer->get_spacings();
  if (!idb_cut_spacing_list.empty()) {
    const int32_t cut_spacing = idb_cut_spacing_list.front()->get_spacing();
    cut_pitch_x = std::max(cut_pitch_x, cut_size_x + cut_spacing);
    cut_pitch_y = std::max(cut_pitch_y, cut_size_y + cut_spacing);
  }
  return {cut_pitch_x, cut_pitch_y};
}

}  // namespace

std::vector<InstancePinShape> FPInterface::getPGViaShapes(PGSegment& pg_segment)
{
  auto* idb_layout = dmInst->get_idb_layout();
  if (idb_layout == nullptr || idb_layout->get_layers() == nullptr) {
    return {};
  }
  const int32_t grid = std::max(idb_layout->get_munufacture_grid(), 1);
  const std::string cache_key
      = FPUTIL.getString(pg_segment.get_bottom_layer_name(), "|", pg_segment.get_top_layer_name(), "|", pg_segment.get_cut_layer_name(), "|",
                         pg_segment.get_via_width(), "|", pg_segment.get_via_height(), "|", grid, "|", pg_segment.is_followpin_via() ? 1 : 0);
  auto cache_iter = _pg_via_shapes_cache.find(cache_key);
  if (cache_iter == _pg_via_shapes_cache.end()) {
    const auto cuts = resolvePGViaCutLayers(pg_segment);
    if (cuts.empty()) {
      return {};
    }
    auto* idb_design = dmInst->get_idb_design();
    auto* idb_via_list = idb_design != nullptr ? idb_design->get_via_list() : nullptr;
    std::vector<PGViaLayerRect> relative_shapes;
    relative_shapes.reserve(cuts.size() * 2);
    for (auto* cut : cuts) {
      PGSegment effective_segment = resolveEffectiveViaSegment(cut, pg_segment);
      const std::string via_name
          = cut->get_name() + "_" + std::to_string(effective_segment.get_via_width()) + "x" + std::to_string(effective_segment.get_via_height());
      idb::IdbVia* existing = idb_via_list != nullptr ? idb_via_list->find_via(via_name) : nullptr;
      if (existing != nullptr) {
        for (auto layer_shape : {existing->get_bottom_layer_shape(), existing->get_top_layer_shape()}) {
          for (auto* rect : layer_shape.get_rect_list()) {
            relative_shapes.push_back({layer_shape.get_layer()->get_name(), rect->get_low_x(), rect->get_low_y(), rect->get_high_x(), rect->get_high_y()});
          }
        }
        continue;
      }
      // Compute enclosure shapes directly from the via rule without registering
      // speculative candidate masters into the design's VIAS list.
      auto* rule = cut->get_via_rule();
      const PGViaGeometry geometry = getIDBViaGeometry(cut, effective_segment);
      if (geometry.cut_row_num == 0 || geometry.cut_col_num == 0) {
        return {};
      }
      const auto [cut_pitch_x, cut_pitch_y] = resolveCutPitch(cut, rule);
      const int32_t cut_width = rule->get_cut_rect()->get_width() + (geometry.cut_col_num - 1) * cut_pitch_x;
      const int32_t cut_height = rule->get_cut_rect()->get_height() + (geometry.cut_row_num - 1) * cut_pitch_y;
      const int32_t cut_ll_x = -cut_width / 2;
      const int32_t cut_ll_y = -cut_height / 2;
      const int32_t cut_ur_x = cut_ll_x + cut_width;
      const int32_t cut_ur_y = cut_ll_y + cut_height;
      relative_shapes.push_back({rule->get_layer_bottom()->get_name(), cut_ll_x - geometry.bottom_enclosure_x, cut_ll_y - geometry.bottom_enclosure_y,
                                 cut_ur_x + geometry.bottom_enclosure_x, cut_ur_y + geometry.bottom_enclosure_y});
      relative_shapes.push_back({rule->get_layer_top()->get_name(), cut_ll_x - geometry.top_enclosure_x, cut_ll_y - geometry.top_enclosure_y,
                                 cut_ur_x + geometry.top_enclosure_x, cut_ur_y + geometry.top_enclosure_y});
    }
    cache_iter = _pg_via_shapes_cache.emplace(cache_key, std::move(relative_shapes)).first;
  }

  std::vector<InstancePinShape> shapes;
  shapes.reserve(cache_iter->second.size());
  for (const auto& rect : cache_iter->second) {
    InstancePinShape shape;
    shape.set_layer_name(rect.layer_name);
    shape.set_rect(pg_segment.get_start_x() + rect.ll_x, pg_segment.get_start_y() + rect.ll_y, pg_segment.get_start_x() + rect.ur_x,
                   pg_segment.get_start_y() + rect.ur_y);
    shapes.push_back(std::move(shape));
  }
  return shapes;
}

int32_t FPInterface::getCoreObsMaxViaHeight(idb::IdbLayerRouting* routing_layer, int32_t via_width)
{
  auto* idb_layout = dmInst->get_idb_layout();
  if (routing_layer == nullptr || idb_layout == nullptr || idb_layout->get_cell_master_list() == nullptr) {
    return 0;
  }

  const auto& masters = idb_layout->get_cell_master_list()->get_cell_master();
  const size_t spacing_count = routing_layer->get_spacing_list() != nullptr ? routing_layer->get_spacing_list()->get_spacing_list().size() : 0;
  const size_t eol_count = routing_layer->get_lef58_spacing_eol_list().size();
  const size_t has_table = (routing_layer->get_spacing_table() != nullptr && routing_layer->get_spacing_table()->is_parallel()) ? 1 : 0;
  const size_t rule_sig = (spacing_count << 16) ^ (eol_count << 1) ^ has_table;
  const CoreObsViaCapKey cache_key{idb_layout, routing_layer, via_width, masters.size(), rule_sig};
  auto cache_iter = _core_obs_max_via_height_cache.find(cache_key);
  if (cache_iter != _core_obs_max_via_height_cache.end()) {
    return cache_iter->second;
  }
  const int32_t grid = std::max(idb_layout->get_munufacture_grid(), 1);
  const int32_t resolved = detail::coreViaHeightLimit(routing_layer, masters, via_width, grid);
  _core_obs_max_via_height_cache[cache_key] = resolved;
  return resolved;
}

PGSegment FPInterface::resolveEffectiveViaSegment(idb::IdbLayerCut* idb_cut_layer, const PGSegment& pg_segment)
{
  if (!pg_segment.is_followpin_via() || idb_cut_layer == nullptr || idb_cut_layer->get_via_rule() == nullptr) {
    return pg_segment;
  }
  auto* idb_layout = dmInst->get_idb_layout();
  if (idb_layout == nullptr || idb_layout->get_layers() == nullptr) {
    return pg_segment;
  }
  auto* layers = idb_layout->get_layers();
  auto* bottom_layer = layers->find_layer(pg_segment.get_bottom_layer_name());
  auto* top_layer = layers->find_layer(pg_segment.get_top_layer_name());
  if (bottom_layer == nullptr || top_layer == nullptr) {
    return pg_segment;
  }
  idb::IdbLayer* base_layer = bottom_layer->get_order() <= top_layer->get_order() ? bottom_layer : top_layer;

  int32_t cap = 0;
  auto* rule = idb_cut_layer->get_via_rule();
  for (idb::IdbLayerRouting* layer : {rule->get_layer_bottom(), rule->get_layer_top()}) {
    if (layer == nullptr || layer == base_layer) {
      continue;
    }
    const int32_t layer_cap = getCoreObsMaxViaHeight(layer, pg_segment.get_via_width());
    if (layer_cap > 0) {
      cap = cap == 0 ? layer_cap : std::min(cap, layer_cap);
    }
  }
  if (cap <= 0 || cap >= pg_segment.get_via_height()) {
    return pg_segment;
  }

  const int32_t grid = std::max(idb_layout->get_munufacture_grid(), 1);
  const int32_t cut_size_y = rule->get_cut_rect() != nullptr ? rule->get_cut_rect()->get_height() : 0;
  const int32_t min_bottom_y = rule->get_enclosure_bottom() != nullptr ? std::min(std::max(rule->get_enclosure_bottom()->get_overhang_1(), 0),
                                                                                  std::max(rule->get_enclosure_bottom()->get_overhang_2(), 0))
                                                                       : 0;
  const int32_t min_top_y = rule->get_enclosure_top() != nullptr
                                ? std::min(std::max(rule->get_enclosure_top()->get_overhang_1(), 0), std::max(rule->get_enclosure_top()->get_overhang_2(), 0))
                                : 0;
  const int32_t min_one_row_height = FPUTIL.alignUp(cut_size_y + 2 * std::max(min_bottom_y, min_top_y), 2 * grid);
  const int32_t effective_cap = std::max(cap, min_one_row_height);
  if (effective_cap >= pg_segment.get_via_height()) {
    return pg_segment;
  }

  PGSegment capped = pg_segment;
  capped.set_via_height(effective_cap);
  const PGViaGeometry candidate_geometry = getIDBViaGeometry(idb_cut_layer, capped);
  if (candidate_geometry.cut_row_num > 0 && candidate_geometry.cut_col_num > 0) {
    return capped;
  }
  return pg_segment;
}

idb::IdbVia* FPInterface::getIDBVia(idb::IdbLayerCut* idb_cut_layer, PGSegment& pg_segment)
{
  if (idb_cut_layer == nullptr) {
    return nullptr;
  }
  PGSegment effective_segment = resolveEffectiveViaSegment(idb_cut_layer, pg_segment);
  std::string via_name
      = idb_cut_layer->get_name() + "_" + std::to_string(effective_segment.get_via_width()) + "x" + std::to_string(effective_segment.get_via_height());
  idb::IdbVia* idb_via = dmInst->get_idb_design()->get_via_list()->find_via(via_name);
  if (idb_via == nullptr) {
    idb_via = buildIDBVia(via_name, idb_cut_layer, effective_segment);
  }
  return idb_via;
}

std::vector<idb::IdbVia*> FPInterface::getPGViaStack(PGSegment& pg_segment)
{
  const std::string cache_key = FPUTIL.getString(pg_segment.get_bottom_layer_name(), "|", pg_segment.get_top_layer_name(), "|", pg_segment.get_cut_layer_name(),
                                                 "|", pg_segment.get_via_width(), "|", pg_segment.get_via_height(), "|", pg_segment.is_followpin_via() ? 1 : 0);
  auto cache_iter = _pg_via_stack_cache.find(cache_key);
  if (cache_iter != _pg_via_stack_cache.end()) {
    return cache_iter->second;
  }

  const auto cuts = resolvePGViaCutLayers(pg_segment);
  if (cuts.empty()) {
    return {};
  }
  std::vector<idb::IdbVia*> stack;
  stack.reserve(cuts.size());
  for (auto* cut : cuts) {
    auto* via = getIDBVia(cut, pg_segment);
    if (via == nullptr) {
      return {};
    }
    stack.push_back(via);
  }
  _pg_via_stack_cache[cache_key] = stack;
  return stack;
}

std::pair<int32_t, int32_t> FPInterface::getPGViaMinSize(const std::string& bottom_layer_name, const std::string& top_layer_name)
{
  const auto cache_key = std::make_pair(bottom_layer_name, top_layer_name);
  auto cache_iter = _pg_via_min_size_cache.find(cache_key);
  if (cache_iter != _pg_via_min_size_cache.end()) {
    return cache_iter->second;
  }

  auto* idb_layout = dmInst->get_idb_layout();
  if (idb_layout == nullptr || idb_layout->get_layers() == nullptr) {
    return {0, 0};
  }
  auto* layers = idb_layout->get_layers();
  auto* bottom = layers->find_layer(bottom_layer_name);
  auto* top = layers->find_layer(top_layer_name);
  if (bottom == nullptr || top == nullptr || !bottom->is_routing() || !top->is_routing() || bottom == top) {
    return {0, 0};
  }
  if (bottom->get_order() > top->get_order()) {
    std::swap(bottom, top);
  }
  int32_t required_width = 0;
  int32_t required_height = 0;
  for (auto* cut : layers->find_cut_layer_list(bottom->get_name(), top->get_name())) {
    auto* rule = cut->get_via_rule();
    if (rule == nullptr || rule->get_cut_rect() == nullptr || rule->get_enclosure_bottom() == nullptr || rule->get_enclosure_top() == nullptr) {
      return {0, 0};
    }
    const int32_t cut_x = rule->get_cut_rect()->get_width();
    const int32_t cut_y = rule->get_cut_rect()->get_height();
    const int32_t b1 = std::max(rule->get_enclosure_bottom()->get_overhang_1(), 0);
    const int32_t b2 = std::max(rule->get_enclosure_bottom()->get_overhang_2(), 0);
    const int32_t t1 = std::max(rule->get_enclosure_top()->get_overhang_1(), 0);
    const int32_t t2 = std::max(rule->get_enclosure_top()->get_overhang_2(), 0);
    // Pick the orientation that needs the smallest square; the layer's pair
    // must be feasible in one orientation, not two independently.
    int32_t layer_width = 0;
    int32_t layer_height = 0;
    int64_t best_span = INT64_MAX;
    for (int32_t bottom_swap = 0; bottom_swap < 2; ++bottom_swap) {
      const int32_t bottom_x = bottom_swap == 0 ? b1 : b2;
      const int32_t bottom_y = bottom_swap == 0 ? b2 : b1;
      for (int32_t top_swap = 0; top_swap < 2; ++top_swap) {
        const int32_t top_x = top_swap == 0 ? t1 : t2;
        const int32_t top_y = top_swap == 0 ? t2 : t1;
        const int32_t width = cut_x + 2 * std::max(bottom_x, top_x);
        const int32_t height = cut_y + 2 * std::max(bottom_y, top_y);
        const int64_t span = std::max(width, height);
        if (span < best_span) {
          best_span = span;
          layer_width = width;
          layer_height = height;
        }
      }
    }
    required_width = std::max(required_width, layer_width);
    required_height = std::max(required_height, layer_height);
  }
  const std::pair<int32_t, int32_t> result{required_width, required_height};
  _pg_via_min_size_cache[cache_key] = result;
  return result;
}

int32_t FPInterface::getPGViaMinSpan(const std::string& bottom_layer_name, const std::string& top_layer_name)
{
  const auto [width, height] = getPGViaMinSize(bottom_layer_name, top_layer_name);
  return std::max(width, height);
}

int32_t FPInterface::getRoutingLayerSpacing(const std::string& layer_name, int32_t width, int32_t parallel_length)
{
  int32_t spacing = 0;
  const auto& layer_map = FPDM.getDatabase().get_routing_layer_name_to_idx_map();
  auto layer_iter = layer_map.find(layer_name);
  if (layer_iter != layer_map.end()) {
    spacing = std::max(0, FPDM.getDatabase().get_routing_layer_list()[layer_iter->second].get_spacing());
  }
  auto* idb_layout = dmInst->get_idb_layout();
  if (idb_layout == nullptr || idb_layout->get_layers() == nullptr) {
    return spacing;
  }
  auto* idb_routing_layer = dynamic_cast<idb::IdbLayerRouting*>(idb_layout->get_layers()->find_layer(layer_name));
  if (idb_routing_layer == nullptr) {
    return spacing;
  }
  const int32_t eff_width = std::max(0, width);
  const int32_t eff_prl = std::max(0, parallel_length);
  if (idb_routing_layer->get_spacing_list() != nullptr) {
    for (idb::IdbLayerSpacing* rule : idb_routing_layer->get_spacing_list()->get_spacing_list()) {
      if (rule == nullptr) {
        continue;
      }
      if (rule->get_spacing_type() == idb::IdbLayerSpacingType::kSpacingDefault) {
        spacing = std::max(spacing, rule->get_min_spacing());
      } else if (rule->get_spacing_type() == idb::IdbLayerSpacingType::kSpacingRange && eff_width >= rule->get_min_width()
                 && (rule->get_max_width() < 0 || eff_width <= rule->get_max_width())) {
        spacing = std::max(spacing, rule->get_min_spacing());
      }
    }
  }
  if (const auto table = idb_routing_layer->get_spacing_table(); table != nullptr && table->is_parallel()) {
    spacing = std::max(spacing, table->get_parallel_spacing(eff_width, eff_prl));
  }
  return spacing;
}

idb::IdbVia* FPInterface::buildIDBVia(std::string via_name, idb::IdbLayerCut* idb_cut_layer, PGSegment& pg_segment)
{
  idb::IdbViaRuleGenerate* idb_via_rule = idb_cut_layer != nullptr ? idb_cut_layer->get_via_rule() : nullptr;
  if (idb_via_rule == nullptr) {
    return nullptr;
  }

  PGViaGeometry geometry = getIDBViaGeometry(idb_cut_layer, pg_segment);
  int32_t cut_row_num = geometry.cut_row_num;
  int32_t cut_col_num = geometry.cut_col_num;
  if (cut_row_num == 0 || cut_col_num == 0) {
    return nullptr;
  }

  int32_t cut_size_x = idb_via_rule->get_cut_rect()->get_width();
  int32_t cut_size_y = idb_via_rule->get_cut_rect()->get_height();
  auto [cut_spacing_x, cut_spacing_y] = resolveCutPitch(idb_cut_layer, idb_via_rule);
  cut_spacing_x -= cut_size_x;
  cut_spacing_y -= cut_size_y;

  int32_t cut_width = cut_col_num * cut_size_x + (cut_col_num - 1) * cut_spacing_x;
  int32_t cut_height = cut_row_num * cut_size_y + (cut_row_num - 1) * cut_spacing_y;

  idb::IdbVias* idb_via_list = dmInst->get_idb_design()->get_via_list();
  idb::IdbVia* idb_via = idb_via_list->add_via(via_name);
  idb::IdbViaMaster* idb_via_master = idb_via->get_instance();
  idb_via_master->set_type_generate();
  idb::IdbViaMasterGenerate* idb_via_master_generate = idb_via_master->get_master_generate();
  idb_via_master_generate->set_rule_name(idb_via_rule->get_name());
  idb_via_master_generate->set_rule_generate(idb_via_rule);
  idb_via_master_generate->set_layer_bottom(idb_via_rule->get_layer_bottom());
  idb_via_master_generate->set_layer_cut(idb_cut_layer);
  idb_via_master_generate->set_layer_top(idb_via_rule->get_layer_top());
  idb_via_master_generate->set_cut_size(cut_size_x, cut_size_y);
  idb_via_master_generate->set_cut_spacing(cut_spacing_x, cut_spacing_y);
  idb_via_master_generate->set_cut_row_col(cut_row_num, cut_col_num);
  idb_via_master->set_cut_row_col(cut_row_num, cut_col_num);
  std::string pattern_string = idb_via_list->createViaPatternString(cut_row_num, cut_col_num, idb_cut_layer->get_array_spacing());
  if (!pattern_string.empty()) {
    idb_via_master_generate->set_patttern(pattern_string);
  }
  idb_via_master_generate->set_enclosure_bottom(geometry.bottom_enclosure_x, geometry.bottom_enclosure_y);
  idb_via_master_generate->set_enclosure_top(geometry.top_enclosure_x, geometry.top_enclosure_y);

  int32_t cut_ll_x = -cut_width / 2 + idb_via_master_generate->get_original_offset_x();
  int32_t cut_ll_y = -cut_height / 2 + idb_via_master_generate->get_original_offset_y();
  for (int32_t row_idx = 0; row_idx < cut_row_num; ++row_idx) {
    for (int32_t col_idx = 0; col_idx < cut_col_num; ++col_idx) {
      if (idb_via_master_generate->get_patttern() != nullptr && !idb_via_master_generate->is_pattern_cut_exist(row_idx, col_idx)) {
        continue;
      }
      int32_t ll_x = cut_ll_x + col_idx * (cut_size_x + cut_spacing_x);
      int32_t ll_y = cut_ll_y + row_idx * (cut_size_y + cut_spacing_y);
      idb_via_master_generate->add_cut_rect(ll_x, ll_y, ll_x + cut_size_x, ll_y + cut_size_y);
    }
  }
  idb_via_master_generate->set_cut_bouding_rect(cut_ll_x, cut_ll_y, cut_ll_x + cut_width, cut_ll_y + cut_height);
  idb_via_master->set_via_shape();
  return idb_via;
}

PGViaGeometry FPInterface::getIDBViaGeometry(idb::IdbLayerCut* idb_cut_layer, PGSegment& pg_segment)
{
  PGViaGeometry result;
  idb::IdbViaRuleGenerate* idb_via_rule = idb_cut_layer != nullptr ? idb_cut_layer->get_via_rule() : nullptr;
  if (idb_via_rule == nullptr || idb_via_rule->get_cut_rect() == nullptr || idb_via_rule->get_enclosure_bottom() == nullptr
      || idb_via_rule->get_enclosure_top() == nullptr) {
    return result;
  }

  int32_t cut_size_x = idb_via_rule->get_cut_rect()->get_width();
  int32_t cut_size_y = idb_via_rule->get_cut_rect()->get_height();
  if (cut_size_x <= 0 || cut_size_y <= 0 || idb_via_rule->get_spacing_x() <= 0 || idb_via_rule->get_spacing_y() <= 0) {
    return result;
  }
  auto [cut_pitch_x, cut_pitch_y] = resolveCutPitch(idb_cut_layer, idb_via_rule);

  int32_t bottom_overhang_1 = std::max(idb_via_rule->get_enclosure_bottom()->get_overhang_1(), 0);
  int32_t bottom_overhang_2 = std::max(idb_via_rule->get_enclosure_bottom()->get_overhang_2(), 0);
  int32_t top_overhang_1 = std::max(idb_via_rule->get_enclosure_top()->get_overhang_1(), 0);
  int32_t top_overhang_2 = std::max(idb_via_rule->get_enclosure_top()->get_overhang_2(), 0);
  int64_t max_cut_num = 0;

  // LEF generated VIA 的 ENCLOSURE 使用长边和短边约束，X/Y 可以交换。
  for (int32_t bottom_swap = 0; bottom_swap < 2; ++bottom_swap) {
    int32_t bottom_enclosure_x = bottom_swap == 0 ? bottom_overhang_1 : bottom_overhang_2;
    int32_t bottom_enclosure_y = bottom_swap == 0 ? bottom_overhang_2 : bottom_overhang_1;
    for (int32_t top_swap = 0; top_swap < 2; ++top_swap) {
      int32_t top_enclosure_x = top_swap == 0 ? top_overhang_1 : top_overhang_2;
      int32_t top_enclosure_y = top_swap == 0 ? top_overhang_2 : top_overhang_1;
      int32_t min_width = cut_size_x + std::max(bottom_enclosure_x, top_enclosure_x) * 2;
      int32_t min_height = cut_size_y + std::max(bottom_enclosure_y, top_enclosure_y) * 2;
      if (pg_segment.get_via_width() < min_width || pg_segment.get_via_height() < min_height) {
        continue;
      }
      int32_t candidate_row_num = 1 + (pg_segment.get_via_height() - min_height) / cut_pitch_y;
      int32_t candidate_col_num = 1 + (pg_segment.get_via_width() - min_width) / cut_pitch_x;
      int32_t cut_width = cut_size_x + (candidate_col_num - 1) * cut_pitch_x;
      int32_t cut_height = cut_size_y + (candidate_row_num - 1) * cut_pitch_y;
      int32_t candidate_bottom_x = bottom_enclosure_x;
      int32_t candidate_bottom_y = bottom_enclosure_y;
      int32_t candidate_top_x = top_enclosure_x;
      int32_t candidate_top_y = top_enclosure_y;
      if (!adjustIDBViaEnclosureArea(idb_via_rule->get_layer_bottom(), cut_width, cut_height, pg_segment, candidate_bottom_x, candidate_bottom_y)
          || !adjustIDBViaEnclosureArea(idb_via_rule->get_layer_top(), cut_width, cut_height, pg_segment, candidate_top_x, candidate_top_y)) {
        continue;
      }
      int64_t candidate_cut_num = static_cast<int64_t>(candidate_row_num) * candidate_col_num;
      if (max_cut_num < candidate_cut_num) {
        max_cut_num = candidate_cut_num;
        result.cut_row_num = candidate_row_num;
        result.cut_col_num = candidate_col_num;
        result.bottom_enclosure_x = candidate_bottom_x;
        result.bottom_enclosure_y = candidate_bottom_y;
        result.top_enclosure_x = candidate_top_x;
        result.top_enclosure_y = candidate_top_y;
      }
    }
  }
  return result;
}

bool FPInterface::adjustIDBViaEnclosureArea(idb::IdbLayerRouting* idb_layer, int32_t cut_width, int32_t cut_height, PGSegment& pg_segment, int32_t& enclosure_x,
                                            int32_t& enclosure_y)
{
  int32_t min_area = idb_layer->get_area();
  if (min_area <= 0 || (cut_width + 2.0 * enclosure_x) * (cut_height + 2.0 * enclosure_y) >= min_area) {
    return true;
  }

  int32_t grid = std::max(dmInst->get_idb_layout()->get_munufacture_grid(), 1);
  int32_t max_enclosure_x = FPUTIL.alignDown((pg_segment.get_via_width() - cut_width) / 2, grid);
  int32_t max_enclosure_y = FPUTIL.alignDown((pg_segment.get_via_height() - cut_height) / 2, grid);
  if (max_enclosure_x < enclosure_x || max_enclosure_y < enclosure_y) {
    return false;
  }

  // 中间层可能没有同网导线补足面积，仅在原 via 范围内沿两轴尝试扩展，不加宽 rail。
  double best_area = 0.0;
  int32_t best_growth = 0;
  int32_t best_x = enclosure_x;
  int32_t best_y = enclosure_y;
  for (int32_t swap_axis = 0; swap_axis < 2; swap_axis++) {
    int32_t first_cut = swap_axis == 0 ? cut_width : cut_height;
    int32_t second_cut = swap_axis == 0 ? cut_height : cut_width;
    int32_t first_enclosure = swap_axis == 0 ? enclosure_x : enclosure_y;
    int32_t second_enclosure = swap_axis == 0 ? enclosure_y : enclosure_x;
    int32_t first_limit = swap_axis == 0 ? max_enclosure_x : max_enclosure_y;
    int32_t second_limit = swap_axis == 0 ? max_enclosure_y : max_enclosure_x;
    int32_t second_span = second_cut + 2 * second_enclosure;
    int32_t required_first = min_area / second_span + (min_area % second_span != 0);
    first_enclosure = std::min(first_limit, std::max(first_enclosure, FPUTIL.alignUp((required_first - first_cut + 1) / 2, grid)));
    int32_t first_span = first_cut + 2 * first_enclosure;
    int32_t required_second = min_area / first_span + (min_area % first_span != 0);
    second_enclosure = std::max(second_enclosure, FPUTIL.alignUp((required_second - second_cut + 1) / 2, grid));
    if (second_limit < second_enclosure) {
      continue;
    }
    double area = first_span * (second_cut + 2.0 * second_enclosure);
    int32_t growth = first_enclosure + second_enclosure - enclosure_x - enclosure_y;
    if (area < min_area || (best_area > 0.0 && (best_growth < growth || (best_growth == growth && best_area <= area)))) {
      continue;
    }
    best_area = area;
    best_growth = growth;
    best_x = swap_axis == 0 ? first_enclosure : second_enclosure;
    best_y = swap_axis == 0 ? second_enclosure : first_enclosure;
  }
  if (best_area == 0.0) {
    return false;
  }
  enclosure_x = best_x;
  enclosure_y = best_y;
  return true;
}

void FPInterface::resetPGViaAdjustment()
{
  _adjusted_via_count = 0;
}

void FPInterface::adjustPGLineSegmentListByViaEnclosure()
{
  auto* layout = dmInst->get_idb_layout();
  if (layout == nullptr || layout->get_layers() == nullptr) {
    return;
  }
  detail::extendStripesForVias(FPDM.getDatabase().get_pg_segment_list(), _adjusted_via_count, [this](PGSegment& segment) { return getPGViaShapes(segment); });
}

bool FPInterface::adjustLineSegmentByViaEnclosure(std::vector<PGSegment*>& line_segment_list, int32_t enclosure_ll_x, int32_t enclosure_ll_y,
                                                  int32_t enclosure_ur_x, int32_t enclosure_ur_y)
{
  return detail::extendStripeEnds(line_segment_list, enclosure_ll_x, enclosure_ll_y, enclosure_ur_x, enclosure_ur_y);
}

bool FPInterface::outputPGVia(idb::IdbSpecialWire* idb_special_wire, PGSegment& pg_segment)
{
  const auto stack = getPGViaStack(pg_segment);
  if (stack.empty()) {
    return false;
  }
  for (idb::IdbVia* idb_via : stack) {
    idb::IdbSpecialWireSegment* idb_segment = idb_special_wire->add_segment();
    idb_segment->set_is_via(true);
    idb_segment->add_point(pg_segment.get_start_x(), pg_segment.get_start_y());
    idb_segment->set_layer_as_new();
    idb_segment->set_layer(idb_via->get_top_layer_shape().get_layer());
    idb_segment->set_shape_type(idb::IdbWireShapeType::kStripe);
    idb_segment->set_route_width(0);
    idb::IdbVia* idb_via_copy = idb_segment->copy_via(idb_via);
    idb_via_copy->set_coordinate(pg_segment.get_start_x(), pg_segment.get_start_y());
    idb_segment->set_bounding_box();
  }
  return true;
}

}  // namespace ifp

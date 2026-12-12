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
#include "DataManager.hpp"
#include "FPInterface.hpp"
#include "Logger.hpp"
#include "PDNGenerator.hpp"
#include "Utility.hpp"

namespace ifp {

void PDNGenerator::addLineSegment(std::string net_name, std::string layer_name, PGSegmentType segment_type, int32_t width, int32_t start_x, int32_t start_y,
                                  int32_t end_x, int32_t end_y, bool mark_macro_gap_candidates)
{
  if (width <= 0 || (start_x == end_x && start_y == end_y)) {
    return;
  }

  const bool allow_perimeter_channel = segment_type == PGSegmentType::kStripe;
  std::vector<std::pair<int32_t, int32_t>> blockage_interval_list
      = getMacroBlockageIntervalList(layer_name, width, start_x, start_y, end_x, end_y, allow_perimeter_channel);
  if (blockage_interval_list.empty()) {
    addUnblockedLineSegment(net_name, layer_name, segment_type, width, start_x, start_y, end_x, end_y);
    return;
  }

  RoutingLayer* routing_layer = findRoutingLayer(layer_name);
  auto inside_macro_placement_halo = [&](int32_t sx, int32_t sy, int32_t ex, int32_t ey) {
    const PlanarRect box(std::min(sx, ex) - width / 2, std::min(sy, ey) - width / 2, std::max(sx, ex) + width / 2, std::max(sy, ey) + width / 2);
    for (Instance* inst : _placed_macro_list) {
      if (routing_layer != nullptr && routing_layer->get_order() > getMacroTopLayerOrder(*inst)) {
        continue;
      }
      const PlanarRect& halo = inst->get_placement_halo_rect();
      if (halo.get_ll_x() <= box.get_ll_x() && box.get_ur_x() <= halo.get_ur_x() && halo.get_ll_y() <= box.get_ll_y() && box.get_ur_y() <= halo.get_ur_y()) {
        return true;
      }
    }
    return false;
  };

  bool horizontal = start_y == end_y;
  int32_t line_begin = horizontal ? std::min(start_x, end_x) : std::min(start_y, end_y);
  int32_t line_end = horizontal ? std::max(start_x, end_x) : std::max(start_y, end_y);
  int32_t current_coord = line_begin;
  bool has_previous_blockage = false;
  for (std::pair<int32_t, int32_t>& blockage_interval : blockage_interval_list) {
    if (blockage_interval.second <= current_coord) {
      continue;
    }
    if (blockage_interval.first > current_coord) {
      const int32_t sx = horizontal ? current_coord : start_x;
      const int32_t sy = horizontal ? start_y : current_coord;
      const int32_t ex = horizontal ? blockage_interval.first : start_x;
      const int32_t ey = horizontal ? start_y : blockage_interval.first;
      const bool macro_gap_candidate
          = mark_macro_gap_candidates && segment_type == PGSegmentType::kStripe && (has_previous_blockage || inside_macro_placement_halo(sx, sy, ex, ey));
      addUnblockedLineSegment(net_name, layer_name, segment_type, width, sx, sy, ex, ey, macro_gap_candidate);
    }
    current_coord = std::max(current_coord, blockage_interval.second);
    has_previous_blockage = true;
    if (current_coord >= line_end) {
      return;
    }
  }
  if (current_coord < line_end) {
    const int32_t sx = horizontal ? current_coord : start_x;
    const int32_t sy = horizontal ? start_y : current_coord;
    const int32_t ex = horizontal ? line_end : start_x;
    const int32_t ey = horizontal ? start_y : line_end;
    const bool macro_gap_candidate = mark_macro_gap_candidates && segment_type == PGSegmentType::kStripe && inside_macro_placement_halo(sx, sy, ex, ey);
    addUnblockedLineSegment(net_name, layer_name, segment_type, width, sx, sy, ex, ey, macro_gap_candidate);
  }
}

void PDNGenerator::addUnblockedLineSegment(std::string net_name, std::string layer_name, PGSegmentType segment_type, int32_t width, int32_t start_x,
                                           int32_t start_y, int32_t end_x, int32_t end_y, bool macro_gap_candidate)
{
  if (start_x == end_x && start_y == end_y) {
    return;
  }
  PGSegment pg_segment;
  pg_segment.set_net_name(net_name);
  pg_segment.set_layer_name(layer_name);
  pg_segment.set_type(segment_type);
  pg_segment.set_width(width);
  pg_segment.set_start_coord(start_x, start_y);
  pg_segment.set_end_coord(end_x, end_y);
  pg_segment.set_generated(true);
  if (macro_gap_candidate) {
    pg_segment.mark_macro_gap_stripe();
  }
  FPDM.getDatabase().get_pg_segment_list().push_back(pg_segment);
}

std::vector<std::pair<int32_t, int32_t>> PDNGenerator::getMacroBlockageIntervalList(std::string layer_name, int32_t width, int32_t start_x, int32_t start_y,
                                                                                    int32_t end_x, int32_t end_y, bool allow_perimeter_channel)
{
  RoutingLayer* routing_layer = findRoutingLayer(layer_name);
  std::vector<std::pair<int32_t, int32_t>> blockage_interval_list;
  bool horizontal = start_y == end_y;
  int32_t line_begin = horizontal ? std::min(start_x, end_x) : std::min(start_y, end_y);
  int32_t line_end = horizontal ? std::max(start_x, end_x) : std::max(start_y, end_y);
  const int32_t layer_spacing = FPI.getRoutingLayerSpacing(layer_name, width, line_end - line_begin);
  int32_t line_coord = horizontal ? start_y : start_x;
  int32_t half_width = width / 2;
  for (Instance* instance_ptr : _placed_macro_list) {
    Instance& instance = *instance_ptr;
    if (routing_layer != nullptr && routing_layer->get_order() > getMacroTopLayerOrder(instance)) {
      continue;
    }
    const PlanarRect pg_blockage_rect = getMacroPGBlockageRect(instance, layer_spacing, allow_perimeter_channel);
    if (horizontal) {
      if (line_coord + half_width <= pg_blockage_rect.get_ll_y() || pg_blockage_rect.get_ur_y() <= line_coord - half_width) {
        continue;
      }
      int32_t start_coord = std::max(line_begin, pg_blockage_rect.get_ll_x());
      int32_t end_coord = std::min(line_end, pg_blockage_rect.get_ur_x());
      if (start_coord < end_coord) {
        blockage_interval_list.emplace_back(start_coord, end_coord);
      }
    } else {
      if (line_coord + half_width <= pg_blockage_rect.get_ll_x() || pg_blockage_rect.get_ur_x() <= line_coord - half_width) {
        continue;
      }
      int32_t start_coord = std::max(line_begin, pg_blockage_rect.get_ll_y());
      int32_t end_coord = std::min(line_end, pg_blockage_rect.get_ur_y());
      if (start_coord < end_coord) {
        blockage_interval_list.emplace_back(start_coord, end_coord);
      }
    }
  }
  std::sort(blockage_interval_list.begin(), blockage_interval_list.end(),
            [](const std::pair<int32_t, int32_t>& first, const std::pair<int32_t, int32_t>& second) { return first.first < second.first; });
  return blockage_interval_list;
}

PlanarRect PDNGenerator::getMacroPGBlockageRect(Instance& instance, int32_t layer_spacing, bool allow_perimeter_channel)
{
  PlanarRect rect = instance.get_placement_halo_rect();
  const Config& config = FPDM.getConfig();
  if (!allow_perimeter_channel || !config.pg_io_core_connect.enabled) {
    return rect;
  }

  Database& database = FPDM.getDatabase();
  const Core& core = database.get_core();
  const PlanarRect& body = instance.get_bounding_rect();
  auto valid_routing_halo = [](const Instance& inst) {
    const PlanarRect& b = inst.get_bounding_rect();
    const PlanarRect& r = inst.get_routing_halo_rect();
    if ((r.get_width() <= 0 && r.get_height() <= 0) || r.get_ll_x() > b.get_ll_x() || r.get_ur_x() < b.get_ur_x() || r.get_ll_y() > b.get_ll_y()
        || r.get_ur_y() < b.get_ur_y()) {
      return b;
    }
    return r;
  };
  PlanarRect routing_rect = valid_routing_halo(instance);
  const int32_t spacing = std::max(0, layer_spacing);
  routing_rect.set_rect(std::clamp(std::min(routing_rect.get_ll_x(), body.get_ll_x() - spacing), rect.get_ll_x(), rect.get_ur_x()),
                        std::clamp(std::min(routing_rect.get_ll_y(), body.get_ll_y() - spacing), rect.get_ll_y(), rect.get_ur_y()),
                        std::clamp(std::max(routing_rect.get_ur_x(), body.get_ur_x() + spacing), rect.get_ll_x(), rect.get_ur_x()),
                        std::clamp(std::max(routing_rect.get_ur_y(), body.get_ur_y() + spacing), rect.get_ll_y(), rect.get_ur_y()));

  const int32_t dbu = std::max(1, database.get_micron_dbu());
  const int32_t top_macro_order = getMacroTopLayerOrder(instance);
  int32_t perimeter_band = 20 * dbu;
  for (const PGStripe& pg_stripe : config.pg_stripe_list) {
    RoutingLayer* stripe_layer = findRoutingLayer(pg_stripe.get_layer_name());
    if (stripe_layer == nullptr || stripe_layer->get_order() > top_macro_order) {
      continue;
    }
    const int32_t offset = std::max(0, FPUTIL.transMicronToDBU(pg_stripe.get_offset_micron(), dbu));
    const int32_t pitch = FPUTIL.transMicronToDBU(pg_stripe.get_pitch_micron(), dbu);
    const int32_t width = FPUTIL.transMicronToDBU(pg_stripe.get_width_micron(), dbu);
    perimeter_band = std::max(perimeter_band, offset + pitch + width);
  }

  bool blocked_left = false, blocked_right = false, blocked_bottom = false, blocked_top = false;
  for (const Instance* other_ptr : _placed_macro_list) {
    if (other_ptr == &instance) {
      continue;
    }
    const PlanarRect other = valid_routing_halo(*other_ptr);
    if (other.get_ur_y() > routing_rect.get_ll_y() && routing_rect.get_ur_y() > other.get_ll_y()) {
      blocked_left |= other.get_ll_x() < routing_rect.get_ll_x();
      blocked_right |= other.get_ur_x() > routing_rect.get_ur_x();
    }
    if (other.get_ur_x() > routing_rect.get_ll_x() && routing_rect.get_ur_x() > other.get_ll_x()) {
      blocked_bottom |= other.get_ll_y() < routing_rect.get_ll_y();
      blocked_top |= other.get_ur_y() > routing_rect.get_ur_y();
    }
  }

  const int32_t ll_x = (!blocked_left && rect.get_ll_x() - core.get_ll_x() < perimeter_band) ? routing_rect.get_ll_x() : rect.get_ll_x();
  const int32_t ur_x = (!blocked_right && core.get_ur_x() - rect.get_ur_x() < perimeter_band) ? routing_rect.get_ur_x() : rect.get_ur_x();
  const int32_t ll_y = (!blocked_bottom && rect.get_ll_y() - core.get_ll_y() < perimeter_band) ? routing_rect.get_ll_y() : rect.get_ll_y();
  const int32_t ur_y = (!blocked_top && core.get_ur_y() - rect.get_ur_y() < perimeter_band) ? routing_rect.get_ur_y() : rect.get_ur_y();
  return PlanarRect(ll_x, ll_y, ur_x, ur_y);
}

int32_t PDNGenerator::getMacroTopLayerOrder(Instance& instance)
{
  auto iter = _macro_top_layer_order.find(&instance);
  if (iter != _macro_top_layer_order.end()) {
    return iter->second;
  }
  int32_t top_layer_order = -1;
  auto update_top = [&](const auto& shapes) {
    for (const auto& shape : shapes) {
      const auto* layer = findRoutingLayer(shape.get_layer_name());
      if (layer != nullptr) {
        top_layer_order = std::max(top_layer_order, layer->get_order());
      }
    }
  };
  update_top(instance.get_pin_shape_list());
  const auto& masters = FPDM.getDatabase().get_cell_master_map();
  const auto master = masters.find(instance.get_master_name());
  if (master != masters.end()) {
    update_top(master->second.get_pg_pin_shapes());
    update_top(master->second.get_obstruction_shapes());
  }
  _macro_top_layer_order[&instance] = top_layer_order;
  return top_layer_order;
}

}  // namespace ifp

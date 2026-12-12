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
#include <numeric>

#include "DataManager.hpp"
#include "FPInterface.hpp"
#include "Logger.hpp"
#include "PDNGenerator.hpp"
#include "PGGeometry.hpp"
#include "Utility.hpp"

namespace ifp {

void PDNGenerator::repairPGConnectivity(PGModel& pg_model)
{
  const auto supplied = getSupplyReachability(pg_model);
  const auto& segments = FPDM.getDatabase().get_pg_segment_list();
  std::set<std::string> isolated_rails, supplied_stripes;
  for (size_t i = 0; i < segments.size(); ++i) {
    if (!supplied[i] && segments[i].get_type() == PGSegmentType::kFollowPin && segments[i].is_horizontal()) {
      isolated_rails.insert(segments[i].get_layer_name());
    } else if (supplied[i] && segments[i].get_type() == PGSegmentType::kStripe && segments[i].is_horizontal()) {
      supplied_stripes.insert(segments[i].get_layer_name());
    }
  }
  if (isolated_rails.empty()) {
    return;
  }

  std::string repair_layer_name = getRepairStripeLayerName();
  std::string top_layer_name = getRepairTopLayerName(repair_layer_name);
  int32_t best_order = INT32_MAX;
  for (const PGStripe& stripe : FPDM.getConfig().pg_stripe_list) {
    const auto* layer = findRoutingLayer(stripe.get_layer_name());
    if (layer == nullptr || layer->get_prefer_direction() != Direction::kVertical || layer->get_order() >= best_order
        || std::none_of(isolated_rails.begin(), isolated_rails.end(),
                        [&](const auto& rail_layer) { return isLayerPairConfigured(rail_layer, layer->get_name()); })) {
      continue;
    }
    const RoutingLayer* top = nullptr;
    for (const auto& supply : supplied_stripes) {
      const auto* target = findRoutingLayer(supply);
      if (target != nullptr && (top == nullptr || target->get_order() > top->get_order()) && isLayerPairConfigured(layer->get_name(), supply)) {
        top = target;
      }
    }
    if (top != nullptr) {
      best_order = layer->get_order();
      repair_layer_name = layer->get_name();
      top_layer_name = top->get_name();
    }
  }
  int32_t repair_width = getRepairStripeWidth(repair_layer_name);
  RoutingLayer* repair_layer = findRoutingLayer(repair_layer_name);
  if (repair_layer_name.empty() || top_layer_name.empty() || repair_width <= 0 || repair_layer == nullptr) {
    return;
  }

  auto group_list = buildRepairGroupList(repair_width, repair_layer_name, supplied);
  if (group_list.empty()) {
    return;
  }
  auto& database = FPDM.getDatabase();
  const bool technology_rules = hasTechnologyViaRules();
  PGGeometryIndex repair_geometry(10 * database.get_micron_dbu());
  RepairObstacles obstacles;
  for (auto& segment : database.get_pg_segment_list()) {
    const auto net_it = database.get_pg_net_name_to_idx_map().find(segment.get_net_name());
    const int32_t net_id = net_it == database.get_pg_net_name_to_idx_map().end() ? -1 : net_it->second;
    if (segment.is_line() && segment.get_layer_name() == repair_layer_name) {
      const PlanarRect rect = wireRect(segment);
      repair_geometry.add(repair_layer_name, rect, net_id);
      obstacles.emplace_back(net_id, rect);
    } else if (segment.get_type() == PGSegmentType::kVia) {
      for (const auto& shape : viaLayerShapes(segment, technology_rules)) {
        if (shape.get_layer_name() == repair_layer_name) {
          repair_geometry.add(repair_layer_name, shape, net_id);
          obstacles.emplace_back(net_id, shape);
        }
      }
    }
  }
  SupplyStripes supplies;
  for (size_t index = 0; index < segments.size(); ++index) {
    const auto& stripe = segments[index];
    if (supplied[index] && stripe.get_type() == PGSegmentType::kStripe && stripe.get_layer_name() == top_layer_name && stripe.is_horizontal()) {
      supplies[stripe.get_net_name()].push_back(wireRect(stripe));
    }
  }
  for (PGRepairGroup& group : group_list) {
    buildRepairCandidateList(group, repair_layer_name, top_layer_name, repair_width, supplies, repair_geometry, obstacles);
  }
  const int32_t spacing
      = std::max(repair_layer->get_spacing(), FPI.getRoutingLayerSpacing(repair_layer_name, repair_width, FPDM.getDatabase().get_core().get_height()));
  // Plan competing nets together before publishing any new stripe.
  while (true) {
    for (PGRepairGroup& group : group_list) {
      group.set_selected_idx(-1);
    }
    std::set<int32_t> split_group_idx_set;
    for (const std::vector<int32_t>& group_idx_list : buildRepairComponentList(group_list, spacing)) {
      if (!selectRepairCandidateList(group_list, group_idx_list, spacing)) {
        for (int32_t group_idx : group_idx_list) {
          if (group_list[group_idx].get_rail_rect_list().size() > 1) {
            split_group_idx_set.insert(group_idx);
          }
        }
      }
    }
    if (split_group_idx_set.empty()) {
      break;
    }
    // A shared corridor is only an optimization; individual rails may need different repair positions.
    splitRepairGroupList(group_list, split_group_idx_set, repair_layer_name, top_layer_name, repair_width, supplies, repair_geometry, obstacles);
  }
  for (PGRepairGroup& group : group_list) {
    if (group.get_selected_idx() < 0) {
      FPLOG.warn(Loc::current(), "Failed to jointly repair isolated PDN rails for net '", group.get_net_name(), "' at x=[", group.get_rail_rect().get_ll_x(),
                 ", ", group.get_rail_rect().get_ur_x(), "].");
      continue;
    }
    PGSegment& candidate = group.get_candidate_list()[group.get_selected_idx()];
    candidate.set_generated(true);
    candidate.mark_rail_repair();
    FPDM.getDatabase().get_pg_segment_list().push_back(candidate);
  }
  buildLayerConnect(pg_model);
}

std::string PDNGenerator::getRepairStripeLayerName()
{
  std::string repair_layer_name;
  int32_t repair_layer_order = INT32_MAX;
  for (const PGStripe& pg_stripe : FPDM.getConfig().pg_stripe_list) {
    RoutingLayer* routing_layer = findRoutingLayer(pg_stripe.get_layer_name());
    if (routing_layer == nullptr || routing_layer->get_prefer_direction() != Direction::kVertical) {
      continue;
    }
    if (routing_layer->get_order() < repair_layer_order) {
      repair_layer_order = routing_layer->get_order();
      repair_layer_name = routing_layer->get_name();
    }
  }
  if (repair_layer_name.empty()) {
    for (const PGStripe& pg_stripe : FPDM.getConfig().pg_stripe_list) {
      RoutingLayer* routing_layer = findRoutingLayer(pg_stripe.get_layer_name());
      if (routing_layer == nullptr) {
        continue;
      }
      if (routing_layer->get_order() < repair_layer_order) {
        repair_layer_order = routing_layer->get_order();
        repair_layer_name = routing_layer->get_name();
      }
    }
  }
  return repair_layer_name;
}

std::string PDNGenerator::getRepairTopLayerName(const std::string& repair_layer_name)
{
  RoutingLayer* repair_layer = findRoutingLayer(repair_layer_name);
  if (repair_layer == nullptr) {
    return "";
  }
  std::string top_layer_name;
  int32_t top_layer_order = -1;
  for (const PGStripe& pg_stripe : FPDM.getConfig().pg_stripe_list) {
    RoutingLayer* routing_layer = findRoutingLayer(pg_stripe.get_layer_name());
    if (routing_layer == nullptr || routing_layer->get_order() <= repair_layer->get_order() || routing_layer->get_prefer_direction() != Direction::kHorizontal
        || !isLayerPairConfigured(repair_layer_name, routing_layer->get_name())) {
      continue;
    }
    if (routing_layer->get_order() > top_layer_order) {
      top_layer_order = routing_layer->get_order();
      top_layer_name = routing_layer->get_name();
    }
  }
  if (top_layer_name.empty()) {
    for (const PGStripe& pg_stripe : FPDM.getConfig().pg_stripe_list) {
      RoutingLayer* routing_layer = findRoutingLayer(pg_stripe.get_layer_name());
      if (routing_layer == nullptr || routing_layer->get_order() <= repair_layer->get_order()
          || !isLayerPairConfigured(repair_layer_name, routing_layer->get_name())) {
        continue;
      }
      if (routing_layer->get_order() > top_layer_order) {
        top_layer_order = routing_layer->get_order();
        top_layer_name = routing_layer->get_name();
      }
    }
  }
  return top_layer_name;
}

bool PDNGenerator::isLayerPairConfigured(const std::string& first_layer_name, const std::string& second_layer_name) const
{
  for (const PGLayerPair& layer_pair : FPDM.getConfig().pg_layer_pair_list) {
    if ((layer_pair.get_first_layer_name() == first_layer_name && layer_pair.get_second_layer_name() == second_layer_name)
        || (layer_pair.get_first_layer_name() == second_layer_name && layer_pair.get_second_layer_name() == first_layer_name)) {
      return true;
    }
  }
  return false;
}

int32_t PDNGenerator::getRepairStripeWidth(const std::string& layer_name)
{
  int32_t micron_dbu = FPDM.getDatabase().get_micron_dbu();
  for (const PGStripe& pg_stripe : FPDM.getConfig().pg_stripe_list) {
    if (pg_stripe.get_layer_name() != layer_name) {
      continue;
    }
    int32_t width = FPUTIL.transMicronToDBU(pg_stripe.get_width_micron(), micron_dbu);
    if (width > 0) {
      const int32_t grid = std::max(1, FPDM.getDatabase().get_manufacture_grid());
      return grid > 1 ? FPUTIL.alignUp(width, 2 * grid) : width;
    }
  }
  RoutingLayer* routing_layer = findRoutingLayer(layer_name);
  return routing_layer == nullptr ? 0 : std::max(routing_layer->get_min_width(), 1);
}

std::vector<PGRepairGroup> PDNGenerator::buildRepairGroupList(int32_t repair_width, const std::string& repair_layer, const std::vector<bool>& supplied)
{
  Database& database = FPDM.getDatabase();
  int32_t max_group_gap = 20 * std::max(1, database.get_micron_dbu());
  const auto& segments = database.get_pg_segment_list();
  std::vector<PGRepairGroup> group_list;
  for (PGNet& pg_net : database.get_pg_net_list()) {
    std::vector<const PGSegment*> isolated_rail_list;
    for (size_t index = 0; index < segments.size(); ++index) {
      const auto& rail = segments[index];
      if (!supplied[index] && rail.get_type() == PGSegmentType::kFollowPin && rail.is_horizontal() && rail.get_net_name() == pg_net.get_name()
          && isLayerPairConfigured(rail.get_layer_name(), repair_layer)
          && viaFits(rail.get_layer_name(), repair_layer, 2 * (repair_width / 2), rail.get_ur_y() - rail.get_ll_y())) {
        isolated_rail_list.push_back(&rail);
      }
    }

    std::sort(isolated_rail_list.begin(), isolated_rail_list.end(), [](const PGSegment* first, const PGSegment* second) {
      if (first->get_ll_x() != second->get_ll_x()) {
        return first->get_ll_x() < second->get_ll_x();
      }
      return first->get_ll_y() < second->get_ll_y();
    });

    std::vector<PGRepairGroup> net_group_list;
    for (const PGSegment* rail : isolated_rail_list) {
      PlanarRect rail_rect = wireRect(*rail);
      bool merged = false;
      for (PGRepairGroup& group : net_group_list) {
        PlanarRect& group_rect = group.get_rail_rect();
        int32_t ll_x = std::max(group_rect.get_ll_x(), rail_rect.get_ll_x());
        int32_t ur_x = std::min(group_rect.get_ur_x(), rail_rect.get_ur_x());
        if (ur_x - ll_x >= repair_width && rail_rect.get_ll_y() <= group_rect.get_ur_y() + max_group_gap
            && group_rect.get_ll_y() <= rail_rect.get_ur_y() + max_group_gap) {
          // A straight repair must fit every rail, not just their bounding union.
          group.set_rail_rect(
              PlanarRect(ll_x, std::min(group_rect.get_ll_y(), rail_rect.get_ll_y()), ur_x, std::max(group_rect.get_ur_y(), rail_rect.get_ur_y())));
          group.get_rail_rect_list().push_back(rail_rect);
          merged = true;
          break;
        }
      }
      if (!merged) {
        PGRepairGroup group;
        group.set_net_name(pg_net.get_name());
        group.set_rail_rect(rail_rect);
        group.get_rail_rect_list().push_back(rail_rect);
        net_group_list.push_back(group);
      }
    }
    group_list.insert(group_list.end(), net_group_list.begin(), net_group_list.end());
  }
  std::sort(group_list.begin(), group_list.end(), [](const PGRepairGroup& first, const PGRepairGroup& second) {
    if (first.get_net_name() != second.get_net_name()) {
      return first.get_net_name() < second.get_net_name();
    }
    if (first.get_rail_rect().get_ll_x() != second.get_rail_rect().get_ll_x()) {
      return first.get_rail_rect().get_ll_x() < second.get_rail_rect().get_ll_x();
    }
    return first.get_rail_rect().get_ll_y() < second.get_rail_rect().get_ll_y();
  });
  return group_list;
}

void PDNGenerator::buildRepairCandidateList(PGRepairGroup& group, const std::string& repair_layer_name, const std::string& top_layer_name, int32_t repair_width,
                                            const SupplyStripes& supplies, const PGGeometryIndex& repair_geometry, const RepairObstacles& obstacles,
                                            const std::vector<int32_t>& inherited_x_list)
{
  Database& database = FPDM.getDatabase();
  RoutingLayer& layer = *findRoutingLayer(repair_layer_name);
  PlanarRect& rail_rect = group.get_rail_rect();
  group.get_candidate_list().clear();
  int32_t grid = std::max(1, database.get_manufacture_grid());
  int32_t min_x = FPUTIL.alignUp(rail_rect.get_ll_x() + repair_width / 2, grid);
  int32_t max_x = FPUTIL.alignDown(rail_rect.get_ur_x() - repair_width / 2, grid);
  const auto targets = supplies.find(group.get_net_name());
  if (min_x > max_x || targets == supplies.end()) {
    return;
  }

  int32_t center_x = FPUTIL.alignDown((min_x + max_x) / 2, grid);
  const int32_t max_spacing = std::max(layer.get_spacing(), FPI.getRoutingLayerSpacing(repair_layer_name, repair_width, database.get_core().get_height()));
  int32_t step = FPUTIL.alignUp(repair_width + max_spacing, grid);
  std::vector<int32_t> x_list{center_x, min_x, max_x};
  auto add_x = [&](int32_t x) {
    if (min_x <= x && x <= max_x && x % grid == 0) {
      x_list.push_back(x);
    }
  };
  for (const auto& target : targets->second) {
    add_x(FPUTIL.alignUp(target.get_ll_x(), grid));
    add_x(FPUTIL.alignDown(target.get_ur_x(), grid));
    add_x(FPUTIL.alignUp(target.get_ll_x() + repair_width / 2, grid));
    add_x(FPUTIL.alignDown(target.get_ur_x() - repair_width / 2, grid));
  }
  for (int32_t x : inherited_x_list) {
    add_x(x);
  }
  for (auto* macro : _placed_macro_list) {
    if (getMacroTopLayerOrder(*macro) >= layer.get_order()) {
      const PlanarRect rect
          = getMacroPGBlockageRect(*macro, FPI.getRoutingLayerSpacing(layer.get_name(), repair_width, FPDM.getDatabase().get_core().get_height()));
      add_x(FPUTIL.alignDown(rect.get_ll_x() - repair_width / 2, grid));
      add_x(FPUTIL.alignUp(rect.get_ur_x() + repair_width / 2, grid));
    }
  }
  for (int32_t offset = 0; offset <= max_x - min_x; offset += step) {
    x_list.push_back(min_x + offset);
    x_list.push_back(max_x - offset);
  }
  // Include clearance boundaries so narrow legal slots do not depend on the sampling pitch.
  auto add_clearance_edges = [&](const PlanarRect& rect) {
    add_x(FPUTIL.alignDown(rect.get_ll_x() - max_spacing - repair_width / 2, grid));
    add_x(FPUTIL.alignUp(rect.get_ur_x() + max_spacing + repair_width / 2, grid));
  };
  const int32_t group_net_id = database.get_pg_net_name_to_idx_map().at(group.get_net_name());
  for (const auto& [obs_net_id, rect] : obstacles) {
    if (obs_net_id != group_net_id) {
      add_clearance_edges(rect);
    }
  }
  for (int32_t x = min_x; x <= max_x; x += FPUTIL.alignUp(repair_width, grid)) {
    x_list.push_back(x);
  }
  int32_t track_pitch = layer.get_prefer_track_pitch();
  if (track_pitch > 0) {
    int32_t start_x = layer.get_prefer_track_offset() + FPUTIL.alignUp(min_x - layer.get_prefer_track_offset(), track_pitch);
    for (int32_t x = start_x; x <= max_x; x += track_pitch) {
      if (x % grid == 0) {
        x_list.push_back(x);
      }
    }
  }
  std::sort(x_list.begin(), x_list.end(), [center_x](int32_t first, int32_t second) {
    if (std::abs(first - center_x) != std::abs(second - center_x)) {
      return std::abs(first - center_x) < std::abs(second - center_x);
    }
    return first < second;
  });
  x_list.erase(std::unique(x_list.begin(), x_list.end()), x_list.end());

  for (int32_t x : x_list) {
    std::set<std::pair<int32_t, int32_t>> spans;
    for (const auto& target : targets->second) {
      const int32_t y1 = std::min(rail_rect.get_ll_y(), target.get_ll_y());
      const int32_t y2 = std::max(rail_rect.get_ur_y(), target.get_ur_y());
      const int32_t overlap_width = std::min(x + repair_width / 2, target.get_ur_x()) - std::max(x - repair_width / 2, target.get_ll_x());
      if (viaFits(repair_layer_name, top_layer_name, overlap_width, target.get_height())) {
        spans.emplace(y2 - y1, y1);
      }
    }
    for (const auto& [length, y1] : spans) {
      const int32_t y2 = y1 + length;
      if (!isRepairSegmentLegal(group.get_net_name(), repair_layer_name, repair_width, x, y1, y2, &repair_geometry)) {
        continue;
      }
      auto& candidates = group.get_candidate_list();
      if (std::any_of(candidates.begin(), candidates.end(),
                      [&](const PGSegment& existing) { return existing.get_start_x() == x && y1 <= existing.get_start_y() && existing.get_end_y() <= y2; })) {
        continue;
      }
      PGSegment& candidate = candidates.emplace_back();
      candidate.set_net_name(group.get_net_name());
      candidate.set_layer_name(repair_layer_name);
      candidate.set_type(PGSegmentType::kStripe);
      candidate.set_width(repair_width);
      candidate.set_start_coord(x, y1);
      candidate.set_end_coord(x, y2);
    }
  }
}

bool PDNGenerator::isRepairSegmentLegal(const std::string& net_name, const std::string& layer_name, int32_t width, int32_t x, int32_t y1, int32_t y2,
                                        const PGGeometryIndex* repair_geometry)
{
  if (y1 == y2 || width <= 0) {
    return false;
  }
  if (!getMacroBlockageIntervalList(layer_name, width, x, y1, x, y2).empty()) {
    return false;
  }
  RoutingLayer* routing_layer = findRoutingLayer(layer_name);
  const int32_t spacing
      = std::max(routing_layer == nullptr ? 0 : routing_layer->get_spacing(), FPI.getRoutingLayerSpacing(layer_name, width, std::abs(y2 - y1)));
  const PlanarRect repair_rect(x - width / 2, std::min(y1, y2), x + width / 2, std::max(y1, y2));
  auto& database = FPDM.getDatabase();
  if (repair_geometry != nullptr) {
    const auto net_it = database.get_pg_net_name_to_idx_map().find(net_name);
    const int32_t net_id = net_it == database.get_pg_net_name_to_idx_map().end() ? -2 : net_it->second;
    return repair_geometry->clear(layer_name, repair_rect, net_id, spacing);
  }
  const bool technology_rules = hasTechnologyViaRules();
  for (auto& segment : database.get_pg_segment_list()) {
    if (segment.get_net_name() == net_name) {
      continue;
    }
    if (segment.is_line() && segment.get_layer_name() == layer_name && isRepairRectConflict(repair_rect, wireRect(segment), spacing)) {
      return false;
    }
    if (segment.get_type() == PGSegmentType::kVia) {
      for (const auto& shape : viaLayerShapes(segment, technology_rules)) {
        if (shape.get_layer_name() == layer_name && isRepairRectConflict(repair_rect, shape, spacing)) {
          return false;
        }
      }
    }
  }
  return true;
}

std::vector<std::vector<int32_t>> PDNGenerator::buildRepairComponentList(const std::vector<PGRepairGroup>& group_list, int32_t spacing)
{
  PGConnectivity connectivity(static_cast<int32_t>(group_list.size()));
  std::vector<PlanarRect> bounds;
  for (const PGRepairGroup& group : group_list) {
    PlanarRect rect = group.get_rail_rect();
    for (const PGSegment& candidate : group.get_candidate_list()) {
      rect.set_rect(std::min(rect.get_ll_x(), candidate.get_ll_x()), std::min(rect.get_ll_y(), candidate.get_ll_y()),
                    std::max(rect.get_ur_x(), candidate.get_ur_x()), std::max(rect.get_ur_y(), candidate.get_ur_y()));
    }
    bounds.push_back(rect);
  }
  for (int32_t first = 0; first < static_cast<int32_t>(group_list.size()); first++) {
    for (int32_t second = first + 1; second < static_cast<int32_t>(group_list.size()); second++) {
      if (group_list[first].get_net_name() != group_list[second].get_net_name() && isRepairRectConflict(bounds[first], bounds[second], spacing)) {
        connectivity.connect(first, second);
      }
    }
  }
  std::map<int32_t, std::vector<int32_t>> component_map;
  for (int32_t idx = 0; idx < static_cast<int32_t>(group_list.size()); idx++) {
    component_map[connectivity.getRoot(idx)].push_back(idx);
  }
  std::vector<std::vector<int32_t>> component_list;
  for (auto& [root, group_idx_list] : component_map) {
    component_list.push_back(std::move(group_idx_list));
  }
  return component_list;
}

bool PDNGenerator::isRepairRectConflict(const PlanarRect& first, const PlanarRect& second, int32_t spacing)
{
  return first.get_ll_x() < second.get_ur_x() + spacing && second.get_ll_x() < first.get_ur_x() + spacing && first.get_ll_y() < second.get_ur_y() + spacing
         && second.get_ll_y() < first.get_ur_y() + spacing;
}

bool PDNGenerator::selectRepairCandidateList(std::vector<PGRepairGroup>& group_list, const std::vector<int32_t>& group_idx_list, int32_t spacing)
{
  int32_t next_idx = -1;
  std::vector<int32_t> next_candidate_list;
  // Forward checking avoids committing a stripe that leaves another net no legal candidate.
  for (int32_t group_idx : group_idx_list) {
    PGRepairGroup& group = group_list[group_idx];
    if (group.get_selected_idx() >= 0) {
      continue;
    }
    std::vector<int32_t> candidate_list;
    for (int32_t idx = 0; idx < static_cast<int32_t>(group.get_candidate_list().size()); idx++) {
      if (isRepairCandidateCompatible(group.get_candidate_list()[idx], group_list, group_idx_list, spacing)) {
        candidate_list.push_back(idx);
      }
    }
    if (candidate_list.empty()) {
      return false;
    }
    if (next_idx < 0 || candidate_list.size() < next_candidate_list.size()) {
      next_idx = group_idx;
      next_candidate_list = std::move(candidate_list);
    }
  }
  if (next_idx < 0) {
    return true;
  }
  PGRepairGroup& next = group_list[next_idx];
  for (int32_t candidate_idx : next_candidate_list) {
    next.set_selected_idx(candidate_idx);
    if (selectRepairCandidateList(group_list, group_idx_list, spacing)) {
      return true;
    }
    next.set_selected_idx(-1);
  }
  return false;
}

bool PDNGenerator::isRepairCandidateCompatible(const PGSegment& candidate, const std::vector<PGRepairGroup>& group_list,
                                               const std::vector<int32_t>& group_idx_list, int32_t spacing)
{
  for (int32_t group_idx : group_idx_list) {
    const PGRepairGroup& group = group_list[group_idx];
    if (group.get_selected_idx() < 0 || group.get_net_name() == candidate.get_net_name()) {
      continue;
    }
    if (isRepairRectConflict(wireRect(candidate), wireRect(group.get_candidate_list()[group.get_selected_idx()]), spacing)) {
      return false;
    }
  }
  return true;
}

void PDNGenerator::splitRepairGroupList(std::vector<PGRepairGroup>& group_list, const std::set<int32_t>& split_group_idx_set,
                                        const std::string& repair_layer_name, const std::string& top_layer_name, int32_t repair_width,
                                        const SupplyStripes& supplies, const PGGeometryIndex& repair_geometry, const RepairObstacles& obstacles)
{
  std::vector<PGRepairGroup> split_group_list;
  for (int32_t group_idx = 0; group_idx < static_cast<int32_t>(group_list.size()); group_idx++) {
    PGRepairGroup& group = group_list[group_idx];
    if (!split_group_idx_set.contains(group_idx)) {
      split_group_list.push_back(std::move(group));
      continue;
    }
    std::vector<int32_t> inherited_x_list;
    for (const PGSegment& candidate : group.get_candidate_list()) {
      inherited_x_list.push_back(candidate.get_start_x());
    }
    for (const PlanarRect& rail_rect : group.get_rail_rect_list()) {
      PGRepairGroup split_group;
      split_group.set_net_name(group.get_net_name());
      split_group.set_rail_rect(rail_rect);
      split_group.get_rail_rect_list().push_back(rail_rect);
      buildRepairCandidateList(split_group, repair_layer_name, top_layer_name, repair_width, supplies, repair_geometry, obstacles, inherited_x_list);
      split_group_list.push_back(std::move(split_group));
    }
  }
  group_list = std::move(split_group_list);
}

}  // namespace ifp

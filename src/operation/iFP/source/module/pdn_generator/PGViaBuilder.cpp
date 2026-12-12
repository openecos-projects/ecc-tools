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
#include "Monitor.hpp"
#include "PDNGenerator.hpp"
#include "PGGeometry.hpp"
#include "Utility.hpp"

namespace ifp {

bool PDNGenerator::viaClearsGeometry(PGSegment& via, const PGGeometryIndex& geometry, int32_t net, bool technology_rules)
{
  const auto shapes = viaLayerShapes(via, technology_rules);
  return !shapes.empty() && std::all_of(shapes.begin(), shapes.end(), [&](const auto& shape) {
    const auto* layer = findRoutingLayer(shape.get_layer_name());
    const int32_t spacing = layer == nullptr
                                ? 0
                                : std::max(layer->get_spacing(), FPI.getRoutingLayerSpacing(layer->get_name(), std::min(shape.get_width(), shape.get_height()),
                                                                                            std::max(shape.get_width(), shape.get_height())));
    return geometry.clear(shape.get_layer_name(), shape, net, spacing);
  });
}

void PDNGenerator::mergeOverlappingViaStacks()
{
  Database& database = FPDM.getDatabase();
  std::vector<PGSegment>& segments = database.get_pg_segment_list();
  const int32_t mfg_grid = std::max(1, database.get_manufacture_grid());

  using ViaKey = std::tuple<std::string, std::string, std::string, std::string>;
  std::map<ViaKey, std::vector<size_t>> groups;
  for (size_t index = 0; index < segments.size(); ++index) {
    const PGSegment& segment = segments[index];
    if (segment.get_type() != PGSegmentType::kVia || !segment.get_generated() || segment.is_macro_pin_via() || segment.get_via_width() <= 0
        || segment.get_via_height() <= 0 || !database.get_pg_net_name_to_idx_map().contains(segment.get_net_name())) {
      continue;
    }
    groups[{segment.get_net_name(), segment.get_bottom_layer_name(), segment.get_top_layer_name(), segment.get_cut_layer_name()}].push_back(index);
  }

  if (std::none_of(groups.begin(), groups.end(), [](const auto& group) { return group.second.size() > 1; })) {
    return;
  }

  std::vector<bool> removed(segments.size(), false);
  int32_t merged_count = 0;
  const bool technology_rules = hasTechnologyViaRules();
  const int32_t bin_size = 10 * database.get_micron_dbu();
  PGGeometryIndex geometry(bin_size), landings(bin_size);
  indexPlacedInstanceGeometry(geometry, database);
  for (size_t i = 0; i < segments.size(); ++i) {
    auto& segment = segments[i];
    const int32_t net = addPGSegmentGeometry(geometry, database, segment, technology_rules);
    if (net >= 0 && segment.is_line()) {
      landings.add(segment.get_layer_name(), wireRect(segment), net, static_cast<int32_t>(i));
    }
  }
  auto contains_x
      = [](const PlanarRect& outer, const PlanarRect& inner) { return outer.get_ll_x() <= inner.get_ll_x() && inner.get_ur_x() <= outer.get_ur_x(); };
  auto contains_y
      = [](const PlanarRect& outer, const PlanarRect& inner) { return outer.get_ll_y() <= inner.get_ll_y() && inner.get_ur_y() <= outer.get_ur_y(); };
  auto preserves_landings = [&](PGSegment& first, PGSegment& second, PGSegment& merged, int32_t net) {
    const auto first_shapes = viaLayerShapes(first, technology_rules);
    const auto second_shapes = viaLayerShapes(second, technology_rules);
    const auto merged_shapes = viaLayerShapes(merged, technology_rules);
    for (const auto& layer : {merged.get_bottom_layer_name(), merged.get_top_layer_name()}) {
      auto touching_wires = [&](const auto& shapes) {
        std::set<int32_t> wires;
        for (const auto& shape : shapes) {
          if (shape.get_layer_name() == layer) {
            const auto owners = landings.touchingOwners(layer, shape, net);
            wires.insert(owners.begin(), owners.end());
          }
        }
        return wires;
      };
      const auto first_wires = touching_wires(first_shapes);
      const auto second_wires = touching_wires(second_shapes);
      const auto merged_wires = touching_wires(merged_shapes);
      if (!std::includes(merged_wires.begin(), merged_wires.end(), first_wires.begin(), first_wires.end())
          || !std::includes(merged_wires.begin(), merged_wires.end(), second_wires.begin(), second_wires.end())) {
        return false;
      }
      for (int32_t owner : first_wires) {
        if (!second_wires.contains(owner)) {
          continue;
        }
        const auto wire = wireRect(segments[owner]);
        const auto contained = [&](const auto& shapes) {
          return std::all_of(shapes.begin(), shapes.end(),
                             [&](const auto& shape) { return shape.get_layer_name() != layer || (contains_x(wire, shape) && contains_y(wire, shape)); });
        };
        if (contained(first_shapes) && contained(second_shapes) && !contained(merged_shapes)) {
          return false;
        }
      }
    }
    return true;
  };
  auto should_merge = [&](const PlanarRect& first, const PlanarRect& second) {
    const int32_t overlap_x = std::min(first.get_ur_x(), second.get_ur_x()) - std::max(first.get_ll_x(), second.get_ll_x());
    const int32_t overlap_y = std::min(first.get_ur_y(), second.get_ur_y()) - std::max(first.get_ll_y(), second.get_ll_y());
    if (overlap_x <= 0 || overlap_y <= 0) {
      return false;
    }
    return contains_x(first, second) || contains_x(second, first) || contains_y(first, second) || contains_y(second, first);
  };
  auto cell_of = [](int32_t coordinate) {
    constexpr int32_t kCellSize = 2000;
    return coordinate >= 0 ? coordinate / kCellSize : (coordinate + 1) / kCellSize - 1;
  };

  for (auto& [key, indices] : groups) {
    if (indices.size() < 2) {
      continue;
    }
    bool changed = true;
    for (int32_t round = 0; changed && round < 8; ++round) {
      changed = false;
      std::map<std::pair<int32_t, int32_t>, std::vector<size_t>> grid;
      for (size_t index : indices) {
        if (removed[index]) {
          continue;
        }
        const PlanarRect rect = viaFootprint(segments[index]);
        for (int32_t x = cell_of(rect.get_ll_x()); x <= cell_of(rect.get_ur_x()); ++x) {
          for (int32_t y = cell_of(rect.get_ll_y()); y <= cell_of(rect.get_ur_y()); ++y) {
            grid[{x, y}].push_back(index);
          }
        }
      }
      for (auto& [cell, cell_indices] : grid) {
        for (size_t first_pos = 0; first_pos < cell_indices.size(); ++first_pos) {
          const size_t first = cell_indices[first_pos];
          if (removed[first]) {
            continue;
          }
          for (size_t second_pos = first_pos + 1; second_pos < cell_indices.size(); ++second_pos) {
            const size_t second = cell_indices[second_pos];
            if (removed[second] || first == second) {
              continue;
            }
            const PlanarRect first_rect = viaFootprint(segments[first]);
            const PlanarRect second_rect = viaFootprint(segments[second]);
            if (!should_merge(first_rect, second_rect)) {
              continue;
            }
            const PlanarRect merged_rect(std::min(first_rect.get_ll_x(), second_rect.get_ll_x()), std::min(first_rect.get_ll_y(), second_rect.get_ll_y()),
                                         std::max(first_rect.get_ur_x(), second_rect.get_ur_x()), std::max(first_rect.get_ur_y(), second_rect.get_ur_y()));
            const int32_t raw_x = (merged_rect.get_ll_x() + merged_rect.get_ur_x()) / 2;
            const int32_t raw_y = (merged_rect.get_ll_y() + merged_rect.get_ur_y()) / 2;
            const int32_t x = FPUTIL.alignDown(raw_x, mfg_grid);
            const int32_t y = FPUTIL.alignDown(raw_y, mfg_grid);
            const int32_t merged_width = (x == raw_x && mfg_grid <= 1)
                                             ? merged_rect.get_width()
                                             : 2 * FPUTIL.alignUp(std::max(x - merged_rect.get_ll_x(), merged_rect.get_ur_x() - x), mfg_grid);
            const int32_t merged_height = (y == raw_y && mfg_grid <= 1)
                                              ? merged_rect.get_height()
                                              : 2 * FPUTIL.alignUp(std::max(y - merged_rect.get_ll_y(), merged_rect.get_ur_y() - y), mfg_grid);
            PGSegment merged = segments[first];
            merged.set_start_coord(x, y);
            merged.set_end_coord(x, y);
            merged.set_via_width(merged_width);
            merged.set_via_height(merged_height);
            if (segments[second].is_followpin_via()) {
              merged.mark_followpin_via();
            }
            const int32_t net = database.get_pg_net_name_to_idx_map().at(merged.get_net_name());
            if (!viaClearsGeometry(merged, geometry, net, technology_rules) || !preserves_landings(segments[first], segments[second], merged, net)) {
              continue;
            }
            segments[first] = merged;
            addPGSegmentGeometry(geometry, database, segments[first], technology_rules);
            removed[second] = true;
            ++merged_count;
            changed = true;
          }
        }
      }
    }
  }

  if (merged_count == 0) {
    return;
  }
  std::vector<PGSegment> kept;
  kept.reserve(segments.size() - merged_count);
  for (size_t index = 0; index < segments.size(); ++index) {
    if (!removed[index]) {
      kept.push_back(std::move(segments[index]));
    }
  }
  segments = std::move(kept);
  FPI.resetPGViaAdjustment();
  FPLOG.info(Loc::current(), "Merged ", merged_count, " overlapping PG via stack(s).");
}

void PDNGenerator::initPowerLayerPair(PGModel& pg_model)
{
  std::map<int32_t, std::string> stripe_layer_map;
  for (PGSegment& pg_segment : FPDM.getDatabase().get_pg_segment_list()) {
    if (pg_segment.get_type() != PGSegmentType::kStripe) {
      continue;
    }
    RoutingLayer* routing_layer = findRoutingLayer(pg_segment.get_layer_name());
    if (routing_layer != nullptr) {
      stripe_layer_map[routing_layer->get_order()] = routing_layer->get_name();
    }
  }
  if (stripe_layer_map.size() < 2) {
    return;
  }
  std::map<int32_t, std::string>::reverse_iterator layer_iter = stripe_layer_map.rbegin();
  pg_model.get_power_layer_pair().set_second_layer_name(layer_iter->second);
  layer_iter++;
  pg_model.get_power_layer_pair().set_first_layer_name(layer_iter->second);
}

void PDNGenerator::buildLayerConnect(PGModel& pg_model)
{
  Monitor monitor;
  FPLOG.info(Loc::current(), "Starting...");

  Database& database = FPDM.getDatabase();
  // Index line segments once.  Store indices: addViaSegment() appends vias to
  // the same vector, so raw pointers could be invalidated by reallocation.
  auto& pg_segments = database.get_pg_segment_list();
  std::map<std::pair<std::string, std::string>, std::vector<size_t>> by_net_layer;
  for (size_t index = 0; index < pg_segments.size(); ++index) {
    const PGSegment& segment = pg_segments[index];
    if (!segment.is_line()) {
      continue;
    }
    // IO-core connections are closed on their own pin layer.  Inserting a via
    // at every IOWIRE crossing with another PG layer would create redundant,
    // tightly packed via arrays along the core boundary.  Layer-change IO
    // connections are handled explicitly in buildIOCoreConnect().
    if (segment.get_type() == PGSegmentType::kIoWire) {
      continue;
    }
    by_net_layer[{segment.get_net_name(), segment.get_layer_name()}].push_back(index);
  }

  const bool technology_rules = hasTechnologyViaRules();
  PGGeometryIndex geometry(10 * database.get_micron_dbu());
  indexPlacedInstanceGeometry(geometry, database);
  for (auto& segment : pg_segments) {
    addPGSegmentGeometry(geometry, database, segment, technology_rules);
  }

  const int32_t grid = std::max(1, database.get_manufacture_grid());
  std::set<std::pair<std::string, std::string>> seen_pairs;
  for (const PGLayerPair& pg_layer_pair : FPDM.getConfig().pg_layer_pair_list) {
    RoutingLayer* first_layer = findRoutingLayer(pg_layer_pair.get_first_layer_name());
    RoutingLayer* second_layer = findRoutingLayer(pg_layer_pair.get_second_layer_name());
    if (first_layer == nullptr || second_layer == nullptr || first_layer->get_prefer_direction() == second_layer->get_prefer_direction()) {
      continue;
    }
    RoutingLayer* bottom_layer = first_layer;
    RoutingLayer* top_layer = second_layer;
    if (top_layer->get_order() < bottom_layer->get_order()) {
      std::swap(bottom_layer, top_layer);
    }
    const std::string bottom_name = bottom_layer->get_name();
    const std::string top_name = top_layer->get_name();
    if (!seen_pairs.insert({bottom_name, top_name}).second) {
      continue;
    }
    const auto [min_width, min_height] = FPI.getPGViaMinSize(bottom_name, top_name);

    for (PGNet& pg_net : database.get_pg_net_list()) {
      auto bottom_iter = by_net_layer.find({pg_net.get_name(), bottom_name});
      auto top_iter = by_net_layer.find({pg_net.get_name(), top_name});
      if (bottom_iter == by_net_layer.end() || top_iter == by_net_layer.end()) {
        continue;
      }
      for (size_t bottom_index : bottom_iter->second) {
        const PGSegmentType bottom_type = pg_segments[bottom_index].get_type();
        const bool bottom_followpin = bottom_type == PGSegmentType::kFollowPin;
        const PlanarRect bottom_rect = wireRect(pg_segments[bottom_index]);
        for (size_t top_index : top_iter->second) {
          const bool followpin_crossing = bottom_followpin || pg_segments[top_index].get_type() == PGSegmentType::kFollowPin;
          const PlanarRect top_rect = wireRect(pg_segments[top_index]);
          const PlanarRect overlap_rect = getOverlapRect(bottom_rect, top_rect);
          if (overlap_rect.get_width() <= 0 || overlap_rect.get_height() <= 0) {
            continue;
          }
          std::optional<ContainedViaLanding> landing;
          if (min_width > 0 && min_height > 0) {
            landing = fitLayerCrossingVia(bottom_name, bottom_rect, top_name, top_rect, overlap_rect, min_width, min_height, grid, followpin_crossing);
            if (!landing && !followpin_crossing) {
              ++_rejected_via_count;
              continue;
            }
          }
          if (!landing) {
            const auto x
                = gridCoordinateInside(std::midpoint(overlap_rect.get_ll_x(), overlap_rect.get_ur_x()), overlap_rect.get_ll_x(), overlap_rect.get_ur_x(), grid);
            const auto y
                = gridCoordinateInside(std::midpoint(overlap_rect.get_ll_y(), overlap_rect.get_ur_y()), overlap_rect.get_ll_y(), overlap_rect.get_ur_y(), grid);
            if (!x || !y) {
              ++_rejected_via_count;
              continue;
            }
            landing = ContainedViaLanding{*x, *y, overlap_rect.get_width(), overlap_rect.get_height()};
          }
          const size_t before = pg_segments.size();
          addViaSegment(pg_model, pg_net.get_name(), bottom_name, top_name, "", landing->x, landing->y, landing->width, landing->height, followpin_crossing,
                        &geometry, technology_rules);
          if (pg_segments.size() != before) {
            addPGSegmentGeometry(geometry, database, pg_segments.back(), technology_rules);
          }
        }
      }
    }
  }

  FPLOG.info(Loc::current(), "Completed", monitor.getStatsInfo());
}

bool PDNGenerator::addViaSegment(PGModel& pg_model, std::string net_name, std::string bottom_layer_name, std::string top_layer_name, std::string cut_layer_name,
                                 int32_t x, int32_t y, int32_t width, int32_t height, bool is_followpin_via, const PGGeometryIndex* geometry,
                                 bool technology_rules)
{
  // The overlap of a narrow rail and a stripe is often smaller than the
  // minimum via cut.  Grow only the deficient axis; the via metal itself is
  // the cut array plus each layer's LEF enclosure, not the full overlap.
  PGSegment pg_segment;
  pg_segment.set_bottom_layer_name(bottom_layer_name);
  pg_segment.set_top_layer_name(top_layer_name);
  pg_segment.set_cut_layer_name(cut_layer_name);
  if (is_followpin_via) {
    pg_segment.mark_followpin_via();
  }
  const int32_t grid = std::max(1, FPDM.getDatabase().get_manufacture_grid());
  x = FPUTIL.alignDown(x, grid);
  y = FPUTIL.alignDown(y, grid);
  pg_segment.set_start_coord(x, y);
  pg_segment.set_end_coord(x, y);
  if (!fitVia(pg_segment, width, height)) {
    FPLOG.warn(Loc::current(), "Rejected PG via ", bottom_layer_name, " -> ", top_layer_name, " net=", net_name, " at (", x, ",", y, ") size ", width, "x",
               height, ".");
    ++_rejected_via_count;
    return false;
  }
  const int32_t via_width = pg_segment.get_via_width();
  const int32_t via_height = pg_segment.get_via_height();
  if (via_width > width || via_height > height) {
    ++_grown_via_counts[{bottom_layer_name, top_layer_name}];
  }
  std::string via_key = FPUTIL.getString(net_name, "|", bottom_layer_name, "|", top_layer_name, "|", cut_layer_name, "|", x, "|", y, "|", via_width, "|",
                                         via_height, "|", is_followpin_via);
  if (pg_model.get_via_key_set().contains(via_key)) {
    return true;
  }

  pg_segment.set_net_name(net_name);
  pg_segment.set_type(PGSegmentType::kVia);
  pg_segment.set_generated(true);
  if (geometry != nullptr && !viaClearsGeometry(pg_segment, *geometry, FPDM.getDatabase().get_pg_net_name_to_idx_map().at(net_name), technology_rules)) {
    ++_rejected_via_count;
    return false;
  }
  pg_model.get_via_key_set().insert(via_key);
  FPDM.getDatabase().get_pg_segment_list().push_back(pg_segment);
  return true;
}

}  // namespace ifp

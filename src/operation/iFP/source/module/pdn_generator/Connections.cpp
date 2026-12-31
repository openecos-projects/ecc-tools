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

#include <array>
#include <cmath>
#include <fstream>
#include <iomanip>
#include <limits>
#include <numeric>
#include <queue>
#include <sstream>

#include "DataManager.hpp"
#include "FPInterface.hpp"
#include "IOCoreTasks.hpp"
#include "Logger.hpp"
#include "Monitor.hpp"
#include "PDNGenerator.hpp"
#include "PGGeometry.hpp"
#include "Utility.hpp"

namespace ifp {

bool PDNGenerator::viaClearsGeometry(PGSegment& via, const PGGeometryIndex& geometry, int32_t net, bool technology_rules,
                                     const PGCutGeometryIndex* cut_geometry, int32_t ignore_group_a, int32_t ignore_group_b)
{
  if (cut_geometry && !viaCutsClear(via, *cut_geometry, net, technology_rules, ignore_group_a, ignore_group_b))
    return false;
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
    if (segment.get_type() != PGSegmentType::kVia || !segment.get_generated() || segment.is_macro_pin_via() || segment.is_mandatory_ring_via()
        || segment.get_via_width() <= 0 || segment.get_via_height() <= 0
        || !database.get_pg_net_name_to_idx_map().contains(segment.get_net_name())) {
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
  PGCutGeometryIndex cut_geometry(database);
  indexPlacedInstanceCutGeometry(cut_geometry, database);
  std::vector<int32_t> active_group(segments.size(), -1);
  int32_t next_group = 0;
  indexPlacedInstanceGeometry(geometry, database);
  for (size_t i = 0; i < segments.size(); ++i) {
    auto& segment = segments[i];
    if (segment.get_type() == PGSegmentType::kVia) {
      active_group[i] = next_group++;
      addPGSegmentCutGeometry(cut_geometry, database, segment, technology_rules, active_group[i]);
    }
    const int32_t net = addPGSegmentGeometry(geometry, database, segment, technology_rules, active_group[i]);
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
      auto contained = [&](int32_t owner, const auto& shapes) {
        const auto wire = wireRect(segments[owner]);
        return std::all_of(shapes.begin(), shapes.end(),
                           [&](const auto& shape) { return shape.get_layer_name() != layer || (contains_x(wire, shape) && contains_y(wire, shape)); });
      };
      // Shifted arrays may have overlapping requested footprints while their
      // actual enclosures sit on separate wires. Never bridge that gap.
      auto covered = [&](const auto& wires, const auto& shapes) {
        return std::any_of(wires.begin(), wires.end(), [&](int32_t owner) { return contained(owner, shapes); });
      };
      if (covered(first_wires, first_shapes) && covered(second_wires, second_shapes) && !covered(merged_wires, merged_shapes))
        return false;
      for (int32_t owner : first_wires) {
        if (second_wires.contains(owner) && contained(owner, first_shapes) && contained(owner, second_shapes) && !contained(owner, merged_shapes)) {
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
            if (!viaClearsGeometry(merged, geometry, net, technology_rules, &cut_geometry, active_group[first], active_group[second])
                || !preserves_landings(segments[first], segments[second], merged, net)) {
              continue;
            }
            cut_geometry.retireGroup(active_group[first]);
            cut_geometry.retireGroup(active_group[second]);
            geometry.retireGroup(active_group[first]);
            geometry.retireGroup(active_group[second]);
            active_group[first] = next_group++;
            segments[first] = merged;
            addPGSegmentCutGeometry(cut_geometry, database, segments[first], technology_rules, active_group[first]);
            addPGSegmentGeometry(geometry, database, segments[first], technology_rules, active_group[first]);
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
  std::map<int32_t, std::string> ring_layer_map;
  for (PGSegment& pg_segment : FPDM.getDatabase().get_pg_segment_list()) {
    if (pg_segment.get_type() != PGSegmentType::kStripe && pg_segment.get_type() != PGSegmentType::kRing) {
      continue;
    }
    RoutingLayer* routing_layer = findRoutingLayer(pg_segment.get_layer_name());
    if (routing_layer != nullptr) {
      if (pg_segment.get_type() == PGSegmentType::kStripe) {
        stripe_layer_map[routing_layer->get_order()] = routing_layer->get_name();
      } else {
        ring_layer_map[routing_layer->get_order()] = routing_layer->get_name();
      }
    }
  }
  const auto& chosen = stripe_layer_map.size() >= 2 ? stripe_layer_map : ring_layer_map;
  if (chosen.size() >= 2) {
    auto layer_iter = chosen.rbegin();
    pg_model.get_power_layer_pair().set_second_layer_name(layer_iter->second);
    ++layer_iter;
    pg_model.get_power_layer_pair().set_first_layer_name(layer_iter->second);
    return;
  }
  // Mixed single-stripe + ring fallback.
  std::map<int32_t, std::string> combined = stripe_layer_map;
  combined.insert(ring_layer_map.begin(), ring_layer_map.end());
  if (combined.size() >= 2) {
    auto layer_iter = combined.rbegin();
    pg_model.get_power_layer_pair().set_second_layer_name(layer_iter->second);
    ++layer_iter;
    pg_model.get_power_layer_pair().set_first_layer_name(layer_iter->second);
  }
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
    // IO-core connections are closed on their own pin layer.  Ring corners and
    // ring-to-mesh attachments are owned exclusively by buildMandatoryRingConnections
    // / connectRingMeshCrossings so ring-side via containment is always enforced.
    if (segment.get_type() == PGSegmentType::kIoWire || segment.get_type() == PGSegmentType::kRing) {
      continue;
    }
    by_net_layer[{segment.get_net_name(), segment.get_layer_name()}].push_back(index);
  }

  const bool technology_rules = hasTechnologyViaRules();
  PGGeometryIndex geometry(10 * database.get_micron_dbu());
  PGCutGeometryIndex cut_geometry(database);
  indexPlacedInstanceGeometry(geometry, database);
  const auto replaced = replacedPGSpecialNetNames(database, FPDM.getConfig(), &pg_model);
  indexRetainedRoutingGeometry(geometry, database, replaced);
  indexPlacedInstanceCutGeometry(cut_geometry, database, &replaced);
  for (auto& segment : pg_segments) {
    addPGSegmentGeometry(geometry, database, segment, technology_rules);
    addPGSegmentCutGeometry(cut_geometry, database, segment, technology_rules);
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
          const int32_t net = database.get_pg_net_name_to_idx_map().at(pg_net.get_name());
          const auto landing = legalLayerCrossing(bottom_name, bottom_rect, top_name, top_rect, overlap_rect, grid, followpin_crossing, cut_geometry, net,
                                                  [&](PGSegment& via) { return viaClearsGeometry(via, geometry, net, technology_rules, &cut_geometry); }, &geometry);
          if (!landing) {
            ++_rejected_via_count;
            continue;
          }
          const size_t before = pg_segments.size();
          addViaSegment(pg_model, pg_net.get_name(), bottom_name, top_name, "", landing->x, landing->y, landing->width, landing->height, followpin_crossing);
          if (pg_segments.size() != before) {
            addPGSegmentGeometry(geometry, database, pg_segments.back(), technology_rules);
            addPGSegmentCutGeometry(cut_geometry, database, pg_segments.back(), technology_rules);
          }
        }
      }
    }
  }

  FPLOG.info(Loc::current(), "Completed", monitor.getStatsInfo());
}

bool PDNGenerator::addViaSegment(PGModel& pg_model, std::string net_name, std::string bottom_layer_name, std::string top_layer_name, std::string cut_layer_name,
                                 int32_t x, int32_t y, int32_t width, int32_t height, bool is_followpin_via, const PGGeometryIndex* geometry,
                                 bool technology_rules, const PGCutGeometryIndex* cut_geometry, int32_t ignore_group_a, int32_t ignore_group_b)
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
  if (geometry || cut_geometry) {
    const int32_t net = FPDM.getDatabase().get_pg_net_name_to_idx_map().at(net_name);
    const bool clear = geometry ? viaClearsGeometry(pg_segment, *geometry, net, technology_rules, cut_geometry, ignore_group_a, ignore_group_b)
                                : viaCutsClear(pg_segment, *cut_geometry, net, technology_rules, ignore_group_a, ignore_group_b);
    if (!clear) {
      ++_rejected_via_count;
      return false;
    }
  }
  pg_model.get_via_key_set().insert(via_key);
  FPDM.getDatabase().get_pg_segment_list().push_back(pg_segment);
  return true;
}

// public

void PDNGenerator::buildMacroConnect(PGModel& pg_model)
{
  Monitor monitor;
  FPLOG.info(Loc::current(), "Starting...");
  auto& database = FPDM.getDatabase();
  auto& config = FPDM.getConfig();
  if (database.get_pg_segment_list().empty()) {
    return;
  }
  // Validate against the geometry that will actually be exported.
  FPI.adjustPGLineSegmentListByViaEnclosure();
  PGGeometryIndex geometry(64 * database.get_micron_dbu());
  PGCutGeometryIndex cut_geometry(database);
  indexPlacedInstanceCutGeometry(cut_geometry, database);
  const auto bindings = pgPinBindings(database);
  const bool technology_rules = hasTechnologyViaRules();
  std::map<std::string, Instance*> instances;
  std::map<std::string, std::vector<InstancePinShape>> placed_shapes;
  indexPlacedInstanceGeometry(geometry, database);
  indexRetainedRoutingGeometry(geometry, database, replacedPGSpecialNetNames(database, config, &pg_model));
  for (auto& instance : database.get_instance_list()) {
    if (!instance.get_placed() || instance.is_delete_instance()) {
      continue;
    }
    const auto master_iter = database.get_cell_master_map().find(instance.get_master_name());
    const CellMaster* master = master_iter == database.get_cell_master_map().end() ? nullptr : &master_iter->second;
    if (!instance.get_macro() && (master == nullptr || (!master->get_pad() && !master->get_pad_filler() && !master->get_corner()))) {
      continue;
    }
    instances[instance.get_name()] = &instance;
    auto& shapes = placed_shapes[instance.get_name()];
    if (master != nullptr) {
      shapes = FPI.getPlacedShapes(instance, master->get_pg_pin_shapes());
    } else {
      // Lightweight PDN fixtures may provide placed macro pin shapes directly
      // without constructing a CellMaster/IDB database.
      shapes = instance.get_pin_shape_list();
    }
  }
  auto access_clear = [&](const std::string& layer, const PlanarRect& rect, int32_t net, const InstancePinShape& pin, int32_t owner) {
    const auto* routing = findRoutingLayer(layer);
    if (!routing) {
      return false;
    }
    const int32_t spacing = std::max(routing->get_spacing(), FPI.getRoutingLayerSpacing(layer, std::min(rect.get_width(), rect.get_height()),
                                                                                       std::max(rect.get_width(), rect.get_height())));
    return geometry.clear(layer, rect, net, spacing, nullptr, owner, nullptr, false, layer == pin.get_layer_name() ? &pin : nullptr);
  };
  std::map<int32_t, std::vector<PGSegment>> targets;
  // A LEF PORT is internally connected. Abutting ports on the same net/layer
  // carry that connection through IO fillers and corners without redundant straps.
  using PortKey = std::tuple<std::string, std::string, int32_t>;
  std::map<PortKey, int32_t> port_ids;
  std::vector<int32_t> parent;
  std::vector<int32_t> port_nets;
  auto root = [&](int32_t node) {
    while (parent[node] != node) {
      parent[node] = parent[parent[node]];
      node = parent[node];
    }
    return node;
  };
  PGGeometryIndex port_geometry(64 * database.get_micron_dbu());
  for (const auto& [instance, shapes] : placed_shapes) {
    for (const auto& shape : shapes) {
      auto binding = bindings.find({instance, shape.get_pin_name()});
      if (binding == bindings.end()) {
        continue;
      }
      auto [entry, inserted] = port_ids.emplace(PortKey{instance, shape.get_pin_name(), shape.get_port_idx()}, parent.size());
      const int32_t id = entry->second;
      if (inserted) {
        parent.push_back(id);
        port_nets.push_back(binding->second);
      }
      for (int32_t neighbor : port_geometry.touching(shape.get_layer_name(), shape)) {
        if (port_nets[neighbor] == port_nets[id]) {
          parent[root(neighbor)] = root(id);
        }
      }
      port_geometry.add(shape.get_layer_name(), shape, id);
    }
  }
  std::set<int32_t> connected_components;
  auto index_segment = [&](PGSegment& segment) {
    addPGSegmentCutGeometry(cut_geometry, database, segment, technology_rules);
    const int32_t net = addPGSegmentGeometry(geometry, database, segment, technology_rules);
    if (net >= 0 && segment.is_line() && segment.get_type() != PGSegmentType::kFollowPin) {
      targets[net].push_back(segment);
    }
  };
  for (auto& segment : database.get_pg_segment_list()) {
    index_segment(segment);
  }
  struct Candidate
  {
    int64_t distance;
    size_t target;
    int32_t width;
    PlanarCoord start;
    PlanarCoord end;
    const InstancePinShape* pin;
    bool operator<(const Candidate& other) const { return distance < other.distance; }
  };
  const int32_t grid = std::max(1, database.get_manufacture_grid());
  auto snap = [&](int32_t value) { return FPUTIL.alignDown(value, grid); };
  std::map<std::pair<std::string, std::string>, int32_t> min_via_cache;
  auto minVia = [&](const std::string& bottom, const std::string& top) {
    const auto key = std::make_pair(bottom, top);
    auto it = min_via_cache.find(key);
    if (it != min_via_cache.end()) {
      return it->second;
    }
    const int32_t span = FPI.getPGViaMinSpan(bottom, top);
    min_via_cache[key] = span;
    return span;
  };
  // For a block-pin connection, when an upper-layer stripe crosses a
  // macro PG pin, drop a via at the crossing instead of routing around the
  // macro. Check the full enclosure against the pin aperture.
  std::set<std::string> crossing_via_keys;
  int32_t crossing_via_count = 0;
  auto tryCrossingVias = [&](const std::vector<const InstancePinShape*>& shapes, int32_t net_idx, int32_t owner, bool is_macro) {
    const std::string& net = database.get_pg_net_list()[net_idx].get_name();
    int32_t legal_via_count = 0;
    for (const auto* pin : shapes) {
      auto* pin_layer = findRoutingLayer(pin->get_layer_name());
      if (pin_layer == nullptr) {
        continue;
      }
      const PlanarRect pin_rect(pin->get_ll_x(), pin->get_ll_y(), pin->get_ur_x(), pin->get_ur_y());
      struct Hit
      {
        int32_t layer_order;
        int32_t coord;
        size_t target;
      };
      std::vector<Hit> hits;
      for (size_t t = 0; t < targets[net_idx].size(); ++t) {
        const auto& target = targets[net_idx][t];
        auto* target_layer = findRoutingLayer(target.get_layer_name());
        if (target_layer == nullptr || target_layer->get_order() <= pin_layer->get_order()) {
          continue;
        }
        const PlanarRect overlap = getOverlapRect(pin_rect, segmentRect(target));
        if (overlap.get_width() <= 0 || overlap.get_height() <= 0) {
          continue;
        }
        const int32_t coord = target.is_vertical() ? target.get_start_x() : target.get_start_y();
        hits.push_back({target_layer->get_order(), coord, t});
      }
      std::sort(hits.begin(), hits.end(), [](const Hit& lhs, const Hit& rhs) {
        if (lhs.layer_order != rhs.layer_order) {
          return lhs.layer_order < rhs.layer_order;
        }
        if (lhs.coord != rhs.coord) {
          return lhs.coord < rhs.coord;
        }
        return lhs.target < rhs.target;
      });
      // Keep all crossings on the first layer with a legal landing.
      int32_t connected_layer_order = -1;
      for (const Hit& hit : hits) {
        if (connected_layer_order >= 0 && hit.layer_order != connected_layer_order) {
          break;
        }
        const auto& target = targets[net_idx][hit.target];
        const std::string& target_layer = target.get_layer_name();
        const auto [min_width, min_height] = FPI.getPGViaMinSize(pin->get_layer_name(), target_layer);
        const int32_t min_span = std::max(min_width, min_height);
        const PlanarRect target_rect = segmentRect(target);
        const PlanarRect overlap = getOverlapRect(pin_rect, target_rect);
        const int32_t pin_span = std::min(pin->get_width(), pin->get_height());
        const int32_t span = FPUTIL.alignDown(std::min({overlap.get_width(), overlap.get_height(), pin_span - 2 * grid}), 2 * grid);
        PGSegment via;
        via.set_net_name(net);
        via.set_type(PGSegmentType::kVia);
        via.set_bottom_layer_name(pin->get_layer_name());
        via.set_top_layer_name(target_layer);
        via.set_generated(true);
        auto try_landing = [&](int32_t width, int32_t height) {
          via.set_via_width(width);
          via.set_via_height(height);
          via.set_start_coord(0, 0);
          const auto via_shapes = viaLayerShapes(via, technology_rules);
          if (via_shapes.empty()) {
            return false;
          }
          const PlanarRect centers = viaFeasibleCenters(pin->get_layer_name(), pin_rect, target_layer, target_rect, overlap, via_shapes);
          const int32_t min_x = FPUTIL.alignUp(centers.get_ll_x(), grid);
          const int32_t min_y = FPUTIL.alignUp(centers.get_ll_y(), grid);
          const int32_t max_x = snap(centers.get_ur_x());
          const int32_t max_y = snap(centers.get_ur_y());
          if (min_x > max_x || min_y > max_y) {
            return false;
          }
          const int32_t center_x = std::clamp(snap(overlap.get_ll_x() + overlap.get_width() / 2), min_x, max_x);
          const int32_t center_y = std::clamp(snap(overlap.get_ll_y() + overlap.get_height() / 2), min_y, max_y);
          for (const auto& shape : via_shapes) {
            const PlanarRect placed(shape.get_ll_x() + center_x, shape.get_ll_y() + center_y, shape.get_ur_x() + center_x, shape.get_ur_y() + center_y);
            if (!access_clear(shape.get_layer_name(), placed, net_idx, *pin, owner)) {
              return false;
            }
          }
          via.set_start_coord(center_x, center_y);
          via.set_end_coord(center_x, center_y);
          return viaCutsClear(via, cut_geometry, net_idx, technology_rules);
        };
        const int32_t overlap_width = overlap.get_width();
        const int32_t overlap_height = overlap.get_height();
        const bool array_fits
            = is_macro && min_span > 0
              && (try_landing(std::max(overlap_width, min_span), std::max(overlap_height, min_span)) || try_landing(overlap_width, overlap_height));
        if (!array_fits) {
          const bool square_fits = span >= std::max(grid, min_span) && try_landing(span, span);
          const bool rectangular_fits
              = !square_fits && min_span > 0 && (try_landing(min_width, min_height) || (min_width != min_height && try_landing(min_height, min_width)));
          if (!square_fits && !rectangular_fits) {
            continue;
          }
        }
        if (is_macro) {
          via.mark_macro_pin_via();
        }
        const std::string key = FPUTIL.getString(net, "|", pin->get_layer_name(), "|", target_layer, "|", via.get_start_x(), "|", via.get_start_y(), "|",
                                                 via.get_via_width(), "|", via.get_via_height());
        if (crossing_via_keys.insert(key).second) {
          database.get_pg_segment_list().push_back(via);
          index_segment(via);
          ++crossing_via_count;
        }
        // Deduplicated vias share the same landing geometry and still connect
        // the port, so they count toward the port's connectivity.
        connected_layer_order = hit.layer_order;
        ++legal_via_count;
      }
    }
    return legal_via_count;
  };
  int32_t connected = 0;
  struct Pending
  {
    int32_t component;
    bool required;
    std::string terminal;
  };
  std::vector<Pending> pending;
  std::vector<std::string> unresolved;
  std::vector<std::string> optional_unresolved;
  for (const auto& [terminal, net_idx] : bindings) {
    auto instance_it = instances.find(terminal.first);
    if (instance_it == instances.end()) {
      continue;
    }
    auto& instance = *instance_it->second;
    const auto master_it = database.get_cell_master_map().find(instance.get_master_name());
    const bool pad = master_it != database.get_cell_master_map().end()
                     && (master_it->second.get_pad() || master_it->second.get_pad_filler() || master_it->second.get_corner());
    const auto& net_name = database.get_pg_net_list()[net_idx].get_name();
    if (pg_model.isDedicatedPGNet(net_idx)) {
      continue;
    }
    // The dedicated connector owns the definition-file supply pin only.
    if (config.pg_io_core_connect.enabled && instance.get_io_cell_net_name() == net_name && instance.get_io_cell_pin_name() == terminal.second
        && std::find(config.pg_io_core_connect.nets.begin(), config.pg_io_core_connect.nets.end(), net_name) != config.pg_io_core_connect.nets.end()) {
      continue;
    }
    const bool required_net
        = config.pg_required_net_list.empty()
          || std::find(config.pg_required_net_list.begin(), config.pg_required_net_list.end(), net_name) != config.pg_required_net_list.end();
    const bool required_terminal = required_net && (!config.pg_io_core_connect.enabled || !pad);
    if ((!instance.get_macro() && !pad) || (pad && !config.pg_connect_pads)) {
      continue;
    }
    // Different PORTs are weakly connected in LEF: each needs its own access.
    std::map<int32_t, std::vector<const InstancePinShape*>> ports;
    for (const auto& shape : placed_shapes.at(terminal.first)) {
      if (shape.get_pin_name() == terminal.second) {
        ports[shape.get_port_idx()].push_back(&shape);
      }
    }
    if (ports.empty()) {
      (required_terminal ? unresolved : optional_unresolved).push_back(terminal.first + "/" + terminal.second + " (no routing shape)");
      continue;
    }
    for (const auto& [port, shapes] : ports) {
      const int32_t component = root(port_ids.at({terminal.first, terminal.second, port}));
      if (connected_components.contains(component)) {
        ++connected;
        continue;
      }
      const int32_t owner = static_cast<int32_t>(&instance - database.get_instance_list().data());
      // tryCrossingVias already applies every crossing on the lowest upper
      // layer before returning, so any legal via means the port is tied to
      // that layer and the per-port fallback route is unnecessary.
      const int32_t crossing_vias = tryCrossingVias(shapes, net_idx, owner, instance.get_macro());
      if (crossing_vias > 0) {
        connected_components.insert(component);
        ++connected;
        continue;
      }
      // Keep the nearest candidates per target layer.  A single layer (for
      // example an upper-layer stripe crossing the macro) must not crowd out
      // reachable lower-layer targets with larger via rules.
      constexpr int32_t kCandidatesPerLayer = 64;
      std::map<std::string, std::priority_queue<Candidate>> candidates_by_layer;
      for (const auto* pin : shapes) {
        auto* pin_layer = findRoutingLayer(pin->get_layer_name());
        if (pin_layer == nullptr) {
          continue;
        }
        const int32_t pin_span = std::min(pin->get_width(), pin->get_height());
        for (size_t t = 0; t < targets[net_idx].size(); ++t) {
          const auto& target = targets[net_idx][t];
          // Narrow access metal inside a pin aperture instead of expanding it into adjacent OBS.
          const int32_t aperture = pin_span - 2 * std::max(0, pin_layer->get_spacing());
          int32_t width = FPUTIL.alignDown(std::min(aperture >= pin_layer->get_min_width() ? aperture : pin_span, target.get_width()), 2 * grid);
          if (width < pin_layer->get_min_width() || width <= 0) {
            continue;
          }
          // A macro pin cannot host a via landing outside its own metal; skip
          // target layers whose minimum via does not fit the pin aperture.
          if (instance.get_macro()) {
            const int32_t min_via = minVia(pin->get_layer_name(), target.get_layer_name());
            if (min_via > 0 && pin_span < min_via) {
              continue;
            }
          }
          auto& candidates = candidates_by_layer[target.get_layer_name()];
          // Sample both edges as well as the center: the center can be blocked by an OBS.
          for (int32_t px : {pin->get_ll_x() + width / 2, (pin->get_ll_x() + pin->get_ur_x()) / 2, pin->get_ur_x() - width / 2}) {
            for (int32_t py : {pin->get_ll_y() + width / 2, (pin->get_ll_y() + pin->get_ur_y()) / 2, pin->get_ur_y() - width / 2}) {
              px = snap(px);
              py = snap(py);
              if (px - width / 2 < pin->get_ll_x() || py - width / 2 < pin->get_ll_y()) {
                continue;
              }
              int32_t tx = snap(std::clamp(px, std::min(target.get_start_x(), target.get_end_x()), std::max(target.get_start_x(), target.get_end_x())));
              int32_t ty = snap(std::clamp(py, std::min(target.get_start_y(), target.get_end_y()), std::max(target.get_start_y(), target.get_end_y())));
              Candidate candidate{int64_t(std::abs(tx - px)) + std::abs(ty - py), t, width, {px, py}, {tx, ty}, pin};
              candidates.push(candidate);
              if (candidates.size() > kCandidatesPerLayer) {
                candidates.pop();
              }
            }
          }
        }
      }
      std::vector<Candidate> ordered;
      for (auto& [layer, candidates] : candidates_by_layer) {
        while (!candidates.empty()) {
          ordered.push_back(candidates.top());
          candidates.pop();
        }
      }
      std::sort(ordered.begin(), ordered.end(), [](const Candidate& lhs, const Candidate& rhs) { return lhs.distance < rhs.distance; });
      bool success = false;
      for (const Candidate& candidate : ordered) {
        if (success) {
          break;
        }
        const auto target = targets[net_idx][candidate.target];
        const auto& pin_layer = candidate.pin->get_layer_name();
        const auto& net = database.get_pg_net_list()[net_idx].get_name();
        std::vector<std::string> access_layers{pin_layer};
        for (const auto& name : config.pg_access_layer_list) {
          if (findRoutingLayer(name) == nullptr) {
            FPLOG.error(Loc::current(), "Unknown PG access layer '", name, "'.");
          }
          if (std::find(access_layers.begin(), access_layers.end(), name) == access_layers.end()) {
            access_layers.push_back(name);
          }
        }
        if (std::find(access_layers.begin(), access_layers.end(), target.get_layer_name()) == access_layers.end()) {
          access_layers.push_back(target.get_layer_name());
        }
        auto try_route = [&](const std::string& layer, int32_t route_width) {
          const std::array bends{PlanarCoord(candidate.end.get_x(), candidate.start.get_y()), PlanarCoord(candidate.start.get_x(), candidate.end.get_y())};
          for (const auto& bend : bends) {
            std::vector<PGSegment> path;
            for (auto [a, b] : {std::pair{candidate.start, bend}, std::pair{bend, candidate.end}}) {
              if (a.get_x() == b.get_x() && a.get_y() == b.get_y()) {
                continue;
              }
              PGSegment line;
              line.set_net_name(net);
              line.set_layer_name(layer);
              line.set_type(pad ? PGSegmentType::kIoWire : PGSegmentType::kBlockWire);
              line.set_width(route_width);
              line.set_start_coord(a.get_x(), a.get_y());
              line.set_end_coord(b.get_x(), b.get_y());
              line.set_generated(true);
              path.push_back(line);
            }
            bool legal = true;
            for (const auto& line : path) {
              if (!access_clear(layer, wireRect(line), net_idx, *candidate.pin, owner)) {
                legal = false;
                break;
              }
            }
            auto append_via = [&](const std::string& from, const std::string& to, const PlanarCoord& coord) {
              if (from == to) {
                return true;
              }
              const int32_t rule_min_span = minVia(from, to);
              const bool via_rule_available = rule_min_span > 0;
              const int32_t via_span = std::max(route_width, via_rule_available ? rule_min_span : 1);
              PGSegment via;
              via.set_net_name(net);
              via.set_type(PGSegmentType::kVia);
              via.set_bottom_layer_name(from);
              via.set_top_layer_name(to);
              via.set_start_coord(coord.get_x(), coord.get_y());
              via.set_end_coord(coord.get_x(), coord.get_y());
              via.set_via_width(via_span);
              via.set_via_height(via_span);
              via.set_generated(true);
              const auto via_shapes = viaLayerShapes(via, technology_rules);
              if (via_shapes.empty() || !viaCutsClear(via, cut_geometry, net_idx, technology_rules)) {
                return false;
              }
              // A detour may traverse the same cut layer twice. Check the
              // pending first stack before publishing either end of the path.
              if (!path.empty() && path.back().get_type() == PGSegmentType::kVia) {
                PGCutGeometryIndex pending(database);
                addPGSegmentCutGeometry(pending, database, path.back(), technology_rules);
                if (!viaCutsClear(via, pending, net_idx, technology_rules))
                  return false;
              }
              for (const auto& shape : via_shapes) {
                if (!access_clear(shape.get_layer_name(), shape, net_idx, *candidate.pin, owner)) {
                  return false;
                }
              }
              path.push_back(via);
              return true;
            };
            legal = legal && append_via(pin_layer, layer, candidate.start) && append_via(layer, target.get_layer_name(), candidate.end);
            if (!legal) {
              continue;
            }
            // Commit a complete path only after every wire and every via enclosure passes.
            for (auto& segment : path) {
              database.get_pg_segment_list().push_back(segment);
              index_segment(segment);
            }
            return true;
          }
          return false;
        };
        for (const auto& layer : access_layers) {
          const int32_t min_route_width = FPUTIL.alignUp(findRoutingLayer(layer)->get_min_width(), 2 * grid);
          const int32_t preferred_width = std::max(candidate.width, min_route_width);
          success = try_route(layer, preferred_width)
                    || (min_route_width > 0 && min_route_width < preferred_width && try_route(layer, min_route_width));
          if (success) {
            break;
          }
        }
      }
      if (success) {
        connected_components.insert(component);
        ++connected;
      } else {
        pending.push_back({component, required_terminal, terminal.first + "/" + terminal.second + " PORT " + std::to_string(port)});
      }
    }
  }
  for (const auto& item : pending) {
    if (connected_components.contains(item.component)) {
      ++connected;
    } else {
      (item.required ? unresolved : optional_unresolved).push_back(item.terminal);
    }
  }
  FPLOG.info(Loc::current(), "PG access: ", connected, " connected ports, ", unresolved.size(), " required unresolved ports, ", optional_unresolved.size(),
             " optional unresolved ports; crossing vias: ", crossing_via_count, ".");
  if (!config.pg_temp_directory_path.empty()) {
    std::ofstream report(config.pg_temp_directory_path + "/pg_connectivity.rpt");
    report << "Connected ports: " << connected << "\nUnresolved ports: " << unresolved.size() << "\nOptional unresolved ports: " << optional_unresolved.size()
           << "\n";
    for (const auto& terminal : unresolved) {
      report << terminal << "\n";
    }
    if (!optional_unresolved.empty()) {
      report << "[optional]\n";
      for (const auto& terminal : optional_unresolved)
        report << terminal << "\n";
    }
  }
  for (size_t i = 0; i < std::min<size_t>(unresolved.size(), 20); ++i) {
    FPLOG.warn(Loc::current(), "No legal PG access for ", unresolved[i], ".");
  }
  if (!unresolved.empty() && config.pg_require_connected_pins) {
    FPLOG.error(Loc::current(), "PG access incomplete: ", unresolved.size(), " ports. See pg_connectivity.rpt.");
  }
  FPLOG.info(Loc::current(), "Completed", monitor.getStatsInfo());
}

namespace {

enum class DedicatedDir : uint8_t
{
  kNone = 0,
  kHorizontal = 1,
  kVertical = 2
};

struct DedicatedViaEnvelope
{
  PlanarRect bbox;
  int32_t net_idx = -1;
  PGSegment* segment = nullptr;
};

struct DedicatedDRCContext
{
  Database* database = nullptr;
  const Config* config = nullptr;
  const std::set<std::string>* replaced_special_nets = nullptr;
  bool technology_rules = false;
  int32_t grid = 1;
  PGGeometryIndex base_metal;
  PGGeometryIndex base_cut;
  PGGeometryIndex base_via_env_index;
  PGGeometryIndex overlay_metal;
  PGGeometryIndex overlay_cut;
  std::vector<DedicatedViaEnvelope> base_via_envelopes;
  std::map<std::string, int32_t> instance_owner;
  std::map<std::string, int32_t> layer_order;
  std::map<std::string, const RoutingLayer*> layers_by_name;
  std::vector<std::tuple<int32_t, int32_t, PlanarRect>> macro_routing_halos;  // (owner, top_order, rect)

  explicit DedicatedDRCContext(Database& db, const Config& cfg, bool tech_rules, const std::set<std::string>& replaced_nets)
      : database(&db),
        config(&cfg),
        replaced_special_nets(&replaced_nets),
        technology_rules(tech_rules),
        grid(std::max(1, db.get_manufacture_grid())),
        base_metal(32 * db.get_micron_dbu()),
        base_cut(32 * db.get_micron_dbu()),
        base_via_env_index(32 * db.get_micron_dbu()),
        overlay_metal(32 * db.get_micron_dbu()),
        overlay_cut(32 * db.get_micron_dbu())
  {
    for (const auto& layer : db.get_routing_layer_list()) {
      layer_order[layer.get_name()] = layer.get_order();
      layers_by_name[layer.get_name()] = &layer;
    }
    buildBaseIndex();
  }

  int32_t layerBaseSpacing(const std::string& layer) const
  {
    const auto it = layers_by_name.find(layer);
    return it == layers_by_name.end() ? 0 : std::max(0, it->second->get_spacing());
  }

  int32_t metalPairSpacing(const std::string& layer, const PlanarRect& query, const PGGeometryIndex::Obstacle& obs) const
  {
    const int32_t prl = rectParallelRunLength(query, obs.rect);
    const int32_t w_q = std::min(query.get_width(), query.get_height());
    const int32_t w_o = std::min(obs.rect.get_width(), obs.rect.get_height());
    const int32_t s_q = FPI.getRoutingLayerSpacing(layer, w_q, prl);
    const int32_t s_o = std::max(obs.required_spacing, FPI.getRoutingLayerSpacing(layer, w_o, prl));
    return std::max({layerBaseSpacing(layer), s_q, s_o});
  }

  int32_t rectOwnRequiredSpacing(const std::string& layer, const PlanarRect& rect, int32_t explicit_min = 0) const
  {
    const int32_t w = std::min(rect.get_width(), rect.get_height());
    const int32_t l = std::max(rect.get_width(), rect.get_height());
    return std::max({layerBaseSpacing(layer), explicit_min, FPI.getRoutingLayerSpacing(layer, w, l)});
  }

  void buildBaseIndex()
  {
    const auto bindings = pgPinBindings(*database);
    const auto& net_map = database->get_pg_net_name_to_idx_map();
    int32_t next_owner = 0;

    // 1. Existing PG segments (metal into base_metal; via cuts as lazy bounding envelopes).
    for (auto& segment : database->get_pg_segment_list()) {
      const auto net_it = net_map.find(segment.get_net_name());
      if (net_it == net_map.end()) {
        continue;
      }
      const int32_t net_idx = net_it->second;
      if (segment.is_line()) {
        const PlanarRect rect = wireRect(segment);
        base_metal.addSpaced(segment.get_layer_name(), rect, net_idx, -1, rectOwnRequiredSpacing(segment.get_layer_name(), rect));
      } else if (segment.get_type() == PGSegmentType::kVia) {
        for (const auto& shape : viaLayerShapes(segment, technology_rules)) {
          base_metal.addSpaced(shape.get_layer_name(), shape, net_idx, -1, rectOwnRequiredSpacing(shape.get_layer_name(), shape));
        }
        if (technology_rules) {
          const PlanarRect env = viaFootprint(segment);
          const int32_t env_idx = static_cast<int32_t>(base_via_envelopes.size());
          base_via_envelopes.push_back({env, net_idx, &segment});
          for (const auto& cut_layer : FPI.getPGViaCutLayerNames(segment.get_bottom_layer_name(), segment.get_top_layer_name())) {
            base_via_env_index.addSpaced(cut_layer, env, net_idx, env_idx, FPI.getCutLayerSpacing(cut_layer, false));
          }
        }
      }
    }

    // 2. Placed instances: pins, exact (OBS - own_pins), cut OBS/pin cuts, and macro routing halos.
    const int32_t dbu = database->get_micron_dbu();
    for (const auto& instance : database->get_instance_list()) {
      if (!instance.get_placed() || instance.is_delete_instance()) {
        continue;
      }
      const auto master_it = database->get_cell_master_map().find(instance.get_master_name());
      const CellMaster* master = master_it == database->get_cell_master_map().end() ? nullptr : &master_it->second;
      const bool io_or_macro
          = instance.get_macro() || (master != nullptr && (master->get_pad() || master->get_pad_filler() || master->get_corner() || master->get_spacer()));
      if (!io_or_macro) {
        continue;
      }
      const int32_t owner = next_owner++;
      instance_owner[instance.get_name()] = owner;

      std::map<std::string, std::vector<PlanarRect>> own_pins_by_layer;
      int32_t top_macro_order = -1;
      auto record_layer_order = [&](const std::string& layer_name) {
        if (const auto it = layer_order.find(layer_name); it != layer_order.end()) {
          top_macro_order = std::max(top_macro_order, it->second);
        }
      };

      if (master != nullptr) {
        for (const auto& shape : FPI.getPlacedShapes(instance, master->get_pg_pin_shapes())) {
          const int32_t net_idx = pinNet(bindings, instance, shape);
          base_metal.addSpaced(shape.get_layer_name(), shape, net_idx, owner, rectOwnRequiredSpacing(shape.get_layer_name(), shape));
          own_pins_by_layer[shape.get_layer_name()].push_back(shape);
          record_layer_order(shape.get_layer_name());
        }
        for (const auto& shape : FPI.getPlacedShapes(instance, master->get_signal_pin_shapes())) {
          base_metal.addSpaced(shape.get_layer_name(), shape, -1, -1, rectOwnRequiredSpacing(shape.get_layer_name(), shape));
          own_pins_by_layer[shape.get_layer_name()].push_back(shape);
          record_layer_order(shape.get_layer_name());
        }
        const auto& obs = master->get_obs_only_shapes().empty() ? master->get_obstruction_shapes() : master->get_obs_only_shapes();
        for (const auto& shape : FPI.getPlacedShapes(instance, obs)) {
          if (!shape.get_pin_name().empty()) {
            base_metal.addSpaced(shape.get_layer_name(), shape, -1, -1, rectOwnRequiredSpacing(shape.get_layer_name(), shape));
            continue;
          }
          record_layer_order(shape.get_layer_name());
          const auto it = own_pins_by_layer.find(shape.get_layer_name());
          if (it == own_pins_by_layer.end()) {
            base_metal.addSpaced(shape.get_layer_name(), shape, -1, owner,
                                 rectOwnRequiredSpacing(shape.get_layer_name(), shape, shape.get_obs_spacing()));
          } else {
            for (const auto& piece : subtractPinsFromObstruction(shape, it->second)) {
              base_metal.addSpaced(shape.get_layer_name(), piece, -1, owner,
                                   rectOwnRequiredSpacing(shape.get_layer_name(), piece, shape.get_obs_spacing()));
            }
          }
        }
        for (const auto& shape : FPI.getPlacedShapes(instance, master->get_cut_obstruction_shapes())) {
          const int32_t net_idx = shape.get_pin_name().empty() ? -1 : pinNet(bindings, instance, shape);
          base_cut.addSpaced(shape.get_layer_name(), shape, net_idx, -1,
                             std::max(shape.get_obs_spacing(), FPI.getCutLayerSpacing(shape.get_layer_name(), false)));
        }
        if (!master->get_pin_cut_shapes().empty() || !master->get_pin_via_cuts().empty()) {
          for (const auto& shape : FPI.getPlacedPinCutShapes(instance, *master)) {
            const int32_t net_idx = shape.get_pin_name().empty() ? -1 : pinNet(bindings, instance, shape);
            base_cut.addSpaced(shape.get_layer_name(), shape, net_idx, -1, FPI.getCutLayerSpacing(shape.get_layer_name(), false));
          }
        }
      } else if (instance.get_macro()) {
        for (const auto& shape : instance.get_pin_shape_list()) {
          const int32_t net_idx = pinNet(bindings, instance, shape);
          base_metal.addSpaced(shape.get_layer_name(), shape, net_idx, owner, rectOwnRequiredSpacing(shape.get_layer_name(), shape));
          record_layer_order(shape.get_layer_name());
        }
      }

      if (instance.get_macro()) {
        PlanarRect halo = instance.get_routing_halo_rect();
        if (halo.get_ll_x() >= halo.get_ur_x() || halo.get_ll_y() >= halo.get_ur_y()) {
          const int32_t h = config->macro_routing_halo > 0.0
                                ? static_cast<int32_t>(std::llround(config->macro_routing_halo * static_cast<double>(dbu)))
                                : 0;
          const auto& b = instance.get_bounding_rect();
          halo.set_rect(b.get_ll_x() - h, b.get_ll_y() - h, b.get_ur_x() + h, b.get_ur_y() + h);
        }
        if (halo.get_ll_x() < halo.get_ur_x() && halo.get_ll_y() < halo.get_ur_y()) {
          macro_routing_halos.emplace_back(owner, top_macro_order, halo);
        }
      }
    }

    // 3. Surviving physical non-PG IO BTERMs.
    for (const auto& port : collectSurvivingIOPinPorts(*database)) {
      base_metal.addSpaced(port.layer_name, port.rect, -1, -1, rectOwnRequiredSpacing(port.layer_name, port.rect));
    }

    // 4. Retained fixed routing, preserved special routing, and non-EXCEPTPGNET routing blockages.
    for (const auto& obs : FPI.getRetainedRoutingObstacles(*replaced_special_nets)) {
      const PlanarRect rect(obs.ll_x, obs.ll_y, obs.ur_x, obs.ur_y);
      int32_t net_idx = -1;
      if (!obs.net_name.empty()) {
        if (const auto it = net_map.find(obs.net_name); it != net_map.end()) {
          net_idx = it->second;
        }
      }
      if (obs.is_cut) {
        base_cut.addSpaced(obs.layer_name, rect, net_idx, -1, std::max(obs.min_spacing, FPI.getCutLayerSpacing(obs.layer_name, false)));
      } else {
        base_metal.addSpaced(obs.layer_name, rect, net_idx, -1, rectOwnRequiredSpacing(obs.layer_name, rect, obs.min_spacing));
      }
    }
  }

  void clearOverlay()
  {
    overlay_metal = PGGeometryIndex(32 * database->get_micron_dbu());
    overlay_cut = PGGeometryIndex(32 * database->get_micron_dbu());
  }

  void addOverlaySegments(int32_t net_idx, std::vector<PGSegment>& segments)
  {
    for (auto& seg : segments) {
      if (seg.is_line()) {
        const PlanarRect r = wireRect(seg);
        overlay_metal.addSpaced(seg.get_layer_name(), r, net_idx, -1, rectOwnRequiredSpacing(seg.get_layer_name(), r));
      } else if (seg.get_type() == PGSegmentType::kVia) {
        for (const auto& shape : viaLayerShapes(seg, technology_rules)) {
          overlay_metal.addSpaced(shape.get_layer_name(), shape, net_idx, -1, rectOwnRequiredSpacing(shape.get_layer_name(), shape));
        }
        if (technology_rules) {
          for (const auto& cut : FPI.getPGViaCutShapes(seg)) {
            overlay_cut.addSpaced(cut.get_layer_name(), cut, net_idx, -1, FPI.getCutLayerSpacing(cut.get_layer_name(), false));
          }
        }
      }
    }
  }

  bool violatesMacroRoutingHalo(const std::string& layer, const PlanarRect& rect, int32_t exempt_macro_owner = -1) const
  {
    const auto ord_it = layer_order.find(layer);
    const int32_t ord = ord_it == layer_order.end() ? -1 : ord_it->second;
    for (const auto& [owner, top_ord, halo] : macro_routing_halos) {
      if (owner == exempt_macro_owner) {
        continue;
      }
      if (top_ord >= 0 && ord > top_ord) {
        continue;
      }
      if (rectsPositiveOverlap(rect, halo)) {
        return true;
      }
    }
    return false;
  }

  bool isMetalClear(const std::string& layer, const PlanarRect& rect, int32_t net_idx, const PlanarRect* authorized_pin = nullptr,
                    int32_t authorized_owner = -1, bool check_halos = true, int32_t exempt_halo_owner = -1) const
  {
    const auto& die = database->get_die();
    if (die.get_ll_x() < die.get_ur_x() && die.get_ll_y() < die.get_ur_y()) {
      if (!rectContains(die, rect)) {
        return false;
      }
    }
    if (check_halos && violatesMacroRoutingHalo(layer, rect, exempt_halo_owner)) {
      return false;
    }
    const int32_t query_w = std::min(rect.get_width(), rect.get_height());
    const int32_t query_l = std::max(rect.get_width(), rect.get_height());
    const int32_t query_spacing = std::max(layerBaseSpacing(layer), FPI.getRoutingLayerSpacing(layer, query_w, query_l));

    auto check_index = [&](const PGGeometryIndex& index) -> bool {
      bool clear = true;
      index.visitNearby(layer, rect, query_spacing, [&](const PGGeometryIndex::Obstacle& obs) {
        if (obs.net == net_idx) {
          return true;
        }
        const int32_t req = metalPairSpacing(layer, rect, obs);
        if (!rectsConflictWithSpacing(rect, obs.rect, req)) {
          return true;
        }
        if (authorized_pin && authorized_owner >= 0 && obs.net < 0 && obs.owner == authorized_owner
            && clearsPinAperture(rect, *authorized_pin, obs.rect, req, true)) {
          return true;
        }
        clear = false;
        return false;
      });
      return clear;
    };

    return check_index(base_metal) && check_index(overlay_metal);
  }

  bool isCutListClear(const std::vector<InstancePinShape>& cuts, int32_t net_idx) const
  {
    if (cuts.empty()) {
      return true;
    }
    // Group cuts by cut layer and compute per-layer bounding box for O(1) spatial pre-filter.
    struct LayerCutGroup
    {
      PlanarRect bbox;
      std::vector<const InstancePinShape*> items;
    };
    std::map<std::string, LayerCutGroup> by_layer;
    for (const auto& cut : cuts) {
      auto [it, inserted] = by_layer.try_emplace(cut.get_layer_name());
      if (inserted) {
        it->second.bbox = cut;
      } else {
        it->second.bbox.set_rect(std::min(it->second.bbox.get_ll_x(), cut.get_ll_x()), std::min(it->second.bbox.get_ll_y(), cut.get_ll_y()),
                                 std::max(it->second.bbox.get_ur_x(), cut.get_ur_x()), std::max(it->second.bbox.get_ur_y(), cut.get_ur_y()));
      }
      it->second.items.push_back(&cut);
    }

    for (const auto& [cut_layer, group] : by_layer) {
      const int32_t diff_sp = FPI.getCutLayerSpacing(cut_layer, false);
      const int32_t same_sp = FPI.getCutLayerSpacing(cut_layer, true);
      const int32_t max_sp = std::max(diff_sp, same_sp);

      auto check_cut_index = [&](const PGGeometryIndex& index) -> bool {
        bool clear = true;
        index.visitNearby(cut_layer, group.bbox, max_sp, [&](const PGGeometryIndex::Obstacle& obs) {
          const int32_t req = std::max(obs.net == net_idx ? same_sp : diff_sp, obs.required_spacing);
          if (!rectsConflictWithSpacing(group.bbox, obs.rect, req)) {
            return true;
          }
          for (const auto* cut : group.items) {
            if (rectsConflictWithSpacing(*cut, obs.rect, req)) {
              clear = false;
              return false;
            }
          }
          return true;
        });
        return clear;
      };
      if (!check_cut_index(base_cut) || !check_cut_index(overlay_cut)) {
        return false;
      }

      // Lazily inspect only nearby base PDN vias via spatial hash on cut bounding envelopes.
      bool clear_vias = true;
      std::set<int32_t> checked_envs;
      base_via_env_index.visitNearby(cut_layer, group.bbox, max_sp, [&](const PGGeometryIndex::Obstacle& obs) {
        if (obs.owner < 0 || !checked_envs.insert(obs.owner).second) {
          return true;
        }
        const auto& env = base_via_envelopes[obs.owner];
        const int32_t req = env.net_idx == net_idx ? same_sp : diff_sp;
        if (!rectsConflictWithSpacing(group.bbox, env.bbox, req)) {
          return true;
        }
        for (const auto& other_cut : FPI.getPGViaCutShapes(*env.segment)) {
          if (other_cut.get_layer_name() != cut_layer || !rectsConflictWithSpacing(group.bbox, other_cut, req)) {
            continue;
          }
          for (const auto* cut : group.items) {
            if (rectsConflictWithSpacing(*cut, other_cut, req)) {
              clear_vias = false;
              return false;
            }
          }
        }
        return true;
      });
      if (!clear_vias) {
        return false;
      }
    }
    return true;
  }

  bool isViaClear(PGSegment& via, int32_t net_idx, const PlanarRect* authorized_bottom_pin = nullptr, int32_t authorized_owner = -1,
                  bool check_halos = true) const
  {
    const auto shapes = viaLayerShapes(via, technology_rules);
    if (shapes.empty()) {
      return false;
    }
    for (const auto& shape : shapes) {
      const bool on_auth_bottom = authorized_bottom_pin != nullptr && shape.get_layer_name() == via.get_bottom_layer_name();
      if (on_auth_bottom && !rectContains(*authorized_bottom_pin, shape)) {
        return false;
      }
      if (!isMetalClear(shape.get_layer_name(), shape, net_idx, on_auth_bottom ? authorized_bottom_pin : nullptr, on_auth_bottom ? authorized_owner : -1,
                        check_halos, authorized_owner)) {
        return false;
      }
    }
    if (technology_rules) {
      const auto cuts = FPI.getPGViaCutShapes(via);
      if (cuts.empty() || !isCutListClear(cuts, net_idx)) {
        return false;
      }
    }
    return true;
  }
};

struct DedicatedAccessPoint
{
  std::string layer;
  int32_t x = 0;
  int32_t y = 0;
  PlanarRect pin_rect;
  int32_t owner = -1;
  double access_cost = 0.0;
  bool includes_via = false;
  std::vector<PGSegment> preamble;  // stub(s) and optional on-pin via leading to (x, y)
};

// Exact polygon-union validation for same-net metal legality on one routing layer:
// min-width, max-width, min-area (when not backed by a pin), min-enclosed-area,
// and non-touching same-net spacing / notch avoidance.
bool validateSameNetLayerPolygons(const RoutingLayer& layer, const std::vector<PlanarRect>& rects, const std::vector<PlanarRect>& pin_rects)
{
  if (rects.empty()) {
    return true;
  }
  const int32_t min_w = std::max(0, layer.get_min_width());
  const int32_t max_w = layer.get_max_width();
  const int64_t min_area = std::max(0, layer.get_min_area());
  const int64_t min_enclosed = std::max(0, layer.get_min_enclosed_area());

  for (const auto& r : rects) {
    const int32_t w = std::min(r.get_width(), r.get_height());
    if (w <= 0 || w < min_w || (max_w > 0 && w > max_w)) {
      return false;
    }
  }

  // Cluster touching/overlapping rects into connected metal polygons first so
  // internal subsumed shapes (e.g. two via enclosures inside one continuous wire)
  // are treated as one solid polygon rather than false same-net spacing conflicts.
  const size_t n = rects.size();
  std::vector<int32_t> comp_id(n, -1);
  std::vector<std::vector<size_t>> comps;
  for (size_t i = 0; i < n; ++i) {
    if (comp_id[i] >= 0) {
      continue;
    }
    const int32_t cid = static_cast<int32_t>(comps.size());
    std::vector<size_t> comp{i};
    comp_id[i] = cid;
    for (size_t head = 0; head < comp.size(); ++head) {
      for (size_t j = 0; j < n; ++j) {
        if (comp_id[j] < 0 && rectsTouchOrOverlap(rects[comp[head]], rects[j])) {
          comp_id[j] = cid;
          comp.push_back(j);
        }
      }
    }
    comps.push_back(std::move(comp));
  }

  // Distinct same-net polygons on the same layer must obey layer spacing.
  for (size_t i = 0; i < n; ++i) {
    for (size_t j = i + 1; j < n; ++j) {
      if (comp_id[i] == comp_id[j]) {
        continue;
      }
      const int32_t prl = rectParallelRunLength(rects[i], rects[j]);
      const int32_t wi = std::min(rects[i].get_width(), rects[i].get_height());
      const int32_t wj = std::min(rects[j].get_width(), rects[j].get_height());
      const int32_t req = std::max({std::max(0, layer.get_spacing()), FPI.getRoutingLayerSpacing(layer.get_name(), wi, prl),
                                    FPI.getRoutingLayerSpacing(layer.get_name(), wj, prl)});
      if (rectsConflictWithSpacing(rects[i], rects[j], req)) {
        return false;
      }
    }
  }

  for (const auto& comp : comps) {
    bool touches_pin = false;
    std::vector<int32_t> xs;
    std::vector<int32_t> ys;
    xs.reserve(comp.size() * 2);
    ys.reserve(comp.size() * 2);
    for (size_t idx : comp) {
      const PlanarRect& r = rects[idx];
      xs.push_back(r.get_ll_x());
      xs.push_back(r.get_ur_x());
      ys.push_back(r.get_ll_y());
      ys.push_back(r.get_ur_y());
      for (const auto& p : pin_rects) {
        if (rectsTouchOrOverlap(r, p)) {
          touches_pin = true;
        }
      }
    }
    std::sort(xs.begin(), xs.end());
    xs.erase(std::unique(xs.begin(), xs.end()), xs.end());
    std::sort(ys.begin(), ys.end());
    ys.erase(std::unique(ys.begin(), ys.end()), ys.end());
    const size_t nx = xs.size() > 1 ? xs.size() - 1 : 0;
    const size_t ny = ys.size() > 1 ? ys.size() - 1 : 0;
    if (nx == 0 || ny == 0) {
      return false;
    }
    std::vector<uint8_t> filled(nx * ny, 0);
    for (size_t idx : comp) {
      const PlanarRect& r = rects[idx];
      const size_t x0 = static_cast<size_t>(std::lower_bound(xs.begin(), xs.end(), r.get_ll_x()) - xs.begin());
      const size_t x1 = static_cast<size_t>(std::lower_bound(xs.begin(), xs.end(), r.get_ur_x()) - xs.begin());
      const size_t y0 = static_cast<size_t>(std::lower_bound(ys.begin(), ys.end(), r.get_ll_y()) - ys.begin());
      const size_t y1 = static_cast<size_t>(std::lower_bound(ys.begin(), ys.end(), r.get_ur_y()) - ys.begin());
      for (size_t y = y0; y < y1; ++y) {
        for (size_t x = x0; x < x1; ++x) {
          filled[y * nx + x] = 1;
        }
      }
    }
    int64_t area = 0;
    for (size_t y = 0; y < ny; ++y) {
      const int64_t dy = static_cast<int64_t>(ys[y + 1]) - ys[y];
      for (size_t x = 0; x < nx; ++x) {
        if (filled[y * nx + x]) {
          area += dy * (static_cast<int64_t>(xs[x + 1]) - xs[x]);
        }
      }
    }
    if (!touches_pin && min_area > 0 && area < min_area) {
      return false;
    }
    if (min_enclosed > 0 && nx >= 3 && ny >= 3) {
      // Flood-fill exterior empty cells; any remaining empty component is an enclosed hole.
      std::vector<uint8_t> ext(nx * ny, 0);
      std::queue<std::pair<size_t, size_t>> q;
      auto push_ext = [&](size_t x, size_t y) {
        if (!filled[y * nx + x] && !ext[y * nx + x]) {
          ext[y * nx + x] = 1;
          q.emplace(x, y);
        }
      };
      for (size_t x = 0; x < nx; ++x) {
        push_ext(x, 0);
        push_ext(x, ny - 1);
      }
      for (size_t y = 0; y < ny; ++y) {
        push_ext(0, y);
        push_ext(nx - 1, y);
      }
      while (!q.empty()) {
        auto [cx, cy] = q.front();
        q.pop();
        if (cx > 0) push_ext(cx - 1, cy);
        if (cx + 1 < nx) push_ext(cx + 1, cy);
        if (cy > 0) push_ext(cx, cy - 1);
        if (cy + 1 < ny) push_ext(cx, cy + 1);
      }
      for (size_t y = 0; y < ny; ++y) {
        for (size_t x = 0; x < nx; ++x) {
          if (filled[y * nx + x] || ext[y * nx + x]) {
            continue;
          }
          int64_t hole_area = 0;
          std::queue<std::pair<size_t, size_t>> hq;
          ext[y * nx + x] = 1;
          hq.emplace(x, y);
          while (!hq.empty()) {
            auto [hx, hy] = hq.front();
            hq.pop();
            hole_area += (static_cast<int64_t>(xs[hx + 1]) - xs[hx]) * (static_cast<int64_t>(ys[hy + 1]) - ys[hy]);
            auto push_h = [&](size_t nx2, size_t ny2) {
              if (!filled[ny2 * nx + nx2] && !ext[ny2 * nx + nx2]) {
                ext[ny2 * nx + nx2] = 1;
                hq.emplace(nx2, ny2);
              }
            };
            if (hx > 0) push_h(hx - 1, hy);
            if (hx + 1 < nx) push_h(hx + 1, hy);
            if (hy > 0) push_h(hx, hy - 1);
            if (hy + 1 < ny) push_h(hx, hy + 1);
          }
          if (hole_area < min_enclosed) {
            return false;
          }
        }
      }
    }
  }
  return true;
}

std::vector<PGSegment> mergeDedicatedCollinearSegments(const std::vector<PGSegment>& raw_segments)
{
  std::vector<PGSegment> vias;
  struct GroupKey
  {
    std::string net;
    std::string layer;
    int32_t width = 0;
    bool horizontal = false;
    int32_t coord = 0;
    bool operator<(const GroupKey& o) const
    {
      return std::tie(net, layer, width, horizontal, coord) < std::tie(o.net, o.layer, o.width, o.horizontal, o.coord);
    }
  };
  std::map<GroupKey, std::vector<std::tuple<int32_t, int32_t, PGSegmentType>>> groups;
  for (const auto& seg : raw_segments) {
    if (seg.get_type() == PGSegmentType::kVia) {
      vias.push_back(seg);
      continue;
    }
    if (!seg.is_line()) {
      continue;
    }
    if (seg.is_horizontal()) {
      const int32_t lo = std::min(seg.get_start_x(), seg.get_end_x());
      const int32_t hi = std::max(seg.get_start_x(), seg.get_end_x());
      if (lo < hi) {
        groups[{seg.get_net_name(), seg.get_layer_name(), seg.get_width(), true, seg.get_start_y()}].emplace_back(lo, hi, seg.get_type());
      }
    } else if (seg.is_vertical()) {
      const int32_t lo = std::min(seg.get_start_y(), seg.get_end_y());
      const int32_t hi = std::max(seg.get_start_y(), seg.get_end_y());
      if (lo < hi) {
        groups[{seg.get_net_name(), seg.get_layer_name(), seg.get_width(), false, seg.get_start_x()}].emplace_back(lo, hi, seg.get_type());
      }
    }
  }

  std::vector<PGSegment> merged;
  for (auto& [key, spans] : groups) {
    std::sort(spans.begin(), spans.end(), [](const auto& a, const auto& b) {
      return std::tie(std::get<0>(a), std::get<1>(a)) < std::tie(std::get<0>(b), std::get<1>(b));
    });
    for (const auto& [lo, hi, seg_type] : spans) {
      if (!merged.empty()) {
        auto& prev = merged.back();
        const bool same_group = prev.get_net_name() == key.net && prev.get_layer_name() == key.layer && prev.get_width() == key.width
                                && prev.is_horizontal() == key.horizontal
                                && (key.horizontal ? prev.get_start_y() == key.coord : prev.get_start_x() == key.coord);
        const int32_t prev_hi = key.horizontal ? prev.get_end_x() : prev.get_end_y();
        if (same_group && lo <= prev_hi) {
          if (key.horizontal) {
            prev.set_end_x(std::max(prev_hi, hi));
          } else {
            prev.set_end_y(std::max(prev_hi, hi));
          }
          if (prev.get_type() == PGSegmentType::kBlockWire && seg_type == PGSegmentType::kIoWire) {
            prev.set_type(PGSegmentType::kIoWire);
          }
          continue;
        }
      }
      PGSegment seg;
      seg.set_net_name(key.net);
      seg.set_layer_name(key.layer);
      seg.set_type(seg_type);
      seg.set_width(key.width);
      seg.set_generated(true);
      if (key.horizontal) {
        seg.set_start_coord(lo, key.coord);
        seg.set_end_coord(hi, key.coord);
      } else {
        seg.set_start_coord(key.coord, lo);
        seg.set_end_coord(key.coord, hi);
      }
      merged.push_back(std::move(seg));
    }
  }
  for (auto& via : vias) {
    merged.push_back(std::move(via));
  }
  return merged;
}

}  // namespace

void PDNGenerator::buildDedicatedPGConnect(PGModel& pg_model)
{
  const auto& connections = pg_model.get_dedicated_pg_connections();
  if (connections.empty()) {
    return;
  }
  Monitor monitor;
  FPLOG.info(Loc::current(), "Starting dedicated PG routing for ", connections.size(), " branch(es)...");

  Database& database = FPDM.getDatabase();
  const Config& config = FPDM.getConfig();
  const bool technology_rules = hasTechnologyViaRules();
  const int32_t dbu = database.get_micron_dbu();
  const int32_t grid = std::max(1, database.get_manufacture_grid());
  auto snap = [&](int32_t coord) { return FPUTIL.alignDown(coord, grid); };

  const std::set<std::string> replaced_special_nets = replacedPGSpecialNetNames(database, config, &pg_model);
  DedicatedDRCContext drc(database, config, technology_rules, replaced_special_nets);

  // Determine the inner IO ring perimeter bounds from placed pad/corner/filler instances.
  const PlanarRect& die = database.get_die();
  const PlanarRect& core = database.get_core();
  PlanarRect io_inner = die;
  for (const auto& instance : database.get_instance_list()) {
    if (!instance.get_placed() || instance.is_delete_instance() || instance.get_macro()) {
      continue;
    }
    const auto m_it = database.get_cell_master_map().find(instance.get_master_name());
    if (m_it == database.get_cell_master_map().end() || (!m_it->second.get_pad() && !m_it->second.get_pad_filler() && !m_it->second.get_corner())) {
      continue;
    }
    const DieSide side = getInstanceDieSide(database, instance);
    const auto& box = instance.get_bounding_rect();
    if (side == DieSide::kLeft) {
      io_inner.set_ll_x(std::max(io_inner.get_ll_x(), box.get_ur_x()));
    } else if (side == DieSide::kRight) {
      io_inner.set_ur_x(std::min(io_inner.get_ur_x(), box.get_ll_x()));
    } else if (side == DieSide::kBottom) {
      io_inner.set_ll_y(std::max(io_inner.get_ll_y(), box.get_ur_y()));
    } else {
      io_inner.set_ur_y(std::min(io_inner.get_ur_y(), box.get_ll_y()));
    }
  }
  if (io_inner.get_ll_x() >= io_inner.get_ur_x() || io_inner.get_ll_y() >= io_inner.get_ur_y()) {
    io_inner = die;
  }

  // Pre-index existing core stripe intervals per layer so free core slots are fast to discover.
  std::map<std::string, PGIntervals> vertical_stripe_x_by_layer;
  std::map<std::string, PGIntervals> horizontal_stripe_y_by_layer;
  for (const auto& seg : database.get_pg_segment_list()) {
    if (seg.get_type() != PGSegmentType::kStripe) {
      continue;
    }
    if (seg.is_vertical()) {
      vertical_stripe_x_by_layer[seg.get_layer_name()].emplace_back(seg.get_ll_x(), seg.get_ur_x());
    } else if (seg.is_horizontal()) {
      horizontal_stripe_y_by_layer[seg.get_layer_name()].emplace_back(seg.get_ll_y(), seg.get_ur_y());
    }
  }
  for (auto& [l, intervals] : vertical_stripe_x_by_layer) {
    mergePGIntervals(intervals);
  }
  for (auto& [l, intervals] : horizontal_stripe_y_by_layer) {
    mergePGIntervals(intervals);
  }

  std::vector<const RoutingLayer*> all_layers_sorted;
  for (const auto& layer : database.get_routing_layer_list()) {
    all_layers_sorted.push_back(&layer);
  }
  std::sort(all_layers_sorted.begin(), all_layers_sorted.end(), [](const RoutingLayer* a, const RoutingLayer* b) { return a->get_order() < b->get_order(); });

  struct TaskSpec
  {
    DedicatedPGConnection conn;
    const Instance* pad_inst = nullptr;
    const Instance* macro_inst = nullptr;
    int32_t pad_owner = -1;
    int32_t macro_owner = -1;
    DieSide pad_side = DieSide::kBottom;
    std::vector<InstancePinShape> pad_shapes;
    std::vector<InstancePinShape> macro_shapes;
    int32_t nominal_width = 0;
    std::vector<const RoutingLayer*> allowed_layers;
    int32_t initial_macro_exit_count = 0;
    int32_t initial_pad_exit_count = 0;
    std::string failure;
    bool tree_at_pad = false;
    bool tree_at_macro = false;
  };

  auto get_placed_pin_shapes = [&](const Instance& inst, const std::string& pin_name) -> std::vector<InstancePinShape> {
    std::vector<InstancePinShape> shapes;
    const auto m_it = database.get_cell_master_map().find(inst.get_master_name());
    if (m_it == database.get_cell_master_map().end()) {
      for (const auto& s : inst.get_pin_shape_list()) {
        if (s.get_pin_name() == pin_name && findRoutingLayer(s.get_layer_name()) != nullptr) {
          shapes.push_back(s);
        }
      }
      return shapes;
    }
    std::vector<InstancePinShape> local;
    for (const auto& s : m_it->second.get_pg_pin_shapes()) {
      if (s.get_pin_name() == pin_name && findRoutingLayer(s.get_layer_name()) != nullptr) {
        local.push_back(s);
      }
    }
    return FPI.getPlacedShapes(inst, local);
  };

  auto compute_macro_routing_halo = [&](const Instance& macro) -> PlanarRect {
    const auto& r = macro.get_routing_halo_rect();
    if (r.get_ll_x() < r.get_ur_x() && r.get_ll_y() < r.get_ur_y()) {
      return r;
    }
    const int32_t h = config.macro_routing_halo > 0.0
                          ? static_cast<int32_t>(std::llround(config.macro_routing_halo * static_cast<double>(dbu)))
                          : 0;
    const auto& b = macro.get_bounding_rect();
    return {b.get_ll_x() - h, b.get_ll_y() - h, b.get_ur_x() + h, b.get_ur_y() + h};
  };

  auto build_macro_exits = [&](const TaskSpec& task) -> std::vector<DedicatedAccessPoint> {
    std::vector<DedicatedAccessPoint> exits;
    const PlanarRect halo = compute_macro_routing_halo(*task.macro_inst);
    const int32_t w = task.nominal_width;
    const int32_t hw = w / 2;

    for (const auto& pin : task.macro_shapes) {
      const RoutingLayer* rl = findRoutingLayer(pin.get_layer_name());
      if (rl == nullptr) {
        continue;
      }
      const int32_t pin_w = pin.get_width();
      const int32_t pin_h = pin.get_height();
      auto try_horizontal_exit = [&](bool west_side) {
        if (pin_h < w) {
          return;
        }
        const int32_t cy = snap((pin.get_ll_y() + pin.get_ur_y()) / 2);
        if (cy - hw < pin.get_ll_y() || cy + hw > pin.get_ur_y()) {
          return;
        }
        const int32_t pin_overlap = std::max(grid, std::min(w, pin_w / 2));
        const int32_t start_x = west_side ? std::min(pin.get_ur_x(), pin.get_ll_x() + pin_overlap) : std::max(pin.get_ll_x(), pin.get_ur_x() - pin_overlap);
        const int32_t min_exit_x = west_side ? FPUTIL.alignDown(halo.get_ll_x() - hw - grid, grid) : FPUTIL.alignUp(halo.get_ur_x() + hw + grid, grid);
        const int32_t lane_step = FPUTIL.alignUp(w + std::max(rl->get_spacing(), 2 * grid), 2 * grid);
        for (int32_t k = 0; k < 4; ++k) {
          const int32_t ex = west_side ? (min_exit_x - k * lane_step) : (min_exit_x + k * lane_step);
          const int32_t seg_lo = west_side ? (ex - hw) : start_x;
          const int32_t seg_hi = west_side ? start_x : (ex + hw);
          if (seg_lo >= seg_hi) {
            continue;
          }
          PGSegment stub;
          stub.set_net_name(task.conn.net_name);
          stub.set_layer_name(pin.get_layer_name());
          stub.set_type(PGSegmentType::kBlockWire);
          stub.set_width(w);
          stub.set_start_coord(seg_lo, cy);
          stub.set_end_coord(seg_hi, cy);
          stub.set_generated(true);
          const PlanarRect stub_rect = wireRect(stub);
          if (!drc.isMetalClear(pin.get_layer_name(), stub_rect, task.conn.net_idx, &pin, task.macro_owner, /*check_halos=*/true, task.macro_owner)) {
            break;
          }
          const double len_um = static_cast<double>(seg_hi - seg_lo) / dbu;
          const double cost = rl->get_resistance_per_sq() > 0.0 ? rl->get_resistance_per_sq() * static_cast<double>(seg_hi - seg_lo) / w : len_um;
          exits.push_back({pin.get_layer_name(), ex, cy, pin, task.macro_owner, cost, false, {stub}});
        }
      };

      auto try_vertical_exit = [&](bool south_side) {
        if (pin_w < w) {
          return;
        }
        const int32_t cx = snap((pin.get_ll_x() + pin.get_ur_x()) / 2);
        if (cx - hw < pin.get_ll_x() || cx + hw > pin.get_ur_x()) {
          return;
        }
        const int32_t pin_overlap = std::max(grid, std::min(w, pin_h / 2));
        const int32_t start_y = south_side ? std::min(pin.get_ur_y(), pin.get_ll_y() + pin_overlap) : std::max(pin.get_ll_y(), pin.get_ur_y() - pin_overlap);
        const int32_t min_exit_y = south_side ? FPUTIL.alignDown(halo.get_ll_y() - hw - grid, grid) : FPUTIL.alignUp(halo.get_ur_y() + hw + grid, grid);
        const int32_t lane_step = FPUTIL.alignUp(w + std::max(rl->get_spacing(), 2 * grid), 2 * grid);
        for (int32_t k = 0; k < 4; ++k) {
          const int32_t ey = south_side ? (min_exit_y - k * lane_step) : (min_exit_y + k * lane_step);
          const int32_t seg_lo = south_side ? (ey - hw) : start_y;
          const int32_t seg_hi = south_side ? start_y : (ey + hw);
          if (seg_lo >= seg_hi) {
            continue;
          }
          PGSegment stub;
          stub.set_net_name(task.conn.net_name);
          stub.set_layer_name(pin.get_layer_name());
          stub.set_type(PGSegmentType::kBlockWire);
          stub.set_width(w);
          stub.set_start_coord(cx, seg_lo);
          stub.set_end_coord(cx, seg_hi);
          stub.set_generated(true);
          const PlanarRect stub_rect = wireRect(stub);
          if (!drc.isMetalClear(pin.get_layer_name(), stub_rect, task.conn.net_idx, &pin, task.macro_owner, /*check_halos=*/true, task.macro_owner)) {
            break;
          }
          const double len_um = static_cast<double>(seg_hi - seg_lo) / dbu;
          const double cost = rl->get_resistance_per_sq() > 0.0 ? rl->get_resistance_per_sq() * static_cast<double>(seg_hi - seg_lo) / w : len_um;
          exits.push_back({pin.get_layer_name(), cx, ey, pin, task.macro_owner, cost, false, {stub}});
        }
      };

      try_horizontal_exit(true);
      try_horizontal_exit(false);
      try_vertical_exit(true);
      try_vertical_exit(false);

      // Escape above a guard ring with the bottom enclosure entirely on the pin.
      // A square landing on the upper layer lets the search leave in any direction.
      const int32_t cx = snap((pin.get_ll_x() + pin.get_ur_x()) / 2);
      const int32_t cy = snap((pin.get_ll_y() + pin.get_ur_y()) / 2);
      const PlanarRect landing(cx - hw, cy - hw, cx + hw, cy + hw);
      for (const auto* upper : task.allowed_layers) {
        if (upper->get_order() <= rl->get_order()) {
          continue;
        }
        const auto candidates = enumerateContainedViaLandings(pin.get_layer_name(), pin, upper->get_name(), landing, getOverlapRect(pin, landing), grid);
        for (const auto& candidate : candidates) {
          PGSegment via;
          via.set_net_name(task.conn.net_name);
          via.set_type(PGSegmentType::kVia);
          via.set_bottom_layer_name(pin.get_layer_name());
          via.set_top_layer_name(upper->get_name());
          via.set_start_coord(candidate.x, candidate.y);
          via.set_end_coord(candidate.x, candidate.y);
          via.set_via_width(candidate.width);
          via.set_via_height(candidate.height);
          via.set_generated(true);
          if (drc.isViaClear(via, task.conn.net_idx, &pin, task.macro_owner)) {
            exits.push_back({upper->get_name(), cx, cy, pin, task.macro_owner, 1.0, true, {via}});
            break;
          }
        }
      }
    }
    return exits;
  };

  auto build_pad_exits = [&](const TaskSpec& task) -> std::vector<DedicatedAccessPoint> {
    std::vector<DedicatedAccessPoint> exits;
    const auto core_bars_by_layer = selectCoreFacingPadShapes(task.pad_shapes, task.pad_side);
    if (core_bars_by_layer.empty()) {
      return exits;
    }

    // Pick the highest routing layer present on the core-facing inner bar.
    std::string pad_layer;
    int32_t pad_layer_order = -1;
    for (const auto& [layer_name, bars] : core_bars_by_layer) {
      if (bars.empty()) {
        continue;
      }
      if (const auto* rl = findRoutingLayer(layer_name); rl != nullptr && rl->get_order() > pad_layer_order) {
        pad_layer_order = rl->get_order();
        pad_layer = layer_name;
      }
    }
    if (pad_layer.empty()) {
      return exits;
    }

    // Find next higher allowed routing layer above pad_layer (e.g. MET5 above MET4).
    const RoutingLayer* upper_layer = nullptr;
    for (const RoutingLayer* rl : task.allowed_layers) {
      if (rl->get_order() > pad_layer_order) {
        upper_layer = rl;
        break;
      }
    }
    const RoutingLayer* pad_rl = findRoutingLayer(pad_layer);
    const int32_t w = task.nominal_width;
    const int32_t hw = w / 2;
    const bool normal_x = task.pad_side == DieSide::kLeft || task.pad_side == DieSide::kRight;
    const int32_t dir = (task.pad_side == DieSide::kLeft || task.pad_side == DieSide::kBottom) ? 1 : -1;

    for (const auto& bar : core_bars_by_layer.at(pad_layer)) {
      const int32_t t_lo = normal_x ? bar.get_ll_y() : bar.get_ll_x();
      const int32_t t_hi = normal_x ? bar.get_ur_y() : bar.get_ur_x();
      const int32_t n_back = (task.pad_side == DieSide::kLeft)    ? bar.get_ll_x()
                             : (task.pad_side == DieSide::kRight) ? bar.get_ur_x()
                             : (task.pad_side == DieSide::kBottom) ? bar.get_ll_y()
                                                                   : bar.get_ur_y();
      const int32_t n_front = (task.pad_side == DieSide::kLeft)    ? bar.get_ur_x()
                              : (task.pad_side == DieSide::kRight) ? bar.get_ll_x()
                              : (task.pad_side == DieSide::kBottom) ? bar.get_ur_y()
                                                                    : bar.get_ll_y();
      const int32_t pad_sp = pad_rl != nullptr ? std::max(0, pad_rl->get_spacing()) : 0;
      const int32_t safe_lo = FPUTIL.alignUp(t_lo + hw + pad_sp, grid);
      const int32_t safe_hi = FPUTIL.alignDown(t_hi - hw - pad_sp, grid);
      if (safe_lo > safe_hi) {
        continue;
      }
      const int32_t center_t = std::clamp(snap((t_lo + t_hi) / 2), safe_lo, safe_hi);
      std::vector<int32_t> anchors{center_t};
      const int32_t step_t = FPUTIL.alignUp(w + std::max(pad_sp, 2 * grid), 2 * grid);
      for (int32_t k = 1; k <= 2; ++k) {
        if (center_t - k * step_t >= safe_lo) anchors.push_back(center_t - k * step_t);
        if (center_t + k * step_t <= safe_hi) anchors.push_back(center_t + k * step_t);
      }

      const int32_t channel_limit = (task.pad_side == DieSide::kLeft)    ? core.get_ll_x()
                                    : (task.pad_side == DieSide::kRight) ? core.get_ur_x()
                                    : (task.pad_side == DieSide::kBottom) ? core.get_ll_y()
                                                                          : core.get_ur_y();
      const int32_t channel_span = std::max(0, dir * (channel_limit - n_front));

      // Priority 1: Contained on-pin multi-cut via up to upper_layer (e.g. VIA4 -> MET5).
      if (upper_layer != nullptr) {
        const int32_t up_sp = std::max(0, upper_layer->get_spacing());
        const int32_t lane_step = FPUTIL.alignUp(w + std::max(up_sp, 2 * grid), 2 * grid);
        const int32_t first_offset = std::max(hw + std::max(up_sp, grid), std::min(lane_step, std::max(hw + grid, channel_span / 4)));
        for (int32_t t : anchors) {
          for (int32_t lane = 0; lane < 4; ++lane) {
            const int32_t exit_n = snap(n_front + dir * (first_offset + lane * lane_step));
            if (channel_span > w && dir * (exit_n + dir * hw - channel_limit) > 0) {
              continue;
            }
            const int32_t stub_lo = std::min(n_back, exit_n - dir * (-hw));
            const int32_t stub_hi = std::max(n_back, exit_n - dir * (-hw));
            const PlanarRect upper_wire = normal_x ? PlanarRect(stub_lo, t - hw, stub_hi, t + hw) : PlanarRect(t - hw, stub_lo, t + hw, stub_hi);
            const PlanarRect overlap(std::max(bar.get_ll_x(), upper_wire.get_ll_x()), std::max(bar.get_ll_y(), upper_wire.get_ll_y()),
                                     std::min(bar.get_ur_x(), upper_wire.get_ur_x()), std::min(bar.get_ur_y(), upper_wire.get_ur_y()));
            if (overlap.get_ll_x() >= overlap.get_ur_x() || overlap.get_ll_y() >= overlap.get_ur_y()) {
              continue;
            }
            const auto landings = enumerateContainedViaLandings(pad_layer, bar, upper_layer->get_name(), upper_wire, overlap, grid, /*min_cuts=*/2);
            bool found_for_lane = false;
            for (const auto& cand : landings) {
              PGSegment via;
              via.set_net_name(task.conn.net_name);
              via.set_type(PGSegmentType::kVia);
              via.set_bottom_layer_name(pad_layer);
              via.set_top_layer_name(upper_layer->get_name());
              via.set_start_coord(cand.x, cand.y);
              via.set_end_coord(cand.x, cand.y);
              via.set_via_width(cand.width);
              via.set_via_height(cand.height);
              via.set_generated(true);
              if (!drc.isViaClear(via, task.conn.net_idx, &bar, task.pad_owner)) {
                continue;
              }
              // Extend the upper stub cleanly to cover the full top via enclosure.
              int32_t enc_back = n_back;
              for (const auto& vs : viaLayerShapes(via, technology_rules)) {
                if (vs.get_layer_name() == upper_layer->get_name()) {
                  enc_back = dir > 0 ? std::min(enc_back, normal_x ? vs.get_ll_x() : vs.get_ll_y())
                                     : std::max(enc_back, normal_x ? vs.get_ur_x() : vs.get_ur_y());
                }
              }
              const int32_t s_lo = std::min(enc_back, exit_n + dir * hw);
              const int32_t s_hi = std::max(enc_back, exit_n + dir * hw);
              PGSegment stub;
              stub.set_net_name(task.conn.net_name);
              stub.set_layer_name(upper_layer->get_name());
              stub.set_type(PGSegmentType::kIoWire);
              stub.set_width(w);
              if (normal_x) {
                stub.set_start_coord(s_lo, t);
                stub.set_end_coord(s_hi, t);
              } else {
                stub.set_start_coord(t, s_lo);
                stub.set_end_coord(t, s_hi);
              }
              stub.set_generated(true);
              if (!drc.isMetalClear(upper_layer->get_name(), wireRect(stub), task.conn.net_idx)) {
                continue;
              }
              const double cost = upper_layer->get_resistance_per_sq() > 0.0
                                      ? upper_layer->get_resistance_per_sq() * static_cast<double>(s_hi - s_lo) / w
                                      : static_cast<double>(s_hi - s_lo) / dbu;
              exits.push_back(
                  {upper_layer->get_name(), normal_x ? exit_n : t, normal_x ? t : exit_n, bar, task.pad_owner, cost, true, {via, stub}});
              found_for_lane = true;
              break;
            }
            if (!found_for_lane && lane == 0) {
              break;
            }
          }
        }
      }

      // Priority 2 (Fallback): Short inward stub on pad_layer (e.g. MET4) into perimeter channel.
      const int32_t pad_lane_step = FPUTIL.alignUp(w + std::max(pad_sp, 2 * grid), 2 * grid);
      const int32_t bar_depth = std::abs(n_front - n_back);
      const int32_t pin_overlap = std::max(grid, std::min(bar_depth / 2, hw));
      for (int32_t t : anchors) {
        for (int32_t lane = 0; lane < 3; ++lane) {
          const int32_t exit_n = snap(n_front + dir * (hw + std::max(pad_sp, grid) + lane * pad_lane_step));
          const int32_t anchor_n = n_front - dir * pin_overlap;
          const int32_t s_lo = std::min(anchor_n, exit_n + dir * hw);
          const int32_t s_hi = std::max(anchor_n, exit_n + dir * hw);
          if (s_lo >= s_hi) {
            continue;
          }
          PGSegment stub;
          stub.set_net_name(task.conn.net_name);
          stub.set_layer_name(pad_layer);
          stub.set_type(PGSegmentType::kIoWire);
          stub.set_width(w);
          if (normal_x) {
            stub.set_start_coord(s_lo, t);
            stub.set_end_coord(s_hi, t);
          } else {
            stub.set_start_coord(t, s_lo);
            stub.set_end_coord(t, s_hi);
          }
          stub.set_generated(true);
          if (!drc.isMetalClear(pad_layer, wireRect(stub), task.conn.net_idx, &bar, task.pad_owner)) {
            break;
          }
          // Slight penalty vs Priority-1 on-pin escape so clean on-pin VIA4 wins whenever available.
          const double base_cost = (pad_rl != nullptr && pad_rl->get_resistance_per_sq() > 0.0)
                                       ? pad_rl->get_resistance_per_sq() * static_cast<double>(s_hi - s_lo) / w + 1.0
                                       : static_cast<double>(s_hi - s_lo) / dbu + 20.0;
          exits.push_back({pad_layer, normal_x ? exit_n : t, normal_x ? t : exit_n, bar, task.pad_owner, base_cost, false, {stub}});
        }
      }
    }
    return exits;
  };

  // Assemble TaskSpec for every classified dedicated net.
  std::vector<TaskSpec> tasks;
  for (const auto& conn : connections) {
    auto& spec = tasks.emplace_back();
    spec.conn = conn;
    const auto pad_it = database.get_instance_name_to_idx_map().find(conn.pad_instance);
    const auto macro_it = database.get_instance_name_to_idx_map().find(conn.macro_instance);
    if (pad_it == database.get_instance_name_to_idx_map().end() || macro_it == database.get_instance_name_to_idx_map().end()) {
      spec.failure = "UNKNOWN_INSTANCE";
      continue;
    }
    const Instance& pad_inst = database.get_instance_list()[pad_it->second];
    const Instance& macro_inst = database.get_instance_list()[macro_it->second];
    if (!pad_inst.get_placed() || pad_inst.is_delete_instance() || !macro_inst.get_placed() || macro_inst.is_delete_instance()) {
      spec.failure = "UNPLACED_TERMINAL";
      continue;
    }
    spec.pad_inst = &pad_inst;
    spec.macro_inst = &macro_inst;
    spec.pad_owner = drc.instance_owner.contains(pad_inst.get_name()) ? drc.instance_owner.at(pad_inst.get_name()) : -1;
    spec.macro_owner = drc.instance_owner.contains(macro_inst.get_name()) ? drc.instance_owner.at(macro_inst.get_name()) : -1;
    spec.pad_side = getInstanceDieSide(database, pad_inst);
    spec.pad_shapes = get_placed_pin_shapes(pad_inst, conn.pad_pin);
    spec.macro_shapes = get_placed_pin_shapes(macro_inst, conn.macro_pin);
    if (spec.pad_shapes.empty() || spec.macro_shapes.empty()) {
      spec.failure = "NO_TERMINAL_GEOMETRY";
      continue;
    }

    // Use a common width so a narrower reachable port can still be selected.
    int32_t derived_width = 0;
    int32_t macro_min_order = INT32_MAX;
    for (const auto& shape : spec.macro_shapes) {
      const auto* layer = findRoutingLayer(shape.get_layer_name());
      const int32_t span = std::min(shape.get_width(), shape.get_height());
      if (layer && span >= layer->get_min_width() && span > 0) {
        macro_min_order = std::min(macro_min_order, layer->get_order());
        derived_width = derived_width == 0 ? span : std::min(derived_width, span);
      }
    }
    derived_width = FPUTIL.alignDown(derived_width, 2 * grid);
    if (derived_width <= 0) {
      spec.failure = "INVALID_WIRE_WIDTH";
      continue;
    }
    spec.nominal_width = derived_width;

    // Derive allowed layer stack from terminal layers and technology via/width capability.
    int32_t pad_top_order = -1;
    for (const auto& [lname, bars] : selectCoreFacingPadShapes(spec.pad_shapes, spec.pad_side)) {
      if (!bars.empty()) {
        if (const auto* rl = findRoutingLayer(lname); rl != nullptr) {
          pad_top_order = std::max(pad_top_order, rl->get_order());
        }
      }
    }
    const int32_t min_order = std::min(pad_top_order >= 0 ? pad_top_order : macro_min_order, macro_min_order);
    const PlanarRect sq_box(0, 0, derived_width, derived_width);
    for (const RoutingLayer* rl : all_layers_sorted) {
      if (rl->get_order() < min_order) {
        continue;
      }
      if (rl->get_min_width() > derived_width || (rl->get_max_width() > 0 && derived_width > rl->get_max_width())) {
        continue;
      }
      if (!spec.allowed_layers.empty()) {
        const RoutingLayer* prev = spec.allowed_layers.back();
        const auto landings = enumerateContainedViaLandings(prev->get_name(), sq_box, rl->get_name(), sq_box, sq_box, grid, /*min_cuts=*/2);
        if (landings.empty()) {
          // Stop ascending when the next layer cannot host a legal multi-cut transition
          // at the nominal width (naturally excludes coarse top redistribution layers).
          break;
        }
      }
      spec.allowed_layers.push_back(rl);
    }
    if (spec.allowed_layers.empty()) {
      spec.failure = "NO_ROUTING_LAYER";
      continue;
    }

    spec.initial_macro_exit_count = static_cast<int32_t>(build_macro_exits(spec).size());
    spec.initial_pad_exit_count = static_cast<int32_t>(build_pad_exits(spec).size());
  }

  // Group by net before ordering. Keep the seed pair first within each net.
  std::map<int32_t, std::vector<size_t>> branches;
  std::vector<int32_t> base_order;
  for (size_t i = 0; i < tasks.size(); ++i) {
    auto& group = branches[tasks[i].conn.net_idx];
    if (group.empty()) {
      base_order.push_back(tasks[i].conn.net_idx);
    } else {
      const auto& seed = tasks[group.front()].conn;
      tasks[i].tree_at_pad = seed.pad_instance == tasks[i].conn.pad_instance && seed.pad_pin == tasks[i].conn.pad_pin;
      tasks[i].tree_at_macro = !tasks[i].tree_at_pad;
    }
    group.push_back(i);
  }
  auto priority = [&](int32_t net) {
    const auto& first = tasks[branches.at(net).front()];
    return std::tie(first.initial_macro_exit_count, first.initial_pad_exit_count, first.conn.net_name);
  };
  std::sort(base_order.begin(), base_order.end(), [&](int32_t a, int32_t b) { return priority(a) < priority(b); });

  struct RouteSolution
  {
    std::vector<PGSegment> segments;
    std::map<std::string, int64_t> length_by_layer;
    int32_t total_vias = 0;
    int32_t total_cuts = 0;
    double est_resistance_ohm = 0.0;
    std::string failure_reason;
  };

  auto validate_candidate_route = [&](const TaskSpec& task, std::vector<PGSegment>& candidate, std::string& reason) -> bool {
    // 1. Merge collinear runs and apply exact via-enclosure adjustment locally.
    candidate = mergeDedicatedCollinearSegments(candidate);
    FPI.applyViaEnclosureAdjustment(candidate);
    // Verify idempotence so export-time adjustment cannot mutate validated geometry.
    auto probe_second = candidate;
    FPI.applyViaEnclosureAdjustment(probe_second);
    if (probe_second.size() != candidate.size()) {
      reason = "ENCLOSURE_ADJUSTMENT_NOT_IDEMPOTENT";
      return false;
    }
    for (size_t i = 0; i < candidate.size(); ++i) {
      if (candidate[i].is_line()
          && (candidate[i].get_start_x() != probe_second[i].get_start_x() || candidate[i].get_start_y() != probe_second[i].get_start_y()
              || candidate[i].get_end_x() != probe_second[i].get_end_x() || candidate[i].get_end_y() != probe_second[i].get_end_y())) {
        reason = "ENCLOSURE_ADJUSTMENT_NOT_IDEMPOTENT";
        return false;
      }
    }

    // 2. Re-check every finalized segment & via against DRC, OBS, cut rules, and macro halos.
    std::map<std::string, std::vector<PlanarRect>> metal_by_layer;
    std::map<std::string, std::vector<PlanarRect>> pins_by_layer;
    for (const auto& s : task.pad_shapes) pins_by_layer[s.get_layer_name()].push_back(s);
    for (const auto& s : task.macro_shapes) pins_by_layer[s.get_layer_name()].push_back(s);

    std::vector<std::vector<InstancePinShape>> via_cut_groups;
    std::set<int32_t> via_layer_orders;
    for (auto& seg : candidate) {
      if (seg.is_line()) {
        const PlanarRect rect = wireRect(seg);
        metal_by_layer[seg.get_layer_name()].push_back(rect);
        const PlanarRect* auth_pin = nullptr;
        int32_t auth_owner = -1;
        int32_t exempt_halo_owner = -1;
        for (const auto& mp : task.macro_shapes) {
          if (mp.get_layer_name() == seg.get_layer_name() && rectsPositiveOverlap(rect, mp)) {
            auth_pin = &mp;
            auth_owner = task.macro_owner;
            exempt_halo_owner = task.macro_owner;
            break;
          }
        }
        if (auth_pin == nullptr) {
          for (const auto& pp : task.pad_shapes) {
            if (pp.get_layer_name() == seg.get_layer_name() && rectsPositiveOverlap(rect, pp)) {
              auth_pin = &pp;
              auth_owner = task.pad_owner;
              break;
            }
          }
        }
        if (!drc.isMetalClear(seg.get_layer_name(), rect, task.conn.net_idx, auth_pin, auth_owner, true, exempt_halo_owner)) {
          reason = "FINAL_METAL_DRC_BLOCKED_" + seg.get_layer_name();
          return false;
        }
      } else if (seg.get_type() == PGSegmentType::kVia) {
        const PlanarRect* auth_bot = nullptr;
        int32_t auth_owner = -1;
        const auto vshapes = viaLayerShapes(seg, technology_rules);
        if (vshapes.empty()) {
          reason = "ILLEGAL_VIA_STACK";
          return false;
        }
        for (const auto& vs : vshapes) {
          if (const auto* rl = findRoutingLayer(vs.get_layer_name()); rl != nullptr) {
            via_layer_orders.insert(rl->get_order());
          }
          metal_by_layer[vs.get_layer_name()].push_back(vs);
          if (vs.get_layer_name() == seg.get_bottom_layer_name()) {
            for (const auto& mp : task.macro_shapes) {
              if (mp.get_layer_name() == vs.get_layer_name() && rectContains(mp, vs)) {
                auth_bot = &mp;
                auth_owner = task.macro_owner;
                break;
              }
            }
            for (const auto& pp : task.pad_shapes) {
              if (pp.get_layer_name() == vs.get_layer_name() && rectContains(pp, vs)) {
                auth_bot = &pp;
                auth_owner = task.pad_owner;
                break;
              }
            }
          }
        }
        if (!drc.isViaClear(seg, task.conn.net_idx, auth_bot, auth_owner)) {
          reason = "FINAL_VIA_DRC_BLOCKED";
          return false;
        }
        if (technology_rules) {
          via_cut_groups.push_back(FPI.getPGViaCutShapes(seg));
        }
      }
    }

    // 3. Same-net polygon legality per layer (min-area, max-width, notches, enclosed area).
    for (const auto& [layer_name, rects] : metal_by_layer) {
      const RoutingLayer* rl = findRoutingLayer(layer_name);
      if (rl == nullptr) {
        reason = "UNKNOWN_LAYER";
        return false;
      }
      const auto pin_it = pins_by_layer.find(layer_name);
      static const std::vector<PlanarRect> kEmptyPins;
      if (!validateSameNetLayerPolygons(*rl, rects, pin_it == pins_by_layer.end() ? kEmptyPins : pin_it->second)) {
        reason = "SAME_NET_POLYGON_ILLEGAL_" + layer_name;
        return false;
      }
    }

    // 4. Same-net cut-array clearance between distinct vias of this route.
    for (size_t i = 0; i < via_cut_groups.size(); ++i) {
      for (size_t j = i + 1; j < via_cut_groups.size(); ++j) {
        for (const auto& a : via_cut_groups[i]) {
          const int32_t same_sp = FPI.getCutLayerSpacing(a.get_layer_name(), true);
          for (const auto& b : via_cut_groups[j]) {
            if (a.get_layer_name() == b.get_layer_name() && rectsConflictWithSpacing(a, b, same_sp)) {
              reason = "SAME_NET_CUT_SPACING_" + a.get_layer_name();
              return false;
            }
          }
        }
      }
    }

    // The first branch establishes the cross-layer supply reference.
    if (!task.tree_at_pad && !task.tree_at_macro && via_layer_orders.size() < 2) {
      reason = "NO_CROSS_LAYER_SUPPLY_REF_VIA";
      return false;
    }

    // 6. Physical connectivity check (positive-area landings, zero islands).
    struct NodeRect
    {
      std::string layer;
      PlanarRect rect;
      int32_t cid = -1;
      bool is_pin = false;
    };
    std::vector<NodeRect> nodes;
    for (const auto& p : task.pad_shapes) nodes.push_back({p.get_layer_name(), p, 0, true});
    for (const auto& p : task.macro_shapes) nodes.push_back({p.get_layer_name(), p, 1, true});
    int32_t next_cid = 2;
    for (auto& seg : candidate) {
      const int32_t cid = next_cid++;
      if (seg.is_line()) {
        nodes.push_back({seg.get_layer_name(), wireRect(seg), cid, false});
      } else if (seg.get_type() == PGSegmentType::kVia) {
        for (const auto& vs : viaLayerShapes(seg, technology_rules)) {
          nodes.push_back({vs.get_layer_name(), vs, cid, false});
        }
      }
    }
    std::vector<int32_t> parent(next_cid);
    std::iota(parent.begin(), parent.end(), 0);
    auto root = [&](int32_t x) {
      while (parent[x] != x) {
        parent[x] = parent[parent[x]];
        x = parent[x];
      }
      return x;
    };
    for (size_t i = 0; i < nodes.size(); ++i) {
      for (size_t j = i + 1; j < nodes.size(); ++j) {
        if (nodes[i].cid == nodes[j].cid || nodes[i].layer != nodes[j].layer) {
          continue;
        }
        if (nodes[i].is_pin && nodes[j].is_pin) {
          continue;
        }
        if (rectsPositiveOverlap(nodes[i].rect, nodes[j].rect)) {
          parent[root(nodes[j].cid)] = root(nodes[i].cid);
        }
      }
    }
    const int32_t r0 = root(0);
    if (root(1) != r0) {
      reason = "ENDPOINTS_DISCONNECTED";
      return false;
    }
    for (int32_t cid = 2; cid < next_cid; ++cid) {
      if (root(cid) != r0) {
        reason = "DISCONNECTED_ISLAND";
        return false;
      }
    }
    return true;
  };

  auto route_single_task = [&](TaskSpec task, const std::vector<PGSegment>& accepted_overlay) -> RouteSolution {
    RouteSolution sol;
    auto pad_exits = task.tree_at_pad ? std::vector<DedicatedAccessPoint>{} : build_pad_exits(task);
    auto macro_exits = task.tree_at_macro ? std::vector<DedicatedAccessPoint>{} : build_macro_exits(task);
    if (task.tree_at_pad || task.tree_at_macro) {
      // The existing tree is one connected conductor. Use real wire interiors
      // as attachment points and require positive overlap during validation.
      auto& exits = task.tree_at_pad ? pad_exits : macro_exits;
      auto& shapes = task.tree_at_pad ? task.pad_shapes : task.macro_shapes;
      shapes.clear();
      (task.tree_at_pad ? task.pad_owner : task.macro_owner) = -1;
      for (const auto& segment : accepted_overlay) {
        if (!segment.is_line() || segment.get_net_name() != task.conn.net_name) {
          continue;
        }
        const auto rect = wireRect(segment);
        auto& shape = shapes.emplace_back();
        shape.set_layer_name(segment.get_layer_name());
        shape.set_rect(rect.get_ll_x(), rect.get_ll_y(), rect.get_ur_x(), rect.get_ur_y());
        const bool vertical = segment.is_vertical();
        const int32_t lo = vertical ? rect.get_ll_y() : rect.get_ll_x();
        const int32_t hi = vertical ? rect.get_ur_y() : rect.get_ur_x();
        const int32_t inset = std::min(segment.get_width(), hi - lo) / 2;
        for (int32_t pos : {lo + inset, (lo + hi) / 2, hi - inset}) {
          const int32_t x = vertical ? segment.get_start_x() : snap(pos);
          const int32_t y = vertical ? snap(pos) : segment.get_start_y();
          exits.push_back({segment.get_layer_name(), x, y, rect, -1, 0.0, true, {}});
        }
      }
    }
    if (pad_exits.empty()) {
      sol.failure_reason = "NO_LEGAL_PAD_EXIT";
      return sol;
    }
    if (macro_exits.empty()) {
      sol.failure_reason = "NO_LEGAL_MACRO_EXIT";
      return sol;
    }

    const int32_t w = task.nominal_width;
    const int32_t hw = w / 2;
    const size_t num_layers = task.allowed_layers.size();
    std::map<std::string, size_t> layer_to_idx;
    bool use_resistance = true;
    double min_r_per_unit = std::numeric_limits<double>::max();
    for (size_t li = 0; li < num_layers; ++li) {
      layer_to_idx[task.allowed_layers[li]->get_name()] = li;
      const double rsq = task.allowed_layers[li]->get_resistance_per_sq();
      if (rsq <= 0.0) {
        use_resistance = false;
      } else {
        min_r_per_unit = std::min(min_r_per_unit, rsq / static_cast<double>(w));
      }
    }
    if (!use_resistance) {
      min_r_per_unit = 1.0 / static_cast<double>(dbu);
    }

    // Build shared sparse X/Y coordinate grids covering perimeter corridors,
    // macro halo lanes, access points, accepted-route sidesteps, and legal core stripe slots.
    std::vector<int32_t> xs;
    std::vector<int32_t> ys;
    auto push_x = [&](int32_t x) {
      x = snap(x);
      if (x - hw >= io_inner.get_ll_x() && x + hw <= io_inner.get_ur_x()) {
        xs.push_back(x);
      }
    };
    auto push_y = [&](int32_t y) {
      y = snap(y);
      if (y - hw >= io_inner.get_ll_y() && y + hw <= io_inner.get_ur_y()) {
        ys.push_back(y);
      }
    };

    for (const auto& e : pad_exits) {
      xs.push_back(e.x);
      ys.push_back(e.y);
    }
    for (const auto& e : macro_exits) {
      xs.push_back(e.x);
      ys.push_back(e.y);
    }

    // Perimeter channel parallel lanes (West, East, South, North).
    int32_t max_layer_sp = 0;
    for (const RoutingLayer* rl : task.allowed_layers) {
      max_layer_sp = std::max(max_layer_sp, std::max(0, rl->get_spacing()));
    }
    const int32_t lane_pitch = FPUTIL.alignUp(w + std::max(max_layer_sp, 2 * grid) + dbu / 2, 2 * grid);
    auto add_band_lanes = [&](int32_t lo, int32_t hi, bool is_x, int32_t max_lanes) {
      const int32_t first = FPUTIL.alignUp(lo + hw + max_layer_sp + grid, grid);
      const int32_t last = FPUTIL.alignDown(hi - hw - max_layer_sp - grid, grid);
      if (first > last) {
        return;
      }
      int32_t count = 0;
      for (int32_t c = first; c <= last && count < max_lanes; c += lane_pitch, ++count) {
        if (is_x) push_x(c);
        else push_y(c);
      }
      if (is_x) push_x(last);
      else push_y(last);
    };
    add_band_lanes(io_inner.get_ll_x(), core.get_ll_x(), true, 6);
    add_band_lanes(core.get_ur_x(), io_inner.get_ur_x(), true, 6);
    add_band_lanes(io_inner.get_ll_y(), core.get_ll_y(), false, 6);
    add_band_lanes(core.get_ur_y(), io_inner.get_ur_y(), false, 6);

    // Ring-straddling transition lanes so dedicated analog routes can change layer
    // immediately outside and inside core power rings without cutting them.
    for (const auto& ring_group : pg_model.get_ring_groups()) {
      const int32_t ring_clear = FPUTIL.alignUp(hw + max_layer_sp + grid, grid);
      push_x(ring_group.outer_outline.get_ll_x() - ring_clear);
      push_x(ring_group.outer_outline.get_ur_x() + ring_clear);
      push_y(ring_group.outer_outline.get_ll_y() - ring_clear);
      push_y(ring_group.outer_outline.get_ur_y() + ring_clear);
      push_x(ring_group.inner_outline.get_ll_x() + ring_clear);
      push_x(ring_group.inner_outline.get_ur_x() - ring_clear);
      push_y(ring_group.inner_outline.get_ll_y() + ring_clear);
      push_y(ring_group.inner_outline.get_ur_y() - ring_clear);
    }

    // Macro halo lanes on all 4 sides of the target macro.
    const PlanarRect halo = compute_macro_routing_halo(*task.macro_inst);
    for (int32_t k = 0; k < 4; ++k) {
      const int32_t offset = hw + grid + k * lane_pitch;
      push_x(halo.get_ll_x() - offset);
      push_x(halo.get_ur_x() + offset);
      push_y(halo.get_ll_y() - offset);
      push_y(halo.get_ur_y() + offset);
    }

    // Legal core-stripe free slots (local around macro/PAD + coarse core bridges).
    const int32_t local_margin = 90 * dbu;
    const PlanarRect& mbox = task.macro_inst->get_bounding_rect();
    const PlanarRect& pbox = task.pad_inst->get_bounding_rect();
    auto near_target = [&](int32_t c, bool is_x) {
      const int32_t m_lo = is_x ? mbox.get_ll_x() : mbox.get_ll_y();
      const int32_t m_hi = is_x ? mbox.get_ur_x() : mbox.get_ur_y();
      const int32_t p_lo = is_x ? pbox.get_ll_x() : pbox.get_ll_y();
      const int32_t p_hi = is_x ? pbox.get_ur_x() : pbox.get_ur_y();
      return (c >= m_lo - local_margin && c <= m_hi + local_margin) || (c >= p_lo - local_margin && c <= p_hi + local_margin);
    };
    for (const RoutingLayer* rl : task.allowed_layers) {
      const int32_t req_sp = std::max(0, FPI.getRoutingLayerSpacing(rl->get_name(), w, 10 * w));
      const int32_t min_slot = w + 2 * req_sp;
      if (const auto it = vertical_stripe_x_by_layer.find(rl->get_name()); it != vertical_stripe_x_by_layer.end()) {
        std::vector<int32_t> far_slots;
        for (size_t i = 0; i + 1 < it->second.size(); ++i) {
          const int32_t g_lo = it->second[i].second;
          const int32_t g_hi = it->second[i + 1].first;
          if (g_hi - g_lo >= min_slot) {
            const int32_t mid = snap((g_lo + g_hi) / 2);
            if (near_target(mid, true)) {
              push_x(mid);
            } else {
              far_slots.push_back(mid);
            }
          }
        }
        const size_t stride = std::max<size_t>(1, far_slots.size() / 12);
        for (size_t i = 0; i < far_slots.size(); i += stride) {
          push_x(far_slots[i]);
        }
      }
      if (const auto it = horizontal_stripe_y_by_layer.find(rl->get_name()); it != horizontal_stripe_y_by_layer.end()) {
        std::vector<int32_t> far_slots;
        for (size_t i = 0; i + 1 < it->second.size(); ++i) {
          const int32_t g_lo = it->second[i].second;
          const int32_t g_hi = it->second[i + 1].first;
          if (g_hi - g_lo >= min_slot) {
            const int32_t mid = snap((g_lo + g_hi) / 2);
            if (near_target(mid, false)) {
              push_y(mid);
            } else {
              far_slots.push_back(mid);
            }
          }
        }
        const size_t stride = std::max<size_t>(1, far_slots.size() / 12);
        for (size_t i = 0; i < far_slots.size(); i += stride) {
          push_y(far_slots[i]);
        }
      }
    }

    // Sidestep lanes next to already-accepted dedicated trunks.
    for (const auto& seg : accepted_overlay) {
      if (!seg.is_line()) {
        continue;
      }
      const int32_t shift = FPUTIL.alignUp((seg.get_width() + w) / 2 + max_layer_sp + grid, grid);
      if (seg.is_vertical()) {
        push_x(seg.get_start_x() - shift);
        push_x(seg.get_start_x() + shift);
      } else if (seg.is_horizontal()) {
        push_y(seg.get_start_y() - shift);
        push_y(seg.get_start_y() + shift);
      }
    }

    std::sort(xs.begin(), xs.end());
    xs.erase(std::unique(xs.begin(), xs.end()), xs.end());
    std::sort(ys.begin(), ys.end());
    ys.erase(std::unique(ys.begin(), ys.end()), ys.end());
    if (xs.empty() || ys.empty()) {
      sol.failure_reason = "EMPTY_ROUTING_GRID";
      return sol;
    }

    const size_t nx = xs.size();
    const size_t ny = ys.size();
    auto find_x = [&](int32_t x) -> int32_t {
      const auto it = std::lower_bound(xs.begin(), xs.end(), x);
      return (it != xs.end() && *it == x) ? static_cast<int32_t>(it - xs.begin()) : -1;
    };
    auto find_y = [&](int32_t y) -> int32_t {
      const auto it = std::lower_bound(ys.begin(), ys.end(), y);
      return (it != ys.end() && *it == y) ? static_cast<int32_t>(it - ys.begin()) : -1;
    };

    // Map goals: (layer_idx, ix, iy) -> best macro exit index.
    std::map<std::tuple<size_t, int32_t, int32_t>, size_t> goal_map;
    std::vector<std::pair<int32_t, int32_t>> goal_coords;
    for (size_t gi = 0; gi < macro_exits.size(); ++gi) {
      const auto l_it = layer_to_idx.find(macro_exits[gi].layer);
      if (l_it == layer_to_idx.end()) {
        continue;
      }
      const int32_t ix = find_x(macro_exits[gi].x);
      const int32_t iy = find_y(macro_exits[gi].y);
      if (ix < 0 || iy < 0) {
        continue;
      }
      auto key = std::tuple{l_it->second, ix, iy};
      auto [it, inserted] = goal_map.emplace(key, gi);
      if (!inserted && macro_exits[gi].access_cost < macro_exits[it->second].access_cost) {
        it->second = gi;
      }
      goal_coords.emplace_back(macro_exits[gi].x, macro_exits[gi].y);
    }
    if (goal_map.empty()) {
      sol.failure_reason = "NO_MAPPABLE_MACRO_GOAL";
      return sol;
    }

    // Memoized lazy edge & via legality checks.
    const size_t grid_cells = num_layers * nx * ny;
    std::vector<int8_t> h_edge_cache(grid_cells, -1);
    std::vector<int8_t> v_edge_cache(grid_cells, -1);
    std::vector<int8_t> via_cache(grid_cells, -1);
    std::vector<ViaLandingCandidate> via_landing_cache(grid_cells);

    auto cell_id = [&](size_t li, int32_t ix, int32_t iy) -> size_t { return (li * nx + static_cast<size_t>(ix)) * ny + static_cast<size_t>(iy); };

    auto check_h_edge = [&](size_t li, int32_t ix0, int32_t iy) -> bool {
      const size_t cid = cell_id(li, ix0, iy);
      if (h_edge_cache[cid] >= 0) {
        return h_edge_cache[cid] == 1;
      }
      const PlanarRect rect(xs[ix0] - hw, ys[iy] - hw, xs[ix0 + 1] + hw, ys[iy] + hw);
      const bool ok = drc.isMetalClear(task.allowed_layers[li]->get_name(), rect, task.conn.net_idx);
      h_edge_cache[cid] = ok ? 1 : 0;
      return ok;
    };
    auto check_v_edge = [&](size_t li, int32_t ix, int32_t iy0) -> bool {
      const size_t cid = cell_id(li, ix, iy0);
      if (v_edge_cache[cid] >= 0) {
        return v_edge_cache[cid] == 1;
      }
      const PlanarRect rect(xs[ix] - hw, ys[iy0] - hw, xs[ix] + hw, ys[iy0 + 1] + hw);
      const bool ok = drc.isMetalClear(task.allowed_layers[li]->get_name(), rect, task.conn.net_idx);
      v_edge_cache[cid] = ok ? 1 : 0;
      return ok;
    };
    auto check_via_up = [&](size_t li, int32_t ix, int32_t iy) -> bool {
      if (li + 1 >= num_layers) {
        return false;
      }
      const size_t cid = cell_id(li, ix, iy);
      if (via_cache[cid] >= 0) {
        return via_cache[cid] == 1;
      }
      const PlanarRect box(xs[ix] - hw, ys[iy] - hw, xs[ix] + hw, ys[iy] + hw);
      const auto landings = enumerateContainedViaLandings(task.allowed_layers[li]->get_name(), box, task.allowed_layers[li + 1]->get_name(), box, box, grid,
                                                          /*min_cuts=*/2);
      for (const auto& cand : landings) {
        PGSegment via;
        via.set_net_name(task.conn.net_name);
        via.set_type(PGSegmentType::kVia);
        via.set_bottom_layer_name(task.allowed_layers[li]->get_name());
        via.set_top_layer_name(task.allowed_layers[li + 1]->get_name());
        via.set_start_coord(cand.x, cand.y);
        via.set_end_coord(cand.x, cand.y);
        via.set_via_width(cand.width);
        via.set_via_height(cand.height);
        via.set_generated(true);
        if (drc.isViaClear(via, task.conn.net_idx)) {
          via_landing_cache[cid] = cand;
          via_cache[cid] = 1;
          return true;
        }
      }
      via_cache[cid] = 0;
      return false;
    };

    // State index packs (li, ix, iy, incoming_dir in {0,1,2}, has_via in {0,1}).
    const size_t num_states = grid_cells * 6;
    auto encode_state = [&](size_t li, int32_t ix, int32_t iy, DedicatedDir dir, bool has_via) -> size_t {
      return (cell_id(li, ix, iy) * 3 + static_cast<size_t>(dir)) * 2 + (has_via ? 1 : 0);
    };
    auto decode_state = [&](size_t s, size_t& li, int32_t& ix, int32_t& iy, DedicatedDir& dir, bool& has_via) {
      has_via = (s & 1) != 0;
      s >>= 1;
      dir = static_cast<DedicatedDir>(s % 3);
      s /= 3;
      iy = static_cast<int32_t>(s % ny);
      s /= ny;
      ix = static_cast<int32_t>(s % nx);
      li = s / nx;
    };

    auto heuristic = [&](int32_t x, int32_t y) -> double {
      int64_t best = INT64_MAX;
      for (const auto& [gx, gy] : goal_coords) {
        best = std::min(best, std::abs(int64_t(x) - gx) + std::abs(int64_t(y) - gy));
      }
      return min_r_per_unit * static_cast<double>(best);
    };

    const double bend_penalty = use_resistance ? (0.05) : 5.0;
    const double via_penalty = use_resistance ? (0.35) : 15.0;

    std::vector<double> dist(num_states, std::numeric_limits<double>::infinity());
    std::vector<size_t> prev_state(num_states, num_states);
    std::vector<int32_t> source_exit_idx(num_states, -1);

    using PQItem = std::pair<double, size_t>;
    std::priority_queue<PQItem, std::vector<PQItem>, std::greater<PQItem>> pq;

    for (size_t pi = 0; pi < pad_exits.size(); ++pi) {
      const auto l_it = layer_to_idx.find(pad_exits[pi].layer);
      if (l_it == layer_to_idx.end()) {
        continue;
      }
      const int32_t ix = find_x(pad_exits[pi].x);
      const int32_t iy = find_y(pad_exits[pi].y);
      if (ix < 0 || iy < 0) {
        continue;
      }
      const size_t st = encode_state(l_it->second, ix, iy, DedicatedDir::kNone, pad_exits[pi].includes_via);
      if (pad_exits[pi].access_cost < dist[st]) {
        dist[st] = pad_exits[pi].access_cost;
        source_exit_idx[st] = static_cast<int32_t>(pi);
        pq.emplace(dist[st] + heuristic(xs[ix], ys[iy]), st);
      }
    }

    auto in_perimeter = [&](int32_t x, int32_t y) {
      return x < core.get_ll_x() || x > core.get_ur_x() || y < core.get_ll_y() || y > core.get_ur_y();
    };

    size_t best_goal_state = num_states;
    size_t best_macro_exit_idx = 0;
    double best_total_cost = std::numeric_limits<double>::infinity();

    while (!pq.empty()) {
      const auto [f_val, cur] = pq.top();
      pq.pop();
      if (f_val >= best_total_cost) {
        break;
      }
      size_t li = 0;
      int32_t ix = 0;
      int32_t iy = 0;
      DedicatedDir inc = DedicatedDir::kNone;
      bool has_via = false;
      decode_state(cur, li, ix, iy, inc, has_via);
      const double cur_g = dist[cur];
      if (cur_g + heuristic(xs[ix], ys[iy]) > f_val + 1e-9) {
        continue;
      }

      if (const auto g_it = goal_map.find({li, ix, iy}); g_it != goal_map.end()) {
        if (has_via || macro_exits[g_it->second].includes_via) {
          const double total = cur_g + macro_exits[g_it->second].access_cost;
          if (total < best_total_cost) {
            best_total_cost = total;
            best_goal_state = cur;
            best_macro_exit_idx = g_it->second;
          }
        }
      }

      const RoutingLayer* rl = task.allowed_layers[li];
      const double unit_cost = use_resistance ? (rl->get_resistance_per_sq() / static_cast<double>(w)) : (1.0 / static_cast<double>(dbu));
      const bool perim = in_perimeter(xs[ix], ys[iy]);
      const double nonpref_mult = perim ? 1.05 : 1.25;

      auto relax = [&](size_t nxt, double next_g, int32_t nx_c, int32_t ny_c) {
        if (next_g < dist[nxt]) {
          dist[nxt] = next_g;
          prev_state[nxt] = cur;
          source_exit_idx[nxt] = source_exit_idx[cur];
          pq.emplace(next_g + heuristic(nx_c, ny_c), nxt);
        }
      };

      // Horizontal neighbors.
      const double h_mult = rl->get_prefer_direction() == Direction::kHorizontal ? 1.0 : nonpref_mult;
      const double h_bend = (inc == DedicatedDir::kVertical) ? bend_penalty : 0.0;
      if (ix > 0 && check_h_edge(li, ix - 1, iy)) {
        const double step = unit_cost * static_cast<double>(xs[ix] - xs[ix - 1]) * h_mult + h_bend;
        relax(encode_state(li, ix - 1, iy, DedicatedDir::kHorizontal, has_via), cur_g + step, xs[ix - 1], ys[iy]);
      }
      if (ix + 1 < static_cast<int32_t>(nx) && check_h_edge(li, ix, iy)) {
        const double step = unit_cost * static_cast<double>(xs[ix + 1] - xs[ix]) * h_mult + h_bend;
        relax(encode_state(li, ix + 1, iy, DedicatedDir::kHorizontal, has_via), cur_g + step, xs[ix + 1], ys[iy]);
      }

      // Vertical neighbors.
      const double v_mult = rl->get_prefer_direction() == Direction::kVertical ? 1.0 : nonpref_mult;
      const double v_bend = (inc == DedicatedDir::kHorizontal) ? bend_penalty : 0.0;
      if (iy > 0 && check_v_edge(li, ix, iy - 1)) {
        const double step = unit_cost * static_cast<double>(ys[iy] - ys[iy - 1]) * v_mult + v_bend;
        relax(encode_state(li, ix, iy - 1, DedicatedDir::kVertical, has_via), cur_g + step, xs[ix], ys[iy - 1]);
      }
      if (iy + 1 < static_cast<int32_t>(ny) && check_v_edge(li, ix, iy)) {
        const double step = unit_cost * static_cast<double>(ys[iy + 1] - ys[iy]) * v_mult + v_bend;
        relax(encode_state(li, ix, iy + 1, DedicatedDir::kVertical, has_via), cur_g + step, xs[ix], ys[iy + 1]);
      }

      // Adjacent-layer via transitions.
      if (li + 1 < num_layers && check_via_up(li, ix, iy)) {
        relax(encode_state(li + 1, ix, iy, DedicatedDir::kNone, true), cur_g + via_penalty, xs[ix], ys[iy]);
      }
      if (li > 0 && check_via_up(li - 1, ix, iy)) {
        relax(encode_state(li - 1, ix, iy, DedicatedDir::kNone, true), cur_g + via_penalty, xs[ix], ys[iy]);
      }
    }

    if (best_goal_state == num_states) {
      sol.failure_reason = "NO_DRC_CLEAN_PATH";
      return sol;
    }

    // Reconstruct path from PAD exit to Macro exit.
    std::vector<size_t> chain;
    for (size_t st = best_goal_state; st != num_states; st = prev_state[st]) {
      chain.push_back(st);
    }
    std::reverse(chain.begin(), chain.end());

    const int32_t chosen_pad_idx = source_exit_idx[best_goal_state];
    std::vector<PGSegment> candidate = pad_exits[chosen_pad_idx].preamble;
    for (size_t i = 0; i + 1 < chain.size(); ++i) {
      size_t li0 = 0, li1 = 0;
      int32_t ix0 = 0, iy0 = 0, ix1 = 0, iy1 = 0;
      DedicatedDir d0, d1;
      bool v0 = false, v1 = false;
      decode_state(chain[i], li0, ix0, iy0, d0, v0);
      decode_state(chain[i + 1], li1, ix1, iy1, d1, v1);
      if (li0 != li1) {
        const size_t lo_li = std::min(li0, li1);
        const ViaLandingCandidate& land = via_landing_cache[cell_id(lo_li, ix0, iy0)];
        PGSegment via;
        via.set_net_name(task.conn.net_name);
        via.set_type(PGSegmentType::kVia);
        via.set_bottom_layer_name(task.allowed_layers[lo_li]->get_name());
        via.set_top_layer_name(task.allowed_layers[lo_li + 1]->get_name());
        via.set_start_coord(land.x, land.y);
        via.set_end_coord(land.x, land.y);
        via.set_via_width(land.width);
        via.set_via_height(land.height);
        via.set_generated(true);
        candidate.push_back(std::move(via));
      } else {
        // Extend both ends by hw so every L-bend and via landing has a full WxW overlap.
        PGSegment line;
        line.set_net_name(task.conn.net_name);
        line.set_layer_name(task.allowed_layers[li0]->get_name());
        line.set_type(PGSegmentType::kIoWire);
        line.set_width(w);
        line.set_generated(true);
        if (iy0 == iy1) {
          line.set_start_coord(std::min(xs[ix0], xs[ix1]) - hw, ys[iy0]);
          line.set_end_coord(std::max(xs[ix0], xs[ix1]) + hw, ys[iy0]);
        } else {
          line.set_start_coord(xs[ix0], std::min(ys[iy0], ys[iy1]) - hw);
          line.set_end_coord(xs[ix0], std::max(ys[iy0], ys[iy1]) + hw);
        }
        candidate.push_back(std::move(line));
      }
    }
    for (const auto& seg : macro_exits[best_macro_exit_idx].preamble) {
      candidate.push_back(seg);
    }

    if (!validate_candidate_route(task, candidate, sol.failure_reason)) {
      return sol;
    }

    // Collect telemetry for reporting.
    for (auto& seg : candidate) {
      if (seg.is_line()) {
        const int64_t len = seg.is_horizontal() ? std::abs(seg.get_end_x() - seg.get_start_x()) : std::abs(seg.get_end_y() - seg.get_start_y());
        sol.length_by_layer[seg.get_layer_name()] += len;
        if (const auto* rl = findRoutingLayer(seg.get_layer_name()); rl != nullptr && rl->get_resistance_per_sq() > 0.0 && seg.get_width() > 0) {
          sol.est_resistance_ohm += rl->get_resistance_per_sq() * static_cast<double>(len) / static_cast<double>(seg.get_width());
        }
      } else if (seg.get_type() == PGSegmentType::kVia) {
        ++sol.total_vias;
        if (technology_rules) {
          sol.total_cuts += static_cast<int32_t>(FPI.getPGViaCutShapes(seg).size());
        }
      }
    }
    sol.segments = std::move(candidate);
    return sol;
  };

  // Retry competing nets in deterministic orders. A failed branch rolls
  // back its entire net before another net sees the provisional geometry.
  std::vector<RouteSolution> final_solutions;
  std::vector<std::string> last_failures(tasks.size());
  size_t best_count = 0;
  std::vector<std::vector<int32_t>> orderings{base_order};
  auto permutation = base_order;
  std::sort(permutation.begin(), permutation.end());
  do {
    if (permutation != base_order) {
      orderings.push_back(permutation);
    }
  } while (orderings.size() < 24 && std::next_permutation(permutation.begin(), permutation.end()));
  for (const auto& order : orderings) {
    drc.clearOverlay();
    std::vector<PGSegment> accepted_overlay;
    std::vector<RouteSolution> attempt(tasks.size());
    std::vector<std::string> failures(tasks.size());
    std::vector<size_t> accepted;
    size_t solved = 0;
    bool retry_order = false;
    for (const int32_t net : order) {
      const auto& group = branches.at(net);
      const size_t checkpoint = accepted_overlay.size();
      std::string failure;
      for (size_t idx : group) {
        const auto& task = tasks[idx];
        failure = task.failure;
        if (!failure.empty()) {
          break;
        }
        attempt[idx] = route_single_task(task, accepted_overlay);
        if (attempt[idx].segments.empty()) {
          failure = attempt[idx].failure_reason;
          if (failure.empty()) {
            failure = "UNROUTED";
          }
          retry_order |= checkpoint > 0 && task.initial_pad_exit_count > 0 && task.initial_macro_exit_count > 0;
          break;
        }
        drc.addOverlaySegments(net, attempt[idx].segments);
        accepted_overlay.insert(accepted_overlay.end(), attempt[idx].segments.begin(), attempt[idx].segments.end());
      }
      if (failure.empty()) {
        ++solved;
        accepted.insert(accepted.end(), group.begin(), group.end());
      } else {
        for (size_t idx : group) {
          attempt[idx] = {};
          failures[idx] = failure;
        }
        if (accepted_overlay.size() != checkpoint) {
          accepted_overlay.resize(checkpoint);
          drc.clearOverlay();
          for (size_t idx : accepted) {
            drc.addOverlaySegments(tasks[idx].conn.net_idx, attempt[idx].segments);
          }
        }
      }
    }
    if (final_solutions.empty() || solved > best_count) {
      best_count = solved;
      final_solutions = std::move(attempt);
      last_failures = std::move(failures);
    }
    if (!retry_order || solved == branches.size()) {
      break;
    }
  }

  // Write dedicated diagnostics into pg_connectivity.rpt (appending after core report).
  std::ostringstream report_block;
  report_block << "[dedicated_pg]\n";
  for (size_t i = 0; i < tasks.size(); ++i) {
    const auto& task = tasks[i];
    if (!final_solutions[i].segments.empty()) {
      const auto& sol = final_solutions[i];
      report_block << task.conn.net_name << " " << task.conn.pad_instance << "/" << task.conn.pad_pin << " <-> " << task.conn.macro_instance << "/"
                   << task.conn.macro_pin << " width_um=" << std::fixed << std::setprecision(3) << (static_cast<double>(task.nominal_width) / dbu)
                   << " vias=" << sol.total_vias << " cuts=" << sol.total_cuts << " est_R_ohm=" << std::setprecision(2) << sol.est_resistance_ohm
                   << " lengths_um={";
      bool first_l = true;
      for (const auto& [ln, len] : sol.length_by_layer) {
        if (!first_l) report_block << ",";
        first_l = false;
        report_block << ln << ":" << std::setprecision(1) << (static_cast<double>(len) / dbu);
      }
      report_block << "}\n";
    } else {
      report_block << task.conn.net_name << " FAILED " << (last_failures[i].empty() ? "UNROUTED" : last_failures[i]) << "\n";
    }
  }
  if (!config.pg_temp_directory_path.empty()) {
    std::ofstream report(config.pg_temp_directory_path + "/pg_connectivity.rpt", std::ios::app);
    report << report_block.str();
  }

  std::string summary;
  for (const auto& [net, group] : branches) {
    const size_t first = group.front();
    if (!last_failures[first].empty()) {
      if (!summary.empty()) summary += ", ";
      summary += tasks[first].conn.net_name + "(" + last_failures[first] + ")";
    }
  }
  size_t committed_segments = 0;
  for (size_t i = 0; i < tasks.size(); ++i) {
    if (final_solutions[i].segments.empty()) {
      continue;
    }
    for (auto& seg : final_solutions[i].segments) {
      database.get_pg_segment_list().push_back(std::move(seg));
      ++committed_segments;
    }
    FPLOG.info(Loc::current(), "Dedicated PG '", tasks[i].conn.net_name, "': ", tasks[i].conn.pad_instance, "/", tasks[i].conn.pad_pin, " <-> ",
               tasks[i].conn.macro_instance, "/", tasks[i].conn.macro_pin, ", width=", static_cast<double>(tasks[i].nominal_width) / dbu,
               " um, vias=", final_solutions[i].total_vias, ", cuts=", final_solutions[i].total_cuts, ", est_R=", final_solutions[i].est_resistance_ohm,
               " ohm.");
  }

  FPLOG.info(Loc::current(), "Committed ", committed_segments, " dedicated PG segments across ", best_count, " net(s)", monitor.getStatsInfo());
  if (!summary.empty()) {
    FPLOG.error(Loc::current(), "Dedicated PG routing failed for ", summary, ". See pg_connectivity.rpt.");
  }
}

}  // namespace ifp

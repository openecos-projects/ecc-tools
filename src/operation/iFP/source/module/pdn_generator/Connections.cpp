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
#include <queue>

#include "DataManager.hpp"
#include "FPInterface.hpp"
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
  PGCutGeometryIndex cut_geometry(database);
  indexPlacedInstanceGeometry(geometry, database);
  indexPlacedInstanceCutGeometry(cut_geometry, database);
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
                                                  [&](PGSegment& via) { return viaClearsGeometry(via, geometry, net, technology_rules, &cut_geometry); });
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
  std::map<std::string, int32_t> instance_owner;
  int32_t next_owner = 0;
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
    const int32_t owner = next_owner++;
    instance_owner[instance.get_name()] = owner;
    auto& shapes = placed_shapes[instance.get_name()];
    if (master != nullptr) {
      shapes = FPI.getPlacedShapes(instance, master->get_pg_pin_shapes());
    } else {
      // Lightweight PDN fixtures may provide placed macro pin shapes directly
      // without constructing a CellMaster/IDB database.
      shapes = instance.get_pin_shape_list();
    }
    for (const auto& shape : shapes) {
      auto binding = bindings.find({instance.get_name(), shape.get_pin_name()});
      geometry.add(shape.get_layer_name(), shape, binding == bindings.end() ? -1 : binding->second);
    }
    if (instance.get_macro() && master != nullptr) {
      for (const auto& shape : instance.get_pin_shape_list()) {
        geometry.add(shape.get_layer_name(), shape, pinNet(bindings, instance, shape));
      }
    }
    if (master != nullptr) {
      for (const auto& shape : FPI.getPlacedShapes(instance, master->get_obstruction_shapes())) {
        const int32_t obs_owner = shape.get_pin_name().empty() ? owner : -1;
        geometry.add(shape.get_layer_name(), shape, pinNet(bindings, instance, shape), obs_owner);
      }
    }
  }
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
  // macro. Only the pin layer's own metal OBS can be ignored.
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
      // Connect every crossing on the lowest upper layer.  Climbing to a
      // higher layer from the same pin would stack vias through metal that may
      // not cross the pin, and stopping after the first crossing would leave
      // the macro tied to only one stripe.
      const int32_t lowest_layer_order = hits.empty() ? -1 : hits.front().layer_order;
      for (const Hit& hit : hits) {
        if (hit.layer_order != lowest_layer_order) {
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
            const auto* layer = findRoutingLayer(shape.get_layer_name());
            const PlanarRect placed(shape.get_ll_x() + center_x, shape.get_ll_y() + center_y, shape.get_ur_x() + center_x, shape.get_ur_y() + center_y);
            if (layer == nullptr
                || !geometry.clear(shape.get_layer_name(), placed, net_idx, std::max(0, layer->get_spacing()), nullptr,
                                   shape.get_layer_name() == pin->get_layer_name() ? owner : -1)) {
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
      const int32_t owner = instance_owner.at(terminal.first);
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
        for (const auto& layer : access_layers) {
          const int32_t route_width = std::max(candidate.width, FPUTIL.alignUp(findRoutingLayer(layer)->get_min_width(), 2 * grid));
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
              if (!geometry.clear(layer, wireRect(line), net_idx, std::max(0, findRoutingLayer(layer)->get_spacing()), nullptr,
                                  layer == pin_layer ? owner : -1)) {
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
                auto* routing_layer = findRoutingLayer(shape.get_layer_name());
                if (routing_layer == nullptr
                    || !geometry.clear(shape.get_layer_name(), shape, net_idx, std::max(0, routing_layer->get_spacing()), nullptr,
                                       shape.get_layer_name() == pin_layer ? owner : -1)) {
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
            success = true;
            break;
          }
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

}  // namespace ifp

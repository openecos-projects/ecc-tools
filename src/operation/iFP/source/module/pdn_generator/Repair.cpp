// ***************************************************************************************
// Copyright (c) 2023-2025 Peng Cheng Laboratory
// Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip
//
// iEDA is licensed under Mulan PSL v2.
// You can use this software according to the terms and conditions of the Mulan PSL v2.
// You may obtain a copy of Mulan PSL v2 at:
//
// http://license.coscl.org.cn/MulanPSL2
//
// THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
// EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT,
// MERCHANTABILITY OR FITNESS FOR A PARTICULAR PURPOSE.
// See the Mulan PSL v2 for more details.
// ***************************************************************************************

#include <fstream>
#include <functional>
#include <numeric>

#include "DataManager.hpp"
#include "FPHeader.hpp"
#include "FPInterface.hpp"
#include "IOCoreTasks.hpp"
#include "IOPadSource.hpp"
#include "Logger.hpp"
#include "Monitor.hpp"
#include "PDNGenerator.hpp"
#include "PGGeometry.hpp"
#include "PGModel.hpp"
#include "PGSegment.hpp"
#include "PlanarRect.hpp"
#include "Utility.hpp"

namespace ifp {

struct PGRepairGroup
{
  using Rail = std::pair<std::string, PlanarRect>;
  PGRepairGroup() = default;
  ~PGRepairGroup() = default;
  // getter
  std::string& get_net_name() { return _net_name; }
  PlanarRect& get_rail_rect() { return _rail_rect; }
  std::vector<Rail>& get_rails() { return _rails; }
  std::vector<PGSegment>& get_candidate_list() { return _candidate_list; }
  int32_t get_selected_idx() const { return _selected_idx; }
  // const getter
  const std::string& get_net_name() const { return _net_name; }
  const PlanarRect& get_rail_rect() const { return _rail_rect; }
  const std::vector<Rail>& get_rails() const { return _rails; }
  const std::vector<PGSegment>& get_candidate_list() const { return _candidate_list; }
  // setter
  void set_net_name(const std::string& net_name) { _net_name = net_name; }
  void set_rail_rect(const PlanarRect& rail_rect) { _rail_rect = rail_rect; }
  void set_selected_idx(int32_t selected_idx) { _selected_idx = selected_idx; }
  // function

 private:
  std::string _net_name;
  PlanarRect _rail_rect;
  std::vector<Rail> _rails;
  std::vector<PGSegment> _candidate_list;
  int32_t _selected_idx = -1;
};

void PDNGenerator::repairPGConnectivity(PGModel& pg_model)
{
  const auto supplied = getSupplyReachability(pg_model);
  const auto& segments = FPDM.getDatabase().get_pg_segment_list();
  std::set<std::string> isolated_rails, supplied_stripes;
  for (size_t i = 0; i < segments.size(); ++i) {
    if (!supplied[i] && segments[i].get_type() == PGSegmentType::kFollowPin && segments[i].is_horizontal()) {
      isolated_rails.insert(segments[i].get_layer_name());
    } else if (supplied[i] && (segments[i].get_type() == PGSegmentType::kStripe || segments[i].get_type() == PGSegmentType::kRing)
               && segments[i].is_horizontal()) {
      supplied_stripes.insert(segments[i].get_layer_name());
    }
  }
  if (isolated_rails.empty()) {
    repairDisconnectedSupplyStripes(pg_model);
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
    repairDisconnectedSupplyStripes(pg_model);
    return;
  }

  auto group_list = buildRepairGroupList(repair_width, repair_layer_name, supplied);
  if (group_list.empty()) {
    repairDisconnectedSupplyStripes(pg_model);
    return;
  }
  auto& database = FPDM.getDatabase();
  const bool technology_rules = hasTechnologyViaRules();
  PGGeometryIndex repair_geometry(10 * database.get_micron_dbu());
  PGCutGeometryIndex cut_geometry(database);
  indexPlacedInstanceCutGeometry(cut_geometry, database);
  RepairObstacles obstacles;
  for (auto& segment : database.get_pg_segment_list()) {
    addPGSegmentCutGeometry(cut_geometry, database, segment, technology_rules);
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
    if (supplied[index] && (stripe.get_type() == PGSegmentType::kStripe || stripe.get_type() == PGSegmentType::kRing)
        && stripe.get_layer_name() == top_layer_name && stripe.is_horizontal()) {
      supplies[stripe.get_net_name()].push_back(wireRect(stripe));
    }
  }
  for (PGRepairGroup& group : group_list) {
    buildRepairCandidateList(group, repair_layer_name, top_layer_name, repair_width, supplies, repair_geometry, cut_geometry, obstacles);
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
          if (group_list[group_idx].get_rails().size() > 1) {
            split_group_idx_set.insert(group_idx);
          }
        }
      }
    }
    if (split_group_idx_set.empty()) {
      break;
    }
    // A shared corridor is only an optimization; individual rails may need different repair positions.
    splitRepairGroupList(group_list, split_group_idx_set, repair_layer_name, top_layer_name, repair_width, supplies, repair_geometry, cut_geometry,
                         obstacles);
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
  connectRingMeshCrossings(pg_model);
  repairDisconnectedSupplyStripes(pg_model);
}

bool PDNGenerator::hasOrthogonalStripePair(const PGModel& pg_model, std::string& supply_layer_name, std::string& bridge_layer_name)
{
  supply_layer_name = pg_model.get_power_layer_pair().get_second_layer_name();
  bridge_layer_name.clear();
  RoutingLayer* supply_layer = findRoutingLayer(supply_layer_name);
  if (supply_layer == nullptr) {
    return false;
  }
  const auto& config = FPDM.getConfig();
  auto is_configured_stripe = [&](const std::string& name) {
    return std::any_of(config.pg_stripe_list.begin(), config.pg_stripe_list.end(),
                       [&](const PGStripe& s) { return s.get_layer_name() == name; });
  };
  const std::string& first_name = pg_model.get_power_layer_pair().get_first_layer_name();
  if (!first_name.empty() && is_configured_stripe(first_name) && isLayerPairConfigured(first_name, supply_layer_name)) {
    RoutingLayer* first_layer = findRoutingLayer(first_name);
    if (first_layer != nullptr && first_layer->get_prefer_direction() != supply_layer->get_prefer_direction()) {
      bridge_layer_name = first_name;
      return true;
    }
  }
  int32_t best_dist = INT32_MAX;
  int32_t best_order = -1;
  for (const PGStripe& stripe : config.pg_stripe_list) {
    RoutingLayer* candidate = findRoutingLayer(stripe.get_layer_name());
    if (candidate == nullptr || candidate->get_prefer_direction() == supply_layer->get_prefer_direction()
        || !isLayerPairConfigured(candidate->get_name(), supply_layer_name)) {
      continue;
    }
    const int32_t dist = std::abs(supply_layer->get_order() - candidate->get_order());
    if (dist < best_dist || (dist == best_dist && candidate->get_order() > best_order)) {
      best_dist = dist;
      best_order = candidate->get_order();
      bridge_layer_name = candidate->get_name();
    }
  }
  return !bridge_layer_name.empty();
}

void PDNGenerator::repairDisconnectedSupplyStripes(PGModel& pg_model)
{
  std::string supply_layer_name;
  std::string bridge_layer_name;
  if (!hasOrthogonalStripePair(pg_model, supply_layer_name, bridge_layer_name)) {
    return;
  }
  RoutingLayer* supply_layer = findRoutingLayer(supply_layer_name);
  RoutingLayer* bridge_layer = findRoutingLayer(bridge_layer_name);
  const int32_t bridge_width = getRepairStripeWidth(bridge_layer_name);
  if (supply_layer == nullptr || bridge_layer == nullptr || bridge_width <= 0) {
    return;
  }

  Database& database = FPDM.getDatabase();
  const int32_t grid = std::max(1, database.get_manufacture_grid());
  const bool bridge_vertical = bridge_layer->get_prefer_direction() == Direction::kVertical;
  const bool technology_rules = hasTechnologyViaRules();
  const int32_t core_span = bridge_vertical ? database.get_core().get_height() : database.get_core().get_width();
  const int32_t bridge_max_spacing
      = std::max(bridge_layer->get_spacing(), FPI.getRoutingLayerSpacing(bridge_layer_name, bridge_width, core_span));

  auto cross_ll = [&](const PlanarRect& r) { return bridge_vertical ? r.get_ll_x() : r.get_ll_y(); };
  auto cross_ur = [&](const PlanarRect& r) { return bridge_vertical ? r.get_ur_x() : r.get_ur_y(); };
  auto span_ll = [&](const PlanarRect& r) { return bridge_vertical ? r.get_ll_y() : r.get_ll_x(); };
  auto span_ur = [&](const PlanarRect& r) { return bridge_vertical ? r.get_ur_y() : r.get_ur_x(); };
  auto make_bridge_rect = [&](int32_t coord, int32_t s1, int32_t s2) -> PlanarRect {
    const int32_t lo = std::min(s1, s2);
    const int32_t hi = std::max(s1, s2);
    return bridge_vertical ? PlanarRect(coord - bridge_width / 2, lo, coord + bridge_width / 2, hi)
                           : PlanarRect(lo, coord - bridge_width / 2, hi, coord + bridge_width / 2);
  };
  auto make_bridge_segment = [&](const std::string& net_name, int32_t coord, int32_t s1, int32_t s2) -> PGSegment {
    PGSegment seg;
    seg.set_net_name(net_name);
    seg.set_layer_name(bridge_layer_name);
    seg.set_type(PGSegmentType::kStripe);
    seg.set_width(bridge_width);
    const int32_t lo = std::min(s1, s2);
    const int32_t hi = std::max(s1, s2);
    if (bridge_vertical) {
      seg.set_start_coord(coord, lo);
      seg.set_end_coord(coord, hi);
    } else {
      seg.set_start_coord(lo, coord);
      seg.set_end_coord(hi, coord);
    }
    return seg;
  };
  auto get_physical_macro_rect = [&](const Instance& inst, int32_t spacing) -> PlanarRect {
    const PlanarRect& body = inst.get_bounding_rect();
    const PlanarRect& rh = inst.get_routing_halo_rect();
    PlanarRect base = ((rh.get_width() <= 0 && rh.get_height() <= 0) || rh.get_ll_x() > body.get_ll_x() || rh.get_ur_x() < body.get_ur_x()
                       || rh.get_ll_y() > body.get_ll_y() || rh.get_ur_y() < body.get_ur_y())
                          ? body
                          : rh;
    const int32_t sp = std::max(0, spacing);
    return PlanarRect(std::min(base.get_ll_x(), body.get_ll_x() - sp), std::min(base.get_ll_y(), body.get_ll_y() - sp),
                      std::max(base.get_ur_x(), body.get_ur_x() + sp), std::max(base.get_ur_y(), body.get_ur_y() + sp));
  };

  struct BridgeCandidate
  {
    PGSegment segment;
    int32_t extend_segment_idx = -1;
    int32_t tier = 1;
    int32_t macro_clearance = 0;
    int32_t span_length = 0;
  };
  struct BridgeGroup
  {
    std::string net_name;
    PlanarRect iso_rect;
    std::vector<PlanarRect> iso_stripes;
    std::vector<BridgeCandidate> candidates;
    int32_t selected_idx = -1;
  };

  for (int32_t pass = 0; pass < 4; ++pass) {
    auto& segments = database.get_pg_segment_list();
    PGConnectivity connectivity = buildPGConnectivity();
    const auto supplied = getSupplyReachability(pg_model, true);

    // Identify connected components that carry real physical load (rails, IO wires, macro vias, or direct macro/IO PG pin contacts).
    std::set<int32_t> load_roots;
    std::map<std::string, PGGeometryIndex> net_seg_geometry;
    for (int32_t idx = 0; idx < static_cast<int32_t>(segments.size()); ++idx) {
      PGSegment& seg = segments[idx];
      const int32_t root = connectivity.getRoot(idx);
      if (seg.get_type() == PGSegmentType::kFollowPin || seg.get_type() == PGSegmentType::kIoWire
          || (seg.get_type() == PGSegmentType::kVia && seg.is_macro_pin_via())) {
        load_roots.insert(root);
      }
      if (!_placed_macro_list.empty() || !database.get_io_pin_list().empty()) {
        auto& geo = net_seg_geometry.try_emplace(seg.get_net_name(), 10 * database.get_micron_dbu()).first->second;
        if (seg.is_line()) {
          geo.add(seg.get_layer_name(), wireRect(seg), idx);
        } else if (seg.get_type() == PGSegmentType::kVia) {
          for (const auto& shape : viaLayerShapes(seg, technology_rules)) {
            geo.add(shape.get_layer_name(), shape, idx);
          }
        }
      }
    }
    for (const auto& net : database.get_pg_net_list()) {
      auto geo_it = net_seg_geometry.find(net.get_name());
      if (geo_it == net_seg_geometry.end()) {
        continue;
      }
      for (const auto& [inst_name, pin_name] : net.get_instance_pins()) {
        const auto inst_it = database.get_instance_name_to_idx_map().find(inst_name);
        if (inst_it == database.get_instance_name_to_idx_map().end()) {
          continue;
        }
        const Instance& inst = database.get_instance_list()[inst_it->second];
        if (!inst.get_placed() || inst.is_delete_instance() || !inst.get_macro()) {
          continue;
        }
        const auto master_it = database.get_cell_master_map().find(inst.get_master_name());
        const auto shapes
            = master_it == database.get_cell_master_map().end() ? inst.get_pin_shape_list() : FPI.getPlacedShapes(inst, master_it->second.get_pg_pin_shapes());
        for (const auto& shape : shapes) {
          if (shape.get_pin_name() != pin_name) {
            continue;
          }
          for (int32_t seg_idx : geo_it->second.touching(shape.get_layer_name(), shape)) {
            load_roots.insert(connectivity.getRoot(seg_idx));
          }
        }
      }
    }

    std::map<std::string, std::vector<PlanarRect>> primary_supply_stripes;
    std::map<std::string, std::vector<std::pair<int32_t, PlanarRect>>> primary_bridge_stripes;
    std::vector<BridgeGroup> groups;

    for (const auto& net : database.get_pg_net_list()) {
      const auto net_id_it = database.get_pg_net_name_to_idx_map().find(net.get_name());
      if (net_id_it == database.get_pg_net_name_to_idx_map().end() || pg_model.isDedicatedPGNet(net_id_it->second)) {
        continue;
      }
      std::vector<PlanarRect> iso_stripes;
      for (size_t i = 0; i < segments.size(); ++i) {
        const PGSegment& seg = segments[i];
        if (seg.get_net_name() != net.get_name() || seg.get_type() != PGSegmentType::kStripe) {
          continue;
        }
        const bool seg_matches_supply = seg.get_layer_name() == supply_layer_name && (bridge_vertical ? seg.is_horizontal() : seg.is_vertical());
        const bool seg_matches_bridge = seg.get_layer_name() == bridge_layer_name && (bridge_vertical ? seg.is_vertical() : seg.is_horizontal())
                                        && seg.get_width() == bridge_width;
        if (supplied[i]) {
          if (seg_matches_supply) {
            primary_supply_stripes[net.get_name()].push_back(wireRect(seg));
          } else if (seg_matches_bridge) {
            primary_bridge_stripes[net.get_name()].emplace_back(static_cast<int32_t>(i), wireRect(seg));
          }
        } else if (seg_matches_supply && load_roots.contains(connectivity.getRoot(static_cast<int32_t>(i)))) {
          iso_stripes.push_back(wireRect(seg));
        }
      }
      if (iso_stripes.empty() || primary_supply_stripes[net.get_name()].empty()) {
        continue;
      }

      // Partition isolated stripes relative to the primary supply span so stripes on opposite sides do not force one group across the whole core.
      int32_t primary_min = INT32_MAX;
      int32_t primary_max = INT32_MIN;
      for (const PlanarRect& ps : primary_supply_stripes[net.get_name()]) {
        primary_min = std::min(primary_min, span_ll(ps));
        primary_max = std::max(primary_max, span_ur(ps));
      }
      std::sort(iso_stripes.begin(), iso_stripes.end(), [&](const PlanarRect& a, const PlanarRect& b) {
        if (cross_ll(a) != cross_ll(b)) {
          return cross_ll(a) < cross_ll(b);
        }
        return span_ll(a) < span_ll(b);
      });
      auto side_of = [&](const PlanarRect& r) {
        if (span_ur(r) <= primary_min) {
          return -1;
        }
        if (span_ll(r) >= primary_max) {
          return 1;
        }
        return 0;
      };
      std::vector<BridgeGroup> net_groups;
      for (const PlanarRect& iso : iso_stripes) {
        const int32_t iso_side = side_of(iso);
        bool merged = false;
        for (BridgeGroup& g : net_groups) {
          if (side_of(g.iso_rect) != iso_side) {
            continue;
          }
          const int32_t cll = std::max(cross_ll(g.iso_rect), cross_ll(iso));
          const int32_t cur = std::min(cross_ur(g.iso_rect), cross_ur(iso));
          if (cur - cll >= bridge_width) {
            const int32_t sll = std::min(span_ll(g.iso_rect), span_ll(iso));
            const int32_t sur = std::max(span_ur(g.iso_rect), span_ur(iso));
            g.iso_rect = bridge_vertical ? PlanarRect(cll, sll, cur, sur) : PlanarRect(sll, cll, sur, cur);
            g.iso_stripes.push_back(iso);
            merged = true;
            break;
          }
        }
        if (!merged) {
          BridgeGroup g;
          g.net_name = net.get_name();
          g.iso_rect = iso;
          g.iso_stripes.push_back(iso);
          net_groups.push_back(std::move(g));
        }
      }
      for (auto& g : net_groups) {
        groups.push_back(std::move(g));
      }
    }

    if (groups.empty()) {
      break;
    }

    // Build full obstacle geometry indexes once per pass.
    const int32_t bin_size = 10 * database.get_micron_dbu();
    PGGeometryIndex repair_geometry(bin_size);
    PGGeometryIndex full_geometry(bin_size);
    PGCutGeometryIndex cut_geometry(database);
    indexPlacedInstanceGeometry(full_geometry, database);
    indexPlacedInstanceCutGeometry(cut_geometry, database);
    RepairObstacles obstacles;
    for (auto& segment : segments) {
      addPGSegmentGeometry(full_geometry, database, segment, technology_rules);
      addPGSegmentCutGeometry(cut_geometry, database, segment, technology_rules);
      const auto net_it = database.get_pg_net_name_to_idx_map().find(segment.get_net_name());
      const int32_t net_id = net_it == database.get_pg_net_name_to_idx_map().end() ? -1 : net_it->second;
      if (segment.is_line() && segment.get_layer_name() == bridge_layer_name) {
        const PlanarRect rect = wireRect(segment);
        repair_geometry.add(bridge_layer_name, rect, net_id);
        obstacles.emplace_back(net_id, rect);
      } else if (segment.get_type() == PGSegmentType::kVia) {
        for (const auto& shape : viaLayerShapes(segment, technology_rules)) {
          if (shape.get_layer_name() == bridge_layer_name) {
            repair_geometry.add(bridge_layer_name, shape, net_id);
            obstacles.emplace_back(net_id, shape);
          }
        }
      }
    }
    PGGeometryIndex instance_geometry(bin_size);
    indexPlacedInstanceGeometry(instance_geometry, database);

    auto macro_clearance_and_legal = [&](int32_t coord, int32_t s1, int32_t s2, int32_t tier, int32_t& out_clearance) -> bool {
      const int32_t lo = std::min(s1, s2);
      const int32_t hi = std::max(s1, s2);
      if (lo >= hi) {
        return false;
      }
      const int32_t spacing
          = std::max(bridge_layer->get_spacing(), FPI.getRoutingLayerSpacing(bridge_layer_name, bridge_width, hi - lo));
      if (tier == 1) {
        const bool clear = bridge_vertical ? getMacroBlockageIntervalList(bridge_layer_name, bridge_width, coord, lo, coord, hi).empty()
                                           : getMacroBlockageIntervalList(bridge_layer_name, bridge_width, lo, coord, hi, coord).empty();
        if (!clear) {
          return false;
        }
      }
      const PlanarRect rect = make_bridge_rect(coord, lo, hi);
      int32_t min_clearance = INT32_MAX;
      for (Instance* macro : _placed_macro_list) {
        if (getMacroTopLayerOrder(*macro) < bridge_layer->get_order()) {
          continue;
        }
        const PlanarRect phys = get_physical_macro_rect(*macro, spacing);
        if (span_ur(rect) <= span_ll(phys) || span_ur(phys) <= span_ll(rect)) {
          continue;
        }
        if (cross_ll(rect) < cross_ur(phys) && cross_ll(phys) < cross_ur(rect)) {
          return false;
        }
        const int32_t dist = cross_ur(rect) <= cross_ll(phys) ? (cross_ll(phys) - cross_ur(rect)) : (cross_ll(rect) - cross_ur(phys));
        min_clearance = std::min(min_clearance, dist);
      }
      out_clearance = min_clearance;
      return true;
    };

    auto build_group_candidates = [&](BridgeGroup& group, int32_t max_tier) {
      group.candidates.clear();
      const int32_t group_net_id = database.get_pg_net_name_to_idx_map().at(group.net_name);
      const int32_t min_c = FPUTIL.alignUp(cross_ll(group.iso_rect) + bridge_width / 2, grid);
      const int32_t max_c = FPUTIL.alignDown(cross_ur(group.iso_rect) - bridge_width / 2, grid);
      if (min_c > max_c) {
        return;
      }
      const auto& primary_supplies = primary_supply_stripes[group.net_name];
      const auto& primary_bridges = primary_bridge_stripes[group.net_name];
      const bool supply_below = supply_layer->get_order() < bridge_layer->get_order();
      auto crossing_clear = [&](const PlanarRect& supply_rect, const PlanarRect& bridge_rect) {
        const PlanarRect overlap = getOverlapRect(supply_rect, bridge_rect);
        if (overlap.get_width() <= 0 || overlap.get_height() <= 0) {
          return false;
        }
        return legalLayerCrossing(supply_below ? supply_layer_name : bridge_layer_name, supply_below ? supply_rect : bridge_rect,
                                  supply_below ? bridge_layer_name : supply_layer_name, supply_below ? bridge_rect : supply_rect, overlap, grid, false,
                                  cut_geometry, group_net_id,
                                  [&](PGSegment& via) { return viaClearsGeometry(via, full_geometry, group_net_id, technology_rules, &cut_geometry); })
            .has_value();
      };
      auto segment_geometry_clear = [&](const PlanarRect& rect, int32_t span_len) {
        const int32_t spacing
            = std::max(bridge_layer->get_spacing(), FPI.getRoutingLayerSpacing(bridge_layer_name, bridge_width, span_len));
        return repair_geometry.clear(bridge_layer_name, rect, group_net_id, spacing)
               && instance_geometry.clear(bridge_layer_name, rect, group_net_id, spacing);
      };

      // Priority 0: Collinear extension of an existing primary bridge_layer stripe on the same net.
      for (int32_t tier = 1; tier <= max_tier; ++tier) {
        for (const auto& [seg_idx, b_rect] : primary_bridges) {
          const int32_t coord = (cross_ll(b_rect) + cross_ur(b_rect)) / 2;
          if (coord < min_c || coord > max_c || coord % grid != 0) {
            continue;
          }
          int32_t ext_lo = 0;
          int32_t ext_hi = 0;
          if (span_ur(group.iso_rect) <= span_ll(b_rect)) {
            ext_lo = span_ll(group.iso_rect);
            ext_hi = span_ll(b_rect);
          } else if (span_ll(group.iso_rect) >= span_ur(b_rect)) {
            ext_lo = span_ur(b_rect);
            ext_hi = span_ur(group.iso_rect);
          } else {
            ext_lo = std::min(span_ll(group.iso_rect), span_ll(b_rect));
            ext_hi = std::max(span_ur(group.iso_rect), span_ur(b_rect));
          }
          if (ext_lo >= ext_hi) {
            continue;
          }
          int32_t macro_clearance = 0;
          if (!macro_clearance_and_legal(coord, ext_lo, ext_hi, tier, macro_clearance)) {
            continue;
          }
          const PlanarRect ext_rect = make_bridge_rect(coord, ext_lo, ext_hi);
          if (!segment_geometry_clear(ext_rect, ext_hi - ext_lo)) {
            continue;
          }
          const PlanarRect full_rect = make_bridge_rect(coord, std::min(ext_lo, span_ll(b_rect)), std::max(ext_hi, span_ur(b_rect)));
          if (!std::all_of(group.iso_stripes.begin(), group.iso_stripes.end(),
                           [&](const PlanarRect& iso) { return crossing_clear(iso, full_rect); })) {
            continue;
          }
          bool dup = std::any_of(group.candidates.begin(), group.candidates.end(), [&](const BridgeCandidate& c) {
            return c.extend_segment_idx == seg_idx && c.segment.get_ll_x() == ext_rect.get_ll_x() && c.segment.get_ll_y() == ext_rect.get_ll_y()
                   && c.segment.get_ur_x() == ext_rect.get_ur_x() && c.segment.get_ur_y() == ext_rect.get_ur_y();
          });
          if (!dup) {
            group.candidates.push_back({make_bridge_segment(group.net_name, coord, ext_lo, ext_hi), seg_idx, tier, macro_clearance, ext_hi - ext_lo});
          }
        }
      }

      // Priority 1: Fresh bridge stripe connecting the isolated supply group to a primary supply stripe.
      std::vector<int32_t> coords;
      auto add_c = [&](int32_t c) {
        if (min_c <= c && c <= max_c && c % grid == 0) {
          coords.push_back(c);
        }
      };
      const int32_t center_c = FPUTIL.alignDown((min_c + max_c) / 2, grid);
      add_c(center_c);
      add_c(min_c);
      add_c(max_c);
      for (const PlanarRect& ps : primary_supplies) {
        add_c(FPUTIL.alignUp(cross_ll(ps) + bridge_width / 2, grid));
        add_c(FPUTIL.alignDown(cross_ur(ps) - bridge_width / 2, grid));
      }
      // Compute physical open channels between macros to seed channel midpoints and clearance edges.
      std::vector<std::pair<int32_t, int32_t>> blocked_intervals;
      for (Instance* macro : _placed_macro_list) {
        if (getMacroTopLayerOrder(*macro) < bridge_layer->get_order()) {
          continue;
        }
        const PlanarRect phys = get_physical_macro_rect(*macro, bridge_max_spacing);
        blocked_intervals.emplace_back(cross_ll(phys), cross_ur(phys));
        add_c(FPUTIL.alignDown(cross_ll(phys) - bridge_width / 2, grid));
        add_c(FPUTIL.alignUp(cross_ur(phys) + bridge_width / 2, grid));
        const PlanarRect halo = getMacroPGBlockageRect(*macro, bridge_max_spacing);
        add_c(FPUTIL.alignDown(cross_ll(halo) - bridge_width / 2, grid));
        add_c(FPUTIL.alignUp(cross_ur(halo) + bridge_width / 2, grid));
      }
      std::sort(blocked_intervals.begin(), blocked_intervals.end());
      int32_t cursor = cross_ll(group.iso_rect);
      const int32_t step = FPUTIL.alignUp(bridge_width + bridge_max_spacing, grid);
      auto seed_open_channel = [&](int32_t ch_lo, int32_t ch_hi) {
        if (ch_hi - ch_lo < bridge_width) {
          return;
        }
        const int32_t mid = FPUTIL.alignDown((ch_lo + ch_hi) / 2, grid);
        add_c(mid);
        if (step > 0) {
          for (int32_t k = 1; k <= 3; ++k) {
            add_c(mid - k * step);
            add_c(mid + k * step);
          }
        }
      };
      for (const auto& [b_lo, b_hi] : blocked_intervals) {
        if (b_lo > cursor) {
          seed_open_channel(cursor, std::min(b_lo, cross_ur(group.iso_rect)));
        }
        cursor = std::max(cursor, b_hi);
      }
      if (cursor < cross_ur(group.iso_rect)) {
        seed_open_channel(cursor, cross_ur(group.iso_rect));
      }
      for (const auto& [obs_net_id, obs_rect] : obstacles) {
        if (obs_net_id != group_net_id) {
          add_c(FPUTIL.alignDown(cross_ll(obs_rect) - bridge_max_spacing - bridge_width / 2, grid));
          add_c(FPUTIL.alignUp(cross_ur(obs_rect) + bridge_max_spacing + bridge_width / 2, grid));
        }
      }
      const int32_t track_pitch = bridge_layer->get_prefer_track_pitch();
      if (track_pitch > 0) {
        const int32_t start_c = bridge_layer->get_prefer_track_offset() + FPUTIL.alignUp(min_c - bridge_layer->get_prefer_track_offset(), track_pitch);
        for (int32_t c = start_c; c <= max_c; c += std::max(track_pitch, step)) {
          add_c(c);
        }
      }
      if (step > 0) {
        for (int32_t c = min_c; c <= max_c; c += step) {
          add_c(c);
        }
      }
      std::sort(coords.begin(), coords.end());
      coords.erase(std::unique(coords.begin(), coords.end()), coords.end());

      for (int32_t tier = 1; tier <= max_tier; ++tier) {
        for (int32_t coord : coords) {
          // Pick the shortest valid span to any primary supply stripe at this coord.
          std::vector<std::pair<int32_t, const PlanarRect*>> targets;
          for (const PlanarRect& ps : primary_supplies) {
            if (cross_ur(ps) < coord - bridge_width / 2 || coord + bridge_width / 2 < cross_ll(ps)) {
              continue;
            }
            const int32_t s1 = std::min(span_ll(group.iso_rect), span_ll(ps));
            const int32_t s2 = std::max(span_ur(group.iso_rect), span_ur(ps));
            targets.emplace_back(s2 - s1, &ps);
          }
          std::sort(targets.begin(), targets.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
          for (const auto& [span_len, ps_ptr] : targets) {
            const int32_t s1 = std::min(span_ll(group.iso_rect), span_ll(*ps_ptr));
            const int32_t s2 = std::max(span_ur(group.iso_rect), span_ur(*ps_ptr));
            int32_t macro_clearance = 0;
            if (!macro_clearance_and_legal(coord, s1, s2, tier, macro_clearance)) {
              continue;
            }
            const PlanarRect rect = make_bridge_rect(coord, s1, s2);
            if (!segment_geometry_clear(rect, span_len)) {
              continue;
            }
            if (!crossing_clear(*ps_ptr, rect)) {
              continue;
            }
            if (!std::all_of(group.iso_stripes.begin(), group.iso_stripes.end(),
                             [&](const PlanarRect& iso) { return crossing_clear(iso, rect); })) {
              continue;
            }
            group.candidates.push_back({make_bridge_segment(group.net_name, coord, s1, s2), -1, tier, macro_clearance, span_len});
            break;  // Shortest legal target at this coord dominates longer ones.
          }
        }
      }

      // Rank candidates: Tier 1 before Tier 2, collinear extension before fresh bridge, shorter span, larger macro clearance.
      std::stable_sort(group.candidates.begin(), group.candidates.end(), [&](const BridgeCandidate& a, const BridgeCandidate& b) {
        if (a.tier != b.tier) {
          return a.tier < b.tier;
        }
        const bool a_ext = a.extend_segment_idx >= 0;
        const bool b_ext = b.extend_segment_idx >= 0;
        if (a_ext != b_ext) {
          return a_ext;
        }
        if (a.span_length != b.span_length) {
          return a.span_length < b.span_length;
        }
        if (a.macro_clearance != b.macro_clearance) {
          return a.macro_clearance > b.macro_clearance;
        }
        const int32_t a_c = bridge_vertical ? a.segment.get_start_x() : a.segment.get_start_y();
        const int32_t b_c = bridge_vertical ? b.segment.get_start_x() : b.segment.get_start_y();
        return std::abs(a_c - center_c) < std::abs(b_c - center_c);
      });
    };

    auto solve_groups = [&](std::vector<BridgeGroup>& target_groups) -> bool {
      for (BridgeGroup& g : target_groups) {
        g.selected_idx = -1;
      }
      auto compatible = [&](const PGSegment& cand, const std::vector<int32_t>& comp) {
        const PlanarRect cand_rect = wireRect(cand);
        for (int32_t gi : comp) {
          const BridgeGroup& other = target_groups[gi];
          if (other.selected_idx < 0 || other.net_name == cand.get_net_name()) {
            continue;
          }
          if (isRepairRectConflict(cand_rect, wireRect(other.candidates[other.selected_idx].segment), bridge_max_spacing)) {
            return false;
          }
        }
        return true;
      };
      std::function<bool(const std::vector<int32_t>&)> search = [&](const std::vector<int32_t>& comp) -> bool {
        int32_t next_gi = -1;
        std::vector<int32_t> next_cands;
        for (int32_t gi : comp) {
          const BridgeGroup& g = target_groups[gi];
          if (g.selected_idx >= 0) {
            continue;
          }
          std::vector<int32_t> valid;
          for (int32_t ci = 0; ci < static_cast<int32_t>(g.candidates.size()); ++ci) {
            if (compatible(g.candidates[ci].segment, comp)) {
              valid.push_back(ci);
            }
          }
          if (valid.empty()) {
            return false;
          }
          if (next_gi < 0 || valid.size() < next_cands.size()) {
            next_gi = gi;
            next_cands = std::move(valid);
          }
        }
        if (next_gi < 0) {
          return true;
        }
        BridgeGroup& next = target_groups[next_gi];
        for (int32_t ci : next_cands) {
          next.selected_idx = ci;
          if (search(comp)) {
            return true;
          }
          next.selected_idx = -1;
        }
        return false;
      };

      PGConnectivity comp_uf(static_cast<int32_t>(target_groups.size()));
      std::vector<PlanarRect> bounds;
      bounds.reserve(target_groups.size());
      for (const BridgeGroup& g : target_groups) {
        PlanarRect b = g.iso_rect;
        for (const BridgeCandidate& c : g.candidates) {
          const PlanarRect r = wireRect(c.segment);
          b.set_rect(std::min(b.get_ll_x(), r.get_ll_x()), std::min(b.get_ll_y(), r.get_ll_y()), std::max(b.get_ur_x(), r.get_ur_x()),
                     std::max(b.get_ur_y(), r.get_ur_y()));
        }
        bounds.push_back(b);
      }
      for (int32_t i = 0; i < static_cast<int32_t>(target_groups.size()); ++i) {
        for (int32_t j = i + 1; j < static_cast<int32_t>(target_groups.size()); ++j) {
          if (target_groups[i].net_name != target_groups[j].net_name && isRepairRectConflict(bounds[i], bounds[j], bridge_max_spacing)) {
            comp_uf.connect(i, j);
          }
        }
      }
      std::map<int32_t, std::vector<int32_t>> comp_map;
      for (int32_t i = 0; i < static_cast<int32_t>(target_groups.size()); ++i) {
        comp_map[comp_uf.getRoot(i)].push_back(i);
      }
      bool all_solved = true;
      for (const auto& [root, comp] : comp_map) {
        if (!search(comp)) {
          all_solved = false;
        }
      }
      return all_solved;
    };

    // Try Tier 1 (outside placement_halo_rect) first; fall back to Tier 2 (outside physical macro body/routing_halo + spacing) if needed.
    for (BridgeGroup& g : groups) {
      build_group_candidates(g, 1);
    }
    if (!solve_groups(groups)) {
      for (BridgeGroup& g : groups) {
        build_group_candidates(g, 2);
      }
      while (!solve_groups(groups)) {
        const bool can_split = std::any_of(groups.begin(), groups.end(), [](const BridgeGroup& g) {
          return g.selected_idx < 0 && g.iso_stripes.size() > 1;
        });
        if (!can_split) {
          break;
        }
        std::vector<BridgeGroup> split_groups;
        for (BridgeGroup& g : groups) {
          if (g.selected_idx < 0 && g.iso_stripes.size() > 1) {
            for (const PlanarRect& iso : g.iso_stripes) {
              BridgeGroup sg;
              sg.net_name = g.net_name;
              sg.iso_rect = iso;
              sg.iso_stripes.push_back(iso);
              build_group_candidates(sg, 2);
              split_groups.push_back(std::move(sg));
            }
          } else {
            split_groups.push_back(std::move(g));
          }
        }
        groups = std::move(split_groups);
      }
    }

    int32_t committed = 0;
    const bool supply_below = supply_layer->get_order() < bridge_layer->get_order();
    const std::string via_bottom = supply_below ? supply_layer_name : bridge_layer_name;
    const std::string via_top = supply_below ? bridge_layer_name : supply_layer_name;

    for (BridgeGroup& g : groups) {
      if (g.selected_idx < 0) {
        continue;
      }
      BridgeCandidate& chosen = g.candidates[g.selected_idx];
      const int32_t net_id = database.get_pg_net_name_to_idx_map().at(g.net_name);
      const PlanarRect new_span_rect = wireRect(chosen.segment);
      PlanarRect full_bridge_rect = new_span_rect;

      if (chosen.extend_segment_idx >= 0) {
        PGSegment& existing = segments[chosen.extend_segment_idx];
        if (bridge_vertical) {
          existing.set_start_y(std::min(existing.get_start_y(), chosen.segment.get_start_y()));
          existing.set_end_y(std::max(existing.get_end_y(), chosen.segment.get_end_y()));
        } else {
          existing.set_start_x(std::min(existing.get_start_x(), chosen.segment.get_start_x()));
          existing.set_end_x(std::max(existing.get_end_x(), chosen.segment.get_end_x()));
        }
        full_bridge_rect = wireRect(existing);
        full_geometry.add(bridge_layer_name, new_span_rect, net_id);
      } else {
        chosen.segment.set_generated(true);
        chosen.segment.mark_rail_repair();
        segments.push_back(chosen.segment);
        full_geometry.add(bridge_layer_name, new_span_rect, net_id);
      }

      // Drop verified vias at every crossing along the newly added/extended span.
      const size_t seg_count = segments.size();
      for (size_t i = 0; i < seg_count; ++i) {
        const PGSegment& other = segments[i];
        if (other.get_net_name() != g.net_name || !other.is_line() || other.get_type() == PGSegmentType::kIoWire) {
          continue;
        }
        const bool is_supply_stripe = other.get_type() == PGSegmentType::kStripe && other.get_layer_name() == supply_layer_name;
        const bool is_followpin = other.get_type() == PGSegmentType::kFollowPin && isLayerPairConfigured(other.get_layer_name(), bridge_layer_name);
        if (!is_supply_stripe && !is_followpin) {
          continue;
        }
        const PlanarRect other_rect = wireRect(other);
        const PlanarRect span_overlap = getOverlapRect(other_rect, new_span_rect);
        if (span_overlap.get_width() <= 0 || span_overlap.get_height() <= 0) {
          continue;
        }
        const PlanarRect overlap = getOverlapRect(other_rect, full_bridge_rect);
        const RoutingLayer* other_layer = findRoutingLayer(other.get_layer_name());
        if (other_layer == nullptr) {
          continue;
        }
        const bool other_below = other_layer->get_order() < bridge_layer->get_order();
        const std::string& b_name = is_supply_stripe ? via_bottom : (other_below ? other.get_layer_name() : bridge_layer_name);
        const std::string& t_name = is_supply_stripe ? via_top : (other_below ? bridge_layer_name : other.get_layer_name());
        const PlanarRect& b_rect = other_below ? other_rect : full_bridge_rect;
        const PlanarRect& t_rect = other_below ? full_bridge_rect : other_rect;
        const auto landing = legalLayerCrossing(b_name, b_rect, t_name, t_rect, overlap, grid, is_followpin, cut_geometry, net_id,
                                                [&](PGSegment& via) { return viaClearsGeometry(via, full_geometry, net_id, technology_rules, &cut_geometry); });
        if (!landing) {
          continue;
        }
        const size_t before = segments.size();
        addViaSegment(pg_model, g.net_name, b_name, t_name, "", landing->x, landing->y, landing->width, landing->height, is_followpin);
        if (segments.size() != before) {
          addPGSegmentGeometry(full_geometry, database, segments.back(), technology_rules);
          addPGSegmentCutGeometry(cut_geometry, database, segments.back(), technology_rules);
        }
      }
      ++committed;
    }

    if (committed == 0) {
      break;
    }
    FPLOG.info(Loc::current(), "Bridged ", committed, " disconnected PG supply stripe island(s) via ", bridge_layer_name, " -> ", supply_layer_name, ".");
  }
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
          group.get_rails().emplace_back(rail->get_layer_name(), rail_rect);
          merged = true;
          break;
        }
      }
      if (!merged) {
        PGRepairGroup group;
        group.set_net_name(pg_net.get_name());
        group.set_rail_rect(rail_rect);
        group.get_rails().emplace_back(rail->get_layer_name(), rail_rect);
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
                                            const SupplyStripes& supplies, const PGGeometryIndex& repair_geometry, const PGCutGeometryIndex& cut_geometry,
                                            const RepairObstacles& obstacles, const std::vector<int32_t>& inherited_x_list)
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
          = getMacroPGBlockageRect(*macro, FPI.getRoutingLayerSpacing(layer.get_name(), repair_width, FPDM.getDatabase().get_core().get_height()), true,
                                   layer.get_name());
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

  const bool technology_rules = hasTechnologyViaRules();
  auto endpoint_clear = [&](const std::string& other_layer, const PlanarRect& other, const PlanarRect& repair, bool followpin) {
    const auto* routing_layer = findRoutingLayer(other_layer);
    if (!routing_layer)
      return false;
    const auto overlap = getOverlapRect(other, repair);
    const bool below = routing_layer->get_order() < layer.get_order();
    return legalLayerCrossing(below ? other_layer : repair_layer_name, below ? other : repair, below ? repair_layer_name : other_layer,
                              below ? repair : other, overlap, grid, followpin, cut_geometry, group_net_id,
                              [&](PGSegment& via) { return viaCutsClear(via, cut_geometry, group_net_id, technology_rules); })
        .has_value();
  };
  for (int32_t x : x_list) {
    std::set<std::pair<int32_t, int32_t>> spans;
    for (const auto& target : targets->second) {
      const int32_t y1 = std::min(rail_rect.get_ll_y(), target.get_ll_y());
      const int32_t y2 = std::max(rail_rect.get_ur_y(), target.get_ur_y());
      const PlanarRect repair(x - repair_width / 2, y1, x + repair_width / 2, y2);
      if (endpoint_clear(top_layer_name, target, repair, false)) {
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
      // Probe each rail only after discarding blocked and redundant spans.
      const PlanarRect repair(x - repair_width / 2, y1, x + repair_width / 2, y2);
      if (!std::all_of(group.get_rails().begin(), group.get_rails().end(),
                       [&](const auto& rail) { return endpoint_clear(rail.first, rail.second, repair, true); })) {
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
                                        const SupplyStripes& supplies, const PGGeometryIndex& repair_geometry, const PGCutGeometryIndex& cut_geometry,
                                        const RepairObstacles& obstacles)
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
    for (const auto& rail : group.get_rails()) {
      PGRepairGroup split_group;
      split_group.set_net_name(group.get_net_name());
      split_group.set_rail_rect(rail.second);
      split_group.get_rails().push_back(rail);
      buildRepairCandidateList(split_group, repair_layer_name, top_layer_name, repair_width, supplies, repair_geometry, cut_geometry, obstacles,
                               inherited_x_list);
      split_group_list.push_back(std::move(split_group));
    }
  }
  group_list = std::move(split_group_list);
}

std::vector<bool> PDNGenerator::getSupplyReachability(const PGModel& pg_model, bool single_component_per_net)
{
  auto& database = FPDM.getDatabase();
  auto& segments = database.get_pg_segment_list();
  PGConnectivity connectivity = buildPGConnectivity();
  std::set<int32_t> supply_root_set;
  const std::string& supply_layer = pg_model.get_power_layer_pair().get_second_layer_name();
  const bool has_rings = !pg_model.get_ring_groups().empty();
  std::map<std::string, int32_t> top_order_by_net;
  if (has_rings) {
    // Select each net's highest supply-conductor layer (ring or stripe) as root.
    for (const PGSegment& segment : segments) {
      if (segment.get_type() != PGSegmentType::kStripe && segment.get_type() != PGSegmentType::kRing) {
        continue;
      }
      const RoutingLayer* rl = findRoutingLayer(segment.get_layer_name());
      if (rl != nullptr) {
        auto [it, inserted] = top_order_by_net.try_emplace(segment.get_net_name(), rl->get_order());
        if (!inserted) {
          it->second = std::max(it->second, rl->get_order());
        }
      }
    }
  }
  auto is_supply_conductor = [&](const PGSegment& segment) {
    if (has_rings) {
      if (segment.get_type() != PGSegmentType::kStripe && segment.get_type() != PGSegmentType::kRing) {
        return false;
      }
      const RoutingLayer* rl = findRoutingLayer(segment.get_layer_name());
      const auto it = top_order_by_net.find(segment.get_net_name());
      return rl != nullptr && it != top_order_by_net.end() && rl->get_order() == it->second;
    }
    return segment.get_type() == PGSegmentType::kStripe && (supply_layer.empty() || segment.get_layer_name() == supply_layer);
  };

  std::string unused_supply_name;
  std::string unused_bridge_name;
  const bool enforce_single = single_component_per_net && hasOrthogonalStripePair(pg_model, unused_supply_name, unused_bridge_name);

  if (!enforce_single) {
    for (int32_t idx = 0; idx < static_cast<int32_t>(segments.size()); idx++) {
      if (is_supply_conductor(segments[idx])) {
        supply_root_set.insert(connectivity.getRoot(idx));
      }
    }
  } else {
    struct ComponentStats
    {
      std::string net_name;
      bool has_io_wire = false;
      bool has_load = false;
      bool has_cross_layer_stripe = false;
      int32_t supply_stripe_count = 0;
      int32_t total_segment_count = 0;
    };
    std::map<int32_t, ComponentStats> stats_by_root;
    for (int32_t idx = 0; idx < static_cast<int32_t>(segments.size()); idx++) {
      const PGSegment& segment = segments[idx];
      const int32_t root = connectivity.getRoot(idx);
      ComponentStats& st = stats_by_root[root];
      if (st.net_name.empty()) {
        st.net_name = segment.get_net_name();
      }
      ++st.total_segment_count;
      if (segment.get_type() == PGSegmentType::kIoWire) {
        st.has_io_wire = true;
        st.has_load = true;
      } else if (segment.get_type() == PGSegmentType::kFollowPin || (segment.get_type() == PGSegmentType::kVia && segment.is_macro_pin_via())) {
        st.has_load = true;
      } else if (segment.get_type() == PGSegmentType::kStripe || segment.get_type() == PGSegmentType::kRing) {
        if (is_supply_conductor(segment)) {
          ++st.supply_stripe_count;
        } else {
          st.has_cross_layer_stripe = true;
        }
      }
    }
    // Pick the single primary supply component per net so floating supply-layer islands are not treated as connected to the main mesh.
    std::map<std::string, int32_t> best_root_by_net;
    auto rank = [](const ComponentStats& st, int32_t root) {
      return std::make_tuple(st.has_io_wire ? 1 : 0, st.has_load ? 1 : 0, st.has_cross_layer_stripe ? 1 : 0, st.supply_stripe_count,
                             st.total_segment_count, -root);
    };
    for (const auto& [root, st] : stats_by_root) {
      if (st.supply_stripe_count <= 0) {
        continue;
      }
      auto it = best_root_by_net.find(st.net_name);
      if (it == best_root_by_net.end() || rank(st, root) > rank(stats_by_root.at(it->second), it->second)) {
        best_root_by_net[st.net_name] = root;
      }
    }
    for (const auto& [net_name, root] : best_root_by_net) {
      supply_root_set.insert(root);
    }
  }

  std::vector<bool> supplied(segments.size());
  for (size_t index = 0; index < segments.size(); ++index) {
    supplied[index] = supply_root_set.contains(connectivity.getRoot(static_cast<int32_t>(index)));
  }
  return supplied;
}

void PDNGenerator::validatePGConnectivity(PGModel& pg_model)
{
  auto& database = FPDM.getDatabase();
  const auto& segments = database.get_pg_segment_list();
  const bool technology_rules = hasTechnologyViaRules();
  const int32_t bin_size = 10 * database.get_micron_dbu();
  PGGeometryIndex final_geometry(bin_size);
  PGCutGeometryIndex cut_geometry(database);
  indexPlacedInstanceCutGeometry(cut_geometry, database);
  // Placed pin cuts already use the database PG net IDs.
  auto net_ids = database.get_pg_net_name_to_idx_map();
  std::vector<std::string> net_names(net_ids.size());
  for (const auto& [name, id] : net_ids)
    net_names.at(id) = name;
  for (auto& segment : database.get_pg_segment_list()) {
    const auto [id, added] = net_ids.try_emplace(segment.get_net_name(), net_names.size());
    if (added) {
      net_names.push_back(segment.get_net_name());
    }
    auto check_shape = [&](const std::string& layer, const PlanarRect& rect) {
      int32_t other = -1;
      const RoutingLayer* routing_layer = findRoutingLayer(layer);
      const bool reject_touch = routing_layer == nullptr || routing_layer->get_spacing() > 0;
      if (!final_geometry.clear(layer, rect, id->second, 0, nullptr, -1, &other, reject_touch)) {
        FPLOG.error(Loc::current(), "Cross-net PDN short on ", layer, " between ", segment.get_net_name(), " and ", net_names.at(other), " at rect (",
                    rect.get_ll_x(), ", ", rect.get_ll_y(), ")-(", rect.get_ur_x(), ", ", rect.get_ur_y(), ").");
      }
      final_geometry.add(layer, rect, id->second);
    };
    if (segment.is_line()) {
      check_shape(segment.get_layer_name(), wireRect(segment));
    } else if (segment.get_type() == PGSegmentType::kVia) {
      const auto cuts = FPI.getPGViaCutShapes(segment);
      if (!viaCutsClear(cuts, cut_geometry, id->second, technology_rules)) {
        FPLOG.error(Loc::current(), "Invalid PDN via cuts on ", segment.get_net_name(), " ", segment.get_bottom_layer_name(), " -> ",
                    segment.get_top_layer_name(), " at (", segment.get_start_x(), ", ", segment.get_start_y(), ").");
      }
      for (const auto& cut : cuts)
        cut_geometry.add(cut.get_layer_name(), cut, id->second);
      for (const auto& shape : viaLayerShapes(segment, technology_rules)) {
        check_shape(shape.get_layer_name(), shape);
      }
    }
  }

  const auto supplied = getSupplyReachability(pg_model, true);
  int32_t isolated_rail_num = 0;
  for (int32_t idx = 0; idx < static_cast<int32_t>(segments.size()); idx++) {
    const PGSegment& segment = segments[idx];
    if (segment.get_type() != PGSegmentType::kFollowPin || supplied[idx]) {
      continue;
    }
    if (isolated_rail_num == 0) {
      FPLOG.warn(Loc::current(), "Unconnected PDN rail: net=", segment.get_net_name(), " layer=", segment.get_layer_name(), " rect=(", segment.get_ll_x(), ",",
                 segment.get_ll_y(), ")-(", segment.get_ur_x(), ",", segment.get_ur_y(), ").");
    }
    isolated_rail_num++;
  }
  if (isolated_rail_num > 0) {
    FPLOG.error(Loc::current(), "Found ", isolated_rail_num,
                " PDN follow-pin rail segment(s) without a physical connection to the supply mesh. Floorplan output is stopped.");
  }

  std::map<int32_t, std::vector<const Row*>> rows_by_y;
  for (const Row& row : database.get_row_list()) {
    rows_by_y[row.get_y()].push_back(&row);
  }
  for (auto& [y, rows] : rows_by_y) {
    std::sort(rows.begin(), rows.end(), [](const Row* first, const Row* second) { return first->get_ll_x() < second->get_ll_x(); });
  }
  std::map<std::pair<std::string, int32_t>, PGIntervals> rails_by_net_y;
  for (const auto& segment : segments) {
    if (segment.get_type() == PGSegmentType::kFollowPin && segment.is_horizontal()) {
      rails_by_net_y[{segment.get_net_name(), segment.get_start_y()}].emplace_back(segment.get_ll_x(), segment.get_ur_x());
    }
  }
  for (auto& [key, intervals] : rails_by_net_y) {
    mergePGIntervals(intervals);
  }

  int32_t missing_rail_num = 0;
  std::string first_missing_instance_name;
  for (const Instance& instance : database.get_instance_list()) {
    if (!instance.get_placed() || instance.get_macro() || instance.is_delete_instance() || instance.get_width() <= 0 || instance.get_height() <= 0) {
      continue;
    }
    const auto master = database.get_cell_master_map().find(instance.get_master_name());
    if (master != database.get_cell_master_map().end() && (master->second.get_pad() || master->second.get_pad_filler() || master->second.get_corner())) {
      continue;
    }
    const int32_t x = instance.get_x();
    const int32_t right = x + instance.get_width();
    const int32_t top = instance.get_y() + instance.get_height();
    auto has_rail = [&](const std::string& net, int32_t y) {
      const auto rail = rails_by_net_y.find({net, y});
      if (rail == rails_by_net_y.end()) {
        return false;
      }
      const auto& intervals = rail->second;
      const auto span = firstOverlappingInterval(intervals, x);
      return span != intervals.end() && span->first <= x && right <= span->second;
    };
    bool covered = false;
    const auto found = rows_by_y.find(instance.get_y());
    if (found != rows_by_y.end()) {
      const auto& rows = found->second;
      auto row = std::upper_bound(rows.begin(), rows.end(), x, [](int32_t x, const Row* r) { return x < r->get_ll_x(); });
      // Fragmented rows at the same y have disjoint legal site intervals.
      if (row != rows.begin()) {
        const Row& site_row = **std::prev(row);
        covered = right <= site_row.get_ur_x() && top <= site_row.get_ur_y() && has_rail(rowRailNet(pg_model, site_row, false), site_row.get_y())
                  && has_rail(rowRailNet(pg_model, site_row, true), site_row.get_ur_y());
      }
    }
    if (!covered && missing_rail_num++ == 0) {
      first_missing_instance_name = instance.get_name();
    }
  }
  if (missing_rail_num > 0) {
    FPLOG.error(Loc::current(), "Found ", missing_rail_num, " placed cells outside usable rows or without complete PDN rail coverage, first ",
                first_missing_instance_name, ". Floorplan output is stopped.");
  }

  validateDedicatedPGConnectivity(pg_model);

  const auto& config = FPDM.getConfig();
  if (!config.pg_require_connected_pins || _placed_macro_list.empty()) {
    return;
  }
  PGGeometryIndex supply_geometry(bin_size);
  for (size_t index = 0; index < segments.size(); ++index) {
    if (supplied[index]) {
      addPGSegmentGeometry(supply_geometry, database, database.get_pg_segment_list()[index], technology_rules);
    }
  }
  for (const auto& net : database.get_pg_net_list()) {
    const auto& required_nets = config.pg_required_net_list;
    if (!required_nets.empty() && std::find(required_nets.begin(), required_nets.end(), net.get_name()) == required_nets.end()) {
      continue;
    }
    const int32_t net_id = database.get_pg_net_name_to_idx_map().at(net.get_name());
    if (pg_model.isDedicatedPGNet(net_id)) {
      continue;
    }
    for (const auto& [instance_name, pin_name] : net.get_instance_pins()) {
      const auto inst = database.get_instance_name_to_idx_map().find(instance_name);
      if (inst == database.get_instance_name_to_idx_map().end()) {
        continue;
      }
      const auto& instance = database.get_instance_list()[inst->second];
      if (!instance.get_placed() || instance.is_delete_instance() || !instance.get_macro()) {
        continue;
      }
      const auto master = database.get_cell_master_map().find(instance.get_master_name());
      const auto shapes
          = master == database.get_cell_master_map().end() ? instance.get_pin_shape_list() : FPI.getPlacedShapes(instance, master->second.get_pg_pin_shapes());
      const bool connected = std::any_of(shapes.begin(), shapes.end(), [&](const auto& shape) {
        return shape.get_pin_name() == pin_name && supply_geometry.touching(shape.get_layer_name(), shape).contains(net_id);
      });
      if (!connected) {
        FPLOG.error(Loc::current(), "Unconnected macro PG terminal ", instance_name, "/", pin_name, " on net ", net.get_name(), " after mesh cleanup.");
      }
    }
  }
}

void PDNGenerator::validateDedicatedPGConnectivity(PGModel& pg_model)
{
  const auto& connections = pg_model.get_dedicated_pg_connections();
  if (connections.empty()) {
    return;
  }

  Database& database = FPDM.getDatabase();
  const bool technology_rules = hasTechnologyViaRules();
  const int32_t bin_size = 16 * database.get_micron_dbu();
  const auto bindings = pgPinBindings(database);

  // Build exact foreign-net metal, routing OBS (OBS - own_pins), and cut OBS indexes.
  PGGeometryIndex foreign_metal(bin_size);
  PGGeometryIndex routing_obs(bin_size);
  PGGeometryIndex cut_obs(bin_size);

  for (auto& segment : database.get_pg_segment_list()) {
    const auto net_it = database.get_pg_net_name_to_idx_map().find(segment.get_net_name());
    if (net_it == database.get_pg_net_name_to_idx_map().end()) {
      continue;
    }
    const int32_t net_id = net_it->second;
    if (segment.is_line()) {
      foreign_metal.add(segment.get_layer_name(), wireRect(segment), net_id);
    } else if (segment.get_type() == PGSegmentType::kVia) {
      for (const auto& shape : viaLayerShapes(segment, technology_rules)) {
        foreign_metal.add(shape.get_layer_name(), shape, net_id);
      }
    }
  }
  for (const auto& instance : database.get_instance_list()) {
    if (!instance.get_placed() || instance.is_delete_instance()) {
      continue;
    }
    const auto master_it = database.get_cell_master_map().find(instance.get_master_name());
    if (master_it == database.get_cell_master_map().end()) {
      continue;
    }
    const CellMaster& master = master_it->second;
    const bool track_obs = instance.get_macro() || master.get_pad() || master.get_pad_filler() || master.get_corner();
    if (!track_obs) {
      continue;
    }
    std::map<std::string, std::vector<PlanarRect>> own_pins_by_layer;
    for (const auto& shape : FPI.getPlacedShapes(instance, master.get_pg_pin_shapes())) {
      const int32_t net_id = pinNet(bindings, instance, shape);
      foreign_metal.add(shape.get_layer_name(), shape, net_id);
      own_pins_by_layer[shape.get_layer_name()].push_back(shape);
    }
    for (const auto& shape : FPI.getPlacedShapes(instance, master.get_signal_pin_shapes())) {
      foreign_metal.add(shape.get_layer_name(), shape, -1);
      own_pins_by_layer[shape.get_layer_name()].push_back(shape);
    }
    for (const auto& shape : FPI.getPlacedShapes(instance, master.get_obs_only_shapes())) {
      const auto it = own_pins_by_layer.find(shape.get_layer_name());
      if (it == own_pins_by_layer.end()) {
        routing_obs.add(shape.get_layer_name(), shape, -1);
      } else {
        for (const auto& piece : subtractPinsFromObstruction(shape, it->second)) {
          routing_obs.add(shape.get_layer_name(), piece, -1);
        }
      }
    }
    for (const auto& shape : FPI.getPlacedShapes(instance, master.get_cut_obstruction_shapes())) {
      cut_obs.add(shape.get_layer_name(), shape, shape.get_pin_name().empty() ? -1 : pinNet(bindings, instance, shape));
    }
    if (!master.get_pin_cut_shapes().empty() || !master.get_pin_via_cuts().empty()) {
      for (const auto& shape : FPI.getPlacedPinCutShapes(instance, master)) {
        cut_obs.add(shape.get_layer_name(), shape, shape.get_pin_name().empty() ? -1 : pinNet(bindings, instance, shape));
      }
    }
  }

  auto get_terminal_shapes = [&](const std::string& instance_name, const std::string& pin_name) -> std::vector<InstancePinShape> {
    std::vector<InstancePinShape> result;
    const auto inst_it = database.get_instance_name_to_idx_map().find(instance_name);
    if (inst_it == database.get_instance_name_to_idx_map().end()) {
      return result;
    }
    const Instance& instance = database.get_instance_list()[inst_it->second];
    if (!instance.get_placed() || instance.is_delete_instance()) {
      return result;
    }
    const auto master_it = database.get_cell_master_map().find(instance.get_master_name());
    if (master_it == database.get_cell_master_map().end()) {
      for (const auto& shape : instance.get_pin_shape_list()) {
        if (shape.get_pin_name() == pin_name && findRoutingLayer(shape.get_layer_name()) != nullptr) {
          result.push_back(shape);
        }
      }
      return result;
    }
    std::vector<InstancePinShape> local;
    for (const auto& shape : master_it->second.get_pg_pin_shapes()) {
      if (shape.get_pin_name() == pin_name && findRoutingLayer(shape.get_layer_name()) != nullptr) {
        local.push_back(shape);
      }
    }
    return FPI.getPlacedShapes(instance, local);
  };

  for (const auto& conn : connections) {
    const auto pad_shapes = get_terminal_shapes(conn.pad_instance, conn.pad_pin);
    const auto macro_shapes = get_terminal_shapes(conn.macro_instance, conn.macro_pin);
    if (pad_shapes.empty() || macro_shapes.empty()) {
      FPLOG.error(Loc::current(), "Dedicated PG net '", conn.net_name, "' has missing placed geometry for '", conn.pad_instance, "/", conn.pad_pin, "' or '",
                  conn.macro_instance, "/", conn.macro_pin, "'.");
      continue;
    }

    struct ConductorShape
    {
      std::string layer;
      PlanarRect rect;
      int32_t conductor_id = -1;
      bool is_pin = false;
    };
    std::vector<ConductorShape> shapes;
    int32_t next_conductor = 0;

    // Group each terminal's shapes by LEF PORT index as internally connected conductors.
    std::map<int32_t, int32_t> pad_port_conductor;
    for (const auto& s : pad_shapes) {
      auto [it, inserted] = pad_port_conductor.try_emplace(s.get_port_idx(), next_conductor);
      if (inserted) {
        ++next_conductor;
      }
      shapes.push_back({s.get_layer_name(), s, it->second, true});
    }
    std::map<int32_t, int32_t> macro_port_conductor;
    for (const auto& s : macro_shapes) {
      auto [it, inserted] = macro_port_conductor.try_emplace(s.get_port_idx(), next_conductor);
      if (inserted) {
        ++next_conductor;
      }
      shapes.push_back({s.get_layer_name(), s, it->second, true});
    }

    const int32_t first_generated_conductor = next_conductor;
    std::vector<std::pair<int32_t, std::set<int32_t>>> via_layer_orders;
    for (auto& segment : database.get_pg_segment_list()) {
      if (segment.get_net_name() != conn.net_name) {
        continue;
      }
      const int32_t cid = next_conductor++;
      if (segment.is_line()) {
        const PlanarRect rect = wireRect(segment);
        shapes.push_back({segment.get_layer_name(), rect, cid, false});
        // Check foreign-net boundary touch (matching iLVS) and routing OBS positive overlap.
        bool short_found = false;
        foreign_metal.visitNearby(segment.get_layer_name(), rect, 0, [&](const PGGeometryIndex::Obstacle& obs) {
          if (obs.net != conn.net_idx && rectsTouchOrOverlap(rect, obs.rect)) {
            short_found = true;
            return false;
          }
          return true;
        });
        if (short_found) {
          FPLOG.error(Loc::current(), "Dedicated PG net '", conn.net_name, "' wire on ", segment.get_layer_name(), " touches foreign geometry at (",
                      rect.get_ll_x(), ",", rect.get_ll_y(), ")-(", rect.get_ur_x(), ",", rect.get_ur_y(), ").");
        }
        bool obs_hit = false;
        routing_obs.visitNearby(segment.get_layer_name(), rect, 0, [&](const PGGeometryIndex::Obstacle& obs) {
          if (rectsPositiveOverlap(rect, obs.rect)) {
            obs_hit = true;
            return false;
          }
          return true;
        });
        if (obs_hit) {
          FPLOG.error(Loc::current(), "Dedicated PG net '", conn.net_name, "' wire on ", segment.get_layer_name(), " overlaps routing OBS at (",
                      rect.get_ll_x(), ",", rect.get_ll_y(), ")-(", rect.get_ur_x(), ",", rect.get_ur_y(), ").");
        }
      } else if (segment.get_type() == PGSegmentType::kVia) {
        const auto vshapes = viaLayerShapes(segment, technology_rules);
        if (vshapes.empty()) {
          FPLOG.error(Loc::current(), "Dedicated PG net '", conn.net_name, "' has illegal via stack at (", segment.get_start_x(), ",", segment.get_start_y(),
                      ").");
          continue;
        }
        std::set<int32_t> orders;
        for (const auto& vs : vshapes) {
          if (const auto* rl = findRoutingLayer(vs.get_layer_name()); rl != nullptr) {
            orders.insert(rl->get_order());
          }
          shapes.push_back({vs.get_layer_name(), vs, cid, false});
          bool short_found = false;
          foreign_metal.visitNearby(vs.get_layer_name(), vs, 0, [&](const PGGeometryIndex::Obstacle& obs) {
            if (obs.net != conn.net_idx && rectsTouchOrOverlap(vs, obs.rect)) {
              short_found = true;
              return false;
            }
            return true;
          });
          if (short_found) {
            FPLOG.error(Loc::current(), "Dedicated PG net '", conn.net_name, "' via metal on ", vs.get_layer_name(), " touches foreign geometry at (",
                        vs.get_ll_x(), ",", vs.get_ll_y(), ")-(", vs.get_ur_x(), ",", vs.get_ur_y(), ").");
          }
          bool obs_hit = false;
          routing_obs.visitNearby(vs.get_layer_name(), vs, 0, [&](const PGGeometryIndex::Obstacle& obs) {
            if (rectsPositiveOverlap(vs, obs.rect)) {
              obs_hit = true;
              return false;
            }
            return true;
          });
          if (obs_hit) {
            FPLOG.error(Loc::current(), "Dedicated PG net '", conn.net_name, "' via metal on ", vs.get_layer_name(), " overlaps routing OBS at (",
                        vs.get_ll_x(), ",", vs.get_ll_y(), ")-(", vs.get_ur_x(), ",", vs.get_ur_y(), ").");
          }
        }
        if (technology_rules) {
          const auto cuts = FPI.getPGViaCutShapes(segment);
          if (cuts.empty()) {
            FPLOG.error(Loc::current(), "Dedicated PG net '", conn.net_name, "' via at (", segment.get_start_x(), ",", segment.get_start_y(),
                        ") generates zero physical cuts.");
          }
          for (const auto& cut : cuts) {
            const int32_t cut_sp = FPI.getCutLayerSpacing(cut.get_layer_name(), false);
            bool cut_hit = false;
            cut_obs.visitNearby(cut.get_layer_name(), cut, cut_sp, [&](const PGGeometryIndex::Obstacle& obs) {
              if (obs.net != conn.net_idx && rectsConflictWithSpacing(cut, obs.rect, cut_sp)) {
                cut_hit = true;
                return false;
              }
              return true;
            });
            if (cut_hit) {
              FPLOG.error(Loc::current(), "Dedicated PG net '", conn.net_name, "' via cut on ", cut.get_layer_name(), " violates cut OBS at (",
                          cut.get_ll_x(), ",", cut.get_ll_y(), ")-(", cut.get_ur_x(), ",", cut.get_ur_y(), ").");
              break;
            }
          }
        }
        via_layer_orders.emplace_back(cid, std::move(orders));
      }
    }

    if (next_conductor == first_generated_conductor) {
      FPLOG.error(Loc::current(), "Dedicated PG net '", conn.net_name, "' has no generated routing geometry.");
      continue;
    }

    PGConnectivity dsu(next_conductor);
    for (size_t i = 0; i < shapes.size(); ++i) {
      for (size_t j = i + 1; j < shapes.size(); ++j) {
        if (shapes[i].conductor_id == shapes[j].conductor_id || shapes[i].layer != shapes[j].layer) {
          continue;
        }
        if (shapes[i].is_pin && shapes[j].is_pin) {
          if (rectsTouchOrOverlap(shapes[i].rect, shapes[j].rect)) {
            dsu.connect(shapes[i].conductor_id, shapes[j].conductor_id);
          }
        } else if (rectsPositiveOverlap(shapes[i].rect, shapes[j].rect)) {
          dsu.connect(shapes[i].conductor_id, shapes[j].conductor_id);
        }
      }
    }

    int32_t connected_root = -1;
    for (const auto& [pad_port, pad_cid] : pad_port_conductor) {
      for (const auto& [macro_port, macro_cid] : macro_port_conductor) {
        if (dsu.getRoot(pad_cid) == dsu.getRoot(macro_cid)) {
          connected_root = dsu.getRoot(pad_cid);
          break;
        }
      }
      if (connected_root >= 0) {
        break;
      }
    }
    if (connected_root < 0) {
      FPLOG.error(Loc::current(), "Dedicated PG net '", conn.net_name, "' failed physical connectivity between '", conn.pad_instance, "/", conn.pad_pin,
                  "' and '", conn.macro_instance, "/", conn.macro_pin, "'.");
      continue;
    }
    for (int32_t cid = first_generated_conductor; cid < next_conductor; ++cid) {
      if (dsu.getRoot(cid) != connected_root) {
        FPLOG.error(Loc::current(), "Dedicated PG net '", conn.net_name, "' contains disconnected conductor island(s).");
        break;
      }
    }
    // iLVS PDNChecker requires a connected cross-layer via pair on non-IO-ring PG nets
    // to establish its supply reference component.
    bool has_supply_ref_via = false;
    for (const auto& [cid, orders] : via_layer_orders) {
      if (dsu.getRoot(cid) == connected_root && orders.size() >= 2) {
        has_supply_ref_via = true;
        break;
      }
    }
    if (!has_supply_ref_via) {
      FPLOG.error(Loc::current(), "Dedicated PG net '", conn.net_name,
                  "' has no connected cross-layer via transition required for iLVS supply-reference validation.");
    }
  }
}

PGConnectivity PDNGenerator::buildPGConnectivity()
{
  Database& database = FPDM.getDatabase();
  std::vector<PGSegment>& segments = database.get_pg_segment_list();
  PGConnectivity connectivity(static_cast<int32_t>(segments.size()));
  std::map<std::string, PGGeometryIndex> net_geometry_map;
  const bool technology_rules = hasTechnologyViaRules();
  for (int32_t idx = 0; idx < static_cast<int32_t>(segments.size()); ++idx) {
    PGSegment& segment = segments[idx];
    PGGeometryIndex& geometry = net_geometry_map.try_emplace(segment.get_net_name(), 10 * database.get_micron_dbu()).first->second;
    auto connect = [&](const std::string& layer, const PlanarRect& rect) {
      for (int32_t other : geometry.touching(layer, rect)) {
        connectivity.connect(idx, other);
      }
      geometry.add(layer, rect, idx);
    };
    if (segment.is_line()) {
      connect(segment.get_layer_name(), wireRect(segment));
    } else if (segment.get_type() == PGSegmentType::kVia) {
      for (const auto& shape : viaLayerShapes(segment, technology_rules)) {
        connect(shape.get_layer_name(), shape);
      }
    }
  }
  return connectivity;
}

void PDNGenerator::outputPowerLocation(PGModel& pg_model)
{
  Monitor monitor;
  FPLOG.info(Loc::current(), "Starting...");

  const auto& config = FPDM.getConfig();
  auto& database = FPDM.getDatabase();
  const int32_t micron_dbu = database.get_micron_dbu();
  const std::string ploc_path = FPUTIL.getString(config.pg_temp_directory_path, "power.ploc");

  auto& mesh_coords = pg_model.get_power_net_coord_map();
  mesh_coords.clear();

  if (config.pg_source_mode == PGSourceMode::kExternal) {
    FPLOG.info(Loc::current(), "Skipping automatic power.ploc generation (source_mode=external); preserving any existing file.");
    FPLOG.info(Loc::current(), "Completed", monitor.getStatsInfo());
    return;
  }

  if (config.pg_source_mode == PGSourceMode::kIOPads) {
    if (micron_dbu <= 0) {
      FPLOG.error(Loc::current(), "Cannot write power.ploc: invalid micron DBU.");
    }
    const auto declarations = loadIOPadSourceDeclarations(config.io_cell_definition_file);
    if (declarations.empty()) {
      FPLOG.error(Loc::current(), "Cannot write power.ploc in source_mode 'io_pads': no IO supply pad source declared in '",
                  config.io_cell_definition_file, "'.");
    }

    struct ResolvedSourcePad
    {
      std::string master_name;
      std::string pin_name;
      std::vector<std::string> net_patterns;
      const CellMaster* master = nullptr;
      std::string layer_name;
      PlanarCoord local_anchor;
      bool required = false;
      int32_t instance_count = 0;
    };
    std::map<std::string, std::vector<ResolvedSourcePad>> source_pads_by_master;
    for (const IOPadSourceDeclaration& decl : declarations) {
      const auto master_it = database.get_cell_master_map().find(decl.master_name);
      const bool valid_master
          = master_it != database.get_cell_master_map().end() && master_it->second.get_width() > 0 && master_it->second.get_height() > 0;
      if (!valid_master) {
        if (decl.required) {
          FPLOG.error(Loc::current(), "Cannot write power.ploc: unknown or invalid IO supply pad master '", decl.master_name, "'.");
        }
        source_pads_by_master[decl.master_name].push_back(
            ResolvedSourcePad{decl.master_name, decl.pin_name, decl.net_patterns, nullptr, decl.source.layer, PlanarCoord(), false, 0});
        continue;
      }
      const PlanarCoord local_anchor = validateIOPadSourceSpec(database, master_it->second, decl.pin_name, decl.source, /*require_routing_layer=*/true);
      source_pads_by_master[decl.master_name].push_back(ResolvedSourcePad{decl.master_name, decl.pin_name, decl.net_patterns, &master_it->second,
                                                                          decl.source.layer, local_anchor, decl.required, 0});
    }

    using TerminalKey = std::pair<std::string, std::string>;
    std::map<TerminalKey, std::set<std::string>> pg_nets_by_terminal;
    std::map<std::string, std::set<std::string>> pg_nets_by_instance;
    for (const PGNet& pg_net : database.get_pg_net_list()) {
      for (const auto& [inst_name, pin_name] : pg_net.get_instance_pins()) {
        pg_nets_by_terminal[{inst_name, pin_name}].insert(pg_net.get_name());
        pg_nets_by_instance[inst_name].insert(pg_net.get_name());
      }
    }
    std::map<TerminalKey, std::set<std::string>> explicit_nets_by_terminal;
    std::map<std::string, std::set<std::string>> explicit_nets_by_instance;
    const bool has_pg_net_catalog = !database.get_pg_net_list().empty();
    for (const Net& net : database.get_net_list()) {
      const bool is_pg_like = net.get_pdn() || database.get_pg_net_name_to_idx_map().contains(net.get_name());
      for (const NetPin& pin : net.get_net_pin_list()) {
        if (pin.get_io()) {
          continue;
        }
        explicit_nets_by_terminal[{pin.get_instance_name(), pin.get_pin_name()}].insert(net.get_name());
        if (!has_pg_net_catalog || is_pg_like) {
          explicit_nets_by_instance[pin.get_instance_name()].insert(net.get_name());
        }
      }
    }
    bool has_terminal_bindings = !pg_nets_by_terminal.empty() || !explicit_nets_by_terminal.empty();
    for (const Instance& instance : database.get_instance_list()) {
      if (!instance.is_delete_instance() && !instance.get_io_cell_net_name().empty()) {
        has_terminal_bindings = true;
        break;
      }
    }

    struct PlocRow
    {
      std::string net_name;
      std::string instance_name;
      std::string pin_name;
      std::string source_name;
      std::string layer_name;
      int32_t x = 0;
      int32_t y = 0;
    };
    const PlanarRect& die = database.get_die();
    const bool check_die_bounds = die.get_width() > 0 && die.get_height() > 0;
    std::vector<PlocRow> rows;
    std::map<std::string, int32_t> instance_row_counts;

    std::set<std::string> bonded_host_names;
    std::set<std::string> bondable_host_masters;
    std::map<std::string, std::string> renamed_from;
    if (config.io_cell_bond_pad.enable) {
      for (const Instance& inst : database.get_instance_list()) {
        if (!inst.is_delete_instance() && inst.get_placed() && !inst.is_from_netlist() && inst.get_name().starts_with("IO_BOND_")) {
          bonded_host_names.insert(inst.get_name().substr(8));
        }
      }
      for (const auto& [old_name, new_name] : database.get_instance_rename_map()) {
        renamed_from[new_name] = old_name;
      }
      if (!config.io_cell_definition_file.empty()) {
        std::ifstream def_stream(config.io_cell_definition_file);
        if (def_stream) {
          nlohmann::json def_json;
          def_stream >> def_json;
          if (def_json.is_object() && def_json.contains("bond_pads") && def_json["bond_pads"].is_object()
              && def_json["bond_pads"].contains("hosts") && def_json["bond_pads"]["hosts"].is_object()) {
            for (const auto& [mname, _] : def_json["bond_pads"]["hosts"].items()) {
              bondable_host_masters.insert(mname);
            }
          }
        }
      }
    }

    for (const Instance& instance : database.get_instance_list()) {
      if (!instance.get_placed() || instance.is_delete_instance()
          || (!instance.is_from_netlist() && instance.get_name().starts_with("IO_FILL_"))) {
        continue;
      }
      if (config.io_cell_bond_pad.enable) {
        const auto& inst_name = instance.get_name();
        const bool explicitly_excluded = config.io_cell_bond_pad.exclude_instances.contains(inst_name)
                                         || (renamed_from.contains(inst_name)
                                             && config.io_cell_bond_pad.exclude_instances.contains(renamed_from.at(inst_name)));
        const bool missing_bondpad = !bonded_host_names.empty() && bondable_host_masters.contains(instance.get_master_name())
                                     && !bonded_host_names.contains(inst_name);
        if (explicitly_excluded || missing_bondpad) {
          continue;
        }
      }
      auto pad_list_it = source_pads_by_master.find(instance.get_master_name());
      if (pad_list_it == source_pads_by_master.end()) {
        continue;
      }
      for (ResolvedSourcePad& pad : pad_list_it->second) {
        if (pad.master == nullptr) {
          FPLOG.error(Loc::current(), "Cannot write power.ploc: placed IO supply pad '", instance.get_name(), "' references unknown or invalid master '",
                      pad.master_name, "'.");
        }
        std::set<std::string> candidates;
        if (!instance.get_io_cell_net_name().empty()
            && (pad.pin_name.empty() || instance.get_io_cell_pin_name().empty() || instance.get_io_cell_pin_name() == pad.pin_name)) {
          candidates.insert(instance.get_io_cell_net_name());
        }
        if (candidates.empty()) {
          if (!pad.pin_name.empty()) {
            if (const auto it = pg_nets_by_terminal.find({instance.get_name(), pad.pin_name}); it != pg_nets_by_terminal.end()) {
              candidates.insert(it->second.begin(), it->second.end());
            } else if (const auto eit = explicit_nets_by_terminal.find({instance.get_name(), pad.pin_name}); eit != explicit_nets_by_terminal.end()) {
              candidates.insert(eit->second.begin(), eit->second.end());
            }
          } else {
            if (const auto it = pg_nets_by_instance.find(instance.get_name()); it != pg_nets_by_instance.end()) {
              candidates.insert(it->second.begin(), it->second.end());
            } else if (const auto eit = explicit_nets_by_instance.find(instance.get_name()); eit != explicit_nets_by_instance.end()) {
              candidates.insert(eit->second.begin(), eit->second.end());
            }
          }
        }
        const bool resolved_from_instance = !candidates.empty();
        if (resolved_from_instance && !pad.net_patterns.empty()) {
          std::set<std::string> filtered;
          for (const std::string& net_name : candidates) {
            if (matchesAnyIOPadNetPattern(net_name, pad.net_patterns)) {
              filtered.insert(net_name);
            }
          }
          candidates = std::move(filtered);
        }
        if (!resolved_from_instance && !has_terminal_bindings && !pad.net_patterns.empty()) {
          auto match_candidate = [&](const std::string& net_name) {
            if (matchesAnyIOPadNetPattern(net_name, pad.net_patterns)) {
              candidates.insert(net_name);
            }
          };
          if (!database.get_pg_net_list().empty()) {
            for (const PGNet& net : database.get_pg_net_list()) {
              match_candidate(net.get_name());
            }
          } else {
            for (const Net& net : database.get_net_list()) {
              match_candidate(net.get_name());
            }
          }
        }

        if (candidates.size() > 1) {
          FPLOG.error(Loc::current(), "Cannot write power.ploc: IO supply pad '", instance.get_name(), "' (master '", pad.master_name, "', pin '",
                      pad.pin_name, "') resolved to ", candidates.size(), " ambiguous nets.");
        }
        if (candidates.empty()) {
          if (pad.required) {
            FPLOG.error(Loc::current(), "Cannot write power.ploc: required IO supply pad '", instance.get_name(), "' (master '", pad.master_name,
                        "', pin '", pad.pin_name, "') did not resolve to any PG net.");
          }
          if (!resolved_from_instance) {
            FPLOG.warn(Loc::current(), "Skipping unconnected optional IO supply pad '", instance.get_name(), "' (master '", pad.master_name, "', pin '",
                       pad.pin_name, "').");
          }
          continue;
        }

        const PlanarCoord die_coord = FPI.transformMasterPoint(instance, *pad.master, pad.local_anchor.get_x(), pad.local_anchor.get_y());
        if (check_die_bounds
            && (die_coord.get_x() < die.get_ll_x() || die_coord.get_x() > die.get_ur_x() || die_coord.get_y() < die.get_ll_y()
                || die_coord.get_y() > die.get_ur_y())) {
          FPLOG.error(Loc::current(), "Cannot write power.ploc: transformed anchor (", static_cast<double>(die_coord.get_x()) / micron_dbu, ", ",
                      static_cast<double>(die_coord.get_y()) / micron_dbu, ") um for IO supply pad '", instance.get_name(),
                      "' falls outside die bounds.");
        }
        rows.push_back(PlocRow{*candidates.begin(), instance.get_name(), pad.pin_name, instance.get_name(), pad.layer_name, die_coord.get_x(),
                               die_coord.get_y()});
        ++pad.instance_count;
        ++instance_row_counts[instance.get_name()];
      }
    }

    for (const auto& [master_name, pads] : source_pads_by_master) {
      for (const ResolvedSourcePad& pad : pads) {
        if (pad.required && pad.instance_count == 0) {
          FPLOG.error(Loc::current(), "Cannot write power.ploc in source_mode 'io_pads': no placed instance for required IO supply pad master '",
                      master_name, "' (pin '", pad.pin_name, "').");
        }
      }
    }
    if (rows.empty()) {
      FPLOG.error(Loc::current(), "Cannot write power.ploc in source_mode 'io_pads': resolved zero placed IO supply pad anchors.");
    }

    for (PlocRow& row : rows) {
      if (instance_row_counts[row.instance_name] > 1 && !row.pin_name.empty()) {
        row.source_name = row.instance_name + "_" + row.pin_name;
      }
    }
    std::sort(rows.begin(), rows.end(), [](const PlocRow& lhs, const PlocRow& rhs) {
      return std::tie(lhs.net_name, lhs.source_name, lhs.layer_name, lhs.x, lhs.y)
             < std::tie(rhs.net_name, rhs.source_name, rhs.layer_name, rhs.x, rhs.y);
    });

    std::ofstream* power_file = FPUTIL.getOutputFileStream(ploc_path);
    power_file->precision(std::numeric_limits<double>::digits10);
    FPUTIL.pushStream(power_file, "# name x_um y_um layer net\n");
    for (const PlocRow& row : rows) {
      FPUTIL.pushStream(power_file, row.source_name, " ", static_cast<double>(row.x) / micron_dbu, " ", static_cast<double>(row.y) / micron_dbu, " ",
                        row.layer_name, " ", row.net_name, "\n");
    }
    power_file->flush();
    if (!power_file->good()) {
      FPLOG.error(Loc::current(), "Failed to write power.ploc.");
    }
    FPUTIL.closeFileStream(power_file);
    FPLOG.info(Loc::current(), "Wrote ", rows.size(), " IO pad supply locations (source_mode=io_pads).");
    FPLOG.info(Loc::current(), "Completed", monitor.getStatsInfo());
    return;
  }

  // PGSourceMode::kMesh: emit top-layer stripe intersection points; fall back
  // to dual-layer ring corner vias when rings are the sole top supply pair.
  auto& source_layers = pg_model.get_power_net_source_layer_map();
  source_layers.clear();
  const auto& pair = pg_model.get_power_layer_pair();
  if (!pair.get_first_layer_name().empty() && !pair.get_second_layer_name().empty()) {
    const bool technology_rules = hasTechnologyViaRules();
    auto collect_pair_vias = [&](PGSegmentType conductor_type) {
      PGGeometryIndex conductors(10 * micron_dbu);
      for (auto& segment : database.get_pg_segment_list()) {
        if (segment.get_type() == conductor_type
            && (segment.get_layer_name() == pair.get_first_layer_name() || segment.get_layer_name() == pair.get_second_layer_name())) {
          addPGSegmentGeometry(conductors, database, segment, technology_rules);
        }
      }
      for (auto& via : database.get_pg_segment_list()) {
        if (via.get_type() != PGSegmentType::kVia || via.get_bottom_layer_name() != pair.get_first_layer_name()
            || via.get_top_layer_name() != pair.get_second_layer_name()) {
          continue;
        }
        const auto net = database.get_pg_net_name_to_idx_map().find(via.get_net_name());
        if (net == database.get_pg_net_name_to_idx_map().end()) {
          continue;
        }
        const int32_t net_id = net->second;
        bool touches_bottom = false;
        bool touches_top = false;
        for (const auto& shape : viaLayerShapes(via, technology_rules)) {
          if (conductors.touching(shape.get_layer_name(), shape).contains(net_id)) {
            touches_bottom |= shape.get_layer_name() == pair.get_first_layer_name();
            touches_top |= shape.get_layer_name() == pair.get_second_layer_name();
          }
        }
        if (touches_bottom && touches_top) {
          mesh_coords[via.get_net_name()].emplace(via.get_start_x(), via.get_start_y());
          source_layers[via.get_net_name()] = pair.get_second_layer_name();
        }
      }
    };
    collect_pair_vias(PGSegmentType::kStripe);
    if (mesh_coords.empty() && !pg_model.get_ring_groups().empty()) {
      collect_pair_vias(PGSegmentType::kRing);
    }
  }
  if (!pg_model.get_ring_groups().empty()) {
    for (const auto& group : pg_model.get_ring_groups()) {
      for (const std::string& net_name : group.nets) {
        if (mesh_coords.contains(net_name) && !mesh_coords[net_name].empty()) {
          continue;
        }
        for (const auto& corner : group.corners) {
          if (corner.net_name != net_name) {
            continue;
          }
          const int32_t cx = (corner.overlap.get_ll_x() + corner.overlap.get_ur_x()) / 2;
          const int32_t cy = (corner.overlap.get_ll_y() + corner.overlap.get_ur_y()) / 2;
          mesh_coords[net_name].emplace(cx, cy);
          source_layers[net_name] = corner.top_layer;
        }
      }
    }
  }
  std::ofstream* power_file = FPUTIL.getOutputFileStream(ploc_path);
  power_file->precision(std::numeric_limits<double>::digits10);
  FPUTIL.pushStream(power_file, "# name x_um y_um layer net\n");
  for (auto& [net_name, coord_set] : pg_model.get_power_net_coord_map()) {
    const auto layer_it = source_layers.find(net_name);
    const std::string& layer_name
        = (layer_it != source_layers.end() && !layer_it->second.empty()) ? layer_it->second : pg_model.get_power_layer_pair().get_second_layer_name();
    int32_t source_idx = 0;
    for (const auto& [x, y] : coord_set) {
      FPUTIL.pushStream(power_file, net_name, "_", source_idx++, " ", x / 1.0 / micron_dbu, " ", y / 1.0 / micron_dbu, " ", layer_name, " ", net_name, "\n");
    }
  }
  power_file->flush();
  if (!power_file->good()) {
    FPLOG.error(Loc::current(), "Failed to write power.ploc.");
  }
  FPUTIL.closeFileStream(power_file);

  FPLOG.info(Loc::current(), "Completed", monitor.getStatsInfo());
}

}  // namespace ifp

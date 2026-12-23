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
// Runs minimal DRC cases through the production RuleValidator without idb, LEF or DEF.
//
//   idrc_case_runner <case.drc>...          check expectations and invariance oracles
//   idrc_case_runner --print <case.drc>...  print the observed violations (diagnosis only)

#include <stdlib.h>

#include <algorithm>
#include <array>
#include <filesystem>
#include <iostream>
#include <iterator>
#include <random>
#include <stdexcept>
#include <string>
#include <vector>

#include "DRCCase.hpp"
#include "DataManager.hpp"
#include "Logger.hpp"
#include "RuleValidator.hpp"
#include "Utility.hpp"

namespace idrc {

struct RuleValidatorTestAccess
{
  static void prepare(RVCluster& cluster) { DRCRV.prepareRVCluster(cluster, nullptr, nullptr); }
  static auto selectLayers(RVCluster& current, RVCluster& previous) { return DRCRV.selectDirtyLayers(current, previous); }
};

}

namespace {

using namespace idrc;

struct RunOption
{
  std::string label;
  int32_t thread_number = 1;
  int32_t pitch = -1;
  bool reverse_shape_order = false;
};

void destroyDRC()
{
  RuleValidator::destroyInst();
  DataManager::destroyInst();
}

void require(bool success, const std::string& message)
{
  if (!success) {
    throw std::runtime_error(message);
  }
}

DRCShape makeShape(int32_t net, bool routing, int32_t layer, int32_t llx, int32_t lly, int32_t urx, int32_t ury)
{
  return DRCShape(net, LayerRect(PlanarRect(llx, lly, urx, ury), layer), routing);
}

Database makeIncrementalDatabase()
{
  Database database;
  database.set_micron_dbu(1000);
  database.set_manufacture_grid(3);
  database.get_die().set_ll(0, 0);
  database.get_die().set_ur(1000, 1000);
  database.get_off_grid_or_wrong_way_rule().manufacture_grid = 3;
  database.get_max_via_stack_rule().max_via_stack_num = 2;
  database.get_max_via_stack_rule().bottom_routing_layer_idx = 0;
  database.get_max_via_stack_rule().top_routing_layer_idx = 8;
  for (int32_t layer = 0; layer < 5; ++layer) {
    auto& routing = database.get_routing_layer_list().emplace_back();
    routing.set_layer_idx(2 * layer);
    routing.set_layer_order(2 * layer);
    routing.set_layer_name("M" + std::to_string(layer));
    routing.set_pitch(50);
    routing.set_prefer_direction(Direction::kHorizontal);
    routing.get_minimum_area_rule().min_area = 250;
    routing.get_minimum_width_rule().min_width = 8;
    routing.get_maximum_width_rule().max_width = 20;
    routing.get_min_hole_rule().min_hole_area = 200;
    routing.get_min_step_rule().min_step = 10;
    routing.get_min_step_rule().max_edges = 1;
    routing.get_min_step_rule().lef58_min_step = 10;
    routing.get_min_step_rule().lef58_min_adjacent_length = 12;
    routing.get_notch_spacing_rule().notch_spacing = 12;
    routing.get_notch_spacing_rule().notch_length = 20;
    if (layer % 2 != 0) {
      routing.get_notch_spacing_rule().concave_ends = 30;
    }
    routing.get_nonsufficient_metal_overlap_rule().min_width = 8;
    routing.get_parallel_run_length_spacing_rule().has_spacing_list = true;
    auto& spacing = routing.get_parallel_run_length_spacing_rule().spacing_list.emplace_back();
    spacing.spacing_type = LayerSpacingType::kSpacingDefault;
    spacing.min_spacing = 15;
    auto& corner = routing.get_corner_spacing_rule_list().emplace_back();
    corner.has_convex_corner = true;
    corner.width_spacing_list.emplace_back(0, 15);
    auto& fill = routing.get_corner_fill_spacing_rule();
    fill.has_corner_fill = true;
    fill.corner_fill_spacing = 12;
    fill.edge_length_1 = fill.edge_length_2 = fill.adjacent_eol = 24;
    auto& eol = routing.get_end_of_line_spacing_rule_list().emplace_back();
    eol.eol_spacing = 15;
    eol.eol_width = 25;
    eol.eol_within = 12;
    eol.has_enclose_cut = true;
    eol.enclosed_dist = 12;
    eol.cut_to_metal_spacing = 12;
  }
  for (int32_t layer = 0; layer < 4; ++layer) {
    auto& cut = database.get_cut_layer_list().emplace_back();
    cut.set_layer_idx(2 * layer + 1);
    cut.set_layer_order(2 * layer + 1);
    cut.set_layer_name("V" + std::to_string(layer));
    auto& adjacent = cut.get_adjacent_cut_rule();
    adjacent.has_rule = true;
    adjacent.cut_spacing = adjacent.cut_within = 18;
    adjacent.adjacnet_cuts = 2;
    auto& same = cut.get_same_layer_cut_spacing_rule().spacings.emplace_back();
    same.curr_spacing = same.curr_prl_spacing = 18;
    same.curr_prl = 5;
    auto& diff = cut.get_different_layer_cut_spacing_rule();
    diff.below_spacing = diff.below_prl_spacing = 20;
    diff.below_prl = 10;
    auto& edge = cut.get_enclosure_edge_rule_list().emplace_back();
    edge.overhang = 10;
    edge.min_width = 11 + 4 * layer;
    edge.par_length = 20;
    edge.par_within = 12;
    auto& parallel = cut.get_enclosure_parallel_rule();
    parallel = EnclosureParallelRule{};
    parallel.overhang = 10;
    parallel.eol_width = 25;
    parallel.par_spacing = 15;
    parallel.backward_ext = parallel.forward_ext = 10;
    auto& eol = cut.get_cut_eol_spacing_rule();
    eol.eol_spacing = eol.eol_prl_spacing = 20;
    eol.eol_prl = 6;
    eol.eol_width = 25;
    eol.smaller_overhang = 10;
    eol.equal_overhang = 2;
    eol.side_ext = eol.backward_ext = 10;
    eol.span_length = 24;
  }
  for (int32_t type = static_cast<int32_t>(ViolationType::kNone) + 1; type <= static_cast<int32_t>(ViolationType::kSameLayerCutSpacing); ++type) {
    if (static_cast<ViolationType>(type) != ViolationType::kMacroObsSpacing) {
      database.get_exist_rule_set().insert(static_cast<ViolationType>(type));
    }
  }
  return database;
}

void checkBoundaries(const RVLayerData& layer, const PolygonData& polygon)
{
  size_t checked = 0;
  const auto check_loop = [&](GTLHolePolyInt loop, bool is_hole) {
    std::vector<PlanarCoord> coords;
    for (const auto& point : loop) {
      coords.push_back(DRCUTIL.convertToPlanarCoord(point));
    }
    const Rotation rotation = DRCUTIL.getRotation(loop);
    const auto boundaries = layer.getBoundaries(polygon).subspan(checked, coords.size());
    const int32_t first_id = layer.getBoundaryId(boundaries.front());
    for (size_t i = 0; i < coords.size(); ++i) {
      const size_t prev = (i + coords.size() - 1) % coords.size();
      const size_t next = (i + 1) % coords.size();
      const BoundaryData& boundary = boundaries[i];
      const PlanarRect edge = DRCUTIL.getRect(coords[prev], coords[i]);
      const bool is_convex = is_hole ? DRCUTIL.isConcaveCorner(rotation, coords[prev], coords[i], coords[next])
                                     : DRCUTIL.isConvexCorner(rotation, coords[prev], coords[i], coords[next]);
      // Metal is on one side of the edge, so a point just outside must not be covered.
      const auto faces = [&](Orientation orient) { return boundary.orient == orient ? 1 : 0; };
      const int32_t x = (edge.get_ll_x() + edge.get_ur_x()) / 2 + faces(Orientation::kEast) - faces(Orientation::kWest);
      const int32_t y = (edge.get_ll_y() + edge.get_ur_y()) / 2 + faces(Orientation::kNorth) - faces(Orientation::kSouth);
      require(DRCUTIL.convertToPlanarRect(boundary.edge) == edge && boundary.begin_coord == coords[prev] && boundary.end_coord == coords[i]
                  && boundary.edge_length == DRCUTIL.getManhattanDistance(coords[prev], coords[i]) && boundary.isHole == is_hole
                  && boundary.isConvex == is_convex && boundary.prev_boundary_id == first_id + static_cast<int32_t>(prev)
                  && boundary.next_boundary_id == first_id + static_cast<int32_t>(next)
                  && boundary.polygon_id == layer.getPolygonId(polygon) && boundary.orient != Orientation::kNone && !gtl::contains(polygon.hole_poly, GTLPointInt(x, y)),
              "boundary differs from the polygon outline");
    }
    checked += coords.size();
  };
  check_loop(polygon.hole_poly, false);
  for (auto hole = polygon.hole_poly.begin_holes(); hole != polygon.hole_poly.end_holes(); ++hole) {
    GTLHolePolyInt loop;
    loop.set(hole->begin(), hole->end());
    check_loop(loop, true);
  }
  require(checked == layer.getBoundaries(polygon).size(), "unexpected boundary count");
}

void checkGeometryPreparation(std::vector<DRCShape>& env, std::vector<DRCShape>& result)
{
  const auto to_rect = [](const auto& shape) { return DRCUTIL.convertToGTLRectInt(shape.get_rect()); };
  const auto sorted_rects = [](const auto& rects) {
    std::vector<std::array<int32_t, 4>> keys;
    for (const auto& rect : rects) {
      keys.push_back({gtl::xl(rect), gtl::yl(rect), gtl::xh(rect), gtl::yh(rect)});
    }
    std::ranges::sort(keys);
    return keys;
  };
  RVCluster cluster;
  std::set check_types{ViolationType::kMetalShort};
  cluster.set_drc_check_type_set(&check_types);
  std::map<int32_t, GTLPolySetInt> combined, fixed, non_obs;
  GTLPolySetInt obs;
  for (auto* shapes : {&env, &result}) {
    for (auto& shape : *shapes) {
      const auto rect = to_rect(shape);
      const auto net = shape.get_net_idx();
      combined[net].insert(rect);
      if (shapes == &env) {
        cluster.get_mutable_env_shape_list().push_back(&shape);
        fixed[net].insert(rect);
      } else {
        cluster.get_drc_result_shape_list().push_back(&shape);
      }
      (shape.get_is_obs() ? obs : non_obs[net]).insert(rect);
    }
  }
  RuleValidatorTestAccess::prepare(cluster);
  const auto& layer = cluster.get_layer_data().at(0);
  std::map<int32_t, std::vector<GTLRectInt>> indexed_metal, indexed_env;
  if (layer.has_obs_shapes) {
    for (const auto& [rect, net] : layer.metal_short_metal_rtree) {
      indexed_metal[net].push_back(rect);
    }
  } else {
    for (const auto& max_rect : layer.max_rect_pool) {
      indexed_metal[layer.getNetIdxByPolygonId(max_rect.polygon_id)].push_back(max_rect.rect);
    }
  }
  for (const auto& [rect, net] : layer.env_rect_rtree) {
    indexed_env[net].push_back(rect);
  }
  for (const auto& [net_idx, net] : layer.nets) {
    std::vector<GTLHolePolyInt> expected;
    combined.at(net_idx).get(expected);
    const auto actual = layer.getPolygons(net);
    require(actual.size() == expected.size(), "polygon count differs from Boost");
    require(net.getPolyset() == combined.at(net_idx), "lazy union differs from Boost");
    GTLPolySetInt delta = combined.at(net_idx) - fixed[net_idx];
    for (size_t idx = 0; idx < expected.size(); ++idx) {
      require(std::ranges::equal(actual[idx].hole_poly, expected[idx]), "polygon sweep order or vertices differ from Boost");
      std::vector<GTLRectInt> expected_max;
      gtl::get_max_rectangles(expected_max, expected[idx]);
      std::vector<GTLRectInt> actual_max;
      bool all_env = true;
      for (const auto& max_rect : layer.getMaxRects(actual[idx])) {
        actual_max.push_back(max_rect.rect);
        GTLPolySetInt overlap = delta & max_rect.rect;
        require(max_rect.isEnv == gtl::empty(overlap), "rectangle provenance differs from Boost");
        all_env &= max_rect.isEnv;
      }
      checkBoundaries(layer, actual[idx]);
      GTLPolySetInt polygon_set;
      polygon_set += expected[idx];
      int32_t min_span = INT32_MAX;
      for (gtl::orientation_2d_enum orient : {gtl::HORIZONTAL, gtl::VERTICAL}) {
        std::vector<GTLRectInt> slices;
        gtl::get_rectangles(slices, polygon_set, orient);
        for (const auto& slice : slices) {
          min_span = std::min(min_span, orient == gtl::HORIZONTAL ? gtl::xh(slice) - gtl::xl(slice) : gtl::yh(slice) - gtl::yl(slice));
        }
      }
      require(actual[idx].min_span == 0 || actual[idx].min_span == min_span, "shortest run differs from Boost");
      require(actual[idx].isEnv == all_env, "polygon provenance differs from Boost");
      require(sorted_rects(actual_max) == sorted_rects(expected_max), "maximum rectangles differ from Boost");
    }
    std::vector<GTLRectInt> expected_metal, expected_env;
    gtl::get_max_rectangles(expected_metal, non_obs[net_idx]);
    gtl::get_max_rectangles(expected_env, fixed[net_idx]);
    require(sorted_rects(indexed_metal[net_idx]) == sorted_rects(expected_metal), "MetalShort metal index differs from Boost");
    require(sorted_rects(indexed_env[net_idx]) == sorted_rects(expected_env), "environment index differs from Boost");
  }
  std::vector<GTLRectInt> expected_obs;
  gtl::get_max_rectangles(expected_obs, obs);
  require(sorted_rects(layer.metal_short_obs_rtree) == sorted_rects(expected_obs), "OBS index differs from Boost");
}

void testGeometryPreparation()
{
  std::vector<DRCShape> env{
      makeShape(1, true, 0, 10, 10, 20, 26), makeShape(1, true, 0, 14, 14, 14, 37),
      makeShape(2, true, 0, 40, 10, 60, 20), makeShape(2, true, 0, 40, 10, 50, 30),
      makeShape(2, true, 0, 75, 15, 80, 20), makeShape(3, true, 0, 90, 10, 110, 30),
      makeShape(4, true, 0, 130, 10, 135, 20), makeShape(4, true, 0, 140, 10, 145, 20),
      makeShape(-1, true, 0, 160, 10, 170, 20)};
  env[6].set_is_obs(true);
  env[7].set_is_obs(true);
  env[8].set_is_obs(true);
  std::vector<DRCShape> result{
      makeShape(1, true, 0, 26, 10, 35, 27), makeShape(1, true, 0, 1, 18, 9, 23),
      makeShape(2, true, 0, 61, 10, 71, 17), makeShape(2, true, 0, 66, 11, 71, 21),
      makeShape(3, true, 0, 100, 20, 120, 40), makeShape(4, true, 0, 150, 10, 155, 20),
      makeShape(5, true, 0, 128, 12, 132, 18), makeShape(6, true, 0, 161, 11, 165, 19)};
  for (bool touching_obs : {false, true}) {
    if (touching_obs) {
      env.push_back(makeShape(-1, true, 0, 170, 13, 175, 25));
      env.back().set_is_obs(true);
    }
    checkGeometryPreparation(env, result);
  }

  // Dense random nets cover steps, holes, corner contacts, abutting shapes and rows wider than one mask word.
  std::mt19937 random(1);
  for (int32_t trial = 0; trial < 600; ++trial) {
    const bool is_wide = trial % 10 == 0;
    std::vector<DRCShape> random_env, random_result;
    for (int32_t i = 0; i < (is_wide ? 150 : 4 + trial % 40); ++i) {
      const int32_t x = static_cast<int32_t>(random() % (is_wide ? 900 : 90));
      const int32_t y = static_cast<int32_t>(random() % 60);
      const int32_t width = 1 + static_cast<int32_t>(random() % 30);
      const int32_t height = 1 + static_cast<int32_t>(random() % 20);
      const bool is_env = random() % 2 == 0;
      const int32_t net = static_cast<int32_t>(random() % 4);
      auto& shapes = is_env ? random_env : random_result;
      auto& shape = shapes.emplace_back(makeShape(net, true, 0, 2 * x, 2 * y, 2 * (x + width), 2 * (y + height)));
      shape.set_is_obs(is_env && trial % 3 == 0 && random() % 4 == 0);
    }
    checkGeometryPreparation(random_env, random_result);
  }

  std::vector coincident_env{makeShape(-1, true, 0, 20, 20, 30, 30)};
  coincident_env.front().set_is_obs(true);
  const std::vector coincident_result{makeShape(1, true, 0, 200, 100, 215, 110), makeShape(1, true, 0, 20, 20, 30, 30),
                                      makeShape(2, true, 0, 20, 20, 30, 30)};
  const auto coincident = DRCRV.verify(coincident_env, coincident_result, {ViolationType::kMetalShort}, {});
  require(coincident.size() == 1 && coincident.front().get_violation_net_set() == std::set<int32_t>{1, 2}
              && coincident.front().get_rect() == PlanarRect(20, 20, 30, 30),
          "coincident short did not retain the deterministic net pair");
}

void testIncrementalVerification()
{
  std::vector<DRCShape> env, initial;
  for (int32_t layer = 0; layer < 5; ++layer) {
    env.push_back(makeShape(1, true, layer, 90, 90, 130, 103));
    env.push_back(makeShape(7, true, layer, 2600, 200, 2615, 215));
    env.push_back(makeShape(-1, true, layer, 109, 108, 116, 114));
    env.back().set_is_obs(true);
    initial.push_back(makeShape(1, true, layer, 99, 98, 113, 121));
    initial.push_back(makeShape(2, true, layer, 114, 105, 138, 118));
    initial.push_back(makeShape(3, true, layer, 98, 114, 102, 142));
    initial.push_back(makeShape(2, true, layer, -3, 100, 4, 108));
    initial.push_back(makeShape(4, true, layer, 150, 100, 154, 108));
    initial.push_back(makeShape(4, true, layer, 150, 120, 154, 128));
    initial.push_back(makeShape(4, true, layer, 150, 108, 152, 120));
    if (layer < 4) {
      initial.push_back(makeShape(1, false, layer, 100, 100, 106, 106));
      initial.push_back(makeShape(2, false, layer, 104, 100, 109, 105));
      initial.push_back(makeShape(3, false, layer, 110 + layer, 106, 114 + layer, 110));
    }
  }
  env.push_back(makeShape(9, true, 0, 574, 100, 590, 116));
  initial.push_back(makeShape(8, true, 0, 550, 105, 575, 120));
  const auto same_violations = [](const auto& lhs, const auto& rhs) {
    const CmpViolation less;
    return std::ranges::equal(lhs, rhs, [&](const auto& left, const auto& right) { return !less(left, right) && !less(right, left); });
  };
  const std::vector regions{makeShape(-1, true, 1, 0, 0, 340, 240), makeShape(-1, true, 3, 0, 0, 340, 240)};
  const auto run = [&](const std::set<ViolationType>& rules) {
    ids::RVClusterCache cache;
    ids::VerificationOptions cold, warm;
    cold.max_threads = 1;
    warm.max_threads = 2;
    warm.cluster_cache = &cache;
    warm.env_cache_key = 1;
    auto scope = regions;
    bool saw_incremental = false;
    std::mt19937 random(81971);
    for (int32_t step = 0; step <= 29; ++step) {
      auto results = initial;
      auto previous = cache;
      if (step >= 1 && step <= 8) {
        const auto offset = static_cast<int32_t>(random() % 10);
        results.push_back(makeShape(1, true, 0, 100 + offset, 94, 115 + offset, 128));
      } else if (step <= 16 && step >= 9) {
        const auto offset = static_cast<int32_t>(random() % 7);
        results.push_back(makeShape(2, false, 1, 101 + offset, 100, 106 + offset, 106));
      } else if (step >= 17 && step <= 22) {
        std::erase_if(results, [&](const auto& shape) { return !shape.get_is_routing() && shape.get_layer_idx() == step % 4; });
      } else if (step == 24) {
        scope[0].set_ur_x(310);
      } else if (step == 26) {
        scope[0].set_layer_idx(0);
      } else if (step == 27) {
        scope[0].set_is_routing(false);
      } else if (step == 29) {
        scope.clear();
      }
      const auto expected = DRCRV.verify(env, results, rules, scope, &cold);
      const auto actual = DRCRV.verify(env, results, rules, scope, &warm, previous ? previous->get_shared_env_shapes() : nullptr);
      const auto name = rules.empty() ? "all rules" : GetViolationTypeName()(*rules.begin());
      require(same_violations(actual, expected), "incremental verification mismatch: " + name + ", step " + std::to_string(step));
      if (scope.empty()) {
        require(cache->get_env_bounds().get_ur_x() == 2615, "unscoped verify did not compute bounds for the shared environment");
      }
      if (previous && !scope.empty()) {
        auto& previous_clusters = previous->get_rv_cluster_list();
        auto& current_clusters = cache->get_rv_cluster_list();
        require(previous_clusters.size() == current_clusters.size(), "matching scope changed cluster dimensions");
        for (size_t idx = 0; idx < current_clusters.size(); ++idx) {
          auto& current = current_clusters[idx];
          auto& old = previous_clusters[idx];
          const bool changed_scope = step == 24 || step == 26 || step == 27;
          require((current.get_shared_env_shapes() == old.get_shared_env_shapes()) != changed_scope,
                  "environment bin reuse did not match scope compatibility");
          if (old.getCachedViolations() && current.getCachedViolations() && current.getCachedViolations() != old.getCachedViolations()) {
            saw_incremental |= RuleValidatorTestAccess::selectLayers(current, old).has_value();
          }
        }
      }
    }
    require(saw_incremental, "incremental layer selection was not exercised");
  };
  for (auto rule : DRCDM.getDatabase().get_exist_rule_set()) {
    run({rule});
  }
  run({});
}

bool testIncrementalSuite(const std::filesystem::path& temp_root)
{
  try {
    DataManager::initInst();
    std::map<std::string, std::any> config{{"-temp_directory_path", (temp_root / "drc").string()}, {"-thread_number", 2}};
    DRCDM.inputDatabase(config, makeIncrementalDatabase());
    RuleValidator::initInst();
    testGeometryPreparation();
    testIncrementalVerification();
    destroyDRC();
    return true;
  } catch (const std::exception& error) {
    std::cerr << "Incremental suite: " << error.what() << '\n';
    destroyDRC();
    return false;
  }
}

std::vector<std::string> runCase(const DRCCase& drc_case, const RunOption& option, const std::filesystem::path& temp_root)
{
  Database database = drc_case.database;
  if (option.pitch > 0) {
    for (RoutingLayer& routing_layer : database.get_routing_layer_list()) {
      routing_layer.set_pitch(option.pitch);
    }
  }
  std::vector<DRCShape> env_shape_list = drc_case.env_shape_list;
  std::vector<DRCShape> result_shape_list = drc_case.result_shape_list;
  if (option.reverse_shape_order) {
    std::reverse(env_shape_list.begin(), env_shape_list.end());
    std::reverse(result_shape_list.begin(), result_shape_list.end());
  }
  std::map<std::string, std::any> config_map;
  config_map.insert(std::make_pair("-temp_directory_path", (temp_root / "drc").string()));
  config_map.insert(std::make_pair("-thread_number", option.thread_number));

  DataManager::initInst();
  DRCDM.inputDatabase(config_map, std::move(database));
  RuleValidator::initInst();
  std::vector<Violation> violation_list
      = DRCRV.verify(std::move(env_shape_list), std::move(result_shape_list), drc_case.check_type_set, std::vector<DRCShape>{});
  destroyDRC();
  return formatViolationList(drc_case, violation_list);
}

// Both lists are sorted; reports the multiset difference in both directions.
bool compareLineList(const std::vector<std::string>& expected_list, const std::vector<std::string>& actual_list, const std::string& label,
                     std::vector<std::string>& failure_list)
{
  std::vector<std::string> missing_list;
  std::vector<std::string> unexpected_list;
  std::set_difference(expected_list.begin(), expected_list.end(), actual_list.begin(), actual_list.end(), std::back_inserter(missing_list));
  std::set_difference(actual_list.begin(), actual_list.end(), expected_list.begin(), expected_list.end(), std::back_inserter(unexpected_list));
  if (missing_list.empty() && unexpected_list.empty()) {
    return true;
  }
  failure_list.push_back("[" + label + "]");
  for (const std::string& line : missing_list) {
    failure_list.push_back("  missing:    " + line);
  }
  for (const std::string& line : unexpected_list) {
    failure_list.push_back("  unexpected: " + line);
  }
  return false;
}

bool checkCase(const std::string& case_path, bool print_only, const std::filesystem::path& temp_root)
{
  std::vector<std::string> failure_list;
  int32_t run_num = 0;
  try {
    DRCCase drc_case = parseDRCCase(case_path);
    std::vector<std::string> baseline_list = runCase(drc_case, {"baseline"}, temp_root);
    run_num++;
    if (print_only) {
      std::cout << "# " << case_path << ": observed violations; derive expectations from the rule, not from this output" << std::endl;
      for (const std::string& line : baseline_list) {
        std::cout << "expect " << line << std::endl;
      }
      if (baseline_list.empty()) {
        std::cout << "expect none" << std::endl;
      }
      return true;
    }
    compareLineList(drc_case.expected_violation_list, baseline_list, "expectation", failure_list);
    // The oracles below need no expectation: they compare two runs that must agree by construction.
    std::vector<RunOption> option_list = {{"thread_number=4", 4}, {"reversed shape order", 1, -1, true}};
    for (int32_t pitch : drc_case.vary_pitch_list) {
      option_list.push_back({"pitch=" + std::to_string(pitch), 1, pitch});
    }
    for (const RunOption& option : option_list) {
      compareLineList(baseline_list, runCase(drc_case, option, temp_root), "baseline vs " + option.label, failure_list);
      run_num++;
    }
  } catch (const std::exception& exception) {
    destroyDRC();
    failure_list.push_back(std::string("error: ") + exception.what());
  }
  if (failure_list.empty()) {
    std::cout << "PASS " << case_path << " (" << run_num << " runs)" << std::endl;
    return true;
  }
  std::cout << "FAIL " << case_path << std::endl;
  for (const std::string& failure : failure_list) {
    std::cout << failure << std::endl;
  }
  return false;
}

}  // namespace

int main(int argc, char** argv)
{
  // turn DRCLOG.error() into exceptions so one bad case does not hide the others
  setenv("ECC_LOGGER_THROW_ON_ERROR", "1", 1);

  bool print_only = false;
  bool incremental = false;
  std::vector<std::string> case_path_list;
  for (int i = 1; i < argc; i++) {
    std::string arg = argv[i];
    if (arg == "--print") {
      print_only = true;
    } else if (arg == "--incremental") {
      incremental = true;
    } else {
      case_path_list.push_back(arg);
    }
  }
  if (case_path_list.empty() && !incremental) {
    std::cerr << "usage: " << argv[0] << " [--print] <case.drc>... | --incremental" << std::endl;
    return 2;
  }

  std::string temp_template = (std::filesystem::temp_directory_path() / "idrc_case_XXXXXX").string();
  if (mkdtemp(temp_template.data()) == nullptr) {
    std::cerr << "can not create a temporary directory" << std::endl;
    return 2;
  }
  std::filesystem::path temp_root(temp_template);

  idrc::Logger::initInst();
  DRCLOG.setQuiet(true);
  int32_t failed_num = incremental && !testIncrementalSuite(temp_root) ? 1 : 0;
  for (const std::string& case_path : case_path_list) {
    if (!checkCase(case_path, print_only, temp_root)) {
      failed_num++;
    }
  }
  idrc::Logger::destroyInst();
  std::filesystem::remove_all(temp_root);
  return failed_num == 0 ? 0 : 1;
}

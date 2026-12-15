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
#include "SpacingOptimizer.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <iostream>
#include <iterator>
#include <stdexcept>
#include <string_view>
#include <tuple>

#include <omp.h>

#include "DataManager.hpp"
#include "RTInterface.hpp"
#include "idm.h"
#include "../../../../database/interaction/RT_DRC/RuleRegionFilter.hpp"

namespace {

using namespace irt;
using Wire = Segment<LayerCoord>;
using Routes = std::map<int32_t, std::vector<Wire>>;
using Obstacles = std::map<int32_t, std::vector<SpacingStaticObstacle>>;
namespace fs = std::filesystem;

void require(bool condition, const std::string& message)
{
  if (!condition) {
    throw std::runtime_error(message);
  }
}

void testRuleRegionFilterGridEquivalence()
{
  constexpr int32_t routing_layers[]{0, 1, 2, 65};
  constexpr int32_t cut_layers[][3]{{0, 1, 65}, {1, 65, -3}, {65, -3, 0}};
  constexpr int32_t global_cut_layers[]{28};
  constexpr int32_t query_layers[]{-4, -3, -2, -1, 0, 1, 2, 3, 28, 29, 30, 31, 32, 63, 64, 65, 66, 67};
  const auto overlaps = [](const PlanarRect& a, const PlanarRect& b) { return Utility::isClosedOverlap(a, b); };

  const auto check_grid = [&](bool collapse_x, bool collapse_y) {
    ids::RuleRegionFilter<PlanarRect> linear_filter(325);
    ids::RuleRegionFilter<PlanarRect> indexed_filter(325);
    const auto rect_at = [&](int32_t ll_x, int32_t ll_y, int32_t ur_x, int32_t ur_y) {
      return PlanarRect(collapse_x ? -75 : ll_x, collapse_y ? -50 : ll_y, collapse_x ? -75 : ur_x, collapse_y ? -50 : ur_y);
    };
    const auto add_region = [&](const PlanarRect& rect, int32_t layer, std::span<const int32_t> cuts) {
      linear_filter.add(rect, layer, cuts);
      indexed_filter.add(rect, layer, cuts);
    };
    std::vector<PlanarRect> queries;
    for (int32_t row = 0; row < 18; ++row) {
      for (int32_t col = 0; col < 18; ++col) {
        const int32_t x = -900 + 100 * col;
        const int32_t y = -900 + 100 * row;
        const int32_t right = x + (col % 3 == 0 ? 0 : 24);
        const int32_t top = y + (row % 3 == 0 ? 0 : 20);
        add_region(rect_at(x, y, right, top), routing_layers[(row + col) % 4], cut_layers[(row + col) % 3]);
        queries.push_back(rect_at(x, y, right, top));
        queries.push_back(rect_at(x - 8, y - 8, x, y));
        queries.push_back(rect_at(right, top, right + 8, top + 8));
        queries.push_back(rect_at(right + 1, top + 1, right + 8, top + 8));
        queries.push_back(rect_at(x + 48, y - 10, x + 82, y + 60));
      }
    }
    add_region(rect_at(-900, -900, 900, 900), 30, global_cut_layers);
    queries.push_back(rect_at(-1000, -1000, 1000, 1000));
    queries.push_back(rect_at(900, 900, 1000, 1000));
    const auto bounds = linear_filter.bounds();
    queries.emplace_back(bounds.get_ur_x() + 1, bounds.get_ll_y(), bounds.get_ur_x() + 10, bounds.get_ur_y());
    queries.emplace_back(bounds.get_ll_x(), bounds.get_ll_y() - 10, bounds.get_ur_x(), bounds.get_ll_y() - 1);

    indexed_filter.buildIndex();
    size_t mismatches = 0;
#pragma omp parallel for reduction(+ : mismatches)
    for (size_t i = 0; i < queries.size(); ++i) {
      for (bool routing : {false, true}) {
        for (int32_t layer : query_layers) {
          mismatches += indexed_filter.matches(queries[i], routing, layer, overlaps) != linear_filter.matches(queries[i], routing, layer, overlaps);
        }
      }
    }
    require(mismatches == 0, "Indexed region queries must match the linear scan for every rectangle and layer");
    const auto corner = rect_at(900, 900, 900, 900);
    require(indexed_filter.matches(corner, true, 31, overlaps) && indexed_filter.matches(corner, false, 28, overlaps),
            "The global region must match its routing and cut layers at the closed boundary");
    const auto high_layer = rect_at(-600, -900, -600, -900);
    require(indexed_filter.matches(high_layer, true, 66, overlaps) && indexed_filter.matches(high_layer, false, 65, overlaps),
            "The grid must retain routing and cut matches above the layer mask range");
    const auto negative_layer = rect_at(-800, -900, -800, -900);
    require(indexed_filter.matches(negative_layer, false, -3, overlaps) && indexed_filter.matches(rect_at(-900, -900, -900, -900), true, -1, overlaps),
            "The grid must retain routing and cut matches below the layer mask range");

    const auto extra = rect_at(950, 950, 950, 950);
    add_region(extra, 40, {});
    require(indexed_filter.matches(extra, true, 40, overlaps), "Adding a region must invalidate the previously built grid");
    indexed_filter.buildIndex();
    require(indexed_filter.matches(extra, true, 40, overlaps), "Rebuilding the grid must index the added region");
  };

  check_grid(false, false);
  check_grid(true, false);
  check_grid(false, true);
}

bool sameStats(const SpacingOptimizerStats& a, const SpacingOptimizerStats& b)
{
  return a.wire_length_before_dbu == b.wire_length_before_dbu && a.wire_length_after_dbu == b.wire_length_after_dbu && a.via_count_before == b.via_count_before
         && a.via_count_after == b.via_count_after && a.prl_1p_before_dbu == b.prl_1p_before_dbu && a.prl_1p_after_dbu == b.prl_1p_after_dbu
         && a.prl_1p5_after_dbu == b.prl_1p5_after_dbu && a.prl_1p_long10_before_dbu == b.prl_1p_long10_before_dbu
         && a.prl_1p_long10_after_dbu == b.prl_1p_long10_after_dbu && a.prl_1p_long20_before_dbu == b.prl_1p_long20_before_dbu
         && a.prl_1p_long20_after_dbu == b.prl_1p_long20_after_dbu && a.shifted_trunks == b.shifted_trunks && a.shifted_subintervals == b.shifted_subintervals
         && a.half_pitch_shifts == b.half_pitch_shifts && a.full_pitch_shifts == b.full_pitch_shifts && a.double_pitch_shifts == b.double_pitch_shifts
         && a.jogs_added == b.jogs_added && a.modified_nets == b.modified_nets && a.drc_rollback_nets == b.drc_rollback_nets && a.drc_before == b.drc_before
         && a.drc_after == b.drc_after && a.prl_after_exact == b.prl_after_exact;
}

Wire horizontal(int32_t lo, int32_t hi, int32_t track, int32_t layer = 0)
{
  return {{lo, track, layer}, {hi, track, layer}};
}

SpacingLayerRule rule(bool horizontal = true, int32_t grid = 5, int32_t layer = 0)
{
  return {layer, horizontal, 200, 90, 90, 90, 90, grid, horizontal ? PlanarRect(-1000, -1000, 50000, 5000) : PlanarRect(-1000, -1000, 5000, 50000), {}};
}

SpacingOptimizerStats optimize(Routes& routes, const std::set<int32_t>& frozen = {}, const Obstacles& obstacles = {}, const SpacingOptimizerConfig& config = {})
{
  return SpacingOptimizer::optimizeDetailedRoutes({rule()}, obstacles, frozen, routes, config);
}

bool sameWire(const Wire& a, const Wire& b)
{
  return a.get_first() == b.get_first() && a.get_second() == b.get_second() && a.get_via_master_idx() == b.get_via_master_idx();
}

bool sameRoutes(const Routes& a, const Routes& b)
{
  return std::ranges::equal(a, b,
                            [](const auto& lhs, const auto& rhs) { return lhs.first == rhs.first && std::ranges::equal(lhs.second, rhs.second, sameWire); });
}

bool hasBelly(const Routes& routes, int32_t net, int32_t y, int32_t lo, int32_t hi)
{
  return std::ranges::any_of(routes.at(net), [&](const Wire& wire) { return sameWire(wire, horizontal(lo, hi, y)); });
}

void testViaAndPinKeepoutFrozen()
{
  const Wire via{{4200, 200, 0}, {4200, 200, 1}, ViaMasterIdx(0, 3)};
  Routes routes{{1, {horizontal(0, 16000, 0)}}, {2, {horizontal(0, 4200, 200), horizontal(4200, 16000, 200), via, horizontal(4200, 6200, 200, 1)}}};
  const Obstacles obstacles{{0, {{2, PlanarRect(8800, 130, 9200, 270), 90}}}};
  const auto stats = SpacingOptimizer::optimizeDetailedRoutes({rule(), rule(true, 5, 1)}, obstacles, {1}, routes);
  require(stats.via_count_before == 1 && stats.via_count_after == 1 && stats.shifted_subintervals == 3, "Expected three spans separated by two anchors");
  require(std::ranges::count_if(routes.at(2), [&](const auto& wire) { return sameWire(wire, via); }) == 1, "Via coordinates and master must survive");

  const auto key = [](const LayerCoord& point) { return std::tuple{point.get_x(), point.get_y(), point.get_layer_idx()}; };
  using Point = decltype(key(via.get_first()));
  std::map<Point, std::vector<Point>> graph;
  for (const auto& wire : routes.at(2)) {
    const auto& a = wire.get_first();
    const auto& b = wire.get_second();
    graph[key(a)].push_back(key(b));
    graph[key(b)].push_back(key(a));
    if (a.get_layer_idx() == 0 && b.get_layer_idx() == 0 && a.get_y() != b.get_y()) {
      require(std::abs(a.get_x() - 4200) >= 600, "Jog too close to via");
      require(a.get_x() <= 8200 || a.get_x() >= 9800, "Jog too close to pin");
    }
  }
  std::set<Point> reached;
  std::vector<Point> pending{key(via.get_first())};
  while (!pending.empty()) {
    const Point point = pending.back();
    pending.pop_back();
    if (reached.insert(point).second) {
      const auto& neighbors = graph.at(point);
      pending.insert(pending.end(), neighbors.begin(), neighbors.end());
    }
  }
  require(reached.size() == graph.size(), "All wire endpoints must still be connected");

  Routes around_via{{1, {horizontal(0, 16000, 0)}}, {2, {horizontal(0, 16000, 200)}}, {3, {Wire{{8000, 400, 0}, {8000, 400, 1}}}}};
  SpacingOptimizerConfig full_pitch_only;
  full_pitch_only.enable_half_track = false;
  full_pitch_only.enable_double_track = false;
  const auto around_stats = optimize(around_via, {1, 3}, {}, full_pitch_only);
  require(around_stats.shifted_subintervals == 2 && around_stats.via_count_after == 1, "Another net's via must split the target span");
}

void testRippleAndViaAnchorBaseline()
{
  const Wire via{{18500, 200, 0}, {18500, 200, 1}};
  const Wire off_track_via{{22500, 245, 0}, {22500, 245, 1}};
  const Routes original{{1, {horizontal(0, 10000, 400)}},   {2, {horizontal(0, 10000, 600)}},
                        {3, {horizontal(0, 10000, 200)}},   {4, {horizontal(0, 10000, 800)}},
                        {5, {horizontal(14000, 30000, 0)}}, {6, {horizontal(30000, 18500, 200), via, horizontal(14000, 18500, 200), off_track_via, via}}};

  const auto path = [](std::initializer_list<LayerCoord> points) {
    std::vector<Wire> wires;
    for (auto it = points.begin(); std::next(it) != points.end(); ++it) {
      wires.emplace_back(*it, *std::next(it));
    }
    return wires;
  };
  auto expected = original;
  expected[3] = path({{0, 200, 0}, {600, 200, 0}, {600, 0, 0}, {9400, 0, 0}, {9400, 200, 0}, {10000, 200, 0}});
  expected[4] = path({{0, 800, 0}, {600, 800, 0}, {600, 1000, 0}, {9400, 1000, 0}, {9400, 800, 0}, {10000, 800, 0}});
  expected[6] = path({{14000, 200, 0},
                      {14600, 200, 0},
                      {14600, 400, 0},
                      {17900, 400, 0},
                      {17900, 200, 0},
                      {18500, 200, 0},
                      {19100, 200, 0},
                      {19100, 400, 0},
                      {21900, 400, 0},
                      {21900, 200, 0},
                      {23100, 200, 0},
                      {23100, 400, 0},
                      {29400, 400, 0},
                      {29400, 200, 0},
                      {30000, 200, 0}});
  expected[6].insert(expected[6].end(), {via, off_track_via, via});

  auto layer = rule();
  layer.die_rect = PlanarRect(-1000, -200, 50000, 1200);
  const auto requirePrl = [](const SpacingOptimizerStats& stats, int64_t one_pitch, int64_t one_and_half, int64_t long_prl) {
    require(stats.prl_1p_before_dbu == 46000 && stats.prl_1p_long10_before_dbu == 46000 && stats.prl_1p_long20_before_dbu == 46000
                && stats.prl_1p_after_dbu == one_pitch && stats.prl_1p5_after_dbu == one_and_half && stats.prl_1p_long10_after_dbu == long_prl
                && stats.prl_1p_long20_after_dbu == long_prl,
            "Every PRL counter must match the original incremental index");
  };
  SpacingOptimizerConfig one_pass;
  one_pass.max_passes = 1;
  auto first = original;
  const auto first_stats = SpacingOptimizer::optimizeDetailedRoutes({layer}, {}, {5}, first, one_pass);
  require(sameRoutes(first, expected), "First-pass routes must match the original index around both via anchors");
  requirePrl(first_stats, 16000, 16000, 10000);

  expected[1] = path({{0, 400, 0}, {780, 400, 0}, {780, 300, 0}, {9220, 300, 0}, {9220, 400, 0}, {10000, 400, 0}});
  auto second = original;
  const auto second_stats = SpacingOptimizer::optimizeDetailedRoutes({layer}, {}, {5}, second);
  require(sameRoutes(second, expected), "Ripple pass must preserve the exact order and geometry of the expected edits");
  requirePrl(second_stats, 7560, 24440, 0);

  auto rolled_back = original;
  int checks = 0;
  const SpacingDRCCheckFn check = [&](const Routes& staged, const std::set<int32_t>& modified) -> std::vector<std::set<int32_t>> {
    if (++checks == 1) {
      require(modified == std::set<int32_t>{1, 3, 4, 6} && sameRoutes(staged, expected), "Verification must see all exact ripple edits");
      return {{6}};
    }
    require(modified == std::set<int32_t>{1, 3, 4}, "Only the via-anchored net should be rolled back");
    return {};
  };
  const auto rollback_stats = SpacingOptimizer::optimizeDetailedRoutes({layer}, {}, {5}, rolled_back, {}, check);
  expected[6] = original.at(6);
  require(checks == 2 && rollback_stats.drc_rollback_nets == 1 && sameRoutes(rolled_back, expected),
          "Rollback must restore the anchored net's original wire and via order");
  requirePrl(rollback_stats, 19960, 36840, 16000);
}

void testDRCCallbackAtomicRollback()
{
  Routes routes{{1, {horizontal(0, 10000, 0)}}, {2, {horizontal(0, 10000, 200)}}, {3, {horizontal(20000, 30000, 0)}}, {4, {horizontal(20000, 30000, 200)}}};
  const auto original = routes;
  int calls = 0;
  const SpacingDRCCheckFn check = [&](const Routes& staged, const std::set<int32_t>& modified) -> std::vector<std::set<int32_t>> {
    ++calls;
    if (calls == 1) {
      require(modified == std::set<int32_t>{2, 4}, "Both routes must be staged before verification");
      return {{1, 2}};
    }
    require(modified == std::set<int32_t>{4} && std::ranges::equal(staged.at(2), original.at(2), sameWire), "Only the violating net must be reverted");
    return {};
  };
  const auto stats = SpacingOptimizer::optimizeDetailedRoutes({rule()}, {}, {1, 3}, routes, {}, check);
  require(calls == 2 && stats.modified_nets == 1 && stats.drc_rollback_nets == 1 && stats.jogs_added == 2 && stats.drc_after == 0,
          "Counters should reflect only the verified edit");
  require(std::ranges::equal(routes.at(2), original.at(2), sameWire) && hasBelly(routes, 4, 400, 20600, 29400),
          "The clean net must retain its jog while the violating net is restored");
}

void testDRCCallbackIndirectRollback()
{
  Routes original;
  std::set<int32_t> frozen;
  for (int32_t net = 1; net <= 9; net += 2) {
    const int32_t lo = (net / 2) * 10000;
    frozen.insert(net);
    original.emplace(net, std::vector{horizontal(lo, lo + 8000, 0)});
    original.emplace(net + 1, std::vector{horizontal(lo, lo + 8000, 200)});
  }

  const std::set<int32_t> initially_modified{2, 4, 6, 8, 10};
  for (const int unresolved_pass : {0, 2, 4}) {
    auto routes = original;
    auto expected_modified = initially_modified;
    int calls = 0;
    const SpacingDRCCheckFn check = [&](const Routes& staged, const std::set<int32_t>& modified) -> std::vector<std::set<int32_t>> {
      ++calls;
      require(modified == expected_modified, "Each verification must receive only the remaining edits");
      for (int32_t net : initially_modified) {
        require(std::ranges::equal(staged.at(net), original.at(net), sameWire) == !modified.contains(net),
                "Only nets selected for rollback should have their original geometry restored");
      }
      if (calls == 2) {
        if (unresolved_pass == 0) {
          return {};
        }
        if (unresolved_pass == 2) {
          return {{1, 3}};  // The persistent violation cannot select any remaining edit.
        }
      }
      const int32_t nearby = *expected_modified.begin();
      expected_modified.erase(nearby);
      return {{nearby}};
    };
    const auto stats = SpacingOptimizer::optimizeDetailedRoutes({rule()}, {}, frozen, routes, SpacingOptimizerConfig{.max_drc_rollback_iterations = 4}, check);
    if (unresolved_pass == 0) {
      require(calls == 2 && stats.drc_rollback_nets == 1 && stats.modified_nets == 4, "A clean second check must preserve the other four edits");
      require(std::ranges::equal(routes.at(2), original.at(2), sameWire), "The nearby edit must be restored");
      for (int32_t net : expected_modified) {
        const int32_t lo = ((net - 1) / 2) * 10000;
        require(hasBelly(routes, net, 400, lo + 600, lo + 7400), "Each clean edit must keep its jogs");
      }
    } else {
      require(calls == unresolved_pass && stats.drc_rollback_nets == 5 && stats.modified_nets == 0 && sameRoutes(routes, original),
              "A persistent violation must restore the baseline when rollback stalls or exhausts four checks");
    }
  }
}

void testDeterminism()
{
  auto rules = std::vector{rule(), rule(true, 5, 1)};
  constexpr int32_t pairs = 512;
  for (auto& layer : rules) {
    layer.die_rect.set_ur_x(pairs * 10000);
  }
  Routes original;
  std::set<int32_t> frozen;
  for (int32_t i = 0; i < pairs; ++i) {
    const int32_t lo = i * 10000;
    const int32_t net = 2 * i + 1;
    frozen.insert(net);
    for (const auto& layer : rules) {
      original[net].push_back(horizontal(lo, lo + 8000, 0, layer.layer_idx));
      original[net + 1].push_back(horizontal(lo, lo + 8000, 200, layer.layer_idx));
    }
  }

  struct RestoreOpenMP
  {
    int threads = omp_get_max_threads();
    int dynamic = omp_get_dynamic();
    ~RestoreOpenMP()
    {
      omp_set_num_threads(threads);
      omp_set_dynamic(dynamic);
    }
  } restore_openmp;
  omp_set_dynamic(0);

  for (bool rollback : {false, true}) {
    auto single = original;
    auto multi = original;
    const auto run = [&](Routes& routes, int threads) {
      omp_set_num_threads(threads);
      int calls = 0;
      const SpacingDRCCheckFn check = [&](const Routes&, const std::set<int32_t>& modified) -> std::vector<std::set<int32_t>> {
        ++calls;
        if (rollback && calls == 1) {
          require(modified.contains(2), "The first check must see the edited net");
          return {{2}};
        }
        require(!rollback || !modified.contains(2), "The next check must see the rollback");
        return {};
      };
      const auto stats = SpacingOptimizer::optimizeDetailedRoutes(rules, {}, frozen, routes, {}, check);
      require(calls == (rollback ? 2 : 1), "Expected to verify each staged result");
      return stats;
    };
    const auto single_stats = run(single, 1);
    const auto multi_stats = run(multi, 4);
    require(sameRoutes(single, multi) && sameStats(single_stats, multi_stats), "One and four threads must produce identical ordered routes and statistics");
    require(single_stats.modified_nets == pairs - rollback && single_stats.drc_rollback_nets == rollback,
            "The fixture must retain clean edits and exercise the requested rollback");
    require(single_stats.prl_1p_before_dbu == int64_t{pairs} * 2 * 8000
                && single_stats.prl_1p_after_dbu == int64_t{pairs - rollback} * 2 * 1200 + int64_t{rollback} * 2 * 8000,
            "PRL must count live stubs and include original wire overlap after rollback");
  }
}

class FixtureDirectory
{
 public:
  FixtureDirectory()
  {
    auto pattern = (fs::temp_directory_path() / "irt-wave-d-XXXXXX").string();
    require(mkdtemp(pattern.data()) != nullptr, "Cannot create a fixture directory");
    path = pattern;
  }

  ~FixtureDirectory()
  {
    std::error_code error;
    fs::remove_all(path, error);
  }

  fs::path path;
};

void testStageCheckpoints()
{
  using Stage = RTInterface::CheckpointStage;
  FixtureDirectory temp;
  Database source;
  Config config;
  config.bottom_routing_layer_idx = 1;
  config.top_routing_layer_idx = 4;
  const auto init_design = [](Database& db) {
    db.get_die().set_real_rect(PlanarRect(10, 20, 500000, 500001));
    db.get_net_list().resize(2);
    for (size_t i = 0; i < db.get_net_list().size(); ++i) {
      auto& net = db.get_net_list()[i];
      net.set_net_idx(i);
      net.get_pin_list().resize(i + 1);
      for (size_t j = 0; j < net.get_pin_list().size(); ++j) {
        net.get_pin_list()[j].set_pin_idx(j);
      }
    }
  };
  init_design(source);
  auto& net = source.get_net_list()[1];
  net.get_bounding_box().set_real_rect(PlanarRect(-6, 21, 98, 151));
  net.get_bounding_box().set_grid_rect(PlanarRect(-1, 0, 5, 8));
  auto& pin = net.get_pin_list()[1];
  AccessPoint ap(1, LayerCoord(-6, 21, 3));
  ap.set_grid_coord(PlanarCoord(5, -2));
  ap.set_init_cost(std::bit_cast<double>(UINT64_C(0x7ff8000000001234)));
  ap.get_candidate_via_list() = {{3, 7}, {2, 1}, {-1, 4}};
  pin.set_access_point(ap);
  auto alternative = ap;
  alternative.set_grid_coord(PlanarCoord(8, 9));
  alternative.set_real_coord(PlanarCoord(51, 52));
  alternative.set_layer_idx(2);
  alternative.set_init_cost(-0.0);
  alternative.get_candidate_via_list() = {{2, 13}};
  pin.get_candidate_access_point_list() = {ap, alternative};
  pin.set_early_candidate_access_point_count(1);

  source.get_net_steiner_length_map().emplace(0, -0.0);
  source.get_net_steiner_length_map().emplace(1, std::bit_cast<double>(UINT64_C(0x3fe5555555555555)));
  const Wire via(LayerCoord(-55, 99, 4), LayerCoord(-55, 99, 2), ViaMasterIdx(2, 5));
  const Wire wire(LayerCoord(180, 32, 2), LayerCoord(-20, 32, 2), ViaMasterIdx(-1, 4));
  source.get_net_global_result_map() = {{0, {}}, {1, {via, wire}}};
  EXTLayerRect patch;
  patch.set_real_rect(PlanarRect(9, 17, 33, 41));
  patch.set_grid_rect(PlanarRect(1, 2, 3, 4));
  patch.set_layer_idx(4);
  Violation violation;
  violation.set_violation_type(ViolationType::kMetalShort);
  violation.set_is_routing(true);
  violation.set_violation_shape(patch);
  violation.set_origin_layer(2, false);
  violation.set_required_size(13);
  violation.get_violation_net_set() = {0, 1};
  source.get_violation_rtree().insert({RTUTIL.convertToBGRectInt(patch.get_real_rect()), violation});

  const auto check_ap = [](const AccessPoint& actual, const AccessPoint& expected) {
    return actual.get_pin_idx() == expected.get_pin_idx() && actual.get_layer_idx() == expected.get_layer_idx()
           && actual.get_real_coord() == expected.get_real_coord() && actual.get_grid_coord() == expected.get_grid_coord()
           && std::bit_cast<uint64_t>(actual.get_init_cost()) == std::bit_cast<uint64_t>(expected.get_init_cost())
           && actual.get_candidate_via_list() == expected.get_candidate_via_list();
  };
  const auto bytes = [](const fs::path& file) {
    std::ifstream input(file, std::ios::binary);
    require(input.is_open(), "Missing checkpoint file " + file.string());
    return std::string(std::istreambuf_iterator<char>(input), {});
  };

  Database restored;
  init_design(restored);
  for (const auto& [stage, name] : {std::pair{Stage::kPA, "pa.ckpt"}, {Stage::kGR, "gr.ckpt"}, {Stage::kTA, "ta.ckpt"}, {Stage::kDR, "dr.ckpt"}}) {
    const int32_t n = static_cast<int32_t>(stage);
    if (stage != Stage::kGR) {
      source.get_net_detailed_result_map() = {{0, {}}, {1, {horizontal(1, n * 100, 2), via, wire}}};
      patch.set_grid_ur(n + 5, n + 6);
      source.get_net_detailed_patch_map() = {{0, {}}, {1, {patch}}};
    }
    source.get_summary().iter_pa_summary_map[1].total_wire_length = -0.0;
    source.get_summary().ta_summary.total_wire_length = 9.25;
    source.get_summary().iter_dr_summary_map[3].total_wire_length = 10.125;
    RTI.saveStageCheckpoint(temp.path, stage, source, config);
    require(!fs::exists(temp.path / (std::string(name) + ".tmp")), "Temporary checkpoint remained after rename");
    RTI.loadStageCheckpoint(temp.path, stage, restored, config);

    if (stage == Stage::kPA) {
      auto& restored_net = restored.get_net_list()[1];
      auto& restored_pin = restored_net.get_pin_list()[1];
      require(restored_net.get_bounding_box() == net.get_bounding_box(), "Checkpoint changed a bounding box");
      require(check_ap(restored_pin.get_access_point(), ap) && restored_pin.get_early_candidate_access_point_count() == 1,
              "Checkpoint changed the primary access point or early count");
      const auto& candidates = restored_pin.get_candidate_access_point_list();
      require(candidates.size() == 2 && check_ap(candidates[0], ap) && check_ap(candidates[1], alternative), "Checkpoint changed the alternate access points");
      for (const auto& [idx, length] : source.get_net_steiner_length_map()) {
        require(std::bit_cast<uint64_t>(restored.get_net_steiner_length_map().at(idx)) == std::bit_cast<uint64_t>(length),
                "Checkpoint changed Steiner length bits");
      }
    }
    if (stage == Stage::kGR) {
      require(sameRoutes(restored.get_net_global_result_map(), source.get_net_global_result_map()), "Checkpoint changed global results");
    } else {
      require(sameRoutes(restored.get_net_detailed_result_map(), source.get_net_detailed_result_map()), "Checkpoint changed detailed results");
      const auto& patches = restored.get_net_detailed_patch_map();
      require(patches.size() == 2 && patches.at(0).empty() && patches.at(1).size() == 1 && patches.at(1)[0] == patch
                  && patches.at(1)[0].get_layer_idx() == patch.get_layer_idx(),
              "Checkpoint changed detailed patches");
      const auto& tree = restored.get_violation_rtree();
      require(tree.size() == 1 && tree.begin()->second == violation && tree.begin()->second.get_origin_layer_idx() == 2
                  && !tree.begin()->second.get_origin_is_routing(),
              "Checkpoint changed violation geometry or metadata");
    }
    RTI.saveStageCheckpoint(temp.path / "roundtrip", stage, restored, config);
    require(bytes(temp.path / name) == bytes(temp.path / "roundtrip" / name), "Checkpoint did not round trip byte for byte");
  }

  const auto reject = [&](Stage stage, const Config& other) {
    try {
      RTI.loadStageCheckpoint(temp.path, stage, restored, other);
    } catch (const std::runtime_error&) {
      return;
    }
    throw std::runtime_error("Checkpoint accepted a mismatched header");
  };
  Config wrong = config;
  ++wrong.top_routing_layer_idx;
  reject(Stage::kPA, wrong);
  restored.get_die().set_real_ur(1, 2);
  reject(Stage::kGR, config);
  init_design(restored);
  fs::copy_file(temp.path / "ta.ckpt", temp.path / "dr.ckpt", fs::copy_options::overwrite_existing);
  reject(Stage::kDR, config);
}

void testMegaScaleStrips()
{
  const int threads = omp_get_max_threads();
  const int dynamic = omp_get_dynamic();
  struct Restore
  {
    int threads;
    int dynamic;
    ~Restore()
    {
      omp_set_num_threads(threads);
      omp_set_dynamic(dynamic);
    }
  } restore{threads, dynamic};
  omp_set_dynamic(0);
  omp_set_num_threads(4);

  auto layer = rule();
  layer.die_rect = PlanarRect(0, 0, 20000, 80000);
  Routes routes;
  std::set<int32_t> frozen;
  // Adjacent strips share live geometry across colors even when both contain movable nets.
  for (int32_t strip = 1; strip < 8; ++strip) {
    const int32_t id = 2 * strip;
    routes[id] = {horizontal(1000, 17000, 10000 * strip - 100)};
    routes[id + 1] = {horizontal(1000, 17000, 10000 * strip + 100)};
  }
  for (int32_t net = routes.rbegin()->first + 1; routes.size() <= Database::kMegaScaleNetThreshold; ++net) {
    routes.emplace_hint(routes.end(), net, std::vector<Wire>{});
  }

  const auto original = routes;
  const auto stats = SpacingOptimizer::optimizeDetailedRoutes({layer}, {}, frozen, routes);
  require(stats.modified_nets >= 7 && stats.prl_1p_after_dbu < stats.prl_1p_before_dbu, "Two-color optimization must shift the parallel wires");
  std::vector<std::pair<int32_t, PlanarRect>> metal;
  for (const auto& [net, wires] : routes) {
    if (wires.empty()) {
      continue;
    }
    require(wires.front().get_first() == original.at(net).front().get_first() && wires.back().get_second() == original.at(net).back().get_second(),
            "Strip optimization moved a trunk terminal");
    for (size_t i = 0; i < wires.size(); ++i) {
      const auto& a = wires[i].get_first();
      const auto& b = wires[i].get_second();
      require((i == 0 || wires[i - 1].get_second() == a) && (a.get_x() == b.get_x() || a.get_y() == b.get_y()),
              "Strip optimization broke route continuity or Manhattan geometry");
      for (const auto& p : {a, b}) {
        require(p.get_x() % layer.manufacture_grid == 0 && p.get_y() % layer.manufacture_grid == 0
                    && std::abs(p.get_y() - original.at(net).front().get_first().get_y()) <= 2 * layer.pitch,
                "Strip optimization exceeded grid or displacement limits");
      }
      const auto rect = RTUTIL.getEnlargedRect(a, b, layer.min_width / 2);
      require(RTUTIL.isInside(layer.die_rect, rect), "Strip optimization moved metal outside the die");
      for (const auto& [other, bounds] : metal) {
        require(net == other || !RTUTIL.isOpenOverlap(RTUTIL.getEnlargedRect(rect, layer.min_prl_spacing), bounds),
                "Two-color shift introduced overlap or a spacing violation");
      }
      metal.emplace_back(net, rect);
    }
  }
  auto repeated = original;
  const auto repeated_stats = SpacingOptimizer::optimizeDetailedRoutes({layer}, {}, frozen, repeated);
  require(sameRoutes(routes, repeated) && sameStats(stats, repeated_stats), "Parallel strips must be deterministic");
}

void writeRoutingFixture(const fs::path& lef, const fs::path& def)
{
  std::ofstream(lef) << R"(VERSION 5.8 ;
DIVIDERCHAR "/" ;
BUSBITCHARS "[]" ;
UNITS
  DATABASE MICRONS 1000 ;
END UNITS
MANUFACTURINGGRID 0.001 ;
LAYER M1
  TYPE ROUTING ;
  DIRECTION HORIZONTAL ;
  PITCH 2 ;
  OFFSET 0 ;
  WIDTH 1 ;
  SPACING 1 ;
END M1
LAYER V1
  TYPE CUT ;
  SPACING 0.1 ;
END V1
LAYER M2
  TYPE ROUTING ;
  DIRECTION VERTICAL ;
  PITCH 2 ;
  OFFSET 0 ;
  WIDTH 1 ;
  SPACING 1 ;
END M2
VIA V12 DEFAULT
  LAYER M1 ;
    RECT -0.5 -0.5 0.5 0.5 ;
  LAYER V1 ;
    RECT -0.1 -0.1 0.1 0.1 ;
  LAYER M2 ;
    RECT -0.5 -0.5 0.5 0.5 ;
END V12
SITE CORE
  CLASS CORE ;
  SIZE 1 BY 1 ;
  SYMMETRY X Y ;
END CORE
END LIBRARY
)";
  std::ofstream(def) << R"(VERSION 5.8 ;
DIVIDERCHAR "/" ;
BUSBITCHARS "[]" ;
DESIGN spacing_fixture ;
UNITS DISTANCE MICRONS 1000 ;
DIEAREA ( 0 0 ) ( 500000 500000 ) ;
ROW ROW0 CORE 0 0 N DO 500 BY 1 STEP 1000 0 ;
TRACKS X 2000 DO 249 STEP 2000 LAYER M1 M2 ;
TRACKS Y 2000 DO 249 STEP 2000 LAYER M1 M2 ;
COMPONENTS 0 ;
END COMPONENTS
PINS 4 ;
- A + NET n0 + DIRECTION INPUT + USE SIGNAL
  + LAYER M1 ( -500 -500 ) ( 500 500 ) + PLACED ( 60000 60000 ) N ;
- B + NET n0 + DIRECTION OUTPUT + USE SIGNAL
  + LAYER M1 ( -500 -500 ) ( 500 500 ) + PLACED ( 120000 100000 ) N ;
- C + NET n1 + DIRECTION INPUT + USE SIGNAL
  + LAYER M1 ( -500 -500 ) ( 500 500 ) + PLACED ( 150000 80000 ) N ;
- D + NET n1 + DIRECTION OUTPUT + USE SIGNAL
  + LAYER M1 ( -500 -500 ) ( 500 500 ) + PLACED ( 210000 80000 ) N ;
END PINS
BLOCKAGES 1 ;
- LAYER M1 RECT ( 13000 19800 ) ( 15000 20200 ) ;
END BLOCKAGES
NETS 2 ;
- n0 ( PIN A ) ( PIN B ) + USE SIGNAL ;
- n1 ( PIN C ) ( PIN D ) + USE SIGNAL ;
END NETS
END DESIGN
)";
}

void testStageResume()
{
  FixtureDirectory temp;
  const auto lef = temp.path / "fixture.lef";
  const auto def = temp.path / "fixture.def";
  writeRoutingFixture(lef, def);
  struct RoutingEnvironment
  {
    std::map<std::string, std::optional<std::string>> previous;
    void set(const char* name, const std::string& value)
    {
      const auto* old = std::getenv(name);
      previous.try_emplace(name, old ? std::optional<std::string>(old) : std::nullopt);
      require(setenv(name, value.c_str(), 1) == 0, "Cannot set route environment");
    }
    ~RoutingEnvironment()
    {
      for (const auto& [name, value] : previous) {
        if (value) {
          setenv(name.c_str(), value->c_str(), 1);
        } else {
          unsetenv(name.c_str());
        }
      }
    }
  } env;

  const auto run = [&](const fs::path& work, const std::string& resume, const std::string& stop) {
    env.set("ECC_RT_CHECKPOINT_DIR", (work / "checkpoints").string());
    env.set("ECC_RT_RESUME_FROM", resume);
    env.set("ECC_RT_STOP_AFTER", stop);
    require(dmInst->readLef({lef.string()}, true) && dmInst->readDef(def.string()), "Cannot load the routing fixture");
    RTI.initRT({{"-temp_directory_path", work.string()}, {"-thread_number", 2}});
    try {
      require(RTI.runRT(), "The routing fixture stopped early");
    } catch (...) {
      RTI.destroyRT();
      throw;
    }
    auto& db = RTDM.getDatabase();
    require(db.get_access_point_rtree().size() == 4, "Resume did not restore the access point index");
    auto routes = db.get_net_detailed_result_map();
    auto patches = db.get_net_detailed_patch_map();
    auto violations = RTDM.getViolationList(db.get_die());
    if (stop.empty()) {
      RTI.output();
      require(dmInst->saveDef((work / "final.def").string()), "Cannot write the final routing result");
    }
    RTI.destroyRT();
    return std::tuple{std::move(routes), std::move(patches), std::move(violations)};
  };

  const auto full = temp.path / "full";
  const auto resumed = temp.path / "resumed";
  const auto [full_routes, full_patches, full_violations] = run(full, "", "");
  require(!full_routes.empty(), "The routing fixture did not produce routes");
  std::ifstream log(full / "rt.log");
  const std::string routing_log{std::istreambuf_iterator<char>(log), std::istreambuf_iterator<char>()};
  require(routing_log.find("SpacingOptimizer modified ") != std::string::npos, "The normal routing flow did not complete spacing optimization");
  const auto check_file = [&](const fs::path& work, const fs::path& relative_path) {
    std::ifstream expected(full / relative_path, std::ios::binary);
    std::ifstream actual(work / relative_path, std::ios::binary);
    require(expected && actual
                && std::ranges::equal(std::istreambuf_iterator<char>(expected), std::istreambuf_iterator<char>(), std::istreambuf_iterator<char>(actual),
                                      std::istreambuf_iterator<char>()),
            "File differs from the continuous run: " + relative_path.string());
  };
  const auto check_checkpoint = [&](const fs::path& work, const std::string& name) { check_file(work, fs::path("checkpoints") / name); };
  const auto check_final = [&](const fs::path& work, const auto& result) {
    const auto& [routes, patches, violations] = result;
    require(sameRoutes(full_routes, routes) && full_violations == violations, "Resuming changed final routes or violations");
    require(std::ranges::equal(full_patches, patches,
                               [](const auto& a, const auto& b) {
                                 return a.first == b.first && std::ranges::equal(a.second, b.second, [](const auto& lhs, const auto& rhs) {
                                          return lhs == rhs && lhs.get_layer_idx() == rhs.get_layer_idx();
                                        });
                               }),
            "Resuming changed final patches");
    check_file(work, "final.def");
  };
  for (const auto& [start, stop] : {std::pair{"", "pa"}, {"GR", "basegr"}, {"GR_REFINE", "gr"}, {"TA", "ta"}, {"DR", "dr"}}) {
    run(resumed, start, stop);
    check_checkpoint(resumed, std::string(stop) + ".ckpt");
    if (std::string_view(stop) == "basegr") {
      require(!fs::exists(resumed / "checkpoints" / "gr.ckpt"), "Resuming to Base GR wrote gr.ckpt");
    }
  }
  check_final(resumed, run(resumed, "SO", ""));

  const auto check_invalid = [&](const std::string& resume, const std::string& stop, std::string_view expected) {
    try {
      run(resumed, resume, stop);
    } catch (const std::invalid_argument& error) {
      require(error.what() == expected, "Unexpected validation error: " + std::string(error.what()));
      return;
    }
    throw std::runtime_error("Accepted invalid resume/stop pair: " + resume + "/" + stop);
  };
  check_invalid("gr_refine", "basegr", "ECC_RT_STOP_AFTER precedes ECC_RT_RESUME_FROM");
  check_invalid("gr", "pa", "ECC_RT_STOP_AFTER precedes ECC_RT_RESUME_FROM");
  check_invalid("basegr", "",
                "ECC_RT_RESUME_FROM requires ECC_RT_CHECKPOINT_DIR and a stage of gr, gr_refine, ta, dr, dr_iter2, dr_middleclean, "
                "dr_middleclean_after, dr_prerepair, dr_finalclean, dr_residual, dr_postclean, or so");

  const auto basegr = temp.path / "basegr";
  const auto checkpoints = basegr / "checkpoints";
  run(basegr, "", "basegr");
  check_checkpoint(basegr, "pa.ckpt");
  check_checkpoint(basegr, "basegr.ckpt");
  require(!fs::exists(checkpoints / "basegr.ckpt.tmp"), "Temporary base GR checkpoint remained after rename");
  for (const auto* name : {"gr.ckpt", "ta.ckpt", "dr.ckpt"}) {
    require(!fs::exists(checkpoints / name), std::string("Stopping at base GR wrote ") + name);
  }
  const auto base_file = checkpoints / "basegr.ckpt";
  const auto base_write_time = fs::last_write_time(base_file);
  check_final(basegr, run(basegr, "GR_REFINE", ""));
  require(fs::last_write_time(base_file) == base_write_time, "Resuming rewrote the base GR checkpoint");
  for (const auto* name : {"basegr.ckpt", "gr.ckpt", "ta.ckpt", "dr.ckpt"}) {
    check_checkpoint(basegr, name);
  }

  fs::copy_file(checkpoints / "pa.ckpt", base_file, fs::copy_options::overwrite_existing);
  bool rejected = false;
  try {
    run(basegr, "gr_refine", "gr");
  } catch (const std::runtime_error& error) {
    const std::string_view message(error.what());
    rejected = message.find("basegr.ckpt") != std::string_view::npos && message.find("fingerprint mismatch") != std::string_view::npos;
  }
  require(rejected, "Resume must reject a checkpoint from a different stage at basegr.ckpt");
}

void runSyntheticTests()
{
  const std::pair<const char*, void (*)()> tests[] = {
      {"testViaAndPinKeepoutFrozen", testViaAndPinKeepoutFrozen},
      {"testRippleAndViaAnchorBaseline", testRippleAndViaAnchorBaseline},
      {"testDRCCallbackAtomicRollback", testDRCCallbackAtomicRollback},
      {"testDRCCallbackIndirectRollback", testDRCCallbackIndirectRollback},
      {"testRuleRegionFilterGridEquivalence", testRuleRegionFilterGridEquivalence},
      {"testDeterminism", testDeterminism},
      {"testStageCheckpoints", testStageCheckpoints},
      {"testMegaScaleStrips", testMegaScaleStrips},
      {"testStageResume", testStageResume},
  };
  for (const auto& [name, test] : tests) {
    try {
      test();
      std::cout << "PASS " << name << '\n';
    } catch (const std::exception& error) {
      throw std::runtime_error(std::string(name) + " failed: " + error.what());
    }
  }
}

}

int main()
{
  try {
    runSyntheticTests();
  } catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
  return 0;
}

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
#include <omp.h>

#include <algorithm>
#include <array>
#include <cassert>

#include "AccessPoint.hpp"
#include "DRBox.hpp"
#include "DRBoxGraph.hpp"
#include "DRModel.hpp"
#include "DRModelResult.hpp"
#include "DRRouteState.hpp"
#include "DataManager.hpp"
#include "DetailedRouter.hpp"
#include "PatchGeometry.hpp"
#include "Utility.hpp"
#include "refinement/DRRefinement.hpp"

namespace irt {

struct DRBoxGraphTestAccess
{
  static void resolveViaMasters(std::vector<DRPin>& pins, const std::vector<Segment<LayerCoord>>& input, std::vector<Segment<LayerCoord>>& output)
  {
    DetailedRouter::resolveResultViaMasters(0, pins, input, output);
  }

  static void updateNetResult(DRModel& model)
  {
    DetailedRouter router;
    router.updateNetResult(model);
  }

  static void updateViolations(DRModel& model, const std::vector<PlanarRect>& regions, const DetailedRouter::RouteViolationCheck& check)
  {
    DetailedRouter router;
    router.updateViolationForRegions(model, regions, check);
  }

  static void updatePlanarRect(DRBox& box, ChangeType change_type, int32_t net_idx, int32_t layer_idx, const PlanarRect& rect, bool is_fixed)
  {
    DetailedRouter router;
    router.updatePlanarRectToGraph(box, change_type, net_idx, layer_idx, rect, is_fixed);
  }

  static void splitRepairWave(DRModel& model, std::vector<DRBox>& boxes, bool batch)
  {
    DetailedRouter router;
    if (batch) {
      router.splitRepairBoxResultBatch(model, boxes);
    } else {
      for (auto& box : boxes) {
        router.splitRepairBoxResult(model, box);
      }
    }
  }

  static void buildRepairEnvironment(DRModel& model, std::vector<DRBox>& boxes, bool batch)
  {
    DetailedRouter router;
    if (batch) {
      router.buildRepairNetEnvironmentBatch(model, boxes);
    } else {
      for (auto& box : boxes) {
        router.buildRepairNetEnvironment(model, box);
      }
    }
  }
};

}

namespace {

using namespace irt;

void testMergedSegmentListFullFlowEquivalence()
{
  using Wire = Segment<LayerCoord>;
  using Wires = std::vector<Wire>;
  using Pins = std::map<LayerCoord, std::set<int32_t>, CmpLayerCoordByXASC>;
  const auto same_wire = [](const Wire& a, const Wire& b) {
    return a.get_first() == b.get_first() && a.get_second() == b.get_second() && a.get_via_master_idx() == b.get_via_master_idx();
  };
  const auto check = [&](std::vector<LayerCoord> roots, Wires input, Pins pins, const Wires& expected) {
    Wires tree_input = input;
    auto tree = Utility::getTreeByFullFlow(roots, tree_input, pins);
    const auto merged = Utility::getMergedSegmentListByFullFlow(roots, input, pins);
    Wires materialized;
    for (const auto& edge : Utility::getSegListByTree(tree)) {
      materialized.emplace_back(edge.get_first()->value(), edge.get_second()->value());
    }
    assert(std::ranges::equal(input, tree_input, same_wire));
    assert(std::ranges::equal(merged, materialized, same_wire));
    assert(std::ranges::equal(merged, expected, same_wire));
  };

  // Compress the branch after its siblings, then emit edges in level order with parent endpoints first.
  const LayerCoord root(0, 0, 0);
  const LayerCoord west(-8, 0, 0);
  const LayerCoord east(8, 0, 0);
  const LayerCoord turn(0, 3, 0);
  const LayerCoord top(0, 3, 2);
  const LayerCoord tip(0, 9, 2);
  check({root}, {{west, {-4, 0, 0}}, {{-6, 0, 0}, root}, {east, root}, {root, turn}, {turn, top, {0, 7}}, {tip, top}, {{2, -8, 0}, {2, -10, 0}}, {east, east}},
        {{root, {0}}, {west, {1}}, {east, {2}}, {tip, {3}}, {{2, -9, 0}, {2}}},
        {{root, turn}, {root, east}, {root, west}, {turn, {0, 3, 1}}, {{0, 3, 1}, top}, {top, tip}});

  const LayerCoord a(0, 0, 1);
  const LayerCoord b(2, 0, 1);
  const LayerCoord c(0, 2, 1);
  const LayerCoord d(2, 2, 1);
  check({d, a}, {{d, c}, {b, d}, {c, a}, {b, a}}, {{a, {0}}, {b, {1}}, {c, {2}}, {d, {3}}}, {{a, b}, {a, c}, {c, d}});
  check({top}, {{turn, top, {0, 7}}}, {{top, {0}}, {turn, {1}}}, {{top, {0, 3, 1}}, {{0, 3, 1}, turn}});
  check({root}, {{root, root}}, {{root, {0, 1}}}, {});
}

void testResultViaLookupEquivalence()
{
  DataManager::initInst();
  RTDM.getConfig().bottom_routing_layer_idx = 0;
  auto& vias = RTDM.getDatabase().get_layer_via_master_list();
  vias.resize(2);
  for (int32_t layer = 0; layer < 2; ++layer) {
    for (int32_t idx = 0; idx < 3; ++idx) {
      vias[layer].emplace_back().set_via_master_idx({layer, idx});
    }
  }

  using Wire = Segment<LayerCoord>;
  std::vector<Wire> input{
      {{10, 20, 1}, {10, 20, 0}, {0, 2}},
      {{10, 20, 0}, {10, 20, 1}, {0, 2}},
      {{10, 20, 1}, {10, 20, 2}, {1, 1}},
  };
  std::vector<Pin> source(5);
  std::vector<DRPin> pins;
  const auto addPin = [&](size_t index, const LayerCoord& coord, ViaMasterIdx master) {
    auto& pin = source[index];
    auto& ap = pin.get_access_point();
    ap.set_real_coord(coord.get_planar_coord());
    ap.set_layer_idx(coord.get_layer_idx());
    ap.set_candidate_via_list({master});
    pins.emplace_back(&pin);
  };
  addPin(0, {10, 20, 1}, {0, 0});
  addPin(1, {10, 20, 0}, {0, 2});
  // At a site without a routed master, an earlier non-default access point takes precedence over a later default.
  addPin(2, {20, 40, 1}, {0, 1});
  addPin(3, {20, 40, 0}, {0, 0});
  addPin(4, {10, 20, 2}, {1, 0});
  std::vector<Wire> output{{{10, 20, 0}, {10, 20, 1}}, {{10, 20, 1}, {10, 20, 2}}, {{20, 40, 0}, {20, 40, 1}}, {{30, 60, 1}, {30, 60, 2}}};
  auto expected = output;
  for (auto& via : expected) {
    const auto& a = via.get_first();
    const auto& b = via.get_second();
    for (const auto& candidate : input) {
      if (candidate.hasValidViaMaster()
          && ((candidate.get_first() == a && candidate.get_second() == b) || (candidate.get_first() == b && candidate.get_second() == a))) {
        assert(!via.hasValidViaMaster() || via.get_via_master_idx() == candidate.get_via_master_idx());
        via.set_via_master_idx(candidate.get_via_master_idx());
      }
    }
    for (auto& pin : pins) {
      auto& ap = pin.get_access_point();
      const auto master = ap.get_candidate_via_list().front();
      if ((ap.getRealLayerCoord() == a || ap.getRealLayerCoord() == b) && master.get_below_layer_idx() == a.get_layer_idx()
          && (!via.hasValidViaMaster() || master.get_via_idx() != 0)) {
        assert(!via.hasValidViaMaster() || via.get_via_master_idx() == master);
        via.set_via_master_idx(master);
      }
    }
    if (!via.hasValidViaMaster()) {
      via.set_via_master_idx({a.get_layer_idx(), 0});
    }
  }
  DRBoxGraphTestAccess::resolveViaMasters(pins, input, output);
  assert(std::ranges::equal(output, expected, {}, DRModelDRCCache::segmentFields, DRModelDRCCache::segmentFields));
  DataManager::destroyInst();
}

void testUpdateNetResultPreservesViaMaster()
{
  DataManager::initInst();
  const ViaMasterIdx non_default_master(0, 1);
  auto& vias = RTDM.getDatabase().get_layer_via_master_list();
  vias.resize(1);
  vias[0].emplace_back().set_via_master_idx({0, 0});
  vias[0].emplace_back().set_via_master_idx(non_default_master);

  const LayerCoord source(0, 0, 0);
  const LayerCoord via_below(10, 0, 0);
  const LayerCoord via_above(10, 0, 1);
  const LayerCoord sink(20, 0, 1);
  DRModel model;
  auto& net = model.get_dr_net_list().emplace_back();
  net.set_net_idx(0);
  auto& pins = net.get_dr_pin_list();
  pins.emplace_back().get_access_point() = AccessPoint(0, source);
  pins.emplace_back().get_access_point() = AccessPoint(1, sink);

  auto& route = model.get_curr_result().get_net_detailed_result_map()[0];
  route = {{source, {6, 0, 0}}, {{4, 0, 0}, via_below}, {via_below, via_above, non_default_master}, {via_above, sink}};
  DRBoxGraphTestAccess::updateNetResult(model);

  assert(route.size() == 3);
  const auto via = std::ranges::find_if(route, [&](const auto& segment) { return segment.get_first() == via_below && segment.get_second() == via_above; });
  assert(via != route.end());
  assert(via->get_via_master_idx() == non_default_master);
  DataManager::destroyInst();
}

void testRegionalViolationUpdate()
{
  DataManager::initInst();
  auto& database = RTDM.getDatabase();
  database.set_detection_distance(10);
  database.get_die().set_real_rect({0, 0, 1000, 1000});
  DRModel model;
  auto& result = model.get_curr_result();
  auto& routes = result.get_net_detailed_result_map();
  routes[0].emplace_back(LayerCoord{100, 100, 0}, LayerCoord{105, 100, 0});
  routes[1].emplace_back(LayerCoord{800, 800, 0}, LayerCoord{805, 800, 0});
  size_t full_calls = 0;
  size_t scoped_calls = 0;
  const auto check = [&](DRModel& input, const std::vector<PlanarRect>& regions) {
    regions.empty() ? ++full_calls : ++scoped_calls;
    std::vector<Violation> violations;
    for (const auto& [net, segments] : input.get_curr_result().get_net_detailed_result_map()) {
      for (const auto& segment : segments) {
        const auto rect = RTUTIL.getEnlargedRect(segment.get_first(), segment.get_second(), 2);
        if (rect.getXSpan() >= 16
            || (!regions.empty() && std::ranges::none_of(regions, [&](const PlanarRect& region) { return RTUTIL.isClosedOverlap(rect, region); }))) {
          continue;
        }
        EXTLayerRect shape;
        shape.set_real_rect(rect);
        shape.set_layer_idx(0);
        Violation violation;
        violation.set_violation_type(ViolationType::kMinimumArea);
        violation.set_violation_shape(shape);
        violation.set_violation_net_set({net});
        violations.push_back(violation);
      }
    }
    return violations;
  };
  result.set_full_route_violation_list(check(model, {}));
  assert(result.get_route_violation_list().size() == 2);
  routes[0].front().get_second().set_x(120);
  DRBoxGraphTestAccess::updateViolations(model, {{95, 95, 125, 105}, {100, 100, 120, 105}}, check);
  assert(!result.get_full_violations_fresh());
  assert(full_calls == 1 && scoped_calls == 1);
  const auto full = check(model, {});
  assert(full.size() == 1 && result.get_route_violation_list() == full);
  DRBoxGraphTestAccess::updateViolations(model, {{0, 0, 490, 490}, {0, 0, 490, 490}}, check);
  assert(result.get_full_violations_fresh() && full_calls == 3 && scoped_calls == 1);
  assert(result.get_route_violation_list() == full);
  DataManager::destroyInst();
}

void testRepairWaveBatchEquivalence()
{
  DataManager::initInst();
  auto& db = RTDM.getDatabase();
  db.get_die().set_real_rect({0, 0, 200, 200});
  db.set_detection_distance(5);
  db.get_routing_layer_list().resize(2);
  db.get_routing_layer_list()[0].set_min_width(4);
  db.get_layer_via_master_list().resize(1);
  auto& via = db.get_layer_via_master_list()[0].emplace_back();
  via.set_below_enclosure({-4, -4, 4, 4, 0});
  via.set_above_enclosure({-8, -8, 8, 8, 1});

  DRModel batch;
  DRModel serial;
  auto& result = batch.get_curr_result();
  auto& segments = result.get_net_detailed_result_map()[1];
  segments.emplace_back(LayerCoord{1, 10, 0}, LayerCoord{20, 10, 0});
  segments.emplace_back(LayerCoord{40, 10, 0}, LayerCoord{60, 10, 0});
  segments.emplace_back(LayerCoord{10, 54, 0}, LayerCoord{10, 54, 1});
  segments.emplace_back(LayerCoord{100, 70, 0}, LayerCoord{100, 120, 0});
  segments.emplace_back(LayerCoord{51, 15, 0}, LayerCoord{150, 15, 0});
  result.get_net_detailed_result_map()[2] = segments;
  result.get_net_detailed_result_map()[3] = {};
  for (const auto& rect : {PlanarRect{8, 8, 12, 12}, PlanarRect{45, 45, 55, 55}, PlanarRect{53, 48, 59, 58}, PlanarRect{20, 51, 25, 59}}) {
    result.get_net_detailed_patch_map()[1].emplace_back().set_real_rect(rect);
  }
  serial.get_curr_result() = result;

  std::vector<DRBox> batch_boxes(3);
  std::vector<DRBox> serial_boxes(3);
  std::vector<DRBox> environment_reference(3);
  const std::array rects{PlanarRect{0, 0, 50, 50}, PlanarRect{50, 0, 100, 50}, PlanarRect{100, 100, 120, 120}};
  for (size_t i = 0; i < rects.size(); ++i) {
    for (auto* boxes : {&batch_boxes, &serial_boxes, &environment_reference}) {
      (*boxes)[i].get_box_rect().set_real_rect(rects[i]);
    }
  }
  DRBoxGraphTestAccess::splitRepairWave(serial, serial_boxes, false);
  DRBoxGraphTestAccess::splitRepairWave(batch, batch_boxes, true);
  const auto compare = [](const auto& actual, const auto& expected, auto fields) {
    assert(actual.size() == expected.size());
    for (const auto& [net, geometry] : expected) {
      assert(std::ranges::equal(actual.at(net), geometry, std::ranges::equal_to{}, fields, fields));
    }
  };
  auto& reference = serial.get_curr_result();
  compare(result.get_net_detailed_result_map(), reference.get_net_detailed_result_map(), DRModelDRCCache::segmentFields);
  compare(result.get_net_detailed_patch_map(), reference.get_net_detailed_patch_map(), DRModelDRCCache::patchFields);
  for (size_t i = 0; i < rects.size(); ++i) {
    const auto& owned = batch_boxes[i].get_curr_result();
    const auto& expected = serial_boxes[i].get_curr_result();
    compare(owned.get_net_own_result_map(), expected.get_net_own_result_map(), DRModelDRCCache::segmentFields);
    compare(owned.get_net_own_patch_map(), expected.get_net_own_patch_map(), DRModelDRCCache::patchFields);
  }

  for (auto& box : environment_reference) {
    const auto query
        = RTUTIL.getRegularRect(RTUTIL.getEnlargedRect(box.get_box_rect().get_real_rect(), db.get_detection_distance()), db.get_die().get_real_rect());
    for (auto& [net, wires] : result.get_net_detailed_result_map()) {
      for (auto& wire : wires) {
        if (std::ranges::any_of(RTDM.getNetDetailedShapeList(net, wire), [&](const auto& shape) { return RTUTIL.isOpenOverlap(query, shape.get_rect()); })) {
          box.get_net_env_result_map()[net].push_back(&wire);
        }
      }
    }
    for (auto& [net, patches] : result.get_net_detailed_patch_map()) {
      for (auto& patch : patches) {
        if (RTUTIL.isOpenOverlap(query, patch.get_real_rect())) {
          box.get_net_env_patch_map()[net].push_back(&patch);
        }
      }
    }
  }
  DRBoxGraphTestAccess::buildRepairEnvironment(batch, batch_boxes, true);
  for (size_t i = 0; i < rects.size(); ++i) {
    assert(batch_boxes[i].get_net_env_result_map() == environment_reference[i].get_net_env_result_map());
    assert(batch_boxes[i].get_net_env_patch_map() == environment_reference[i].get_net_env_patch_map());
  }
  DataManager::destroyInst();
}

void testDRBoxDRCCache()
{
  DRBox box;
  auto& cache = box.get_drc_cache();
  box.markDRCCacheNetDirty(1);
  assert(cache.dirty_own_nets.empty());
  cache.initialized = true;
  box.markDRCCacheNetDirty(1);
  assert(cache.dirty_own_nets.empty());
  cache.own_all_dirty = false;
  box.markDRCCacheNetDirty(2);
  box.markDRCCacheNetDirty(2);
  box.markDRCCacheNetDirty(4);
  assert((cache.dirty_own_nets == std::set<int32_t>{2, 4}));

  const auto shape = [](int32_t net_idx, int32_t x) {
    ids::Shape entry;
    entry.net_idx = net_idx;
    entry.ll_x = x;
    return entry;
  };
  cache.env_ids_shapes = {shape(-1, 90)};
  cache.checked_net_set = {1, 2, 4};
  cache.env_result_ids_by_net = {{2, {shape(2, 20), shape(2, 21)}}, {5, {shape(5, 50)}}};
  cache.own_result_ids_by_net = {{1, {shape(1, 10)}}, {2, {shape(2, 22), shape(2, 23)}}, {6, {}}};
  cache.env_patch_ids_by_net = {{1, {shape(1, 11)}}, {4, {shape(4, 40)}}};
  cache.own_patch_ids_by_net = {{1, {shape(1, 12)}}, {3, {shape(3, 30)}}};

  std::vector<ids::Shape> expected;
  const auto append_legacy_order = [&](auto by_net, const auto& own) {
    for (const auto& [net_idx, shapes] : own) {
      auto& merged = by_net[net_idx];
      merged.insert(merged.end(), shapes.begin(), shapes.end());
    }
    for (const auto& [_, shapes] : by_net) {
      expected.insert(expected.end(), shapes.begin(), shapes.end());
    }
  };
  append_legacy_order(cache.env_result_ids_by_net, cache.own_result_ids_by_net);
  append_legacy_order(cache.env_patch_ids_by_net, cache.own_patch_ids_by_net);
  cache.flattenEnvironmentResults();
  const auto& merged = cache.buildResultShapeList();
  assert(merged.size() == 10);
  assert(std::ranges::equal(merged, expected, [](const ids::Shape& lhs, const ids::Shape& rhs) { return lhs.net_idx == rhs.net_idx && lhs.ll_x == rhs.ll_x; }));
  const auto* storage = merged.data();
  assert(cache.buildResultShapeList().data() == storage);

  box.invalidateDRCCacheOwn();
  assert(cache.initialized && cache.own_all_dirty && cache.dirty_own_nets.empty());
  assert(cache.env_ids_shapes.size() == 1 && cache.env_result_ids_by_net.size() == 2);
  box.clearDRCCache();
  assert(!cache.initialized && cache.own_all_dirty && cache.dirty_own_nets.empty());
  assert(cache.env_ids_shapes.empty() && cache.checked_net_set.empty());
  assert(cache.env_result_ids_by_net.empty() && cache.env_patch_ids_by_net.empty());
  assert(cache.env_result_ids_shapes.empty() && cache.result_ids_buffer.empty());
  assert(cache.own_result_ids_by_net.empty() && cache.own_patch_ids_by_net.empty());
}

void testExactLocalMinimumArea()
{
  const PlanarRect cluster(0, 0, 0, 0);
  const PatchGeometry::AreaRect horizontal{PlanarRect(0, 0, 8, 2), cluster};
  const PatchGeometry::AreaRect vertical{PlanarRect(6, 0, 8, 8), cluster};
  const auto bend = std::array{horizontal, vertical};
  assert(!PatchGeometry::hasMinimumAreaWitnesses(bend, 28));
  assert(PatchGeometry::hasMinimumAreaInClusters(bend, 28));

  const PatchGeometry::AreaRect pin{PlanarRect(0, 0, 4, 4), cluster, true};
  const PatchGeometry::AreaRect pad{PlanarRect(4, 1, 6, 3), cluster};
  const PatchGeometry::AreaRect isolated_pin{PlanarRect(8, 0, 9, 1), cluster, true};
  const auto pin_and_pad = std::array{pin, pad, isolated_pin};
  assert(PatchGeometry::hasMinimumAreaWitnesses(pin_and_pad, 16));
  assert(!PatchGeometry::hasMinimumAreaWitnesses(pin_and_pad, 20));
  assert(PatchGeometry::hasMinimumAreaInClusters(pin_and_pad, 20));
  assert(!PatchGeometry::hasMinimumAreaInClusters(std::array{pad}, 20));
  const PatchGeometry::AreaRect covered_pad{PlanarRect(1, 1, 3, 3), cluster};
  assert(PatchGeometry::hasMinimumAreaInClusters(std::array{pin, covered_pad}, 20));
  const PatchGeometry::AreaRect spans_two_clusters{pad.rect, PlanarRect(0, 0, 1, 0)};
  assert(!PatchGeometry::hasMinimumAreaInClusters(std::array{pin, spans_two_clusters}, 20));

  const auto ring = std::array{
      PatchGeometry::AreaRect{PlanarRect(0, 0, 10, 2), cluster},
      PatchGeometry::AreaRect{PlanarRect(0, 8, 10, 10), cluster},
      PatchGeometry::AreaRect{PlanarRect(0, 2, 2, 8), cluster},
      PatchGeometry::AreaRect{PlanarRect(8, 2, 10, 8), cluster},
  };
  assert(PatchGeometry::hasMinimumAreaInClusters(ring, 64));
  assert(!PatchGeometry::hasMinimumAreaInClusters(ring, 65));
}

void testDRBoxGraphSemantics()
{
  static_assert(sizeof(DRNodeEdgeState) == 64);
  static_assert(sizeof(DRNodeSearchState) == 32);
  constexpr int32_t nz = 3;
  constexpr int32_t nx = 4;
  constexpr int32_t ny = 5;
  std::vector<DRLayerSearchParam> layers(nz);
  layers[0].routing_hv = layers[1].routing_hv = true;
  DRBoxGraph graph;
  graph.init({10, 20, 35, 40}, {100, 200, 230, 400, 550}, {0, 0, 1, 1}, {0, 1, 1, 2, 2}, std::vector<uint8_t>(nz * nx), std::vector<uint8_t>(nz * ny), layers);
  assert((graph.dxSteps() == std::vector<int32_t>{10, 15, 5}));
  assert((graph.dySteps() == std::vector<int32_t>{100, 30, 170, 150}));
  assert(graph.size() == nz * nx * ny);
  for (int32_t z = 0; z < nz; ++z) {
    for (int32_t x = 0; x < nx; ++x) {
      for (int32_t y = 0; y < ny; ++y) {
        const uint32_t id = graph.nodeId(z, x, y);
        assert(id == static_cast<uint32_t>(z * nx * ny + x * ny + y));
        int32_t dz;
        int32_t dx;
        int32_t dy;
        graph.decodeId(id, dz, dx, dy);
        assert(dz == z && dx == x && dy == y);
        const bool planar = z != 2;
        const std::array<bool, 6> neighbors{planar && x < nx - 1, planar && x > 0, planar && y > 0, planar && y < ny - 1, z < nz - 1, z > 0};
        uint8_t mask = 0;
        uint8_t count = 0;
        for (uint8_t o = 0; o < neighbors.size(); ++o) {
          assert(graph.hasNeighbor(id, o) == neighbors[o]);
          const uint32_t neighbor = graph.neighborId(id, o);
          if (neighbors[o]) {
            mask |= static_cast<uint8_t>(1U << o);
            ++count;
            assert(neighbor == id + static_cast<uint32_t>(graph.strides()[o]));
            assert(graph.neighborId(neighbor, o ^ 1U) == id);
          } else {
            assert(neighbor == kInvalidDRNodeId);
          }
        }
        assert(graph.edges()[id].neighbor_mask == mask);
        assert(graph.edges()[id].neighbor_num == count);
      }
    }
  }

  const uint32_t id = graph.nodeId(1, 1, 1);
  constexpr uint8_t east = DRBoxGraph::orientationIndex(Orientation::kEast);
  const auto& edge = graph.edges()[id];
  assert(graph.getCoord(id) == LayerCoord(20, 200, 1));
  assert(edge.fixed_net[east] == kDRNoNetIdx);
  assert(!graph.hasFixedRectOrient(id, east));
  graph.addFixedRectNet(id, east, -1);
  graph.addFixedRectNet(id, east, -1);
  assert(edge.fixed_net[east] == -1);
  graph.addFixedRectNet(id, east, 42);
  graph.addFixedRectNet(id, east, 42);
  assert(edge.fixed_net[east] == kDRManyNetIdx);
  assert(graph.getOrientFixedRectList(id).size() == 2);
  graph.delFixedRectNet(id, east, 17);
  assert(edge.fixed_net[east] == kDRManyNetIdx);
  graph.delFixedRectNet(id, east, -1);
  assert(edge.fixed_net[east] == 42);
  graph.delFixedRectNet(id, east, 42);
  assert(!graph.hasFixedRectOrient(id, east));
  assert(edge.fixed_net[east] == kDRNoNetIdx);

  assert(edge.routed_net[east] == kDRNoNetIdx);
  graph.addRoutedRectNet(id, east, 8);
  graph.addRoutedRectNet(id, east, 8);
  graph.delRoutedRectNet(id, east, 8);
  assert(edge.routed_net[east] == 8);
  graph.delRoutedRectNet(id, east, 8);
  assert(edge.routed_net[east] == kDRNoNetIdx);
  graph.addRoutedRectNet(id, east, 8);
  graph.addRoutedRectNet(id, east, 8);
  graph.addRoutedRectNet(id, east, 42);
  graph.addRoutedRectNet(id, east, 42);
  graph.delRoutedRectNet(id, east, 42);
  assert(edge.routed_net[east] == kDRManyNetIdx);
  assert(graph.getOrientRoutedRectList(id).size() == 2);
  graph.delRoutedRectNet(id, east, 42);
  assert(edge.routed_net[east] == 8);
  graph.delRoutedRectNet(id, east, 8);
  assert(edge.routed_net[east] == 8);
  graph.delRoutedRectNet(id, east, 8);
  assert(edge.routed_net[east] == kDRNoNetIdx);

  assert(!graph.hasViolation(id));
  for (int32_t i = 0; i < 300; ++i) {
    graph.addViolationNumber(id, east);
  }
  assert(graph.hasViolation(id));
  assert(graph.getViolationNumber(id, east) == 255);

  auto& state = graph.search()[id];
  const uint32_t first_epoch = graph.nextEpoch();
  state.epoch = first_epoch;
  state.state_pdir = static_cast<uint8_t>(DRNodeState::kOpen);
  state.known_cost = 4.0;
  assert(graph.getNodeState(id) == DRNodeState::kOpen);
  assert(graph.nextEpoch() == first_epoch + 1);
  assert(graph.getNodeState(id) == DRNodeState::kNone);
  assert(state.epoch == first_epoch && state.known_cost == 4.0);

  DRRouteState route_state;
  const uint32_t other = graph.nodeId(1, 1, 2);
  route_state.get_end_node_list_list() = {{id}, {id, other}};
  route_state.syncActiveEnds(graph);
  assert(edge.end_group_idx == 0);
  assert(graph.edges()[other].end_group_idx == 1);
  assert(route_state.get_active_targets().size() == 3);
  route_state.setDirtyDirection(graph, id, {Direction::kHorizontal});
  route_state.setDirtyDirection(graph, other, {Direction::kVertical});
  route_state.markVisitedDirection(graph, id);
  route_state.addAPViaConstraint(graph, id, ViaMasterIdx(0, 0));
  route_state.resetTask(graph);
  assert(edge.direction_mask == 0);
  assert(graph.edges()[other].direction_mask == DRNode::getDirectionMask(Direction::kVertical));
  assert(edge.end_group_idx == -1 && graph.edges()[other].end_group_idx == -1);
  assert(route_state.get_active_targets().empty());
  assert(route_state.findAPViaConstraint(id) == nullptr);
  assert((edge.flags & kDRFlagHasAPVia) == 0);

  route_state.get_start_node_list_list() = {{id}};
  route_state.get_end_node_list_list() = {{other}};
  route_state.setDirtyDirection(graph, id, {Direction::kVertical});
  route_state.syncActiveEnds(graph);
  route_state.set_path_head_node_id(id);
  route_state.resetFailedTask(graph);
  assert(edge.direction_mask == 0 && graph.edges()[other].direction_mask == 0);
  assert(graph.edges()[other].end_group_idx == -1);
  assert(route_state.get_path_head_node_id() == kInvalidDRNodeId);
}

void testDRBoxGraphRectUpdates()
{
  DRBox box;
  auto& axis = box.get_box_track_axis();
  std::vector<int32_t> x_coords{10, 20, 35, 40};
  std::vector<int32_t> y_coords{100, 200, 300, 500};
  axis.set_x_grid_list(RTUTIL.makeScaleGridList(x_coords));
  axis.set_y_grid_list(RTUTIL.makeScaleGridList(y_coords));
  constexpr int32_t nz = 2;
  std::vector<DRLayerSearchParam> layers(nz);
  layers[1].routing_hv = true;
  auto& graph = box.get_box_graph();
  graph.init(RTUTIL.getScaleList(5, 45, axis.get_x_grid_list()), RTUTIL.getScaleList(90, 550, axis.get_y_grid_list()), std::vector<int16_t>(x_coords.size()),
             std::vector<int16_t>(y_coords.size()), std::vector<uint8_t>(nz * x_coords.size()), std::vector<uint8_t>(nz * y_coords.size()), layers);

  constexpr uint8_t above = DRBoxGraph::orientationIndex(Orientation::kAbove);
  graph.addFixedRectNet(graph.nodeId(0, 1, 1), above, 42);
  graph.addFixedRectNet(graph.nodeId(1, 1, 1), above ^ 1U, 42);
  DRBoxGraph reference = graph;
  constexpr int32_t net_idx = 7;
  const auto update_reference = [&](int32_t z, const PlanarRect& rect, ChangeType change_type, bool is_fixed) {
    const auto add = is_fixed ? &DRBoxGraph::addFixedRectNet : &DRBoxGraph::addRoutedRectNet;
    const auto del = is_fixed ? &DRBoxGraph::delFixedRectNet : &DRBoxGraph::delRoutedRectNet;
    const auto update = change_type == ChangeType::kAdd ? add : del;
    for (const auto& entry : RTUTIL.getTrackGridOrientationList(rect, axis)) {
      if (!entry.isValid()) {
        continue;
      }
      for (Orientation orientation : {Orientation::kEast, Orientation::kNorth}) {
        if (!entry.hasOrientation(orientation)) {
          continue;
        }
        const uint8_t o = DRBoxGraph::orientationIndex(orientation);
        for (int32_t x = entry.grid_rect.get_ll_x(); x <= entry.grid_rect.get_ur_x(); ++x) {
          for (int32_t y = entry.grid_rect.get_ll_y(); y <= entry.grid_rect.get_ur_y(); ++y) {
            const uint32_t id = reference.nodeId(z, x, y);
            if (!reference.hasNeighbor(id, o)) {
              continue;
            }
            (reference.*update)(id, o, net_idx);
            (reference.*update)(reference.neighborId(id, o), o ^ 1U, net_idx);
          }
        }
      }
    }
  };

  const std::vector<PlanarRect> rects{{10, 100, 40, 500}, {40, 500, 40, 500}, {12, 110, 36, 380}, {21, 100, 34, 500}, {10, 201, 40, 299}, {21, 201, 34, 299},
                                      {0, 0, 20, 200},    {0, 0, 4, 89},      {46, 551, 90, 900}, {30, 100, 25, 500}, {10, 290, 40, 210}};
  for (const PlanarRect& rect : rects) {
    assert(graph.getTrackGrid(rect) == RTUTIL.getTrackGrid(rect, axis));
    for (int32_t z = 0; z < nz; ++z) {
      for (bool is_fixed : {false, true}) {
        for (ChangeType change_type : {ChangeType::kAdd, ChangeType::kAdd, ChangeType::kDel, ChangeType::kDel}) {
          update_reference(z, rect, change_type, is_fixed);
          DRBoxGraphTestAccess::updatePlanarRect(box, change_type, net_idx, z, rect, is_fixed);
          for (uint32_t id = 0; id < graph.size(); ++id) {
            assert(graph.edges()[id].neighbor_mask == reference.edges()[id].neighbor_mask);
            assert(graph.getOrientFixedRectList(id) == reference.getOrientFixedRectList(id));
            assert(graph.getOrientRoutedRectList(id) == reference.getOrientRoutedRectList(id));
          }
        }
      }
    }
  }
}

void testMiddleGeometryDelta()
{
  DataManager::initInst();
  auto& db = RTDM.getDatabase();
  db.get_routing_layer_list().resize(2);
  db.get_routing_layer_list()[0].set_min_width(4);
  auto& vias = db.get_layer_via_master_list();
  vias.resize(1);
  for (int radius : {2, 4}) {
    auto& via = vias[0].emplace_back();
    via.set_below_enclosure({-radius, -radius, radius, radius, 0});
    via.set_above_enclosure({-radius, -radius, radius, radius, 1});
  }

  DRModelResult before;
  DRModelResult after;
  auto& old_wires = before.get_net_detailed_result_map();
  auto& new_wires = after.get_net_detailed_result_map();
  for (int net = 0; net < 100; ++net) {
    old_wires[net].emplace_back(LayerCoord(0, 10, 0), LayerCoord(100, 10, 0));
  }
  new_wires = old_wires;
  new_wires[7] = {{LayerCoord(100, 10, 0), LayerCoord(40, 10, 0)}, {LayerCoord(0, 10, 0), LayerCoord(40, 10, 0)}};
  new_wires[100];
  new_wires[31].front().get_second().set_x(120);

  old_wires[12] = {{LayerCoord(20, 20, 0), LayerCoord(20, 20, 1), ViaMasterIdx(0, 0)}};
  new_wires[12] = {{LayerCoord(20, 20, 0), LayerCoord(20, 20, 1), ViaMasterIdx(0, 1)}};
  DRRepairAreaCache area_cache;
  area_cache.recordAreaCheck(12, old_wires.at(12), true);
  assert(area_cache.matchesAreaClearRoute(12, old_wires.at(12)));
  assert(!area_cache.matchesAreaClearRoute(12, new_wires.at(12)));
  assert(!area_cache.matchesAreaClearRoute(13, old_wires.at(12)));
  area_cache.recordAreaCheck(12, new_wires.at(12), false);
  assert(!area_cache.matchesAreaClearRoute(12, old_wires.at(12)));
  area_cache.recordAreaCheck(12, new_wires.at(12), true);
  area_cache.clear();
  assert(!area_cache.matchesAreaClearRoute(12, new_wires.at(12)));

  EXTLayerRect patch;
  patch.set_real_rect({2, 3, 4, 6});
  patch.set_layer_idx(0);
  before.get_net_detailed_patch_map()[17].push_back(patch);
  after.get_net_detailed_patch_map()[23].push_back(patch);
  before.get_net_detailed_patch_map()[24].push_back(patch);
  patch.set_layer_idx(1);
  after.get_net_detailed_patch_map()[24].push_back(patch);

  const std::set<int> changed{12, 17, 23, 24, 31};
  const std::vector<PlanarRect> rectangles{{2, 3, 4, 6}, {16, 16, 24, 24}, {18, 18, 22, 22}, {98, 8, 122, 12}};
  const int original_threads = omp_get_max_threads();
  for (int threads : {1, 4}) {
    omp_set_num_threads(threads);
    auto added = middleGeometryDelta(before, after);
    auto removed = middleGeometryDelta(after, before);
    assert(added.nets == changed && added.rects == rectangles);
    assert(removed.nets == changed && removed.rects == rectangles);
    assert(middleGeometryDelta(before, before).rects.empty());
  }
  omp_set_num_threads(original_threads);
  DataManager::destroyInst();
}

}

int main()
{
  testMergedSegmentListFullFlowEquivalence();
  testResultViaLookupEquivalence();
  testUpdateNetResultPreservesViaMaster();
  testRegionalViolationUpdate();
  testRepairWaveBatchEquivalence();
  testDRBoxDRCCache();
  testDRBoxGraphSemantics();
  testDRBoxGraphRectUpdates();
  testExactLocalMinimumArea();
  testMiddleGeometryDelta();
}

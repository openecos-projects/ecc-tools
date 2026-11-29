// SPDX-License-Identifier: MulanPSL-2.0

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <barrier>
#include <chrono>
#include <iostream>
#include <thread>

#include "DesignTestFixture.h"
#include "context/DatabaseContext.h"
#include "geometry/GeometryEditService.h"
#include "geometry/GeometryQueryService.h"
#include "instance/InstanceService.h"

namespace eccdb {
namespace {

using Clock = std::chrono::steady_clock;

double milliseconds(Clock::duration duration)
{
  return std::chrono::duration<double, std::milli>(duration).count();
}

class SpatialQueryTest : public DesignStorageTest
{
 protected:
  std::vector<TechRoutingLayerId> populateLayers(int layer_count, int per_layer)
  {
    std::vector<TechRoutingLayerId> layers{routing_layer};
    while (layers.size() < static_cast<std::size_t>(layer_count)) {
      const auto entity = tech.registry().create();
      tech.registry().emplace<TechRoutingLayer>(entity);
      tech.registry().emplace<TechLayerInfo>(entity, TechLayerInfo{.name = "M" + std::to_string(layers.size() + 1)});
      layers.emplace_back(entity);
    }
    const auto net = design.netlistStorage().createSpecialNet(DesignNet{.name = "layout"});
    auto& geometry = design.geometryStorage();
    for (const auto metal : layers) {
      for (int i = 0; i < per_layer; ++i) {
        const auto x = (i % 500) * 40;
        const auto y = (i / 500) * 40;
        static_cast<void>(geometry.appendNetShape(net, DesignNetRectangle{.layer = metal, .rectangle = {x, y, x + 8, y + 8}}));
      }
    }
    return layers;
  }
};

TEST_F(SpatialQueryTest, LayerPreviewWholeLayerAndPrefix)
{
  const auto layers = populateLayers(8, 40'000);
  const auto& index = design.geometryIndex();
  DatabaseContext context{design};
  GeometryQueryService query{context};
  const auto prep = Clock::now();
  query.prepareLayerQueries();
  const auto prepared = Clock::now();
  const Rect viewport{0, 0, 12'000, 2'800};
  const auto a = layers.front().packed();
  const auto start_sample = Clock::now();
  const auto sample = query.queryLayerSample(a, viewport, 4096);
  const auto sample_ms = milliseconds(Clock::now() - start_sample);
  const auto cold_count = index.builtLayerCount();
  std::cout << "WP-05 preview " << sample_ms << " ms, built layers " << cold_count << ", records preparation "
            << milliseconds(prepared - prep) << " ms\n";
  ASSERT_EQ(cold_count, 0u);
  EXPECT_LT(sample_ms, 16.0);
  EXPECT_FALSE(sample.empty());
  EXPECT_LE(sample.size(), 4096u);
  EXPECT_EQ(sample, query.queryLayerSample(a, viewport, 4096));
  for (const auto id : sample)
    EXPECT_TRUE(index.bounds(id)->intersects(viewport));

  const auto all_bounds = Rect{0, 0, 20'000, 4'000};
  const auto whole = query.queryLayerPrefix(a, all_bounds, 40'000);
  EXPECT_EQ(whole.handles.size(), 40'000u);
  EXPECT_FALSE(whole.truncated);
  EXPECT_EQ(index.builtLayerCount(), 0u);

  std::atomic<bool> cancel{true};
  const auto cancelled = query.queryLayerPrefix(a, viewport, 4096, &cancel);
  EXPECT_TRUE(cancelled.cancelled);
  EXPECT_TRUE(cancelled.handles.empty());
  EXPECT_EQ(index.builtLayerCount(), 0u);

  cancel = false;
  const auto start_single = Clock::now();
  const auto prefix = query.queryLayerPrefix(a, viewport, 1, &cancel);
  const auto single_ms = milliseconds(Clock::now() - start_single);
  EXPECT_EQ(prefix.handles.size(), 1u);
  EXPECT_TRUE(prefix.truncated);
  EXPECT_FALSE(prefix.cancelled);
  EXPECT_EQ(index.builtLayerCount(), 1u);

  DesignGeometrySpatialIndex all_layers{design};
  all_layers.prepare();
  const auto start_all = Clock::now();
  all_layers.rebuild();
  const auto all_ms = milliseconds(Clock::now() - start_all);
  const auto reduction = 100 * (1 - single_ms / all_ms);
  std::cout << "WP-05 packing single " << single_ms << " ms, all " << all_ms << " ms, reduction " << reduction << "%\n";
  EXPECT_EQ(index.builtLayerCount(), 1u);
  EXPECT_EQ(all_layers.builtLayerCount(), layers.size());
  EXPECT_GE(reduction, 60.0);
  EXPECT_EQ(query.queryLayerPrefix(a, viewport, 1).handles, prefix.handles);
  EXPECT_TRUE(query.queryLayerPrefix(a, viewport, 0).truncated);
}

TEST_F(SpatialQueryTest, SpatialPackingAcrossFullDbuRange)
{
  const auto net = design.netlistStorage().createSpecialNet(DesignNet{.name = "extreme"});
  const auto id = design.geometryStorage().appendNetShape(
      net, DesignNetRectangle{.layer = routing_layer, .rectangle = {INT32_MIN, INT32_MIN, INT32_MAX, INT32_MAX}});
  for (int i = 0; i < 32; ++i) {
    static_cast<void>(
        design.geometryStorage().appendNetShape(net, DesignNetRectangle{.layer = routing_layer, .rectangle = {i, i, i + 1, i + 1}}));
  }
  const auto& index = design.geometryIndex();
  EXPECT_EQ(index.query({INT32_MIN, 0, INT32_MIN + 1, 10}), (std::vector<ShapeHandle>{id}));
  EXPECT_EQ(index.builtLayerCount(), 1u);
  EXPECT_EQ(design.geometryOverview().largeShapes(0, routing_layer.packed()).front().bounds,
            (Rect{INT32_MIN, INT32_MIN, INT32_MAX, INT32_MAX}));
  EXPECT_TRUE(design.geometryOverview().tileBounds({63, INT64_MAX, INT64_MIN}).isValid());
}

TEST_F(SpatialQueryTest, PlacedViasParticipateOnEachPhysicalLayer)
{
  const auto metals = populateLayers(3, 0);
  const auto net = design.netlistStorage().createSpecialNet(DesignNet{.name = "VDD"});
  const auto definition = design.routingStorage().createVia(DesignViaInput{
      .name = "VIA12",
      .rectangles = {{.layer = TechLayerId{metals[0].entity()}, .rectangle = {-3, -3, 3, 3}},
                     {.layer = TechLayerId{metals[1].entity()}, .rectangle = {-5, -5, 5, 5}}},
  });
  const ShapeHandle via = design.geometryStorage().appendNetShape(net, DesignNetVia{.design_via = definition, .origins = {{100, 100}}});
  const auto& index = design.geometryIndex();
  const Rect window{99, 99, 101, 101};
  EXPECT_EQ(index.queryLayerSample(metals[0].packed(), window, 128), (std::vector<ShapeHandle>{via}));
  EXPECT_EQ(index.queryLayerSample(metals[1].packed(), window, 128), (std::vector<ShapeHandle>{via}));
  EXPECT_TRUE(index.queryLayerSample(metals[2].packed(), window, 128).empty());
  EXPECT_EQ(index.builtLayerCount(), 0u);
  EXPECT_EQ(index.queryLayerPrefix(metals[0].packed(), window, 128).handles, (std::vector<ShapeHandle>{via}));
  EXPECT_EQ(index.builtLayerCount(), 1u);
  EXPECT_EQ(index.bounds(via), (Rect{95, 95, 105, 105}));
  DatabaseContext context{design};
  GeometryEditService edit{context};
  edit.moveShape(via.packed(), 10, 0);
  EXPECT_TRUE(index.queryLayerPrefix(metals[0].packed(), window, 128).handles.empty());
  EXPECT_EQ(index.queryLayerSample(metals[1].packed(), {109, 99, 111, 101}, 128), (std::vector<ShapeHandle>{via}));
}

TEST_F(SpatialQueryTest, MillionPlacedInstanceViewport)
{
  const auto cell
      = library.cellMasterStorage().createCellMaster(LibraryCellMaster{.name = "BENCH_CELL", .site = site, .width = 20, .height = 40});
  auto& instances = design.netlistStorage();
  for (int i = 0; i < 1'000'000; ++i) {
    auto value = createInstance("u" + std::to_string(i), {(i % 1000) * 40, (i / 1000) * 80});
    value.master = cell;
    static_cast<void>(instances.createInstance(std::move(value)));
  }

  const auto& index = design.instanceIndex();
  const auto start_build = Clock::now();
  index.prepare();
  const auto start_query = Clock::now();
  const auto visible = index.queryInstances({20'000, 40'000, 20'800, 41'600});
  const auto query_ms = milliseconds(Clock::now() - start_query);
  std::cout << "WP-05 1M instances packing " << milliseconds(start_query - start_build) << " ms, viewport " << query_ms << " ms, hits "
            << visible.size() << '\n';
  ASSERT_EQ(visible.size(), 441u);
  EXPECT_LT(query_ms, 5.0);
  const auto page = index.queryInstancesPrefix({20'000, 40'000, 20'800, 41'600}, 32);
  EXPECT_EQ(page.handles.size(), 32u);
  EXPECT_TRUE(page.truncated);
  std::atomic<bool> cancel{true};
  EXPECT_TRUE(index.queryInstancesPrefix({20'000, 40'000, 20'800, 41'600}, 32, &cancel).cancelled);
}

TEST_F(SpatialQueryTest, InstanceEditsUpdateWarmIndex)
{
  DatabaseContext context{design};
  InstanceService edit{context};
  GeometryQueryService query{context};
  auto instance = createInstance("u", {100, 100});
  instance.placement_status = DesignPlacementStatus::kFixed;
  instance.orientation = DesignOrientation::kW;
  const auto id = design.netlistStorage().createInstance(instance);
  ASSERT_TRUE(design.netlistStorage().instance(id).region_bounds.empty());
  EXPECT_EQ(query.queryInstances({130, 105, 135, 115}), (std::vector<DesignInstanceId>{id}));
  EXPECT_TRUE(query.queryInstances({105, 125, 115, 135}).empty());
  edit.move(id, 1'000, 0);
  EXPECT_TRUE(query.queryInstances({130, 105, 135, 115}).empty());
  EXPECT_EQ(query.queryInstances({1'130, 105, 1'135, 115}), (std::vector<DesignInstanceId>{id}));
  ASSERT_TRUE(edit.destroy(id));
  EXPECT_TRUE(query.queryInstances({1'130, 105, 1'135, 115}).empty());
}

TEST_F(SpatialQueryTest, OverviewLargeShapesExportAndLocalEdit)
{
  auto& geometry = design.geometryStorage();
  auto& overview = design.geometryOverview();
  overview.setBaseTileSize(1024);
  const auto metals = populateLayers(2, 0);
  const auto net = design.netlistStorage().createSpecialNet(DesignNet{.name = "VDD"});
  const Rect stripe{-5, 500, 8192 * 120 + 1, 502};
  static_cast<void>(geometry.appendNetShape(net, DesignNetRectangle{.layer = routing_layer, .rectangle = stripe}));
  const auto small = geometry.appendNetShape(net, DesignNetRectangle{.layer = routing_layer, .rectangle = {20, 20, 100, 100}});
  static_cast<void>(geometry.appendNetShape(net, DesignNetRectangle{.layer = metals[1], .rectangle = {30, 30, 70, 70}}));
  for (uint8_t level = 0; level < 4; ++level) {
    const auto big = overview.largeShapes(level, routing_layer.packed());
    ASSERT_EQ(big.size(), 1u);
    EXPECT_EQ(big.front().bounds, stripe);
    const auto tile = overview.tile({level, 0, 0});
    EXPECT_EQ(tile.shape_count, 2u);
    EXPECT_FALSE(overview.tile({level, 1, 0}).occupiedCell(0, 0));
  }
  const auto rows = overview.exportTiles();
  EXPECT_EQ(std::count_if(rows.begin(), rows.end(), [](const auto& row) { return row.kind == DesignGeometryOverview::RecordKind::kLayer; }),
            8);
  EXPECT_EQ(
      std::count_if(rows.begin(), rows.end(), [](const auto& row) { return row.kind == DesignGeometryOverview::RecordKind::kLargeShape; }),
      4);
  std::cout << "WP-05 overview stripe spans >64 tiles at LODs 0-3, one summary per LOD, zero stripe tile references\n";
  overview.invalidate();
  ASSERT_TRUE(overview.seed(rows, geometry.geometryEpoch()));
  EXPECT_EQ(overview.exportTiles(), rows);
  EXPECT_EQ(overview.cachedTileCount(), 8u);
  DatabaseContext context{design};
  GeometryEditService edit{context};
  const auto unaffected = overview.layerTile({0, 0, 0}, metals[1].packed());
  ASSERT_TRUE(unaffected);
  edit.moveShape(small.packed(), 1030, 0);
  EXPECT_GT(overview.cachedTileCount(), 0u);
  EXPECT_LT(overview.cachedTileCount(), 8u);
  EXPECT_EQ(overview.layerTile({0, 0, 0}, metals[1].packed()), unaffected);
  EXPECT_EQ(overview.tile({0, 0, 0}).shape_count, 1u);
  EXPECT_EQ(overview.tile({0, 1, 0}).shape_count, 1u);

  // The oldest entry is evicted while a recently visited tile stays cached.
  for (int i = 0; i < 4098; ++i) {
    static_cast<void>(overview.tile({0, 0, 0}));
    static_cast<void>(overview.tile({0, i + 2000, 0}));
  }
  EXPECT_EQ(overview.cachedTileCount(), 4096u);
  const auto after = overview.exportTiles();
  EXPECT_TRUE(std::any_of(after.begin(), after.end(), [](const auto& row) { return row.key.x == 0; }));
  EXPECT_FALSE(std::any_of(after.begin(), after.end(), [](const auto& row) { return row.key.x == 2000; }));
}

TEST_F(SpatialQueryTest, ObserverSubscriptionAndReentrancy)
{
  DatabaseContext context{design};
  struct Observer : DatabaseObserver
  {
    unsigned calls = 0;
    void afterChange(const DatabaseChange&) noexcept override { ++calls; }
  } removed, added;
  struct SwappingObserver : Observer
  {
    DatabaseContext& context;
    Observer& removed;
    Observer& added;
    SwappingObserver(DatabaseContext& db, Observer& old, Observer& replacement) : context(db), removed(old), added(replacement) {}
    void afterChange(const DatabaseChange& change) noexcept override
    {
      ++calls;
      context.removeObserver(removed);
      context.addObserver(added);
      context.notifyAfter(change);
      EXPECT_THROW(static_cast<void>(context.writeGuard()), std::logic_error);
    }
  } swapping{context, removed, added};
  context.addObserver(swapping);
  context.addObserver(removed);
  context.notifyAfter({});
  EXPECT_EQ(context.revision(), 2u);
  EXPECT_EQ(swapping.calls, 1u);
  EXPECT_EQ(removed.calls, 0u);
  EXPECT_EQ(added.calls, 0u);
  context.notifyAfter({});
  EXPECT_EQ(added.calls, 1u);
}

TEST_F(SpatialQueryTest, ConcurrentFrozenSpatialReads16Threads)
{
  const auto layers = populateLayers(4, 6'000);
  auto& netlist = design.netlistStorage();
  const auto instance = netlist.createInstance(createInstance("placed", {5, 5}));
  const auto net = netlist.createSpecialNet(DesignNet{.name = "base"});
  const auto shape
      = design.geometryStorage().appendNetShape(net, DesignNetRectangle{.layer = routing_layer, .rectangle = {-100, -100, -80, -80}});
  const auto primitive = design.geometryRegistry().createRectangle(designNetOwner(net), {10, 10, 15, 15});
  const auto& frozen = std::as_const(design);
  const auto& geometry = frozen.geometryStorage();
  const auto& registry = frozen.geometryRegistry();
  const auto& index = frozen.geometryIndex();
  const auto& overview = frozen.geometryOverview();
  DatabaseContext context{design};
  GeometryQueryService query{context};
  GeometryEditService edits{context};

  {
    const ReadFreezeGuard guard{context};
    std::barrier start{17};
    std::barrier end{17};
    std::vector<std::jthread> workers;
    for (int thread = 0; thread < 16; ++thread) {
      workers.emplace_back([&, thread] {
        const auto metal = layers[thread % layers.size()].packed();
        start.arrive_and_wait();
        for (int i = 0; i < 80; ++i) {
          EXPECT_EQ(registry.ensureBounds(primitive), (Rect{10, 10, 15, 15}));
          EXPECT_EQ(registry.tryBounds(primitive), nullptr);
          EXPECT_EQ(geometry.bounds(shape), (Rect{-100, -100, -80, -80}));
          const Rect box{10 + i, 0, 10'000 + i, 256};
          EXPECT_FALSE(query.queryLayerSample(metal, box, 64).empty());
          const auto prefix = query.queryLayerPrefix(metal, box, 64);
          EXPECT_EQ(prefix.handles.size(), 64u);
          EXPECT_TRUE(prefix.truncated);
          EXPECT_EQ(query.queryInstances({0, 0, 50, 50}), (std::vector<DesignInstanceId>{instance}));
          EXPECT_GT(overview.tile({static_cast<uint8_t>(thread % 4), 0, 0}).shape_count, 0u);
          EXPECT_TRUE(index.bounds(shape).has_value());
        }
        end.arrive_and_wait();
      });
    }
    start.arrive_and_wait();
    EXPECT_THROW(edits.moveShape(shape.packed(), 1, 0), std::logic_error);
    EXPECT_THROW(static_cast<void>(netlist.createInstance(createInstance("late"))), std::logic_error);
    end.arrive_and_wait();
  }
  EXPECT_EQ(index.builtLayerCount(), 4u);
  EXPECT_NO_THROW(edits.moveShape(shape.packed(), 1, 0));
}

}  // namespace
}  // namespace eccdb

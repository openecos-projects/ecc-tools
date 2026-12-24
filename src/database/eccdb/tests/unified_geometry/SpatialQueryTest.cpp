// SPDX-License-Identifier: MulanPSL-2.0

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <barrier>
#include <chrono>
#include <cstdint>
#include <iostream>
#include <span>
#include <stdexcept>
#include <thread>
#include <utility>
#include <vector>

#include "DesignTestFixture.h"
#include "context/DatabaseContext.h"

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
  struct Footprint
  {
    DesignInstanceId id;
    Rect bounds;
  };

  void expectInstanceScan(std::span<const Footprint> footprints, std::span<const Rect> windows)
  {
    const auto& index = design.instanceIndex();
    for (const auto window : windows) {
      SCOPED_TRACE(testing::Message() << window.ll_x << ',' << window.ll_y << " to " << window.ur_x << ',' << window.ur_y);
      std::vector<DesignInstanceId> expected;
      for (const auto& [id, bounds] : footprints) {
        if (bounds.intersects(window)) expected.push_back(id);
      }
      std::ranges::sort(expected, {}, &DesignInstanceId::packed);
      EXPECT_EQ(index.queryInstances(window), expected);
      const auto page = index.queryInstancesPrefix(window, expected.size());
      EXPECT_EQ(page.handles, expected);
      EXPECT_FALSE(page.truncated);
      EXPECT_FALSE(page.cancelled);
    }
  }
};

TEST_F(SpatialQueryTest, RoutePatchPreservesFullDbuRangeAfterWireGrowth)
{
  const auto net = design.netlistStorage().createNet(DesignNet{.name = "extreme"});
  const auto wire = design.routingStorage().createWire(DesignWire{.net = net});
  const auto id = design.routingStorage().createShape(
      wire, DesignRouteShape{.layer = routing_layer,
          .geometry = DesignRoutePatch{.rectangle = {INT32_MIN, INT32_MIN, INT32_MAX, INT32_MAX}}});
  for (int i = 0; i < 32; ++i) {
    static_cast<void>(
        design.routingStorage().createShape(wire, DesignRouteShape{.layer = routing_layer,
            .geometry = DesignRoutePatch{.anchor = {.position = {i, i}}, .rectangle = {i, i, i + 1, i + 1}}}));
  }
  const auto& routing = design.routingStorage();
  ASSERT_EQ(routing.shapeIds(wire).size(), 33u);
  EXPECT_EQ(routing.shapeBoundingBox(id), (Rect{INT32_MIN, INT32_MIN, INT32_MAX, INT32_MAX}));
  EXPECT_EQ(routing.shape(id).wire, wire);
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
  auto instance = createInstance("u", {100, 100});
  instance.placement_status = DesignPlacementStatus::kFixed;
  instance.orientation = DesignOrientation::kW;
  const auto id = design.netlistStorage().createInstance(instance);
  ASSERT_TRUE(design.netlistStorage().instance(id).region_bounds.empty());
  EXPECT_EQ(design.instanceIndex().queryInstances({130, 105, 135, 115}), (std::vector<DesignInstanceId>{id}));
  EXPECT_TRUE(design.instanceIndex().queryInstances({105, 125, 115, 135}).empty());
  edit.move(id, 1'000, 0);
  EXPECT_TRUE(design.instanceIndex().queryInstances({130, 105, 135, 115}).empty());
  EXPECT_EQ(design.instanceIndex().queryInstances({1'130, 105, 1'135, 115}), (std::vector<DesignInstanceId>{id}));
  ASSERT_TRUE(edit.destroy(id));
  EXPECT_TRUE(design.instanceIndex().queryInstances({1'130, 105, 1'135, 115}).empty());
}

TEST_F(SpatialQueryTest, ConcurrentReadersSeeRebuiltInstanceIndexAfterCancelledQuery)
{
  auto& netlist = design.netlistStorage();
  const auto& index = design.instanceIndex();
  const auto moving = netlist.createInstance(createInstance("moving", {-100, 0}));
  const Rect previous{-100, 0, -80, 40};
  ASSERT_EQ(index.queryInstances(previous), std::vector{moving});

  netlist.updateInstance(moving, createInstance("moving", {0, 0}));
  std::vector<DesignInstanceId> expected{moving};
  constexpr auto count = detail::kSpatialCancelInterval + 1;
  for (std::size_t ordinal = 1; ordinal < count; ++ordinal) {
    const Point origin{static_cast<int32_t>(ordinal * 40), 0};
    expected.push_back(netlist.createInstance(createInstance("cell" + std::to_string(ordinal), origin)));
  }
  std::ranges::sort(expected, {}, &DesignInstanceId::packed);
  const Rect viewport{0, 0, static_cast<int32_t>(count * 40), 40};
  std::atomic<bool> cancel{true};
  const auto cancelled = index.queryInstancesPrefix(viewport, count, &cancel);
  EXPECT_TRUE(cancelled.cancelled);
  EXPECT_FALSE(cancelled.truncated);
  EXPECT_TRUE(cancelled.handles.empty());

  cancel = false;
  constexpr int reader_count = 4;
  std::array<SpatialQueryPrefix<DesignInstanceId>, reader_count> results;
  {
    const auto guard = design.freezeReads();
    std::barrier start{reader_count};
    std::vector<std::jthread> readers;
    for (auto& result : results) {
      readers.emplace_back([&, &page = result] {
        start.arrive_and_wait();
        page = index.queryInstancesPrefix(viewport, count, &cancel);
      });
    }
  }
  for (const auto& result : results) {
    EXPECT_FALSE(result.cancelled);
    EXPECT_FALSE(result.truncated);
    EXPECT_EQ(result.handles, expected);
  }
  EXPECT_TRUE(index.queryInstances(previous).empty());
}

TEST_F(SpatialQueryTest, CancellationDuringInstanceScanReturnsOnlyCompleteBatchesAndAllowsRetry)
{
  constexpr auto batch = detail::kSpatialCancelInterval;
  constexpr auto count = batch + 1;
  const Rect viewport{0, 0, static_cast<int32_t>(count * 40), 40};
  auto& netlist = design.netlistStorage();
  const auto& index = design.instanceIndex();
  std::vector<DesignInstanceId> expected;
  for (std::size_t ordinal = 0; ordinal < count; ++ordinal) {
    const Point origin{static_cast<int32_t>(ordinal * 40), 0};
    expected.push_back(netlist.createInstance(createInstance("cell" + std::to_string(ordinal), origin)));
  }
  std::ranges::sort(expected, {}, &DesignInstanceId::packed);
  const auto first_batch = index.queryInstancesPrefix(viewport, batch);
  ASSERT_TRUE(first_batch.truncated);
  ASSERT_EQ(first_batch.handles.size(), batch);

  std::atomic<bool> cancel{false};
  std::barrier start{2};
  std::jthread request([&] {
    start.arrive_and_wait();
    std::this_thread::sleep_for(std::chrono::microseconds(50));
    cancel = true;
  });
  start.arrive_and_wait();
  const auto page = index.queryInstancesPrefix(viewport, count, &cancel);
  request.join();
  EXPECT_FALSE(page.truncated);
  if (page.cancelled) {
    if (!page.handles.empty()) EXPECT_EQ(page.handles, first_batch.handles);
  } else {
    EXPECT_EQ(page.handles, expected);
  }
  cancel = false;
  const auto retry = index.queryInstancesPrefix(viewport, count, &cancel);
  EXPECT_FALSE(retry.cancelled);
  EXPECT_FALSE(retry.truncated);
  EXPECT_EQ(retry.handles, expected);
}

TEST_F(SpatialQueryTest, WarmIndexMatchesScanAfterRepeatedMovesBetweenQueries)
{
  DatabaseContext context{design};
  InstanceService edit{context};
  std::vector<Footprint> footprints;
  for (int ordinal = 0; ordinal < 25; ++ordinal) {
    const Point origin{(ordinal % 5 - 2) * 40, (ordinal / 5 - 2) * 40};
    const auto id = edit.create(createInstance("grid" + std::to_string(ordinal), origin));
    footprints.push_back({id, Rect{0, 0, 20, 40}.offset(origin.x, origin.y)});
  }
  const std::array windows{Rect{-200, -200, 200, 200}, Rect{-80, -80, -80, -80}, Rect{-60, -40, 20, 0},
                           Rect{0, -120, 0, 120}, Rect{20, 40, 20, 40}, Rect{21, 0, 39, 39}, Rect{80, 80, 120, 120}};
  design.instanceIndex().prepare();
  expectInstanceScan(footprints, windows);
  for (const Point shift : {Point{40, 40}, Point{-60, 20}, Point{-20, -100}, Point{40, 40}}) {
    SCOPED_TRACE(testing::Message() << "shift " << shift.x << ',' << shift.y);
    for (std::size_t slot = 0; slot < footprints.size(); slot += 3) {
      auto& [id, bounds] = footprints[slot];
      edit.move(id, shift.x, 0);
      edit.move(id, 0, shift.y);
      bounds = bounds.offset(shift.x, shift.y);
    }
    expectInstanceScan(footprints, windows);
  }
}

TEST_F(SpatialQueryTest, WarmIndexDistinguishesRecreatedInstancesAtIdenticalBounds)
{
  DatabaseContext context{design};
  InstanceService edit{context};
  const Rect shared{0, 0, 20, 40};
  std::array footprints{Footprint{edit.create(createInstance("anchor")), shared},
                        Footprint{edit.create(createInstance("peer")), shared}};
  const std::array windows{shared, Rect{20, 40, 20, 40}, Rect{80, 0, 100, 40}, Rect{-100, -100, 100, 100}};
  design.instanceIndex().prepare();
  expectInstanceScan(footprints, windows);
  auto& peer = footprints.back();
  for (const int offset : {0, 80, 0}) {
    SCOPED_TRACE(offset);
    const auto retired = peer.id;
    edit.move(retired, -80, 0);
    ASSERT_TRUE(edit.destroy(retired));
    peer.id = edit.create(createInstance("peer", {offset, 0}));
    ASSERT_NE(peer.id, retired);
    peer.bounds = shared.offset(offset, 0);
    expectInstanceScan(footprints, windows);
  }
}

TEST_F(SpatialQueryTest, WarmIndexMatchesClippedFootprintsAcrossOrientations)
{
  DatabaseContext context{design};
  InstanceService edit{context};
  constexpr int32_t high = INT32_MAX;
  constexpr int32_t low = INT32_MIN;
  const Point origin{high - 30, high - 30};
  const Rect tall{origin.x, origin.y, high - 10, high};
  const Rect wide{origin.x, origin.y, high, high - 10};
  const auto turning = edit.create(createInstance("turning", origin));
  const auto opposite = edit.create(createInstance("opposite", {low, low}));
  std::array footprints{Footprint{turning, tall}, Footprint{opposite, {low, low, low + 20, low + 40}}};
  const std::array windows{Rect{low, low, high, high}, Rect{low, low, low, low}, Rect{high, high, high, high},
                           Rect{high - 10, high, high - 10, high}, Rect{high, high - 10, high, high - 10}};
  design.instanceIndex().prepare();
  expectInstanceScan(footprints, windows);
  using Orientation = DesignOrientation;
  for (const auto& [orientation, bounds] : {std::pair{Orientation::kE, wide}, std::pair{Orientation::kS, tall},
                                           std::pair{Orientation::kW, wide}, std::pair{Orientation::kFN, tall},
                                           std::pair{Orientation::kFE, wide}, std::pair{Orientation::kFS, tall},
                                           std::pair{Orientation::kFW, wide}}) {
    SCOPED_TRACE(testing::PrintToString(orientation));
    edit.place(turning, origin, orientation, DesignPlacementStatus::kCover);
    footprints.front().bounds = bounds;
    expectInstanceScan(footprints, windows);
  }
}

TEST_F(SpatialQueryTest, WarmIndexPublishesOnlyCompletePlacementBatches)
{
  DatabaseContext context{design};
  InstanceService edit{context};
  const auto first = edit.create(createInstance("first"));
  const auto second = edit.create(createInstance("second", {100, 0}));
  const std::array original{Footprint{first, {0, 0, 20, 40}}, Footprint{second, {100, 0, 120, 40}}};
  const std::array windows{Rect{0, 0, 20, 40}, Rect{100, 0, 120, 40}, Rect{140, 20, 140, 20}, Rect{0, 0, 160, 60}};
  expectInstanceScan(original, windows);

  const InstancePlacement move{first, {100, 0}, DesignOrientation::kW, DesignPlacementStatus::kFixed};
  const InstancePlacement hide{second, {100, 0}, DesignOrientation::kN, DesignPlacementStatus::kUnplaced};
  const auto epoch = design.designRegistry().instancesEpoch();
  EXPECT_THROW(edit.placeBatch(std::array{move, hide, InstancePlacement{}}), std::invalid_argument);
  EXPECT_EQ(design.designRegistry().instancesEpoch(), epoch);
  expectInstanceScan(original, windows);

  edit.placeBatch(std::array{move, hide});
  EXPECT_GT(design.designRegistry().instancesEpoch(), epoch);
  const std::array visible{Footprint{first, {100, 0, 140, 20}}};
  expectInstanceScan(visible, windows);
}

TEST_F(SpatialQueryTest, CompatibleMasterSwapResizesOnlyTheRotatedInstance)
{
  const auto wider = library.cellMasterStorage().createCellMaster({.name = "INVX2", .site = site, .width = 60, .height = 40});
  auto& terms = library.masterTermStorage();
  static_cast<void>(terms.createMasterTerm(wider, {.name = "A", .direction = LibraryMasterTermDirection::kInput}));
  static_cast<void>(terms.createMasterTerm(wider, {.name = "Y", .direction = LibraryMasterTermDirection::kOutput}));

  DatabaseContext context{design};
  InstanceService edit{context};
  auto cell = createInstance("target", {10, 20});
  cell.orientation = DesignOrientation::kE;
  const auto target = edit.create(cell);
  const auto peer = edit.create(createInstance("peer", {100, 20}));
  std::array footprints{Footprint{target, {10, 20, 50, 40}}, Footprint{peer, {100, 20, 120, 60}}};
  const std::array windows{Rect{10, 20, 10, 20}, Rect{50, 80, 50, 80}, Rect{51, 20, 70, 40},
                           Rect{121, 20, 160, 60}, Rect{0, 0, 200, 100}};
  expectInstanceScan(footprints, windows);
  edit.swapMasterCompatible(target, wider);
  footprints.front().bounds = {10, 20, 50, 80};
  expectInstanceScan(footprints, windows);
  edit.swapMasterCompatible(target, master);
  footprints.front().bounds = {10, 20, 50, 40};
  expectInstanceScan(footprints, windows);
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

TEST_F(SpatialQueryTest, FrozenRouteAndInstanceReadsRejectConcurrentEdits)
{
  auto& netlist = design.netlistStorage();
  const auto instance = netlist.createInstance(createInstance("placed", {5, 5}));
  const auto net = netlist.createNet(DesignNet{.name = "base"});
  const auto wire = design.routingStorage().createWire(DesignWire{.net = net});
  const auto shape = design.routingStorage().createShape(wire, DesignRouteShape{.layer = routing_layer,
      .geometry = DesignRoutePatch{.rectangle = {-100, -100, -80, -80}}});
  const auto primitive = design.routingStorage().createShape(wire, DesignRouteShape{.layer = routing_layer,
      .geometry = DesignRoutePatch{.rectangle = {10, 10, 15, 15}}});
  const auto& frozen = std::as_const(design);
  const auto& routing = frozen.routingStorage();
  const auto epoch = routing.geometryEpoch();
  DatabaseContext context{design};

  {
    const ReadFreezeGuard guard{context};
    std::barrier start{17};
    std::barrier end{17};
    std::vector<std::jthread> workers;
    for (int thread = 0; thread < 16; ++thread) {
      workers.emplace_back([&] {
        start.arrive_and_wait();
        for (int i = 0; i < 80; ++i) {
          EXPECT_EQ(routing.shapeBoundingBox(primitive), (Rect{10, 10, 15, 15}));
          EXPECT_EQ(routing.shapeBoundingBox(shape), (Rect{-100, -100, -80, -80}));
          EXPECT_EQ(routing.geometryEpoch(), epoch);
          EXPECT_EQ(frozen.instanceIndex().queryInstances({0, 0, 50, 50}), (std::vector<DesignInstanceId>{instance}));
          EXPECT_EQ(routing.shape(shape).wire, wire);
        }
        end.arrive_and_wait();
      });
    }
    start.arrive_and_wait();
    EXPECT_THROW(static_cast<void>(design.routingStorage().destroyShape(shape)), std::logic_error);
    EXPECT_THROW(static_cast<void>(netlist.createInstance(createInstance("late"))), std::logic_error);
    end.arrive_and_wait();
  }
  EXPECT_EQ(routing.geometryEpoch(), epoch);
  EXPECT_TRUE(design.routingStorage().destroyShape(shape));
}

}  // namespace
}  // namespace eccdb

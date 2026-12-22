// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences; Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

#include <gtest/gtest.h>
#include <array>

#include "DesignTestFixture.h"
#include "context/DatabaseContext.h"
#include "fill/FillService.h"
#ifdef ECCDB_TEST_VIEWER_SHAPE_INDEX
#include "DesignGeometrySpatialIndex.h"
#endif
#include "connectivity/ConnectivityService.h"
#include "instance/InstanceService.h"
#include "constraint/ConstraintService.h"
#include "floorplan/FloorplanService.h"
#include "routing/RoutingService.h"

namespace eccdb {
namespace {

struct CountingObserver final : DatabaseObserver
{
  void afterChange(const DatabaseChange& change) noexcept override
  {
    ++after_count;
    if (!change.nets.empty()) net = change.nets.front();
    deletion_count = change.geometry_deletions.size();
    replacements.assign(change.geometry_replacements.begin(), change.geometry_replacements.end());
    shape_count = change.shapes.size();
  }
  uint32_t after_count = 0;
  DesignNetId net;
  std::size_t deletion_count = 0;
  std::vector<GeometryOwner> replacements;
  std::size_t shape_count = 0;
};

TEST_F(DesignStorageTest, PermanentRemovalPreservesRemainingOwnerOrder)
{
  const auto net = design.netlistStorage().createSpecialNet(DesignNet{.name = "VDD"});
  const auto create = [&](int32_t x) {
    return design.routingStorage().appendNetShape(net,
        DesignNetRectangle{.layer = routing_layer, .rectangle = {x,0,x+10,10}});
  };
  const auto a = create(0), b = create(20), c = create(40);
  DatabaseContext context{design};
  RoutingService routing(context);
  CountingObserver observer;
  context.addObserver(observer);
  const auto other = design.netlistStorage().createSpecialNet(DesignNet{.name = "VSS"});
  EXPECT_FALSE(routing.destroyNetShape(other, a));
  EXPECT_EQ(observer.after_count, 0u);
  const auto epoch = design.routingStorage().geometryEpoch();
  EXPECT_TRUE(routing.destroyNetShape(net, a));
  EXPECT_EQ(observer.after_count, 1u);
  EXPECT_EQ(observer.net, net);
  EXPECT_EQ(observer.replacements, (std::vector<GeometryOwner>{designNetOwner(net)}));
  EXPECT_EQ(observer.deletion_count, 0u);
  EXPECT_EQ(observer.shape_count, 0u);
  EXPECT_EQ(design.routingStorage().geometryEpoch(), epoch + 1);
  const auto remaining = design.routingStorage().netShapes(net);
  ASSERT_EQ(remaining.size(), 2u);
  EXPECT_EQ(remaining[0].id, b);
  EXPECT_EQ(remaining[1].id, c);
  EXPECT_EQ(std::get<DesignNetRectangle>(remaining[0].shape).rectangle, (Rect{20, 0, 30, 10}));
  EXPECT_EQ(std::get<DesignNetRectangle>(remaining[1].shape).rectangle, (Rect{40, 0, 50, 10}));
  EXPECT_FALSE(routing.destroyNetShape(net, a));
  EXPECT_EQ(observer.after_count, 1u);
  EXPECT_EQ(design.routingStorage().geometryEpoch(), epoch + 1);
  context.removeObserver(observer);
}

TEST_F(DesignStorageTest, SpecialNetSerialSurvivesClearAndRejectsStaleOwnerLifetime)
{
  auto& routing = design.routingStorage();
  auto& netlist = design.netlistStorage();
  const auto net = netlist.createSpecialNet(DesignNet{.name = "VDD"});
  const auto other = netlist.createSpecialNet(DesignNet{.name = "VSS"});
  const auto append = [&](DesignNetId owner, int32_t x) {
    return routing.appendNetShape(owner, DesignNetRectangle{.layer = routing_layer, .rectangle = {x, 0, x + 10, 10}});
  };
  const auto stale = append(net, 0);
  const auto independent = append(other, 100);
  EXPECT_EQ(stale.value, independent.value);
  routing.clearNetGeometry(net);
  EXPECT_TRUE(routing.netShapes(net).empty());
  const auto current = append(net, 20);
  EXPECT_GT(current.value, stale.value);
  EXPECT_FALSE(routing.destroyNetShape(net, stale));
  ASSERT_EQ(routing.netShapes(net).size(), 1u);
  EXPECT_EQ(routing.netShapes(net).front().id, current);
  ASSERT_EQ(routing.netShapes(other).size(), 1u);
  EXPECT_EQ(std::get<DesignNetRectangle>(routing.netShapes(other).front().shape).rectangle, (Rect{100, 0, 110, 10}));
  routing.clearNetGeometry(net);
  ASSERT_TRUE(netlist.destroyNet(net));
  const auto replacement = netlist.createSpecialNet(DesignNet{.name = "REPLACEMENT"});
  const auto replacement_id = append(replacement, 40);
  EXPECT_NE(replacement, net);
  EXPECT_FALSE(routing.destroyNetShape(net, replacement_id));
  ASSERT_EQ(routing.netShapes(replacement).size(), 1u);
  EXPECT_EQ(routing.netShapes(replacement).front().id, replacement_id);
}

#ifdef ECCDB_TEST_VIEWER_SHAPE_INDEX
TEST_F(DesignStorageTest, TypedRouteEditsRefreshIndependentIndex)
{
  const auto net = design.netlistStorage().createSpecialNet(DesignNet{.name = "VDD"});
  const auto wire = design.routingStorage().createWire(DesignWire{.net = net});
  const auto shape = design.routingStorage().createShape(
      wire,
      DesignRouteShape{.layer = routing_layer, .flags = DesignWirePathFlag::kHasWidth,
                       .geometry = DesignRouteSegment{.begin = {.position = {0, 0}},
                                                      .end = {.position = {100, 0}}}},
      DesignRouteShapeAttributes{.width = 10});
  DatabaseContext context(design);
  RoutingService routing(context);
  const DesignGeometrySpatialIndex index{design};
  index.prepare();

  routing.updateShape(shape,
                      DesignRouteShape{.layer = routing_layer, .flags = DesignWirePathFlag::kHasWidth,
                                       .geometry = DesignRouteSegment{.begin = {.position = {9'000, 0}},
                                                                      .end = {.position = {9'100, 0}}}},
                      DesignRouteShapeAttributes{.width = 10});
  EXPECT_TRUE(index.query({0, -64, 256, 64}).empty());
  ASSERT_EQ(index.query({8'900, -64, 9'200, 64}).size(), 1u);
  EXPECT_EQ(index.query({8'900, -64, 9'200, 64}).front().packed(), shape.packed());
}
#endif

TEST_F(DesignStorageTest, FillOwnerCrudPublishesGeometryReplacementAndEpoch)
{
  DatabaseContext context(design);
  FillService edit(context);
  CountingObserver observer;
  context.addObserver(observer);

  const auto fill = edit.createFill(
      DesignFill{.layer = layer, .geometry = {.rects = {{0, 0, 10, 10}, {20, 0, 30, 10}}}});
  EXPECT_EQ(observer.after_count, 1u);
  EXPECT_EQ(observer.replacements, (std::vector<GeometryOwner>{designFillOwner(fill)}));
  EXPECT_EQ(observer.shape_count, 0u);
  EXPECT_EQ(design.fillStorage().fill(fill).geometry.rects, (std::vector<Rect>{{0, 0, 10, 10}, {20, 0, 30, 10}}));
  const auto before_update = context.revision();
  const auto before_epoch = design.routingStorage().geometryEpoch();

  edit.updateFill(fill, DesignFill{.layer = layer, .geometry = {.rects = {{100, 100, 120, 120}}}});
  EXPECT_EQ(context.revision(), before_update + 1);
  EXPECT_EQ(observer.after_count, 2u);
  EXPECT_EQ(design.routingStorage().geometryEpoch(), before_epoch + 1);
  EXPECT_EQ(observer.replacements, (std::vector<GeometryOwner>{designFillOwner(fill)}));
  EXPECT_EQ(observer.shape_count, 0u);

  const auto before_failed_update = context.revision();
  EXPECT_THROW(edit.updateFill(fill, DesignFill{.layer = layer, .geometry = {.rects = {{0, 0, 0, 10}}}}),
               std::invalid_argument);
  EXPECT_EQ(context.revision(), before_failed_update);
  EXPECT_EQ(design.routingStorage().geometryEpoch(), before_epoch + 1);
  EXPECT_EQ(observer.after_count, 2u);
  EXPECT_EQ(design.fillStorage().fill(fill).geometry.rects, (std::vector<Rect>{{100, 100, 120, 120}}));
  EXPECT_TRUE(edit.destroyFill(fill));
  EXPECT_EQ(observer.after_count, 3u);
  EXPECT_EQ(observer.replacements, (std::vector<GeometryOwner>{designFillOwner(fill)}));
  EXPECT_EQ(observer.shape_count, 0u);
  EXPECT_EQ(design.routingStorage().geometryEpoch(), before_epoch + 2);
  EXPECT_FALSE(design.fillStorage().contains(fill));
  EXPECT_FALSE(edit.destroyFill(fill));
  EXPECT_EQ(observer.after_count, 3u);
  context.removeObserver(observer);
}

}  // namespace
}  // namespace eccdb

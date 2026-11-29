// SPDX-License-Identifier: MulanPSL-2.0

#include <chrono>
#include <fstream>
#include <iostream>

#include <unistd.h>

#include "DesignTestFixture.h"
#include "context/DatabaseContext.h"
#include "geometry/GeometryEditService.h"

namespace eccdb {
namespace {

class CompactWireBufferTest : public DesignStorageTest
{
 protected:
  DesignRouteShape segment(int32_t x, uint32_t source = UINT32_MAX) const
  {
    return {.layer = routing_layer,
            .source_path = source,
            .geometry = DesignRouteSegment{.begin = {.position = {x, 0}}, .end = {.position = {x + 1, 0}}}};
  }

  DesignRoutingStorage& routing = design.routingStorage();
};

TEST_F(CompactWireBufferTest, OrdinaryPathsUseOnlyCompactBuffers)
{
  const auto net = design.netlistStorage().createNet(DesignNet{.name = "n"});
  const auto wire = routing.createWire(DesignWire{.net = net});
  const auto first = routing.createShape(wire, segment(0, 0));
  const auto second = routing.createShape(wire, segment(1, 0));
  const auto via = routing.createShape(
      wire, DesignRouteShape{.layer = routing_layer, .source_path = 0,
                             .geometry = DesignRouteVia{.origin = {.position = {2, 0}}, .via = {.tech_via = tech_via}}});
  const auto& buffer = routing.wire(wire);
  EXPECT_EQ(sizeof(buffer.segments.front()), 24u);
  EXPECT_EQ(sizeof(buffer.vias.front()), 24u);
  EXPECT_EQ(sizeof(CompactRoutePatch), 24u);
  EXPECT_EQ(buffer.cold, nullptr);
  EXPECT_EQ(routing.shape(first).source_path, routing.shape(second).source_path);
  EXPECT_EQ(routing.shape(via).source_path, routing.shape(second).source_path);
  EXPECT_EQ(wireOrderKind(buffer.order[0]), RoutePrimitiveKind::kSegment);
  EXPECT_EQ(wireOrderKind(buffer.order[2]), RoutePrimitiveKind::kVia);
  EXPECT_EQ(design.geometryRegistry().registry().view<const GeometryShape>().size(), 0u);
}

TEST_F(CompactWireBufferTest, ColdPathRetainsExtensionsMasksAndViaArray)
{
  const auto net = design.netlistStorage().createSpecialNet(DesignNet{.name = "VDD"});
  const auto wire = routing.createWire(DesignWire{.net = net});
  auto extended = segment(0);
  extended.flags = DesignWirePathFlag::kHasWidth | DesignWirePathFlag::kHasMask | DesignWirePathFlag::kHasShape
                   | DesignWirePathFlag::kHasStyle | DesignWirePathFlag::kTaper | DesignWirePathFlag::kHasTaperRule;
  auto& endpoint = std::get<DesignRouteSegment>(extended.geometry).end;
  endpoint.flags = DesignWirePointFlag::kHasExtension;
  endpoint.extension = 7;
  const auto segment_id = routing.createShape(wire, extended,
      DesignRouteShapeAttributes{.width = 32, .mask = 2, .taper_rule = "wide", .shape = "STRIPE", .style = 3});

  const auto via_id = routing.createShape(
      wire, DesignRouteShape{.layer = routing_layer, .flags = DesignWirePathFlag::kHasWidth,
                             .geometry = DesignRouteVia{.origin = {.position = {1, 0}},
                                 .via = {.tech_via = tech_via,
                                         .orientation = DesignOrientation::kFE,
                                         .flags = DesignWireViaFlag::kHasArray | DesignWireViaFlag::kHasMask,
                                         .top_mask = 1, .cut_mask = 2, .bottom_mask = 3, .rows = 4, .columns = 2,
                                         .step_x = 40, .step_y = 50}}},
      DesignRouteShapeAttributes{.width = 32});

  const auto& buffer = routing.wire(wire);
  ASSERT_NE(buffer.cold, nullptr);
  EXPECT_NE(buffer.segments.front().flags & CompactRouteSegment::kHasEndExt, 0u);
  EXPECT_NE(buffer.vias.front().flags & CompactRouteVia::kHasArray, 0u);
  EXPECT_NE(buffer.vias.front().flags & CompactRouteVia::kHasMask, 0u);
  const auto decoded = routing.shape(segment_id);
  EXPECT_EQ(decoded.flags, extended.flags);
  EXPECT_EQ(std::get<DesignRouteSegment>(decoded.geometry).end.extension, endpoint.extension);
  const auto* attributes = routing.shapeAttributes(segment_id);
  ASSERT_NE(attributes, nullptr);
  EXPECT_EQ(attributes->width, 32);
  EXPECT_EQ(attributes->mask, 2u);
  EXPECT_EQ(attributes->taper_rule, "wide");
  EXPECT_EQ(attributes->shape, "STRIPE");
  EXPECT_EQ(attributes->style, 3);
  const auto recovered = std::get<DesignRouteVia>(routing.shape(via_id).geometry).via;
  EXPECT_EQ(recovered.tech_via, tech_via);
  EXPECT_EQ(recovered.orientation, DesignOrientation::kFE);
  EXPECT_EQ(recovered.rows, 4u);
  EXPECT_EQ(recovered.columns, 2u);
  EXPECT_EQ(recovered.step_x, 40);
  EXPECT_EQ(recovered.step_y, 50);
  EXPECT_EQ(recovered.top_mask, 1u);
  EXPECT_EQ(recovered.cut_mask, 2u);
  EXPECT_EQ(recovered.bottom_mask, 3u);
}

TEST_F(CompactWireBufferTest, HandlesPackAllFieldsAndRejectStaleWireGeneration)
{
  constexpr auto packed = ShapeHandle::compactWire(0x0ABCDEF0, 0x987, 0x54321);
  EXPECT_EQ(packed.raw, 0x1ABCDEF098754321uLL);
  EXPECT_EQ(packed.wireSlot(), 0x0ABCDEF0u);
  EXPECT_EQ(packed.wireGeneration(), 0x987u);
  EXPECT_EQ(packed.orderIndex(), 0x54321u);
  EXPECT_FALSE(ShapeHandle::compactWire(0, 0x1000, 0));
  EXPECT_FALSE(ShapeHandle::compactWire(0, 0, 0x100000));
  EXPECT_FALSE(ShapeHandle{});
  EXPECT_TRUE(ShapeHandle{GeometryShapeId{static_cast<GeometryEntity>(42)}}.isRegistry());

  const auto net = design.netlistStorage().createNet(DesignNet{.name = "n"});
  const auto wire = routing.createWire(DesignWire{.net = net});
  const auto stale = routing.createShape(wire, segment(0));
  ASSERT_TRUE(routing.destroyWire(wire));
  const auto replacement = routing.createWire(DesignWire{.net = net});
  const auto current = routing.createShape(replacement, segment(10));
  EXPECT_EQ(current.wireSlot(), stale.wireSlot());
  EXPECT_NE(current.wireGeneration(), stale.wireGeneration());
  EXPECT_FALSE(routing.contains(stale));
  EXPECT_TRUE(routing.contains(current));
}

TEST_F(CompactWireBufferTest, MoveRemoveAndUndoRetainHandleAndSibling)
{
  const auto net = design.netlistStorage().createNet(DesignNet{.name = "n"});
  const auto wire = routing.createWire(DesignWire{.net = net});
  const auto first = routing.createShape(wire, segment(0));
  const auto second = routing.createShape(wire, segment(1));
  DatabaseContext context{design};
  GeometryEditService edits{context};
  edits.moveShape(first.raw, 20, 30);
  ASSERT_TRUE(edits.removeShape(first.raw));
  EXPECT_FALSE(routing.contains(first));
  EXPECT_TRUE(routing.wire(wire).deleted(first.orderIndex()));
  EXPECT_TRUE(routing.contains(second));
  ASSERT_TRUE(edits.restoreShape(first.raw));
  EXPECT_FALSE(routing.wire(wire).deleted(first.orderIndex()));
  EXPECT_EQ(std::get<DesignRouteSegment>(routing.shape(first).geometry).begin.position, (Point{20, 30}));
  EXPECT_EQ(std::get<DesignRouteSegment>(routing.shape(second).geometry).begin.position, (Point{1, 0}));
}

uint64_t residentBytes()
{
  std::ifstream input("/proc/self/statm");
  uint64_t total_pages = 0;
  uint64_t resident_pages = 0;
  input >> total_pages >> resident_pages;
  return resident_pages * sysconf(_SC_PAGESIZE);
}

TEST_F(CompactWireBufferTest, MillionSegmentsUseTwentyEightBufferBytesPerSegment)
{
  using Clock = std::chrono::steady_clock;
  constexpr uint32_t count = 1'000'000;
  DesignWire value{.net = design.netlistStorage().createNet(DesignNet{.name = "n"})};
  const auto before = residentBytes();
  value.order.reserve(count);
  value.segments.reserve(count);
  for (uint32_t index = 0; index < count; ++index) routing.appendShape(value, segment(index));
  const auto id = routing.createWire(std::move(value));
  const auto& wire = routing.wire(id);
  const auto after = residentBytes();
  EXPECT_EQ(wire.cold, nullptr);
  EXPECT_EQ(wire.segments.size(), count);
  EXPECT_EQ(wire.order.size(), count);
  EXPECT_EQ(wire.segments.capacity() * sizeof(CompactRouteSegment) + wire.order.capacity() * sizeof(uint32_t),
            uint64_t{count} * 28);
  EXPECT_TRUE(routing.contains(DesignRoutingStorage::shapeHandle(id, count - 1)));
  const auto start = Clock::now();
  uint64_t checksum = 0;
  for (const auto& segment : wire.segments) checksum += segment.x1;
  const auto elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - start).count();
  EXPECT_EQ(checksum, uint64_t{count} * (count + 1) / 2);
  if (before != 0 && after >= before) {
    std::cout << "million segments: " << (after - before) << " RSS bytes, "
              << double(after - before) / count << " RSS bytes/segment, "
              << elapsed << " ns coordinate scan\n";
  }
}

}  // namespace
}  // namespace eccdb

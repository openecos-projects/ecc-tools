// SPDX-License-Identifier: MulanPSL-2.0

#include <array>
#include <chrono>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <utility>

#include <unistd.h>

#include "DesignTestFixture.h"
#include "context/DatabaseContext.h"
#include "design/routing/via/ViaReference.h"
#include "routing/RoutingService.h"

namespace eccdb {
namespace {

template <typename Id>
concept HasEntity = requires(Id id) { id.entity(); };

template <typename Id>
concept HasRegistryTag = requires(Id id) { id.isRegistry(); };

static_assert(!HasEntity<DesignRouteShapeId>);
static_assert(!HasRegistryTag<DesignRouteShapeId>);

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
  EXPECT_FALSE(buffer.segmentsInOrder());
  EXPECT_EQ(routing.shape(first).source_path, routing.shape(second).source_path);
  EXPECT_EQ(routing.shape(via).source_path, routing.shape(second).source_path);
  EXPECT_EQ(wireOrderKind(buffer.order[0]), RoutePrimitiveKind::kSegment);
  EXPECT_EQ(wireOrderKind(buffer.order[2]), RoutePrimitiveKind::kVia);
}

TEST_F(CompactWireBufferTest, TechViaLookupDistinguishesEmptyAndLiveReferences)
{
  EXPECT_FALSE(detail::containsVia(tech.registry(), TechViaMasterId{}));
  EXPECT_TRUE(detail::containsVia(tech.registry(), tech_via));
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

TEST_F(CompactWireBufferTest, WireSlotOverflowDoesNotAliasAValidHandle)
{
  for (const auto slot : {ShapeHandle::kWireMask, ShapeHandle::kWireMask + 1u}) {
    const auto handle = ShapeHandle::compactWire(slot, 0, 0);
    if (slot == ShapeHandle::kWireMask) {
      ASSERT_TRUE(handle);
      EXPECT_EQ(handle.wireSlot(), slot);
      EXPECT_EQ(handle.wireGeneration(), 0u);
      EXPECT_EQ(handle.orderIndex(), 0u);
    } else {
      EXPECT_EQ(handle, ShapeHandle{});
    }
  }
}

TEST_F(CompactWireBufferTest, ShapeWireHonorsEntitySlotAndGenerationLimits)
{
  constexpr uint32_t reserved_slot = DesignEntitySchema32::entity_mask;
  constexpr uint32_t reserved_generation = DesignEntitySchema32::version_mask;
  const auto expect_round_trip = [](uint32_t slot, uint32_t generation) {
    const auto handle = ShapeHandle::compactWire(slot, generation, 0);
    ASSERT_TRUE(handle);
    const auto wire = DesignRoutingStorage::shapeWire(handle);
    ASSERT_TRUE(wire);
    EXPECT_EQ(entt::to_entity(wire.entity()), slot);
    EXPECT_EQ(entt::to_version(wire.entity()), generation);
    EXPECT_EQ(DesignRoutingStorage::shapeHandle(wire, handle.orderIndex()), handle);
  };
  expect_round_trip(reserved_slot - 1u, 0);
  expect_round_trip(0, reserved_generation - 1u);
  if constexpr (ActiveDesignEntitySchema::mode == DesignEntityMode::kCompact32) {
    for (const auto handle : {ShapeHandle::compactWire(reserved_slot, 0, 0), ShapeHandle::compactWire(0, reserved_generation, 0),
                              ShapeHandle::compactWire(reserved_slot + 1u, 0, 0)}) {
      ASSERT_TRUE(handle);
      EXPECT_EQ(DesignRoutingStorage::shapeWire(handle), DesignWireId{});
    }
  } else {
    expect_round_trip(reserved_slot, 0);
    expect_round_trip(0, reserved_generation);
    expect_round_trip(ShapeHandle::kWireMask, ShapeHandle::kGenerationMask);
  }
}

TEST_F(CompactWireBufferTest, HandlesPackAllFieldsAndRejectStaleWireGeneration)
{
  constexpr auto packed = ShapeHandle::compactWire(0x0ABCDEF0, 0x987, 0x54321);
  EXPECT_EQ(packed.raw, 0x1ABCDEF098754321uLL);
  EXPECT_EQ(packed.wireSlot(), 0x0ABCDEF0u);
  EXPECT_EQ(packed.wireGeneration(), 0x987u);
  EXPECT_EQ(packed.orderIndex(), 0x54321u);
  EXPECT_EQ(DesignRouteShapeId{packed.packed()}, packed);
  EXPECT_FALSE(ShapeHandle::compactWire(0, 0x1000, 0));
  EXPECT_FALSE(ShapeHandle::compactWire(0, 0, 0x100000));
  EXPECT_FALSE(ShapeHandle{});
  EXPECT_FALSE(DesignRouteShapeId{42});
  EXPECT_FALSE(routing.contains(DesignRouteShapeId{42}));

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

TEST_F(CompactWireBufferTest, DeletionPreservesSibling)
{
  const auto net = design.netlistStorage().createNet(DesignNet{.name = "n"});
  const auto wire = routing.createWire(DesignWire{.net = net});
  const auto first = routing.createShape(wire, segment(0));
  const auto second = routing.createShape(wire, segment(1));
  DatabaseContext context{design};
  RoutingService edits{context};
  ASSERT_TRUE(edits.destroyShape(first));
  EXPECT_FALSE(routing.contains(first));
  EXPECT_TRUE(routing.wire(wire).deleted(first.orderIndex()));
  EXPECT_TRUE(routing.contains(second));
  EXPECT_EQ(std::get<DesignRouteSegment>(routing.shape(second).geometry).begin.position, (Point{1, 0}));
}

TEST_F(CompactWireBufferTest, ConstAndMutableRoutingShareTheDesignRegistry)
{
  const auto& read_only = std::as_const(routing);
  EXPECT_EQ(&read_only.designRegistry(), &routing.designRegistry());
  EXPECT_EQ(&read_only.designRegistry(), &design.designRegistry());
  const auto& registry = read_only.designRegistry().registry();
  EXPECT_EQ(&registry, &routing.designRegistry().registry());
  const auto net = design.netlistStorage().createNet(DesignNet{.name = "n"});
  const auto wire = routing.createWire(DesignWire{.net = net});
  ASSERT_TRUE(registry.all_of<DesignWire>(wire.entity()));
  EXPECT_EQ(&registry.get<DesignWire>(wire.entity()), &read_only.wire(wire));
  ASSERT_TRUE(routing.destroyWire(wire));
  EXPECT_FALSE(registry.valid(wire.entity()));
}

TEST_F(CompactWireBufferTest, ReplacingASegmentDisablesOrderedScanningDespiteMatchingBufferSizes)
{
  const std::array<std::pair<DesignRouteGeometry, GeometryShapeKind>, 3> replacements{{
      {DesignRouteVia{.origin = {.position = {4, 5}}, .via = {.tech_via = tech_via}}, GeometryShapeKind::kVia},
      {DesignRoutePatch{.anchor = {.position = {4, 5}}, .rectangle = {0, 0, 10, 10}}, GeometryShapeKind::kPatch},
      {DesignRoutePoint{.point = {.position = {4, 5}}}, GeometryShapeKind::kPoint}}};
  for (const auto& [geometry, expected_kind] : replacements) {
    SCOPED_TRACE(geometry.index());
    DesignWire wire;
    wire.store(0, segment(0, 0), {});
    ASSERT_TRUE(wire.segmentsInOrder());
    EXPECT_EQ(routeShapeKind(wire.decode({}, 0, 0)), GeometryShapeKind::kSegment);
    wire.store(0, {.layer = routing_layer, .source_path = 0, .geometry = geometry}, {});
    ASSERT_EQ(wire.order.size(), wire.segments.size());
    EXPECT_FALSE(wire.segmentsInOrder());
    wire.setDeleted(0, true);
    EXPECT_TRUE(wire.deleted(0));
    wire.setDeleted(0, false);
    EXPECT_FALSE(wire.deleted(0));
    EXPECT_NO_THROW(wire.validateBuffers());
    EXPECT_EQ(routeShapeKind(wire.decode({}, 0, 0)), expected_kind);
  }
}

TEST_F(CompactWireBufferTest, PatchEditReusesColdSlotAndUpdatesAnchorAndBounds)
{
  DesignWire wire;
  DesignRouteShape shape{.layer = routing_layer, .source_path = 0,
                         .geometry = DesignRoutePatch{.anchor = {.position = {4, 5}}, .rectangle = {0, 0, 10, 10}}};
  wire.store(0, shape, {});
  ASSERT_NE(wire.cold, nullptr);
  ASSERT_EQ(wire.cold->extras.size(), 1u);
  shape.geometry = DesignRoutePatch{.anchor = {.position = {7, 8}}, .rectangle = {1, 2, 11, 12}};
  wire.store(0, shape, {});
  EXPECT_NO_THROW(wire.validateBuffers());
  EXPECT_EQ(wire.patches.size(), 1u);
  ASSERT_NE(wire.cold, nullptr);
  EXPECT_EQ(wire.cold->extras.size(), 1u);
  const auto patch = std::get<DesignRoutePatch>(wire.decode({}, 0, 0).geometry);
  EXPECT_EQ(patch.anchor.position, (Point{7, 8}));
  EXPECT_EQ(patch.rectangle, (Rect{1, 2, 11, 12}));
}

TEST_F(CompactWireBufferTest, PermutedTraversalRecoversContinuationSourceAndSkipsDeletedParent)
{
  const auto net = design.netlistStorage().createNet(DesignNet{.name = "n"});
  for (const auto source : {0u, 7u, 9u}) {
    SCOPED_TRACE(source);
    DesignWire value{.net = net};
    routing.appendShape(value, segment(0, source));
    routing.appendShape(value, segment(1, source));
    routing.appendShape(value, segment(2, source + 2));
    ASSERT_TRUE(value.segmentsInOrder());
    ASSERT_NE(value.primitiveFlags(1) & CompactRouteFlag::kSameSource, 0u);
    value.setDeleted(0, true);
    const bool reordered = source == 9;
    if (reordered) {
      ASSERT_NE(value.cold, nullptr);
      value.cold->permutation = {2, 1, 0};
      EXPECT_FALSE(value.segmentsInOrder());
    }
    const auto wire = routing.createWire(std::move(value));
    EXPECT_NO_THROW(routing.validateRestoredRoutingState());
    const auto continuation = DesignRoutingStorage::shapeHandle(wire, 1);
    const auto independent = DesignRoutingStorage::shapeHandle(wire, 2);
    const std::vector<DesignRouteShapeId> expected = reordered ? std::vector{independent, continuation}
                                                              : std::vector{continuation, independent};
    EXPECT_EQ(routing.shapeIds(wire), expected);
    std::vector<DesignRouteShapeId> visited;
    routing.forEachShape(wire, [&](DesignRouteShapeId id, const DesignRouteShape& shape, const DesignRouteShapeAttributes* extra) {
      visited.push_back(id);
      EXPECT_EQ(shape.wire, wire);
      EXPECT_EQ(shape.source_path, id == continuation ? source : source + 2);
      EXPECT_EQ(std::get<DesignRouteSegment>(shape.geometry).begin.position.x, id.orderIndex());
      EXPECT_EQ(extra, nullptr);
    });
    EXPECT_EQ(visited, expected);
  }
}

TEST_F(CompactWireBufferTest, ReplacingSourceDetachesOnlyTheFollowingContinuation)
{
  DesignWire wire;
  wire.store(0, segment(0, 1), {});
  wire.store(1, segment(1, 1), {});
  wire.store(2, segment(2, 1), {});
  wire.store(3, segment(3, 7), {});
  wire.store(0, segment(4, 1), {});
  EXPECT_NE(wire.primitiveFlags(1) & CompactRouteFlag::kSameSource, 0u);

  wire.store(0, segment(5, 0), {});
  EXPECT_EQ(wire.sourcePath(0), 0u);
  EXPECT_EQ(wire.sourcePath(1), 1u);
  EXPECT_EQ(wire.primitiveFlags(1) & CompactRouteFlag::kSameSource, 0u);
  EXPECT_EQ(wire.sourcePath(2), 1u);
  ASSERT_NE(wire.cold, nullptr);
  ASSERT_EQ(wire.cold->source_overrides.size(), 1u);
  EXPECT_EQ(wire.cold->source_overrides.front().order_index, 3u);

  wire.store(1, segment(6, 8), {});
  wire.store(1, segment(7, 9), {});
  wire.store(3, segment(8, 10), {});
  EXPECT_EQ(wire.sourcePath(1), 9u);
  EXPECT_EQ(wire.sourcePath(2), 1u);
  EXPECT_EQ(wire.sourcePath(3), 10u);
  EXPECT_EQ(wire.last_source_path, 10u);
  EXPECT_NO_THROW(wire.validateBuffers());
}

TEST_F(CompactWireBufferTest, PackedViaRetainsGenerationAndSlotsOverlappingTheDesignTag)
{
  DesignWire wire;
  const auto round_trip = [&](DesignViaId via) {
    wire.store(0, {.layer = routing_layer, .source_path = 0, .geometry = DesignRouteVia{.via = {.design_via = via}}}, {});
    const auto decoded = std::get<DesignRouteVia>(wire.decode({}, 0, 0).geometry);
    EXPECT_EQ(decoded.via.design_via, via);
    EXPECT_FALSE(decoded.via.tech_via);
    EXPECT_NO_THROW(wire.validateBuffers());
  };
  round_trip(DesignViaId{entt::entt_traits<DesignEntity>::construct(42, 3)});
  if constexpr (ActiveDesignEntitySchema::entity_bits == 32) {
    round_trip(DesignViaId{static_cast<DesignEntity>(CompactRouteVia::kDesignVia | 42u)});
  }
  ASSERT_NE(wire.cold, nullptr);
  EXPECT_EQ(wire.cold->extras.size(), 1u);
  round_trip(DesignViaId{static_cast<DesignEntity>(42)});
  EXPECT_EQ(wire.vias.front().cold_index, CompactRouteFlag::kNoCold);
}

TEST_F(CompactWireBufferTest, ExtraOverflowKeepsLastInlineAndFirstOverflowAttributesIndependent)
{
  DesignWire wire;
  constexpr uint32_t overflow = CompactRouteFlag::kOverflowCold;
  wire.order.reserve(overflow + 1);
  wire.segments.reserve(overflow + 1);
  for (uint32_t index = 0; index <= overflow; ++index) {
    auto shape = segment(index, index);
    shape.flags = DesignWirePathFlag::kHasStyle;
    wire.store(index, shape, DesignWirePathExtra{.style = static_cast<int32_t>(index)});
  }
  ASSERT_NE(wire.cold, nullptr);
  EXPECT_EQ(wire.cold->extras.size(), overflow);
  EXPECT_EQ(wire.cold->overflow_extras.size(), 1u);
  EXPECT_EQ(wire.segments[overflow - 1].cold_index, overflow - 1);
  EXPECT_EQ(wire.segments[overflow].cold_index, overflow);
  auto edited = wire.decode({}, overflow, overflow);
  wire.store(overflow, edited, DesignWirePathExtra{.style = 12});
  ASSERT_NE(wire.attributes(overflow - 1), nullptr);
  ASSERT_NE(wire.attributes(overflow), nullptr);
  EXPECT_EQ(wire.attributes(overflow - 1)->style, overflow - 1);
  EXPECT_EQ(wire.attributes(overflow)->style, 12);
  EXPECT_NO_THROW(wire.validateBuffers());
}

TEST_F(CompactWireBufferTest, AppendingAfterReorderExtendsPermutationAndRejectsInvalidRestores)
{
  DesignWire wire;
  wire.store(0, segment(0, 5), {});
  wire.store(1, segment(1, 5), {});
  ASSERT_NE(wire.cold, nullptr);
  auto& order = wire.cold->permutation;
  order = {1, 0};
  wire.store(2, segment(2, 2), {});
  EXPECT_EQ(order, (std::vector<uint32_t>{1, 0, 2}));
  EXPECT_NO_THROW(wire.validateBuffers());
  order = {1, 0, 1};
  EXPECT_THROW(wire.validateBuffers(), std::invalid_argument);
  order = {1, 0, 3};
  EXPECT_THROW(wire.checkBufferBounds(), std::invalid_argument);
  order = {1, 0};
  EXPECT_THROW(wire.checkBufferBounds(), std::invalid_argument);
}

TEST_F(CompactWireBufferTest, RestoreChecksOrderCapacityTypedIndicesAndColdFlags)
{
  DesignWire wire;
  EXPECT_NO_THROW(wire.validateBuffers());
  wire.order.resize(ShapeHandle::kOrderMask + 2);
  EXPECT_THROW(wire.checkBufferBounds(), std::invalid_argument);
  wire.order.clear();
  wire.store(0, segment(0, 0), {});
  wire.order.push_back(wireOrder(RoutePrimitiveKind::kVia, 0));
  EXPECT_THROW(wire.checkBufferBounds(), std::invalid_argument);
  wire.order.back() = wire.order.front();
  EXPECT_THROW(wire.validateBuffers(), std::invalid_argument);
  wire.order.pop_back();
  wire.segments.front().flags = CompactRouteFlag::kHasColdPath;
  EXPECT_THROW(wire.validateBuffers(), std::invalid_argument);
  wire.segments.front().cold_index = 0;
  EXPECT_THROW(wire.validateBuffers(), std::invalid_argument);
  wire.segments.front().cold_index = CompactRouteFlag::kNoCold;
  wire.segments.front().flags = CompactRouteFlag::kSameSource;
  EXPECT_THROW(wire.validateBuffers(), std::invalid_argument);
  EXPECT_THROW((void) wire.sourcePath(0), std::invalid_argument);
  wire.segments.front().flags = 0;
  wire.last_source_path = 1;
  EXPECT_THROW(wire.validateBuffers(), std::invalid_argument);
}

TEST_F(CompactWireBufferTest, RestoreRequiresOrderedOverridesOnIndependentSourceSlots)
{
  DesignWire wire;
  wire.store(0, segment(0, 7), {});
  wire.store(1, segment(1, 7), {});
  wire.store(2, segment(2, 8), {});
  ASSERT_NE(wire.cold, nullptr);
  EXPECT_NO_THROW(wire.validateBuffers());
  auto& overrides = wire.cold->source_overrides;
  ASSERT_EQ(overrides.size(), 2u);
  for (const auto index : {0u, 1u, 3u}) {
    SCOPED_TRACE(index);
    overrides.back().order_index = index;
    EXPECT_THROW(wire.validateBuffers(), std::invalid_argument);
  }
  overrides.back() = {2, UINT32_MAX};
  EXPECT_THROW(wire.validateBuffers(), std::invalid_argument);
}

TEST_F(CompactWireBufferTest, VirtualPointAllowsWidthButRejectsMaskAndMissingLayer)
{
  DesignWire wire;
  DesignRouteShape jump{.layer = routing_layer, .source_path = 0,
                        .geometry = DesignRoutePoint{.point = {.position = {5, 6}, .flags = DesignWirePointFlag::kVirtual}}};
  wire.store(0, jump, {});
  EXPECT_NO_THROW(wire.validateBuffers());
  jump.flags = DesignWirePathFlag::kHasWidth;
  wire.store(0, jump, DesignWirePathExtra{.width = 8});
  EXPECT_NO_THROW(wire.validateBuffers());
  ASSERT_NE(wire.attributes(0), nullptr);
  EXPECT_EQ(wire.attributes(0)->width, 8);
  jump.flags = DesignWirePathFlag::kHasMask;
  wire.store(0, jump, DesignWirePathExtra{.mask = 1});
  EXPECT_THROW(wire.checkBufferBounds(), std::invalid_argument);
  wire.store(0, jump, DesignWirePathExtra{.mask = 2});
  ASSERT_NE(wire.cold, nullptr);
  wire.cold->point_layers.clear();
  EXPECT_THROW(wire.checkBufferBounds(), std::invalid_argument);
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

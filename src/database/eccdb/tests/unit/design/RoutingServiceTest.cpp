// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences; Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <optional>
#include <stdexcept>
#include <vector>

#include "DesignTestFixture.h"
#include "context/DatabaseContext.h"
#include "design/DesignStore.h"
#include "library/LibraryStore.h"
#include "service/routing/RoutingService.h"
#include "tech/TechStore.h"

namespace eccdb {
namespace {

class RecordingObserver final : public DatabaseObserver
{
 public:
  struct Event
  {
    bool before = false;
    DatabaseChangeDomain domains = DatabaseChangeDomain::kNone;
    std::vector<DesignNetId> nets;
    std::vector<DesignRouteShapeId> shapes;
    std::vector<GeometryOwner> geometry_replacements;
  };

  void beforeChange(const DatabaseChange& change) noexcept override { record(true, change); }
  void afterChange(const DatabaseChange& change) noexcept override { record(false, change); }

  std::vector<Event> events;

 private:
  void record(bool before, const DatabaseChange& change) noexcept
  {
    Event event;
    event.before = before;
    event.domains = change.domains;
    event.nets.assign(change.nets.begin(), change.nets.end());
    event.shapes.assign(change.shapes.begin(), change.shapes.end());
    event.geometry_replacements.assign(change.geometry_replacements.begin(), change.geometry_replacements.end());
    events.push_back(std::move(event));
  }
};

class RoutingServiceTest : public testing::Test
{
 protected:
  void SetUp() override
  {
    m1 = technology.createRoutingLayer(TechLayerInfo{.name = "M1"}, TechRoutingLayer{.width = 10});
    net = design.netlistStorage().createNet(DesignNet{.name = "signal"});
  }

  TechStore technology;
  LibraryStore library{technology.techRegistry()};
  DesignStore design{technology.techRegistry(), library.libraryRegistry()};
  DatabaseContext context{technology, library, design};
  TechRoutingLayerId m1;
  DesignNetId net;
};

TEST_F(RoutingServiceTest, CoordinateBatchValidatesBeforePublicationAndNotifiesOnce)
{
  RoutingService service{context};
  const auto add = [&](DesignWireStatus status) {
    const auto wire = service.createWire({.net = net, .status = status});
    return service.createShape(wire, {.layer = m1, .source_path = 7,
        .geometry = DesignRouteSegment{.begin = {.position = {10, 20}}, .end = {.position = {30, 20}}}});
  };
  const auto a = add(DesignWireStatus::kRouted);
  const auto b = add(DesignWireStatus::kRouted);
  const auto fixed = add(DesignWireStatus::kFixed);
  RecordingObserver observer;
  context.addObserver(observer);
  const auto revision = context.revision();
  const auto epoch = design.routingStorage().geometryEpoch();
  const RouteTranslation move{a, 30, -10};
  const auto preview = service.previewTranslation(move);
  EXPECT_EQ(preview, (Rect{35, 5, 65, 15}));
  for (const auto invalid : {RouteTranslation{fixed, 1, 0}, RouteTranslation{b, INT32_MAX, 0}, move}) {
    EXPECT_THROW(service.translateRoutes(std::array{move, invalid}), std::exception);
  }
  service.translateRoutes(std::array{RouteTranslation{a, 0, 0}});
  EXPECT_EQ(service.shapeBoundingBox(a), (Rect{5, 15, 35, 25}));
  EXPECT_EQ(context.revision(), revision);
  EXPECT_EQ(design.routingStorage().geometryEpoch(), epoch);
  EXPECT_TRUE(observer.events.empty());
  service.translateRoutes(std::array{move, RouteTranslation{b, -2, 4}});
  EXPECT_EQ(service.shapeBoundingBox(a), preview);
  EXPECT_EQ(service.shape(a).source_path, 7u);
  EXPECT_EQ(context.revision(), revision + 1);
  EXPECT_EQ(design.routingStorage().geometryEpoch(), epoch + 1);
  ASSERT_EQ(observer.events.size(), 2u);
  EXPECT_TRUE(observer.events.front().before);
  EXPECT_FALSE(observer.events.back().before);
  EXPECT_EQ(observer.events.back().nets, (std::vector<DesignNetId>{net}));
  EXPECT_EQ(observer.events.back().shapes, (std::vector<DesignRouteShapeId>{a, b}));
}

TEST_F(RoutingServiceTest, InvalidCoordinateAndProtectedTargetsNeverPublishPartialMoves)
{
  RoutingService service{context};
  const auto routed = service.createWire({.net = net});
  const auto cover = service.createWire({.net = net, .status = DesignWireStatus::kCover});
  const DesignRouteShape segment{.layer = m1, .geometry = DesignRouteSegment{{{10, 20}}, {{30, 20}}}};
  const auto editable = service.createShape(routed, segment);
  const auto protected_id = service.createShape(cover, segment);
  const auto patch = service.createShape(routed, {.layer = m1, .geometry = DesignRoutePatch{.rectangle = {5, 10, 25, 30}}});
  const auto point = service.createShape(routed, {.layer = m1, .geometry = DesignRoutePoint{{{10, 20}}}});
  RecordingObserver observer;
  context.addObserver(observer);
  const auto revision = context.revision();
  constexpr int64_t too_far = int64_t{UINT32_MAX} + 1;
  for (const auto delta : {-too_far, too_far}) {
    EXPECT_THROW((void) service.previewTranslation({editable, delta, 0}), std::overflow_error);
    EXPECT_THROW((void) service.previewTranslation({editable, 0, delta}), std::overflow_error);
  }
  for (const auto id : {protected_id, patch, point}) {
    EXPECT_THROW(service.translateRoutes(std::array{RouteTranslation{editable, 4, 0}, RouteTranslation{id, 1, 0}}),
                 std::invalid_argument);
  }
  ASSERT_TRUE(design.netlistStorage().createNet({.name = "incomplete", .flags = DesignNetFlag::kUnmodeledRouting}));
  EXPECT_THROW((void) service.previewTranslation({editable, 1, 0}), std::invalid_argument);
  EXPECT_EQ(service.shapeBoundingBox(editable), (Rect{5, 15, 35, 25}));
  EXPECT_TRUE(observer.events.empty());
  EXPECT_EQ(context.revision(), revision);
}

TEST_F(RoutingServiceTest, EmptyReplacementAndStaleDeletesDoNotNotifyOrRetireProtectedWires)
{
  TechStore other;
  DatabaseContext mismatched{design, &other};
  EXPECT_THROW((void) RoutingService{mismatched}, std::invalid_argument);
  RoutingService service{context};
  const auto fixed = service.createWire({.net = net, .status = DesignWireStatus::kFixed});
  RecordingObserver observer;
  context.addObserver(observer);
  NetRouteWriteProfile profile;
  EXPECT_FALSE(service.replaceRouted(net, {}, &profile));
  EXPECT_FALSE(service.replaceRouted(net, {}));
  EXPECT_EQ(profile.calls, 1u);
  EXPECT_EQ(profile.replaced_wires, 0u);
  EXPECT_TRUE(observer.events.empty());
  const std::array<RouteShape, 1> shapes{RouteSegment{.layer = m1, .begin = {0, 0}, .end = {30, 0}}};
  const auto wire = service.replaceRouted(net, shapes, &profile);
  const auto shape = design.routingStorage().shapeIds(wire).front();
  EXPECT_FALSE(service.replaceRouted(net, {}, &profile));
  EXPECT_EQ(profile.calls, 3u);
  EXPECT_EQ(profile.input_shapes, 1u);
  EXPECT_EQ(profile.replaced_wires, 1u);
  EXPECT_EQ(profile.replaced_shapes, 1u);
  EXPECT_TRUE(service.contains(fixed));
  observer.events.clear();
  EXPECT_FALSE(service.destroyShape(shape));
  EXPECT_FALSE(service.destroyWire(wire));
  EXPECT_THROW(service.updateShape(shape, {}), std::out_of_range);
  EXPECT_TRUE(observer.events.empty());
}

TEST_F(RoutingServiceTest, ClearGuidesAlsoClearsStandaloneAssignmentsAndSkipsEmptyEdits)
{
  RoutingService service{context};
  RecordingObserver observer;
  context.addObserver(observer);
  service.clearGuides(net);
  service.clearTrackAssignments(net);
  service.appendTrackAssignments(net, {});
  EXPECT_TRUE(observer.events.empty());
  service.appendTrackAssignments(net, {{.layer = m1, .box = {0, 10, 20, 10}}});
  EXPECT_FALSE(service.hasGuides(net));
  EXPECT_TRUE(service.hasTrackAssignments(net));
  service.clearGuides(net);
  EXPECT_FALSE(service.hasTrackAssignments(net));
  ASSERT_EQ(observer.events.size(), 4u);
  EXPECT_EQ(observer.events.back().geometry_replacements,
            (std::vector<GeometryOwner>{designTrackAssignmentOwner(net), designGuideOwner(net)}));
}

TEST_F(DesignStorageTest, RoutingPinAccessReplacementsAndPortAliasesShareOnePublishedGroup)
{
  DatabaseContext context{design};
  RoutingService service{context};
  const auto port = library.masterPortStorage().createMasterPort(input_term);
  auto& nets = design.netlistStorage();
  const auto instance = nets.createInstance(createInstance("INV"));
  const auto input = nets.findInstanceTerm(instance, input_term);
  const auto terminal = nets.createBlockTerm({.name = "IO"}, {{.flags = DesignBlockPinFlag::kExplicit}});
  const auto pin = nets.blockPins(terminal).front();
  const DesignPinAccessPoint first{.point = {10, 20}, .layer = routing_layer};
  const DesignPinAccessPoint second{.point = {30, 20}, .layer = routing_layer};
  const DesignPinAccessCandidateGroup group{.group_index = 3, .points = {first}};
  RecordingObserver observer;
  context.addObserver(observer);
  service.replacePinAccess({});
  service.appendBlockPinCandidatePoints(pin, 3, {});
  service.appendIoPinPortCandidatePoints(terminal, 0, 3, {});
  EXPECT_FALSE(service.clearInstancePinAccessGroup(instance));
  EXPECT_FALSE(service.clearPreferredInstancePinAccess(input));
  EXPECT_TRUE(observer.events.empty());
  service.replacePinAccess({.master_ports = {{.master_port = port, .groups = {group}}}});
  service.replacePinAccess({.block_pins = {{.pin = pin, .candidates = {.groups = {group}}}}});
  service.replacePinAccess({.instances = {{.instance = instance, .group_index = 3}}});
  ASSERT_EQ(observer.events.size(), 3u);
  for (const auto& event : observer.events) {
    EXPECT_FALSE(event.before);
    EXPECT_EQ(event.domains, DatabaseChangeDomain::kPinAccess);
  }
  EXPECT_EQ(service.instancePinAccessGroup(instance), 3u);
  EXPECT_TRUE(service.hasMasterPortCandidateGroup(port, 3));
  ASSERT_EQ(service.blockPinCandidateGroups(pin).size(), 1u);
  service.appendBlockPinCandidatePoints(pin, 3, {second});
  ASSERT_EQ(service.blockPinCandidateGroup(pin, 3).points.size(), 2u);
  EXPECT_EQ(service.ioPinPortCandidateGroup(terminal, 0, 3).points.back().point, second.point);
  EXPECT_TRUE(service.clearIoPinPortCandidateGroup(terminal, 0, 3));
  EXPECT_FALSE(service.clearIoPinPortCandidateGroup(terminal, 0, 3));
  EXPECT_FALSE(service.clearBlockPinCandidateGroup(pin, 3));
  service.setIoPinPortCandidateGroup(terminal, 0, 4, {first});
  EXPECT_TRUE(service.clearBlockPinCandidateGroup(pin, 4));
  service.setBlockPinCandidateGroup(pin, 5, {second});
  EXPECT_TRUE(service.clearBlockPinCandidateGroups(pin));
  EXPECT_FALSE(service.clearBlockPinCandidateGroups(pin));
  EXPECT_FALSE(service.clearIoPinPortCandidateGroups(terminal, 0));
  EXPECT_TRUE(service.clearInstancePinAccessGroup(instance));
  EXPECT_TRUE(service.clearMasterPortCandidateGroups(port));
  EXPECT_FALSE(service.clearMasterPortCandidateGroups(port));
}

TEST_F(RoutingServiceTest, RawShapeEditsKeepMetadataInSyncAndNotifyOnce)
{
  RoutingService service{context};
  RecordingObserver observer;
  context.addObserver(observer);

  const auto wire = service.createWire(DesignWire{.net = net});
  observer.events.clear();

  const auto shape = service.createShape(
      wire,
      DesignRouteShape{.layer = m1,
                       .flags = DesignWirePathFlag::kTaper,
                       .source_path = 7u,
                       .geometry = DesignRouteSegment{.begin = {.position = {10, 20}}, .end = {.position = {30, 20}}}});
  ASSERT_EQ(observer.events.size(), 2u);
  EXPECT_TRUE(observer.events.front().before);
  EXPECT_FALSE(observer.events.back().before);
  EXPECT_TRUE(includes(observer.events.back().domains, DatabaseChangeDomain::kRouting));
  EXPECT_TRUE(includes(observer.events.back().domains, DatabaseChangeDomain::kGeometry));
  EXPECT_EQ(observer.events.back().nets, (std::vector<DesignNetId>{net}));
  EXPECT_EQ(observer.events.back().shapes, (std::vector<DesignRouteShapeId>{shape}));

  observer.events.clear();
  auto edited = service.shape(shape);
  edited.flags = 0u;
  edited.geometry = DesignRoutePatch{.anchor = {.position = {22, 22}}, .rectangle = {20, 20, 24, 24}};
  service.updateShape(shape, std::move(edited));

  ASSERT_EQ(observer.events.size(), 2u);
  EXPECT_EQ(service.shape(shape).source_path, 7u);
  EXPECT_TRUE(std::holds_alternative<DesignRoutePatch>(service.shape(shape).geometry));
  const auto metadata = design.routingStorage().shape(shape);
  EXPECT_EQ(routeShapeKind(metadata), GeometryShapeKind::kPatch);
  EXPECT_EQ(metadata.layer, m1);
  EXPECT_EQ(metadata.flags, 0u);
  EXPECT_EQ(metadata.source_path, 7u);
}

TEST_F(RoutingServiceTest, NativeWireAndShapeCrudPublishesOneChangePerEdit)
{
  RoutingService service{context};
  RecordingObserver observer;
  context.addObserver(observer);

  const auto wire = service.createWire(DesignWire{.net = net});
  ASSERT_EQ(observer.events.size(), 2u);
  EXPECT_TRUE(observer.events.front().before);
  EXPECT_FALSE(observer.events.back().before);
  EXPECT_EQ(observer.events.back().nets, (std::vector<DesignNetId>{net}));

  observer.events.clear();
  const auto shape = service.createShape(
      wire,
      DesignRouteShape{.layer = m1,
                       .geometry = DesignRouteSegment{.begin = {.position = {0, 0}}, .end = {.position = {10, 0}}}});
  ASSERT_EQ(observer.events.size(), 2u);
  EXPECT_EQ(observer.events.back().shapes, (std::vector<DesignRouteShapeId>{shape}));

  observer.events.clear();
  EXPECT_TRUE(service.destroyShape(shape));
  ASSERT_EQ(observer.events.size(), 2u);
  EXPECT_EQ(observer.events.front().shapes, (std::vector<DesignRouteShapeId>{shape}));
  EXPECT_EQ(observer.events.back().shapes, (std::vector<DesignRouteShapeId>{shape}));

  observer.events.clear();
  EXPECT_TRUE(service.destroyWire(wire));
  ASSERT_EQ(observer.events.size(), 2u);
  EXPECT_EQ(observer.events.back().nets, (std::vector<DesignNetId>{net}));
}

TEST_F(RoutingServiceTest, ReplacementOperationsInvalidateOnlyTheirSurvivingGeometryOwners)
{
  RoutingService service{context};
  RecordingObserver observer;
  context.addObserver(observer);

  const auto via = service.createVia(
      DesignVia{.name = "LOCAL_VIA", .rectangles = {{.layer = TechLayerId{m1.entity()}, .rectangle = {-2, -2, 2, 2}}}});
  observer.events.clear();
  service.updateVia(
      via,
      DesignVia{.name = "LOCAL_VIA", .rectangles = {{.layer = TechLayerId{m1.entity()}, .rectangle = {-3, -2, 3, 2}}}});
  ASSERT_EQ(observer.events.size(), 2u);
  EXPECT_EQ(observer.events.back().geometry_replacements, (std::vector<GeometryOwner>{designViaOwner(via)}));

  observer.events.clear();
  service.replaceGuides(net, {{.box = {0, 0, 10, 10}, .layer = m1}});
  ASSERT_EQ(observer.events.size(), 2u);
  EXPECT_EQ(observer.events.back().geometry_replacements,
            (std::vector<GeometryOwner>{designTrackAssignmentOwner(net), designGuideOwner(net)}));

  observer.events.clear();
  service.clearGuides(net);
  ASSERT_EQ(observer.events.size(), 2u);
  EXPECT_EQ(observer.events.back().geometry_replacements,
            (std::vector<GeometryOwner>{designTrackAssignmentOwner(net), designGuideOwner(net)}));

  observer.events.clear();
  service.replaceTrackAssignments(net, {{.layer = m1, .box = {0, 10, 10, 10}}});
  ASSERT_EQ(observer.events.size(), 2u);
  EXPECT_EQ(observer.events.back().geometry_replacements,
            (std::vector<GeometryOwner>{designTrackAssignmentOwner(net)}));

  observer.events.clear();
  service.clearTrackAssignments(net);
  ASSERT_EQ(observer.events.size(), 2u);
  EXPECT_EQ(observer.events.back().geometry_replacements,
            (std::vector<GeometryOwner>{designTrackAssignmentOwner(net)}));
}

TEST_F(RoutingServiceTest, RoutedReplacementRequiresTechnologyButSnapshotDoesNot)
{
  DatabaseContext design_only_context{design};
  RoutingService design_only{design_only_context};
  const auto wire = design.routingStorage().createWire(DesignWire{.net = net});
  static_cast<void>(design.routingStorage().createShape(
      wire,
      DesignRouteShape{.layer = m1,
                       .geometry = DesignRouteSegment{.begin = {.position = {0, 0}}, .end = {.position = {10, 0}}}}));

  ASSERT_EQ(design_only.snapshot(net).wires.size(), 1u);
  RecordingObserver observer;
  design_only_context.addObserver(observer);
  const std::vector<RouteShape> replacement{RouteSegment{.layer = m1, .begin = {10, 0}, .end = {20, 0}}};
  EXPECT_THROW((void) design_only.replaceRouted(net, replacement), std::logic_error);
  EXPECT_TRUE(observer.events.empty());
  EXPECT_TRUE(design.routingStorage().contains(wire));
}

TEST_F(RoutingServiceTest, FailedRoutedReplacementKeepsPublishedRouteAndEmitsNoAfterChange)
{
  RoutingService service{context};
  const auto fixed = service.createWire(DesignWire{.net = net, .status = DesignWireStatus::kFixed});
  const auto routed = service.createWire(DesignWire{.net = net});
  static_cast<void>(service.createShape(
      fixed,
      DesignRouteShape{.layer = m1,
                       .geometry = DesignRouteSegment{.begin = {.position = {0, 10}}, .end = {.position = {20, 10}}}}));
  const auto old_shape = service.createShape(
      routed,
      DesignRouteShape{.layer = m1,
                       .geometry = DesignRouteSegment{.begin = {.position = {0, 0}}, .end = {.position = {20, 0}}}});

  RecordingObserver observer;
  context.addObserver(observer);
  const std::vector<RouteShape> replacement{
      RouteSegment{.layer = m1, .begin = {20, 0}, .end = {40, 0}},
      RoutePatch{.layer = m1, .rectangle = {4, 3, 3, 8}}};
  EXPECT_THROW((void) service.replaceRouted(net, replacement), std::invalid_argument);

  ASSERT_EQ(observer.events.size(), 1u);
  EXPECT_TRUE(observer.events.front().before);
  EXPECT_TRUE(service.contains(fixed));
  EXPECT_TRUE(service.contains(routed));
  ASSERT_EQ(design.routingStorage().shapeIds(routed).size(), 1u);
  EXPECT_EQ(design.routingStorage().shapeIds(routed).front(), old_shape);
  EXPECT_TRUE(service.contains(old_shape));
}

TEST_F(RoutingServiceTest, ReplacesOnlyRoutedWiresAndPublishesOneLogicalChange)
{
  RoutingService service{context};
  const auto fixed = service.createWire(DesignWire{.net = net, .status = DesignWireStatus::kFixed});
  static_cast<void>(service.createShape(
      fixed,
      DesignRouteShape{.layer = m1,
                       .geometry = DesignRouteSegment{.begin = {.position = {0, 10}}, .end = {.position = {20, 10}}}}));
  const auto routed = service.createWire(DesignWire{.net = net, .status = DesignWireStatus::kRouted});
  static_cast<void>(service.createShape(
      routed,
      DesignRouteShape{.layer = m1,
                       .geometry = DesignRouteSegment{.begin = {.position = {0, 0}}, .end = {.position = {20, 0}}}}));

  RecordingObserver observer;
  context.addObserver(observer);
  const std::vector<RouteShape> replacement{RouteSegment{.layer = m1, .begin = {20, 0}, .end = {80, 0}}};
  const auto replacement_wire = service.replaceRouted(net, replacement);

  ASSERT_TRUE(replacement_wire);
  EXPECT_FALSE(service.contains(routed));
  EXPECT_TRUE(service.contains(fixed));
  EXPECT_EQ(service.wire(fixed).status, DesignWireStatus::kFixed);
  ASSERT_EQ(observer.events.size(), 2u);
  EXPECT_TRUE(observer.events.front().before);
  EXPECT_FALSE(observer.events.back().before);
  EXPECT_EQ(observer.events.back().nets, (std::vector<DesignNetId>{net}));

  const auto snapshot = service.snapshot(net);
  ASSERT_EQ(snapshot.wires.size(), 2u);
  EXPECT_EQ(snapshot.wires[0].wire, fixed);
  EXPECT_EQ(snapshot.wires[0].status, DesignWireStatus::kFixed);
  EXPECT_EQ(snapshot.wires[1].wire, replacement_wire);
  EXPECT_EQ(snapshot.wires[1].status, DesignWireStatus::kRouted);
}

TEST_F(RoutingServiceTest, GuideStageReplacesDependentAssignmentTogetherAndPreservesOnFailure)
{
  RoutingService service{context};
  service.replaceGuideStage(net, std::vector<DesignRouteGuide>{{.box = {0, 0, 20, 20}, .layer = m1}},
                           {{.layer = m1, .box = {0, 10, 20, 10}}});
  const auto old_guide = service.guides(net).front();
  const auto old_assignment = service.trackAssignments(net).front();
  const auto revision = context.revision();
  EXPECT_THROW(service.replaceGuideStage(net,
                                         std::vector<DesignRouteGuide>{{.box = {30, 30, 50, 50}, .layer = m1}},
                                         {{.layer = m1, .box = {10, 0, 0, 0}}}), std::invalid_argument);
  EXPECT_EQ(context.revision(), revision);
  EXPECT_EQ(service.guides(net).front(), old_guide);
  EXPECT_EQ(service.trackAssignments(net).front(), old_assignment);

  RecordingObserver observer;
  context.addObserver(observer);
  service.replaceGuideStage(net, std::vector<DesignRouteGuide>{{.box = {30, 30, 50, 50}, .layer = m1}},
                           {{.layer = m1, .box = {30, 40, 50, 40}}});
  EXPECT_EQ(context.revision(), revision + 1u);
  ASSERT_EQ(observer.events.size(), 2u);
  EXPECT_EQ(service.guides(net).front().box, (Rect{30, 30, 50, 50}));
  EXPECT_EQ(service.trackAssignments(net).front().box, (Rect{30, 40, 50, 40}));
  const auto preserved_guide = service.guides(net).front();
  service.replaceGuideStage(net, std::nullopt, {{.layer = m1, .box = {40, 40, 50, 40}}});
  EXPECT_EQ(service.guides(net).front(), preserved_guide);
  service.replaceGuides(net, {{.box = {0, 0, 20, 20}, .layer = m1}});
  EXPECT_FALSE(service.hasTrackAssignments(net));
}

TEST_F(RoutingServiceTest, MultiNetResultsRetireOnlyExplicitRoutedOutputsAndNotifyOnce)
{
  RoutingService service{context};
  const auto clear_net = design.netlistStorage().createNet(DesignNet{.name = "clear"});
  const auto skipped_net = design.netlistStorage().createNet(DesignNet{.name = "skipped"});
  const auto failed_net = design.netlistStorage().createNet(DesignNet{.name = "failed"});
  const auto untouched_net = design.netlistStorage().createNet(DesignNet{.name = "untouched"});
  const auto special_net = design.netlistStorage().createSpecialNet(DesignNet{.name = "VDD"});
  const auto routed = service.createWire(DesignWire{.net = net});
  const auto fixed = service.createWire(DesignWire{.net = net, .status = DesignWireStatus::kFixed});
  const auto cover = service.createWire(DesignWire{.net = net, .status = DesignWireStatus::kCover});
  const auto cleared = service.createWire(DesignWire{.net = clear_net});
  const auto skipped = service.createWire(DesignWire{.net = skipped_net});
  const auto failed = service.createWire(DesignWire{.net = failed_net});
  const auto untouched = service.createWire(DesignWire{.net = untouched_net});
  const auto special = service.createWire(DesignWire{.net = special_net});
  const std::vector<DesignRouteShape> shapes{{.layer = m1, .flags = DesignWirePathFlag::kHasMask, .source_path = 12u,
       .geometry = DesignRouteSegment{.begin = {.position = {0, 0}}, .end = {.position = {20, 0}}}}};
  const std::vector<std::optional<DesignRouteShapeAttributes>> attributes{DesignRouteShapeAttributes{.mask = 2u}};
  const std::vector<RoutedNetResult> results{
      {.net = net, .outcome = RoutedResultOutcome::kReplace, .shapes = shapes, .attributes = attributes},
      {.net = clear_net, .outcome = RoutedResultOutcome::kClear},
      {.net = skipped_net, .outcome = RoutedResultOutcome::kSkipped},
      {.net = failed_net, .outcome = RoutedResultOutcome::kFailed}};
  RecordingObserver observer;
  context.addObserver(observer);
  const auto revision = context.revision();
  const auto replacements = service.commitRoutedResults(results);
  ASSERT_EQ(replacements.size(), results.size());
  EXPECT_TRUE(replacements.front());
  EXPECT_FALSE(replacements[1]);
  EXPECT_FALSE(service.contains(routed));
  EXPECT_FALSE(service.contains(cleared));
  for (const auto wire : {fixed, cover, skipped, failed, untouched, special}) EXPECT_TRUE(service.contains(wire));
  EXPECT_EQ(service.shape(design.routingStorage().shapeIds(replacements.front()).front()).source_path, 12u);
  ASSERT_NE(service.shapeAttributes(design.routingStorage().shapeIds(replacements.front()).front()), nullptr);
  EXPECT_EQ(service.shapeAttributes(design.routingStorage().shapeIds(replacements.front()).front())->mask, 2u);
  EXPECT_EQ(context.revision(), revision + 1u);
  ASSERT_EQ(observer.events.size(), 2u);
  EXPECT_EQ(observer.events.back().nets, (std::vector<DesignNetId>{net, clear_net}));
}

TEST_F(RoutingServiceTest, MultiNetStageFailureLeavesEveryOldRouteAndNoCommittedChange)
{
  RoutingService service{context};
  const auto other_net = design.netlistStorage().createNet(DesignNet{.name = "other"});
  const auto old_first = service.createWire(DesignWire{.net = net});
  const auto old_second = service.createWire(DesignWire{.net = other_net});
  const std::vector<DesignRouteShape> valid{{.layer = m1,
      .geometry = DesignRouteSegment{.begin = {.position = {0, 0}}, .end = {.position = {20, 0}}}}};
  const std::vector<DesignRouteShape> invalid{{.layer = m1,
      .geometry = DesignRoutePatch{.anchor = {.position = {10, 0}}, .rectangle = {10, 0, 0, 10}}}};
  const std::vector<RoutedNetResult> results{
      {.net = net, .outcome = RoutedResultOutcome::kReplace, .shapes = valid},
      {.net = other_net, .outcome = RoutedResultOutcome::kReplace, .shapes = invalid}};
  RecordingObserver observer;
  context.addObserver(observer);
  const auto revision = context.revision();
  EXPECT_THROW((void)service.commitRoutedResults(results), std::invalid_argument);
  EXPECT_TRUE(observer.events.empty());
  EXPECT_EQ(context.revision(), revision);
  ASSERT_EQ(design.routingStorage().wireIds(net).size(), 1u);
  ASSERT_EQ(design.routingStorage().wireIds(other_net).size(), 1u);
  EXPECT_EQ(design.routingStorage().wireIds(net).front(), old_first);
  EXPECT_EQ(design.routingStorage().wireIds(other_net).front(), old_second);
  EXPECT_THROW((void)service.commitRoutedResults(std::vector<RoutedNetResult>{
      {.net = net, .outcome = RoutedResultOutcome::kReplace}}), std::invalid_argument);
  EXPECT_TRUE(service.contains(old_first));
}

TEST_F(RoutingServiceTest, RoutedResultValidationPrecedesPublishingAndPreservesResultOrder)
{
  RoutingService service{context};
  const auto other = design.netlistStorage().createNet({.name = "other"});
  const auto special = design.netlistStorage().createSpecialNet({.name = "VDD"});
  const auto fixed = service.createWire({.net = net, .status = DesignWireStatus::kFixed});
  const std::array shapes{DesignRouteShape{.layer = m1, .geometry = DesignRouteSegment{{{0, 0}}, {{20, 0}}}}};
  const std::array<std::optional<DesignRouteShapeAttributes>, 2> attributes{};
  const RoutedNetResult replace{.net = net, .outcome = RoutedResultOutcome::kReplace, .shapes = shapes};
  RecordingObserver observer;
  context.addObserver(observer);
  const auto reject = [&](RoutedNetResult invalid) {
    EXPECT_THROW((void) service.commitRoutedResults(std::array{replace, invalid}), std::invalid_argument);
    EXPECT_TRUE(observer.events.empty());
    EXPECT_TRUE(service.contains(fixed));
    EXPECT_EQ(design.routingStorage().wireCount(), 1u);
  };
  reject(replace);
  reject({.net = special, .outcome = RoutedResultOutcome::kClear});
  reject({.net = other, .outcome = RoutedResultOutcome::kClear, .shapes = shapes});
  reject({.net = other, .outcome = RoutedResultOutcome::kReplace, .shapes = shapes, .attributes = attributes});
  reject({.net = other, .outcome = static_cast<RoutedResultOutcome>(255)});
  auto owned = shapes;
  owned.front().wire = fixed;
  reject({.net = other, .outcome = RoutedResultOutcome::kReplace, .shapes = owned});
  EXPECT_THROW((void) service.snapshot({}), std::out_of_range);
  EXPECT_THROW((void) service.snapshot(special), std::invalid_argument);
  const RoutedNetResult preserve{.net = net, .outcome = RoutedResultOutcome::kPreserve};
  const RoutedNetResult clear{.net = other, .outcome = RoutedResultOutcome::kClear};
  EXPECT_EQ(service.commitRoutedResults(std::array{preserve, clear}), std::vector<DesignWireId>(2));
  EXPECT_TRUE(observer.events.empty());
  const auto result = service.commitRoutedResults(std::array{clear, replace});
  ASSERT_EQ(result.size(), 2u);
  EXPECT_FALSE(result.front());
  EXPECT_TRUE(service.contains(result.back()));
  ASSERT_EQ(observer.events.size(), 2u);
  EXPECT_EQ(observer.events.back().nets, std::vector<DesignNetId>{net});
}

void rejectSecondWire(unsigned& count)
{
  if (++count == 2) throw std::runtime_error("failed second staged wire");
}

TEST_F(RoutingServiceTest, SecondWireConstructionFailureReleasesStagedWireAndKeepsBothOldRoutes)
{
  RoutingService service{context};
  const auto other = design.netlistStorage().createNet({.name = "other"});
  const auto first = service.createWire({.net = net});
  const auto second = service.createWire({.net = other});
  const std::array shapes{DesignRouteShape{.layer = m1, .geometry = DesignRouteSegment{{{0, 0}}, {{20, 0}}}}};
  const std::array results{RoutedNetResult{.net = net, .outcome = RoutedResultOutcome::kReplace, .shapes = shapes},
                           RoutedNetResult{.net = other, .outcome = RoutedResultOutcome::kReplace, .shapes = shapes}};
  unsigned count = 0;
  auto& registry = design.designRegistry().registry();
  const auto revision = context.revision();
  {
    entt::scoped_connection failure{registry.on_construct<DesignWire>().connect<&rejectSecondWire>(count)};
    EXPECT_THROW((void) service.commitRoutedResults(results), std::runtime_error);
  }
  EXPECT_EQ(count, 2u);
  EXPECT_EQ(context.revision(), revision);
  EXPECT_EQ(design.routingStorage().wireCount(), 2u);
  EXPECT_EQ(design.routingStorage().wires(net), std::vector<DesignWireId>{first});
  EXPECT_EQ(design.routingStorage().wires(other), std::vector<DesignWireId>{second});
  EXPECT_EQ(service.commitRoutedResults(results).size(), 2u);
  EXPECT_FALSE(service.contains(first));
  EXPECT_FALSE(service.contains(second));
}

TEST_F(RoutingServiceTest, StreamStagesBorrowedShapesAndRollsBackOnProducerFailure)
{
  RoutingService service{context};
  const auto other_net = design.netlistStorage().createNet(DesignNet{.name = "other"});
  const auto old_first = service.createWire(DesignWire{.net = net});
  const auto old_second = service.createWire(DesignWire{.net = other_net});
  RecordingObserver observer;
  context.addObserver(observer);
  const auto revision = context.revision();
  const auto initial_epoch = design.routingStorage().geometryEpoch();
  bool fail = true;
  const auto produce = [&](const RoutingService::RoutedResultSink& emit) {
    DesignRouteShape scratch{.layer = m1,
        .geometry = DesignRouteSegment{.begin = {.position = {0, 0}}, .end = {.position = {20, 0}}}};
    emit({.net = net, .outcome = RoutedResultOutcome::kReplace, .shapes = {&scratch, 1}});
    std::get<DesignRouteSegment>(scratch.geometry).end.position.x = 40;
    emit({.net = other_net, .outcome = RoutedResultOutcome::kReplace, .shapes = {&scratch, 1}});
    if (fail) throw std::runtime_error("producer failed after staging");
  };

  EXPECT_THROW((void)service.commitRoutedResults(2, produce), std::runtime_error);
  EXPECT_TRUE(observer.events.empty());
  EXPECT_EQ(context.revision(), revision);
  EXPECT_EQ(design.routingStorage().geometryEpoch(), initial_epoch);
  EXPECT_TRUE(std::ranges::equal(design.routingStorage().wireIds(net), std::array{old_first}));
  EXPECT_TRUE(std::ranges::equal(design.routingStorage().wireIds(other_net), std::array{old_second}));

  fail = false;
  const auto replacements = service.commitRoutedResults(2, produce);
  ASSERT_EQ(replacements.size(), 2u);
  EXPECT_FALSE(service.contains(old_first));
  EXPECT_FALSE(service.contains(old_second));
  for (std::size_t index = 0; index < replacements.size(); ++index) {
    const auto shapes = design.routingStorage().shapeIds(replacements[index]);
    ASSERT_EQ(shapes.size(), 1u);
    EXPECT_EQ(std::get<DesignRouteSegment>(service.shape(shapes.front()).geometry).end.position.x, (index == 0 ? 20 : 40));
  }
  EXPECT_EQ(context.revision(), revision + 1u);
  ASSERT_EQ(observer.events.size(), 2u);
  EXPECT_TRUE(observer.events.front().before);
  EXPECT_FALSE(observer.events.back().before);
  EXPECT_EQ(observer.events.back().nets, (std::vector<DesignNetId>{net, other_net}));
}

}  // namespace
}  // namespace eccdb

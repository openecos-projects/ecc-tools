// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences; Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

#include <array>
#include <vector>

#include "DesignTestFixture.h"
#include "context/DatabaseContext.h"
#include "floorplan/FloorplanService.h"

namespace eccdb {
namespace {

class ChangeRecorder final : public DatabaseObserver
{
 public:
  void afterChange(const DatabaseChange& change) noexcept override
  {
    domains.push_back(change.domains);
    geometry_replacements.emplace_back(change.geometry_replacements.begin(), change.geometry_replacements.end());
  }

  std::vector<DatabaseChangeDomain> domains;
  std::vector<std::vector<GeometryOwner>> geometry_replacements;
};

TEST_F(DesignStorageTest, FloorplanServiceUpdatesDieAndCoreAreasAsOneGeometryChangeEach)
{
  DatabaseContext context{design};
  ChangeRecorder changes;
  context.addObserver(changes);
  FloorplanService service{context};

  service.setDieArea(DesignDieArea{.boundary = {{0, 0}, {1000, 0}, {1000, 800}, {0, 800}}});
  EXPECT_EQ(design.globalStorage().dieBounds(), (Rect{0, 0, 1000, 800}));
  ASSERT_EQ(changes.domains.size(), 1u);
  EXPECT_TRUE(includes(changes.domains.back(), DatabaseChangeDomain::kFloorplan));
  EXPECT_TRUE(includes(changes.domains.back(), DatabaseChangeDomain::kGeometry));

  service.setCoreArea(DesignCoreArea{.boundary = {{100, 100}, {900, 100}, {900, 700}, {100, 700}}});
  EXPECT_EQ(design.floorplanStorage().coreBounds(), (Rect{100, 100, 900, 700}));
  ASSERT_EQ(changes.domains.size(), 2u);
  EXPECT_TRUE(includes(changes.domains.back(), DatabaseChangeDomain::kFloorplan));
  EXPECT_TRUE(includes(changes.domains.back(), DatabaseChangeDomain::kGeometry));
}

TEST_F(DesignStorageTest, FloorplanServiceReplacesRowsWithoutDestroyingSameNameIds)
{
  DatabaseContext context{design};
  ChangeRecorder changes;
  context.addObserver(changes);
  FloorplanService service{context};

  const auto old = service.createRow(DesignRow{.name = "ROW0", .site = site, .origin = {0, 0}});
  const auto old_value = design.floorplanStorage().row(old);

  EXPECT_THROW((void) service.replaceRows({DesignRow{.name = "DUP", .site = site}, DesignRow{.name = "DUP", .site = site}}),
               std::invalid_argument);
  ASSERT_EQ(design.floorplanStorage().rows(), (std::vector<DesignRowId>{old}));
  EXPECT_EQ(design.floorplanStorage().row(old).origin, old_value.origin);

  const auto ids = service.replaceRows(
      {DesignRow{.name = "ROW0", .site = site, .origin = {100, 0}}, DesignRow{.name = "ROW1", .site = site, .origin = {200, 0}}});
  ASSERT_EQ(ids.size(), 2u);
  EXPECT_EQ(ids[0], old);
  EXPECT_EQ(design.floorplanStorage().row(old).origin, (Point{100, 0}));
  EXPECT_TRUE(design.floorplanStorage().contains(ids[1]));
  EXPECT_EQ(design.floorplanStorage().rowCount(), 2u);
  ASSERT_FALSE(changes.domains.empty());
  EXPECT_TRUE(includes(changes.domains.back(), DatabaseChangeDomain::kFloorplan));
}

TEST_F(DesignStorageTest, FloorplanServiceStagesTrackAndGCellReplacementBeforeRemovingOldCollections)
{
  DatabaseContext context{design};
  FloorplanService service{context};
  const auto old_track = service.createTrackGrid(
      DesignTrackGrid{.axis = DesignAxis::kX, .start = 0, .track_count = 2, .step = 20, .layers = {routing_layer}});
  const auto old_gcell = service.createGCellGrid(DesignGCellGrid{.axis = DesignAxis::kY, .start = 0, .line_count = 2, .step = 40});

  EXPECT_THROW((void) service.replaceTrackGrids({DesignTrackGrid{.axis = DesignAxis::kX, .track_count = 0, .step = 20}}),
               std::invalid_argument);
  EXPECT_TRUE(design.floorplanStorage().contains(old_track));
  EXPECT_THROW((void) service.replaceGCellGrids({DesignGCellGrid{.axis = DesignAxis::kY, .line_count = 0, .step = 40}}),
               std::invalid_argument);
  EXPECT_TRUE(design.floorplanStorage().contains(old_gcell));

  const auto tracks = service.replaceTrackGrids(
      {DesignTrackGrid{.axis = DesignAxis::kY, .start = 10, .track_count = 3, .step = 30, .layers = {routing_layer}}});
  const auto gcells = service.replaceGCellGrids({DesignGCellGrid{.axis = DesignAxis::kX, .start = 10, .line_count = 3, .step = 50}});
  ASSERT_EQ(tracks.size(), 1u);
  ASSERT_EQ(gcells.size(), 1u);
  EXPECT_FALSE(design.floorplanStorage().contains(old_track));
  EXPECT_FALSE(design.floorplanStorage().contains(old_gcell));
  EXPECT_TRUE(design.floorplanStorage().contains(tracks.front()));
  EXPECT_TRUE(design.floorplanStorage().contains(gcells.front()));
}

TEST_F(DesignStorageTest, SingleRowAndGridEditsPublishOnlySuccessfulMutations)
{
  DatabaseContext context{design};
  ChangeRecorder changes;
  context.addObserver(changes);
  FloorplanService service{context};
  auto& floorplan = design.floorplanStorage();
  const auto row = service.createRow({.name = "ROW", .site = site});
  const auto gcell = service.createGCellGrid({.axis = DesignAxis::kX, .line_count = 2, .step = 10});
  const auto track = service.createTrackGrid({.axis = DesignAxis::kY, .track_count = 3, .step = 20, .layers = {routing_layer}});
  const auto revision = context.revision();
  service.updateRow(row, {.name = "RENAMED", .site = site, .origin = {30, 40}});
  service.updateGCellGrid(gcell, {.axis = DesignAxis::kX, .start = 1, .line_count = 3, .step = 10});
  EXPECT_EQ(floorplan.row(row).origin, (Point{30, 40}));
  EXPECT_EQ(floorplan.gcellGrid(gcell).line_count, 3u);
  EXPECT_TRUE(includes(changes.domains.back(), DatabaseChangeDomain::kFloorplan));
  EXPECT_FALSE(includes(changes.domains.back(), DatabaseChangeDomain::kRouting));

  const auto net = design.netlistStorage().createNet({.name = "N"});
  auto& guides = design.guideStorage();
  guides.replaceTrackAssignments(net, {{.layer = routing_layer, .box = {0, 20, 100, 20}}});
  EXPECT_THROW(service.updateTrackGrid(track, {.track_count = 0}), std::invalid_argument);
  EXPECT_TRUE(guides.hasTrackAssignments(net));
  service.updateTrackGrid(track, {.axis = DesignAxis::kY, .start = 5, .track_count = 3, .step = 20, .layers = {routing_layer}});
  EXPECT_EQ(floorplan.trackGrid(track).start, 5);
  EXPECT_FALSE(guides.hasTrackAssignments(net));
  EXPECT_TRUE(includes(changes.domains.back(), DatabaseChangeDomain::kRouting));
  EXPECT_EQ(changes.geometry_replacements.back(), std::vector<GeometryOwner>{designTrackAssignmentOwner(net)});
  EXPECT_EQ(context.revision(), revision + 3);

  EXPECT_TRUE(service.destroyRow(row));
  EXPECT_TRUE(service.destroyGCellGrid(gcell));
  EXPECT_TRUE(service.destroyTrackGrid(track));
  EXPECT_FALSE(service.destroyRow(row));
  EXPECT_FALSE(service.destroyGCellGrid(gcell));
  EXPECT_FALSE(service.destroyTrackGrid(track));
  EXPECT_EQ(context.revision(), revision + 6);
  EXPECT_TRUE(floorplan.rows().empty());
  EXPECT_TRUE(floorplan.gcellGrids().empty());
  EXPECT_TRUE(floorplan.trackGridsForLayer(routing_layer).empty());
}

TEST_F(DesignStorageTest, RouteHaloRejectsInvalidDistanceAndClearsIndependentlyOfPlacementHalo)
{
  DatabaseContext context{design};
  ChangeRecorder changes;
  context.addObserver(changes);
  FloorplanService service{context};
  auto& netlist = design.netlistStorage();
  const auto instance = netlist.createInstance(createInstance("u1"));
  service.setInstanceHalo(instance, {.left = 8}, false);
  service.setInstanceRouteHalo(instance, {12, routing_layer, routing_layer});
  EXPECT_TRUE(includes(changes.domains.back(), DatabaseChangeDomain::kRouting));
  EXPECT_NE(netlist.instance(instance).flags & DesignInstanceFlag::kHasRouteHalo, 0u);
  EXPECT_THROW(service.setInstanceRouteHalo(instance, {-1, routing_layer, routing_layer}), std::invalid_argument);
  EXPECT_EQ(netlist.instance(instance).route_halo.distance, 12);
  service.clearInstanceRouteHalo(instance);
  const auto& cleared = netlist.instance(instance);
  EXPECT_EQ(cleared.flags & DesignInstanceFlag::kHasRouteHalo, 0u);
  EXPECT_FALSE(cleared.route_halo.min_layer);
  EXPECT_FALSE(cleared.route_halo.max_layer);
  EXPECT_EQ(cleared.halo.left, 8);
  EXPECT_NE(cleared.flags & DesignInstanceFlag::kHasHalo, 0u);
  EXPECT_EQ(changes.domains.size(), 3u);
}

TEST_F(DesignStorageTest, FloorplanServicePlacementPreservesBlockPinPayloadAndInvalidatesPinAccess)
{
  DatabaseContext context{design};
  FloorplanService service{context};
  auto& netlist = design.netlistStorage();
  const auto term = netlist.createBlockTerm(
      DesignBlockTerm{.name = "IN"},
      {DesignBlockPin{.flags = DesignBlockPinFlag::kExplicit,
                           .rectangles = {{.layer = layer,
                                           .rectangle = {1, 2, 11, 12},
                                           .flags = DesignPinShapeFlag::kHasMask,
                                           .mask = 2}}}});
  const auto pin = netlist.blockPins(term).front();
  design.pinAccessStorage().setBlockPinCandidateGroup(
      pin, 7u, {DesignPinAccessPoint{.point = {4, 5}, .layer = routing_layer}});
  const auto epoch = design.routingStorage().geometryEpoch();

  service.placeBlockPin(pin, {100, 200}, DesignOrientation::kFS, DesignPlacementStatus::kFixed);

  const auto& placed = netlist.blockPin(pin);
  EXPECT_EQ(placed.origin, (Point{100, 200}));
  EXPECT_EQ(placed.orientation, DesignOrientation::kFS);
  EXPECT_EQ(placed.placement_status, DesignPlacementStatus::kFixed);
  EXPECT_NE(placed.flags & DesignBlockPinFlag::kHasPlacement, 0u);
  ASSERT_EQ(placed.rectangles.size(), 1u);
  const auto& rectangle = placed.rectangles.front();
  EXPECT_EQ(rectangle.layer, layer);
  EXPECT_EQ(rectangle.rectangle, (Rect{1, 2, 11, 12}));
  EXPECT_EQ(rectangle.mask, 2u);
  EXPECT_TRUE(design.pinAccessStorage().blockPinCandidateGroups(pin).empty());
  EXPECT_GT(design.routingStorage().geometryEpoch(), epoch);
}

TEST_F(DesignStorageTest, FloorplanServiceCreatesAndUpdatesPhysicalPortsWithoutChangingConnectedBlockTerm)
{
  DatabaseContext context{design};
  ChangeRecorder changes;
  context.addObserver(changes);
  FloorplanService service{context};
  auto& netlist = design.netlistStorage();
  const auto net = netlist.createNet(DesignNet{.name = "N"});
  const auto term = netlist.createBlockTerm(
      DesignBlockTerm{.name = "IO"},
      {DesignBlockPin{.flags = DesignBlockPinFlag::kExplicit,
                           .rectangles = {{.layer = layer, .rectangle = {0, 0, 10, 10}}}}});
  netlist.connect(term, net);
  const auto original = netlist.blockPins(term).front();
  const auto revision = context.revision();

  const auto port = service.createBlockPin(
      term,
      DesignBlockPin{.flags = DesignBlockPinFlag::kExplicit,
                          .rectangles = {{.layer = layer, .rectangle = {20, 0, 30, 10}},
                                         {.layer = layer, .rectangle = {32, 0, 42, 10}}},
                          .polygons = {{.layer = layer, .points = {{20, 20}, {30, 20}, {25, 30}}}},
                          .vias = {{.tech_via = tech_via, .origin = {25, 5}}}});

  EXPECT_EQ(context.revision(), revision + 1u);
  ASSERT_EQ(changes.domains.size(), 1u);
  EXPECT_TRUE(includes(changes.domains.back(), DatabaseChangeDomain::kFloorplan));
  EXPECT_TRUE(includes(changes.domains.back(), DatabaseChangeDomain::kGeometry));
  EXPECT_TRUE(includes(changes.domains.back(), DatabaseChangeDomain::kPinAccess));
  EXPECT_EQ(netlist.blockTerm(term).net, net);
  EXPECT_EQ((std::vector<DesignBlockTermId>{netlist.blockTerms(net).begin(), netlist.blockTerms(net).end()}),
            (std::vector<DesignBlockTermId>{term}));
  EXPECT_EQ((std::vector<DesignBlockPinId>{netlist.blockPins(term).begin(), netlist.blockPins(term).end()}),
            (std::vector<DesignBlockPinId>{original, port}));
  const auto& stored = netlist.blockPin(port);
  ASSERT_EQ(stored.rectangles.size(), 2u);
  ASSERT_EQ(stored.polygons.size(), 1u);
  ASSERT_EQ(stored.vias.size(), 1u);
  EXPECT_EQ(stored.rectangles[0].rectangle, (Rect{20, 0, 30, 10}));
  EXPECT_EQ(stored.rectangles[1].rectangle, (Rect{32, 0, 42, 10}));
  EXPECT_EQ(stored.polygons.front().points, (std::vector<Point>{{20, 20}, {30, 20}, {25, 30}}));
  EXPECT_EQ(stored.vias.front().tech_via, tech_via);

  design.pinAccessStorage().setBlockPinCandidateGroup(
      port, 2u, {DesignPinAccessPoint{.point = {24, 5}, .layer = routing_layer}});
  service.updateBlockPin(port,
                         DesignBlockPin{.flags = DesignBlockPinFlag::kExplicit,
                                             .rectangles = {{.layer = layer, .rectangle = {50, 0, 60, 10}}}});
  EXPECT_TRUE(netlist.contains(port));
  EXPECT_EQ(netlist.blockTerm(term).net, net);
  EXPECT_EQ((std::vector<DesignBlockPinId>{netlist.blockPins(term).begin(), netlist.blockPins(term).end()}),
            (std::vector<DesignBlockPinId>{original, port}));
  ASSERT_EQ(netlist.blockPin(port).rectangles.size(), 1u);
  EXPECT_EQ(netlist.blockPin(port).rectangles.front().rectangle, (Rect{50, 0, 60, 10}));
  EXPECT_TRUE(design.pinAccessStorage().blockPinCandidateGroups(port).empty());
  EXPECT_EQ(context.revision(), revision + 2u);
  ASSERT_EQ(changes.domains.size(), 2u);

  EXPECT_TRUE(service.destroyBlockPin(port));
  EXPECT_FALSE(netlist.contains(port));
  EXPECT_EQ((std::vector<DesignBlockPinId>{netlist.blockPins(term).begin(), netlist.blockPins(term).end()}),
            (std::vector<DesignBlockPinId>{original}));
  EXPECT_EQ(netlist.blockTerm(term).net, net);
  EXPECT_EQ(context.revision(), revision + 3u);
  ASSERT_EQ(changes.domains.size(), 3u);
  EXPECT_FALSE(service.destroyBlockPin(port));
  EXPECT_EQ(context.revision(), revision + 3u);
  ASSERT_EQ(changes.domains.size(), 3u);
}

TEST_F(DesignStorageTest, FloorplanServiceConvertsImplicitPortToExplicitPortsWithoutDisconnectingBlockTerm)
{
  DatabaseContext context{design};
  ChangeRecorder changes;
  context.addObserver(changes);
  FloorplanService service{context};
  auto& netlist = design.netlistStorage();
  const auto net = netlist.createNet(DesignNet{.name = "N"});
  const auto term = netlist.createBlockTerm(
      DesignBlockTerm{.name = "IN"},
      {DesignBlockPin{.rectangles = {{.layer = layer, .rectangle = {0, 0, 10, 10}}}}});
  netlist.connect(term, net);
  const auto implicit = netlist.blockPins(term).front();
  const auto revision = context.revision();

  const auto ports = service.replaceAllBlockPinPorts(
      term,
      {DesignBlockPin{.flags = DesignBlockPinFlag::kExplicit,
                           .rectangles = {{.layer = layer, .rectangle = {100, 0, 110, 10}}}},
       DesignBlockPin{.flags = DesignBlockPinFlag::kExplicit,
                           .rectangles = {{.layer = layer, .rectangle = {120, 0, 130, 10}}}}});

  ASSERT_EQ(ports.size(), 2u);
  EXPECT_FALSE(netlist.contains(implicit));
  EXPECT_EQ((std::vector<DesignBlockPinId>{netlist.blockPins(term).begin(), netlist.blockPins(term).end()}), ports);
  EXPECT_EQ(netlist.blockTerm(term).net, net);
  EXPECT_EQ((std::vector<DesignBlockTermId>{netlist.blockTerms(net).begin(), netlist.blockTerms(net).end()}),
            (std::vector<DesignBlockTermId>{term}));
  for (const auto port : ports) {
    EXPECT_NE(netlist.blockPin(port).flags & DesignBlockPinFlag::kExplicit, 0u);
  }
  EXPECT_EQ(context.revision(), revision + 1u);
  ASSERT_EQ(changes.domains.size(), 1u);
  EXPECT_TRUE(includes(changes.domains.front(), DatabaseChangeDomain::kFloorplan));
  EXPECT_TRUE(includes(changes.domains.front(), DatabaseChangeDomain::kGeometry));
  EXPECT_TRUE(includes(changes.domains.front(), DatabaseChangeDomain::kPinAccess));
  ASSERT_EQ(changes.geometry_replacements.front(), (std::vector<GeometryOwner>{designBlockPinOwner(implicit)}));
}

TEST_F(DesignStorageTest, FloorplanServiceReplacesOnlySelectedPortsAndReleasesTheirGeometry)
{
  DatabaseContext context{design};
  FloorplanService service{context};
  auto& netlist = design.netlistStorage();
  const auto net = netlist.createNet(DesignNet{.name = "N"});
  const auto term = netlist.createBlockTerm(
      DesignBlockTerm{.name = "IO"},
      {DesignBlockPin{.flags = DesignBlockPinFlag::kExplicit,
                           .rectangles = {{.layer = layer, .rectangle = {0, 0, 10, 10}}}},
       DesignBlockPin{.flags = DesignBlockPinFlag::kExplicit,
                           .rectangles = {{.layer = layer, .rectangle = {20, 0, 30, 10}},
                                          {.layer = layer, .rectangle = {32, 0, 42, 10}}}},
       DesignBlockPin{.flags = DesignBlockPinFlag::kExplicit,
                           .rectangles = {{.layer = layer, .rectangle = {50, 0, 60, 10}}}}});
  netlist.connect(term, net);
  const auto original_ports = netlist.blockPins(term);
  ASSERT_EQ(original_ports.size(), 3u);
  const auto first = original_ports[0];
  const auto replaced = original_ports[1];
  const auto last = original_ports[2];
  const auto first_shape = netlist.blockPin(first).rectangles.front();
  design.pinAccessStorage().setBlockPinCandidateGroup(
      first, 1u, {DesignPinAccessPoint{.point = {5, 5}, .layer = routing_layer}});
  design.pinAccessStorage().setBlockPinCandidateGroup(
      replaced, 1u, {DesignPinAccessPoint{.point = {25, 5}, .layer = routing_layer}});

  const auto new_ports = service.replaceSelectedBlockPinPorts(
      term, std::array{replaced},
      {DesignBlockPin{.flags = DesignBlockPinFlag::kExplicit,
                           .rectangles = {{.layer = layer, .rectangle = {70, 0, 80, 10}}}}});

  ASSERT_EQ(new_ports.size(), 1u);
  const auto replacement = new_ports.front();
  EXPECT_EQ((std::vector<DesignBlockPinId>{netlist.blockPins(term).begin(), netlist.blockPins(term).end()}),
            (std::vector<DesignBlockPinId>{first, replacement, last}));
  EXPECT_TRUE(netlist.contains(first));
  EXPECT_TRUE(netlist.contains(last));
  EXPECT_FALSE(netlist.contains(replaced));
  EXPECT_EQ(netlist.blockPin(first).rectangles.front(), first_shape);
  EXPECT_EQ(netlist.blockTerm(term).net, net);
  EXPECT_FALSE(design.pinAccessStorage().blockPinCandidateGroups(first).empty());
  EXPECT_EQ(netlist.blockPin(replacement).rectangles.front().rectangle, (Rect{70, 0, 80, 10}));
  EXPECT_NO_THROW(design.routingStorage().validateRestoredRoutingState());
}

TEST_F(DesignStorageTest, FloorplanServiceDoesNotNotifyOrRetirePortsWhenReplacementValidationFails)
{
  DatabaseContext context{design};
  ChangeRecorder changes;
  context.addObserver(changes);
  FloorplanService service{context};
  auto& netlist = design.netlistStorage();
  const auto net = netlist.createNet(DesignNet{.name = "N"});
  const auto term = netlist.createBlockTerm(
      DesignBlockTerm{.name = "IN"},
      {DesignBlockPin{.rectangles = {{.layer = layer, .rectangle = {0, 0, 10, 10}}}}});
  netlist.connect(term, net);
  const auto implicit = netlist.blockPins(term).front();
  const auto old_shape = netlist.blockPin(implicit).rectangles.front();
  const auto revision = context.revision();

  // Adding an explicit PORT beside an implicit physical pin is invalid. The
  // storage must reject the final relation before retiring the existing port.
  EXPECT_THROW((void) service.replaceSelectedBlockPinPorts(
                   term, {},
                   {DesignBlockPin{.flags = DesignBlockPinFlag::kExplicit,
                                        .rectangles = {{.layer = layer, .rectangle = {20, 0, 30, 10}}}}}),
               std::invalid_argument);

  EXPECT_EQ(context.revision(), revision);
  EXPECT_TRUE(changes.domains.empty());
  EXPECT_TRUE(netlist.contains(implicit));
  EXPECT_EQ((std::vector<DesignBlockPinId>{netlist.blockPins(term).begin(), netlist.blockPins(term).end()}),
            (std::vector<DesignBlockPinId>{implicit}));
  EXPECT_EQ(netlist.blockPin(implicit).rectangles.front(), old_shape);
  EXPECT_EQ(netlist.blockTerm(term).net, net);
}

TEST_F(DesignStorageTest, FloorplanServiceUpdatesHaloAndAdvancesGeometry)
{
  DatabaseContext context{design};
  FloorplanService service{context};
  const auto instance = design.netlistStorage().createInstance(createInstance("u_halo", {10, 20}));
  const auto epoch = design.routingStorage().geometryEpoch();

  service.setInstanceHalo(instance, DesignInstanceHalo{.left = 1, .bottom = 2, .right = 3, .top = 4}, true);
  const auto& with_halo = design.netlistStorage().instance(instance);
  EXPECT_NE(with_halo.flags & DesignInstanceFlag::kHasHalo, 0u);
  EXPECT_NE(with_halo.flags & DesignInstanceFlag::kHaloSoft, 0u);
  EXPECT_EQ(with_halo.halo.top, 4);
  EXPECT_GT(design.routingStorage().geometryEpoch(), epoch);

  service.clearInstanceHalo(instance);
  const auto& cleared = design.netlistStorage().instance(instance);
  EXPECT_EQ(cleared.flags & (DesignInstanceFlag::kHasHalo | DesignInstanceFlag::kHaloSoft), 0u);
  EXPECT_EQ(cleared.halo.left, 0);
}

TEST_F(DesignStorageTest, TrackReplacementInvalidatesDerivedPinAccessAndAssignmentsOnlyAfterSuccess)
{
  DatabaseContext context(design);
  FloorplanService service(context);
  const auto track = service.createTrackGrid(
      DesignTrackGrid{.axis = DesignAxis::kX, .track_count = 3, .step = 20, .layers = {routing_layer}});
  const auto port = library.masterPortStorage().createMasterPort(input_term);
  const auto instance = design.netlistStorage().createInstance(createInstance("u1"));
  const auto term = design.netlistStorage().findInstanceTerm(instance, input_term);
  auto& access = design.pinAccessStorage();
  access.setMasterPortCandidateGroup(port, 1u, {{.point = {10, 20}, .layer = routing_layer}});
  access.setInstancePinAccessGroup(instance, 1u);
  access.setPreferredInstancePinAccess(term, {{.master_port = port, .group_index = 1u, .point_index = 0u}});
  const auto net = design.netlistStorage().createNet(DesignNet{.name = "N"});
  design.guideStorage().replaceTrackAssignments(net, {{.layer = routing_layer, .box = {0, 20, 100, 20}}});
  design.guideStorage().replaceGuides(net, {{.box = {0, 0, 100, 100}, .layer = routing_layer}});

  EXPECT_THROW((void) service.replaceTrackGrids({DesignTrackGrid{.track_count = 0}}), std::invalid_argument);
  EXPECT_TRUE(access.instancePinAccessGroup(instance).has_value());
  EXPECT_TRUE(design.guideStorage().hasTrackAssignments(net));
  ASSERT_EQ(design.guideStorage().trackAssignments(net).size(), 1u);
  EXPECT_EQ(design.guideStorage().trackAssignments(net).front().box, (Rect{0, 20, 100, 20}));
  EXPECT_TRUE(design.floorplanStorage().contains(track));

  const auto revision = context.revision();
  static_cast<void>(service.replaceTrackGrids(
      {DesignTrackGrid{.axis = DesignAxis::kX, .start = 5, .track_count = 3, .step = 20, .layers = {routing_layer}}}));
  EXPECT_EQ(context.revision(), revision + 1);
  EXPECT_EQ(access.catalog(), nullptr);
  EXPECT_FALSE(access.instancePinAccessGroup(instance).has_value());
  EXPECT_TRUE(access.preferredInstancePinAccess(term).empty());
  EXPECT_FALSE(design.guideStorage().hasTrackAssignments(net));
  EXPECT_TRUE(design.guideStorage().trackAssignments(net).empty());
  EXPECT_TRUE(design.guideStorage().hasGuides(net));
  EXPECT_TRUE(design.netlistStorage().contains(instance));
  EXPECT_NO_THROW(access.validateRestoredState());
}

}  // namespace
}  // namespace eccdb

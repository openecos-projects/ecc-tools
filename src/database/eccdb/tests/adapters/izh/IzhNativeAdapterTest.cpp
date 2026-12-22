// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences; Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

#include <gtest/gtest.h>

#include <any>
#include <array>
#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <string>
#include <utility>
#include <vector>

#include "json.hpp"
#include "MJInterface.hpp"
#include "MJInterfaceEccdb.h"
#include "context/DatabaseContext.h"
#include "design/DesignStore.h"
#include "design/constraint/model/ConstraintComponents.h"
#include "design/fill/model/FillComponents.h"
#include "design/floorplan/model/FloorplanComponents.h"
#include "design/global/model/DesignGlobalComponents.h"
#include "design/netlist/model/NetlistComponents.h"
#include "design/routing/component/RoutingComponents.h"
#include "library/LibraryStore.h"
#include "library/cell_master/model/CellMasterComponents.h"
#include "library/site/model/SiteComponents.h"
#include "service/antenna/AntennaService.h"
#include "service/connectivity/ConnectivityService.h"
#include "service/floorplan/FloorplanService.h"
#include "service/instance/InstanceService.h"
#include "service/geometry/PhysicalDesignService.h"
#include "service/routing/RoutingService.h"
#include "tech/antenna/TechLayerAntennaComponents.h"
#include "library/master_term/model/MasterTermComponents.h"
#include "tech/TechStore.h"
#include "tech/masterslice_layer/model/MastersliceLayerComponents.h"
#include "tech/routing_layer/model/RoutingLayerComponents.h"

namespace {

class TemporaryDirectory
{
 public:
  TemporaryDirectory() : path((std::filesystem::temp_directory_path() / "eccdb-imj-XXXXXX").string())
  {
    if (!mkdtemp(path.data())) throw std::runtime_error("cannot create iMJ test directory");
  }

  ~TemporaryDirectory()
  {
    std::error_code error;
    std::filesystem::remove_all(path, error);
  }

  std::string path;
};

class ImjNativeAdapterTest : public testing::Test
{
 protected:
  ImjNativeAdapterTest()
      : library(technology.techRegistry()),
        design(technology.techRegistry(), library.libraryRegistry()),
        context(technology, library, design)
  {
  }

  void SetUp() override
  {
    routing_layer = technology.createRoutingLayer(
        {.name = "M1"},
        {.direction = eccdb::TechRoutingDirection::kHorizontal, .width = 10, .min_width = 10, .pitch_x = 40, .pitch_y = 40, .offset_x = 20, .offset_y = 20});
    technology.globalStorage().setManufacturingGrid(1);
    site = library.siteStorage().createSite(
        {.name = "CORE", .width = 10, .height = 10, .site_class = eccdb::LibrarySiteClass::kCore});
    filler_two = library.cellMasterStorage().createCellMaster(
        {.name = "FILL2", .type = eccdb::LibraryCellMasterType::kCoreSpacer, .core_filler = true, .site = site, .width = 20, .height = 10});
    filler_one = library.cellMasterStorage().createCellMaster(
        {.name = "FILL1", .type = eccdb::LibraryCellMasterType::kCoreSpacer, .core_filler = true, .site = site, .width = 10, .height = 10});
    blocker = library.cellMasterStorage().createCellMaster(
        {.name = "BLOCK", .type = eccdb::LibraryCellMasterType::kCore, .site = site, .width = 20, .height = 10});

    design.globalStorage().setInfo({.name = "imj-native", .database_units_per_micron = 1000});
    eccdb::FloorplanService floorplan{context};
    floorplan.setDieArea({.boundary = {{0, 0}, {100, 0}, {100, 100}, {0, 100}}});
    floorplan.setCoreArea({.boundary = {{0, 0}, {100, 0}, {100, 10}, {0, 10}}});
    static_cast<void>(floorplan.createRow({.name = "ROW0",
                                           .site = site,
                                           .origin = {0, 0},
                                           .orientation = eccdb::DesignOrientation::kN,
                                           .repeat_count_x = 10,
                                           .repeat_count_y = 1,
                                           .step_x = 10,
                                           .step_y = 0,
                                           .flags = eccdb::DesignRowFlag::kHasDo | eccdb::DesignRowFlag::kHasStep}));
    static_cast<void>(floorplan.createTrackGrid(
        {.axis = eccdb::DesignAxis::kY, .start = 20, .track_count = 2, .step = 40, .layers = {routing_layer}}));
    eccdb::InstanceService instances{context};
    static_cast<void>(instances.create({.name = "u_block",
                                        .master = blocker,
                                        .origin = {30, 0},
                                        .orientation = eccdb::DesignOrientation::kN,
                                        .placement_status = eccdb::DesignPlacementStatus::kFixed}));
    eccdb::adapters::bindMjSource(MJI, &context);
  }

  void TearDown() override
  {
    eccdb::adapters::bindMjSource(MJI, nullptr);
    imj::MJInterface::destroyInst();
  }

  eccdb::TechStore technology;
  eccdb::LibraryStore library;
  eccdb::DesignStore design;
  eccdb::DatabaseContext context;
  eccdb::TechRoutingLayerId routing_layer;
  eccdb::LibrarySiteId site;
  eccdb::LibraryCellMasterId filler_two;
  eccdb::LibraryCellMasterId filler_one;
  eccdb::LibraryCellMasterId blocker;

  struct RoutedAntennaNet
  {
    eccdb::DesignNetId net;
    eccdb::LibraryMasterTermId term;
  };

  void setAntennaRule(eccdb::TechLayerId layer, std::vector<eccdb::AntennaValue> values)
  {
    eccdb::AntennaModel model{.flags = eccdb::AntennaModelFlag::kHasValues, .values = std::move(values)};
    eccdb::AntennaService antenna{context};
    antenna.setLayerAntenna(layer, {.flags = eccdb::TechLayerAntennaFlag::kHasModels, .models = {std::move(model)}});
  }

  void setM1AntennaRule(std::vector<eccdb::AntennaValue> values)
  {
    setAntennaRule(eccdb::TechLayerId{routing_layer.entity()}, std::move(values));
  }

  RoutedAntennaNet createRoutedAntennaNet(std::string name,
                                           eccdb::LibraryMasterTermDirection direction,
                                           eccdb::LibraryMasterTermAntenna antenna_metadata)
  {
    const auto master = library.cellMasterStorage().createCellMaster(
        {.name = name + "_CELL", .type = eccdb::LibraryCellMasterType::kCore, .site = site, .width = 10, .height = 10});
    const auto term = library.masterTermStorage().createMasterTerm(
        master, {.name = "A", .direction = direction, .use = eccdb::LibraryMasterTermUse::kSignal});
    static_cast<void>(library.masterPortStorage().createMasterPort(
        term,
        {.layer_clauses = {{.layer = eccdb::TechLayerId{routing_layer.entity()}, .geometry = {.rects = {{0, 15, 10, 25}}}}}}));

    eccdb::AntennaService antenna{context};
    antenna.setMasterTermAntenna(term, std::move(antenna_metadata));

    eccdb::InstanceService instances{context};
    const auto instance = instances.create({.name = name + "_inst",
                                            .master = master,
                                            .origin = {0, 0},
                                            .orientation = eccdb::DesignOrientation::kN,
                                            .placement_status = eccdb::DesignPlacementStatus::kPlaced});
    eccdb::ConnectivityService connectivity{context};
    const auto net = connectivity.createNet({.name = std::move(name), .use = eccdb::DesignSignalUse::kSignal});
    connectivity.connect(design.netlistStorage().findInstanceTerm(instance, term), net);
    eccdb::RoutingService routing{context};
    const auto wire = routing.createWire({.net = net, .status = eccdb::DesignWireStatus::kRouted});
    static_cast<void>(routing.createShape(
        wire,
        {.wire = wire,
         .layer = routing_layer,
         .geometry = eccdb::DesignRouteSegment{.begin = {.position = {0, 20}}, .end = {.position = {100, 20}}}}));
    return {.net = net, .term = term};
  }
};

TEST_F(ImjNativeAdapterTest, FillerReadsRowsAndWritesDistributionInstances)
{
  std::map<std::string, std::any> config{{"-filler", std::string{"FILL2 FILL1"}}, {"-min_filler_width", int32_t{1}}};

  ASSERT_NO_THROW(MJI.insertFiller(config));

  std::vector<eccdb::DesignInstance> fillers;
  design.netlistStorage().forEachInstance(
      [&](eccdb::DesignInstanceId, const eccdb::DesignInstance& instance, std::span<const eccdb::DesignInstanceTermId>) {
        if (instance.source == eccdb::DesignInstanceSource::kDist) {
          fillers.push_back(instance);
        }
      });
  ASSERT_EQ(fillers.size(), 5u);
  EXPECT_EQ(design.netlistStorage().instanceCount(), 6u);
  for (const auto& filler : fillers) {
    EXPECT_EQ(filler.placement_status, eccdb::DesignPlacementStatus::kPlaced);
    EXPECT_NE(filler.origin.x, 30);
  }
}


TEST_F(ImjNativeAdapterTest, FillerSpatialRowsPreserveRotatedCrossRowAndTouchingSemantics)
{
  eccdb::FloorplanService floorplan{context};
  const auto create_row = [&](std::string name, int32_t y) {
    return floorplan.createRow({.name = std::move(name),
                                .site = site,
                                .origin = {0, y},
                                .orientation = eccdb::DesignOrientation::kN,
                                .repeat_count_x = 10,
                                .repeat_count_y = 1,
                                .step_x = 10,
                                .step_y = 0,
                                .flags = eccdb::DesignRowFlag::kHasDo | eccdb::DesignRowFlag::kHasStep});
  };
  static_cast<void>(create_row("ROW10", 10));
  static_cast<void>(create_row("ROW20", 20));
  eccdb::InstanceService instances{context};
  // E rotates the 20x10 master into a 10x20 obstacle spanning both rows.
  static_cast<void>(instances.create({.name = "u_rotated",
                                      .master = blocker,
                                      .origin = {70, 10},
                                      .orientation = eccdb::DesignOrientation::kE,
                                      .placement_status = eccdb::DesignPlacementStatus::kFixed}));
  static_cast<void>(instances.create({.name = "u_unplaced",
                                      .master = blocker,
                                      .origin = {0, 10},
                                      .orientation = eccdb::DesignOrientation::kN,
                                      .placement_status = eccdb::DesignPlacementStatus::kUnplaced}));
  // This fixed instance starts exactly on the upper boundary of ROW_GRID's
  // final physical row and must not consume its rightmost site.
  static_cast<void>(instances.create({.name = "u_touching",
                                      .master = blocker,
                                      .origin = {90, 30},
                                      .orientation = eccdb::DesignOrientation::kN,
                                      .placement_status = eccdb::DesignPlacementStatus::kFixed}));

  std::map<std::string, std::any> config{{"-filler", std::string{"FILL1"}}, {"-min_filler_width", int32_t{1}}};
  ASSERT_NO_THROW(MJI.insertFiller(config));

  std::vector<eccdb::Point> origins;
  design.netlistStorage().forEachInstance(
      [&](eccdb::DesignInstanceId, const eccdb::DesignInstance& instance, std::span<const eccdb::DesignInstanceTermId>) {
        if (instance.source == eccdb::DesignInstanceSource::kDist) {
          origins.push_back(instance.origin);
        }
      });
  for (const auto row_y : {10, 20}) {
    for (int32_t row_x = 0; row_x < 100; row_x += 10) {
      const auto count = std::count(origins.begin(), origins.end(), eccdb::Point{row_x, row_y});
      EXPECT_EQ(count, row_x == 70 ? 0 : 1) << "row=" << row_y << " x=" << row_x;
    }
  }
}

TEST_F(ImjNativeAdapterTest, FillerBlocksHardPlacementBlockagesButNotInitialPlacementOnlyBlockages)
{
  eccdb::InstanceService instances{context};
  const auto cover = instances.create({.name = "u_cover",
                                       .master = blocker,
                                       .origin = {60, 0},
                                       .orientation = eccdb::DesignOrientation::kN,
                                       .placement_status = eccdb::DesignPlacementStatus::kCover});
  static_cast<void>(instances.create({.name = "u_unplaced",
                                      .master = blocker,
                                      .origin = {80, 0},
                                      .orientation = eccdb::DesignOrientation::kN,
                                      .placement_status = eccdb::DesignPlacementStatus::kUnplaced}));

  auto& constraints = design.constraintStorage();
  static_cast<void>(constraints.createBlockage(
      {.kind = eccdb::DesignBlockageKind::kPlacement, .geometry = {.rects = {{0, 0, 10, 10}}}}));
  static_cast<void>(constraints.createBlockage(
      {.kind = eccdb::DesignBlockageKind::kPlacement,
       .flags = eccdb::DesignBlockageFlag::kSoft,
       .geometry = {.rects = {{10, 0, 20, 10}}}}));
  static_cast<void>(constraints.createBlockage(
      {.kind = eccdb::DesignBlockageKind::kPlacement,
       .flags = eccdb::DesignBlockageFlag::kHasPartial,
       .partial = 50.0,
       .geometry = {.rects = {{20, 0, 30, 10}}}}));
  static_cast<void>(constraints.createBlockage(
      {.kind = eccdb::DesignBlockageKind::kPlacement,
       .flags = eccdb::DesignBlockageFlag::kHasComponent | eccdb::DesignBlockageFlag::kPushdown,
       .component = cover,
       .geometry = {.rects = {{50, 0, 60, 10}}}}));

  std::map<std::string, std::any> config{{"-filler", std::string{"FILL1"}}, {"-min_filler_width", int32_t{1}}};
  ASSERT_NO_THROW(MJI.insertFiller(config));

  std::vector<eccdb::Point> origins;
  design.netlistStorage().forEachInstance(
      [&](eccdb::DesignInstanceId, const eccdb::DesignInstance& instance, std::span<const eccdb::DesignInstanceTermId>) {
        if (instance.source == eccdb::DesignInstanceSource::kDist) {
          origins.push_back(instance.origin);
        }
      });
  std::sort(origins.begin(), origins.end(), [](const eccdb::Point& lhs, const eccdb::Point& rhs) {
    return lhs.x == rhs.x ? lhs.y < rhs.y : lhs.x < rhs.x;
  });
  EXPECT_EQ(origins, (std::vector<eccdb::Point>{{10, 0}, {20, 0}, {80, 0}, {90, 0}}));
}

TEST_F(ImjNativeAdapterTest, MetalReadsTracksAndWritesNativeFill)
{
  std::map<std::string, std::any> config{{"-min_fill_layer", std::string{"M1"}}, {"-max_fill_layer", std::string{"M1"}}};

  ASSERT_NO_THROW(MJI.insertMetal(config));

  ASSERT_EQ(design.fillStorage().fillCount(), 1u);
  const auto fills = design.fillStorage().fills();
  ASSERT_EQ(fills.size(), 1u);
  const auto& fill = design.fillStorage().fill(fills.front());
  EXPECT_EQ(fill.layer, eccdb::TechLayerId{routing_layer.entity()});
  EXPECT_FALSE(fill.geometry.rects.empty());
}

TEST_F(ImjNativeAdapterTest, MetalRespectsViaArray)
{
  using namespace eccdb;
  const auto cut = technology.createCutLayer({.name = "V1"}, {.width = 6});
  const auto upper = technology.createRoutingLayer({.name = "M2"},
      {.direction = TechRoutingDirection::kVertical, .width = 10, .pitch_x = 40, .pitch_y = 40});
  const auto net = ConnectivityService(context).createNet({.name = "N"}, true);
  RoutingService routing(context);
  const auto via = routing.createVia({.name = "V12", .rectangles = {
      {TechLayerId{routing_layer.entity()}, {-5, -5, 5, 5}}, {TechLayerId{cut.entity()}, {-3, -3, 3, 3}},
      {TechLayerId{upper.entity()}, {-5, -5, 5, 5}}}});
  const auto wire = routing.createWire({.net = net});
  static_cast<void>(routing.createShape(wire, {.wire = wire, .layer = routing_layer, .flags = DesignWirePathFlag::kHasWidth,
      .geometry = DesignRouteVia{.origin = {.position = {25, 20}}, .via = {
          .design_via = via, .flags = DesignWireViaFlag::kHasArray, .rows = 1, .columns = 2, .step_x = 50}}},
      DesignRouteShapeAttributes{.width = 10}));
  std::map<std::string, std::any> config{{"-min_fill_layer", std::string{"M1"}}, {"-max_fill_layer", std::string{"M1"}}};
  ASSERT_NO_THROW(MJI.insertMetal(config));
  ASSERT_GT(design.fillStorage().fillCount(), 0u);
  for (const auto fill : design.fillStorage().fills()) {
    for (const auto rectangle : design.fillStorage().fill(fill).geometry.rects) {
      EXPECT_FALSE(rectangle.intersects({20, 15, 30, 25}, false));
      EXPECT_FALSE(rectangle.intersects({70, 15, 80, 25}, false));
    }
  }
}

TEST_F(ImjNativeAdapterTest, CutReplacesMixedSpecialGeometryWithOwnerQualifiedSerials)
{
  using namespace eccdb;
  const auto cut = technology.createCutLayer({.name = "V1"}, {.width = 4});
  const auto upper = technology.createRoutingLayer({.name = "M2"},
      {.direction = TechRoutingDirection::kVertical, .width = 10, .pitch_x = 40, .pitch_y = 40});
  RoutingService edit(context);
  const auto via = edit.createVia({.name = "CUT_V12", .rectangles = {
      {TechLayerId{routing_layer.entity()}, {-5, -5, 5, 5}}, {TechLayerId{cut.entity()}, {-2, -2, 2, 2}},
      {TechLayerId{upper.entity()}, {-5, -5, 5, 5}}}});
  auto& routing = design.routingStorage();
  const auto supply = ConnectivityService(context).createNet({.name = "VDD", .use = DesignSignalUse::kPower}, true);
  const auto ground = ConnectivityService(context).createNet({.name = "VSS", .use = DesignSignalUse::kGround}, true);
  const auto rectangle = routing.appendNetShape(supply, DesignNetRectangle{
      .layer = routing_layer, .rectangle = {10, 10, 70, 20}, .route_status = DesignWireStatus::kFixed,
      .flags = DesignNetGeometryFlag::kHasMask | DesignNetGeometryFlag::kHasShape, .mask = 1, .shape = "STRIPE"});
  const auto other = routing.appendNetShape(ground, DesignNetRectangle{
      .layer = routing_layer, .rectangle = {0, 40, 10, 50}});
  ASSERT_EQ(rectangle, other);
  static_cast<void>(routing.appendNetShape(supply, DesignNetPolygon{
      .layer = routing_layer, .points = {{10, 30}, {70, 30}, {70, 40}, {30, 40}, {30, 70}, {10, 70}},
      .route_status = DesignWireStatus::kCover}));
  static_cast<void>(routing.appendNetShape(supply, DesignNetVia{
      .design_via = via, .origins = {{20, 80}, {80, 80}}, .orientation = DesignOrientation::kW,
      .route_status = DesignWireStatus::kFixed}));
  const auto wire = edit.createWire({.net = supply, .status = DesignWireStatus::kFixed});
  static_cast<void>(edit.createShape(wire, {.layer = routing_layer, .flags = DesignWirePathFlag::kHasWidth,
      .geometry = DesignRouteSegment{.begin = {.position = {0, 90}}, .end = {.position = {90, 90}}}},
      DesignRouteShapeAttributes{.width = 10}));
  const auto epoch = routing.geometryEpoch();
  const TemporaryDirectory temp;
  MJI.initMJ({{"-temp_directory_path", temp.path}});
  struct Cleanup
  {
    ~Cleanup() { MJI.destroyMJ(); }
  } cleanup;
  ASSERT_NO_THROW(MJI.cutDEF({{"-rect", std::string{"0 0 0.05 0.1"}}, {"-temp_directory_path", temp.path}}));
  EXPECT_GT(routing.geometryEpoch(), epoch);
  EXPECT_EQ(PhysicalDesignService(context).dieBounds(), (Rect{0, 0, 50, 100}));
  EXPECT_FALSE(routing.destroyNetShape(supply, rectangle));
  EXPECT_FALSE(routing.destroyNetShape(ground, other));
  ASSERT_EQ(routing.netShapes(ground).size(), 1U);
  EXPECT_EQ(std::get<DesignNetRectangle>(routing.netShapes(ground).front().shape).rectangle, (Rect{0, 40, 10, 50}));
  std::size_t vias = 0;
  bool clipped_rectangle = false;
  bool clipped_wire = false;
  int64_t polygon_area = 0;
  bool fills_polygon_notch = false;
  for (const auto& record : routing.netShapes(supply)) {
    EXPECT_GT(record.id.value, 2U);
    if (const auto* value = std::get_if<DesignNetRectangle>(&record.shape)) {
      EXPECT_LE(value->rectangle.ur_x, 50);
      if (value->rectangle == Rect{10, 10, 50, 20}) {
        clipped_rectangle = true;
        EXPECT_EQ(value->route_status, DesignWireStatus::kFixed);
        EXPECT_EQ(value->mask, 1U);
        EXPECT_EQ(value->shape, "STRIPE");
      }
      clipped_wire |= value->rectangle == Rect{0, 85, 50, 95};
      if (value->route_status == DesignWireStatus::kCover) {
        const auto& box = value->rectangle;
        polygon_area += int64_t{box.ur_x - box.ll_x} * (box.ur_y - box.ll_y);
        fills_polygon_notch |= box.ll_x < 40 && box.ur_x > 40 && box.ll_y < 60 && box.ur_y > 60;
      }
    } else if (const auto* value = std::get_if<DesignNetVia>(&record.shape)) {
      ++vias;
      EXPECT_EQ(value->origins, (std::vector<Point>{{20, 80}}));
      EXPECT_EQ(value->orientation, DesignOrientation::kW);
      EXPECT_EQ(value->route_status, DesignWireStatus::kFixed);
    }
  }
  EXPECT_TRUE(clipped_rectangle);
  EXPECT_TRUE(clipped_wire);
  EXPECT_EQ(polygon_area, 1000);
  EXPECT_FALSE(fills_polygon_notch);
  EXPECT_EQ(vias, 1U);
  EXPECT_NO_THROW(routing.validateRestoredRoutingState());
}

TEST_F(ImjNativeAdapterTest, MetalHonorsExistingFillDensity)
{
  using namespace eccdb;
  static_cast<void>(design.fillStorage().createFill(
      {.layer = TechLayerId{routing_layer.entity()}, .geometry = {.rects = {{0, 0, 100, 100}}}}));
  std::map<std::string, std::any> config{{"-min_fill_layer", std::string{"M1"}}, {"-max_fill_layer", std::string{"M1"}}};
  ASSERT_NO_THROW(MJI.insertMetal(config));
  ASSERT_EQ(design.fillStorage().fillCount(), 1u);
}

TEST_F(ImjNativeAdapterTest, FlattenedLeafPinsStayOnWiresAcrossBlockOrientations)
{
  using namespace eccdb;
  const auto block = library.cellMasterStorage().createCellMaster(
      {.name = "child", .type = LibraryCellMasterType::kBlock, .width = 100, .height = 80});
  const auto pin = library.masterTermStorage().createMasterTerm(blocker, {.name = "A", .direction = LibraryMasterTermDirection::kInput});
  static_cast<void>(library.masterPortStorage().createMasterPort(pin,
      {.layer_clauses = {{.layer = TechLayerId{routing_layer.entity()}, .geometry = {.rects = {{2, 1, 6, 3}}}}}}));
  const std::array orientations{DesignOrientation::kN, DesignOrientation::kS, DesignOrientation::kE, DesignOrientation::kW,
                                DesignOrientation::kFN, DesignOrientation::kFS, DesignOrientation::kFE, DesignOrientation::kFW};
  InstanceService instances(context);
  for (std::size_t i = 0; i < orientations.size(); ++i) {
    static_cast<void>(instances.create({.name = "block" + std::to_string(i), .master = block,
        .origin = {static_cast<int32_t>(i) * 200, 100}, .orientation = orientations[i],
        .placement_status = DesignPlacementStatus::kPlaced}));
  }
  const TemporaryDirectory temp;
  const auto child = std::filesystem::path(temp.path) / "child.def";
  std::ofstream(child) << R"(VERSION 5.8 ;
DIVIDERCHAR "/" ;
BUSBITCHARS "[]" ;
DESIGN child ;
UNITS DISTANCE MICRONS 1000 ;
DIEAREA ( 0 0 ) ( 100 80 ) ;
COMPONENTS 1 ;
- leaf BLOCK + PLACED ( 30 20 ) W ;
END COMPONENTS
NETS 1 ;
- wire ( leaf A ) + ROUTED M1 ( 38 24 ) ( 70 24 ) ;
END NETS
END DESIGN
)";
  ASSERT_NO_THROW(MJI.flattenDef({{"-hierarchy", child.string()}}));
  const PhysicalDesignService physical(context);
  for (std::size_t i = 0; i < orientations.size(); ++i) {
    SCOPED_TRACE(i);
    const auto prefix = "block" + std::to_string(i) + "__";
    const auto leaf = physical.design().netlistStorage().findInstance(prefix + "leaf");
    ASSERT_TRUE(leaf);
    const auto term = physical.design().netlistStorage().findInstanceTerm(leaf, "A");
    ASSERT_TRUE(term);
    std::optional<Rect> box;
    physical.forEachPlacedInstancePinGeometry(term, {.rectangle = [&](const auto& shape) { box = shape.rectangle; }});
    ASSERT_TRUE(box);
    const auto net = physical.instanceTerm(term).net;
    ASSERT_TRUE(net);
    unsigned count = 0;
    physical.design().routingStorage().forEachNetWireShape(net, [&](auto, const auto&, auto, const auto& shape, const auto*) {
      if (const auto* segment = std::get_if<DesignRouteSegment>(&shape.geometry)) {
        const auto contains = [&](Point p) { return p.x >= box->ll_x && p.x <= box->ur_x && p.y >= box->ll_y && p.y <= box->ur_y; };
        EXPECT_TRUE(contains(segment->begin.position) || contains(segment->end.position));
        ++count;
      }
    });
    EXPECT_EQ(count, 1);
  }
}

TEST_F(ImjNativeAdapterTest, RepairsUpperMetalAndCutViolationsWithM1Diode)
{
  using namespace eccdb;
  const auto cut = technology.createCutLayer({.name = "V1"}, {.width = 6});
  const auto upper = technology.createRoutingLayer({.name = "M2"},
      {.direction = TechRoutingDirection::kVertical, .width = 10, .min_width = 10, .pitch_x = 40, .pitch_y = 40});
  const auto signal = createRoutedAntennaNet("UPPER", LibraryMasterTermDirection::kInput,
      {.flags = LibraryMasterTermAntennaFlag::kHasValues, .values = {{.metric = AntennaMetric::kGateArea, .value = 0.0001}}});
  const auto diode = library.cellMasterStorage().createCellMaster({.name = "DIODE", .type = LibraryCellMasterType::kCoreAntennaCell,
      .site = site, .width = 10, .height = 10});
  const auto diode_pin = library.masterTermStorage().createMasterTerm(diode,
      {.name = "A", .direction = LibraryMasterTermDirection::kInput, .use = LibraryMasterTermUse::kSignal});
  static_cast<void>(library.masterPortStorage().createMasterPort(diode_pin,
      {.layer_clauses = {{.layer = TechLayerId{routing_layer.entity()}, .geometry = {.rects = {{2, 2, 8, 8}}}}}}));
  AntennaService(context).setMasterTermAntenna(diode_pin, {.flags = LibraryMasterTermAntennaFlag::kHasValues,
      .values = {{.metric = AntennaMetric::kDiffArea, .value = 0.01}}});
  RoutingService routing(context);
  const auto via = routing.createVia({.name = "V12", .rectangles = {
      {TechLayerId{routing_layer.entity()}, {-5, -5, 5, 5}}, {TechLayerId{cut.entity()}, {-3, -3, 3, 3}},
      {TechLayerId{upper.entity()}, {-5, -5, 5, 5}}}});
  const auto wire = routing.createWire({.net = signal.net});
  static_cast<void>(routing.createShape(wire, {.wire = wire, .layer = routing_layer,
      .geometry = DesignRouteVia{.origin = {.position = {15, 20}}, .via = {.design_via = via}}}));
  static_cast<void>(routing.createShape(wire, {.wire = wire, .layer = upper,
      .geometry = DesignRouteSegment{.begin = {.position = {15, 20}}, .end = {.position = {75, 20}}}}));

  const TemporaryDirectory temp;
  MJI.initMJ({{"-temp_directory_path", temp.path}});
  struct Cleanup
  {
    ~Cleanup() { MJI.destroyMJ(); }
  } cleanup;
  const std::vector<AntennaValue> thresholds{{.metric = AntennaMetric::kAreaRatio, .value = 0.1},
                                             {.metric = AntennaMetric::kDiffAreaRatio, .value = 100.0}};
  for (const auto layer : {TechLayerId{upper.entity()}, TechLayerId{cut.entity()}}) {
    const auto& name = technology.layerInfo(layer).name;
    SCOPED_TRACE(name);
    setAntennaRule(layer, thresholds);
    MJI.checkAntenna({});
    ASSERT_EQ(MJI.lastAntennaSummary().violation_count, 1U);
    EXPECT_NE(MJI.lastAntennaSummary().violations.front().find(name), std::string::npos);
    const auto receipt = temp.path + "/repair.json";
    ASSERT_TRUE(MJI.repairAntenna({{"-step_json", receipt}, {"-diode", std::string("DIODE")}, {"-max_iter", 1},
                                   {"-temp_directory_path", temp.path}, {"-search_radius_um", 0.035}}));
    const auto repair = nlohmann::json::parse(std::ifstream(receipt)).at("antenna_repair");
    EXPECT_EQ(repair.at("checked"), true);
    EXPECT_GT(repair.at("signal_net_count").get<int>(), 0);
    EXPECT_EQ(repair.at("violations_before"), 1);
    EXPECT_EQ(repair.at("violations_after"), 0);
    EXPECT_EQ(repair.at("diodes_inserted"), 1);
    MJI.checkAntenna({});
    EXPECT_EQ(MJI.lastAntennaSummary().violation_count, 0U);
    const PhysicalDesignService physical(context);
    const auto inserted = physical.design().netlistStorage().findInstance("__antenna_diode_0");
    ASSERT_TRUE(inserted);
    EXPECT_EQ(physical.instanceTerm(physical.design().netlistStorage().findInstanceTerm(inserted, "A")).net, signal.net);
    static_cast<void>(InstanceService(context).destroy(inserted));
    setAntennaRule(layer, {});
  }
}

TEST_F(ImjNativeAdapterTest, AntennaReadsNativeMetadataAndRouteGeometry)
{
  createRoutedAntennaNet("N_SIGNAL", eccdb::LibraryMasterTermDirection::kInput,
                          {.flags = eccdb::LibraryMasterTermAntennaFlag::kHasValues,
                           .values = {{.metric = eccdb::AntennaMetric::kGateArea, .value = 0.0001}}});
  setM1AntennaRule({{.metric = eccdb::AntennaMetric::kAreaRatio, .value = 20.0}});

  ASSERT_NO_THROW(MJI.checkAntenna({}));
  const auto& clean_summary = MJI.lastAntennaSummary();
  EXPECT_TRUE(clean_summary.checked);
  EXPECT_TRUE(clean_summary.coverage_complete);
  EXPECT_EQ(clean_summary.net_count, 1u);
  EXPECT_EQ(clean_summary.connected_net_count, 1u);
  EXPECT_EQ(clean_summary.wire_count, 1u);
  EXPECT_EQ(clean_summary.violation_count, 0u);
  EXPECT_EQ(clean_summary.pins_missing_antenna_info, 0u);
  EXPECT_EQ(clean_summary.nets_without_terminal_antenna_info, 0u);

  setM1AntennaRule({{.metric = eccdb::AntennaMetric::kAreaRatio, .value = 1.0}});
  ASSERT_NO_THROW(MJI.checkAntenna({}));
  const auto& violating_summary = MJI.lastAntennaSummary();
  EXPECT_EQ(violating_summary.violation_count, 1u);
  ASSERT_EQ(violating_summary.violations.size(), 1u);
  EXPECT_NE(violating_summary.violations.front().find("N_SIGNAL"), std::string::npos);
}

TEST_F(ImjNativeAdapterTest, AntennaWritesReportWhenTechnologyHasNoRules)
{
  const auto report = std::filesystem::temp_directory_path() / "ecc_izh_native_antenna_no_rules.report";
  std::error_code cleanup_error;
  std::filesystem::remove(report, cleanup_error);

  ASSERT_NO_THROW(MJI.checkAntenna({{"-antenna_report_file", report.string()}}));
  const auto& summary = MJI.lastAntennaSummary();
  EXPECT_FALSE(summary.checked);
  EXPECT_FALSE(summary.coverage_complete);
  EXPECT_EQ(summary.rule_layer_count, 0u);
  const TemporaryDirectory temp;
  const auto receipt = temp.path + "/unchecked.json";
  ASSERT_TRUE(MJI.repairAntenna({{"-step_json", receipt}, {"-temp_directory_path", temp.path}}));
  const auto repair = nlohmann::json::parse(std::ifstream(receipt)).at("antenna_repair");
  EXPECT_EQ(repair.at("checked"), false);
  EXPECT_EQ(repair.at("coverage_complete"), false);
  EXPECT_EQ(repair.at("rule_layer_count"), 0);
  EXPECT_EQ(summary.report_path, report.string());
  ASSERT_TRUE(std::filesystem::exists(report));
  std::ifstream input(report);
  const std::string text{std::istreambuf_iterator<char>{input}, std::istreambuf_iterator<char>{}};
  EXPECT_NE(text.find("checked=0 coverage_complete=0"), std::string::npos);
  std::filesystem::remove(report, cleanup_error);
}

TEST_F(ImjNativeAdapterTest, AntennaTreatsDiffusionOnlyTerminalAsValidCoverage)
{
  createRoutedAntennaNet("N_DIFF", eccdb::LibraryMasterTermDirection::kOutput,
                          {.flags = eccdb::LibraryMasterTermAntennaFlag::kHasValues,
                           .values = {{.metric = eccdb::AntennaMetric::kDiffArea, .value = 0.0001}}});
  setM1AntennaRule({{.metric = eccdb::AntennaMetric::kAreaRatio, .value = 20.0},
                    {.metric = eccdb::AntennaMetric::kGatePlusDiff, .value = 1.0}});

  ASSERT_NO_THROW(MJI.checkAntenna({}));
  const auto& summary = MJI.lastAntennaSummary();
  EXPECT_TRUE(summary.checked);
  EXPECT_TRUE(summary.coverage_complete);
  EXPECT_EQ(summary.nets_without_gate, 1u);
  EXPECT_EQ(summary.nets_without_terminal_antenna_info, 0u);
  EXPECT_EQ(summary.pins_missing_antenna_info, 0u);
  EXPECT_EQ(summary.violation_count, 0u);
}

TEST_F(ImjNativeAdapterTest, AntennaMarksMultipleOxideModelsAsIncomplete)
{
  createRoutedAntennaNet("N_OXIDE", eccdb::LibraryMasterTermDirection::kInput,
                          {.flags = eccdb::LibraryMasterTermAntennaFlag::kHasValues,
                           .values = {{.metric = eccdb::AntennaMetric::kGateArea, .value = 0.0001}}});
  eccdb::AntennaService antenna{context};
  antenna.setLayerAntenna(
      eccdb::TechLayerId{routing_layer.entity()},
      {.flags = eccdb::TechLayerAntennaFlag::kHasModels,
       .models = {{.flags = eccdb::AntennaModelFlag::kHasValues,
                   .values = {{.metric = eccdb::AntennaMetric::kAreaRatio, .value = 20.0}}},
                  {.flags = eccdb::AntennaModelFlag::kHasValues,
                   .oxide = "OXIDE2",
                   .values = {{.metric = eccdb::AntennaMetric::kAreaRatio, .value = 10.0}}}}});

  ASSERT_NO_THROW(MJI.checkAntenna({}));
  const auto& summary = MJI.lastAntennaSummary();
  EXPECT_TRUE(summary.checked);
  EXPECT_FALSE(summary.coverage_complete);
  EXPECT_EQ(summary.unsupported_oxide_model_count, 1u);
  EXPECT_EQ(summary.pins_missing_antenna_info, 0u);
  EXPECT_EQ(summary.nets_without_terminal_antenna_info, 0u);
}

TEST_F(ImjNativeAdapterTest, AntennaDoesNotTreatTopIoPortGeometryAsRoutedWire)
{
  setM1AntennaRule({{.metric = eccdb::AntennaMetric::kAreaRatio, .value = 2.0}});
  eccdb::ConnectivityService connectivity{context};
  const auto net = connectivity.createNet({.name = "N_TOP_IO_ONLY", .use = eccdb::DesignSignalUse::kSignal});
  const auto top_io = connectivity.createBlockTerm(
      {.name = "TOP_IO", .direction = eccdb::DesignBlockTermDirection::kInput, .use = eccdb::DesignSignalUse::kSignal},
      std::vector<eccdb::DesignBlockPin>{eccdb::DesignBlockPin{
          .rectangles = {{.layer = eccdb::TechLayerId{routing_layer.entity()}, .rectangle = {0, 0, 10, 10}}}}});
  connectivity.connect(top_io, net);

  ASSERT_NO_THROW(MJI.checkAntenna({}));
  const auto& summary = MJI.lastAntennaSummary();
  EXPECT_TRUE(summary.checked);
  EXPECT_TRUE(summary.coverage_complete);
  EXPECT_EQ(summary.net_count, 1u);
  EXPECT_EQ(summary.connected_net_count, 1u);
  EXPECT_EQ(summary.wire_count, 0u);
  EXPECT_EQ(summary.nets_without_gate, 0u);
  EXPECT_EQ(summary.nets_without_terminal_antenna_info, 0u);
  EXPECT_EQ(summary.pins_missing_antenna_info, 0u);
}

TEST_F(ImjNativeAdapterTest, AntennaMarksRoutedWireWithoutTerminalMetadataIncomplete)
{
  createRoutedAntennaNet("N_WIRE_NO_METADATA", eccdb::LibraryMasterTermDirection::kInput, {});
  setM1AntennaRule({{.metric = eccdb::AntennaMetric::kAreaRatio, .value = 2.0}});

  ASSERT_NO_THROW(MJI.checkAntenna({}));
  const auto& summary = MJI.lastAntennaSummary();
  EXPECT_TRUE(summary.checked);
  EXPECT_FALSE(summary.coverage_complete);
  EXPECT_EQ(summary.wire_count, 1u);
  EXPECT_EQ(summary.pins_missing_antenna_info, 1u);
  EXPECT_EQ(summary.nets_without_gate, 1u);
  EXPECT_EQ(summary.nets_without_terminal_antenna_info, 1u);
}

TEST_F(ImjNativeAdapterTest, AntennaUsesMastersliceRuleForNativePinGeometry)
{
  // This is a native Service/binary compatibility fixture. LEF parsing still
  // rejects antenna declarations on MASTERSLICE; do not infer LEF legality
  // from this typed API regression.
  const auto poly = technology.createMastersliceLayer(
      {.name = "POLY"}, {.subtype = eccdb::TechMastersliceType::kTrimPoly});
  const auto master = library.cellMasterStorage().createCellMaster(
      {.name = "POLY_CELL", .type = eccdb::LibraryCellMasterType::kCore, .site = site, .width = 3000, .height = 1000});
  const auto term = library.masterTermStorage().createMasterTerm(
      master, {.name = "A", .direction = eccdb::LibraryMasterTermDirection::kInput, .use = eccdb::LibraryMasterTermUse::kSignal});
  static_cast<void>(library.masterPortStorage().createMasterPort(
      term,
      {.layer_clauses = {{.layer = eccdb::TechLayerId{poly.entity()}, .geometry = {.rects = {{0, 0, 3000, 1000}}}}}}));
  eccdb::AntennaService antenna{context};
  antenna.setMasterTermAntenna(term,
                                {.flags = eccdb::LibraryMasterTermAntennaFlag::kHasValues,
                                 .values = {{.metric = eccdb::AntennaMetric::kGateArea, .value = 1.0}}});
  setAntennaRule(eccdb::TechLayerId{poly.entity()}, {{.metric = eccdb::AntennaMetric::kAreaRatio, .value = 2.0}});

  eccdb::InstanceService instances{context};
  const auto instance = instances.create({.name = "u_poly",
                                            .master = master,
                                            .origin = {0, 0},
                                            .orientation = eccdb::DesignOrientation::kN,
                                            .placement_status = eccdb::DesignPlacementStatus::kPlaced});
  eccdb::ConnectivityService connectivity{context};
  const auto net = connectivity.createNet({.name = "N_POLY", .use = eccdb::DesignSignalUse::kSignal});
  connectivity.connect(design.netlistStorage().findInstanceTerm(instance, term), net);

  ASSERT_NO_THROW(MJI.checkAntenna({}));
  const auto& summary = MJI.lastAntennaSummary();
  EXPECT_TRUE(summary.checked);
  EXPECT_TRUE(summary.coverage_complete);
  EXPECT_EQ(summary.rule_layer_count, 1u);
  ASSERT_EQ(summary.violation_count, 1u);
  ASSERT_EQ(summary.violations.size(), 1u);
  const std::string expected_violation{"N_POLY:POLY PAR ratio=3 threshold=2 bbox=(0,0,3,1)"};
  EXPECT_EQ(summary.violations.front(), expected_violation);
}

}  // namespace

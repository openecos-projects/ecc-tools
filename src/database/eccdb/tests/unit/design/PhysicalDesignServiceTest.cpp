// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences; Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

#include <gtest/gtest.h>

#include <map>

#include <algorithm>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

#include "design/DesignStore.h"
#include "design/GeometryTransform.h"
#include "library/LibraryStore.h"
#include "service/context/DatabaseContext.h"
#include "service/geometry/PhysicalDesignService.h"
#include "service/geometry/RouteViaArray.h"
#include "tech/TechStore.h"
#include "tech/via_master/storage/ViaMasterInput.h"

namespace eccdb {
namespace {

struct PhysicalDesignServiceFixture : testing::Test
{
  void SetUp() override
  {
    m1 = tech.createRoutingLayer(TechLayerInfo{.name = "M1"}, TechRoutingLayer{.direction = TechRoutingDirection::kHorizontal,
                                                                                 .width = 12,
                                                                                 .pitch_x = 40,
                                                                                 .pitch_y = 50});
    cut = tech.createCutLayer(TechLayerInfo{.name = "V1"}, TechCutLayer{.width = 8});
    m2 = tech.createRoutingLayer(TechLayerInfo{.name = "M2"}, TechRoutingLayer{.direction = TechRoutingDirection::kVertical,
                                                                                 .width = 14,
                                                                                 .pitch_x = 60,
                                                                                 .pitch_y = 70});
    via = tech.viaMasterStorage().createFixedViaMaster(
        TechViaMaster{.name = "VIA12"},
        TechViaMasterShapeInput{.bottom_layer = m1,
                                .bottom_geometry = {.rects = {{-2, -2, 2, 2}}},
                                .cut_layer = cut,
                                .cut_geometry = {.rects = {{-1, -1, 1, 1}}},
                                .top_layer = m2,
                                .top_geometry = {.rects = {{-3, -3, 3, 3}}}});
    generated_via_rule = tech.viaRuleGenerateStorage().createViaRuleGenerate(
        TechViaRuleGenerate{.name = "VIA12_GEN", .flags = TechViaRuleGenerateFlag::kDefault},
        TechViaRuleGenerateBottomLayer{.layer = m1,
                                       .flags = TechViaRuleGenerateRoutingLayerFlag::kHasEnclosure,
                                       .enclosure_overhang1 = 1,
                                       .enclosure_overhang2 = 2},
        TechViaRuleGenerateCutLayer{.layer = cut,
                                    .flags = TechViaRuleGenerateCutLayerFlag::kHasRect | TechViaRuleGenerateCutLayerFlag::kHasSpacing,
                                    .cut_rect = {-2, -3, 2, 3},
                                    .spacing_x = 2,
                                    .spacing_y = 4},
        TechViaRuleGenerateTopLayer{.layer = m2,
                                    .flags = TechViaRuleGenerateRoutingLayerFlag::kHasEnclosure,
                                    .enclosure_overhang1 = 3,
                                    .enclosure_overhang2 = 4});

    site = library.siteStorage().createSite(LibrarySite{.name = "CORE", .width = 20, .height = 40});
    master = library.cellMasterStorage().createCellMaster(
        LibraryCellMaster{.name = "CELL", .site = site, .width = 20, .height = 40});
    term = library.masterTermStorage().createMasterTerm(master, LibraryMasterTerm{.name = "A", .direction = LibraryMasterTermDirection::kInput});
    first_port = library.masterPortStorage().createMasterPort(
        term,
        LibraryMasterPort{.layer_clauses = {{.layer = TechLayerId{m1.entity()},
                                                   .geometry = {.rects = {{1, 2, 5, 6}},
                                                   .polygons = {{.points = {{2, 1}, {4, 1}, {4, 3}, {2, 3}}}}}}},
                               .vias = {{.via = via, .origin = {10, 20}}}});
    second_port = library.masterPortStorage().createMasterPort(term);
    library.cellMasterStorage().setObs(
        master,
        LibraryMasterObs{.layer_clauses = {{.layer = TechLayerId{m1.entity()},
                                                  .flags = LibraryObsLayerFlag::kHasSpacing,
                                                  .spacing = 7,
                                                  .geometry = {.rects = {{7, 8, 11, 12}}}}}});

    design.globalStorage().setInfo(DesignInfo{.name = "service", .database_units_per_micron = 1000});
    design.globalStorage().setDieArea(DesignDieArea{.boundary = {{0, 0}, {1000, 0}, {1000, 800}, {0, 800}}});
    static_cast<void>(design.floorplanStorage().createTrackGrid(
        DesignTrackGrid{.axis = DesignAxis::kX, .start = 20, .track_count = 3, .step = 40, .layers = {m1}}));
    static_cast<void>(design.floorplanStorage().createGCellGrid(
        DesignGCellGrid{.axis = DesignAxis::kY, .start = 0, .line_count = 3, .step = 200}));

    design_ndr = design.routingStorage().createNonDefaultRule(
        DesignNonDefaultRule{.name = "WIDE", .layer_rules = {{.layer = TechLayerId{m1.entity()}, .width = 20}}});
    design_via = design.routingStorage().createVia(
        DesignVia{.name = "LOCAL_VIA",
                       .rectangles = {{.layer = TechLayerId{m1.entity()}, .rectangle = {1, 2, 3, 4}, .mask = 2}},
                       .polygons = {{.layer = TechLayerId{m2.entity()}, .points = {{1, 1}, {3, 1}, {3, 2}, {1, 2}}, .mask = 1}}});
    regular = design.netlistStorage().createNet(
        DesignNet{.name = "signal", .flags = DesignNetFlag::kHasNonDefaultRule, .design_non_default_rule = design_ndr});
    special = design.netlistStorage().createSpecialNet(DesignNet{.name = "VDD"});
    instance = design.netlistStorage().createInstance(DesignInstance{.name = "u0",
                                                                       .master = master,
                                                                       .origin = {100, 200},
                                                                       .orientation = DesignOrientation::kE,
                                                                       .placement_status = DesignPlacementStatus::kPlaced});
    instance_pin = design.netlistStorage().findInstanceTerm(instance, term);
    design.netlistStorage().connect(instance_pin, regular);
    io_regular = design.netlistStorage().createBlockTerm(DesignBlockTerm{.name = "in"});
    io_special = design.netlistStorage().createBlockTerm(DesignBlockTerm{.name = "vdd"});
    design.netlistStorage().connect(io_regular, regular);
    design.netlistStorage().connect(io_special, special);
    blockage = design.constraintStorage().createBlockage(
        DesignBlockage{.kind = DesignBlockageKind::kRouting,
                            .flags = DesignBlockageFlag::kHasLayer | DesignBlockageFlag::kHasMask,
                            .layer = TechLayerId{m2.entity()},
                            .mask = 3,
                            .geometry = {.rects = {{300, 310, 340, 360}},
                            .polygons = {Polygon{{{400, 400}, {420, 400}, {420, 430}, {400, 430}}}}}});

    service = std::make_unique<PhysicalDesignService>(tech, library, design);
  }

  TechStore tech;
  LibraryStore library{tech.techRegistry()};
  DesignStore design{tech.techRegistry(), library.libraryRegistry()};
  std::unique_ptr<PhysicalDesignService> service;
  TechRoutingLayerId m1;
  TechCutLayerId cut;
  TechRoutingLayerId m2;
  TechViaMasterId via;
  TechViaRuleGenerateId generated_via_rule;
  LibrarySiteId site;
  LibraryCellMasterId master;
  LibraryMasterTermId term;
  LibraryMasterPortId first_port;
  LibraryMasterPortId second_port;
  DesignNonDefaultRuleId design_ndr;
  DesignViaId design_via;
  DesignNetId regular;
  DesignNetId special;
  DesignInstanceId instance;
  DesignInstanceTermId instance_pin;
  DesignBlockTermId io_regular;
  DesignBlockTermId io_special;
  DesignBlockageId blockage;
};

TEST(MasterPlacementTest, OrientsAsymmetricMasterAndChecksFinalCoordinates)
{
  const Point local{2, 3};
  const Point origin{-5, 7};
  const std::pair<DesignOrientation, Point> cases[] = {
      {DesignOrientation::kN, {-3, 10}}, {DesignOrientation::kW, {12, 9}},
      {DesignOrientation::kS, {3, 24}}, {DesignOrientation::kE, {-2, 15}},
      {DesignOrientation::kFN, {3, 10}}, {DesignOrientation::kFS, {-3, 24}},
      {DesignOrientation::kFW, {-2, 9}}, {DesignOrientation::kFE, {12, 15}}};
  for (const auto& [orientation, expected] : cases) {
    EXPECT_EQ(placeMasterPoint(local, origin, orientation, 10, 20), expected);
    EXPECT_EQ(placedMasterBounds(origin, orientation, 10, 20),
              placeMasterRect({0, 0, 10, 20}, origin, orientation, 10, 20));
  }
  EXPECT_EQ(placeMasterRect({8, 0, 10, 1}, {INT32_MAX - 2, 0}, DesignOrientation::kFN, 10, 1),
            (Rect{INT32_MAX - 2, 0, INT32_MAX, 1}));
  EXPECT_EQ(placedMasterBounds({INT32_MIN, 0}, DesignOrientation::kN, UINT32_MAX, 1),
            (Rect{INT32_MIN, 0, INT32_MAX, 1}));
  EXPECT_THROW((void)placeMasterPoint({0, 0}, {INT32_MAX, 0}, DesignOrientation::kFN, 1, 1), std::overflow_error);
}

TEST_F(PhysicalDesignServiceFixture, ContextRequiresCompleteMatchingRegistriesAndReflectsNewMetadata)
{
  DesignStore empty{tech.techRegistry(), library.libraryRegistry()};
  const DatabaseContext no_tech{empty, nullptr, &library};
  const DatabaseContext no_library{empty, &tech};
  EXPECT_THROW((void) PhysicalDesignService{no_tech}, std::invalid_argument);
  EXPECT_THROW((void) PhysicalDesignService{no_library}, std::invalid_argument);
  TechStore other_tech;
  LibraryStore other_library{tech.techRegistry()};
  EXPECT_THROW((void) PhysicalDesignService(other_tech, library, empty), std::invalid_argument);
  EXPECT_THROW((void) PhysicalDesignService(tech, other_library, empty), std::invalid_argument);

  const DatabaseContext context{tech, library, empty};
  const PhysicalDesignService query{context};
  EXPECT_EQ(&query.tech(), &tech);
  EXPECT_EQ(&query.library(), &library);
  EXPECT_EQ(&query.design(), &empty);
  EXPECT_FALSE(query.hasDesignInfo());
  EXPECT_FALSE(query.hasDieArea());
  EXPECT_FALSE(query.hasCoreArea());
  EXPECT_FALSE(query.manufacturingGrid());
  EXPECT_THROW((void) query.designInfo(), std::out_of_range);
  EXPECT_THROW((void) query.dieBoundary(), std::out_of_range);
  EXPECT_THROW((void) query.coreBounds(), std::logic_error);
  tech.globalStorage().setManufacturingGrid(5);
  empty.globalStorage().setInfo({.name = "new", .database_units_per_micron = 2000});
  const std::vector<Point> die{{0, 0}, {200, 0}, {200, 180}, {0, 180}};
  empty.globalStorage().setDieArea({.boundary = die});
  EXPECT_TRUE(query.hasDesignInfo());
  EXPECT_EQ(query.designInfo().name, "new");
  EXPECT_EQ(query.databaseUnitsPerMicron(), 2000);
  EXPECT_EQ(query.manufacturingGrid(), 5);
  EXPECT_TRUE(query.hasDieArea());
  EXPECT_TRUE(std::ranges::equal(query.dieBoundary(), die));
  EXPECT_EQ(query.coreBounds(), query.dieBounds());
  const auto row = empty.floorplanStorage().createRow({.name = "R0", .site = site, .origin = {20, 30}, .repeat_count_x = 3, .step_x = 25});
  EXPECT_EQ(query.rowBounds(row), (Rect{20, 30, 90, 70}));
  EXPECT_EQ(query.coreBounds(), query.rowBounds(row));
  std::vector<DesignRowId> rows;
  query.forEachRow([&](auto id, const DesignRow& value) {
    rows.push_back(id);
    EXPECT_EQ(value.site, site);
    EXPECT_EQ(value.name, "R0");
  });
  EXPECT_EQ(rows, (std::vector<DesignRowId>{row}));
  empty.floorplanStorage().setCoreArea({.boundary = {{10, 20}, {140, 20}, {140, 110}, {10, 110}}});
  EXPECT_TRUE(query.hasCoreArea());
  EXPECT_EQ(query.coreBounds(), (Rect{10, 20, 140, 110}));
}

TEST_F(PhysicalDesignServiceFixture, EnumeratesSiteMasterAndPinRelationsWithStableIds)
{
  std::vector<LibrarySiteId> sites;
  service->forEachSite([&](auto id, const LibrarySite& value) {
    sites.push_back(id);
    EXPECT_EQ(&value, &service->site(id));
    EXPECT_EQ(value.name, "CORE");
  });
  EXPECT_EQ(sites, (std::vector<LibrarySiteId>{site}));
  std::vector<LibraryCellMasterId> masters;
  service->forEachMaster([&](auto id, const LibraryCellMaster& value) {
    masters.push_back(id);
    EXPECT_EQ(&value, &service->master(id));
    EXPECT_EQ(value.site, site);
    EXPECT_EQ(value.terms, (std::vector<LibraryMasterTermId>{term}));
  });
  EXPECT_EQ(masters, (std::vector<LibraryCellMasterId>{master}));
  EXPECT_EQ(service->masterTerm(term).name, "A");
  EXPECT_TRUE(std::ranges::equal(service->masterPorts(term), std::vector{first_port, second_port}));

  std::vector<DesignInstanceId> instances;
  service->forEachInstance([&](auto id, const DesignInstance& value, std::span<const DesignInstanceTermId> children) {
    instances.push_back(id);
    EXPECT_EQ(&value, &service->instance(id));
    EXPECT_EQ(value.master, master);
    EXPECT_TRUE(std::ranges::equal(children, service->instanceTerms(id)));
    EXPECT_TRUE(std::ranges::equal(children, std::vector{instance_pin}));
  });
  EXPECT_EQ(instances, (std::vector<DesignInstanceId>{instance}));
  std::vector<DesignInstanceTermId> pins;
  service->forEachInstanceTerm([&](auto id, const DesignInstanceTerm& value) {
    pins.push_back(id);
    EXPECT_EQ(&value, &service->instanceTerm(id));
    EXPECT_EQ(value.master_term, term);
    EXPECT_EQ(value.instance, instance);
  });
  EXPECT_EQ(pins, (std::vector<DesignInstanceTermId>{instance_pin}));
  std::vector<DesignBlockTermId> terminals;
  service->forEachBlockTerm([&](auto id, const DesignBlockTerm& value) {
    terminals.push_back(id);
    EXPECT_EQ(&value, &design.netlistStorage().blockTerm(id));
  });
  EXPECT_TRUE(std::ranges::is_permutation(terminals, std::vector{io_regular, io_special}));
}

TEST_F(PhysicalDesignServiceFixture, EmptyVisitorsSkipEnumerationEvenForAbsentOwners)
{
  service->forEachSite({});
  service->forEachMaster({});
  service->forEachRow({});
  service->forEachInstance({});
  service->forEachInstanceTerm({});
  service->forEachBlockTerm({});
  service->forEachBlockPin({}, {});
  service->forEachRoutingLayer({});
  service->forEachCutLayer({});
  service->forEachMastersliceLayer({});
  service->forEachCutSpacingRule({}, {});
  service->forEachRegularNet({});
  service->forEachSpecialNet({});
  service->forEachRoutingBlockage({});
  service->forEachTechVia({});
  service->forEachDesignVia({});
  service->forEachTechViaRuleGenerate({});
  EXPECT_EQ(service->instanceTerm(instance_pin).net, regular);
}

TEST_F(PhysicalDesignServiceFixture, DistinguishesProcessStackPositionsFromRoutingLevelsAndCutRules)
{
  const auto poly = tech.createMastersliceLayer({.name = "POLY"}, {.subtype = TechMastersliceType::kTrimMetal});
  const auto poly_layer = TechLayerId{poly.entity()};
  EXPECT_TRUE(service->isMastersliceLayer(poly_layer));
  EXPECT_FALSE(service->isMastersliceLayer(TechLayerId{m1.entity()}));
  EXPECT_FALSE(service->isMastersliceLayer({}));
  EXPECT_EQ(service->layerKind(poly_layer), GeometryLayerKind::kOther);
  EXPECT_THROW((void) service->layerKind({}), std::out_of_range);
  EXPECT_FALSE(service->layerPosition({}));
  EXPECT_FALSE(service->routingLevel(TechRoutingLayerId{cut.entity()}));
  EXPECT_EQ(service->layerInfo(poly_layer).name, "POLY");
  EXPECT_EQ(service->routingLayer(m1).width, 12);
  EXPECT_EQ(service->cutLayer(cut).width, 8);

  std::vector<uint32_t> positions;
  std::vector<uint32_t> levels;
  service->forEachRoutingLayer([&](auto id, uint32_t position, uint32_t level, const auto& info, const auto& routing) {
    positions.push_back(position);
    levels.push_back(level);
    const auto layer = TechLayerId{id.entity()};
    EXPECT_EQ(position, service->layerPosition(layer));
    EXPECT_EQ(level, service->routingLevel(id));
    EXPECT_EQ(&info, &service->layerInfo(layer));
    EXPECT_EQ(&routing, &service->routingLayer(id));
  });
  EXPECT_EQ(positions, (std::vector<uint32_t>{0, 2}));
  EXPECT_EQ(levels, (std::vector<uint32_t>{1, 2}));
  std::vector<TechCutLayerId> cuts;
  service->forEachCutLayer([&](auto id, uint32_t position, const auto& info, const auto& value) {
    cuts.push_back(id);
    EXPECT_EQ(position, 1u);
    EXPECT_EQ(info.name, "V1");
    EXPECT_EQ(&value, &service->cutLayer(cut));
  });
  EXPECT_EQ(cuts, (std::vector<TechCutLayerId>{cut}));
  std::vector<TechMastersliceLayerId> slices;
  service->forEachMastersliceLayer([&](auto id, uint32_t position, const auto& info, const auto& value) {
    slices.push_back(id);
    EXPECT_EQ(position, 3u);
    EXPECT_EQ(info.name, "POLY");
    EXPECT_EQ(value.subtype, TechMastersliceType::kTrimMetal);
  });
  EXPECT_EQ(slices, (std::vector<TechMastersliceLayerId>{poly}));
  const auto rule = tech.cutLayerStorage().addSpacingRule(cut, {.spacing = 19});
  std::vector<TechCutSpacingRuleId> rules;
  service->forEachCutSpacingRule(cut, [&](auto id, const TechCutSpacingRule& value) {
    rules.push_back(id);
    EXPECT_EQ(value.spacing, 19);
  });
  EXPECT_EQ(rules, (std::vector<TechCutSpacingRuleId>{rule}));
}

TEST_F(PhysicalDesignServiceFixture, RoutingSpacingUsesInclusiveWidthRangesAndPrefersPrlMatrix)
{
  auto& routing = tech.routingLayerStorage();
  EXPECT_EQ(service->routingSpacing(m1, 20), 0);
  ASSERT_TRUE(routing.addSpacingRule(m1, {.min_spacing = 8}));
  ASSERT_TRUE(routing.addSpacingRule(m1, {.type = TechRoutingSpacingType::kRange, .min_spacing = 14, .min_width = 20, .max_width = 40}));
  EXPECT_EQ(service->routingSpacing(m1, 19), 8);
  EXPECT_EQ(service->routingSpacing(m1, 20), 14);
  EXPECT_EQ(service->routingSpacing(m1, 40), 14);
  EXPECT_EQ(service->routingSpacing(m1, 41), 8);
  TechRoutingPrlSpacingTableRule table;
  table.widths = {0, 30};
  table.parallel_run_lengths = {0, 100};
  table.cells = {11, 12, 21, 22};
  ASSERT_TRUE(routing.addPrlSpacingTableRule(m1, std::move(table)));
  EXPECT_EQ(service->routingSpacing(m1, 20, 50), 11);
  EXPECT_EQ(service->routingSpacing(m1, 20, 150), 12);
  EXPECT_EQ(service->routingSpacing(m1, 40, 50), 21);
  EXPECT_EQ(service->routingSpacing(m1, 40, 150), 22);
}

TEST_F(PhysicalDesignServiceFixture, EnumeratesPhysicalMetadataAndTransformsInstancePinGeometry)
{
  EXPECT_TRUE(service->hasDesignInfo());
  EXPECT_EQ(service->databaseUnitsPerMicron(), 1000);
  EXPECT_TRUE(service->hasDieArea());
  EXPECT_EQ(service->dieBounds(), (Rect{0, 0, 1000, 800}));
  EXPECT_EQ(service->layerKind(TechLayerId{m1.entity()}), GeometryLayerKind::kRouting);
  EXPECT_EQ(service->layerKind(TechLayerId{cut.entity()}), GeometryLayerKind::kCut);
  EXPECT_EQ(service->routingLevel(m2), std::optional<uint32_t>{2});
  EXPECT_EQ(design.floorplanStorage().trackCoordinates(m1, DesignAxis::kX), (std::vector<int32_t>{20, 60, 100}));

  std::vector<TechRoutingLayerId> routing_layers;
  service->forEachRoutingLayer([&](TechRoutingLayerId id, uint32_t, uint32_t, const TechLayerInfo&, const TechRoutingLayer&) {
    routing_layers.push_back(id);
  });
  EXPECT_EQ(routing_layers, (std::vector<TechRoutingLayerId>{m1, m2}));

  std::vector<PhysicalLayerRect> rectangles;
  std::vector<std::vector<Point>> polygons;
  std::vector<PhysicalViaPlacement> vias;
  service->forEachPlacedInstancePinGeometry(
      instance_pin,
      PhysicalGeometryVisitor{.rectangle = [&](const PhysicalLayerRect& shape) { rectangles.push_back(shape); },
                              .polygon = [&](const PhysicalLayerPolygon& shape) { polygons.emplace_back(shape.points.begin(), shape.points.end()); },
                              .via = [&](const PhysicalViaPlacement& placement) { vias.push_back(placement); }});

  ASSERT_EQ(rectangles.size(), 1u);
  EXPECT_EQ(rectangles.front().layer, TechLayerId{m1.entity()});
  EXPECT_EQ(rectangles.front().rectangle, (Rect{102, 215, 106, 219}));
  ASSERT_EQ(polygons.size(), 1u);
  EXPECT_EQ(polygons.front(), (std::vector<Point>{{101, 218}, {101, 216}, {103, 216}, {103, 218}}));
  ASSERT_EQ(vias.size(), 1u);
  EXPECT_EQ(vias.front().tech_via, via);
  EXPECT_EQ(vias.front().origin, (Point{120, 210}));
  EXPECT_EQ(vias.front().orientation, DesignOrientation::kE);

  std::vector<PhysicalLayerRect> expanded_via;
  service->forEachTechViaGeometry(vias.front().tech_via, vias.front().origin, vias.front().orientation,
                                  PhysicalGeometryVisitor{.rectangle = [&](const PhysicalLayerRect& shape) { expanded_via.push_back(shape); }});
  ASSERT_EQ(expanded_via.size(), 3u);
  EXPECT_EQ(expanded_via.front().rectangle, (Rect{118, 208, 122, 212}));

  std::vector<PhysicalLayerRect> local_via_rectangles;
  service->forEachDesignViaGeometry(
      design_via, {10, 20}, DesignOrientation::kW,
      PhysicalGeometryVisitor{.rectangle = [&](const PhysicalLayerRect& shape) { local_via_rectangles.push_back(shape); }});
  ASSERT_EQ(local_via_rectangles.size(), 1u);
  EXPECT_EQ(local_via_rectangles.front().rectangle, (Rect{6, 21, 8, 23}));
  EXPECT_EQ(local_via_rectangles.front().mask, 2u);
}

TEST_F(PhysicalDesignServiceFixture, MultiplePlacedInstancesLeaveSharedMasterPinAndObsValuesLocal)
{
  const auto second_instance = design.netlistStorage().createInstance({.name = "u1",
                                                                      .master = master,
                                                                      .origin = {300, 400},
                                                                      .orientation = DesignOrientation::kN,
                                                                      .placement_status = DesignPlacementStatus::kPlaced});
  const auto second_pin = design.netlistStorage().findInstanceTerm(second_instance, term);
  std::vector<Rect> second_rects;
  std::vector<std::vector<Point>> second_polygons;
  std::vector<Point> second_vias;
  service->forEachPlacedInstancePinGeometry(
      second_pin,
      {.rectangle = [&](const PhysicalLayerRect& shape) { second_rects.push_back(shape.rectangle); },
       .polygon = [&](const PhysicalLayerPolygon& shape) { second_polygons.emplace_back(shape.points.begin(), shape.points.end()); },
       .via = [&](const PhysicalViaPlacement& placement) { second_vias.push_back(placement.origin); }});
  EXPECT_EQ(second_rects, (std::vector<Rect>{{301, 402, 305, 406}}));
  EXPECT_EQ(second_polygons, (std::vector<std::vector<Point>>{{{302, 401}, {304, 401}, {304, 403}, {302, 403}}}));
  EXPECT_EQ(second_vias, (std::vector<Point>{{310, 420}}));

  std::vector<Rect> first_rects;
  service->forEachPlacedInstancePinGeometry(
      instance_pin, {.rectangle = [&](const PhysicalLayerRect& shape) { first_rects.push_back(shape.rectangle); }});
  EXPECT_EQ(first_rects, (std::vector<Rect>{{102, 215, 106, 219}}));
  std::vector<Rect> second_obs;
  service->forEachPlacedMasterObstructionGeometry(
      second_instance, {.rectangle = [&](const PhysicalLayerRect& shape) { second_obs.push_back(shape.rectangle); }});
  EXPECT_EQ(second_obs, (std::vector<Rect>{{307, 408, 311, 412}}));
  std::vector<Rect> first_obs;
  service->forEachPlacedMasterObstructionGeometry(
      instance, {.rectangle = [&](const PhysicalLayerRect& shape) { first_obs.push_back(shape.rectangle); }});
  EXPECT_EQ(first_obs, (std::vector<Rect>{{108, 209, 112, 213}}));

  const auto& local_port = library.masterPortStorage().masterPort(first_port);
  ASSERT_EQ(local_port.layer_clauses.size(), 1u);
  EXPECT_EQ(local_port.layer_clauses.front().geometry.rects, (std::vector<Rect>{{1, 2, 5, 6}}));
  ASSERT_EQ(local_port.layer_clauses.front().geometry.polygons.size(), 1u);
  EXPECT_EQ(local_port.layer_clauses.front().geometry.polygons.front().points, (std::vector<Point>{{2, 1}, {4, 1}, {4, 3}, {2, 3}}));
  ASSERT_EQ(local_port.vias.size(), 1u);
  EXPECT_EQ(local_port.vias.front().origin, (Point{10, 20}));
  EXPECT_EQ(library.cellMasterStorage().obs(master).layer_clauses.front().geometry.rects, (std::vector<Rect>{{7, 8, 11, 12}}));
}

TEST_F(PhysicalDesignServiceFixture, PlacementStatusControlsPointAndPinProjection)
{
  EXPECT_TRUE(service->isPlaced(instance));
  EXPECT_EQ(service->placeInstanceMasterPoint(instance, {1, 2}), (Point{102, 219}));
  auto& netlist = design.netlistStorage();
  auto value = service->instance(instance);
  for (const auto status : {DesignPlacementStatus::kFixed, DesignPlacementStatus::kCover}) {
    value.placement_status = status;
    netlist.updateInstance(instance, value);
    EXPECT_TRUE(service->isPlaced(instance));
    EXPECT_EQ(service->placeInstanceMasterPoint(instance, {10, 20}), (Point{120, 210}));
  }
  value.placement_status = DesignPlacementStatus::kUnplaced;
  netlist.updateInstance(instance, value);
  EXPECT_FALSE(service->isPlaced(instance));
  EXPECT_THROW((void) service->placeInstanceMasterPoint(instance, {}), std::invalid_argument);
  EXPECT_THROW(service->forEachPlacedInstancePinGeometry(instance_pin, {}), std::invalid_argument);
  EXPECT_THROW(service->forEachPlacedInstanceMasterPinGeometry(instance_pin, first_port, {}), std::invalid_argument);
  EXPECT_THROW(service->forEachPlacedMasterObstructionGeometry(instance, {}), std::invalid_argument);
}

TEST_F(PhysicalDesignServiceFixture, SinglePortProjectionKeepsLocalAndPlacedGeometrySeparate)
{
  std::vector<Rect> rectangles;
  std::vector<std::vector<Point>> polygons;
  std::vector<PhysicalViaPlacement> vias;
  const PhysicalGeometryVisitor visitor{
      .rectangle = [&](const auto& shape) { rectangles.push_back(shape.rectangle); },
      .polygon = [&](const auto& shape) { polygons.emplace_back(shape.points.begin(), shape.points.end()); },
      .via = [&](const auto& value) { vias.push_back(value); }};
  service->forEachMasterPinGeometry(first_port, visitor);
  service->forEachPlacedInstanceMasterPinGeometry(instance_pin, second_port, visitor);
  service->forEachPlacedInstanceMasterPinGeometry(instance_pin, first_port, visitor);
  EXPECT_EQ(rectangles, (std::vector<Rect>{{1, 2, 5, 6}, {102, 215, 106, 219}}));
  ASSERT_EQ(polygons.size(), 2u);
  EXPECT_EQ(polygons[0], (std::vector<Point>{{2, 1}, {4, 1}, {4, 3}, {2, 3}}));
  EXPECT_EQ(polygons[1], (std::vector<Point>{{101, 218}, {101, 216}, {103, 216}, {103, 218}}));
  ASSERT_EQ(vias.size(), 2u);
  EXPECT_EQ(vias[0].origin, (Point{10, 20}));
  EXPECT_EQ(vias[0].orientation, DesignOrientation::kN);
  EXPECT_EQ(vias[1].origin, (Point{120, 210}));
  EXPECT_EQ(vias[1].orientation, DesignOrientation::kE);
  const auto foreign = library.cellMasterStorage().createCellMaster({.name = "FOREIGN"});
  const auto other_term = library.masterTermStorage().createMasterTerm(foreign, {.name = "A"});
  const auto other_port = library.masterPortStorage().createMasterPort(other_term);
  EXPECT_THROW(service->forEachPlacedInstanceMasterPinGeometry(instance_pin, other_port, visitor), std::logic_error);
  auto& pin = design.designRegistry().registry().get<DesignInstanceTerm>(instance_pin.entity());
  pin.master_term = other_term;
  EXPECT_THROW(service->forEachPlacedInstanceMasterPinGeometry(instance_pin, other_port, visitor), std::logic_error);
  EXPECT_THROW(service->forEachPlacedInstancePinGeometry(instance_pin, visitor), std::logic_error);
}

TEST_F(PhysicalDesignServiceFixture, ProjectsObstructionViasAndPreservesPolygonRuleAttributes)
{
  auto& masters = library.cellMasterStorage();
  masters.clearObs(master);
  std::vector<PhysicalViaPlacement> vias;
  std::vector<std::vector<Point>> polygons;
  const PhysicalGeometryVisitor visitor{
      .polygon = [&](const PhysicalLayerPolygon& shape) {
        EXPECT_EQ(shape.source, PhysicalGeometrySource::kMasterObstruction);
        EXPECT_EQ(shape.flags, LibraryObsLayerFlag::kHasDesignRuleWidth);
        EXPECT_EQ(shape.design_rule_width, 9);
        polygons.emplace_back(shape.points.begin(), shape.points.end());
      },
      .via = [&](const auto& placement) { vias.push_back(placement); }};
  service->forEachMasterObstructionGeometry(master, visitor);
  service->forEachPlacedMasterObstructionGeometry(instance, visitor);
  EXPECT_TRUE(vias.empty());
  EXPECT_TRUE(polygons.empty());
  masters.setObs(master, {.layer_clauses = {{.layer = TechLayerId{m2.entity()},
                                            .flags = LibraryObsLayerFlag::kHasDesignRuleWidth,
                                            .design_rule_width = 9,
                                            .geometry = {.polygons = {{.points = {{1, 2}, {5, 2}, {5, 4}, {1, 4}}}}}}},
                          .vias = {{.via = via, .origin = {7, 9}}}});
  service->forEachMasterObstructionGeometry(master, visitor);
  service->forEachPlacedMasterObstructionGeometry(instance, visitor);
  ASSERT_EQ(polygons.size(), 2u);
  EXPECT_EQ(polygons[0], (std::vector<Point>{{1, 2}, {5, 2}, {5, 4}, {1, 4}}));
  EXPECT_EQ(polygons[1], (std::vector<Point>{{102, 219}, {102, 215}, {104, 215}, {104, 219}}));
  ASSERT_EQ(vias.size(), 2u);
  EXPECT_EQ(vias[0].origin, (Point{7, 9}));
  EXPECT_EQ(vias[0].orientation, DesignOrientation::kN);
  EXPECT_EQ(vias[1].source, PhysicalGeometrySource::kMasterObstruction);
  EXPECT_EQ(vias[1].tech_via, via);
  EXPECT_EQ(vias[1].origin, (Point{109, 213}));
  EXPECT_EQ(vias[1].orientation, DesignOrientation::kE);
}

TEST_F(PhysicalDesignServiceFixture, ViaQueriesRequireOneDefinitionAndNormalizeStackOrder)
{
  EXPECT_THROW((void) service->viaName({}, {}), std::invalid_argument);
  EXPECT_THROW((void) service->viaName(via, design_via), std::invalid_argument);
  EXPECT_THROW((void) service->routingViaLayers({}, {}), std::invalid_argument);
  EXPECT_THROW((void) service->routingViaLayers(via, design_via), std::invalid_argument);
  EXPECT_EQ(service->viaName(via, {}), "VIA12");
  EXPECT_EQ(service->viaName({}, design_via), "LOCAL_VIA");
  std::vector<TechViaMasterId> tech_ids;
  service->forEachTechVia([&](auto id, const auto& value, const TechViaGeometry& geometry) {
    tech_ids.push_back(id);
    EXPECT_EQ(value.name, service->viaName(id, {}));
    EXPECT_EQ(geometry.bounding_box, (Rect{-3, -3, 3, 3}));
  });
  EXPECT_EQ(tech_ids, (std::vector<TechViaMasterId>{via}));
  std::vector<DesignViaId> design_ids;
  service->forEachDesignVia([&](auto id, const DesignVia& value) {
    design_ids.push_back(id);
    EXPECT_EQ(value.name, service->viaName({}, id));
  });
  EXPECT_EQ(design_ids, (std::vector<DesignViaId>{design_via}));
  const auto reversed = design.routingStorage().createVia(
      {.name = "REVERSED", .rectangles = {{.layer = TechLayerId{m2.entity()}, .rectangle = {0, 0, 4, 6}},
                                          {.layer = TechLayerId{cut.entity()}, .rectangle = {1, 2, 3, 4}},
                                          {.layer = TechLayerId{m1.entity()}, .rectangle = {0, 1, 4, 5}}}});
  for (const auto layers : {service->routingViaLayers(via, {}), service->routingViaLayers({}, design_via),
                            service->routingViaLayers({}, reversed)}) {
    EXPECT_EQ(layers.bottom, m1);
    EXPECT_EQ(layers.top, m2);
  }
  const auto one_sided = design.routingStorage().createVia(
      {.name = "ONE_SIDE", .rectangles = {{.layer = TechLayerId{m1.entity()}, .rectangle = {1, 2, 3, 4}}}});
  EXPECT_THROW((void) service->routingViaLayers({}, one_sided), std::invalid_argument);
}

TEST_F(PhysicalDesignServiceFixture, RejectsRestoredViasWithMissingStaleOrUnorderedConductors)
{
  auto& registry = tech.techRegistry().registry();
  const auto detached = tech.routingLayerStorage().createLayer({.name = "UNORDERED"}, {});
  const auto stale = registry.create();
  registry.destroy(stale);
  auto& geometry = registry.get<TechViaGeometry>(via.entity());
  geometry.bottom_layer = TechConductorLayerRef{};
  EXPECT_THROW((void) service->routingViaLayers(via, {}), std::invalid_argument);
  std::vector<TechLayerId> layers;
  service->forEachTechViaGeometry(via, {.rectangle = [&](const auto& shape) { layers.push_back(shape.layer); }});
  EXPECT_EQ(layers, (std::vector<TechLayerId>{TechLayerId{cut.entity()}, TechLayerId{m2.entity()}}));
  for (const auto invalid : {TechRoutingLayerId{}, TechRoutingLayerId{stale}, TechRoutingLayerId{cut.entity()}, detached}) {
    SCOPED_TRACE(invalid.packed());
    geometry.bottom_layer = invalid;
    geometry.top_layer = m2;
    EXPECT_THROW((void) service->routingViaLayers(via, {}), std::invalid_argument);
    geometry.bottom_layer = m1;
    geometry.top_layer = invalid;
    EXPECT_THROW((void) service->routingViaLayers(via, {}), std::invalid_argument);
  }
  geometry.top_layer = m1;
  EXPECT_THROW((void) service->routingViaLayers(via, {}), std::invalid_argument);
}

TEST_F(PhysicalDesignServiceFixture, ExpandsViaArrayGeometryInPlacementOrderAndRetainsDesignMasks)
{
  const DesignRouteVia route{.origin = {.position = {10, 20}},
                             .via = {.design_via = design_via, .orientation = DesignOrientation::kW,
                                     .flags = DesignWireViaFlag::kHasArray, .rows = 2, .columns = 2, .step_x = 6, .step_y = -8}};
  std::vector<Rect> rectangles;
  const PhysicalGeometryVisitor visitor{.rectangle = [&](const auto& shape) { rectangles.push_back(shape.rectangle); }};
  visitViaPlacement(*service, {}, visitor);
  EXPECT_TRUE(rectangles.empty());
  forEachRouteViaPlacement(route, [&](const PhysicalViaPlacement& placement) {
    EXPECT_EQ(placement.design_via, design_via);
    EXPECT_EQ(placement.orientation, DesignOrientation::kW);
    visitViaPlacement(*service, placement, visitor);
  });
  EXPECT_EQ(rectangles, (std::vector<Rect>{{6, 21, 8, 23}, {12, 21, 14, 23}, {6, 13, 8, 15}, {12, 13, 14, 15}}));
  rectangles.clear();
  visitViaPlacement(*service, {.tech_via = via, .origin = {10, 20}}, visitor);
  EXPECT_EQ(rectangles, (std::vector<Rect>{{8, 18, 12, 22}, {9, 19, 11, 21}, {7, 17, 13, 23}}));
  std::vector<Point> points;
  service->forEachDesignViaGeometry(design_via, {.polygon = [&](const PhysicalLayerPolygon& shape) {
    EXPECT_EQ(shape.layer, TechLayerId{m2.entity()});
    EXPECT_EQ(shape.source, PhysicalGeometrySource::kDesignVia);
    EXPECT_EQ(shape.mask, 1u);
    points.assign(shape.points.begin(), shape.points.end());
  }});
  EXPECT_EQ(points, (std::vector<Point>{{1, 1}, {3, 1}, {3, 2}, {1, 2}}));
}

TEST_F(PhysicalDesignServiceFixture, EnumeratesViaGenerateRuleClauses)
{
  std::size_t visited = 0;
  service->forEachTechViaRuleGenerate(
      [&](TechViaRuleGenerateId id, const TechViaRuleGenerate& rule, const TechViaRuleGenerateBottomLayer& bottom,
          const TechViaRuleGenerateCutLayer& cut_clause, const TechViaRuleGenerateTopLayer& top) {
        ++visited;
        EXPECT_EQ(id, generated_via_rule);
        EXPECT_EQ(rule.name, "VIA12_GEN");
        EXPECT_TRUE(rule.isDefault());
        EXPECT_EQ(bottom.layer, TechConductorLayerRef{m1});
        EXPECT_EQ(bottom.enclosure_overhang1, 1);
        EXPECT_EQ(bottom.enclosure_overhang2, 2);
        EXPECT_EQ(cut_clause.layer, cut);
        EXPECT_EQ(cut_clause.cut_rect, (Rect{-2, -3, 2, 3}));
        EXPECT_EQ(cut_clause.spacing_x, 2);
        EXPECT_EQ(cut_clause.spacing_y, 4);
        EXPECT_EQ(top.layer, TechConductorLayerRef{m2});
        EXPECT_EQ(top.enclosure_overhang1, 3);
        EXPECT_EQ(top.enclosure_overhang2, 4);
      });
  EXPECT_EQ(visited, 1u);
}

TEST_F(PhysicalDesignServiceFixture, ExpandsGeneratedDesignViaWithOriginOffsetsAndOrientation)
{
  const auto generated_via = design.routingStorage().createVia(
      DesignVia{.name = "LOCAL_GENERATED",
                     .flags = DesignViaFlag::kGenerated,
                     .generated = {.via_rule = generated_via_rule,
                                   .bottom_layer = m1,
                                   .cut_layer = cut,
                                   .top_layer = m2,
                                   .flags = DesignGeneratedViaFlag::kHasRowCol | DesignGeneratedViaFlag::kHasOrigin
                                            | DesignGeneratedViaFlag::kHasOffset,
                                   .cut_size_x = 4,
                                   .cut_size_y = 6,
                                   .cut_spacing_x = 2,
                                   .cut_spacing_y = 4,
                                   .bottom_enclosure_x = 1,
                                   .bottom_enclosure_y = 2,
                                   .top_enclosure_x = 3,
                                   .top_enclosure_y = 4,
                                   .row_count = 2,
                                   .column_count = 3,
                                   .origin = {1, -1},
                                   .bottom_offset = {3, 5},
                                   .top_offset = {-2, 4}}});

  const auto layers = service->routingViaLayers({}, generated_via);
  EXPECT_EQ(layers.bottom, m1);
  EXPECT_EQ(layers.top, m2);
  service->forEachDesignViaGeometry(generated_via, {.polygon = [](const auto&) { ADD_FAILURE() << "unexpected generated polygon"; }});
  std::vector<PhysicalLayerRect> rectangles;
  const auto visitor = PhysicalGeometryVisitor{.rectangle = [&](const PhysicalLayerRect& shape) { rectangles.push_back(shape); }};
  service->forEachDesignViaGeometry(generated_via, {100, 200}, DesignOrientation::kN, visitor);
  ASSERT_EQ(rectangles.size(), 8u);
  EXPECT_EQ(rectangles[0].layer, TechLayerId{m1.entity()});
  EXPECT_EQ(rectangles[0].rectangle, (Rect{95, 194, 113, 214}));
  EXPECT_EQ(rectangles[1].layer, TechLayerId{cut.entity()});
  EXPECT_EQ(rectangles[1].rectangle, (Rect{93, 191, 97, 197}));
  EXPECT_EQ(rectangles[6].rectangle, (Rect{105, 201, 109, 207}));
  EXPECT_EQ(rectangles[7].layer, TechLayerId{m2.entity()});
  EXPECT_EQ(rectangles[7].rectangle, (Rect{88, 191, 110, 215}));
  for (const auto& rectangle : rectangles) {
    EXPECT_EQ(rectangle.source, PhysicalGeometrySource::kDesignVia);
    EXPECT_EQ(rectangle.mask, 0u);
  }

  rectangles.clear();
  service->forEachDesignViaGeometry(generated_via, {100, 200}, DesignOrientation::kE, visitor);
  ASSERT_EQ(rectangles.size(), 8u);
  EXPECT_EQ(rectangles[0].rectangle, (Rect{94, 187, 114, 205}));
  EXPECT_EQ(rectangles[1].rectangle, (Rect{91, 203, 97, 207}));

  const auto net = design.netlistStorage().createSpecialNet(DesignNet{.name = "generated_via"});
  const auto shape = design.routingStorage().appendNetShape(
      net, DesignNetVia{.design_via = generated_via, .origins = {{100, 200}}, .orientation = DesignOrientation::kE});
  std::map<uint64_t, Rect> envelopes;
  const auto& placed_via = std::get<DesignNetVia>(design.routingStorage().netShapes(net).front().shape);
  ASSERT_TRUE(design.routingStorage().forEachViaLayerBounds(placed_via, [&](TechLayerId layer, Rect bounds) {
    const auto [it, inserted] = envelopes.try_emplace(layer.packed(), bounds);
    if (!inserted) it->second = it->second.united(bounds);
  }, true));
  EXPECT_EQ(design.routingStorage().netShapes(net).front().id, shape);
  ASSERT_EQ(envelopes.size(), 3u);
  for (const auto& [layer, envelope] : envelopes) {
    Rect expected{1, 1, 0, 0};
    for (const auto& rect : rectangles) {
      if (rect.layer.packed() == layer) expected = expected.united(rect.rectangle);
    }
    EXPECT_EQ(envelope, expected);
  }
}

TEST_F(PhysicalDesignServiceFixture, EnumeratesRegularAndSpecialNetPinsAndNdr)
{
  std::vector<DesignNetId> regular_nets;
  std::vector<DesignNetId> special_nets;
  service->forEachRegularNet([&](DesignNetId id, const DesignNet&) { regular_nets.push_back(id); });
  service->forEachSpecialNet([&](DesignNetId id, const DesignNet&) { special_nets.push_back(id); });
  EXPECT_EQ(regular_nets, (std::vector<DesignNetId>{regular}));
  EXPECT_EQ(special_nets, (std::vector<DesignNetId>{special}));
  EXPECT_EQ(design.netlistStorage().findRegularNet("signal"), regular);
  EXPECT_FALSE(design.netlistStorage().findRegularNet("VDD"));
  EXPECT_EQ(design.netlistStorage().findInstance("u0"), instance);
  EXPECT_FALSE(design.netlistStorage().findInstance("missing"));
  EXPECT_EQ(design.netlistStorage().findInstanceTerm(instance, "A"), instance_pin);
  EXPECT_FALSE(design.netlistStorage().findInstanceTerm(instance, "Y"));
  EXPECT_EQ(design.netlistStorage().findBlockTerm("in"), io_regular);
  EXPECT_FALSE(design.netlistStorage().findBlockTerm("missing"));
  EXPECT_EQ(library.cellMasterStorage().findCellMaster("CELL"), master);
  EXPECT_FALSE(library.cellMasterStorage().findCellMaster("missing"));
  EXPECT_EQ(library.masterTermStorage().findMasterTerm(master, "A"), term);
  EXPECT_FALSE(library.masterTermStorage().findMasterTerm(master, "missing"));
  const auto ports = service->masterPorts(term);
  ASSERT_EQ(ports.size(), 2u);
  EXPECT_EQ(ports[0], first_port);
  EXPECT_EQ(ports[1], second_port);

  std::vector<DesignInstanceTermId> instance_pins;
  std::vector<DesignBlockTermId> io_pins;
  service->forEachNetPin(
      regular,
      PhysicalNetPinVisitor{.instance_pin = [&](DesignInstanceTermId id, const DesignInstanceTerm& pin, const DesignInstance& owner,
                                                 const LibraryMasterTerm& master_term) {
                                instance_pins.push_back(id);
                                EXPECT_EQ(owner.name, "u0");
                                EXPECT_EQ(master_term.name, "A");
                                EXPECT_EQ(pin.instance, instance);
                                EXPECT_EQ(pin.master_term, term);
                                EXPECT_EQ(pin.net, regular);
                              },
                             .io_pin = [&](DesignBlockTermId id, const DesignBlockTerm&) { io_pins.push_back(id); }});
  EXPECT_EQ(instance_pins, (std::vector<DesignInstanceTermId>{instance_pin}));
  EXPECT_EQ(io_pins, (std::vector<DesignBlockTermId>{io_regular}));

  std::vector<DesignBlockTermId> special_io_pins;
  service->forEachNetPin(special, PhysicalNetPinVisitor{.io_pin = [&](DesignBlockTermId id, const DesignBlockTerm&) { special_io_pins.push_back(id); }});
  EXPECT_EQ(special_io_pins, (std::vector<DesignBlockTermId>{io_special}));
  const auto ndr = service->nonDefaultRule(regular);
  EXPECT_TRUE(ndr);
  EXPECT_FALSE(ndr.tech_rule);
  EXPECT_EQ(ndr.design_rule, design_ndr);
  EXPECT_FALSE(service->nonDefaultRule(special));
  const auto tech_ndr = tech.nonDefaultRuleStorage().createNonDefaultRule({.name = "WIDE_TECH"});
  const auto empty_net = design.netlistStorage().createNet(
      {.name = "empty", .flags = DesignNetFlag::kHasNonDefaultRule, .non_default_rule = tech_ndr});
  const auto reference = service->nonDefaultRule(empty_net);
  EXPECT_TRUE(reference);
  EXPECT_EQ(reference.tech_rule, tech_ndr);
  EXPECT_FALSE(reference.design_rule);
  service->forEachNetPin(empty_net, {.instance_pin = [](auto, const auto&, const auto&, const auto&) { ADD_FAILURE(); },
                                    .io_pin = [](auto, const auto&) { ADD_FAILURE(); }});
}

TEST_F(PhysicalDesignServiceFixture, PreservesIndependentBlockPinGeometryAndPlacements)
{
  auto& netlist = design.netlistStorage();
  const auto terminal = netlist.createBlockTerm(
      DesignBlockTerm{.name = "two_physical_pins"},
      {{.flags = DesignBlockPinFlag::kExplicit | DesignBlockPinFlag::kHasPlacement,
        .placement_status = DesignPlacementStatus::kFixed,
        .origin = {100, 200},
        .rectangles = {{.layer = TechLayerId{m1.entity()}, .rectangle = {0, 0, 10, 20}}}},
       {.flags = DesignBlockPinFlag::kExplicit | DesignBlockPinFlag::kHasPlacement,
        .placement_status = DesignPlacementStatus::kFixed,
        .origin = {300, 400},
        .rectangles = {{.layer = TechLayerId{m2.entity()}, .rectangle = {0, 0, 20, 10}}}}});
  const auto ids = netlist.blockPins(terminal);
  ASSERT_EQ(ids.size(), 2u);
  EXPECT_TRUE(std::ranges::equal(service->blockPins(terminal), ids));
  std::vector<DesignBlockPinId> visited;
  service->forEachBlockPin(terminal, [&](auto id, const DesignBlockPin& value) {
    visited.push_back(id);
    EXPECT_EQ(value.term, terminal);
    EXPECT_EQ(&value, &service->blockPin(id));
  });
  EXPECT_TRUE(std::ranges::equal(visited, ids));
  std::vector<Rect> rectangles;
  const PhysicalGeometryVisitor visitor{.rectangle = [&](const PhysicalLayerRect& shape) {
    rectangles.push_back(shape.rectangle);
  }};
  service->forEachBlockPinGeometry(ids[0], visitor);
  EXPECT_EQ(rectangles, (std::vector<Rect>{{100, 200, 110, 220}}));
  rectangles.clear();
  service->forEachBlockPinGeometry(ids[1], visitor);
  EXPECT_EQ(rectangles, (std::vector<Rect>{{300, 400, 320, 410}}));
  rectangles.clear();
  service->forEachIoPinGeometry(terminal, visitor);
  EXPECT_EQ(rectangles, (std::vector<Rect>{{100, 200, 110, 220}, {300, 400, 320, 410}}));
}

TEST_F(PhysicalDesignServiceFixture, IoPortVisitorsTransformPolygonsAndViaMasksIndependentlyOfUnplacedPins)
{
  const auto terminal = design.netlistStorage().createBlockTerm(
      {.name = "mixed"},
      {{.flags = DesignBlockPinFlag::kExplicit,
        .rectangles = {{.layer = TechLayerId{m1.entity()}, .rectangle = {-1, 2, 6, 8}, .flags = DesignPinShapeFlag::kHasSpacing, .spacing = 7}}},
       {.flags = DesignBlockPinFlag::kExplicit | DesignBlockPinFlag::kHasPlacement,
        .placement_status = DesignPlacementStatus::kFixed,
        .origin = {10, 20},
        .orientation = DesignOrientation::kW,
        .polygons = {{.layer = TechLayerId{m2.entity()}, .points = {{1, 2}, {3, 2}, {3, 4}, {1, 4}},
                      .flags = DesignPinShapeFlag::kHasMask | DesignPinShapeFlag::kHasDesignRuleWidth, .mask = 3, .design_rule_width = 9}},
        .vias = {{.design_via = design_via, .origin = {5, 6}, .flags = DesignPinViaFlag::kHasMask,
                  .top_mask = 1, .cut_mask = 2, .bottom_mask = 3}}}});
  const auto pins = service->blockPins(terminal);
  ASSERT_EQ(pins.size(), 2u);
  std::vector<PhysicalLayerRect> rectangles;
  service->forEachBlockPinGeometry(pins.front(), {.rectangle = [&](const auto& shape) { rectangles.push_back(shape); }});
  ASSERT_EQ(rectangles.size(), 1u);
  EXPECT_EQ(rectangles.front().source, PhysicalGeometrySource::kIoPin);
  EXPECT_EQ(rectangles.front().rectangle, (Rect{-1, 2, 6, 8}));
  EXPECT_EQ(rectangles.front().spacing, 7);
  std::vector<std::vector<Point>> polygons;
  std::vector<PhysicalViaPlacement> placements;
  service->forEachIoPinGeometry(terminal, {
      .polygon = [&](const PhysicalLayerPolygon& shape) {
        EXPECT_EQ(shape.layer, TechLayerId{m2.entity()});
        EXPECT_EQ(shape.source, PhysicalGeometrySource::kIoPin);
        EXPECT_EQ(shape.mask, 3u);
        EXPECT_EQ(shape.design_rule_width, 9);
        polygons.emplace_back(shape.points.begin(), shape.points.end());
      },
      .via = [&](const auto& value) { placements.push_back(value); }});
  ASSERT_EQ(polygons.size(), 1u);
  EXPECT_EQ(polygons.front(), (std::vector<Point>{{8, 21}, {8, 23}, {6, 23}, {6, 21}}));
  ASSERT_EQ(placements.size(), 1u);
  const auto& placement = placements.front();
  EXPECT_EQ(placement.source, PhysicalGeometrySource::kIoPin);
  EXPECT_EQ(placement.design_via, design_via);
  EXPECT_EQ(placement.origin, (Point{4, 25}));
  EXPECT_EQ(placement.orientation, DesignOrientation::kW);
  EXPECT_EQ(placement.flags, DesignPinViaFlag::kHasMask);
  EXPECT_EQ(placement.top_mask, 1u);
  EXPECT_EQ(placement.cut_mask, 2u);
  EXPECT_EQ(placement.bottom_mask, 3u);
}

TEST_F(PhysicalDesignServiceFixture, SkipsUnresolvedInstancePinWithoutSuppressingIoPins)
{
  design.designRegistry().registry().get<DesignInstanceTerm>(instance_pin.entity()).master_term = {};
  std::vector<DesignBlockTermId> io_pins;
  service->forEachNetPin(regular, {.instance_pin = [](auto, const auto&, const auto&, const auto&) { ADD_FAILURE(); },
                                  .io_pin = [&](auto id, const auto&) { io_pins.push_back(id); }});
  EXPECT_EQ(io_pins, (std::vector<DesignBlockTermId>{io_regular}));
}

TEST_F(PhysicalDesignServiceFixture, SupportsPartialNetPinVisitors)
{
  std::vector<DesignInstanceTermId> instance_pins;
  service->forEachNetPin(
      regular,
      PhysicalNetPinVisitor{.instance_pin = [&](DesignInstanceTermId id, const DesignInstanceTerm&, const DesignInstance&,
                                                 const LibraryMasterTerm&) { instance_pins.push_back(id); }});
  EXPECT_EQ(instance_pins, (std::vector<DesignInstanceTermId>{instance_pin}));

  std::vector<DesignBlockTermId> io_pins;
  service->forEachNetPin(regular, PhysicalNetPinVisitor{.io_pin = [&](DesignBlockTermId id, const DesignBlockTerm&) { io_pins.push_back(id); }});
  EXPECT_EQ(io_pins, (std::vector<DesignBlockTermId>{io_regular}));
}

TEST_F(PhysicalDesignServiceFixture, ResolvesMasterTermByIdAfterUnrelatedTermCreation)
{
  const auto unrelated_master = library.cellMasterStorage().createCellMaster(LibraryCellMaster{.name = "UNRELATED"});
  static_cast<void>(library.masterTermStorage().createMasterTerm(unrelated_master, LibraryMasterTerm{.name = "A"}));
  std::size_t visited = 0;
  service->forEachNetPin(regular,
                        PhysicalNetPinVisitor{.instance_pin = [&](DesignInstanceTermId id, const DesignInstanceTerm& pin,
                                                                 const DesignInstance& owner, const LibraryMasterTerm& value) {
                          EXPECT_EQ(id, instance_pin);
                          EXPECT_EQ(owner.name, "u0");
                          EXPECT_EQ(pin.instance, instance);
                          EXPECT_EQ(pin.master_term, term);
                          EXPECT_EQ(value.name, "A");
                          ++visited;
                        }});
  EXPECT_EQ(visited, 1u);
}

TEST_F(PhysicalDesignServiceFixture, ReturnsPlacedMasterObsAndRoutingBlockages)
{
  std::vector<PhysicalLayerRect> master_obstructions;
  service->forEachPlacedMasterObstructionGeometry(
      instance, PhysicalGeometryVisitor{.rectangle = [&](const PhysicalLayerRect& shape) { master_obstructions.push_back(shape); }});
  ASSERT_EQ(master_obstructions.size(), 1u);
  EXPECT_EQ(master_obstructions.front().rectangle, (Rect{108, 209, 112, 213}));
  EXPECT_EQ(master_obstructions.front().source, PhysicalGeometrySource::kMasterObstruction);
  EXPECT_EQ(master_obstructions.front().spacing, 7);

  const auto cut_blockage = design.constraintStorage().createBlockage(
      {.kind = DesignBlockageKind::kRouting, .flags = DesignBlockageFlag::kHasLayer, .layer = TechLayerId{cut.entity()},
       .geometry = {.rects = {{5, 6, 7, 8}}}});
  const auto placement_blockage = design.constraintStorage().createBlockage(
      {.kind = DesignBlockageKind::kPlacement, .geometry = {.rects = {{1, 2, 3, 4}}}});
  EXPECT_THROW(service->forEachRoutingBlockageGeometry(placement_blockage, {}), std::invalid_argument);
  EXPECT_NO_THROW(service->forEachRoutingBlockageGeometry(blockage, {}));
  std::vector<DesignBlockageId> cut_blockages;
  service->forEachCutBlockage([&](auto id, const auto& value) {
    cut_blockages.push_back(id);
    EXPECT_EQ(value.layer, TechLayerId{cut.entity()});
  });
  EXPECT_EQ(cut_blockages, (std::vector<DesignBlockageId>{cut_blockage}));
  EXPECT_THROW(service->forEachRoutingBlockageGeometry(cut_blockage, {}), std::invalid_argument);

  std::vector<DesignBlockageId> blockages;
  service->forEachRoutingBlockage([&](DesignBlockageId id, const DesignBlockage& value) {
    blockages.push_back(id);
    EXPECT_EQ(value.layer, TechLayerId{m2.entity()});
  });
  EXPECT_EQ(blockages, (std::vector<DesignBlockageId>{blockage}));

  std::vector<PhysicalLayerRect> blockage_rectangles;
  std::vector<std::vector<Point>> blockage_polygons;
  service->forEachRoutingBlockageGeometry(
      blockage,
      PhysicalGeometryVisitor{.rectangle = [&](const PhysicalLayerRect& shape) { blockage_rectangles.push_back(shape); },
                              .polygon = [&](const PhysicalLayerPolygon& shape) {
                                blockage_polygons.emplace_back(shape.points.begin(), shape.points.end());
                              }});
  ASSERT_EQ(blockage_rectangles.size(), 1u);
  EXPECT_EQ(blockage_rectangles.front().layer, TechLayerId{m2.entity()});
  EXPECT_EQ(blockage_rectangles.front().rectangle, (Rect{300, 310, 340, 360}));
  EXPECT_EQ(blockage_rectangles.front().mask, 3u);
  ASSERT_EQ(blockage_polygons.size(), 1u);
  EXPECT_EQ(blockage_polygons.front(), (std::vector<Point>{{400, 400}, {420, 400}, {420, 430}, {400, 430}}));
}

}  // namespace
}  // namespace eccdb

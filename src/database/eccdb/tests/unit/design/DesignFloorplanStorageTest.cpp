// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences; Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

#include <cstdint>
#include <limits>
#include <stdexcept>
#include <type_traits>
#include <utility>
#include <vector>

#include "DesignTestFixture.h"
#include "design/floorplan/model/FloorplanComponents.h"
#include "design/global/model/DesignGlobalComponents.h"

namespace eccdb {
namespace {

static_assert(!std::is_copy_constructible_v<DesignStore>);
static_assert(!std::is_move_constructible_v<DesignStore>);
static_assert(std::is_same_v<DesignRegistry::entity_type, DesignEntity>);
static_assert(sizeof(DesignEntity) * 8 == ActiveDesignEntitySchema::storage_bits);
static_assert(entt::entt_traits<DesignEntity>::entity_mask == ActiveDesignEntitySchema::entity_mask);
static_assert(entt::entt_traits<DesignEntity>::version_mask == ActiveDesignEntitySchema::version_mask);

TEST_F(DesignStorageTest, StoresRootRowsTracksAndGCellsInOneRegistry)
{
  auto& global = design.globalStorage();
  auto& floorplan = design.floorplanStorage();

  global.setInfo(DesignInfo{.name = "simple", .database_units_per_micron = 1000});
  global.setDieArea(DesignDieArea{.boundary = {{0, 0}, {8000, 0}, {8000, 8000}, {0, 8000}}});

  EXPECT_EQ(global.info().name, "simple");
  EXPECT_EQ(global.dieBounds(), (Rect{0, 0, 8000, 8000}));
  EXPECT_EQ(floorplan.coreBounds(), global.dieBounds());

  const auto row0 = floorplan.createRow(DesignRow{.name = "ROW0",
                                                  .site = site,
                                                  .origin = {100, 200},
                                                  .orientation = DesignOrientation::kN,
                                                  .repeat_count_x = 3,
                                                  .repeat_count_y = 1,
                                                  .step_x = 20,
                                                  .step_y = 0});
  const auto row1 = floorplan.createRow(DesignRow{.name = "ROW1",
                                                  .site = site,
                                                  .origin = {100, 300},
                                                  .orientation = DesignOrientation::kE,
                                                  .repeat_count_x = 1,
                                                  .repeat_count_y = 2,
                                                  .step_x = 0,
                                                  .step_y = 20});
  const auto tracks = floorplan.createTrackGrid(DesignTrackGrid{.axis = DesignAxis::kX,
                                                                .start = 50,
                                                                .track_count = 100,
                                                                .step = 80,
                                                                .flags = DesignTrackGridFlag::kHasMask,
                                                                .mask = 1,
                                                                .layers = {routing_layer}});
  const auto gcells = floorplan.createGCellGrid(DesignGCellGrid{.axis = DesignAxis::kY, .start = 0, .line_count = 20, .step = 400});

  EXPECT_EQ(floorplan.rowBounds(row0), (Rect{100, 200, 160, 240}));
  EXPECT_EQ(floorplan.rowBounds(row1), (Rect{100, 300, 140, 340}));
  EXPECT_EQ(floorplan.coreBounds(), (Rect{100, 200, 160, 340}));
  EXPECT_EQ(floorplan.findRow("ROW0"), row0);
  EXPECT_EQ(floorplan.trackGrid(tracks).layers.front(), routing_layer);
  EXPECT_EQ(floorplan.trackGridsForLayer(routing_layer), (std::vector<DesignTrackGridId>{tracks}));
  EXPECT_EQ(floorplan.trackCoordinates(tracks).front(), 50);
  EXPECT_EQ(floorplan.trackCoordinates(tracks).back(), 7970);
  EXPECT_EQ(floorplan.gcellGrid(gcells).line_count, 20u);
  EXPECT_EQ(floorplan.rowCount(), 2u);
  EXPECT_EQ(floorplan.trackGridCount(), 1u);
  EXPECT_EQ(floorplan.gcellGridCount(), 1u);
  EXPECT_TRUE(floorplan.referencesSite(site));

  const auto& registry = design.designRegistry().registry();
  EXPECT_TRUE((registry.all_of<DesignRoot, DesignInfo, DesignDieArea>(design.rootId().entity())));
  EXPECT_TRUE(registry.all_of<DesignRow>(row0.entity()));
  EXPECT_TRUE(registry.all_of<DesignTrackGrid>(tracks.entity()));
  EXPECT_TRUE(registry.all_of<DesignGCellGrid>(gcells.entity()));
}

TEST_F(DesignStorageTest, ValidatesGlobalAndFloorplanReferences)
{
  auto& global = design.globalStorage();
  auto& floorplan = design.floorplanStorage();

  EXPECT_THROW(global.setInfo(DesignInfo{}), std::invalid_argument);
  EXPECT_NO_THROW(global.setDieArea(DesignDieArea{.boundary = {{0, 0}, {0, 10}}}));
  EXPECT_EQ(global.dieBounds(), (Rect{0, 0, 0, 10}));
  EXPECT_THROW(global.setDieArea(DesignDieArea{.boundary = {{10, 0}, {0, 10}}}), std::invalid_argument);
  EXPECT_THROW(global.setDieArea(DesignDieArea{.boundary = {{0, 0}, {10, 10}, {0, 20}, {-10, 10}}}), std::invalid_argument);
  EXPECT_THROW(global.setDieArea(DesignDieArea{.boundary = {{0, 0}, {40, 0}, {40, 40}, {10, 40}, {10, 10}, {30, 10}, {30, 30}, {0, 30}}}),
               std::invalid_argument);
  EXPECT_NO_THROW(global.setDieArea(DesignDieArea{.boundary = {{0, 0}, {100, 0}, {100, 40}, {40, 40}, {40, 100}, {0, 100}}}));
  EXPECT_EQ(global.dieBounds(), (Rect{0, 0, 100, 100}));

  global.setDieArea(DesignDieArea{.boundary = {{0, 0}, {100, 100}}});
  const auto row = floorplan.createRow(DesignRow{.name = "ROW0", .site = site, .repeat_count_x = 2, .repeat_count_y = 1, .step_x = 20});
  EXPECT_THROW((void) floorplan.createRow(DesignRow{.name = "ROW0", .site = site}), std::invalid_argument);
  const auto layerless_tracks = floorplan.createTrackGrid(DesignTrackGrid{.track_count = 1, .step = 1});
  EXPECT_TRUE(floorplan.contains(layerless_tracks));
  EXPECT_THROW((void) floorplan.createTrackGrid(DesignTrackGrid{.track_count = 0, .step = 1}), std::invalid_argument);
  EXPECT_THROW((void) floorplan.createTrackGrid(DesignTrackGrid{.axis = static_cast<DesignAxis>(255), .track_count = 1, .step = 1}),
               std::invalid_argument);
  EXPECT_THROW(
      (void) floorplan.createTrackGrid(DesignTrackGrid{.start = std::numeric_limits<int32_t>::max() - 1, .track_count = 2, .step = 2}),
      std::overflow_error);
  EXPECT_THROW((void) floorplan.createGCellGrid(DesignGCellGrid{.line_count = 1, .step = 0}), std::invalid_argument);

  EXPECT_TRUE(floorplan.destroyRow(row));
  EXPECT_FALSE(floorplan.destroyRow(row));
  EXPECT_EQ(floorplan.coreBounds(), global.dieBounds());
}

TEST_F(DesignStorageTest, DerivesCoreFromNonPadRowsAndSupportsExplicitCore)
{
  auto& floorplan = design.floorplanStorage();
  design.globalStorage().setDieArea(DesignDieArea{.boundary = {{0, 0}, {1000, 1000}}});
  const auto pad_site
      = library.siteStorage().createSite(LibrarySite{.name = "PAD", .width = 100, .height = 200, .site_class = LibrarySiteClass::kPad});

  const auto core_row = floorplan.createRow(DesignRow{
      .name = "CORE_ROW", .site = site, .origin = {100, 100}, .repeat_count_x = 3, .repeat_count_y = 1, .flags = DesignRowFlag::kHasDo});
  static_cast<void>(floorplan.createRow(DesignRow{.name = "PAD_ROW", .site = pad_site, .origin = {500, 500}}));

  EXPECT_EQ(floorplan.row(core_row).step_x, 20);
  EXPECT_EQ(floorplan.row(core_row).flags & DesignRowFlag::kHasStep, 0u);
  EXPECT_EQ(floorplan.coreBounds(), (Rect{100, 100, 160, 140}));

  floorplan.setCoreArea(DesignCoreArea{.boundary = {{50, 50}, {400, 50}, {400, 300}, {200, 300}, {200, 500}, {50, 500}}});
  EXPECT_TRUE(floorplan.hasCoreArea());
  EXPECT_EQ(floorplan.coreBounds(), (Rect{50, 50, 400, 500}));
  EXPECT_EQ(floorplan.coreBoundary().size(), 6u);
}

TEST_F(DesignStorageTest, BoundaryValuesPreservePointOrderAndRejectInvalidReplacement)
{
  auto& global = design.globalStorage();
  auto& floorplan = design.floorplanStorage();
  const std::vector<Point> die_boundary{{100, 100}, {100, 0}, {0, 0}, {0, 100}};
  const std::vector<Point> core_boundary{{10, 10}, {90, 10}, {90, 40}, {40, 40}, {40, 90}, {10, 90}};
  global.setDieArea(DesignDieArea{.boundary = die_boundary});
  floorplan.setCoreArea(DesignCoreArea{.boundary = core_boundary});

  EXPECT_EQ(global.dieArea().boundary, die_boundary);
  EXPECT_EQ(floorplan.coreArea().boundary, core_boundary);
  EXPECT_EQ(global.dieBounds(), (Rect{0, 0, 100, 100}));
  EXPECT_EQ(floorplan.coreBounds(), (Rect{10, 10, 90, 90}));

  const auto epoch = design.routingStorage().geometryEpoch();
  EXPECT_THROW(global.setDieArea(DesignDieArea{.boundary = {{0, 0}, {10, 10}, {0, 20}, {-10, 10}}}),
               std::invalid_argument);
  EXPECT_THROW(floorplan.setCoreArea(DesignCoreArea{.boundary = {{10, 10}}}), std::invalid_argument);
  EXPECT_EQ(global.dieArea().boundary, die_boundary);
  EXPECT_EQ(floorplan.coreArea().boundary, core_boundary);
  EXPECT_EQ(design.routingStorage().geometryEpoch(), epoch);
}

TEST_F(DesignStorageTest, ValidatesRowsAndProvidesLayerTrackQueries)
{
  auto& floorplan = design.floorplanStorage();
  EXPECT_THROW((void) floorplan.createRow(
                   DesignRow{.name = "GRID", .site = site, .repeat_count_x = 2, .repeat_count_y = 2, .flags = DesignRowFlag::kHasDo}),
               std::invalid_argument);

  const auto second_layer_entity = tech.registry().create();
  tech.registry().emplace<TechLayerInfo>(second_layer_entity, TechLayerInfo{.name = "M2", .mask_count = 3});
  tech.registry().emplace<TechRoutingLayer>(second_layer_entity, TechRoutingLayer{});
  const TechRoutingLayerId second_layer{second_layer_entity};

  const auto first = floorplan.createTrackGrid(
      DesignTrackGrid{.axis = DesignAxis::kX, .start = 10, .track_count = 3, .step = 10, .layers = {routing_layer, second_layer}});
  const auto second = floorplan.createTrackGrid(DesignTrackGrid{.axis = DesignAxis::kX,
                                                                .start = 20,
                                                                .track_count = 3,
                                                                .step = 10,
                                                                .flags = DesignTrackGridFlag::kHasMask,
                                                                .mask = 2,
                                                                .layers = {second_layer}});

  EXPECT_EQ(floorplan.trackGridsForLayer(second_layer), (std::vector<DesignTrackGridId>{first, second}));
  EXPECT_EQ(floorplan.trackCoordinates(second_layer, DesignAxis::kX), (std::vector<int32_t>{10, 20, 30, 40}));
  EXPECT_TRUE(floorplan.trackCoordinates(second_layer, DesignAxis::kY).empty());
  EXPECT_THROW((void) floorplan.createTrackGrid(DesignTrackGrid{.track_count = 1, .step = 10, .layers = {routing_layer, routing_layer}}),
               std::invalid_argument);
  EXPECT_THROW((void) floorplan.createTrackGrid(DesignTrackGrid{
                   .track_count = 1, .step = 10, .flags = DesignTrackGridFlag::kHasMask, .mask = 4, .layers = {second_layer}}),
               std::invalid_argument);
}

TEST_F(DesignStorageTest, ReplacingRowsPreservesMatchingIdsAndRetiresOmittedRowsOnlyAfterValidation)
{
  auto& floorplan = design.floorplanStorage();
  const auto retained = floorplan.createRow({.name = "retain", .site = site});
  const auto retired = floorplan.createRow({.name = "retire", .site = site});
  const DesignRow updated{.name = "retain", .site = site, .origin = {15, 20}, .orientation = DesignOrientation::kFW,
                          .repeat_count_y = 3};
  const DesignRow added{.name = "new", .site = site, .orientation = DesignOrientation::kFE, .repeat_count_x = 3};
  EXPECT_THROW((void) floorplan.replaceRows({updated, updated}), std::invalid_argument);
  EXPECT_THROW((void) floorplan.replaceRows({updated, {.name = "bad"}}), std::invalid_argument);
  EXPECT_EQ(floorplan.row(retained).origin, Point{});
  EXPECT_EQ(floorplan.rows(), (std::vector<DesignRowId>{retained, retired}));

  const auto replacement = floorplan.replaceRows({added, updated});
  ASSERT_EQ(replacement.size(), 2u);
  EXPECT_EQ(replacement.front(), floorplan.findRow("new"));
  EXPECT_EQ(replacement.back(), retained);
  EXPECT_FALSE(floorplan.findRow("retire"));
  EXPECT_FALSE(floorplan.contains(retired));
  EXPECT_THROW((void) floorplan.row(retired), std::out_of_range);
  EXPECT_EQ(floorplan.rowBounds(retained), (Rect{15, 20, 55, 80}));
  EXPECT_EQ(floorplan.rowBounds(replacement.front()), (Rect{0, 0, 120, 20}));
  EXPECT_EQ(floorplan.row(retained).flags, DesignRowFlag::kHasDo);
  EXPECT_EQ(floorplan.row(retained).step_y, 20);
  EXPECT_EQ(floorplan.row(replacement.front()).step_x, 40);
  EXPECT_THROW(floorplan.updateRow(retained, added), std::invalid_argument);
  floorplan.updateRow(retained, {.name = "retain", .site = site, .step_y = 5});
  EXPECT_EQ(floorplan.row(retained).flags, DesignRowFlag::kHasDo | DesignRowFlag::kHasStep);
  floorplan.updateRow(retained, {.name = "retain", .site = site, .step_x = 5});
  EXPECT_EQ(floorplan.row(retained).step_x, 5);
  EXPECT_TRUE(floorplan.replaceRows({}).empty());
  EXPECT_FALSE(floorplan.referencesSite(site));
}

TEST_F(DesignStorageTest, ValidatesRowSyntaxAndPropertyTypesBeforeInstallingValues)
{
  auto& floorplan = design.floorplanStorage();
  const DesignRow row{.name = "ROW", .site = site,
                      .properties = {{"zone", "A", DesignPropertyType::kString}, {"count", "1", DesignPropertyType::kInteger},
                                     {"factor", "0.5", DesignPropertyType::kReal}}};
  const auto installed = floorplan.createRow(row);
  const auto reject = [&](auto edit) {
    auto invalid = row;
    edit(invalid);
    EXPECT_THROW(floorplan.updateRow(installed, invalid), std::invalid_argument);
  };
  reject([](DesignRow& value) { value.name.clear(); });
  reject([](DesignRow& value) { value.orientation = static_cast<DesignOrientation>(255); });
  reject([](DesignRow& value) { value.flags = 1u << 31; });
  reject([](DesignRow& value) { value.repeat_count_x = 0; });
  reject([](DesignRow& value) { value.repeat_count_y = 0; });
  reject([](DesignRow& value) { value.step_x = -1; });
  reject([](DesignRow& value) { value.step_y = -1; });
  reject([](DesignRow& value) { value.flags = DesignRowFlag::kHasStep; });
  reject([](DesignRow& value) { value.properties.back().name.clear(); });
  reject([](DesignRow& value) { value.properties.back().type = static_cast<DesignPropertyType>(255); });
  constexpr auto explicit_step = DesignRowFlag::kHasDo | DesignRowFlag::kHasStep;
  EXPECT_THROW(floorplan.updateRow(installed, {.name = "ROW", .site = site, .repeat_count_x = 2, .flags = explicit_step}),
               std::invalid_argument);
  EXPECT_THROW(floorplan.updateRow(installed, {.name = "ROW", .site = site, .repeat_count_y = 2, .flags = explicit_step}),
               std::invalid_argument);
  EXPECT_EQ(floorplan.rowBounds(installed), (Rect{0, 0, 20, 40}));
  ASSERT_EQ(floorplan.row(installed).properties.size(), 3u);
  EXPECT_EQ(floorplan.row(installed).properties.back().type, DesignPropertyType::kReal);
  EXPECT_EQ(floorplan.row(installed).properties.back().value, "0.5");
}

TEST_F(DesignStorageTest, InfersDoAndStepFromEachRowAxisButRejectsExplicitStepWithoutDo)
{
  auto& floorplan = design.floorplanStorage();
  const DesignRow single{.name = "ROW", .site = site};
  const auto id = floorplan.createRow(single);
  EXPECT_EQ(floorplan.row(id).flags, 0u);
  const auto check = [&](DesignRow input, uint32_t flags, Point step, Rect bounds) {
    floorplan.updateRow(id, input);
    EXPECT_EQ(floorplan.row(id).flags, flags);
    EXPECT_EQ(floorplan.row(id).step_x, step.x);
    EXPECT_EQ(floorplan.row(id).step_y, step.y);
    EXPECT_EQ(floorplan.rowBounds(id), bounds);
    input.flags = DesignRowFlag::kHasStep;
    EXPECT_THROW(floorplan.updateRow(id, input), std::invalid_argument);
    EXPECT_EQ(floorplan.row(id).flags, flags);
    EXPECT_EQ(floorplan.rowBounds(id), bounds);
    input.flags = flags;
    floorplan.updateRow(id, input);
    EXPECT_EQ(floorplan.rowBounds(id), bounds);
  };
  constexpr auto repeat = DesignRowFlag::kHasDo;
  constexpr auto explicit_step = repeat | DesignRowFlag::kHasStep;
  check({.name = "ROW", .site = site, .repeat_count_x = 2}, repeat, {20, 0}, {0, 0, 40, 40});
  check({.name = "ROW", .site = site, .repeat_count_y = 2}, repeat, {0, 40}, {0, 0, 20, 80});
  check({.name = "ROW", .site = site, .step_x = 7}, explicit_step, {7, 0}, {0, 0, 20, 40});
  check({.name = "ROW", .site = site, .step_y = 8}, explicit_step, {0, 8}, {0, 0, 20, 40});
  floorplan.updateRow(id, single);
  EXPECT_EQ(floorplan.row(id).flags, 0u);
  EXPECT_EQ(floorplan.row(id).step_y, 0);
}

TEST_F(DesignStorageTest, DerivesOnlyMissingRowStepsAndChecksSitesAndBounds)
{
  auto& floorplan = design.floorplanStorage();
  constexpr auto repeat = DesignRowFlag::kHasDo;
  const auto horizontal = floorplan.createRow({.name = "H", .site = site, .repeat_count_x = 2, .step_x = 7, .flags = repeat});
  const auto vertical = floorplan.createRow({.name = "V", .site = site, .repeat_count_y = 2, .step_y = 8, .flags = repeat});
  EXPECT_EQ(floorplan.rowBounds(horizontal), (Rect{0, 0, 27, 40}));
  EXPECT_EQ(floorplan.rowBounds(vertical), (Rect{0, 0, 20, 48}));
  EXPECT_THROW((void) floorplan.createRow({.name = "XY", .site = site, .repeat_count_x = 2, .repeat_count_y = 2,
                                           .step_y = 7, .flags = repeat}), std::invalid_argument);
  EXPECT_THROW((void) floorplan.createRow({.name = "YX", .site = site, .repeat_count_x = 2, .repeat_count_y = 2,
                                           .step_x = 7, .flags = repeat}), std::invalid_argument);
  auto& registry = library.libraryRegistry().registry();
  const LibrarySiteId stale{registry.create()};
  registry.destroy(stale.entity());
  for (const auto invalid : {LibrarySiteId{}, stale, LibrarySiteId{master.entity()}}) {
    EXPECT_FALSE(floorplan.referencesSite(invalid));
    EXPECT_THROW((void) floorplan.createRow({.name = "one", .site = invalid}), std::invalid_argument);
    EXPECT_THROW((void) floorplan.createRow({.name = "two", .site = invalid, .repeat_count_y = 2}), std::invalid_argument);
  }
  constexpr auto limit = std::numeric_limits<int32_t>::max();
  floorplan.updateRow(horizontal, {.name = "H", .site = site, .origin = {limit - 20, 0}});
  EXPECT_EQ(floorplan.rowBounds(horizontal).ur_x, limit);
  EXPECT_THROW(floorplan.updateRow(horizontal, {.name = "H", .site = site, .origin = {limit - 19, 0}}), std::overflow_error);
  auto& dimensions = registry.get<LibrarySite>(site.entity());
  dimensions.width = 0;
  EXPECT_THROW((void) floorplan.rowBounds(horizontal), std::invalid_argument);
  dimensions.width = 20;
  dimensions.height = -1;
  EXPECT_THROW((void) floorplan.rowBounds(vertical), std::invalid_argument);
}

TEST_F(DesignStorageTest, TrackGridUpdatesValidateMaskLayerAndCoordinateBoundaries)
{
  auto& floorplan = design.floorplanStorage();
  const auto limit = std::numeric_limits<int32_t>::max();
  const auto tracks = floorplan.createTrackGrid({.start = limit - 1, .track_count = 2, .step = 1, .layers = {routing_layer}});
  EXPECT_EQ(floorplan.trackCoordinates(tracks), (std::vector<int32_t>{limit - 1, limit}));
  const auto unrelated = floorplan.createTrackGrid({.track_count = 1, .step = 1});
  const TechRoutingLayerId stale{tech.registry().create()};
  tech.registry().destroy(stale.entity());
  for (const auto invalid : {TechRoutingLayerId{}, stale, TechRoutingLayerId{tech_via.entity()}}) {
    EXPECT_THROW((void) floorplan.trackGridsForLayer(invalid), std::invalid_argument);
    EXPECT_THROW(floorplan.updateTrackGrid(tracks, {.track_count = 2, .step = 1, .layers = {invalid}}), std::invalid_argument);
  }
  EXPECT_THROW((void) floorplan.trackCoordinates(routing_layer, static_cast<DesignAxis>(255)), std::invalid_argument);
  EXPECT_THROW(floorplan.updateTrackGrid(tracks, {.track_count = 1, .step = 0}), std::invalid_argument);
  EXPECT_THROW(floorplan.updateTrackGrid(tracks, {.track_count = 1, .step = 1, .flags = 1u << 31}), std::invalid_argument);
  constexpr auto has_mask = DesignTrackGridFlag::kHasMask;
  constexpr auto same_mask = DesignTrackGridFlag::kSameMask;
  EXPECT_THROW(floorplan.updateTrackGrid(tracks, {.track_count = 1, .step = 1, .flags = has_mask}), std::invalid_argument);
  EXPECT_THROW(floorplan.updateTrackGrid(tracks, {.track_count = 1, .step = 1, .flags = same_mask}), std::invalid_argument);
  EXPECT_THROW(floorplan.updateTrackGrid(tracks, {.track_count = 1, .step = 1, .mask = 1}), std::invalid_argument);
  EXPECT_EQ(floorplan.trackGridsForLayer(routing_layer), (std::vector<DesignTrackGridId>{tracks}));
  EXPECT_EQ(floorplan.trackGrid(tracks).start, limit - 1);
  floorplan.updateTrackGrid(tracks, {.axis = DesignAxis::kY, .start = -5, .track_count = 2, .step = 2,
                                     .flags = has_mask | same_mask, .mask = 3, .layers = {routing_layer}});
  EXPECT_EQ(floorplan.trackCoordinates(routing_layer, DesignAxis::kY), (std::vector<int32_t>{-5, -3}));
  auto& restored = floorplan.registry().get<DesignTrackGrid>(tracks.entity());
  restored.start = std::numeric_limits<int32_t>::min();
  restored.step = -1;
  EXPECT_THROW((void) floorplan.trackCoordinates(tracks), std::overflow_error);
  EXPECT_TRUE(floorplan.destroyTrackGrid(tracks));
  EXPECT_FALSE(floorplan.destroyTrackGrid(tracks));
  EXPECT_THROW((void) floorplan.trackGrid(tracks), std::out_of_range);
  EXPECT_EQ(floorplan.trackGrids(), (std::vector<DesignTrackGridId>{unrelated}));
}

TEST_F(DesignStorageTest, GridVisitorsAcceptEmptyCallbacksAndReturnTheStoredComponents)
{
  auto& floorplan = design.floorplanStorage();
  const auto track = floorplan.createTrackGrid({.track_count = 5, .step = 50, .layers = {routing_layer}});
  const auto gcell = floorplan.createGCellGrid({.line_count = 2, .step = 100});
  EXPECT_THROW(floorplan.updateGCellGrid(gcell, {.axis = static_cast<DesignAxis>(255), .line_count = 2, .step = 1}),
               std::invalid_argument);
  EXPECT_THROW(floorplan.updateGCellGrid(gcell, {.line_count = 0, .step = 1}), std::invalid_argument);
  EXPECT_EQ(floorplan.gcellGrid(gcell).step, 100);
  floorplan.updateGCellGrid(gcell, {.axis = DesignAxis::kY, .line_count = 3, .step = 20});
  EXPECT_FALSE(floorplan.contains(DesignTrackGridId{gcell.entity()}));
  EXPECT_FALSE(floorplan.contains(DesignGCellGridId{track.entity()}));
  EXPECT_FALSE(floorplan.contains(DesignRowId{track.entity()}));
  floorplan.forEachTrackGrid({});
  floorplan.forEachTrackGrid(routing_layer, {});
  floorplan.forEachGCellGrid({});
  std::vector<DesignTrackGridId> tracks;
  floorplan.forEachTrackGrid([&](auto id, const auto& grid) {
    tracks.push_back(id);
    EXPECT_EQ(&grid, &floorplan.trackGrid(track));
  });
  EXPECT_EQ(tracks, floorplan.trackGrids());
  std::vector<DesignGCellGridId> gcells;
  floorplan.forEachGCellGrid([&](auto id, const auto& grid) {
    gcells.push_back(id);
    EXPECT_EQ(&grid, &floorplan.gcellGrid(gcell));
    EXPECT_EQ(grid.line_count, 3u);
  });
  EXPECT_EQ(gcells, floorplan.gcellGrids());
  EXPECT_TRUE(floorplan.destroyGCellGrid(gcell));
  EXPECT_FALSE(floorplan.destroyGCellGrid(gcell));
  EXPECT_THROW((void) floorplan.gcellGrid(gcell), std::out_of_range);
}

TEST_F(DesignStorageTest, GlobalMetadataRejectsMalformedHeadersAndClearsOptionalDefVersion)
{
  auto& global = design.globalStorage();
  EXPECT_FALSE(global.hasInfo());
  EXPECT_THROW((void) global.info(), std::out_of_range);
  global.setInfo({.name = "chip", .database_units_per_micron = 1000, .divider_character = "|", .bus_bit_characters = "<>"});
  for (const auto& invalid : {DesignInfo{.name = "bad", .database_units_per_micron = 0},
                              DesignInfo{.name = "bad", .database_units_per_micron = -1},
                              DesignInfo{.name = "bad", .database_units_per_micron = 1, .divider_character = "//"},
                              DesignInfo{.name = "bad", .database_units_per_micron = 1, .bus_bit_characters = "["}}) {
    EXPECT_THROW(global.setInfo(invalid), std::invalid_argument);
    EXPECT_EQ(global.info().name, "chip");
    EXPECT_EQ(global.info().database_units_per_micron, 1000);
    EXPECT_EQ(global.info().divider_character, "|");
    EXPECT_EQ(global.info().bus_bit_characters, "<>");
  }
  EXPECT_TRUE(global.defVersion().empty());
  global.setDefVersion("5.7");
  global.setDefVersion("5.8");
  EXPECT_EQ(global.defVersion(), "5.8");
  global.setDefVersion("");
  EXPECT_TRUE(global.defVersion().empty());
  EXPECT_FALSE(design.designRegistry().registry().all_of<DesignDefVersion>(global.rootId().entity()));
}

TEST_F(DesignStorageTest, RestoredDieAreaRequiresTheBoundLiveRootEvenWhenGeometryIsValid)
{
  auto& global = design.globalStorage();
  auto& registry = design.designRegistry().registry();
  const auto root = global.rootId();
  const auto other = registry.create();
  const DesignDieArea area{.boundary = {{-10, -20}, {30, 40}}};
  registry.emplace<DesignDieArea>(other, area);
  EXPECT_THROW(global.validateRestoredDieArea(), std::runtime_error);
  global.rebindRoot(DesignRootId{other});
  EXPECT_FALSE(global.containsRoot());
  EXPECT_FALSE(global.hasDieArea());
  EXPECT_THROW(global.validateRestoredDieArea(), std::runtime_error);
  EXPECT_THROW(global.setDieArea(area), std::logic_error);
  registry.destroy(other);
  EXPECT_FALSE(global.containsRoot());
  EXPECT_FALSE(global.hasInfo());
  EXPECT_TRUE(global.defVersion().empty());
  EXPECT_THROW((void) global.dieArea(), std::out_of_range);
  EXPECT_THROW(global.setDefVersion("5.8"), std::logic_error);
  global.rebindRoot(root);
  global.setDieArea(area);
  EXPECT_NO_THROW(global.validateRestoredDieArea());
  EXPECT_EQ(global.dieBounds(), (Rect{-10, -20, 30, 40}));
}

TEST_F(DesignStorageTest, DieBoundaryRejectsInvertedHeightClosingVertexRepeatedEdgeAndCollinearRun)
{
  auto& global = design.globalStorage();
  const DesignDieArea area{.boundary = {{0, 0}, {20, 20}}};
  global.setDieArea(area);
  const auto epoch = design.designRegistry().geometryEpoch();
  const DesignDieArea invalid[] = {
      {.boundary = {{0, 20}, {20, 0}}},
      {.boundary = {{0, 0}, {20, 0}, {20, 20}, {0, 20}, {0, 0}}},
      {.boundary = {{0, 0}, {0, 0}, {20, 0}, {20, 20}, {0, 20}}},
      {.boundary = {{0, 0}, {10, 0}, {20, 0}, {20, 20}, {0, 20}}}};
  for (const auto& candidate : invalid) {
    EXPECT_THROW(global.setDieArea(candidate), std::invalid_argument);
    EXPECT_EQ(global.dieArea().boundary, area.boundary);
    EXPECT_EQ(design.designRegistry().geometryEpoch(), epoch);
  }
}

TEST_F(DesignStorageTest, RequiresCoreAreaToBelongToTheLiveDesignRoot)
{
  auto& floorplan = design.floorplanStorage();
  EXPECT_EQ(&std::as_const(floorplan).registry(), &design.designRegistry().registry());
  EXPECT_EQ(floorplan.defExtensions(), nullptr);
  const auto& extensions = floorplan.editDefExtensions();
  EXPECT_EQ(&extensions, std::as_const(floorplan).defExtensions());
  EXPECT_THROW((void) floorplan.coreArea(), std::out_of_range);
  EXPECT_THROW((void) floorplan.coreBounds(), std::logic_error);
  const DesignCoreArea area{.boundary = {{0, 0}, {20, 20}}};
  floorplan.rebindRoot({});
  EXPECT_FALSE(floorplan.hasCoreArea());
  EXPECT_THROW(floorplan.setCoreArea(area), std::logic_error);
  EXPECT_THROW((void) floorplan.coreBounds(), std::logic_error);

  auto& registry = floorplan.registry();
  const auto other = registry.create();
  floorplan.rebindRoot(DesignRootId{other});
  EXPECT_THROW(floorplan.setCoreArea(area), std::logic_error);
  registry.emplace<DesignCoreArea>(other, area);
  EXPECT_THROW(floorplan.validateRestoredCoreArea(), std::runtime_error);
  floorplan.rebindRoot(design.rootId());
  EXPECT_THROW(floorplan.validateRestoredCoreArea(), std::runtime_error);
  registry.destroy(other);
  floorplan.setCoreArea(area);
  auto& entities = registry.storage<DesignEntity>();
  const auto live = entities.free_list();
  entities.free_list(0);
  EXPECT_FALSE(registry.valid(design.rootId().entity()));
  EXPECT_THROW(floorplan.validateRestoredCoreArea(), std::runtime_error);
  entities.free_list(live);
  EXPECT_NO_THROW(floorplan.validateRestoredCoreArea());
  EXPECT_EQ(floorplan.coreBounds(), (Rect{0, 0, 20, 20}));
}

void failFloorplanConstruction()
{
  throw std::runtime_error("injected floorplan construction failure");
}

TEST_F(DesignStorageTest, RollsBackEntityCreationWhenFloorplanConstructionThrows)
{
  auto& floorplan = design.floorplanStorage();
  auto& registry = floorplan.registry();
  const auto installed = floorplan.createRow({.name = "installed", .site = site});
  const auto live = registry.storage<DesignEntity>().free_list();
  entt::scoped_connection rows{registry.on_construct<DesignRow>().connect<&failFloorplanConstruction>()};
  entt::scoped_connection tracks{registry.on_construct<DesignTrackGrid>().connect<&failFloorplanConstruction>()};
  entt::scoped_connection gcells{registry.on_construct<DesignGCellGrid>().connect<&failFloorplanConstruction>()};
  const DesignRow added{.name = "added", .site = site};
  EXPECT_THROW((void) floorplan.createRow(added), std::runtime_error);
  EXPECT_THROW((void) floorplan.replaceRows({added}), std::runtime_error);
  EXPECT_THROW((void) floorplan.createTrackGrid({.track_count = 2, .step = 1}), std::runtime_error);
  EXPECT_THROW((void) floorplan.createGCellGrid({.line_count = 2, .step = 1}), std::runtime_error);
  EXPECT_EQ(registry.storage<DesignEntity>().free_list(), live);
  EXPECT_EQ(floorplan.rows(), (std::vector<DesignRowId>{installed}));
  EXPECT_EQ(floorplan.trackGridCount(), 0u);
  EXPECT_EQ(floorplan.gcellGridCount(), 0u);
}

}  // namespace
}  // namespace eccdb

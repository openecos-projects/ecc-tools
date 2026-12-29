// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences; Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <memory>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "DataManager.hpp"
#include "DieBuilder.hpp"
#include "FPInterface.hpp"
#include "IOCellPlacer.hpp"
#include "IOPlacer.hpp"
#include "PDNGenerator.hpp"
#include "adapters/ifp/FPInterfaceEccdb.h"
#include "context/DatabaseContext.h"
#include "design/DesignStore.h"
#include "design/floorplan/model/FloorplanComponents.h"
#include "design/global/model/DesignGlobalComponents.h"
#include "design/netlist/model/NetlistComponents.h"
#include "design/routing/component/RoutingComponents.h"
#include "design/routing/via/ViaComponents.h"
#include "io/def/DefDesignExporter.h"
#include "library/LibraryStore.h"
#include "library/cell_master/model/CellMasterComponents.h"
#include "library/master_term/model/MasterTermComponents.h"
#include "library/site/model/SiteComponents.h"
#include "service/connectivity/ConnectivityService.h"
#include "service/floorplan/FloorplanService.h"
#include "service/geometry/PhysicalDesignService.h"
#include "service/instance/InstanceService.h"
#include "service/routing/RoutingService.h"
#include "tech/TechStore.h"
#include "tech/cut_layer/storage/CutLayerStorage.h"
#include "tech/routing_layer/model/RoutingLayerComponents.h"
#include "tech/routing_layer/model/RoutingRuleComponents.h"
#include "tech/via_master/storage/ViaMasterInput.h"
#include "tech/via_rule_generate/model/ViaRuleGenerateComponents.h"

namespace {

struct SourceLifecycleState
{
  uint32_t wrap_count = 0;
  uint32_t output_count = 0;
};

class CountingDesignSource final : public ifp::FPDesignSource
{
 public:
  explicit CountingDesignSource(std::shared_ptr<SourceLifecycleState> state) : _state(std::move(state)) {}

  bool loadMacroPinShapes(ifp::Instance&) override { return false; }
  bool hasExistingPGRouting(const std::string&) override { return false; }
  std::vector<ifp::RetainedObstacle> retainedRoutingObstacles(const std::set<std::string>&) override { return {}; }
  std::pair<int32_t, int32_t> pgViaCutPitch(const std::string&) override { return {}; }
  void clearCaches() override {}
  std::vector<ifp::PGDesignCutObstacle> designCutObstacles(const std::set<std::string>&) override { return {}; }
  ifp::PGCutSpacingRule cutLayerSpacingRule(const std::string&) override { return {}; }
  std::vector<std::string> pgViaCutLayerNames(const std::string&, const std::string&) override { return {}; }
  std::vector<ifp::InstancePinShape> pgViaCutShapes(const ifp::PGSegment&) override { return {}; }
  size_t pgViaCutCount(const ifp::PGSegment&) override { return {}; }
  void wrapDatabase(ifp::Database&, bool) override { ++_state->wrap_count; }
  void output(ifp::Database&) override { ++_state->output_count; }

 private:
  std::shared_ptr<SourceLifecycleState> _state;
  int32_t routingLayerSpacing(const std::string&, int32_t, int32_t) override { return 0; }
  std::vector<ifp::InstancePinShape> pgViaShapes(const ifp::PGSegment&) override { return {}; }
  std::pair<int32_t, int32_t> pgViaMinSize(const std::string&, const std::string&) override { return {}; }
};

class IfpNativeAdapterTest : public testing::Test
{
 protected:
  IfpNativeAdapterTest()
      : library(technology.techRegistry()),
        design(technology.techRegistry(), library.libraryRegistry()),
        context(technology, library, design)
  {
  }

  void SetUp() override
  {
    routing_layer = technology.createRoutingLayer(
        {.name = "M1"},
        {.direction = eccdb::TechRoutingDirection::kHorizontal, .width = 10, .min_width = 10, .pitch_x = 20, .pitch_y = 20, .offset_x = 10, .offset_y = 10});
    technology.globalStorage().setManufacturingGrid(1);
    site = library.siteStorage().createSite(
        {.name = "CORE", .width = 10, .height = 10, .site_class = eccdb::LibrarySiteClass::kCore});
    master = library.cellMasterStorage().createCellMaster(
        {.name = "CORECELL", .type = eccdb::LibraryCellMasterType::kCore, .site = site, .width = 20, .height = 10});
    vdd_term = library.masterTermStorage().createMasterTerm(
        master, {.name = "VDD", .direction = eccdb::LibraryMasterTermDirection::kInOut, .use = eccdb::LibraryMasterTermUse::kPower});

    design.globalStorage().setInfo({.name = "ifp-native", .database_units_per_micron = 1000});
    eccdb::FloorplanService floorplan{context};
    floorplan.setDieArea({.boundary = {{0, 0}, {100, 0}, {100, 100}, {0, 100}}});
    floorplan.setCoreArea({.boundary = {{0, 0}, {100, 0}, {100, 20}, {0, 20}}});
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
        {.axis = eccdb::DesignAxis::kY, .start = 10, .track_count = 5, .step = 20, .layers = {routing_layer}}));

    eccdb::InstanceService instances{context};
    instance = instances.create({.name = "u0",
                                 .master = master,
                                 .origin = {10, 10},
                                 .orientation = eccdb::DesignOrientation::kN,
                                 .placement_status = eccdb::DesignPlacementStatus::kPlaced});
    eccdb::ConnectivityService connectivity{context};
    vdd = connectivity.createNet({.name = "VDD", .use = eccdb::DesignSignalUse::kPower}, true);
    const auto block_term = connectivity.createBlockTerm(
        {.name = "VDD", .direction = eccdb::DesignBlockTermDirection::kInOut, .use = eccdb::DesignSignalUse::kPower});
    connectivity.connect(block_term, vdd);
    connectivity.connect(design.netlistStorage().findInstanceTerm(instance, vdd_term), vdd);

    eccdb::RoutingService routing{context};
    const auto wire = routing.createWire({.net = vdd, .status = eccdb::DesignWireStatus::kFixed});
    static_cast<void>(routing.createShape(
        wire,
        {.wire = wire,
         .layer = routing_layer,
         .flags = eccdb::DesignWirePathFlag::kHasWidth,
         .geometry = eccdb::DesignRouteSegment{.begin = {.position = {0, 10}}, .end = {.position = {100, 10}}}},
        eccdb::DesignRouteShapeAttributes{.width = 10}));

    ifp::DataManager::initInst();
    eccdb::adapters::bindFpSource(FPI, context);
  }

  void TearDown() override
  {
    eccdb::adapters::bindFpSource(FPI, nullptr);
    ifp::DataManager::destroyInst();
    ifp::FPInterface::destroyInst();
  }

  struct PlacedVia
  {
    eccdb::TechRoutingLayerId entry;
    eccdb::DesignRouteVia geometry;
  };

  std::vector<PlacedVia> placedVias()
  {
    const eccdb::RoutingService routing{context};
    std::vector<PlacedVia> result;
    for (const auto wire_id : design.routingStorage().wires(vdd)) {
      for (const auto shape_id : design.routingStorage().shapeIds(wire_id)) {
        const auto& shape = routing.shape(shape_id);
        if (const auto* via = std::get_if<eccdb::DesignRouteVia>(&shape.geometry)) {
          result.push_back({shape.layer, *via});
        }
      }
    }
    return result;
  }

  std::vector<eccdb::Rect> physicalBlockPinRectangles(eccdb::DesignBlockPinId pin)
  {
    const eccdb::PhysicalDesignService physical{context};
    std::vector<eccdb::Rect> rectangles;
    physical.forEachBlockPinGeometry(pin, {.rectangle = [&](const eccdb::PhysicalLayerRect& rectangle) {
                                             rectangles.push_back(rectangle.rectangle);
                                           }});
    return rectangles;
  }

  void requestVia(std::string bottom, std::string top, eccdb::Point origin, int32_t width = 10, int32_t height = 10)
  {
    ifp::PGSegment via;
    via.set_net_name("VDD");
    via.set_type(ifp::PGSegmentType::kVia);
    via.set_bottom_layer_name(std::move(bottom));
    via.set_top_layer_name(std::move(top));
    via.set_via_width(width);
    via.set_via_height(height);
    via.set_start_coord(origin.x, origin.y);
    via.set_generated(true);
    FPDM.getDatabase().get_pg_segment_list().push_back(std::move(via));
  }

  eccdb::DesignViaId createFixedVia(std::string name, eccdb::TechRoutingLayerId bottom, eccdb::TechCutLayerId cut,
                                   eccdb::TechRoutingLayerId top)
  {
    eccdb::RoutingService routing{context};
    return routing.createVia(eccdb::DesignVia{
        .name = std::move(name),
        .rectangles = {{.layer = eccdb::TechLayerId{bottom.entity()}, .rectangle = {-5, -5, 5, 5}},
                       {.layer = eccdb::TechLayerId{cut.entity()}, .rectangle = {-1, -1, 1, 1}},
                       {.layer = eccdb::TechLayerId{top.entity()}, .rectangle = {-5, -5, 5, 5}}}});
  }

  eccdb::TechViaRuleGenerateId createViaRule(std::string name, eccdb::TechRoutingLayerId bottom, eccdb::TechCutLayerId cut,
                                            eccdb::TechRoutingLayerId top, bool is_default = false, int32_t half_cut = 1,
                                            int32_t pitch = 6, int32_t enclosure = 2)
  {
    return technology.viaRuleGenerateStorage().createViaRuleGenerate(
        {.name = std::move(name), .flags = is_default ? eccdb::TechViaRuleGenerateFlag::kDefault : 0u},
        {.layer = bottom,
         .flags = eccdb::TechViaRuleGenerateRoutingLayerFlag::kHasEnclosure,
         .enclosure_overhang1 = enclosure,
         .enclosure_overhang2 = enclosure},
        {.layer = cut,
         .flags = eccdb::TechViaRuleGenerateCutLayerFlag::kHasRect | eccdb::TechViaRuleGenerateCutLayerFlag::kHasSpacing,
         .cut_rect = {-half_cut, -half_cut, half_cut, half_cut},
         .spacing_x = pitch,
         .spacing_y = pitch},
        {.layer = top,
         .flags = eccdb::TechViaRuleGenerateRoutingLayerFlag::kHasEnclosure,
         .enclosure_overhang1 = enclosure,
         .enclosure_overhang2 = enclosure});
  }

  eccdb::TechStore technology;
  eccdb::LibraryStore library;
  eccdb::DesignStore design;
  eccdb::DatabaseContext context;
  eccdb::TechRoutingLayerId routing_layer;
  eccdb::LibrarySiteId site;
  eccdb::LibraryCellMasterId master;
  eccdb::LibraryMasterTermId vdd_term;
  eccdb::DesignInstanceId instance;
  eccdb::DesignNetId vdd;
};

TEST(IfpTrackGridTest, IncludesDieBoundaryAndKeepsPhaseForNegativeOrigins)
{
  const auto positive = ifp::boundedTrackGrid(100, 1100, 0, 200);
  EXPECT_EQ(positive.start, 200);
  EXPECT_EQ(positive.count, 5);
  const auto inclusive = ifp::boundedTrackGrid(200, 1000, 0, 200);
  EXPECT_EQ(inclusive.start, 200);
  EXPECT_EQ(inclusive.count, 5);
  const auto negative = ifp::boundedTrackGrid(-100, 100, 10, 20);
  EXPECT_EQ(negative.start, -90);
  EXPECT_EQ(negative.count, 10);
  EXPECT_EQ(ifp::boundedTrackGrid(11, 19, 10, 20).count, 0);
}

TEST_F(IfpNativeAdapterTest, TrackWritebackAlignsPhaseInsideNonzeroDieAndRetainsLastTrack)
{
  eccdb::FloorplanService floorplan{context};
  floorplan.setDieArea({.boundary = {{100, 100}, {200, 100}, {200, 200}, {100, 200}}});
  ASSERT_NO_THROW(FPI.wrapDatabase());
  auto& database = FPDM.getDatabase();
  database.get_new_track_list().clear();
  ifp::Track track;
  track.set_layer_name("M1");
  track.set_x_offset(10);
  track.set_y_offset(10);
  track.set_x_pitch(20);
  track.set_y_pitch(20);
  database.get_new_track_list().push_back(track);
  database.set_track_updated(true);
  ASSERT_NO_THROW(FPI.output());
  const auto grids = design.floorplanStorage().trackGrids();
  ASSERT_EQ(grids.size(), 2u);
  for (const auto id : grids) {
    const auto& grid = design.floorplanStorage().trackGrid(id);
    EXPECT_EQ(grid.start, 110);
    EXPECT_EQ(grid.track_count, 5u);
    EXPECT_EQ(grid.start + (grid.track_count - 1) * grid.step, 190);
  }
  database.set_track_updated(true);
  ASSERT_NO_THROW(FPI.output());
  EXPECT_EQ(design.floorplanStorage().trackGridCount(), 2u);
}

TEST_F(IfpNativeAdapterTest, DieBuilderPreservesIndependentTrackOffsets)
{
  auto& layer = technology.routingLayerStorage().routingLayer(routing_layer);
  layer.offset_x = 0;
  layer.offset_y = 7;
  ASSERT_NO_THROW(FPI.wrapDatabase());
  auto& config = FPDM.getConfig();
  config.die_mode = ifp::DieMode::kDieSize;
  config.die_site_name = "CORE";
  config.die_width_micron = config.die_height_micron = 0.1;
  config.die_margin_left_micron = config.die_margin_right_micron = 0;
  config.die_margin_bottom_micron = config.die_margin_top_micron = 0;
  ifp::DieBuilder::initInst();
  ASSERT_NO_THROW(FPDB.build());
  ifp::DieBuilder::destroyInst();
  const auto& tracks = FPDM.getDatabase().get_new_track_list();
  ASSERT_EQ(tracks.size(), 1u);
  EXPECT_EQ(tracks.front().get_x_offset(), 0);
  EXPECT_EQ(tracks.front().get_y_offset(), 7);
  ASSERT_NO_THROW(FPI.output());
  const auto grids = design.floorplanStorage().trackGrids();
  ASSERT_EQ(grids.size(), 2u);
  for (auto id : grids) {
    const auto& grid = design.floorplanStorage().trackGrid(id);
    const bool axis_x = grid.axis == eccdb::DesignAxis::kX;
    EXPECT_EQ(grid.start, axis_x ? 0 : 7);
    EXPECT_EQ(grid.track_count, axis_x ? 6u : 5u);
  }
}

TEST_F(IfpNativeAdapterTest, RoutingLayerIndicesUseCompactRoutingOrderAndPhysicalOrderUsesFullSequence)
{
  // iFP's layer_idx and name map index the compact routing-layer list, while
  // order follows the complete physical M1/V1/M2 sequence. Reserve
  // non-physical technology entries so an EnTT packed ID cannot accidentally
  // look like either value.
  static_cast<void>(technology.createOverlapLayer({.name = "OVERLAP0"}));
  const auto cut = technology.createCutLayer({.name = "V1"}, {.width = 2});
  static_cast<void>(technology.createOverlapLayer({.name = "OVERLAP1"}));
  const auto upper = technology.createRoutingLayer(
      {.name = "M2"}, {.direction = eccdb::TechRoutingDirection::kVertical, .width = 12, .min_width = 12, .pitch_x = 30, .pitch_y = 30,
                       .offset_x = 15, .offset_y = 15});

  const auto upper_position = technology.layerPosition(eccdb::TechLayerId{upper.entity()});
  ASSERT_TRUE(upper_position.has_value());
  EXPECT_EQ(*upper_position, 2u);
  EXPECT_NE(static_cast<std::uint32_t>(upper.packed()), *upper_position);

  ASSERT_NO_THROW(FPI.wrapDatabase());
  const auto& database = FPDM.getDatabase();
  ASSERT_EQ(database.get_routing_layer_list().size(), 2u);
  ASSERT_EQ(database.get_routing_layer_name_to_idx_map().at("M1"), 0);
  ASSERT_EQ(database.get_routing_layer_name_to_idx_map().at("M2"), 1);
  const auto& lower = database.get_routing_layer_list().at(0);
  const auto& wrapped_upper = database.get_routing_layer_list().at(1);
  EXPECT_EQ(lower.get_name(), "M1");
  EXPECT_EQ(lower.get_layer_idx(), 0);
  EXPECT_EQ(lower.get_order(), 0);
  EXPECT_EQ(wrapped_upper.get_name(), "M2");
  EXPECT_EQ(wrapped_upper.get_layer_idx(), 1);
  EXPECT_EQ(wrapped_upper.get_order(), 2);
  EXPECT_NE(wrapped_upper.get_layer_idx(), static_cast<int32_t>(upper.packed()));

  auto& mutable_database = FPDM.getDatabase();
  mutable_database.get_new_track_list().clear();
  ifp::Track track;
  track.set_layer_name("M2");
  track.set_x_offset(15);
  track.set_y_offset(15);
  track.set_x_pitch(30);
  track.set_y_pitch(30);
  mutable_database.get_new_track_list().push_back(track);
  mutable_database.set_track_updated(true);
  ASSERT_NO_THROW(FPI.output());

  const auto grids = design.floorplanStorage().trackGridsForLayer(upper);
  ASSERT_EQ(grids.size(), 2u);
  for (const auto grid_id : grids) {
    const auto& grid = design.floorplanStorage().trackGrid(grid_id);
    ASSERT_EQ(grid.layers.size(), 1u);
    EXPECT_EQ(grid.layers.front(), upper);
  }
  EXPECT_TRUE(design.floorplanStorage().trackGridsForLayer(routing_layer).empty());
  static_cast<void>(cut);
}

TEST_F(IfpNativeAdapterTest, RoutingLayerAreaAndDefaultSpacingRetainNativeValues)
{
  constexpr int64_t kLargeArea = 4'000'000'000LL;
  auto& source = technology.routingLayerStorage().routingLayer(routing_layer);
  source.area = kLargeArea;
  static_cast<void>(technology.routingLayerStorage().addSpacingRule(
      routing_layer, eccdb::TechRoutingSpacingRule{.type = eccdb::TechRoutingSpacingType::kDefault, .min_spacing = 37}));

  ASSERT_NO_THROW(FPI.wrapDatabase());
  const auto& layer = FPDM.getDatabase().get_routing_layer_list().front();
  EXPECT_EQ(layer.get_min_area(), kLargeArea);
  EXPECT_EQ(layer.get_spacing(), 37);
}

TEST_F(IfpNativeAdapterTest, PdnUsesApplicableWireRulesAndConservativeIoSpacing)
{
  auto& rules = technology.routingLayerStorage();
  static_cast<void>(rules.addSpacingRule(routing_layer, {.min_spacing = 8}));
  static_cast<void>(rules.addSpacingRule(
      routing_layer, {.type = eccdb::TechRoutingSpacingType::kRange, .min_spacing = 30, .min_width = 10, .max_width = 19}));
  static_cast<void>(rules.addPrlSpacingTableRule(
      routing_layer, {.widths = {0, 20}, .parallel_run_lengths = {0, 100}, .cells = {5, 15, 25, 35}}));
  static_cast<void>(rules.addEndOfLineSpacingRule(
      routing_layer, {.flags = eccdb::TechRoutingEndOfLineSpacingRuleFlag::kHasParallelEdge,
                      .min_spacing = 38, .eol_width = 10, .eol_within = 6, .parallel_space = 42, .parallel_within = 8}));
  static_cast<void>(rules.addMinEncloseAreaRule(routing_layer, {.area = 300}));
  static_cast<void>(rules.addMinEncloseAreaRule(routing_layer, {.area = 180}));

  ASSERT_NO_THROW(FPI.wrapDatabase());
  EXPECT_EQ(FPI.getRoutingLayerSpacing("UNMAPPED", 15), 0);
  EXPECT_EQ(FPI.getRoutingLayerSpacing("M1", 9), 8);
  EXPECT_EQ(FPI.getRoutingLayerSpacing("M1", 10, 150), 30);
  EXPECT_EQ(FPI.getRoutingLayerSpacing("M1", 19), 30);
  EXPECT_EQ(FPI.getRoutingLayerSpacing("M1", 25, 50), 25);
  EXPECT_EQ(FPI.getRoutingLayerSpacing("M1", 25, 150), 35);
  const auto& layer = FPDM.getDatabase().get_routing_layer_list().front();
  EXPECT_EQ(layer.get_spacing(), 5);
  EXPECT_EQ(layer.get_io_spacing(), 42);
  EXPECT_EQ(layer.get_min_enclosed_area(), 300);
}

TEST_F(IfpNativeAdapterTest, PdnImportsPadObstaclesAndLef58EndSpacing)
{
  static_cast<void>(technology.routingLayerStorage().addLef58SpacingEolRule(
      routing_layer, {.flags = eccdb::TechRoutingLef58SpacingEolRuleFlag::kHasParallelEdge | eccdb::TechRoutingLef58SpacingEolRuleFlag::kHasEndToEnd,
                      .eol_space = 15, .eol_width = 20, .end_to_end_space = 40, .parallel_space = 35}));
  const auto pad = library.cellMasterStorage().createCellMaster(
      {.name = "OBS_PAD", .type = eccdb::LibraryCellMasterType::kPad, .width = 100, .height = 100});
  library.cellMasterStorage().setObs(
      pad, {.layer_clauses = {{.layer = eccdb::TechLayerId{routing_layer.entity()}, .geometry = {.rects = {{1, 7, 3, 23}}}}}});

  ASSERT_NO_THROW(FPI.wrapDatabase());
  const auto& db = FPDM.getDatabase();
  EXPECT_EQ(db.get_routing_layer_list().front().get_io_spacing(), 40);
  const auto& cell = db.get_cell_master_map().at("OBS_PAD");
  ASSERT_EQ(cell.get_obs_only_shapes().size(), 1u);
  ASSERT_EQ(cell.get_obstruction_shapes().size(), 1u);
  const auto& shape = cell.get_obstruction_shapes().front();
  EXPECT_EQ(shape.get_layer_name(), "M1");
  EXPECT_EQ(shape.get_ll_x(), 1);
  EXPECT_EQ(shape.get_ll_y(), 7);
  EXPECT_EQ(shape.get_ur_x(), 3);
  EXPECT_EQ(shape.get_ur_y(), 23);
}

TEST_F(IfpNativeAdapterTest, PdnImportsRulesAndWritesBackTheSelectedAsymmetricVia)
{
  // Exercise the pre-placement mesh before cell rails are required.
  eccdb::InstanceService{context}.place(instance, {}, eccdb::DesignOrientation::kN, eccdb::DesignPlacementStatus::kUnplaced);
  const auto cut = technology.createCutLayer({.name = "V1"}, {.width = 2});
  const auto top = technology.createRoutingLayer(
      {.name = "M2"}, {.direction = eccdb::TechRoutingDirection::kVertical, .width = 10, .min_width = 10, .pitch_x = 20, .pitch_y = 20});
  const auto rule = technology.viaRuleGenerateStorage().createViaRuleGenerate(
      {.name = "ASYM"},
      {.layer = routing_layer, .flags = eccdb::TechViaRuleGenerateRoutingLayerFlag::kHasEnclosure, .enclosure_overhang1 = 2, .enclosure_overhang2 = 1},
      {.layer = cut,
       .flags = eccdb::TechViaRuleGenerateCutLayerFlag::kHasRect | eccdb::TechViaRuleGenerateCutLayerFlag::kHasSpacing,
       .cut_rect = {-1, -1, 1, 1},
       .spacing_x = 20,
       .spacing_y = 20},
      {.layer = top, .flags = eccdb::TechViaRuleGenerateRoutingLayerFlag::kHasEnclosure, .enclosure_overhang1 = 4, .enclosure_overhang2 = 2});
  static_cast<void>(technology.routingLayerStorage().addSpacingRule(routing_layer, {.min_spacing = 1}));
  ASSERT_NO_THROW(FPI.wrapDatabase());
  auto& config = FPDM.getConfig();
  config.pg_temp_directory_path = "./";
  auto& power = config.pg_connect_list.emplace_back();
  power.set_net_name("VDD");
  power.set_pin_name("VDD");
  power.set_net_type(ifp::PGNetType::kPower);
  auto& pair = config.pg_layer_pair_list.emplace_back();
  pair.set_first_layer_name("M1");
  pair.set_second_layer_name("M2");
  auto& segments = FPDM.getDatabase().get_pg_segment_list();
  auto add_stripe = [&](const std::string& layer, int x1, int y1, int x2, int y2) {
    auto& stripe = segments.emplace_back();
    stripe.set_net_name("VDD");
    stripe.set_layer_name(layer);
    stripe.set_type(ifp::PGSegmentType::kStripe);
    stripe.set_start_coord(x1, y1);
    stripe.set_end_coord(x2, y2);
    stripe.set_width(10);
  };
  add_stripe("M1", 5, 10, 95, 10);
  add_stripe("M2", 50, 0, 50, 20);

  ifp::PDNGenerator::initInst();
  ASSERT_NO_THROW(FPPG.generate());
  ifp::PDNGenerator::destroyInst();
  const auto via = std::find_if(segments.begin(), segments.end(), [](const auto& segment) { return segment.get_type() == ifp::PGSegmentType::kVia; });
  ASSERT_NE(via, segments.end());
  const auto shapes = FPI.getPGViaShapes(*via);
  ASSERT_EQ(shapes.size(), 2u);
  EXPECT_EQ(via->get_start_x(), 50);
  EXPECT_EQ(via->get_start_y(), 10);
  ASSERT_NO_THROW(FPI.output());
  const auto placed = placedVias();
  ASSERT_EQ(placed.size(), 1u);
  ASSERT_TRUE(placed.front().geometry.via.design_via);
  const auto& generated = eccdb::RoutingService{context}.via(placed.front().geometry.via.design_via).generated;
  EXPECT_EQ(generated.via_rule, rule);
  EXPECT_EQ(shapes.front().get_width(), generated.cut_size_x + 2 * generated.bottom_enclosure_x);
  EXPECT_EQ(shapes.front().get_height(), generated.cut_size_y + 2 * generated.bottom_enclosure_y);
  EXPECT_EQ(shapes.back().get_width(), generated.cut_size_x + 2 * generated.top_enclosure_x);
  EXPECT_EQ(shapes.back().get_height(), generated.cut_size_y + 2 * generated.top_enclosure_y);
}

TEST_F(IfpNativeAdapterTest, UpdatedIoPortListGroupsImplicitGeometryAtThePinAnchor)
{
  ASSERT_NO_THROW(FPI.wrapDatabase());
  auto& pin = FPDM.getDatabase().get_io_pin_list().front();
  pin.set_coord(40, 50);
  pin.set_orient(ifp::PlacementOrientation::kN);
  pin.set_placed(true);
  pin.set_updated(true);
  ifp::IOPort first;
  first.set_layer_name("M1");
  first.set_coord(400, 500);
  first.set_rect(-5, -2, 5, 2);
  first.set_placed(true);
  pin.get_new_port_list().push_back(first);
  ifp::IOPort second;
  second.set_layer_name("M1");
  second.set_coord(700, 800);
  second.set_rect(-2, -6, 2, 6);
  second.set_placed(true);
  pin.get_new_port_list().push_back(second);

  ASSERT_NO_THROW(FPI.output());
  const auto term = design.netlistStorage().findBlockTerm("VDD");
  const auto ports = design.netlistStorage().blockPins(term);
  // No prior +PORT means this is implicit DEF geometry. EccDB represents all
  // of its output rectangles under one physical BlockPin at the pin anchor.
  ASSERT_EQ(ports.size(), 1u);
  const auto& stored = design.netlistStorage().blockPin(ports.front());
  EXPECT_EQ(stored.origin, (eccdb::Point{40, 50}));
  EXPECT_EQ(stored.flags & eccdb::DesignBlockPinFlag::kExplicit, 0u);
  ASSERT_EQ(stored.rectangles.size(), 2u);
  EXPECT_EQ(stored.rectangles[0].rectangle, (eccdb::Rect{-5, -2, 5, 2}));
  EXPECT_EQ(stored.rectangles[1].rectangle, (eccdb::Rect{-2, -6, 2, 6}));
  const auto physical = physicalBlockPinRectangles(ports.front());
  ASSERT_EQ(physical.size(), 2u);
  EXPECT_EQ(physical[0], (eccdb::Rect{35, 48, 45, 52}));
  EXPECT_EQ(physical[1], (eccdb::Rect{38, 44, 42, 56}));
  EXPECT_EQ(design.netlistStorage().blockTerm(term).special_net, vdd);
  EXPECT_FALSE(pin.is_updated());
  EXPECT_TRUE(pin.get_new_port_list().empty());

  ASSERT_NO_THROW(FPI.output());
  EXPECT_EQ(design.netlistStorage().blockPins(term).size(), 1u);
}

TEST_F(IfpNativeAdapterTest, UpdatedExplicitIoPortListUsesPerPortCoordinatesAndCorrectGeometry)
{
  const auto term = design.netlistStorage().findBlockTerm("VDD");
  eccdb::FloorplanService floorplan{context};
  eccdb::DesignBlockPin input{.flags = eccdb::DesignBlockPinFlag::kExplicit | eccdb::DesignBlockPinFlag::kHasPlacement,
                                   .placement_status = eccdb::DesignPlacementStatus::kPlaced,
                                   .origin = {10, 20},
                                   .orientation = eccdb::DesignOrientation::kN};
  input.rectangles.push_back({.layer = eccdb::TechLayerId{routing_layer.entity()}, .rectangle = {-5, -2, 5, 2}});
  const auto existing = floorplan.createBlockPin(term, std::move(input));
  ASSERT_NO_THROW(FPI.wrapDatabase());
  auto& pin = FPDM.getDatabase().get_io_pin_list().front();
  pin.set_coord(101, 203);
  pin.set_orient(ifp::PlacementOrientation::kE);
  pin.set_placed(true);
  pin.set_updated(true);
  ifp::IOPort placed_port;
  placed_port.set_layer_name("M1");
  placed_port.set_coord(311, 419);
  placed_port.set_rect(-4, -2, 6, 3);
  placed_port.set_placed(true);
  pin.get_new_port_list().push_back(placed_port);
  ifp::IOPort direct_location_port;
  direct_location_port.set_layer_name("M1");
  direct_location_port.set_coord(777, 888);
  direct_location_port.set_rect(-2, -3, 4, 1);
  direct_location_port.set_placed(false);
  pin.get_new_port_list().push_back(direct_location_port);

  ASSERT_NO_THROW(FPI.output());
  const auto ports = design.netlistStorage().blockPins(term);
  ASSERT_EQ(ports.size(), 2u);
  EXPECT_FALSE(design.netlistStorage().contains(existing));
  EXPECT_EQ(design.netlistStorage().blockTerm(term).special_net, vdd);

  const auto& placed = design.netlistStorage().blockPin(ports[0]);
  EXPECT_NE(placed.flags & eccdb::DesignBlockPinFlag::kExplicit, 0u);
  EXPECT_EQ(placed.origin, (eccdb::Point{311, 419}));
  EXPECT_EQ(placed.orientation, eccdb::DesignOrientation::kE);
  ASSERT_EQ(placed.rectangles.size(), 1u);
  EXPECT_EQ(placed.rectangles.front().rectangle, (eccdb::Rect{-4, -2, 6, 3}));
  const auto placed_geometry = physicalBlockPinRectangles(ports[0]);
  ASSERT_EQ(placed_geometry.size(), 1u);
  EXPECT_EQ(placed_geometry.front(), (eccdb::Rect{309, 413, 314, 423}));

  const auto& direct_location = design.netlistStorage().blockPin(ports[1]);
  EXPECT_NE(direct_location.flags & eccdb::DesignBlockPinFlag::kExplicit, 0u);
  // A non-placed IOPort deliberately uses the IOPin anchor instead of its
  // unset/placeholder coordinate.
  EXPECT_EQ(direct_location.origin, (eccdb::Point{101, 203}));
  EXPECT_EQ(direct_location.orientation, eccdb::DesignOrientation::kE);
  ASSERT_EQ(direct_location.rectangles.size(), 1u);
  EXPECT_EQ(direct_location.rectangles.front().rectangle, (eccdb::Rect{-2, -3, 4, 1}));
  const auto direct_geometry = physicalBlockPinRectangles(ports[1]);
  ASSERT_EQ(direct_geometry.size(), 1u);
  EXPECT_EQ(direct_geometry.front(), (eccdb::Rect{98, 199, 102, 205}));
  EXPECT_FALSE(pin.is_updated());
  EXPECT_TRUE(pin.get_new_port_list().empty());
}

TEST_F(IfpNativeAdapterTest, UpdatedImplicitIoPortListReplacesOldGeometryAtTheSharedPinAnchor)
{
  eccdb::ConnectivityService connectivity{context};
  const auto signal = connectivity.createNet({.name = "SIG_IMPLICIT"}, false);
  const auto term = connectivity.createBlockTerm({.name = "SIG_IMPLICIT", .direction = eccdb::DesignBlockTermDirection::kInput});
  connectivity.connect(term, signal);
  eccdb::FloorplanService floorplan{context};
  eccdb::DesignBlockPin input{.flags = eccdb::DesignBlockPinFlag::kHasPlacement,
                                   .placement_status = eccdb::DesignPlacementStatus::kPlaced,
                                   .origin = {10, 20},
                                   .orientation = eccdb::DesignOrientation::kN};
  input.rectangles.push_back({.layer = eccdb::TechLayerId{routing_layer.entity()}, .rectangle = {-5, -2, 5, 2}});
  const auto existing = floorplan.createBlockPin(term, std::move(input));

  ASSERT_NO_THROW(FPI.wrapDatabase());
  auto& io_pins = FPDM.getDatabase().get_io_pin_list();
  const auto pin_it = std::find_if(io_pins.begin(), io_pins.end(), [](const ifp::IOPin& candidate) {
    return candidate.get_name() == "SIG_IMPLICIT";
  });
  ASSERT_NE(pin_it, io_pins.end());
  auto& pin = *pin_it;
  ASSERT_FALSE(pin.get_port_exist());
  pin.set_coord(41, 53);
  pin.set_orient(ifp::PlacementOrientation::kN);
  pin.set_placed(true);
  pin.set_updated(true);
  ifp::IOPort first;
  first.set_layer_name("M1");
  first.set_coord(501, 601);
  first.set_rect(-5, -2, 5, 2);
  first.set_placed(true);
  pin.get_new_port_list().push_back(first);
  ifp::IOPort second;
  second.set_layer_name("M1");
  second.set_coord(701, 801);
  second.set_rect(-2, -6, 2, 6);
  second.set_placed(false);
  pin.get_new_port_list().push_back(second);

  ASSERT_NO_THROW(FPI.output());

  const auto ports = design.netlistStorage().blockPins(term);
  ASSERT_EQ(ports.size(), 1u);
  EXPECT_FALSE(design.netlistStorage().contains(existing));
  const auto& replacement = design.netlistStorage().blockPin(ports.front());
  EXPECT_EQ(replacement.flags & eccdb::DesignBlockPinFlag::kExplicit, 0u);
  EXPECT_EQ(replacement.origin, (eccdb::Point{41, 53}));
  ASSERT_EQ(replacement.rectangles.size(), 2u);
  EXPECT_EQ(replacement.rectangles[0].rectangle, (eccdb::Rect{-5, -2, 5, 2}));
  EXPECT_EQ(replacement.rectangles[1].rectangle, (eccdb::Rect{-2, -6, 2, 6}));
  const auto physical = physicalBlockPinRectangles(ports.front());
  ASSERT_EQ(physical.size(), 2u);
  EXPECT_EQ(physical[0], (eccdb::Rect{36, 51, 46, 55}));
  EXPECT_EQ(physical[1], (eccdb::Rect{39, 47, 43, 59}));
  EXPECT_EQ(design.netlistStorage().blockTerm(term).net, signal);
  EXPECT_FALSE(pin.is_updated());
  EXPECT_TRUE(pin.get_new_port_list().empty());
}

TEST_F(IfpNativeAdapterTest, AutoIoPlacementUsesInputOrderAndDistributesRemainderFromLeft)
{
  eccdb::ConnectivityService connectivity{context};
  auto& netlist = design.netlistStorage();
  const auto supply = netlist.findBlockTerm("VDD");
  netlist.disconnect(supply);
  ASSERT_TRUE(netlist.destroyBlockTerm(supply));
  const std::array names = {"clk", "z", "a", "b", "y"};
  for (const auto* name : names) {
    const auto net = connectivity.createNet({.name = name}, false);
    connectivity.connect(connectivity.createBlockTerm({.name = name, .direction = eccdb::DesignBlockTermDirection::kInput}), net);
  }
  static_cast<void>(technology.createRoutingLayer(
      {.name = "M2"}, {.direction = eccdb::TechRoutingDirection::kVertical, .width = 10, .min_width = 10, .pitch_x = 20, .pitch_y = 20,
                       .offset_x = 10, .offset_y = 10}));
  FPDM.getConfig().io_pin_layer_name_list = {"M1", "M2"};
  auto& db = FPDM.getDatabase();
  for (int pass = 0; pass < 2; ++pass) {
    FPI.wrapDatabase();
    db.get_core().set_rect(0, 0, 100, 100);
    ifp::IOPlacer::initInst();
    ifp::IOPlacer::getInst().placeAuto();
    ifp::IOPlacer::destroyInst();
    const auto& pins = db.get_io_pin_list();
    ASSERT_EQ(pins.size(), 5u);
    for (size_t i = 0; i < names.size(); ++i) {
      EXPECT_EQ(pins[i].get_name(), names[i]);
      EXPECT_EQ(db.get_io_pin_name_to_idx_map().at(names[i]), static_cast<int32_t>(i));
    }
    EXPECT_LT(pins[0].get_x(), 20);
    EXPECT_EQ(pins[0].get_x(), pins[1].get_x());
    EXPECT_LT(pins[0].get_y(), pins[1].get_y());
    EXPECT_GT(pins[2].get_x(), 80);
    EXPECT_LT(pins[3].get_y(), 20);
    EXPECT_GT(pins[4].get_y(), 80);
    FPI.output();
  }
}

TEST_F(IfpNativeAdapterTest, AutoIoPlacementReplacesExplicitPortWithoutAccumulation)
{
  const auto term = design.netlistStorage().findBlockTerm("VDD");
  eccdb::FloorplanService floorplan{context};
  eccdb::DesignBlockPin input{.flags = eccdb::DesignBlockPinFlag::kExplicit | eccdb::DesignBlockPinFlag::kHasPlacement,
                                   .placement_status = eccdb::DesignPlacementStatus::kPlaced,
                                   .origin = {10, 20},
                                   .orientation = eccdb::DesignOrientation::kN};
  input.rectangles.push_back({.layer = eccdb::TechLayerId{routing_layer.entity()}, .rectangle = {-5, -2, 5, 2}});
  const auto existing = floorplan.createBlockPin(term, std::move(input));
  static_cast<void>(technology.createRoutingLayer(
      {.name = "M2"}, {.direction = eccdb::TechRoutingDirection::kVertical, .width = 10, .min_width = 10, .pitch_x = 20, .pitch_y = 20,
                       .offset_x = 10, .offset_y = 10}));

  ASSERT_NO_THROW(FPI.wrapDatabase());
  FPDM.getConfig().io_pin_layer_name_list = {"M1", "M2"};
  const auto place_auto = [] {
    ifp::IOPlacer::initInst();
    try {
      ifp::IOPlacer::getInst().placeAuto();
    } catch (...) {
      ifp::IOPlacer::destroyInst();
      throw;
    }
    ifp::IOPlacer::destroyInst();
  };

  ASSERT_NO_THROW(place_auto());
  ASSERT_NO_THROW(FPI.output());
  const auto first_ports = design.netlistStorage().blockPins(term);
  ASSERT_EQ(first_ports.size(), 1u);
  const auto first = first_ports.front();
  EXPECT_FALSE(design.netlistStorage().contains(existing));
  const auto& first_port = design.netlistStorage().blockPin(first);
  ASSERT_EQ(first_port.rectangles.size(), 1u);
  const auto first_origin = first_port.origin;
  const auto first_local = first_port.rectangles.front().rectangle;
  EXPECT_NE(first_origin, (eccdb::Point{10, 20}));

  ASSERT_NO_THROW(place_auto());
  ASSERT_NO_THROW(FPI.output());
  const auto second_ports = design.netlistStorage().blockPins(term);
  ASSERT_EQ(second_ports.size(), 1u);
  EXPECT_FALSE(design.netlistStorage().contains(first));
  const auto& second_port = design.netlistStorage().blockPin(second_ports.front());
  ASSERT_EQ(second_port.rectangles.size(), 1u);
  EXPECT_EQ(second_port.origin, first_origin);
  EXPECT_EQ(second_port.rectangles.front().rectangle, first_local);
}

TEST_F(IfpNativeAdapterTest, AutoIoPlacementUsesDirectLocationAnchorForRegularIoPort)
{
  eccdb::ConnectivityService connectivity{context};
  const auto signal = connectivity.createNet({.name = "SIG"}, false);
  const auto signal_term = connectivity.createBlockTerm({.name = "SIG", .direction = eccdb::DesignBlockTermDirection::kInput});
  connectivity.connect(signal_term, signal);
  static_cast<void>(technology.createRoutingLayer(
      {.name = "M2"}, {.direction = eccdb::TechRoutingDirection::kVertical, .width = 10, .min_width = 10, .pitch_x = 20, .pitch_y = 20,
                       .offset_x = 10, .offset_y = 10}));

  ASSERT_NO_THROW(FPI.wrapDatabase());
  FPDM.getConfig().io_pin_layer_name_list = {"M1", "M2"};
  auto& io_pins = FPDM.getDatabase().get_io_pin_list();
  const auto signal_pin = std::find_if(io_pins.begin(), io_pins.end(), [](const ifp::IOPin& pin) { return pin.get_name() == "SIG"; });
  ASSERT_NE(signal_pin, io_pins.end());
  EXPECT_FALSE(signal_pin->get_special_net());
  EXPECT_FALSE(signal_pin->get_port_exist());

  const auto place_auto = [] {
    ifp::IOPlacer::initInst();
    try {
      ifp::IOPlacer::getInst().placeAuto();
    } catch (...) {
      ifp::IOPlacer::destroyInst();
      throw;
    }
    ifp::IOPlacer::destroyInst();
  };
  ASSERT_NO_THROW(place_auto());

  ASSERT_TRUE(signal_pin->get_direct_location());
  ASSERT_EQ(signal_pin->get_new_port_list().size(), 1u);
  EXPECT_FALSE(signal_pin->get_new_port_list().front().get_placed());
  EXPECT_EQ(signal_pin->get_new_port_list().front().get_x(), -1);
  EXPECT_EQ(signal_pin->get_new_port_list().front().get_y(), -1);
  const auto anchor = eccdb::Point{signal_pin->get_x(), signal_pin->get_y()};
  ASSERT_NE(anchor, (eccdb::Point{-1, -1}));

  ASSERT_NO_THROW(FPI.output());
  const auto ports = design.netlistStorage().blockPins(signal_term);
  ASSERT_EQ(ports.size(), 1u);
  const auto& stored = design.netlistStorage().blockPin(ports.front());
  EXPECT_EQ(stored.origin, anchor);
  EXPECT_NE(stored.origin, (eccdb::Point{-1, -1}));
  ASSERT_EQ(stored.rectangles.size(), 1u);
  const auto physical = physicalBlockPinRectangles(ports.front());
  ASSERT_EQ(physical.size(), 1u);
  const auto bounds = physical.front();
  const auto die = design.globalStorage().dieBounds();
  EXPECT_TRUE(bounds.ll_x == die.ll_x || bounds.ur_x == die.ur_x || bounds.ll_y == die.ll_y || bounds.ur_y == die.ur_y);
}

TEST_F(IfpNativeAdapterTest, EmptyUpdatedIoPortListClearsPhysicalPortsButKeepsLogicalConnection)
{
  const auto term = design.netlistStorage().findBlockTerm("VDD");
  eccdb::FloorplanService floorplan{context};
  eccdb::DesignBlockPin input{.flags = eccdb::DesignBlockPinFlag::kExplicit | eccdb::DesignBlockPinFlag::kHasPlacement,
                                   .placement_status = eccdb::DesignPlacementStatus::kPlaced,
                                   .origin = {10, 20},
                                   .orientation = eccdb::DesignOrientation::kN};
  input.rectangles.push_back({.layer = eccdb::TechLayerId{routing_layer.entity()}, .rectangle = {-5, -2, 5, 2}});
  const auto existing = floorplan.createBlockPin(term, std::move(input));

  ASSERT_NO_THROW(FPI.wrapDatabase());
  auto& pin = FPDM.getDatabase().get_io_pin_list().front();
  pin.set_updated(true);
  ASSERT_NO_THROW(FPI.output());

  EXPECT_TRUE(design.netlistStorage().contains(term));
  EXPECT_EQ(design.netlistStorage().findBlockTerm("VDD"), term);
  EXPECT_EQ(design.netlistStorage().blockTerm(term).special_net, vdd);
  EXPECT_TRUE(design.netlistStorage().blockPins(term).empty());
  EXPECT_FALSE(design.netlistStorage().contains(existing));
  EXPECT_FALSE(pin.is_updated());
  EXPECT_TRUE(pin.get_new_port_list().empty());
}

TEST_F(IfpNativeAdapterTest, UnmodifiedIoPinLeavesExistingPhysicalPortAndPendingGeometryUntouched)
{
  const auto term = design.netlistStorage().findBlockTerm("VDD");
  eccdb::FloorplanService floorplan{context};
  eccdb::DesignBlockPin input{.flags = eccdb::DesignBlockPinFlag::kExplicit | eccdb::DesignBlockPinFlag::kHasPlacement,
                                   .placement_status = eccdb::DesignPlacementStatus::kPlaced,
                                   .origin = {10, 20},
                                   .orientation = eccdb::DesignOrientation::kN};
  input.rectangles.push_back({.layer = eccdb::TechLayerId{routing_layer.entity()}, .rectangle = {-5, -2, 5, 2}});
  const auto existing = floorplan.createBlockPin(term, std::move(input));

  ASSERT_NO_THROW(FPI.wrapDatabase());
  auto& pin = FPDM.getDatabase().get_io_pin_list().front();
  ifp::IOPort pending;
  pending.set_layer_name("M1");
  pending.set_coord(40, 50);
  pending.set_rect(-3, -3, 3, 3);
  pending.set_placed(true);
  pin.get_new_port_list().push_back(std::move(pending));
  ASSERT_FALSE(pin.is_updated());

  ASSERT_NO_THROW(FPI.output());

  const auto ports = design.netlistStorage().blockPins(term);
  ASSERT_EQ(ports.size(), 1u);
  EXPECT_EQ(ports.front(), existing);
  const auto& stored = design.netlistStorage().blockPin(existing);
  EXPECT_EQ(stored.origin, (eccdb::Point{10, 20}));
  ASSERT_EQ(stored.rectangles.size(), 1u);
  EXPECT_EQ(stored.rectangles.front().rectangle, (eccdb::Rect{-5, -2, 5, 2}));
  EXPECT_EQ(design.netlistStorage().blockTerm(term).special_net, vdd);
  EXPECT_FALSE(pin.is_updated());
  EXPECT_EQ(pin.get_new_port_list().size(), 1u);
}

TEST_F(IfpNativeAdapterTest, UnknownUpdatedIoPinFailsWithoutCreatingTermOrConsumingPendingDelta)
{
  ASSERT_NO_THROW(FPI.wrapDatabase());
  auto& unknown = FPDM.getDatabase().get_io_pin_list().emplace_back();
  unknown.set_name("UNKNOWN_IO");
  ifp::IOPort pending;
  pending.set_layer_name("M1");
  pending.set_coord(40, 50);
  pending.set_rect(-3, -3, 3, 3);
  pending.set_placed(true);
  unknown.get_new_port_list().push_back(std::move(pending));
  unknown.set_updated(true);

  EXPECT_THROW(FPI.output(), std::invalid_argument);
  EXPECT_FALSE(design.netlistStorage().findBlockTerm("UNKNOWN_IO"));
  EXPECT_TRUE(unknown.is_updated());
  EXPECT_EQ(unknown.get_new_port_list().size(), 1u);
}

TEST_F(IfpNativeAdapterTest, WrapsAndWritesFloorplanInstanceAndPowerGridNatively)
{
  ASSERT_NO_THROW(FPI.wrapDatabase());
  auto& database = FPDM.getDatabase();
  ASSERT_EQ(database.get_instance_list().size(), 1u);
  ASSERT_EQ(database.get_pg_net_list().size(), 1u);
  // Existing SPECIALNET geometry remains in EccDB but is not an iFP PG
  // work item.  Legacy iFP starts its generated-PG list empty as well.
  ASSERT_TRUE(database.get_pg_segment_list().empty());
  EXPECT_EQ(database.get_pg_net_list().front().get_name(), "VDD");
  ASSERT_EQ(design.routingStorage().wires(vdd).size(), 1u);

  database.get_die().set_rect(-10, -10, 110, 110);
  database.set_die_updated(true);
  auto& wrapped_instance = database.get_instance_list().front();
  wrapped_instance.set_coord(40, 20);
  wrapped_instance.set_placed(true);
  wrapped_instance.set_placement_updated(true);

  ifp::PGSegment generated;
  generated.set_net_name("VDD");
  generated.set_layer_name("M1");
  generated.set_type(ifp::PGSegmentType::kStripe);
  generated.set_width(10);
  generated.set_start_coord(10, 50);
  generated.set_end_coord(90, 50);
  generated.set_generated(true);
  database.get_pg_segment_list().push_back(generated);

  ASSERT_NO_THROW(FPI.output());

  const auto die = design.globalStorage().dieBounds();
  EXPECT_EQ(die.ll_x, -10);
  EXPECT_EQ(die.ur_y, 110);
  const auto& native_instance = design.netlistStorage().instance(instance);
  EXPECT_EQ(native_instance.origin.x, 40);
  EXPECT_EQ(native_instance.origin.y, 20);
  // The original fixed SPECIALNET route remains alongside the newly
  // generated stripe.  It was not silently erased or used as an input seed.
  EXPECT_EQ(design.routingStorage().wires(vdd).size(), 2u);
}

TEST_F(IfpNativeAdapterTest, RegeneratedRingReplacesSpecialRoutingAndRetainsFixedRegularWires)
{
  const auto signal = eccdb::ConnectivityService{context}.createNet({.name = "SIG"}, false);
  eccdb::RoutingService routing{context};
  auto add_wire = [&](eccdb::DesignWireStatus status, int32_t y) {
    const auto wire = routing.createWire({.net = signal, .status = status});
    static_cast<void>(routing.createShape(
        wire, {.wire = wire, .layer = routing_layer,
               .geometry = eccdb::DesignRouteSegment{.begin = {.position = {10, y}}, .end = {.position = {90, y}}}}));
  };
  add_wire(eccdb::DesignWireStatus::kCover, 30);
  add_wire(eccdb::DesignWireStatus::kFixed, 50);
  add_wire(eccdb::DesignWireStatus::kRouted, 70);
  static_cast<void>(design.routingStorage().appendNetShape(
      vdd, eccdb::DesignNetRectangle{.layer = routing_layer, .rectangle = {20, 20, 40, 40}}));
  FPI.wrapDatabase();
  EXPECT_TRUE(FPI.hasExistingPGRouting("VDD"));
  EXPECT_TRUE(FPI.hasExistingPGRouting("SIG"));
  EXPECT_FALSE(FPI.hasExistingPGRouting("MISSING"));
  EXPECT_EQ(FPI.getRetainedRoutingObstacles().size(), 4u);
  auto retained = FPI.getRetainedRoutingObstacles({"VDD"});
  ASSERT_EQ(retained.size(), 2u);
  std::ranges::sort(retained, {}, &ifp::RetainedObstacle::ll_y);
  EXPECT_EQ(retained[0].ll_y, 25);
  EXPECT_EQ(retained[1].ll_y, 45);
  EXPECT_TRUE(retained[0].net_name.empty());

  auto& db = FPDM.getDatabase();
  db.get_pg_net_list().front().set_generated(true);
  auto& bar = db.get_pg_segment_list().emplace_back();
  bar.set_net_name("VDD");
  bar.set_type(ifp::PGSegmentType::kRing);
  bar.set_layer_name("M1");
  bar.set_start_coord(20, 80);
  bar.set_end_coord(80, 80);
  bar.set_width(10);
  bar.set_generated(true);
  std::vector<ifp::PGSegment*> lines{&bar};
  EXPECT_FALSE(FPI.adjustLineSegmentByViaEnclosure(lines, 15, 76, 25, 84));
  EXPECT_EQ(bar.get_start_x(), 20);
  FPI.output();
  EXPECT_TRUE(design.routingStorage().netShapes(vdd).empty());
  EXPECT_EQ(design.routingStorage().wires(vdd).size(), 1u);
  EXPECT_EQ(design.routingStorage().wires(signal).size(), 3u);
  EXPECT_NE(eccdb::DefDesignExporter{design}.exportText().find("+ SHAPE RING"), std::string::npos);
}

TEST_F(IfpNativeAdapterTest, WritesGeneratedPowerShapeSemanticsToDef)
{
  ASSERT_NO_THROW(FPI.wrapDatabase());
  auto& database = FPDM.getDatabase();

  ifp::PGSegment followpin;
  followpin.set_net_name("VDD");
  followpin.set_layer_name("M1");
  followpin.set_type(ifp::PGSegmentType::kFollowPin);
  followpin.set_width(10);
  followpin.set_start_coord(10, 30);
  followpin.set_end_coord(90, 30);
  followpin.set_generated(true);
  database.get_pg_segment_list().push_back(std::move(followpin));

  ifp::PGSegment stripe;
  stripe.set_net_name("VDD");
  stripe.set_layer_name("M1");
  stripe.set_type(ifp::PGSegmentType::kStripe);
  stripe.set_width(10);
  stripe.set_start_coord(10, 50);
  stripe.set_end_coord(90, 50);
  stripe.set_generated(true);
  database.get_pg_segment_list().push_back(std::move(stripe));

  ASSERT_NO_THROW(FPI.output());
  bool saw_followpin = false;
  bool saw_stripe = false;
  for (const auto wire : design.routingStorage().wires(vdd)) {
    design.routingStorage().forEachShape(
        wire, [&](eccdb::DesignRouteShapeId, const eccdb::DesignRouteShape& shape,
                  const eccdb::DesignRouteShapeAttributes* attributes) {
          const auto* segment = std::get_if<eccdb::DesignRouteSegment>(&shape.geometry);
          if (segment == nullptr || (segment->begin.position.y != 30 && segment->begin.position.y != 50)) {
            return;
          }
          EXPECT_NE(shape.flags & eccdb::DesignWirePathFlag::kHasShape, 0u);
          ASSERT_NE(attributes, nullptr);
          if (attributes->shape == "FOLLOWPIN") {
            saw_followpin = true;
          }
          if (attributes->shape == "STRIPE") {
            saw_stripe = true;
          }
        });
  }
  EXPECT_TRUE(saw_followpin);
  EXPECT_TRUE(saw_stripe);

  const auto def = eccdb::DefDesignExporter{design}.exportText();
  EXPECT_NE(def.find("+ SHAPE FOLLOWPIN"), std::string::npos);
  EXPECT_NE(def.find("+ SHAPE STRIPE"), std::string::npos);
}

TEST_F(IfpNativeAdapterTest, MacroStagePreservesNonPlacementStateAndPublishesBlockagesOnlyInFullFlow)
{
  const auto master = library.cellMasterStorage().createCellMaster(
      {.name = "SRAM", .type = eccdb::LibraryCellMasterType::kBlock, .width = 20, .height = 10});
  const auto clk = library.masterTermStorage().createMasterTerm(
      master, {.name = "CK", .direction = eccdb::LibraryMasterTermDirection::kInput, .use = eccdb::LibraryMasterTermUse::kClock});
  static_cast<void>(library.masterPortStorage().createMasterPort(
      clk, eccdb::LibraryMasterPort{.layer_clauses = {{.layer = eccdb::TechLayerId{routing_layer.entity()},
                                                       .geometry = {.rects = {{1, 2, 5, 6}}}}}}));
  eccdb::InstanceService instances{context};
  const auto id = instances.create({.name = "sram", .master = master, .origin = {50, 40},
                                    .placement_status = eccdb::DesignPlacementStatus::kFixed});
  eccdb::FloorplanService{context}.setInstanceHalo(id, {.left = 2, .bottom = 3, .right = 4, .top = 5}, false);
  eccdb::adapters::bindFpSource(FPI, &context, true);
  FPI.wrapDatabase();
  auto& db = FPDM.getDatabase();
  const auto& cell = db.get_cell_master_map().at("SRAM");
  EXPECT_TRUE(cell.get_block());
  EXPECT_TRUE(cell.get_sequential());
  EXPECT_EQ(cell.get_signal_pin_count(), 1);
  EXPECT_EQ(cell.get_pin_directions().at("CK"), ifp::IOPinDirection::kInput);
  EXPECT_EQ(cell.get_pin_centers_dbu().at("CK"), std::make_pair(3., 4.));
  const auto& sram = db.get_instance_list().at(db.get_instance_name_to_idx_map().at("sram"));
  ASSERT_TRUE(sram.has_imported_placement_halo());
  EXPECT_EQ(sram.get_imported_placement_halo_rect(), ifp::PlanarRect(48, 37, 74, 55));
  const auto count = design.constraintStorage().blockages().size();
  db.get_macro_routing_blockage_list().push_back({"M1", ifp::PlanarRect(50, 40, 70, 50), true});
  FPI.output();
  EXPECT_EQ(design.constraintStorage().blockages().size(), count);
  eccdb::adapters::bindFpSource(FPI, context);
  FPI.output();
  FPI.output();
  ASSERT_EQ(design.constraintStorage().blockages().size(), count + 1);
  const auto& blockage = design.constraintStorage().blockage(design.constraintStorage().blockages().back());
  EXPECT_EQ(blockage.layer, eccdb::TechLayerId{routing_layer.entity()});
  EXPECT_NE(blockage.flags & eccdb::DesignBlockageFlag::kExceptPgNet, 0u);
}

TEST_F(IfpNativeAdapterTest, RecognizesCornerSitesAndDirectionalEndcapsWithoutTreatingRowEndcapsAsCorners)
{
  using Type = eccdb::LibraryCellMasterType;
  const auto pad = library.siteStorage().createSite(
      {.name = "PAD", .width = 10, .height = 10, .site_class = eccdb::LibrarySiteClass::kPad});
  const auto corner = library.siteStorage().createSite(
      {.name = "CORNER", .width = 10, .height = 10, .site_class = eccdb::LibrarySiteClass::kCorner});
  auto& masters = library.cellMasterStorage();
  static_cast<void>(masters.createCellMaster({.name = "SITE_ONLY", .type = Type::kCore, .site = corner, .width = 10, .height = 10}));
  auto add = [&](const char* name, Type type) {
    static_cast<void>(masters.createCellMaster({.name = name, .type = type, .site = pad, .width = 10, .height = 10}));
  };
  add("TL", Type::kEndcapTopLeft);
  add("TR", Type::kEndcapTopRight);
  add("BL", Type::kEndcapBottomLeft);
  add("BR", Type::kEndcapBottomRight);
  add("END", Type::kEndcap);
  add("PRE", Type::kEndcapPre);
  add("POST", Type::kEndcapPost);

  ASSERT_NO_THROW(FPI.wrapDatabase());
  const auto& cells = FPDM.getDatabase().get_cell_master_map();
  for (const auto* name : {"SITE_ONLY", "TL", "TR", "BL", "BR"}) {
    EXPECT_TRUE(cells.at(name).get_corner()) << name;
  }
  for (const auto* name : {"END", "PRE", "POST", "CORECELL"}) {
    EXPECT_FALSE(cells.at(name).get_corner()) << name;
  }
}

TEST_F(IfpNativeAdapterTest, HonorsConfiguredCornerMasterOnlyInIoCellMode)
{
  for (const auto* name : {"RING_CORNER", "RING_CORNER_ALT"}) {
    static_cast<void>(library.cellMasterStorage().createCellMaster(
        {.name = name, .type = eccdb::LibraryCellMasterType::kEndcap, .width = 10, .height = 10}));
  }
  auto& config = FPDM.getConfig();
  config.io_cell_definition_file = IFP_TEST_IO_DEFINITION;
  config.io_placer_mode = ifp::IOPlacerMode::kIOPin;
  ASSERT_NO_THROW(FPI.wrapDatabase());
  EXPECT_FALSE(FPDM.getDatabase().get_cell_master_map().at("RING_CORNER").get_corner());

  config.io_placer_mode = ifp::IOPlacerMode::kIOCell;
  ASSERT_NO_THROW(FPI.wrapDatabase());
  const auto& cells = FPDM.getDatabase().get_cell_master_map();
  EXPECT_TRUE(cells.at("RING_CORNER").get_corner());
  EXPECT_FALSE(cells.at("RING_CORNER_ALT").get_corner());
}

TEST_F(IfpNativeAdapterTest, InlineCornerAndScopedSupplyRulesUseActualMasterTerminals)
{
  static_cast<void>(library.cellMasterStorage().createCellMaster(
      {.name = "EDGE", .type = eccdb::LibraryCellMasterType::kPad, .width = 10, .height = 10}));
  auto& config = FPDM.getConfig();
  config.io_placer_mode = ifp::IOPlacerMode::kIOCell;
  config.io_cell_definition = {{"corner", {{"master", "EDGE"}}}};
  config.core_ground_net = "CORE_GND";
  config.pg_required_net_list = {"REQUIRED"};
  auto add = [&](const char* net, const char* instance, const char* pin) {
    auto& rule = config.pg_connect_list.emplace_back();
    rule.set_net_name(net);
    rule.set_net_type(ifp::PGNetType::kPower);
    rule.set_pin_name(pin);
    rule.set_instance_pattern(instance);
    rule.set_master_pattern("CORE?ELL");
  };
  add("MATCH", "u[0-3]", "VDD");
  add("NO_INSTANCE", "pad*", "VDD");
  add("NO_TERMINAL", "u*", "UNUSED");
  add("REQUIRED", "pad*", "VDD");
  FPI.wrapDatabase();
  const auto& netlist = design.netlistStorage();
  EXPECT_TRUE(FPDM.getDatabase().get_cell_master_map().at("EDGE").get_corner());
  EXPECT_TRUE(netlist.findRegularNet("MATCH"));
  EXPECT_TRUE(netlist.findRegularNet("REQUIRED"));
  EXPECT_FALSE(netlist.findRegularNet("NO_INSTANCE"));
  EXPECT_FALSE(netlist.findRegularNet("NO_TERMINAL"));
  EXPECT_EQ(netlist.net(netlist.findRegularNet("CORE_GND")).use, eccdb::DesignSignalUse::kGround);
}

TEST_F(IfpNativeAdapterTest, ChecksIoCellDefinitionBeforeCreatingSupplyNets)
{
  auto& config = FPDM.getConfig();
  config.io_placer_mode = ifp::IOPlacerMode::kIOCell;
  config.io_cell_definition_file = std::string(IFP_TEST_IO_DEFINITION) + ".missing";
  config.pg_connect_list.emplace_back().set_net_name("VDDIO");
  EXPECT_THROW(FPI.wrapDatabase(), std::runtime_error);
  EXPECT_FALSE(design.netlistStorage().findRegularNet("VDDIO"));

  config.io_placer_mode = ifp::IOPlacerMode::kIOPin;
  EXPECT_NO_THROW(FPI.wrapDatabase());
}

TEST_F(IfpNativeAdapterTest, ComputesCoreDemandWithoutPadsPhysicalCellsOrSupplyOnlyDecaps)
{
  using Type = eccdb::LibraryCellMasterType;
  using Source = eccdb::DesignInstanceSource;
  eccdb::InstanceService instances{context};
  auto add = [&](const char* name, Type type, Source source = Source::kNetlist) {
    const auto id = library.cellMasterStorage().createCellMaster({.name = name, .type = type, .width = 20, .height = 10});
    static_cast<void>(instances.create({.name = name, .master = id, .source = source}));
  };
  // The fixture's CORECELL has only a VDD pin. Count both kinds of logic, the macro and the timing buffer.
  const auto gate = library.cellMasterStorage().createCellMaster({.name = "GATE", .type = Type::kCore, .width = 20, .height = 10});
  static_cast<void>(library.masterTermStorage().createMasterTerm(
      gate, {.name = "A", .direction = eccdb::LibraryMasterTermDirection::kInput, .use = eccdb::LibraryMasterTermUse::kSignal}));
  static_cast<void>(instances.create({.name = "U_GATE", .master = gate}));
  add("LOGIC", Type::kCore);
  add("SRAM", Type::kBlock, Source::kUser);
  add("BUFFER", Type::kCore, Source::kTiming);
  add("PHYSICAL", Type::kCore, Source::kDist);
  add("PAD", Type::kPadInput);
  add("AREA_IO", Type::kPadAreaIo);
  add("FILL", Type::kPadSpacer);
  add("END", Type::kEndcapPre);
  add("COVER", Type::kCoverBump);
  add("RING", Type::kRing);
  add("TAP", Type::kCoreWelltap);
  add("ANTENNA", Type::kCoreAntennaCell);
  add("SPACER", Type::kCoreSpacer);
  add("RING_CORNER", Type::kCore);
  auto& config = FPDM.getConfig();
  config.io_placer_mode = ifp::IOPlacerMode::kIOCell;
  config.io_cell_definition_file = IFP_TEST_IO_DEFINITION;
  ASSERT_NO_THROW(FPI.wrapDatabase());
  EXPECT_DOUBLE_EQ(FPDM.getDatabase().get_cell_area(), 800.0 / 1000 / 1000);
  EXPECT_EQ(FPDM.getDatabase().get_instance_list().size(), 16u);
}

TEST_F(IfpNativeAdapterTest, RejectsOverflowInsteadOfWrappingCoreDemand)
{
  constexpr uint32_t size = 2'000'000'000;
  const auto block = library.cellMasterStorage().createCellMaster(
      {.name = "LARGE", .type = eccdb::LibraryCellMasterType::kBlock, .width = size, .height = size});
  eccdb::InstanceService instances{context};
  for (int i = 0; i < 5; ++i) {
    static_cast<void>(instances.create({.name = "BLOCK" + std::to_string(i), .master = block}));
  }
  EXPECT_THROW(FPI.wrapDatabase(), std::overflow_error);
}

TEST_F(IfpNativeAdapterTest, RoutesAroundConcaveMacroAndPadPolygonsWithoutFillingTheNotch)
{
  const auto upper = technology.createRoutingLayer(
      {.name = "M2"}, {.direction = eccdb::TechRoutingDirection::kVertical, .width = 10, .min_width = 10});
  const eccdb::Polygon polygon{{{1, 1}, {9, 1}, {9, 5}, {5, 5}, {5, 9}, {1, 9}}};
  const auto block = library.cellMasterStorage().createCellMaster(
      {.name = "BLOCK", .type = eccdb::LibraryCellMasterType::kBlock, .width = 20, .height = 10});
  const auto power = library.masterTermStorage().createMasterTerm(
      block, {.name = "VDD", .direction = eccdb::LibraryMasterTermDirection::kInOut, .use = eccdb::LibraryMasterTermUse::kPower});
  const auto port = library.masterPortStorage().createMasterPort(
      power, {.port_class = eccdb::LibraryMasterPortClass::kCore,
              .layer_clauses = {{.layer = eccdb::TechLayerId{routing_layer.entity()}, .geometry = {.polygons = {polygon}}}}});
  library.cellMasterStorage().setObs(
      block, {.layer_clauses = {{.layer = eccdb::TechLayerId{upper.entity()}, .geometry = {.polygons = {polygon}}}}});
  const auto pad = library.cellMasterStorage().createCellMaster(
      {.name = "PAD", .type = eccdb::LibraryCellMasterType::kPad, .width = 20, .height = 10});
  const auto signal = library.masterTermStorage().createMasterTerm(
      pad, {.name = "D", .direction = eccdb::LibraryMasterTermDirection::kInput, .use = eccdb::LibraryMasterTermUse::kSignal});
  ASSERT_TRUE(library.masterPortStorage().createMasterPort(
      signal, {.layer_clauses = {{.layer = eccdb::TechLayerId{routing_layer.entity()}, .geometry = {.polygons = {polygon}}}}}));
  const auto id = eccdb::InstanceService{context}.create({.name = "macro_polygon",
                                                         .master = block,
                                                         .origin = {50, 40},
                                                         .orientation = eccdb::DesignOrientation::kE,
                                                         .placement_status = eccdb::DesignPlacementStatus::kFixed});
  ASSERT_NO_THROW(FPI.wrapDatabase());
  auto& db = FPDM.getDatabase();
  auto expect_notch = [](const auto& shapes, int x, int y) {
    ASSERT_EQ(shapes.size(), 2u);
    int area = 0;
    for (const auto& shape : shapes) {
      area += shape.get_width() * shape.get_height();
      EXPECT_FALSE(x > shape.get_ll_x() && x < shape.get_ur_x() && y > shape.get_ll_y() && y < shape.get_ur_y());
    }
    EXPECT_EQ(area, 48);
  };
  const auto& macro = db.get_cell_master_map().at("BLOCK");
  expect_notch(macro.get_pg_pin_shapes(), 7, 7);
  expect_notch(macro.get_obstruction_shapes(), 7, 7);
  expect_notch(macro.get_obs_only_shapes(), 7, 7);
  for (const auto& shape : macro.get_pg_pin_shapes()) {
    EXPECT_EQ(shape.get_pin_name(), "VDD");
    EXPECT_EQ(shape.get_port_idx(), 0);
    EXPECT_TRUE(shape.is_core_port());
  }
  const auto& io = db.get_cell_master_map().at("PAD");
  expect_notch(io.get_signal_pin_shapes(), 7, 7);
  expect_notch(io.get_obstruction_shapes(), 7, 7);
  auto& placed = db.get_instance_list().at(db.get_instance_name_to_idx_map().at("macro_polygon"));
  expect_notch(placed.get_pin_shape_list(), 57, 53);
  placed.get_routing_halo_rect().set_rect(45, 35, 65, 65);
  ASSERT_NO_THROW(FPI.output());
  EXPECT_EQ(design.netlistStorage().instance(id).route_halo.max_layer, upper);
  const auto& geometry = library.masterPortStorage().masterPort(port).layer_clauses.front().geometry;
  ASSERT_TRUE(geometry.rects.empty());
  ASSERT_EQ(geometry.polygons.size(), 1u);
  EXPECT_EQ(geometry.polygons.front().points, polygon.points);
}

TEST_F(IfpNativeAdapterTest, WrapsMacroPortsAndWritesRouteHalo)
{
  const auto cut = technology.createCutLayer({.name = "V1"}, {.width = 2});
  const auto macro_master = library.cellMasterStorage().createCellMaster(
      {.name = "MACRO", .type = eccdb::LibraryCellMasterType::kBlock, .width = 20, .height = 10});
  const auto macro_term = library.masterTermStorage().createMasterTerm(
      macro_master,
      {.name = "VDD", .direction = eccdb::LibraryMasterTermDirection::kInOut, .use = eccdb::LibraryMasterTermUse::kPower});
  static_cast<void>(library.masterPortStorage().createMasterPort(
      macro_term,
      eccdb::LibraryMasterPort{.layer_clauses = {
          {.layer = eccdb::TechLayerId{routing_layer.entity()}, .geometry = {.rects = {{1, 2, 5, 6}}}},
          {.layer = eccdb::TechLayerId{cut.entity()}, .geometry = {.rects = {{0, 0, 2, 2}}}},
      }}));

  eccdb::InstanceService instances{context};
  const auto placed = instances.create({.name = "macro_e",
                                        .master = macro_master,
                                        .origin = {50, 40},
                                        .orientation = eccdb::DesignOrientation::kE,
                                        .placement_status = eccdb::DesignPlacementStatus::kFixed});
  static_cast<void>(instances.create({.name = "macro_unplaced",
                                      .master = macro_master,
                                      .placement_status = eccdb::DesignPlacementStatus::kUnplaced}));
  eccdb::ConnectivityService connectivity{context};
  connectivity.connect(design.netlistStorage().findInstanceTerm(placed, macro_term), vdd);

  ASSERT_NO_THROW(FPI.wrapDatabase());
  auto& database = FPDM.getDatabase();
  ifp::Instance* placed_macro = nullptr;
  const ifp::Instance* unplaced_macro = nullptr;
  for (auto& candidate : database.get_instance_list()) {
    if (candidate.get_name() == "macro_e") {
      placed_macro = &candidate;
    }
    if (candidate.get_name() == "macro_unplaced") {
      unplaced_macro = &candidate;
    }
  }
  ASSERT_NE(placed_macro, nullptr);
  ASSERT_NE(unplaced_macro, nullptr);
  ASSERT_EQ(placed_macro->get_pin_shape_list().size(), 1u);
  ASSERT_EQ(unplaced_macro->get_pin_shape_list().size(), 1u);

  const auto& placed_shape = placed_macro->get_pin_shape_list().front();
  EXPECT_EQ(placed_shape.get_pin_name(), "VDD");
  EXPECT_EQ(placed_shape.get_layer_name(), "M1");
  // E rotates the local PORT rectangle (1,2)-(5,6) in a 20x10 master.
  EXPECT_EQ(placed_shape.get_ll_x(), 52);
  EXPECT_EQ(placed_shape.get_ll_y(), 55);
  EXPECT_EQ(placed_shape.get_ur_x(), 56);
  EXPECT_EQ(placed_shape.get_ur_y(), 59);

  const auto& unplaced_shape = unplaced_macro->get_pin_shape_list().front();
  EXPECT_EQ(unplaced_shape.get_layer_name(), "M1");
  EXPECT_EQ(unplaced_shape.get_ll_x(), 1);
  EXPECT_EQ(unplaced_shape.get_ll_y(), 2);
  EXPECT_EQ(unplaced_shape.get_ur_x(), 5);
  EXPECT_EQ(unplaced_shape.get_ur_y(), 6);

  placed_macro->set_coord(10, 20);
  placed_macro->set_orient(ifp::PlacementOrientation::kN);
  FPI.refreshPlacedMacroPinShapes(*placed_macro, true);
  ASSERT_EQ(placed_macro->get_pin_shape_list().size(), 1u);
  EXPECT_EQ(placed_macro->get_pin_shape_list().front().get_ll_x(), 11);
  EXPECT_EQ(placed_macro->get_pin_shape_list().front().get_ll_y(), 22);
  placed_macro->set_coord(50, 40);
  placed_macro->set_orient(ifp::PlacementOrientation::kE);
  FPI.refreshPlacedMacroPinShapes(*placed_macro, true);
  EXPECT_EQ(placed_macro->get_pin_shape_list().front().get_ll_x(), 52);

  // The placed macro bounds are (50,40)-(60,60) after E orientation.
  placed_macro->get_routing_halo_rect().set_rect(45, 35, 65, 65);
  ASSERT_NO_THROW(FPI.output());

  const auto& native_macro = design.netlistStorage().instance(placed);
  EXPECT_NE(native_macro.flags & eccdb::DesignInstanceFlag::kHasRouteHalo, 0u);
  EXPECT_EQ(native_macro.route_halo.distance, 5);
  EXPECT_EQ(native_macro.route_halo.min_layer, routing_layer);
  EXPECT_EQ(native_macro.route_halo.max_layer, routing_layer);
  const auto def = eccdb::DefDesignExporter{design}.exportText();
  EXPECT_NE(def.find("+ ROUTEHALO 5 M1 M1"), std::string::npos);

  // A zero-distance ROUTEHALO still has a meaningful layer range in DEF.
  // iFP uses the macro bounds themselves for this no-margin case.
  placed_macro->get_routing_halo_rect().set_rect(50, 40, 60, 60);
  ASSERT_NO_THROW(FPI.output());
  const auto& zero_halo_macro = design.netlistStorage().instance(placed);
  EXPECT_NE(zero_halo_macro.flags & eccdb::DesignInstanceFlag::kHasRouteHalo, 0u);
  EXPECT_EQ(zero_halo_macro.route_halo.distance, 0);
  EXPECT_EQ(zero_halo_macro.route_halo.min_layer, routing_layer);
  EXPECT_EQ(zero_halo_macro.route_halo.max_layer, routing_layer);
  const auto zero_halo_def = eccdb::DefDesignExporter{design}.exportText();
  EXPECT_NE(zero_halo_def.find("+ ROUTEHALO 0 M1 M1"), std::string::npos);
}

TEST_F(IfpNativeAdapterTest, WrapsRegularNetPinsWithSingleAnchorRoundingAndPlacedIoGeometry)
{
  const auto signal_term = library.masterTermStorage().createMasterTerm(
      master, {.name = "SIG", .direction = eccdb::LibraryMasterTermDirection::kInput, .use = eccdb::LibraryMasterTermUse::kSignal});
  static_cast<void>(library.masterPortStorage().createMasterPort(
      signal_term,
      eccdb::LibraryMasterPort{.layer_clauses = {
          {.layer = eccdb::TechLayerId{routing_layer.entity()}, .geometry = {.rects = {{1, 1, 4, 4}, {8, 4, 11, 7}}}},
      }}));

  eccdb::InstanceService instances{context};
  const auto fs_instance = instances.create({.name = "u_fs",
                                             .master = master,
                                             .origin = {100, 200},
                                             .orientation = eccdb::DesignOrientation::kFS,
                                             .placement_status = eccdb::DesignPlacementStatus::kPlaced});
  const auto unplaced_instance = instances.create(
      {.name = "u_unplaced", .master = master, .placement_status = eccdb::DesignPlacementStatus::kUnplaced});

  eccdb::ConnectivityService connectivity{context};
  const auto net = connectivity.createNet({.name = "N_SIG"}, false);
  connectivity.connect(design.netlistStorage().findInstanceTerm(fs_instance, signal_term), net);
  connectivity.connect(design.netlistStorage().findInstanceTerm(unplaced_instance, signal_term), net);

  eccdb::DesignBlockPin io_port{.flags = eccdb::DesignBlockPinFlag::kExplicit | eccdb::DesignBlockPinFlag::kHasPlacement,
                                      .placement_status = eccdb::DesignPlacementStatus::kPlaced,
                                      .origin = {300, 400},
                                      .orientation = eccdb::DesignOrientation::kN};
  io_port.rectangles.push_back({.layer = eccdb::TechLayerId{routing_layer.entity()}, .rectangle = {1, 3, 4, 6}});
  std::vector<eccdb::DesignBlockPin> io_ports;
  io_ports.push_back(std::move(io_port));
  const auto io_term = connectivity.createBlockTerm(
      {.name = "IO_SIG", .direction = eccdb::DesignBlockTermDirection::kInput}, std::move(io_ports));
  connectivity.connect(io_term, net);

  ASSERT_NO_THROW(FPI.wrapDatabase());
  const auto& database = FPDM.getDatabase();
  const ifp::Net* wrapped_net = nullptr;
  for (const auto& candidate : database.get_net_list()) {
    if (candidate.get_name() == "N_SIG") {
      wrapped_net = &candidate;
      break;
    }
  }
  ASSERT_NE(wrapped_net, nullptr);
  ASSERT_EQ(wrapped_net->get_pin_num(), 3);
  ASSERT_EQ(wrapped_net->get_net_pin_list().size(), 3u);

  const ifp::NetPin* fs_pin = nullptr;
  const ifp::NetPin* unplaced_pin = nullptr;
  const ifp::NetPin* io_pin = nullptr;
  for (const auto& pin : wrapped_net->get_net_pin_list()) {
    if (pin.get_io()) {
      io_pin = &pin;
    } else if (pin.get_instance_name() == "u_fs") {
      fs_pin = &pin;
    } else if (pin.get_instance_name() == "u_unplaced") {
      unplaced_pin = &pin;
    }
  }
  ASSERT_NE(fs_pin, nullptr);
  ASSERT_NE(unplaced_pin, nullptr);
  ASSERT_NE(io_pin, nullptr);

  // The two 3-DBU-wide RECTs produce one local anchor at (6,4).  Dividing
  // each shape separately would produce a different x coordinate. FS mirrors
  // that point through the 20x10 master before applying the instance origin.
  EXPECT_EQ(fs_pin->get_pin_name(), "SIG");
  EXPECT_EQ(fs_pin->get_offset_x(), 6);
  EXPECT_EQ(fs_pin->get_offset_y(), 4);
  EXPECT_TRUE(fs_pin->get_placed());
  EXPECT_EQ(fs_pin->get_x(), 106);
  EXPECT_EQ(fs_pin->get_y(), 206);

  EXPECT_EQ(unplaced_pin->get_pin_name(), "SIG");
  EXPECT_EQ(unplaced_pin->get_offset_x(), 6);
  EXPECT_EQ(unplaced_pin->get_offset_y(), 4);
  EXPECT_FALSE(unplaced_pin->get_placed());
  EXPECT_EQ(unplaced_pin->get_x(), -1);
  EXPECT_EQ(unplaced_pin->get_y(), -1);

  EXPECT_EQ(io_pin->get_pin_name(), "IO_SIG");
  EXPECT_TRUE(io_pin->get_io());
  EXPECT_TRUE(io_pin->get_placed());
  EXPECT_EQ(io_pin->get_x(), 302);
  EXPECT_EQ(io_pin->get_y(), 404);

  const ifp::IOPin* wrapped_io = nullptr;
  for (const auto& candidate : database.get_io_pin_list()) {
    if (candidate.get_name() == "IO_SIG") {
      wrapped_io = &candidate;
      break;
    }
  }
  ASSERT_NE(wrapped_io, nullptr);
  EXPECT_TRUE(wrapped_io->get_placed());
  EXPECT_EQ(wrapped_io->get_x(), 300);
  EXPECT_EQ(wrapped_io->get_y(), 400);
}

TEST_F(IfpNativeAdapterTest, AbortDropsWorkModelWithoutSubmittingChanges)
{
  ASSERT_NO_THROW(FPI.wrapDatabase());
  auto& wrapped_instance = FPDM.getDatabase().get_instance_list().front();
  wrapped_instance.set_coord(70, 70);
  wrapped_instance.set_placed(true);
  wrapped_instance.set_placement_updated(true);

  ASSERT_NO_THROW(FPI.abortFP());

  const auto& native_instance = design.netlistStorage().instance(instance);
  EXPECT_EQ(native_instance.origin.x, 10);
  EXPECT_EQ(native_instance.origin.y, 10);
}

TEST_F(IfpNativeAdapterTest, DesignSourceDispatchesOnDestroyAndDetachReleasesIt)
{
  const auto released_source = std::shared_ptr<ifp::FPDesignSource>{};

  auto completed_state = std::make_shared<SourceLifecycleState>();
  std::weak_ptr<CountingDesignSource> completed_source;
  {
    auto source = std::make_shared<CountingDesignSource>(completed_state);
    completed_source = source;
    FPI.setDesignSource(source);
  }
  ASSERT_FALSE(completed_source.expired());
  ASSERT_NO_THROW(FPI.wrapDatabase());
  EXPECT_EQ(completed_state->wrap_count, 1u);
  ASSERT_NO_THROW(FPI.destroyFP());
  EXPECT_EQ(completed_state->output_count, 1u);
  EXPECT_FALSE(completed_source.expired());
  FPI.setDesignSource(released_source);
  EXPECT_TRUE(completed_source.expired());

  ifp::DataManager::initInst();
  auto aborted_state = std::make_shared<SourceLifecycleState>();
  std::weak_ptr<CountingDesignSource> aborted_source;
  {
    auto source = std::make_shared<CountingDesignSource>(aborted_state);
    aborted_source = source;
    FPI.setDesignSource(source);
  }
  ASSERT_NO_THROW(FPI.wrapDatabase());
  EXPECT_EQ(aborted_state->wrap_count, 1u);
  ASSERT_NO_THROW(FPI.abortFP());
  EXPECT_EQ(aborted_state->output_count, 0u);
  EXPECT_FALSE(aborted_source.expired());
  FPI.setDesignSource(released_source);
  EXPECT_TRUE(aborted_source.expired());
}

class IfpSupplyPadTest : public IfpNativeAdapterTest
{
 protected:
  void bindPads()
  {
    const auto pad = library.cellMasterStorage().createCellMaster(
        {.name = "POWER_PAD", .type = eccdb::LibraryCellMasterType::kPadPower, .width = 40, .height = 40});
    const auto pin = library.masterTermStorage().createMasterTerm(
        pad, {.name = "VDD", .direction = eccdb::LibraryMasterTermDirection::kInOut, .use = eccdb::LibraryMasterTermUse::kPower});
    const auto layer = eccdb::TechLayerId{routing_layer.entity()};
    static_cast<void>(library.masterPortStorage().createMasterPort(
        pin, {.port_class = eccdb::LibraryMasterPortClass::kCore, .layer_clauses = {{.layer = layer, .geometry = {.rects = {{0, 0, 40, 40}}}}}}));
    static_cast<void>(library.masterPortStorage().createMasterPort(
        pin, {.layer_clauses = {{.layer = layer, .geometry = {.rects = {{0, 0, 20, 20}}}}}}));
    eccdb::InstanceService instances{context};
    for (const auto* name : {"PAD_B", "PAD_A", "OTHER"}) {
      static_cast<void>(instances.create({.name = name, .master = pad, .origin = {10, 20},
                                          .orientation = eccdb::DesignOrientation::kE, .placement_status = eccdb::DesignPlacementStatus::kFixed}));
    }
    FPDM.getConfig().io_placer_mode = ifp::IOPlacerMode::kIOCell;
    FPI.wrapDatabase();
    for (auto& cell : FPDM.getDatabase().get_instance_list()) {
      if (cell.get_name() == "PAD_A" || cell.get_name() == "PAD_B") {
        cell.set_io_cell_net_name("VDD");
        cell.set_io_cell_pin_name("VDD");
        if (cell.get_name() == "PAD_B") {
          cell.set_coord(50, 20);
        }
      }
    }
  }
};

TEST_F(IfpSupplyPadTest, RejectsSignalCollisionBeforeWritingPhysicalChanges)
{
  eccdb::ConnectivityService connectivity{context};
  auto& netlist = design.netlistStorage();
  ASSERT_TRUE(connectivity.deleteBlockTerm(netlist.findBlockTerm("VDD")));
  const auto signal = connectivity.createNet({.name = "DATA"}, false);
  const auto term = connectivity.createBlockTerm(
      {.name = "VDD", .direction = eccdb::DesignBlockTermDirection::kInput, .use = eccdb::DesignSignalUse::kSignal});
  connectivity.connect(term, signal);
  bindPads();
  EXPECT_THROW(FPI.output(), std::invalid_argument);
  EXPECT_EQ(netlist.blockTerm(term).net, signal);
  EXPECT_FALSE(netlist.blockTerm(term).special_net);
  EXPECT_TRUE(netlist.blockTerm(term).pins.empty());
  EXPECT_EQ(netlist.instance(netlist.findInstance("PAD_B")).origin.x, 10);
}

TEST_F(IfpSupplyPadTest, RejectsConflictingSupplyBindingsBeforeWritingPorts)
{
  bindPads();
  auto& nets = FPDM.getDatabase().get_pg_net_list();
  nets.front().set_type(ifp::PGNetType::kGround);
  EXPECT_THROW(FPI.output(), std::invalid_argument);
  nets.front().set_type(ifp::PGNetType::kPower);
  auto& other = nets.emplace_back();
  other.set_name("VDDIO");
  other.set_type(ifp::PGNetType::kPower);
  other.add_io_pin("VDD", ifp::IOPinDirection::kInOut);
  EXPECT_THROW(FPI.output(), std::invalid_argument);
  const auto& netlist = design.netlistStorage();
  EXPECT_FALSE(netlist.findSpecialNet("VDDIO"));
  EXPECT_TRUE(netlist.blockTerm(netlist.findBlockTerm("VDD")).pins.empty());
}

TEST_F(IfpSupplyPadTest, CreatesMissingSpecialInoutForIoCellModeOnly)
{
  eccdb::ConnectivityService connectivity{context};
  const auto& netlist = design.netlistStorage();
  ASSERT_TRUE(connectivity.deleteBlockTerm(netlist.findBlockTerm("VDD")));
  bindPads();
  FPDM.getConfig().io_placer_mode = ifp::IOPlacerMode::kIOPin;
  ASSERT_NO_THROW(FPI.output());
  EXPECT_FALSE(netlist.findBlockTerm("VDD"));

  FPDM.getConfig().io_placer_mode = ifp::IOPlacerMode::kIOCell;
  ASSERT_NO_THROW(FPI.output());
  const auto term = netlist.findBlockTerm("VDD");
  ASSERT_TRUE(term);
  const auto& supply = netlist.blockTerm(term);
  EXPECT_EQ(supply.special_net, vdd);
  EXPECT_EQ(supply.direction, eccdb::DesignBlockTermDirection::kInOut);
  EXPECT_EQ(supply.use, eccdb::DesignSignalUse::kPower);
  EXPECT_NE(supply.flags & eccdb::DesignBlockTermFlag::kSpecial, 0u);
  EXPECT_EQ(supply.pins.size(), 2u);
}

TEST_F(IfpSupplyPadTest, PreservesExistingSupplyIdentityAndMarksSpecialEvenWithASameNameRegularNet)
{
  eccdb::ConnectivityService connectivity{context};
  const auto regular = connectivity.createNet({.name = "VDD", .use = eccdb::DesignSignalUse::kPower}, false);
  const auto& netlist = design.netlistStorage();
  const auto term = netlist.findBlockTerm("VDD");
  connectivity.connect(term, regular);
  bindPads();
  ASSERT_NO_THROW(FPI.output());
  EXPECT_EQ(netlist.findBlockTerm("VDD"), term);
  EXPECT_EQ(netlist.blockTerm(term).net, regular);
  EXPECT_EQ(netlist.blockTerm(term).special_net, vdd);
  EXPECT_NE(netlist.blockTerm(term).flags & eccdb::DesignBlockTermFlag::kSpecial, 0u);
  const auto def = eccdb::DefDesignExporter{design}.exportText();
  EXPECT_NE(def.find("+ NET VDD\n  + SPECIAL"), std::string::npos);
}

TEST_F(IfpSupplyPadTest, PublishesPhysicalSupplyPortsOnlyForBoundIoPads)
{
  bindPads();
  const auto layer = eccdb::TechLayerId{routing_layer.entity()};
  const auto& netlist = design.netlistStorage();
  const auto term = netlist.findBlockTerm("VDD");
  const eccdb::PhysicalDesignService physical{context};
  for (int pass = 0; pass < 2; ++pass) {
    ASSERT_NO_THROW(FPI.output());
    EXPECT_EQ(netlist.blockTerm(term).special_net, vdd);
    const auto pins = physical.blockPins(term);
    ASSERT_EQ(pins.size(), 2u);
    for (int i = 0; i < 2; ++i) {
      const auto& port = physical.blockPin(pins[i]);
      EXPECT_EQ(port.origin.x, 20 + i * 40);
      EXPECT_EQ(port.origin.y, 50);
      EXPECT_EQ(port.placement_status, eccdb::DesignPlacementStatus::kFixed);
      EXPECT_NE(port.flags & eccdb::DesignBlockPinFlag::kExplicit, 0u);
      ASSERT_EQ(port.rectangles.size(), 1u);
      EXPECT_EQ(port.rectangles.front().layer, layer);
      EXPECT_EQ(port.rectangles.front().rectangle.ll_x, -5);
      EXPECT_EQ(port.rectangles.front().rectangle.ur_y, 5);
    }
  }
}

TEST_F(IfpNativeAdapterTest, PowerPinNamesAreUniqueAndWritebackConnectsNewOccurrences)
{
  eccdb::InstanceService instances{context};
  eccdb::ConnectivityService connectivity{context};
  for (int index = 1; index < 128; ++index) {
    const auto added = instances.create({.name = "u" + std::to_string(index), .master = master});
    connectivity.connect(design.netlistStorage().findInstanceTerm(added, vdd_term), vdd);
  }
  ASSERT_NO_THROW(FPI.wrapDatabase());
  auto& pg_net = FPDM.getDatabase().get_pg_net_list().front();
  ASSERT_EQ(pg_net.get_instance_pin_name_list().size(), 1u);
  EXPECT_EQ(pg_net.get_instance_pin_name_list().front(), "VDD");

  // A newly generated physical cell must receive the PG relation, and an
  // external duplicate name must not duplicate its reverse-net endpoint.
  pg_net.add_instance_pin("VDD");
  const auto added = instances.create({.name = "new_pg_cell", .master = master});
  const auto term = design.netlistStorage().findInstanceTerm(added, vdd_term);
  ASSERT_NO_THROW(FPI.output());
  const auto& netlist = design.netlistStorage();
  const auto* wildcard = netlist.specialNetWildcard(vdd);
  ASSERT_NE(wildcard, nullptr);
  ASSERT_EQ(wildcard->selectors.size(), 1u);
  EXPECT_EQ(wildcard->selectors.front().term_name, "VDD");
  EXPECT_EQ(netlist.specialNetForInstanceTerm(term), vdd);
  EXPECT_EQ(netlist.resolvedInstanceTerms(vdd).size(), 129u);
  EXPECT_TRUE(netlist.instanceTerms(vdd).empty());
}

TEST_F(IfpNativeAdapterTest, PgWildcardsConnectPostFloorplanInstancesAndSurviveRoundTrip)
{
  static_cast<void>(library.masterTermStorage().createMasterTerm(
      master, {.name = "VSS", .direction = eccdb::LibraryMasterTermDirection::kInOut, .use = eccdb::LibraryMasterTermUse::kGround}));
  ASSERT_NO_THROW(FPI.wrapDatabase());
  ifp::PGNet ground;
  ground.set_name("VSS");
  ground.set_type(ifp::PGNetType::kGround);
  ground.add_instance_pin("VSS");
  FPDM.getDatabase().get_pg_net_list().push_back(std::move(ground));
  ASSERT_NO_THROW(FPI.output());

  eccdb::InstanceService instances{context};
  const auto added = instances.create({.name = "post_floorplan", .master = master});
  const auto& netlist = design.netlistStorage();
  const auto vss = netlist.findSpecialNet("VSS");
  ASSERT_TRUE(vss);
  const auto assert_connections = [&] {
    const auto def = eccdb::DefDesignExporter{design}.exportText();
    for (const auto& [name, net] : {std::pair{"VDD", vdd}, std::pair{"VSS", vss}}) {
      const auto term = netlist.findInstanceTerm(added, name);
      ASSERT_TRUE(term);
      EXPECT_EQ(netlist.specialNetForInstanceTerm(term), net);
      std::size_t matches = 0;
      netlist.forEachConnectedInstanceTerm(net, [&](auto pin) { matches += pin == term; });
      EXPECT_EQ(matches, 1u);
      EXPECT_TRUE(netlist.instanceTerms(net).empty());
      EXPECT_NE(def.find(std::string{"( * "} + name + " )"), std::string::npos);
      EXPECT_EQ(def.find(std::string{"( post_floorplan "} + name + " )"), std::string::npos);
    }
  };
  assert_connections();
  ASSERT_NO_THROW(FPI.wrapDatabase());
  ASSERT_NO_THROW(FPI.output());
  assert_connections();
}

TEST_F(IfpNativeAdapterTest, PgWildcardPreservesScopedPowerDomainOverride)
{
  const auto macro = library.cellMasterStorage().createCellMaster(
      {.name = "MACRO", .type = eccdb::LibraryCellMasterType::kBlock, .width = 20, .height = 20});
  static_cast<void>(library.masterTermStorage().createMasterTerm(
      macro, {.name = "VDD", .direction = eccdb::LibraryMasterTermDirection::kInOut, .use = eccdb::LibraryMasterTermUse::kPower}));
  eccdb::InstanceService instances{context};
  const auto macro_instance = instances.create({.name = "u_macro", .master = macro});
  eccdb::ConnectivityService{context}.disconnect(design.netlistStorage().findInstanceTerm(instance, vdd_term), vdd);
  ASSERT_NO_THROW(FPI.wrapDatabase());
  for (const auto& [net_name, scoped] : {std::pair{"VDD_CORE", false}, std::pair{"VDD_MACRO", true}}) {
    ifp::PGNet supply;
    supply.set_name(net_name);
    supply.set_type(ifp::PGNetType::kPower);
    if (scoped) {
      supply.add_instance_pin("u_macro", "VDD");
    } else {
      supply.add_instance_pin("VDD");
      supply.add_instance_pin("u_macro", "VDD");
    }
    FPDM.getDatabase().get_pg_net_list().push_back(std::move(supply));
  }
  ASSERT_NO_THROW(FPI.output());

  const auto added = instances.create({.name = "post_floorplan", .master = master});
  const auto& netlist = design.netlistStorage();
  const auto core_net = netlist.findSpecialNet("VDD_CORE");
  const auto macro_net = netlist.findSpecialNet("VDD_MACRO");
  ASSERT_TRUE(core_net);
  ASSERT_TRUE(macro_net);
  const auto macro_pin = netlist.findInstanceTerm(macro_instance, "VDD");
  const auto assert_domains = [&] {
    EXPECT_EQ(netlist.instanceTerm(macro_pin).special_net, macro_net);
    EXPECT_EQ(netlist.specialNetForInstanceTerm(macro_pin), macro_net);
    EXPECT_EQ(netlist.specialNetForInstanceTerm(netlist.findInstanceTerm(instance, vdd_term)), core_net);
    EXPECT_EQ(netlist.specialNetForInstanceTerm(netlist.findInstanceTerm(added, vdd_term)), core_net);
    EXPECT_TRUE(netlist.instanceTerms(core_net).empty());
    EXPECT_EQ(netlist.instanceTerms(macro_net).size(), 1u);
  };
  assert_domains();
  ASSERT_NO_THROW(FPI.wrapDatabase());
  ASSERT_NO_THROW(FPI.output());
  assert_domains();
}

TEST_F(IfpNativeAdapterTest, WritesGeneratedPowerViaAsNativeDesignVia)
{
  const auto cut = technology.createCutLayer({.name = "V1"}, {.width = 2});
  const auto upper = technology.createRoutingLayer(
      {.name = "M2"},
      {.direction = eccdb::TechRoutingDirection::kVertical, .width = 10, .min_width = 10, .pitch_x = 20, .pitch_y = 20,
       .offset_x = 10, .offset_y = 10});
  const auto rule = technology.viaRuleGenerateStorage().createViaRuleGenerate(
      {.name = "VIA12", .flags = eccdb::TechViaRuleGenerateFlag::kDefault},
      {.layer = routing_layer, .enclosure_overhang1 = 2, .enclosure_overhang2 = 2},
      {.layer = cut,
       .flags = eccdb::TechViaRuleGenerateCutLayerFlag::kHasRect | eccdb::TechViaRuleGenerateCutLayerFlag::kHasSpacing,
       .cut_rect = {-1, -1, 1, 1},
       .spacing_x = 2,
       .spacing_y = 2},
      {.layer = upper, .enclosure_overhang1 = 2, .enclosure_overhang2 = 2});
  ASSERT_TRUE(rule);

  ASSERT_NO_THROW(FPI.wrapDatabase());
  auto& database = FPDM.getDatabase();
  ifp::PGSegment via;
  via.set_net_name("VDD");
  via.set_type(ifp::PGSegmentType::kVia);
  via.set_bottom_layer_name("M1");
  via.set_top_layer_name("M2");
  via.set_via_width(10);
  via.set_via_height(10);
  via.set_start_coord(40, 10);
  via.set_generated(true);
  database.get_pg_segment_list().push_back(std::move(via));

  ASSERT_NO_THROW(FPI.output());
  EXPECT_EQ(design.routingStorage().viaCount(), 1u);
  bool found_via_shape = false;
  for (const auto wire : design.routingStorage().wires(vdd)) {
    design.routingStorage().forEachShape(wire, [&](eccdb::DesignRouteShapeId, const eccdb::DesignRouteShape& shape,
                                                   const eccdb::DesignRouteShapeAttributes* attributes) {
      const auto* route_via = std::get_if<eccdb::DesignRouteVia>(&shape.geometry);
      if (route_via != nullptr) {
        found_via_shape = true;
        EXPECT_TRUE(route_via->via.design_via);
        EXPECT_EQ(shape.layer, routing_layer);
        EXPECT_EQ(route_via->exit_layer, upper);
        EXPECT_NE(shape.flags & eccdb::DesignWirePathFlag::kHasShape, 0u);
        ASSERT_NE(attributes, nullptr);
        EXPECT_EQ(attributes->shape, "STRIPE");
      }
    });
  }
  EXPECT_TRUE(found_via_shape);
}

TEST_F(IfpNativeAdapterTest, GeneratedPowerStripesCoverViaEnclosuresInBothDirections)
{
  const auto cut = technology.createCutLayer({.name = "V1"}, {.width = 2});
  const auto upper = technology.createRoutingLayer(
      {.name = "M2"}, {.direction = eccdb::TechRoutingDirection::kVertical, .width = 20, .min_width = 20, .pitch_x = 40, .pitch_y = 40,
                       .offset_x = 20, .offset_y = 20});
  static_cast<void>(technology.viaRuleGenerateStorage().createViaRuleGenerate(
      {.name = "VIA12", .flags = eccdb::TechViaRuleGenerateFlag::kDefault},
      {.layer = routing_layer, .enclosure_overhang1 = 2, .enclosure_overhang2 = 2},
      {.layer = cut,
       .flags = eccdb::TechViaRuleGenerateCutLayerFlag::kHasRect | eccdb::TechViaRuleGenerateCutLayerFlag::kHasSpacing,
       .cut_rect = {-1, -1, 1, 1},
       .spacing_x = 2,
       .spacing_y = 2},
      {.layer = upper, .enclosure_overhang1 = 2, .enclosure_overhang2 = 2}));

  ASSERT_NO_THROW(FPI.wrapDatabase());
  struct StripeViaCase
  {
    eccdb::TechRoutingLayerId layer;
    eccdb::Point begin;
    eccdb::Point end;
    eccdb::Point via_origin;
    int32_t via_width;
    int32_t via_height;
  };
  // The stripe width covers the via across the line but not beyond the
  // endpoint. Each case therefore requires the iFP enclosure adjustment to
  // extend the correct endpoint before the native shape is created.
  const std::array<StripeViaCase, 4> cases{{
      {routing_layer, {80, 20}, {140, 20}, {80, 20}, 40, 20},
      {routing_layer, {140, 60}, {80, 60}, {80, 60}, 40, 20},
      {upper, {220, 140}, {220, 200}, {220, 140}, 20, 40},
      {upper, {260, 200}, {260, 140}, {260, 140}, 20, 40},
  }};

  auto& database = FPDM.getDatabase();
  for (const auto& test_case : cases) {
    ifp::PGSegment stripe;
    stripe.set_net_name("VDD");
    stripe.set_layer_name(test_case.layer == routing_layer ? "M1" : "M2");
    stripe.set_type(ifp::PGSegmentType::kStripe);
    stripe.set_width(40);
    stripe.set_start_coord(test_case.begin.x, test_case.begin.y);
    stripe.set_end_coord(test_case.end.x, test_case.end.y);
    stripe.set_generated(true);
    database.get_pg_segment_list().push_back(std::move(stripe));

    ifp::PGSegment via;
    via.set_net_name("VDD");
    via.set_type(ifp::PGSegmentType::kVia);
    via.set_bottom_layer_name("M1");
    via.set_top_layer_name("M2");
    via.set_via_width(test_case.via_width);
    via.set_via_height(test_case.via_height);
    via.set_start_coord(test_case.via_origin.x, test_case.via_origin.y);
    via.set_generated(true);
    database.get_pg_segment_list().push_back(std::move(via));
  }

  ASSERT_NO_THROW(FPI.output());
  const eccdb::PhysicalDesignService physical{context};
  for (const auto& test_case : cases) {
    bool found_stripe = false;
    eccdb::Rect stripe_bounds;
    std::optional<eccdb::DesignRouteVia> output_via;
    for (const auto wire : design.routingStorage().wires(vdd)) {
      design.routingStorage().forEachShape(
          wire, [&](eccdb::DesignRouteShapeId, const eccdb::DesignRouteShape& shape,
                    const eccdb::DesignRouteShapeAttributes* attributes) {
            if (const auto* via = std::get_if<eccdb::DesignRouteVia>(&shape.geometry)) {
              if (via->origin.position == test_case.via_origin) {
                output_via = *via;
              }
              return;
            }
            const auto* segment = std::get_if<eccdb::DesignRouteSegment>(&shape.geometry);
            if (segment == nullptr || attributes == nullptr || shape.layer != test_case.layer) {
              return;
            }
            const auto begin_x = std::min(test_case.begin.x, test_case.end.x);
            const auto end_x = std::max(test_case.begin.x, test_case.end.x);
            const auto begin_y = std::min(test_case.begin.y, test_case.end.y);
            const auto end_y = std::max(test_case.begin.y, test_case.end.y);
            const bool expected_horizontal = test_case.begin.y == test_case.end.y;
            const bool same_line = expected_horizontal
                                       ? segment->begin.position.y == test_case.begin.y && segment->end.position.y == test_case.begin.y
                                       : segment->begin.position.x == test_case.begin.x && segment->end.position.x == test_case.begin.x;
            const bool covers_original_line = std::min(segment->begin.position.x, segment->end.position.x) <= begin_x
                                              && std::max(segment->begin.position.x, segment->end.position.x) >= end_x
                                              && std::min(segment->begin.position.y, segment->end.position.y) <= begin_y
                                              && std::max(segment->begin.position.y, segment->end.position.y) >= end_y;
            if (!same_line || !covers_original_line) {
              return;
            }
            const auto half_width = attributes->width / 2;
            stripe_bounds = {std::min(segment->begin.position.x, segment->end.position.x) - half_width,
                             std::min(segment->begin.position.y, segment->end.position.y) - half_width,
                             std::max(segment->begin.position.x, segment->end.position.x) + half_width,
                             std::max(segment->begin.position.y, segment->end.position.y) + half_width};
            found_stripe = true;
          });
    }
    ASSERT_TRUE(found_stripe);
    ASSERT_TRUE(output_via.has_value());
    ASSERT_TRUE(output_via->via.design_via);

    std::vector<eccdb::Rect> via_enclosures;
    physical.forEachDesignViaGeometry(
        output_via->via.design_via, output_via->origin.position, eccdb::DesignOrientation::kN,
        {.rectangle = [&](const eccdb::PhysicalLayerRect& rectangle) {
          if (rectangle.layer == eccdb::TechLayerId{test_case.layer.entity()}) {
            via_enclosures.push_back(rectangle.rectangle);
          }
        }});
    ASSERT_EQ(via_enclosures.size(), 1u);
    const auto& enclosure = via_enclosures.front();
    EXPECT_LE(stripe_bounds.ll_x, enclosure.ll_x);
    EXPECT_LE(stripe_bounds.ll_y, enclosure.ll_y);
    EXPECT_GE(stripe_bounds.ur_x, enclosure.ur_x);
    EXPECT_GE(stripe_bounds.ur_y, enclosure.ur_y);
  }
}

TEST_F(IfpNativeAdapterTest, RepeatedCompletedOutputDoesNotDuplicateUpdatedIoOrGeneratedPowerGeometry)
{
  const auto cut = technology.createCutLayer({.name = "V1"}, {.width = 2});
  const auto upper = technology.createRoutingLayer(
      {.name = "M2"}, {.direction = eccdb::TechRoutingDirection::kVertical, .width = 10, .min_width = 10, .pitch_x = 20, .pitch_y = 20,
                       .offset_x = 10, .offset_y = 10});
  static_cast<void>(technology.viaRuleGenerateStorage().createViaRuleGenerate(
      {.name = "VIA12", .flags = eccdb::TechViaRuleGenerateFlag::kDefault},
      {.layer = routing_layer, .enclosure_overhang1 = 2, .enclosure_overhang2 = 2},
      {.layer = cut,
       .flags = eccdb::TechViaRuleGenerateCutLayerFlag::kHasRect | eccdb::TechViaRuleGenerateCutLayerFlag::kHasSpacing,
       .cut_rect = {-1, -1, 1, 1},
       .spacing_x = 2,
       .spacing_y = 2},
      {.layer = upper, .enclosure_overhang1 = 2, .enclosure_overhang2 = 2}));

  ASSERT_NO_THROW(FPI.wrapDatabase());
  auto& database = FPDM.getDatabase();
  auto& pin = database.get_io_pin_list().front();
  pin.set_coord(40, 50);
  pin.set_placed(true);
  pin.set_updated(true);
  ifp::IOPort port;
  port.set_layer_name("M1");
  port.set_coord(40, 50);
  port.set_rect(-5, -2, 5, 2);
  port.set_placed(true);
  pin.get_new_port_list().push_back(std::move(port));

  ifp::PGSegment stripe;
  stripe.set_net_name("VDD");
  stripe.set_layer_name("M1");
  stripe.set_type(ifp::PGSegmentType::kStripe);
  stripe.set_width(10);
  stripe.set_start_coord(10, 50);
  stripe.set_end_coord(90, 50);
  stripe.set_generated(true);
  database.get_pg_segment_list().push_back(std::move(stripe));

  ifp::PGSegment via;
  via.set_net_name("VDD");
  via.set_type(ifp::PGSegmentType::kVia);
  via.set_bottom_layer_name("M1");
  via.set_top_layer_name("M2");
  via.set_via_width(10);
  via.set_via_height(10);
  via.set_start_coord(40, 50);
  via.set_generated(true);
  database.get_pg_segment_list().push_back(std::move(via));

  ASSERT_NO_THROW(FPI.output());
  EXPECT_FALSE(pin.is_updated());
  EXPECT_TRUE(pin.get_new_port_list().empty());
  const auto term = design.netlistStorage().findBlockTerm("VDD");
  const auto count_shapes = [&]() {
    std::size_t count = 0;
    for (const auto wire : design.routingStorage().wires(vdd)) {
      design.routingStorage().forEachShape(wire, [&](auto, const auto&, const auto*) { ++count; });
    }
    return count;
  };
  const auto expected_wires = design.routingStorage().wires(vdd).size();
  const auto expected_shapes = count_shapes();
  const auto expected_vias = design.routingStorage().viaCount();
  const auto expected_ports = design.netlistStorage().blockPins(term).size();
  const auto expected_terms = design.netlistStorage().resolvedInstanceTerms(vdd);
  ASSERT_EQ(expected_wires, 2u);
  ASSERT_EQ(expected_shapes, 3u);
  ASSERT_EQ(expected_vias, 1u);
  ASSERT_EQ(expected_ports, 1u);
  ASSERT_EQ(expected_terms.size(), 1u);
  const auto* wildcard = design.netlistStorage().specialNetWildcard(vdd);
  ASSERT_NE(wildcard, nullptr);
  ASSERT_EQ(wildcard->selectors.size(), 1u);
  const auto expected_order = wildcard->selectors.front().order;

  ASSERT_NO_THROW(FPI.output());
  EXPECT_EQ(design.routingStorage().wires(vdd).size(), expected_wires);
  EXPECT_EQ(count_shapes(), expected_shapes);
  EXPECT_EQ(design.routingStorage().viaCount(), expected_vias);
  EXPECT_EQ(design.netlistStorage().blockPins(term).size(), expected_ports);
  EXPECT_EQ(design.netlistStorage().resolvedInstanceTerms(vdd), expected_terms);
  wildcard = design.netlistStorage().specialNetWildcard(vdd);
  ASSERT_NE(wildcard, nullptr);
  ASSERT_EQ(wildcard->selectors.size(), 1u);
  EXPECT_EQ(wildcard->selectors.front().order, expected_order);
}

TEST_F(IfpNativeAdapterTest, ReusesFixedDesignViaWithoutGenerateRule)
{
  const auto cut = technology.createCutLayer({.name = "V1"}, {.width = 2});
  const auto upper = technology.createRoutingLayer(
      {.name = "M2"}, {.direction = eccdb::TechRoutingDirection::kVertical, .width = 10, .min_width = 10});
  const auto existing = createFixedVia("V1_10x10", routing_layer, cut, upper);
  eccdb::RoutingService routing{context};
  const auto original_geometry = routing.via(existing).rectangles;
  ASSERT_EQ(original_geometry.size(), 3u);

  ASSERT_NO_THROW(FPI.wrapDatabase());
  requestVia("M1", "M2", {20, 20});
  requestVia("M1", "M2", {40, 20});
  ASSERT_NO_THROW(FPI.output());
  auto shapes = placedVias();
  ASSERT_EQ(shapes.size(), 2u);
  for (const auto& shape : shapes) {
    EXPECT_EQ(shape.entry, routing_layer);
    EXPECT_EQ(shape.geometry.exit_layer, upper);
    EXPECT_EQ(shape.geometry.via.design_via, existing);
    EXPECT_FALSE(shape.geometry.via.tech_via);
  }
  EXPECT_EQ(design.routingStorage().viaCount(), 1u);
  EXPECT_EQ(routing.findVia("V1_10x10"), existing);
  EXPECT_EQ(routing.via(existing).rectangles, original_geometry);

  // A later writeback has a fresh adapter cache but must still reuse the
  // persistent VIA definition rather than creating another one.
  requestVia("M1", "M2", {60, 20});
  ASSERT_NO_THROW(FPI.output());
  shapes = placedVias();
  ASSERT_EQ(shapes.size(), 3u);
  for (const auto& shape : shapes) {
    EXPECT_EQ(shape.geometry.via.design_via, existing);
  }
  EXPECT_EQ(design.routingStorage().viaCount(), 1u);
  EXPECT_EQ(routing.via(existing).rectangles, original_geometry);

  std::vector<eccdb::Rect> rectangles;
  const eccdb::PhysicalDesignService physical{context};
  physical.forEachDesignViaGeometry(existing, {.rectangle = [&](const eccdb::PhysicalLayerRect& rect) {
                                      rectangles.push_back(rect.rectangle);
                                    }});
  EXPECT_EQ(rectangles, (std::vector<eccdb::Rect>{{-5, -5, 5, 5}, {-1, -1, 1, 1}, {-5, -5, 5, 5}}));
}

TEST_F(IfpNativeAdapterTest, ReusesFixedTechViaWithoutGenerateRule)
{
  const auto cut = technology.createCutLayer({.name = "V1"}, {.width = 2});
  const auto upper = technology.createRoutingLayer(
      {.name = "M2"}, {.direction = eccdb::TechRoutingDirection::kVertical, .width = 10, .min_width = 10});
  const auto existing = technology.viaMasterStorage().createFixedViaMaster(
      eccdb::TechViaMaster{.name = "V1_10x10"},
      eccdb::TechViaMasterShapeInput{.bottom_layer = routing_layer,
                                    .bottom_geometry = {.rects = {{-5, -5, 5, 5}}},
                                    .cut_layer = cut,
                                    .cut_geometry = {.rects = {{-1, -1, 1, 1}}},
                                    .top_layer = upper,
                                    .top_geometry = {.rects = {{-5, -5, 5, 5}}}});

  ASSERT_NO_THROW(FPI.wrapDatabase());
  requestVia("M1", "M2", {20, 20});
  ASSERT_NO_THROW(FPI.output());
  const auto shapes = placedVias();
  ASSERT_EQ(shapes.size(), 1u);
  EXPECT_EQ(shapes.front().geometry.via.tech_via, existing);
  EXPECT_FALSE(shapes.front().geometry.via.design_via);
  EXPECT_EQ(shapes.front().entry, routing_layer);
  EXPECT_EQ(shapes.front().geometry.exit_layer, upper);
  EXPECT_EQ(design.routingStorage().viaCount(), 0u);
}

TEST_F(IfpNativeAdapterTest, IncompatibleNamedViaIsPreservedWhenGeneratingFallback)
{
  const auto cut1 = technology.createCutLayer({.name = "V1"}, {.width = 2});
  const auto middle = technology.createRoutingLayer(
      {.name = "M2"}, {.direction = eccdb::TechRoutingDirection::kVertical, .width = 10, .min_width = 10});
  const auto cut2 = technology.createCutLayer({.name = "V2"}, {.width = 2});
  const auto upper = technology.createRoutingLayer(
      {.name = "M3"}, {.direction = eccdb::TechRoutingDirection::kHorizontal, .width = 10, .min_width = 10});
  const auto existing = createFixedVia("V1_10x10", middle, cut2, upper);
  const auto rule = createViaRule("GEN12", routing_layer, cut1, middle);
  eccdb::RoutingService routing{context};
  const auto original_geometry = routing.via(existing).rectangles;

  ASSERT_NO_THROW(FPI.wrapDatabase());
  requestVia("M1", "M2", {20, 20});
  ASSERT_NO_THROW(FPI.output());
  const auto shapes = placedVias();
  ASSERT_EQ(shapes.size(), 1u);
  const auto generated = shapes.front().geometry.via.design_via;
  ASSERT_TRUE(generated);
  EXPECT_NE(generated, existing);
  EXPECT_EQ(routing.via(generated).generated.via_rule, rule);
  EXPECT_NE(routing.via(generated).name, "V1_10x10");
  EXPECT_EQ(routing.findVia("V1_10x10"), existing);
  EXPECT_EQ(routing.via(existing).rectangles, original_geometry);
  EXPECT_EQ(design.routingStorage().viaCount(), 2u);
}

TEST_F(IfpNativeAdapterTest, ConflictingDesignAndTechViaNamesUseAnIsolatedGeneratedDefinition)
{
  const auto cut = technology.createCutLayer({.name = "V1"}, {.width = 2});
  const auto upper = technology.createRoutingLayer(
      {.name = "M2"}, {.direction = eccdb::TechRoutingDirection::kVertical, .width = 10, .min_width = 10});
  const auto local = createFixedVia("V1_10x10", routing_layer, cut, upper);
  const auto master = technology.viaMasterStorage().createFixedViaMaster(
      eccdb::TechViaMaster{.name = "V1_10x10"},
      eccdb::TechViaMasterShapeInput{.bottom_layer = routing_layer,
                                    .bottom_geometry = {.rects = {{-4, -4, 4, 4}}},
                                    .cut_layer = cut,
                                    .cut_geometry = {.rects = {{-1, -1, 1, 1}}},
                                    .top_layer = upper,
                                    .top_geometry = {.rects = {{-4, -4, 4, 4}}}});
  const auto rule = createViaRule("GEN12", routing_layer, cut, upper);
  const eccdb::RoutingService routing{context};
  const auto original_geometry = routing.via(local).rectangles;

  ASSERT_NO_THROW(FPI.wrapDatabase());
  requestVia("M1", "M2", {20, 20});
  ASSERT_NO_THROW(FPI.output());
  const auto shapes = placedVias();
  ASSERT_EQ(shapes.size(), 1u);
  const auto generated = shapes.front().geometry.via.design_via;
  ASSERT_TRUE(generated);
  EXPECT_NE(generated, local);
  EXPECT_FALSE(shapes.front().geometry.via.tech_via);
  EXPECT_EQ(routing.via(generated).generated.via_rule, rule);
  EXPECT_NE(routing.via(generated).name, "V1_10x10");
  EXPECT_EQ(routing.findVia("V1_10x10"), local);
  EXPECT_EQ(routing.via(local).rectangles, original_geometry);
  EXPECT_EQ(technology.viaMasterStorage().findViaMaster("V1_10x10"), master);
}

TEST_F(IfpNativeAdapterTest, UnresolvableViaFailsWithoutOverwritingExistingDefinition)
{
  const auto cut1 = technology.createCutLayer({.name = "V1"}, {.width = 2});
  const auto middle = technology.createRoutingLayer(
      {.name = "M2"}, {.direction = eccdb::TechRoutingDirection::kVertical, .width = 10, .min_width = 10});
  const auto cut2 = technology.createCutLayer({.name = "V2"}, {.width = 2});
  const auto upper = technology.createRoutingLayer(
      {.name = "M3"}, {.direction = eccdb::TechRoutingDirection::kHorizontal, .width = 10, .min_width = 10});
  const auto existing = createFixedVia("V1_10x10", middle, cut2, upper);
  const eccdb::RoutingService routing{context};
  const auto original_geometry = routing.via(existing).rectangles;
  static_cast<void>(cut1);

  ASSERT_NO_THROW(FPI.wrapDatabase());
  requestVia("M1", "M2", {20, 20});
  EXPECT_THROW(FPI.output(), std::invalid_argument);
  EXPECT_EQ(routing.findVia("V1_10x10"), existing);
  EXPECT_EQ(routing.via(existing).rectangles, original_geometry);
  EXPECT_EQ(design.routingStorage().viaCount(), 1u);
  EXPECT_TRUE(placedVias().empty());
}

TEST_F(IfpNativeAdapterTest, GeneratedViaEnclosuresGrowIndependentlyToMeetArea)
{
  const auto cut = technology.createCutLayer({.name = "V1"}, {.width = 2});
  const auto upper = technology.createRoutingLayer(
      {.name = "M2"}, {.direction = eccdb::TechRoutingDirection::kVertical, .width = 10, .min_width = 10, .area = 160});
  const auto rule = createViaRule("GEN12", routing_layer, cut, upper, true);
  ASSERT_NO_THROW(FPI.wrapDatabase());
  requestVia("M1", "M2", {40, 20}, 14, 14);
  ASSERT_NO_THROW(FPI.output());

  const auto shapes = placedVias();
  ASSERT_EQ(shapes.size(), 1u);
  const auto definition = shapes.front().geometry.via.design_via;
  ASSERT_TRUE(definition);
  const eccdb::RoutingService routing{context};
  const auto& generated = routing.via(definition).generated;
  EXPECT_EQ(generated.via_rule, rule);
  EXPECT_EQ(generated.row_count, 2u);
  EXPECT_EQ(generated.column_count, 2u);
  EXPECT_EQ(generated.cut_spacing_x, 4);
  EXPECT_EQ(generated.cut_spacing_y, 4);
  EXPECT_EQ(generated.bottom_enclosure_x, 2);
  EXPECT_EQ(generated.bottom_enclosure_y, 2);
  EXPECT_EQ(generated.top_enclosure_x, 3);
  EXPECT_EQ(generated.top_enclosure_y, 2);

  std::vector<eccdb::Rect> metal_rectangles;
  std::vector<eccdb::Rect> cut_rectangles;
  const eccdb::PhysicalDesignService physical{context};
  physical.forEachDesignViaGeometry(definition, {.rectangle = [&](const eccdb::PhysicalLayerRect& rect) {
                                      if (rect.layer == eccdb::TechLayerId{cut.entity()}) {
                                        cut_rectangles.push_back(rect.rectangle);
                                      } else {
                                        metal_rectangles.push_back(rect.rectangle);
                                      }
                                    }});
  EXPECT_EQ(cut_rectangles.size(), 4u);
  ASSERT_EQ(metal_rectangles.size(), 2u);
  EXPECT_EQ(metal_rectangles[0], (eccdb::Rect{-6, -6, 6, 6}));
  EXPECT_EQ(metal_rectangles[1], (eccdb::Rect{-7, -6, 7, 6}));
}

TEST_F(IfpNativeAdapterTest, GeneratedViaAreaRespectsGridAndRejectsInfeasiblePads)
{
  technology.globalStorage().setManufacturingGrid(2);
  const auto cut = technology.createCutLayer({.name = "V1"}, {.width = 2});
  const auto upper = technology.createRoutingLayer(
      {.name = "M2"}, {.direction = eccdb::TechRoutingDirection::kVertical, .width = 10, .min_width = 10, .area = 160});
  ASSERT_TRUE(createViaRule("GEN12", routing_layer, cut, upper, true));
  ASSERT_NO_THROW(FPI.wrapDatabase());
  requestVia("M1", "M2", {40, 20}, 17, 15);
  auto& via = FPDM.getDatabase().get_pg_segment_list().back();
  const auto pads = FPI.getPGViaShapes(via);
  ASSERT_EQ(pads.size(), 2u);
  EXPECT_EQ(pads[0].get_width(), 12);
  EXPECT_EQ(pads[1].get_width(), 16);
  EXPECT_EQ(pads[1].get_height(), 12);

  via.set_via_width(15);
  EXPECT_TRUE(FPI.getPGViaShapes(via).empty());
}

TEST_F(IfpNativeAdapterTest, GeneratedViaChoosesSmallerGrowthOnSecondAxis)
{
  const auto cut = technology.createCutLayer({.name = "V1"}, {.width = 2});
  const auto upper = technology.createRoutingLayer(
      {.name = "M2"}, {.direction = eccdb::TechRoutingDirection::kVertical, .width = 10, .min_width = 10, .area = 250});
  ASSERT_TRUE(createViaRule("GEN12", routing_layer, cut, upper, true));
  ASSERT_NO_THROW(FPI.wrapDatabase());
  requestVia("M1", "M2", {40, 20}, 22, 14);
  const auto pads = FPI.getPGViaShapes(FPDM.getDatabase().get_pg_segment_list().back());
  ASSERT_EQ(pads.size(), 2u);
  // The lower metal needs no growth. On M2, growing Y by one DBU per
  // side reaches 252 DBU² while growing X needs two DBU per side.
  EXPECT_EQ(pads[0].get_width(), 18);
  EXPECT_EQ(pads[0].get_height(), 12);
  EXPECT_EQ(pads[1].get_width(), 18);
  EXPECT_EQ(pads[1].get_height(), 14);
}

TEST_F(IfpNativeAdapterTest, GeneratedViaUsesIdbCompatibleName)
{
  const auto cut = technology.createCutLayer({.name = "V1"}, {.width = 2});
  const auto upper = technology.createRoutingLayer(
      {.name = "M2"}, {.direction = eccdb::TechRoutingDirection::kVertical, .width = 10, .min_width = 10});
  const auto rule = createViaRule("GEN12", routing_layer, cut, upper, true);

  ASSERT_NO_THROW(FPI.wrapDatabase());
  requestVia("M1", "M2", {40, 20}, 14, 14);
  ASSERT_NO_THROW(FPI.output());

  const auto shapes = placedVias();
  ASSERT_EQ(shapes.size(), 1u);
  ASSERT_TRUE(shapes.front().geometry.via.design_via);
  const eccdb::RoutingService routing{context};
  const auto definition = shapes.front().geometry.via.design_via;
  EXPECT_EQ(routing.via(definition).name, "V1_14x14");
  EXPECT_EQ(routing.via(definition).generated.via_rule, rule);
  EXPECT_EQ(routing.via(definition).generated.row_count, 2u);
  EXPECT_EQ(routing.via(definition).generated.column_count, 2u);
}

TEST_F(IfpNativeAdapterTest, GeneratedViaNameUsesCutLayerAndRequestedDimensions)
{
  // OpenROAD/iDB uses this convention for generated PG VIAs.  Keep the
  // regression at the adaptor boundary so the native iFP implementation is
  // not coupled to EccDB's internal Via IDs or generated-rule names.
  const auto cut = technology.createCutLayer({.name = "VIA1"}, {.width = 2});
  const auto upper = technology.createRoutingLayer(
      {.name = "M2"}, {.direction = eccdb::TechRoutingDirection::kVertical, .width = 10, .min_width = 10});
  const auto rule = createViaRule("GEN12", routing_layer, cut, upper, true);

  ASSERT_NO_THROW(FPI.wrapDatabase());
  requestVia("M1", "M2", {40, 20}, 1000, 160);
  ASSERT_NO_THROW(FPI.output());

  const auto shapes = placedVias();
  ASSERT_EQ(shapes.size(), 1u);
  ASSERT_TRUE(shapes.front().geometry.via.design_via);
  const eccdb::RoutingService routing{context};
  const auto definition = shapes.front().geometry.via.design_via;
  EXPECT_EQ(routing.via(definition).name, "VIA1_1000x160");
  EXPECT_EQ(routing.via(definition).generated.via_rule, rule);
  EXPECT_EQ(routing.via(definition).generated.row_count, 26u);
  EXPECT_EQ(routing.via(definition).generated.column_count, 166u);
}

TEST_F(IfpNativeAdapterTest, ViaRulesUseNameOrderAndPreferDefault)
{
  const auto cut1 = technology.createCutLayer({.name = "V1"}, {.width = 2});
  const auto m2 = technology.createRoutingLayer(
      {.name = "M2"}, {.direction = eccdb::TechRoutingDirection::kVertical, .width = 10, .min_width = 10});
  const auto cut2 = technology.createCutLayer({.name = "V2"}, {.width = 2});
  const auto m3 = technology.createRoutingLayer(
      {.name = "M3"}, {.direction = eccdb::TechRoutingDirection::kHorizontal, .width = 10, .min_width = 10});
  const auto cut3 = technology.createCutLayer({.name = "V3"}, {.width = 2});
  const auto m4 = technology.createRoutingLayer(
      {.name = "M4"}, {.direction = eccdb::TechRoutingDirection::kVertical, .width = 10, .min_width = 10});

  static_cast<void>(createViaRule("Z1", routing_layer, cut1, m2));
  const auto expected1 = createViaRule("A1", routing_layer, cut1, m2);
  const auto expected2 = createViaRule("A2", m2, cut2, m3);
  static_cast<void>(createViaRule("Z2", m2, cut2, m3));
  static_cast<void>(createViaRule("A3", m3, cut3, m4));
  const auto expected3 = createViaRule("Z3", m3, cut3, m4, true);

  ASSERT_NO_THROW(FPI.wrapDatabase());
  requestVia("M1", "M2", {20, 20});
  requestVia("M2", "M3", {40, 20});
  requestVia("M3", "M4", {60, 20});
  ASSERT_NO_THROW(FPI.output());
  const auto shapes = placedVias();
  ASSERT_EQ(shapes.size(), 3u);
  const eccdb::RoutingService routing{context};
  const std::array expected{expected1, expected2, expected3};
  for (std::size_t index = 0; index < shapes.size(); ++index) {
    ASSERT_TRUE(shapes[index].geometry.via.design_via);
    EXPECT_EQ(routing.via(shapes[index].geometry.via.design_via).generated.via_rule, expected[index]);
  }
}

TEST_F(IfpNativeAdapterTest, ViaRuleFallsBackWhenPreferredRuleCannotFit)
{
  const auto cut = technology.createCutLayer({.name = "V1"}, {.width = 2});
  const auto upper = technology.createRoutingLayer(
      {.name = "M2"}, {.direction = eccdb::TechRoutingDirection::kVertical, .width = 10, .min_width = 10});
  static_cast<void>(createViaRule("PREFERRED_TOO_LARGE", routing_layer, cut, upper, true, 10, 24, 2));
  const auto fallback = createViaRule("SMALL", routing_layer, cut, upper);
  ASSERT_NO_THROW(FPI.wrapDatabase());
  requestVia("M1", "M2", {20, 20}, 10, 10);
  ASSERT_NO_THROW(FPI.output());
  const auto shapes = placedVias();
  ASSERT_EQ(shapes.size(), 1u);
  ASSERT_TRUE(shapes.front().geometry.via.design_via);
  const eccdb::RoutingService routing{context};
  const auto& generated = routing.via(shapes.front().geometry.via.design_via).generated;
  EXPECT_EQ(generated.via_rule, fallback);
  EXPECT_EQ(generated.cut_size_x, 2);
  EXPECT_EQ(generated.cut_size_y, 2);
}

class IfpPolygonClearanceTest : public IfpNativeAdapterTest, public testing::WithParamInterface<bool>
{
};

TEST_P(IfpPolygonClearanceTest, CorePinOrObsConstrainsFollowpinHeight)
{
  const auto cut = technology.createCutLayer({.name = "V1"}, {.width = 2});
  const auto upper = technology.createRoutingLayer(
      {.name = "M2"}, {.direction = eccdb::TechRoutingDirection::kVertical, .width = 10, .min_width = 10});
  ASSERT_TRUE(createViaRule("GEN12", routing_layer, cut, upper));
  static_cast<void>(technology.routingLayerStorage().addSpacingRule(upper, {.min_spacing = 1}));
  const auto cell = library.cellMasterStorage().createCellMaster(
      {.name = "CORE_POLY", .type = eccdb::LibraryCellMasterType::kCore, .site = site, .width = 20, .height = 30});
  const eccdb::Polygon polygon{{{1, 7}, {9, 7}, {9, 11}, {5, 11}, {5, 23}, {1, 23}}};
  const auto layer = eccdb::TechLayerId{upper.entity()};
  if (GetParam()) {
    const auto pin = library.masterTermStorage().createMasterTerm(
        cell, {.name = "D", .direction = eccdb::LibraryMasterTermDirection::kInput, .use = eccdb::LibraryMasterTermUse::kSignal});
    ASSERT_TRUE(library.masterPortStorage().createMasterPort(
        pin, {.layer_clauses = {{.layer = layer, .geometry = {.polygons = {polygon}}}}}));
  } else {
    library.cellMasterStorage().setObs(cell, {.layer_clauses = {{.layer = layer, .geometry = {.polygons = {polygon}}}}});
  }
  ASSERT_NO_THROW(FPI.wrapDatabase());
  requestVia("M1", "M2", {20, 20}, 14, 16);
  auto& rail = FPDM.getDatabase().get_pg_segment_list().back();
  rail.mark_followpin_via();
  const auto preview = FPI.getPGViaShapes(rail);
  ASSERT_EQ(preview.size(), 2u);
  EXPECT_EQ(preview.front().get_height(), 12);
  EXPECT_EQ(preview.back().get_height(), 12);
  ASSERT_NO_THROW(FPI.output());
  EXPECT_TRUE(eccdb::RoutingService{context}.findVia("V1_14x12"));
}

INSTANTIATE_TEST_SUITE_P(Core, IfpPolygonClearanceTest, testing::Bool());

TEST_F(IfpNativeAdapterTest, FollowpinStackRespectsIntermediateCoreObsInPreviewAndOutput)
{
  const auto cut1 = technology.createCutLayer({.name = "V1"}, {.width = 2});
  const auto middle = technology.createRoutingLayer(
      {.name = "M2"}, {.direction = eccdb::TechRoutingDirection::kVertical, .width = 10, .min_width = 10});
  const auto cut2 = technology.createCutLayer({.name = "V2"}, {.width = 2});
  const auto upper = technology.createRoutingLayer(
      {.name = "M3"}, {.direction = eccdb::TechRoutingDirection::kHorizontal, .width = 10, .min_width = 10});
  ASSERT_TRUE(createViaRule("GEN12", routing_layer, cut1, middle));
  ASSERT_TRUE(createViaRule("GEN23", middle, cut2, upper));
  static_cast<void>(technology.routingLayerStorage().addSpacingRule(
      middle, eccdb::TechRoutingSpacingRule{.type = eccdb::TechRoutingSpacingType::kDefault, .min_spacing = 1}));
  const auto cell = library.cellMasterStorage().createCellMaster(
      {.name = "OBS_CELL", .type = eccdb::LibraryCellMasterType::kCore, .site = site, .width = 20, .height = 30});
  library.cellMasterStorage().setObs(
      cell, {.layer_clauses = {{.layer = eccdb::TechLayerId{middle.entity()}, .geometry = {.rects = {{1, 7, 3, 23}}}}}});

  ASSERT_NO_THROW(FPI.wrapDatabase());
  requestVia("M1", "M3", {20, 20}, 14, 16);
  requestVia("M3", "M1", {40, 20}, 14, 16);
  auto& rail = FPDM.getDatabase().get_pg_segment_list().back();
  rail.mark_followpin_via();
  const auto preview = FPI.getPGViaShapes(rail);
  ASSERT_EQ(preview.size(), 4u);
  for (const auto& pad : preview) {
    EXPECT_EQ(pad.get_height(), 12);  // Both cuts must clear the same M2 obstruction.
  }
  auto& layer = technology.routingLayerStorage().routingLayer(middle);
  layer.area = 210;
  const auto fallback = FPI.getPGViaShapes(rail);
  ASSERT_EQ(fallback.size(), 4u);
  for (const auto& pad : fallback) {
    const bool middle_metal = pad.get_layer_name() == "M2";
    EXPECT_EQ(pad.get_height(), middle_metal ? 16 : 12);
    EXPECT_EQ(pad.get_width(), middle_metal ? 14 : 12);
  }
  layer.area = 0;
  ASSERT_NO_THROW(FPI.output());
  const eccdb::RoutingService routing{context};
  EXPECT_TRUE(routing.findVia("V1_14x12"));
  EXPECT_TRUE(routing.findVia("V2_14x12"));
  EXPECT_TRUE(routing.findVia("V1_14x16"));
  EXPECT_TRUE(routing.findVia("V2_14x16"));
}

TEST_F(IfpNativeAdapterTest, StackedViaReusesAndGeneratesInBothDirections)
{
  const auto cut1 = technology.createCutLayer({.name = "V1"}, {.width = 2});
  const auto middle = technology.createRoutingLayer(
      {.name = "M2"}, {.direction = eccdb::TechRoutingDirection::kVertical, .width = 10, .min_width = 10});
  const auto cut2 = technology.createCutLayer({.name = "V2"}, {.width = 2});
  const auto upper = technology.createRoutingLayer(
      {.name = "M3"}, {.direction = eccdb::TechRoutingDirection::kHorizontal, .width = 10, .min_width = 10});
  const auto existing = createFixedVia("V1_10x10", routing_layer, cut1, middle);
  const auto rule = createViaRule("GEN23", middle, cut2, upper);

  ASSERT_NO_THROW(FPI.wrapDatabase());
  requestVia("M1", "M3", {20, 20});
  requestVia("M3", "M1", {40, 20});
  ASSERT_NO_THROW(FPI.output());
  const auto shapes = placedVias();
  ASSERT_EQ(shapes.size(), 4u);
  const eccdb::RoutingService routing{context};
  const auto generated = shapes[1].geometry.via.design_via;
  ASSERT_TRUE(generated);
  EXPECT_EQ(routing.via(generated).generated.via_rule, rule);
  EXPECT_EQ(shapes[0].geometry.via.design_via, existing);
  EXPECT_EQ(shapes[0].entry, routing_layer);
  EXPECT_EQ(shapes[0].geometry.exit_layer, middle);
  EXPECT_EQ(shapes[1].entry, middle);
  EXPECT_EQ(shapes[1].geometry.exit_layer, upper);
  EXPECT_EQ(shapes[2].geometry.via.design_via, generated);
  EXPECT_EQ(shapes[2].entry, upper);
  EXPECT_EQ(shapes[2].geometry.exit_layer, middle);
  EXPECT_EQ(shapes[3].geometry.via.design_via, existing);
  EXPECT_EQ(shapes[3].entry, middle);
  EXPECT_EQ(shapes[3].geometry.exit_layer, routing_layer);
  EXPECT_EQ(design.routingStorage().viaCount(), 2u);
}

TEST_F(IfpNativeAdapterTest, ClassifiesClockSupplyAndPhysicalCellsFromNativeMetadata)
{
  const auto data = library.masterTermStorage().createMasterTerm(master,
      {.name = "CK", .direction = eccdb::LibraryMasterTermDirection::kInput, .use = eccdb::LibraryMasterTermUse::kSignal});
  const auto clock = library.masterTermStorage().createMasterTerm(master,
      {.name = "PHASE", .direction = eccdb::LibraryMasterTermDirection::kOutput, .use = eccdb::LibraryMasterTermUse::kClock});
  eccdb::InstanceService instances{context};
  const auto logical = instances.create({.name = "logic", .master = master});
  ASSERT_TRUE(instances.create({.name = "physical", .master = master, .source = eccdb::DesignInstanceSource::kDist}));
  eccdb::ConnectivityService connectivity{context};
  const auto net = connectivity.createNet({.name = "PHASE_NET"}, false);
  connectivity.connect(design.netlistStorage().findInstanceTerm(logical, clock), net);
  const auto term = connectivity.createBlockTerm(
      {.name = "PHASE_IO", .direction = eccdb::DesignBlockTermDirection::kOutput, .use = eccdb::DesignSignalUse::kClock});
  connectivity.connect(term, net);
  const auto signal = connectivity.createNet({.name = "DATA"}, false);
  connectivity.connect(design.netlistStorage().findInstanceTerm(logical, data), signal);
  FPI.wrapDatabase();
  const auto& db = FPDM.getDatabase();
  EXPECT_FALSE(db.get_cell_master_map().at("CORECELL").get_sequential());
  const auto& logic = db.get_instance_list().at(db.get_instance_name_to_idx_map().at("logic"));
  const auto& physical = db.get_instance_list().at(db.get_instance_name_to_idx_map().at("physical"));
  EXPECT_TRUE(logic.is_utilization_cell());
  EXPECT_TRUE(logic.is_from_netlist());
  EXPECT_FALSE(physical.is_utilization_cell());
  EXPECT_FALSE(physical.is_from_netlist());
  size_t pins = 0;
  for (const auto& candidate : db.get_net_list()) {
    for (const auto& pin : candidate.get_net_pin_list()) {
      EXPECT_EQ(pin.get_is_clock(), candidate.get_name() == "PHASE_NET");
      EXPECT_EQ(pin.get_is_pdn(), candidate.get_name() == "VDD");
      ++pins;
    }
  }
  EXPECT_EQ(pins, 5u);
}

TEST_F(IfpNativeAdapterTest, OrdersDigitalSuppliesAndRejectsForbiddenPadSeams)
{
  auto& config = FPDM.getConfig();
  config.io_placer_mode = ifp::IOPlacerMode::kIOCell;
  config.io_cell_mode = ifp::PlacementMode::kAuto;
  config.io_cell_power_spacing_micron = 100.0;
  config.io_cell_definition_file = testing::TempDir() + "eccdb_ifp_digital_supplies.json";
  const auto place = [&](const std::string& right) {
    auto& db = FPDM.getDatabase();
    db = ifp::Database{};
    db.set_micron_dbu(1000);
    db.set_manufacture_grid(5);
    db.get_die().set_rect(0, 0, 120000, 120000);
    for (const auto* name : {"VDD", "VSS", "VDDD", "VSSD"}) db.get_net_list().emplace_back().set_name(name);
    for (const auto* name : {"CORNER", "FILL", "PAD_VDD", "PAD_VSS", "PAD_VDDD", "PAD_VSSD"}) {
      auto& cell = db.get_cell_master_map()[name];
      cell.set_name(name);
      cell.set_width(std::string_view{name} == "CORNER" ? 20000 : 10000);
      cell.set_height(20000);
    }
    std::ofstream(config.io_cell_definition_file) << R"({
      "corner": {"master":"CORNER"},
      "power_members": [
        {"master":"PAD_VDD","pin":"VDD","net_pattern":"VDD"},
        {"master":"PAD_VSS","pin":"VSS","net_pattern":"VSS"},
        {"master":"PAD_VDDD","pin":"VDDD","net_pattern":"VDDD"},
        {"master":"PAD_VSSD","pin":"VSSD","net_pattern":"VSSD"}],
      "filler_masters": [{"master":"FILL","width_micron":10.0}],
      "forbidden_adjacencies": [{"left":"PAD_VSS","right":")" << right << R"("}]
    })";
    return ifp::IOCellPlacer(config).place();
  };
  const bool enable_exceptions = std::getenv("ECC_LOGGER_THROW_ON_ERROR") == nullptr;
  if (enable_exceptions) setenv("ECC_LOGGER_THROW_ON_ERROR", "1", 1);
  EXPECT_NO_THROW(EXPECT_TRUE(place("PAD_VDDD")));
  std::vector<std::pair<int32_t, std::string>> bottom;
  for (const auto& cell : FPDM.getDatabase().get_instance_list()) {
    if (cell.get_master_name().starts_with("PAD_") && cell.get_bounding_rect().get_ll_y() == 0) {
      bottom.emplace_back(cell.get_bounding_rect().get_ll_x(), cell.get_master_name());
    }
  }
  std::ranges::sort(bottom);
  EXPECT_EQ(bottom, (std::vector<std::pair<int32_t, std::string>>{
      {20000, "PAD_VDD"}, {30000, "PAD_VSS"}, {40000, "PAD_VSSD"}, {50000, "PAD_VDDD"}}));
  try {
    place("PAD_VSSD");
    ADD_FAILURE() << "Forbidden adjacency accepted";
  } catch (const std::runtime_error& error) {
    EXPECT_NE(std::string(error.what()).find("Forbidden IO cell adjacency"), std::string::npos);
  }
  EXPECT_THROW(place("MISSING_PAD"), std::runtime_error);
  if (enable_exceptions) unsetenv("ECC_LOGGER_THROW_ON_ERROR");
  std::filesystem::remove(config.io_cell_definition_file);
}

TEST_F(IfpNativeAdapterTest, SameNetAndAdjacentCutsRefitCachedArrays)
{
  technology.globalStorage().setManufacturingGrid(5);
  const auto cut = technology.createCutLayer({.name = "V1"}, {.width = 90});
  const auto top = technology.createRoutingLayer({.name = "M2"}, {});
  ASSERT_TRUE(createViaRule("GEN12", routing_layer, cut, top, true, 45, 200, 35));
  auto& storage = technology.cutLayerStorage();
  ASSERT_TRUE(storage.addSpacingRule(cut, {.spacing = 130}));
  ASSERT_TRUE(storage.addSpacingRule(cut, {.flags = eccdb::TechCutSpacingRuleFlag::kSameNet, .spacing = 110}));
  FPI.wrapDatabase();
  EXPECT_EQ(FPI.getCutLayerSpacing("V1"), 130);
  EXPECT_EQ(FPI.getCutLayerSpacing("V1", true), 110);
  EXPECT_EQ(FPI.getPGViaCutLayerNames("M1", "M2"), (std::vector<std::string>{"V1"}));
  requestVia("M1", "M2", {0, 0}, 1000, 1000);
  auto& via = FPDM.getDatabase().get_pg_segment_list().back();
  EXPECT_EQ(FPI.getPGViaCutCount(via), 25u);
  ASSERT_TRUE(storage.addSpacingRule(cut, {.flags = eccdb::TechCutSpacingRuleFlag::kHasAdjacentCuts, .spacing = 130,
                                          .adjacent_cut_count = 3, .adjacent_cut_within = 140}));
  for (const auto [height, count, pitch] : {std::array{1000, 16, 220}, std::array{400, 8, 220}, std::array{160, 5, 200}}) {
    via.set_via_height(height);
    const auto cuts = FPI.getPGViaCutShapes(via);
    ASSERT_EQ(cuts.size(), static_cast<size_t>(count));
    EXPECT_EQ(FPI.getPGViaCutCount(via), cuts.size());
    EXPECT_EQ(cuts[1].get_ll_x() - cuts[0].get_ll_x(), pitch);
  }
  via.set_via_height(1000);
  FPI.output();
  const auto placed = placedVias();
  ASSERT_EQ(placed.size(), 1u);
  const auto& generated = design.routingStorage().via(placed.front().geometry.via.design_via).generated;
  EXPECT_EQ(generated.row_count, 4u);
  EXPECT_EQ(generated.column_count, 4u);
  EXPECT_EQ(generated.cut_spacing_x, 130);
}

TEST_F(IfpNativeAdapterTest, GridParityAndPrlWindowYieldToExplicitSameNet)
{
  technology.globalStorage().setManufacturingGrid(5);
  const auto cut = technology.createCutLayer({.name = "V1"}, {.width = 90});
  const auto top = technology.createRoutingLayer({.name = "M2"}, {});
  ASSERT_TRUE(createViaRule("GEN12", routing_layer, cut, top, true, 45, 203, 35));
  auto& storage = technology.cutLayerStorage();
  ASSERT_TRUE(storage.addLef58SpacingTableRule(cut, {
      .flags = eccdb::TechCutLef58SpacingTableRuleFlag::kHasPrl, .prl = 50,
      .cutclass1_names = {"A"}, .cutclass2_names = {"A"},
      .cells = {{.cut_spacing1 = 100, .cut_spacing2 = 170, .has_cut_spacing1 = true, .has_cut_spacing2 = true}}}));
  FPI.wrapDatabase();
  const auto rule = FPI.getCutLayerSpacingRule("V1");
  EXPECT_EQ(rule.diff_net, 100);
  EXPECT_EQ(rule.prl, 50);
  EXPECT_EQ(rule.prl_spacing, 170);
  requestVia("M1", "M2", {0, 0}, 400, 400);
  auto& via = FPDM.getDatabase().get_pg_segment_list().back();
  EXPECT_EQ(FPI.getPGViaCutCount(via), 1u);
  ASSERT_TRUE(storage.addSpacingRule(cut, {.flags = eccdb::TechCutSpacingRuleFlag::kSameNet, .spacing = 0}));
  EXPECT_FALSE(FPI.getCutLayerSpacingRule("V1").sameNetUsesPrl());
  const auto cuts = FPI.getPGViaCutShapes(via);
  ASSERT_EQ(cuts.size(), 4u);
  EXPECT_EQ(cuts[1].get_ll_x() - cuts[0].get_ll_x(), 210);
  for (const auto& box : cuts) {
    EXPECT_EQ(box.get_ll_x() % 5, 0);
    EXPECT_EQ(box.get_ll_y() % 5, 0);
  }
  via.set_via_width(365);
  via.set_via_height(365);
  EXPECT_EQ(FPI.getPGViaCutCount(via), 1u);
}

TEST_F(IfpNativeAdapterTest, RejectsFixedCutsInsideSameNetClearance)
{
  const auto cut = technology.createCutLayer({.name = "V1"}, {.width = 2});
  const auto top = technology.createRoutingLayer({.name = "M2"}, {});
  ASSERT_TRUE(createViaRule("GEN12", routing_layer, cut, top));
  ASSERT_TRUE(technology.cutLayerStorage().addSpacingRule(cut, {.flags = eccdb::TechCutSpacingRuleFlag::kSameNet, .spacing = 4}));
  // These cuts fit the expected pads, but have a gap of only two DBU.
  const auto fixed = eccdb::RoutingService{context}.createVia({
      .name = "V1_12x12",
      .rectangles = {{.layer = eccdb::TechLayerId{routing_layer.entity()}, .rectangle = {-6, -6, 6, 6}},
                     {.layer = eccdb::TechLayerId{cut.entity()}, .rectangle = {-3, -1, -1, 1}},
                     {.layer = eccdb::TechLayerId{cut.entity()}, .rectangle = {1, -1, 3, 1}},
                     {.layer = eccdb::TechLayerId{top.entity()}, .rectangle = {-6, -6, 6, 6}}}});
  FPI.wrapDatabase();
  requestVia("M1", "M2", {40, 50}, 12, 12);
  auto& via = FPDM.getDatabase().get_pg_segment_list().back();
  EXPECT_EQ(FPI.getPGViaCutCount(via), 4u);
  FPI.output();
  const auto placed = placedVias();
  ASSERT_EQ(placed.size(), 1u);
  EXPECT_NE(placed.front().geometry.via.design_via, fixed);
}

TEST_F(IfpNativeAdapterTest, PatternPreviewMatchesPublishedCutOccupancy)
{
  const auto cut = technology.createCutLayer({.name = "V1"}, {.width = 2});
  const auto top = technology.createRoutingLayer({.name = "M2"}, {});
  ASSERT_TRUE(createViaRule("GEN12", routing_layer, cut, top));
  FPI.wrapDatabase();
  requestVia("M1", "M2", {40, 50}, 30, 30);
  auto& via = FPDM.getDatabase().get_pg_segment_list().back();
  EXPECT_EQ(FPI.getPGViaCutCount(via), 25u);
  ASSERT_TRUE(technology.cutLayerStorage().setArraySpacingRule(cut, {.cut_spacing = 4, .items = {{.array_cut_count = 3, .spacing = 10}}}));
  EXPECT_EQ(FPI.getPGViaCutCount(via), 16u);
  const auto cuts = FPI.getPGViaCutShapes(via);
  ASSERT_EQ(cuts.size(), 16u);
  for (const auto& box : cuts) {
    EXPECT_NE(box.get_ll_x(), 39);
    EXPECT_NE(box.get_ll_y(), 49);
  }
  FPI.output();
  const auto placed = placedVias();
  ASSERT_EQ(placed.size(), 1u);
  const auto& generated = design.routingStorage().via(placed.front().geometry.via.design_via).generated;
  EXPECT_NE(generated.flags & eccdb::DesignGeneratedViaFlag::kHasCutPattern, 0u);
  EXPECT_EQ(generated.cut_pattern, "2_D8_1_R20_2_D8");
  const auto obstacles = FPI.getDesignCutObstacles({});
  ASSERT_EQ(obstacles.size(), cuts.size());
  EXPECT_TRUE(FPI.getDesignCutObstacles({"VDD"}).empty());
  for (const auto& box : cuts) {
    EXPECT_TRUE(std::ranges::any_of(obstacles, [&](const auto& obs) {
      return obs.net_name == "VDD" && obs.layer_name == "V1" && obs.rect.get_ll_x() == box.get_ll_x() && obs.rect.get_ll_y() == box.get_ll_y();
    }));
  }
}

TEST_F(IfpNativeAdapterTest, CutPortsRotateViaCentersAndClipComponentBlockages)
{
  const auto cut = technology.createCutLayer({.name = "V1"}, {.width = 2});
  const auto top = technology.createRoutingLayer({.name = "M2"}, {});
  const eccdb::TechLayerId layer{cut.entity()};
  const auto via = technology.viaMasterStorage().createFixedViaMaster(
      {.name = "PIN12"}, {.bottom_layer = routing_layer, .bottom_geometry = {.rects = {{-3, -3, 3, 3}}},
                          .cut_layer = cut, .cut_geometry = {.rects = {{-2, -1, 2, 1}}},
                          .top_layer = top, .top_geometry = {.rects = {{-3, -3, 3, 3}}}});
  ASSERT_TRUE(library.masterPortStorage().createMasterPort(vdd_term,
      {.layer_clauses = {{.layer = layer, .geometry = {.rects = {{2, 2, 6, 4}}}}}, .vias = {{.via = via, .origin = {8, 3}}}}));
  library.cellMasterStorage().setObs(master, {.layer_clauses = {{.layer = layer, .flags = eccdb::LibraryObsLayerFlag::kHasSpacing,
                                                                .spacing = 7, .geometry = {.rects = {{1, 1, 9, 9}}}}}});
  ASSERT_TRUE(design.constraintStorage().createBlockage({
      .kind = eccdb::DesignBlockageKind::kRouting,
      .flags = eccdb::DesignBlockageFlag::kHasLayer | eccdb::DesignBlockageFlag::kHasSpacing | eccdb::DesignBlockageFlag::kHasComponent,
      .layer = layer, .component = instance, .spacing = 8, .geometry = {.rects = {{10, 12, 20, 14}}}}));
  FPI.wrapDatabase();
  const auto& db = FPDM.getDatabase();
  const auto& cell = db.get_cell_master_map().at("CORECELL");
  ASSERT_EQ(cell.get_cut_obstruction_shapes().size(), 1u);
  EXPECT_EQ(cell.get_cut_obstruction_shapes().front().get_obs_spacing(), 7);
  EXPECT_TRUE(cell.get_obs_only_shapes().empty());
  auto rotated = db.get_instance_list().front();
  rotated.set_orient(ifp::PlacementOrientation::kW);
  const auto shapes = FPI.getPlacedPinCutShapes(rotated, cell);
  ASSERT_EQ(shapes.size(), 2u);
  EXPECT_EQ(shapes[0].get_ll_x(), 16);
  EXPECT_EQ(shapes[0].get_ll_y(), 12);
  EXPECT_EQ(shapes[0].get_width(), 2);
  EXPECT_EQ(shapes[1].get_ll_x(), 15);
  EXPECT_EQ(shapes[1].get_ll_y(), 17);
  EXPECT_EQ(shapes[1].get_width(), 4);
  const auto obstacles = FPI.getDesignCutObstacles({});
  ASSERT_EQ(obstacles.size(), 2u);
  for (const auto& obs : obstacles) {
    EXPECT_EQ(obs.obs_spacing, 8);
    EXPECT_TRUE(obs.rect.get_ur_x() == 12 || obs.rect.get_ll_x() == 16);
  }
  ASSERT_EQ(db.get_track_list().size(), 1u);
  EXPECT_EQ(db.get_track_list().front().get_x_pitch(), -1);
  EXPECT_EQ(db.get_track_list().front().get_y_pitch(), 20);
}

TEST_F(IfpNativeAdapterTest, ViaPitchRequiresCutLayerAndGenerateRule)
{
  static_cast<void>(technology.createCutLayer({.name = "NO_RULE"}, {.width = 2}));
  FPI.wrapDatabase();
  EXPECT_EQ(FPI.getPGViaCutPitch("NO_RULE"), std::make_pair(0, 0));
  EXPECT_EQ(FPI.getPGViaCutPitch("M1"), std::make_pair(0, 0));
  EXPECT_EQ(FPI.getPGViaCutPitch("MISSING"), std::make_pair(0, 0));
}

TEST_F(IfpNativeAdapterTest, GeneratedViaSpacingUsesCenterPitch)
{
  const auto cut = technology.createCutLayer({.name = "V1"}, {.width = 2});
  const auto upper = technology.createRoutingLayer(
      {.name = "M2"}, {.direction = eccdb::TechRoutingDirection::kVertical, .width = 10, .min_width = 10});
  static_cast<void>(technology.viaRuleGenerateStorage().createViaRuleGenerate(
      {.name = "VIA12", .flags = eccdb::TechViaRuleGenerateFlag::kDefault},
      {.layer = routing_layer, .enclosure_overhang1 = 2, .enclosure_overhang2 = 2},
      {.layer = cut,
       .flags = eccdb::TechViaRuleGenerateCutLayerFlag::kHasRect | eccdb::TechViaRuleGenerateCutLayerFlag::kHasSpacing,
       .cut_rect = {-1, -1, 1, 1}, .spacing_x = 6, .spacing_y = 6},
      {.layer = upper, .enclosure_overhang1 = 2, .enclosure_overhang2 = 2}));
  ASSERT_NO_THROW(FPI.wrapDatabase());
  ifp::PGSegment via;
  via.set_net_name("VDD");
  via.set_type(ifp::PGSegmentType::kVia);
  via.set_bottom_layer_name("M1");
  via.set_top_layer_name("M2");
  EXPECT_EQ(FPI.getPGViaCutPitch("V1"), std::make_pair(6, 6));
  via.set_via_width(12);
  via.set_via_height(12);
  via.set_start_coord(40, 10);
  via.set_generated(true);
  FPDM.getDatabase().get_pg_segment_list().push_back(std::move(via));
  ASSERT_NO_THROW(FPI.output());
  unsigned found = 0;
  for (const auto wire : design.routingStorage().wires(vdd)) {
    design.routingStorage().forEachShape(wire, [&](auto, const auto& shape, const auto*) {
      if (const auto* geometry = std::get_if<eccdb::DesignRouteVia>(&shape.geometry)) {
        const auto& generated = design.routingStorage().via(geometry->via.design_via).generated;
        EXPECT_EQ(generated.column_count, 2u);
        EXPECT_EQ(generated.row_count, 2u);
        EXPECT_EQ(generated.cut_spacing_x, 4);
        EXPECT_EQ(generated.cut_spacing_y, 4);
        ++found;
      }
    });
  }
  EXPECT_EQ(found, 1u);
}

TEST_F(IfpNativeAdapterTest, GeneratedViaCachePreservesDifferentEnclosureOrientations)
{
  const auto cut = technology.createCutLayer({.name = "V1"}, {.width = 2});
  const auto upper = technology.createRoutingLayer(
      {.name = "M2"}, {.direction = eccdb::TechRoutingDirection::kVertical, .width = 10, .min_width = 10});
  static_cast<void>(technology.viaRuleGenerateStorage().createViaRuleGenerate(
      {.name = "VIA12", .flags = eccdb::TechViaRuleGenerateFlag::kDefault},
      {.layer = routing_layer, .enclosure_overhang1 = 1, .enclosure_overhang2 = 4},
      {.layer = cut,
       .flags = eccdb::TechViaRuleGenerateCutLayerFlag::kHasRect | eccdb::TechViaRuleGenerateCutLayerFlag::kHasSpacing,
       .cut_rect = {-1, -1, 1, 1}, .spacing_x = 6, .spacing_y = 6},
      {.layer = upper, .enclosure_overhang1 = 1, .enclosure_overhang2 = 4}));
  ASSERT_NO_THROW(FPI.wrapDatabase());
  for (const bool vertical : {true, false}) {
    ifp::PGSegment via;
    via.set_net_name("VDD");
    via.set_type(ifp::PGSegmentType::kVia);
    via.set_bottom_layer_name("M1");
    via.set_top_layer_name("M2");
    via.set_via_width(vertical ? 4 : 10);
    via.set_via_height(vertical ? 10 : 4);
    via.set_start_coord(vertical ? 40 : 60, 10);
    via.set_generated(true);
    FPDM.getDatabase().get_pg_segment_list().push_back(std::move(via));
  }
  ASSERT_NO_THROW(FPI.output());
  EXPECT_EQ(design.routingStorage().viaCount(), 2u);
  unsigned found = 0;
  for (const auto wire : design.routingStorage().wires(vdd)) {
    design.routingStorage().forEachShape(wire, [&](auto, const auto& shape, const auto*) {
      if (const auto* geometry = std::get_if<eccdb::DesignRouteVia>(&shape.geometry)) {
        const auto& generated = design.routingStorage().via(geometry->via.design_via).generated;
        const bool vertical = geometry->origin.position.x == 40;
        EXPECT_EQ(generated.bottom_enclosure_x, vertical ? 1 : 4);
        EXPECT_EQ(generated.bottom_enclosure_y, vertical ? 4 : 1);
        EXPECT_EQ(generated.top_enclosure_x, vertical ? 1 : 4);
        EXPECT_EQ(generated.top_enclosure_y, vertical ? 4 : 1);
        ++found;
      }
    });
  }
  EXPECT_EQ(found, 2u);
}

TEST_F(IfpNativeAdapterTest, ReusesPriorDistributionPhysicalCellOnRerun)
{
  eccdb::InstanceService instances{context};
  const auto prior = instances.create({.name = "BNDRY_CAP_1",
                                       .master = master,
                                       .origin = {10, 10},
                                       .orientation = eccdb::DesignOrientation::kN,
                                       .placement_status = eccdb::DesignPlacementStatus::kFixed,
                                       .source = eccdb::DesignInstanceSource::kDist});
  ASSERT_NO_THROW(FPI.wrapDatabase());
  auto& database = FPDM.getDatabase();

  ifp::Instance generated;
  generated.set_name("BNDRY_CAP_1");
  generated.set_master_name("CORECELL");
  generated.set_coord(60, 10);
  generated.set_orient(ifp::PlacementOrientation::kN);
  generated.set_fixed(true);
  generated.set_placed(true);
  generated.set_new_instance(true);
  database.get_instance_list().push_back(std::move(generated));

  ASSERT_NO_THROW(FPI.output());
  EXPECT_EQ(design.netlistStorage().instances().size(), 2u);
  const auto& native_instance = design.netlistStorage().instance(prior);
  EXPECT_EQ(native_instance.origin.x, 60);
  EXPECT_EQ(native_instance.origin.y, 10);
  EXPECT_EQ(native_instance.source, eccdb::DesignInstanceSource::kDist);
}

TEST_F(IfpNativeAdapterTest, SwapsCompatiblePriorDistributionMasterOnRerun)
{
  const auto alternate_master = library.cellMasterStorage().createCellMaster(
      {.name = "ALTCORECELL", .type = eccdb::LibraryCellMasterType::kCore, .site = site, .width = 20, .height = 10});
  static_cast<void>(library.masterTermStorage().createMasterTerm(
      alternate_master,
      {.name = "VDD", .direction = eccdb::LibraryMasterTermDirection::kInOut, .use = eccdb::LibraryMasterTermUse::kPower}));
  eccdb::InstanceService instances{context};
  const auto prior = instances.create({.name = "BNDRY_CAP_1",
                                       .master = master,
                                       .origin = {10, 10},
                                       .orientation = eccdb::DesignOrientation::kN,
                                       .placement_status = eccdb::DesignPlacementStatus::kFixed,
                                       .source = eccdb::DesignInstanceSource::kDist});
  ASSERT_NO_THROW(FPI.wrapDatabase());
  auto& database = FPDM.getDatabase();

  ifp::Instance generated;
  generated.set_name("BNDRY_CAP_1");
  generated.set_master_name("ALTCORECELL");
  generated.set_coord(70, 10);
  generated.set_orient(ifp::PlacementOrientation::kN);
  generated.set_fixed(true);
  generated.set_placed(true);
  generated.set_new_instance(true);
  database.get_instance_list().push_back(std::move(generated));

  ASSERT_NO_THROW(FPI.output());
  const auto& native_instance = design.netlistStorage().instance(prior);
  EXPECT_EQ(native_instance.master, alternate_master);
  EXPECT_EQ(native_instance.origin.x, 70);
}

TEST_F(IfpNativeAdapterTest, ReusedIoFillerChangesWidthAndRetainsItsSupplyPin)
{
  const auto filler = [&](const char* name, uint32_t width) {
    const auto cell = library.cellMasterStorage().createCellMaster(
        {.name = name, .type = eccdb::LibraryCellMasterType::kPadSpacer, .width = width, .height = 10});
    static_cast<void>(library.masterTermStorage().createMasterTerm(
        cell, {.name = "P", .direction = eccdb::LibraryMasterTermDirection::kInOut, .use = eccdb::LibraryMasterTermUse::kPower}));
    return cell;
  };
  const auto small = filler("NARROW", 1);
  const auto large = filler("WIDE", 10);
  auto& netlist = design.netlistStorage();
  const auto id = netlist.createInstance({.name = "IO_FILL_top_1", .master = small, .origin = {10, 10},
                                          .placement_status = eccdb::DesignPlacementStatus::kFixed,
                                          .source = eccdb::DesignInstanceSource::kDist});
  const auto term = netlist.findInstanceTerm(id, "P");
  const auto supply = netlist.createSpecialNet({.name = "AUX", .use = eccdb::DesignSignalUse::kPower});
  netlist.connect(term, supply);
  FPI.wrapDatabase();
  auto& database = FPDM.getDatabase();
  auto& reused = database.get_instance_list().at(database.get_instance_name_to_idx_map().at("IO_FILL_top_1"));
  ASSERT_FALSE(reused.is_new_instance());
  reused.set_master_name("WIDE");
  reused.set_coord(60, 10);
  reused.set_placement_updated(true);
  ASSERT_NO_THROW(FPI.output());
  EXPECT_EQ(netlist.instance(id).master, large);
  EXPECT_EQ(netlist.instance(id).origin.x, 60);
  EXPECT_EQ(netlist.findInstanceTerm(id, "P"), term);
  EXPECT_EQ(netlist.specialNetForInstanceTerm(term), supply);
}

class IfpIoRingTest : public IfpNativeAdapterTest
{
 protected:
  eccdb::DesignInstanceId addCell(const std::string& name, eccdb::DesignInstanceSource source = eccdb::DesignInstanceSource::kDist)
  {
    return design.netlistStorage().createInstance({.name = name, .master = master, .origin = {10, 10},
                                                    .placement_status = eccdb::DesignPlacementStatus::kFixed, .source = source});
  }

  ifp::Instance& cell(const std::string& name)
  {
    auto& db = FPDM.getDatabase();
    return db.get_instance_list().at(db.get_instance_name_to_idx_map().at(name));
  }

  void applyPowerRenames()
  {
    auto& db = FPDM.getDatabase();
    auto& indices = db.get_instance_name_to_idx_map();
    const auto& renames = db.get_instance_rename_map();
    indices.clear();
    int32_t index = 0;
    for (auto& instance : db.get_instance_list()) {
      if (const auto it = renames.find(instance.get_name()); it != renames.end()) {
        instance.set_name(it->second);
      }
      indices.emplace(instance.get_name(), index++);
    }
  }

  void expectPowerBindingFailure(const std::string& pin, const std::string& net)
  {
    auto& pad = cell("IO_POWER_0");
    pad.set_io_cell_pin_name(pin);
    pad.set_io_cell_net_name(net);
    try {
      FPI.output();
      FAIL() << "Expected conflicting or missing IO power terminal to be rejected";
    } catch (const std::invalid_argument& error) {
      EXPECT_EQ(std::string{error.what()}, "iFP native adapter cannot bind IO power terminal IO_POWER_0/" + pin + " to " + net);
    }
  }
};

TEST_F(IfpIoRingTest, FixedMpwPadsKeepTheirAssignedSlotsAndSupplyDomains)
{
  const auto pad = library.cellMasterStorage().createCellMaster(
      {.name = "MPW_PAD", .type = eccdb::LibraryCellMasterType::kPadInOut, .width = 10, .height = 20});
  auto& terms = library.masterTermStorage();
  const auto power = terms.createMasterTerm(
      pad, {.name = "VDD", .direction = eccdb::LibraryMasterTermDirection::kInOut, .use = eccdb::LibraryMasterTermUse::kPower});
  const auto ground = terms.createMasterTerm(
      pad, {.name = "VSS", .direction = eccdb::LibraryMasterTermDirection::kInOut, .use = eccdb::LibraryMasterTermUse::kGround});
  eccdb::ConnectivityService connectivity{context};
  const auto vdd_io = connectivity.createNet({.name = "VDDIO", .use = eccdb::DesignSignalUse::kPower}, true);
  const auto vss = connectivity.createNet({.name = "VSS", .use = eccdb::DesignSignalUse::kGround}, true);
  const auto vss_io = connectivity.createNet({.name = "VSSIO", .use = eccdb::DesignSignalUse::kGround}, true);
  struct Slot
  {
    const char* name;
    eccdb::Point origin;
    eccdb::DesignOrientation orientation;
    eccdb::DesignNetId supply, reference;
    eccdb::DesignInstanceId id;
  };
  // Neither insertion order nor lexical order follows the MPW pinout.
  std::array slots{Slot{"PAD_TX", {73, 80}, eccdb::DesignOrientation::kS, vdd_io, vss_io, {}},
                   Slot{"PAD_CLK", {0, 47}, eccdb::DesignOrientation::kE, vdd, vss, {}},
                   Slot{"PAD_RX", {23, 80}, eccdb::DesignOrientation::kFS, vdd_io, vss_io, {}}};
  const auto& netlist = design.netlistStorage();
  eccdb::InstanceService instances{context};
  for (auto& slot : slots) {
    slot.id = instances.create({.name = slot.name,
                                .master = pad,
                                .origin = slot.origin,
                                .orientation = slot.orientation,
                                .placement_status = eccdb::DesignPlacementStatus::kFixed,
                                .source = eccdb::DesignInstanceSource::kNetlist});
    connectivity.connect(netlist.findInstanceTerm(slot.id, power), slot.supply);
    connectivity.connect(netlist.findInstanceTerm(slot.id, ground), slot.reference);
  }

  FPDM.getConfig().io_placer_mode = ifp::IOPlacerMode::kIOCell;
  FPI.wrapDatabase();
  for (const auto& slot : slots) {
    auto& wrapped = cell(slot.name);
    ASSERT_TRUE(wrapped.get_fixed());
    wrapped.set_placement_updated(true);  // Exercise the writeback path even at unchanged coordinates.
  }
  ASSERT_NO_THROW(FPI.output());
  for (const auto& slot : slots) {
    SCOPED_TRACE(slot.name);
    ASSERT_EQ(netlist.findInstance(slot.name), slot.id);
    const auto& stored = netlist.instance(slot.id);
    EXPECT_EQ(stored.name, slot.name);
    EXPECT_EQ(stored.master, pad);
    EXPECT_EQ(stored.origin, slot.origin);
    EXPECT_EQ(stored.orientation, slot.orientation);
    EXPECT_EQ(stored.placement_status, eccdb::DesignPlacementStatus::kFixed);
    EXPECT_EQ(netlist.instanceTerm(netlist.findInstanceTerm(slot.id, power)).special_net, slot.supply);
    EXPECT_EQ(netlist.instanceTerm(netlist.findInstanceTerm(slot.id, ground)).special_net, slot.reference);
  }
}

TEST_F(IfpIoRingTest, ReusesGeneratedRingCellsAndReplacesDifferentTerminalSetsInPlace)
{
  const auto wide = library.cellMasterStorage().createCellMaster(
      {.name = "WIDE", .type = eccdb::LibraryCellMasterType::kPadSpacer, .width = 40, .height = 10});
  for (const auto* pin : {"VDD", "AUX"}) {
    static_cast<void>(library.masterTermStorage().createMasterTerm(
        wide, {.name = pin, .direction = eccdb::LibraryMasterTermDirection::kInOut, .use = eccdb::LibraryMasterTermUse::kPower}));
  }
  auto& netlist = design.netlistStorage();
  const auto filler = addCell("IO_FILL_left_12");
  const auto corner = addCell("IO_CORNER_BL");
  const auto power = addCell("IO_POWER_vdd_left_0");
  const auto placed = addCell("IO_FILL_left_13");
  const auto supply = netlist.createNet({.name = "SUPPLY", .use = eccdb::DesignSignalUse::kPower});
  netlist.connect(netlist.findInstanceTerm(filler, "VDD"), supply);
  FPI.wrapDatabase();
  for (const auto* name : {"IO_FILL_left_12", "IO_CORNER_BL", "IO_POWER_vdd_left_0", "IO_FILL_left_13"}) {
    auto& reused = cell(name);
    ASSERT_FALSE(reused.is_from_netlist());
    reused.set_new_instance(true);
    reused.set_coord(60, 20);
    reused.set_orient(ifp::PlacementOrientation::kE);
  }
  cell("IO_FILL_left_12").set_master_name("WIDE");
  cell("IO_FILL_left_13").set_master_name("WIDE");
  cell("IO_FILL_left_13").set_new_instance(false);
  cell("IO_FILL_left_13").set_placement_updated(true);
  cell("IO_POWER_vdd_left_0").set_io_cell_net_name("VDD");
  cell("IO_POWER_vdd_left_0").set_io_cell_pin_name("VDD");

  ASSERT_NO_THROW(FPI.output());
  EXPECT_EQ(netlist.instances().size(), 5u);
  const auto check = [&](auto id, const char* name, auto expected_master) {
    EXPECT_EQ(netlist.findInstance(name), id);
    const auto& stored = netlist.instance(id);
    EXPECT_EQ(stored.name, name);
    EXPECT_EQ(stored.master, expected_master);
    EXPECT_EQ(stored.origin.x, 60);
    EXPECT_EQ(stored.origin.y, 20);
    EXPECT_EQ(stored.orientation, eccdb::DesignOrientation::kE);
    EXPECT_EQ(stored.placement_status, eccdb::DesignPlacementStatus::kFixed);
    EXPECT_FALSE(cell(name).is_new_instance());
    EXPECT_FALSE(cell(name).is_placement_updated());
  };
  check(filler, "IO_FILL_left_12", wide);
  check(corner, "IO_CORNER_BL", master);
  check(power, "IO_POWER_vdd_left_0", master);
  check(placed, "IO_FILL_left_13", wide);
  EXPECT_TRUE(netlist.findInstanceTerm(filler, "AUX"));
  EXPECT_EQ(netlist.instanceTerm(netlist.findInstanceTerm(filler, "VDD")).net, supply);
  EXPECT_EQ(netlist.specialNetForInstanceTerm(netlist.findInstanceTerm(power, "VDD")), vdd);
}

TEST_F(IfpIoRingTest, BindsPowerAfterPgCreationAndFallsBackToRegularNets)
{
  auto& netlist = design.netlistStorage();
  const auto pad = addCell("IO_POWER_0");
  const auto other = addCell("IO_POWER_1");
  const auto pending = addCell("IO_POWER_2");
  const auto regular = netlist.createNet({.name = "REGULAR"});
  ASSERT_TRUE(netlist.createNet({.name = "SPECIAL"}));
  FPI.wrapDatabase();
  auto& pg = FPDM.getDatabase().get_pg_net_list().emplace_back();
  pg.set_name("SPECIAL");
  pg.set_type(ifp::PGNetType::kPower);
  for (const auto* name : {"IO_POWER_0", "IO_POWER_1", "IO_POWER_2"}) {
    cell(name).set_new_instance(true);
    cell(name).set_io_cell_pin_name("VDD");
  }
  cell("IO_POWER_0").set_io_cell_net_name("SPECIAL");
  cell("IO_POWER_1").set_io_cell_net_name("REGULAR");
  cell("IO_POWER_2").set_io_cell_net_name("PENDING");
  ASSERT_NO_THROW(FPI.output());
  const auto special = netlist.findSpecialNet("SPECIAL");
  ASSERT_TRUE(special);
  const auto pin = netlist.findInstanceTerm(pad, "VDD");
  EXPECT_EQ(netlist.specialNetForInstanceTerm(pin), special);
  EXPECT_FALSE(netlist.instanceTerm(pin).net);
  EXPECT_EQ(netlist.instanceTerm(netlist.findInstanceTerm(other, "VDD")).net, regular);
  const auto unbound = netlist.findInstanceTerm(pending, "VDD");
  EXPECT_FALSE(netlist.instanceTerm(unbound).net);
  EXPECT_FALSE(netlist.specialNetForInstanceTerm(unbound));
}

TEST_F(IfpIoRingTest, RejectsRegularAndSpecialTargetsConflictingWithExplicitSpecial)
{
  auto& netlist = design.netlistStorage();
  const auto term = netlist.findInstanceTerm(addCell("IO_POWER_0"), "VDD");
  const auto other = netlist.createSpecialNet({.name = "VDDD", .use = eccdb::DesignSignalUse::kPower});
  netlist.connect(term, other);
  ASSERT_TRUE(netlist.createNet({.name = "REGULAR"}));
  FPI.wrapDatabase();

  expectPowerBindingFailure("VDD", "REGULAR");
  EXPECT_FALSE(netlist.instanceTerm(term).net);
  expectPowerBindingFailure("VDD", "VDD");
  EXPECT_EQ(netlist.instanceTerm(term).special_net, other);
}

TEST_F(IfpIoRingTest, RejectsRegularTargetConflictingWithWildcardSupply)
{
  auto& netlist = design.netlistStorage();
  const auto term = netlist.findInstanceTerm(addCell("IO_POWER_0"), "VDD");
  ASSERT_TRUE(netlist.createNet({.name = "REGULAR"}));
  eccdb::ConnectivityService{context}.setSpecialNetWildcards(vdd, std::array{std::string_view{"VDD"}});
  FPI.wrapDatabase();

  expectPowerBindingFailure("VDD", "REGULAR");
  EXPECT_FALSE(netlist.instanceTerm(term).net);
  EXPECT_FALSE(netlist.instanceTerm(term).special_net);
  EXPECT_EQ(netlist.specialNetForInstanceTerm(term), vdd);
}

TEST_F(IfpIoRingTest, RejectsMissingPowerPinAndConflictingRegularBinding)
{
  auto& netlist = design.netlistStorage();
  const auto term = netlist.findInstanceTerm(addCell("IO_POWER_0"), "VDD");
  const auto regular = netlist.createNet({.name = "REGULAR"});
  netlist.connect(term, regular);
  FPI.wrapDatabase();

  expectPowerBindingFailure("MISSING", "VDD");
  expectPowerBindingFailure("VDD", "VDD");
  EXPECT_EQ(netlist.instanceTerm(term).net, regular);
  EXPECT_FALSE(netlist.specialNetForInstanceTerm(term));
}

TEST_F(IfpIoRingTest, DropsObsoleteImportedPgPinOnlyOnReplacedFillerMaster)
{
  auto& netlist = design.netlistStorage();
  const auto filler = addCell("IO_FILL_left_12");
  netlist.connect(netlist.findInstanceTerm(filler, "VDD"), vdd);
  const auto wide = library.cellMasterStorage().createCellMaster(
      {.name = "WIDE", .type = eccdb::LibraryCellMasterType::kPadSpacer, .width = 40, .height = 10});
  FPI.wrapDatabase();
  auto& reused = cell("IO_FILL_left_12");
  reused.set_master_name("WIDE");
  reused.set_placement_updated(true);
  ASSERT_NO_THROW(FPI.output());
  EXPECT_EQ(netlist.instance(filler).master, wide);
  EXPECT_FALSE(netlist.findInstanceTerm(filler, "VDD"));
  ASSERT_NO_THROW(FPI.output());

  auto& pg = FPDM.getDatabase().get_pg_net_list().front();
  pg.add_instance_pin("u0", "MISSING");
  EXPECT_THROW(FPI.output(), std::invalid_argument);
}

TEST_F(IfpIoRingTest, RejectsReplacementMissingRequestedPowerPin)
{
  auto& netlist = design.netlistStorage();
  const auto pad = addCell("IO_POWER_0");
  netlist.connect(netlist.findInstanceTerm(pad, "VDD"), vdd);
  ASSERT_TRUE(library.cellMasterStorage().createCellMaster(
      {.name = "NO_SUPPLY", .type = eccdb::LibraryCellMasterType::kPad, .width = 40, .height = 10}));
  FPI.wrapDatabase();
  auto& reused = cell("IO_POWER_0");
  reused.set_master_name("NO_SUPPLY");
  reused.set_io_cell_pin_name("VDD");
  reused.set_placement_updated(true);
  EXPECT_THROW(FPI.output(), std::invalid_argument);
}

TEST_F(IfpIoRingTest, RejectsGeneratedCollisionsWithEitherNetlistSource)
{
  const auto logical = addCell("IO_FILL_1", eccdb::DesignInstanceSource::kNetlist);
  const auto physical = addCell("IO_FILL_2");
  FPI.wrapDatabase();
  auto& first = cell("IO_FILL_1");
  first.set_new_instance(true);
  first.set_from_netlist(false);
  first.set_coord(50, 10);
  EXPECT_THROW(FPI.output(), std::invalid_argument);
  first.set_new_instance(false);
  auto& second = cell("IO_FILL_2");
  second.set_new_instance(true);
  second.set_from_netlist(true);
  second.set_coord(60, 10);
  EXPECT_THROW(FPI.output(), std::invalid_argument);
  EXPECT_EQ(design.netlistStorage().instance(logical).origin.x, 10);
  EXPECT_EQ(design.netlistStorage().instance(physical).origin.x, 10);
}

TEST_F(IfpIoRingTest, DeletesOnlySurplusPhysicalCellsEvenWhenMarkedNew)
{
  auto& netlist = design.netlistStorage();
  const auto surplus = addCell("IO_FILL_1");
  netlist.connect(netlist.findInstanceTerm(surplus, "VDD"), vdd);
  const auto logical = addCell("IO_FILL_2", eccdb::DesignInstanceSource::kNetlist);
  FPI.wrapDatabase();
  for (const auto* name : {"IO_FILL_1", "IO_FILL_2"}) {
    auto& removed = cell(name);
    removed.set_delete_instance(true);
    removed.set_new_instance(true);
    removed.set_placement_updated(true);
    removed.set_coord(50, 20);
  }
  auto& absent = FPDM.getDatabase().get_instance_list().emplace_back();
  absent.set_name("IO_FILL_3");
  absent.set_new_instance(true);
  absent.set_delete_instance(true);
  ASSERT_NO_THROW(FPI.output());
  EXPECT_FALSE(netlist.findInstance("IO_FILL_1"));
  EXPECT_EQ(netlist.findInstance("IO_FILL_2"), logical);
  EXPECT_EQ(netlist.instance(logical).origin.x, 10);
  EXPECT_FALSE(netlist.findInstance("IO_FILL_3"));
}

TEST_F(IfpIoRingTest, PreservesImportedPgOwnershipAcrossCyclesChainsAndSurplusDeletion)
{
  auto& netlist = design.netlistStorage();
  const auto vddd = netlist.createSpecialNet({.name = "VDDD", .use = eccdb::DesignSignalUse::kPower});
  const auto add_power = [&](const char* name, eccdb::DesignNetId net) {
    const auto id = addCell(name);
    netlist.connect(netlist.findInstanceTerm(id, "VDD"), net);
    return id;
  };
  const auto a = add_power("IO_POWER_A", vdd);
  const auto b = add_power("IO_POWER_B", vddd);
  const auto c = add_power("IO_POWER_C", vdd);
  const auto d = add_power("IO_POWER_D", vddd);
  add_power("IO_POWER_vdd_left_1", vdd);
  const auto existing = addCell("__IFP_IO_POWER_RENAME_TMP_0");
  FPI.wrapDatabase();
  auto& db = FPDM.getDatabase();
  cell("IO_POWER_vdd_left_1").set_delete_instance(true);
  auto& renames = db.get_instance_rename_map();
  renames = {{"IO_POWER_A", "IO_POWER_B"},
             {"IO_POWER_B", "IO_POWER_A"},
             {"IO_POWER_C", "IO_POWER_D"},
             {"IO_POWER_D", "IO_POWER_E"},
             {"IO_POWER_vdd_left_1", "__IFP_UNUSED_POWER_0"}};
  auto& pg = db.get_pg_net_list().at(db.get_pg_net_name_to_idx_map().at("VDDD"));
  pg.add_instance_pin("IO_POWER_B", "VDD");
  applyPowerRenames();

  ASSERT_NO_THROW(FPI.output());
  EXPECT_TRUE(renames.empty());
  const std::vector<std::pair<std::string, std::string>> expected{{"IO_POWER_A", "VDD"}, {"IO_POWER_E", "VDD"}};
  EXPECT_EQ(pg.get_instance_pins(), expected);
  const auto check = [&](const char* name, eccdb::DesignInstanceId id, eccdb::DesignNetId net) {
    EXPECT_EQ(netlist.findInstance(name), id);
    EXPECT_EQ(netlist.specialNetForInstanceTerm(netlist.findInstanceTerm(id, "VDD")), net);
  };
  check("IO_POWER_B", a, vdd);
  check("IO_POWER_A", b, vddd);
  check("IO_POWER_D", c, vdd);
  check("IO_POWER_E", d, vddd);
  EXPECT_FALSE(netlist.findInstance("IO_POWER_C"));
  EXPECT_FALSE(netlist.findInstance("IO_POWER_vdd_left_1"));
  EXPECT_FALSE(netlist.findInstance("__IFP_UNUSED_POWER_0"));
  EXPECT_EQ(netlist.findInstance("__IFP_IO_POWER_RENAME_TMP_0"), existing);
  EXPECT_EQ(netlist.instanceTerms(vdd).size(), 3u);
  EXPECT_EQ(netlist.instanceTerms(vddd).size(), 2u);
}

TEST_F(IfpIoRingTest, LeavesGeneratedPgBindingsInFinalNameOrder)
{
  auto& netlist = design.netlistStorage();
  const auto a = addCell("IO_POWER_A");
  const auto b = addCell("IO_POWER_B");
  FPI.wrapDatabase();
  auto& db = FPDM.getDatabase();
  db.get_instance_rename_map() = {{"IO_POWER_A", "IO_POWER_B"}, {"IO_POWER_B", "IO_POWER_A"}};
  applyPowerRenames();
  auto& generated = db.get_pg_net_list().emplace_back();
  generated.set_name("VDDD");
  generated.set_type(ifp::PGNetType::kPower);
  generated.set_generated(true);
  generated.add_instance_pin("IO_POWER_B", "VDD");

  ASSERT_NO_THROW(FPI.output());
  EXPECT_EQ(netlist.specialNetForInstanceTerm(netlist.findInstanceTerm(a, "VDD")), netlist.findSpecialNet("VDDD"));
  EXPECT_FALSE(netlist.specialNetForInstanceTerm(netlist.findInstanceTerm(b, "VDD")));
}

TEST_F(IfpIoRingTest, RejectsOccupiedRenameTargetBeforeChangingAnyNames)
{
  const auto a = addCell("IO_POWER_A");
  const auto b = addCell("IO_POWER_B");
  FPI.wrapDatabase();
  auto& renames = FPDM.getDatabase().get_instance_rename_map();
  renames = {{"IO_POWER_A", "IO_POWER_B"}, {"IO_POWER_B", "u0"}};
  EXPECT_THROW(FPI.output(), std::invalid_argument);
  EXPECT_EQ(renames.size(), 2u);
  const auto& netlist = design.netlistStorage();
  EXPECT_EQ(netlist.findInstance("IO_POWER_A"), a);
  EXPECT_EQ(netlist.findInstance("IO_POWER_B"), b);
  EXPECT_EQ(netlist.findInstance("u0"), instance);
}

TEST_F(IfpNativeAdapterTest, FloorplanRouteHaloServicePreservesInstanceMasterAndTermConnectivity)
{
  const auto term = design.netlistStorage().findInstanceTerm(instance, vdd_term);
  ASSERT_TRUE(term);
  eccdb::FloorplanService floorplan{context};
  const eccdb::DesignInstanceRouteHalo halo{.distance = 7, .min_layer = routing_layer, .max_layer = routing_layer};

  floorplan.setInstanceRouteHalo(instance, halo);
  const auto& configured = design.netlistStorage().instance(instance);
  EXPECT_NE(configured.flags & eccdb::DesignInstanceFlag::kHasRouteHalo, 0u);
  EXPECT_EQ(configured.route_halo.distance, 7);
  EXPECT_EQ(configured.route_halo.min_layer, routing_layer);
  EXPECT_EQ(configured.route_halo.max_layer, routing_layer);
  EXPECT_EQ(configured.master, master);
  EXPECT_EQ(design.netlistStorage().findInstanceTerm(instance, vdd_term), term);
  EXPECT_EQ(design.netlistStorage().instanceTerm(term).instance, instance);
  EXPECT_EQ(design.netlistStorage().instanceTerm(term).master_term, vdd_term);
  EXPECT_EQ(design.netlistStorage().instanceTerm(term).special_net, vdd);

  floorplan.clearInstanceRouteHalo(instance);
  const auto& cleared = design.netlistStorage().instance(instance);
  EXPECT_EQ(cleared.flags & eccdb::DesignInstanceFlag::kHasRouteHalo, 0u);
  EXPECT_EQ(cleared.route_halo.distance, 0);
  EXPECT_FALSE(cleared.route_halo.min_layer);
  EXPECT_FALSE(cleared.route_halo.max_layer);
  EXPECT_EQ(cleared.master, master);
  EXPECT_EQ(design.netlistStorage().findInstanceTerm(instance, vdd_term), term);
  EXPECT_EQ(design.netlistStorage().instanceTerm(term).special_net, vdd);
}

}  // namespace

// SPDX-License-Identifier: MulanPSL-2.0
#include <gtest/gtest.h>

#include "CtsEccdbAdapter.hh"
#include "context/DatabaseContext.h"
#include "design/DesignStore.h"
#include "design/routing/storage/DesignRoutingStorage.h"
#include "library/LibraryStore.h"
#include "tech/TechStore.h"

namespace eccdb {
namespace {

class NativeCtsGeometryTest : public testing::Test
{
 protected:
  void SetUp() override
  {
    low = tech.createRoutingLayer({.name = "M1"}, {.direction = TechRoutingDirection::kHorizontal,
                                                   .width = 100,
                                                   .pitch_x = 200,
                                                   .pitch_y = 250,
                                                   .resistance = 0.2,
                                                   .capacitance = 0.004,
                                                   .edge_capacitance = 0.001});
    const auto cut = tech.createCutLayer({.name = "C1"}, {.width = 10});
    high = tech.createRoutingLayer({.name = "M2"}, {.direction = TechRoutingDirection::kVertical,
                                                    .width = 200,
                                                    .pitch_x = 350,
                                                    .pitch_y = 400,
                                                    .resistance = 0.3,
                                                    .capacitance = 0.005,
                                                    .edge_capacitance = 0.002});
    via = tech.viaMasterStorage().createFixedViaMaster(
        {.name = "V12", .flags = TechViaMasterFlag::kDefault | TechViaMasterFlag::kHasResistance, .resistance = 0.5},
        {.bottom_layer = low,
         .bottom_geometry = {.rects = {{-5, -5, 5, 5}}},
         .cut_layer = cut,
         .cut_geometry = {.rects = {{-2, -2, 2, 2}}},
         .top_layer = high,
         .top_geometry = {.rects = {{-6, -6, 6, 6}}}});
    design.globalStorage().setInfo({.name = "cts_geometry", .database_units_per_micron = 1000});
    design.globalStorage().setDieArea({.boundary = {{0, 0}, {1000, 0}, {1000, 800}, {0, 800}}});
    static_cast<void>(
        design.floorplanStorage().createTrackGrid({.axis = DesignAxis::kX, .start = 7, .track_count = 3, .step = 100, .layers = {low}}));
    const auto site = library.siteStorage().createSite({.name = "CORE", .width = 100, .height = 200});
    master = library.cellMasterStorage().createCellMaster(
        {.name = "BUF", .type = LibraryCellMasterType::kCore, .symmetry_y = true, .site = site, .width = 100, .height = 200});
    pin(master, "A", LibraryMasterTermDirection::kInput, low, {10, 20, 21, 31});
    pin(master, "Z", LibraryMasterTermDirection::kOutput, high, {70, 110, 80, 120});
    auto& nets = design.netlistStorage();
    inst = nets.createInstance({.name = "buf",
                                .master = master,
                                .origin = {100, 200},
                                .orientation = DesignOrientation::kFN,
                                .placement_status = DesignPlacementStatus::kPlaced});
    context = std::make_unique<DatabaseContext>(tech, library, design);
    adapter = std::make_shared<adapter::icts::CtsEccdbAdapter>(*context);
    wrapper.init(adapter);
  }

  void pin(LibraryCellMasterId cell, const std::string& name, LibraryMasterTermDirection direction, TechRoutingLayerId layer, Rect box)
  {
    const auto id = library.masterTermStorage().createMasterTerm(cell, {.name = name, .direction = direction});
    static_cast<void>(library.masterPortStorage().createMasterPort(
        id, LibraryMasterPort{.layer_clauses = {{.layer = TechLayerId{layer.entity()}, .geometry = {.rects = {box}}}}}));
  }

  TechStore tech;
  LibraryStore library{tech.techRegistry()};
  DesignStore design{tech.techRegistry(), library.libraryRegistry()};
  TechRoutingLayerId low, high;
  TechViaMasterId via;
  LibraryCellMasterId master;
  DesignInstanceId inst;
  std::unique_ptr<DatabaseContext> context;
  std::shared_ptr<adapter::icts::CtsEccdbAdapter> adapter;
  ::icts::Wrapper wrapper;
};

TEST_F(NativeCtsGeometryTest, PreservesRoutingOrdinalLayerIdAndGroundedCapacitance)
{
  const auto stack = adapter->queryRoutingStack();
  ASSERT_EQ(stack.layers.size(), 2U);
  EXPECT_EQ(stack.layers[0].id, 0);
  EXPECT_EQ(stack.layers[1].id, 1);
  EXPECT_EQ(stack.layers[1].order, 2U);
  EXPECT_EQ(stack.layers[1].preferred_pitch_dbu, 350);
  ASSERT_EQ(stack.layers[0].tracks.size(), 2U);
  EXPECT_EQ(stack.layers[0].tracks[0].start_dbu, 7);
  EXPECT_TRUE(stack.layers[0].tracks[0].vertical);
  EXPECT_EQ(stack.layers[0].tracks[1].pitch_dbu, 250);
  ASSERT_EQ(stack.vias.size(), 1U);
  EXPECT_TRUE(stack.vias[0].one_cut);
  EXPECT_EQ(stack.vias[0].bottom, 0U);
  EXPECT_TRUE(stack.vias[0].is_default);
  EXPECT_DOUBLE_EQ(wrapper.queryRequiredWireResistance(2, 2), 3.0);
  const auto profile = wrapper.queryRequiredWireCapacitanceProfile(2, 2);
  EXPECT_DOUBLE_EQ(profile.area_cap_pf, 0.002);
  EXPECT_DOUBLE_EQ(profile.edge_cap_pf, 0.0088);
  EXPECT_DOUBLE_EQ(profile.ground_cap_pf, 0.0108);
  EXPECT_DOUBLE_EQ(profile.timing_effective_cap_pf, 0.0108);
  EXPECT_DOUBLE_EQ(profile.coupling_cap_pf, 0.0);
  const auto native = adapter->queryWireCapacitanceProfile(2, 2, std::nullopt);
  ASSERT_TRUE(native);
  EXPECT_DOUBLE_EQ(native->ground_cap_pf, profile.ground_cap_pf);
  EXPECT_FALSE(adapter->queryWireResistance(3, 1, std::nullopt));
  EXPECT_FALSE(adapter->queryRoutingLayer(3));
  const auto technology = wrapper.queryClockWireTechnology(1, {1, 2});
  ASSERT_TRUE(technology);
  ASSERT_EQ(technology->vias.size(), 1U);
  ASSERT_TRUE(technology->vias[0]);
  EXPECT_EQ(technology->vias[0]->name, "V12");
}

TEST_F(NativeCtsGeometryTest, UsesMasterAverageBeforeMirroringAndIncludesUnconnectedMetal)
{
  const auto buffer = wrapper.queryClockBufferGeometry("BUF", "A", "Z");
  ASSERT_TRUE(buffer);
  EXPECT_EQ(buffer->input_offset_dbu.get_x(), 15);
  EXPECT_EQ(buffer->input_offset_dbu.get_y(), 25);
  EXPECT_FALSE(wrapper.queryClockBufferGeometry("BUF", "Z", "A"));
  EXPECT_EQ(wrapper.queryPinRoutingLayers("BUF", "Z"), std::vector<int32_t>{1});
  const auto cell = wrapper.queryCellMasterGeometry("BUF");
  ASSERT_TRUE(cell);
  EXPECT_EQ(cell->signal_pin_offsets.size(), 2U);
  const auto raw = adapter->queryPinShapes("buf", "BUF", "A", false);
  ASSERT_TRUE(raw);
  EXPECT_EQ(raw->anchor.get_x(), 185);
  EXPECT_EQ(raw->anchor.get_y(), 225);
  const auto metal = wrapper.queryClockPinAccess("buf", "BUF", "A", {185, 225}, std::nullopt);
  ASSERT_TRUE(metal);
  ASSERT_EQ(metal->size(), 1U);
  EXPECT_EQ(metal->front().rect.xmin, 179);
  EXPECT_EQ(metal->front().rect.xmax, 190);
  const auto local = wrapper.queryClockPinAccess("new", "BUF", "A", {185, 225}, ::icts::CellOrientation::kFN);
  ASSERT_TRUE(local);
  ASSERT_EQ(local->size(), 1U);
  EXPECT_EQ(local->front().rect, metal->front().rect);
  EXPECT_FALSE(wrapper.queryClockPinAccess("buf", "wrong", "A", {185, 225}, std::nullopt));
  auto fixed = wrapper.queryPlacedPinRoutingMetal();
  ASSERT_TRUE(fixed);
  EXPECT_EQ(fixed->size(), 2U);
  std::unordered_set<std::string> movable;
  fixed = wrapper.queryPlacedPinRoutingMetal(&movable);
  ASSERT_TRUE(fixed);
  EXPECT_TRUE(fixed->empty());
  EXPECT_TRUE(movable.contains("buf"));
}

TEST_F(NativeCtsGeometryTest, IncludesMacroObstructionsHaloAndUnplacedPinCounts)
{
  const auto block
      = library.cellMasterStorage().createCellMaster({.name = "RAM", .type = LibraryCellMasterType::kBlock, .width = 200, .height = 300});
  pin(block, "CK", LibraryMasterTermDirection::kInput, high, {5, 10, 15, 20});
  library.cellMasterStorage().setObs(
      block, {.layer_clauses = {{.layer = TechLayerId{low.entity()}, .geometry = {.rects = {{20, 50, 100, 120}}}}}});
  auto& nets = design.netlistStorage();
  auto macro = nets.createInstance({.name = "ram",
                                    .master = block,
                                    .origin = {500, 300},
                                    .placement_status = DesignPlacementStatus::kFixed,
                                    .flags = DesignInstanceFlag::kHasHalo | DesignInstanceFlag::kHasRouteHalo,
                                    .halo = {1, 2, 3, 4},
                                    .route_halo = {15, low, high}});
  const auto idle = nets.createInstance({.name = "idle", .master = master});
  const auto net = nets.createNet({.name = "n1", .use = DesignSignalUse::kSignal});
  nets.connect(nets.findInstanceTerm(inst, "A"), net);
  nets.connect(nets.findInstanceTerm(macro, "CK"), net);
  nets.connect(nets.findInstanceTerm(idle, "Z"), net);
  static_cast<void>(nets.createNet({.name = "skip", .use = DesignSignalUse::kClock}));
  static_cast<void>(nets.createNet({.name = "n2"}));
  EXPECT_EQ(adapter->querySignalNetNames(), (std::vector<std::string>{"n1", "n2"}));
  const auto signal = adapter->querySignalBounds("n1");
  ASSERT_TRUE(signal);
  EXPECT_EQ(signal->total, 3U);
  EXPECT_EQ(signal->placed, 2U);
  EXPECT_EQ(signal->box.xmin, 185);
  EXPECT_EQ(signal->box.xmax, 510);
  auto shapes = adapter->queryMacroShapes();
  ASSERT_EQ(shapes.size(), 1U);
  EXPECT_EQ(shapes.front().metal.size(), 2U);
  EXPECT_EQ(shapes.front().left, 1);
  EXPECT_EQ(shapes.front().distance, 15);
  EXPECT_EQ(shapes.front().high_order, 2U);
  const auto obs = adapter->queryMacroObstructions(true);
  ASSERT_EQ(obs.size(), 1U);
  EXPECT_EQ(obs[0].rect.xmin, 520);
}

TEST_F(NativeCtsGeometryTest, FixedTrunkFollowsOnlyConnectedLandingsAndOriginalLocation)
{
  auto& nets = design.netlistStorage();
  const auto regular = nets.createNet({.name = "trunk"});
  nets.connect(nets.findInstanceTerm(inst, "A"), regular);
  const auto special = nets.createSpecialNet({.name = "trunk"});
  auto& routing = design.routingStorage();
  static_cast<void>(routing.appendNetShape(special, DesignNetVia{.tech_via = via, .origins = {{185, 225}, {500, 500}}}));
  static_cast<void>(routing.appendNetShape(special, DesignNetRectangle{.layer = high, .rectangle = {180, 220, 350, 230}}));
  const auto connected = wrapper.queryClockPinAccess("buf", "BUF", "A", {185, 225}, std::nullopt);
  ASSERT_TRUE(connected);
  EXPECT_EQ(connected->size(), 4U);
  const auto moved = wrapper.queryClockPinAccess("buf", "BUF", "A", {186, 225}, std::nullopt);
  ASSERT_TRUE(moved);
  EXPECT_EQ(moved->size(), 1U);
  EXPECT_EQ(adapter->querySpecialNetMetal().size(), 5U);
}

TEST_F(NativeCtsGeometryTest, WireViaArrayPreservesDisconnectedOrigins)
{
  auto& nets = design.netlistStorage();
  const auto regular = nets.createNet({.name = "clock_array"});
  nets.connect(nets.findInstanceTerm(inst, "A"), regular);
  const auto special = nets.createSpecialNet({.name = "clock_array"});
  auto& routing = design.routingStorage();
  const auto wire = routing.createWire({.net = special});
  ASSERT_TRUE(routing.createShape(
      wire,
      {.wire = wire,
       .layer = low,
       .flags = DesignWirePathFlag::kHasWidth,
       .geometry = DesignRouteVia{.origin = {.position = {185, 225}},
                                  .via = {.tech_via = via, .flags = DesignWireViaFlag::kHasArray, .rows = 1, .columns = 2, .step_x = 300},
                                  .exit_layer = high}},
      DesignRouteShapeAttributes{.width = 100}));
  const auto shapes = adapter->queryPinShapes("buf", "BUF", "A", false);
  ASSERT_TRUE(shapes);
  ASSERT_EQ(shapes->trunk.size(), 2U);
  EXPECT_EQ(shapes->trunk[0].size(), 2U);
  EXPECT_EQ(shapes->trunk[1].size(), 2U);
  const auto access = wrapper.queryClockPinAccess("buf", "BUF", "A", {185, 225}, std::nullopt);
  ASSERT_TRUE(access);
  ASSERT_EQ(access->size(), 3U);
  for (const auto& piece : *access)
    EXPECT_LT(piece.rect.xmax, 200);
  EXPECT_EQ(adapter->querySpecialNetMetal().size(), 4U);
}

}  // namespace
}  // namespace eccdb

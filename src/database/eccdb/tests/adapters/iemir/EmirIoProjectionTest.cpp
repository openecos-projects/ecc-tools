// SPDX-License-Identifier: MulanPSL-2.0
#include <gtest/gtest.h>

#include <array>
#include <string>

#include "SupplyBinding.hpp"
#include "adapters/iemir/EMIRInterfaceEccdb.h"
#include "service/context/DatabaseContext.h"
#include "storage/design/DesignStore.h"
#include "storage/design/GeometryTransform.h"
#include "storage/library/LibraryStore.h"
#include "storage/tech/TechStore.h"

namespace eccdb::test {
namespace {

class EmirIoProjectionTest : public testing::Test
{
 protected:
  TechStore tech;
  LibraryStore library{tech.techRegistry()};
  DesignStore design{tech.techRegistry(), library.libraryRegistry()};
  DatabaseContext context{tech, library, design};
  TechLayerId metal;

  void SetUp() override
  {
    design.globalStorage().setInfo({.name = "io", .database_units_per_micron = 1000});
    metal = TechLayerId{tech.createRoutingLayer({.name = "M1"}, {.direction = TechRoutingDirection::kHorizontal, .width = 4}).entity()};
  }

  LibraryMasterTermId addPin(LibraryCellMasterId master, const std::string& name, LibraryMasterTermUse use)
  {
    const auto pin = library.masterTermStorage().createMasterTerm(master, {.name = name, .use = use});
    static_cast<void>(library.masterPortStorage().createMasterPort(
        pin, {.layer_clauses = {{.layer = metal, .geometry = {.rects = {{0, 10, 100, 14}}}}}}));
    return pin;
  }
};

TEST_F(EmirIoProjectionTest, MatchesOrientedPortsAndFiltersEmptyPadsAndUnrelatedCorners)
{
  using Type = LibraryCellMasterType;
  auto& cells = library.cellMasterStorage();
  const auto pad = cells.createCellMaster({.name = "AREA", .type = Type::kPadAreaIo, .width = 100, .height = 60});
  const auto pin = addPin(pad, "VP", LibraryMasterTermUse::kPower);
  static_cast<void>(library.masterPortStorage().createMasterPort(
      pin, {.layer_clauses = {{.layer = metal, .geometry = {.polygons = {Polygon{{{1, 5}, {9, 5}, {9, 8}, {1, 8}}}}}}}}));
  auto& nets = design.netlistStorage();
  constexpr std::array orientations{DesignOrientation::kN,  DesignOrientation::kW,  DesignOrientation::kS,  DesignOrientation::kE,
                                    DesignOrientation::kFN, DesignOrientation::kFW, DesignOrientation::kFS, DesignOrientation::kFE};
  for (int i = 0; i < static_cast<int>(orientations.size()); ++i) {
    static_cast<void>(nets.createInstance({.name = "pad" + std::to_string(i),
                                           .master = pad,
                                           .origin = {i * 300, 0},
                                           .orientation = orientations[i],
                                           .placement_status = DesignPlacementStatus::kFixed}));
  }
  const auto spacer = cells.createCellMaster({.name = "FILL", .type = Type::kPadSpacer, .width = 100, .height = 60});
  const auto corner = cells.createCellMaster({.name = "TURN", .type = Type::kEndcapTopLeft, .width = 100, .height = 60});
  const auto empty = cells.createCellMaster({.name = "EMPTY", .type = Type::kPad, .width = 100, .height = 60});
  addPin(spacer, "VP", LibraryMasterTermUse::kPower);
  addPin(corner, "VP", LibraryMasterTermUse::kPower);
  static_cast<void>(
      nets.createInstance({.name = "spacer", .master = spacer, .origin = {100, 0}, .placement_status = DesignPlacementStatus::kCover}));
  static_cast<void>(
      nets.createInstance({.name = "corner", .master = corner, .origin = {-100, 0}, .placement_status = DesignPlacementStatus::kPlaced}));
  static_cast<void>(
      nets.createInstance({.name = "touch", .master = corner, .origin = {-100, 60}, .placement_status = DesignPlacementStatus::kPlaced}));
  static_cast<void>(nets.createInstance({.name = "overlay", .master = empty, .placement_status = DesignPlacementStatus::kPlaced}));
  static_cast<void>(nets.createInstance({.name = "unplaced", .master = pad}));

  const auto projected = adapters::extractEmirDesign(context);
  ASSERT_EQ(projected.io_instances.size(), orientations.size() + 2);
  EXPECT_EQ(projected.io_instances.front().role, iemir::IOMasterRole::kCorner);
  EXPECT_EQ(projected.io_instances.back().role, iemir::IOMasterRole::kSpacer);
  const auto& ports = projected.io_master_pins.at("AREA");
  ASSERT_EQ(ports.size(), 2u);
  EXPECT_EQ(ports[0].port_index, 0);
  EXPECT_EQ(ports[1].port_index, 1);
  EXPECT_EQ(ports[1].box, (iemir::Rect{1, 5, 9, 8}));
  EXPECT_EQ(projected.layer_names.at(ports[1].layer_id), "M1");
  for (int i = 0; i < static_cast<int>(orientations.size()); ++i) {
    const auto& inst = projected.io_instances.at(i + 1);
    EXPECT_EQ(inst.instance_name, "pad" + std::to_string(i));
    EXPECT_EQ(projected.instance_id_to_master.at(inst.instance_id), "AREA");
    const auto expected = placeMasterRect({1, 5, 9, 8}, {i * 300, 0}, orientations[i], 100, 60);
    EXPECT_EQ(iemir::transformLocalRect(ports[1].box, inst), (iemir::Rect{expected.ll_x, expected.ll_y, expected.ur_x, expected.ur_y}));
  }
}

TEST_F(EmirIoProjectionTest, ResolvesBlankReturnByDefNetExcludingSignalAndWellPins)
{
  using Use = LibraryMasterTermUse;
  const auto master
      = library.cellMasterStorage().createCellMaster({.name = "PAD", .type = LibraryCellMasterType::kPadPower, .width = 100, .height = 60});
  const auto vp = addPin(master, "VP", Use::kPower);
  const auto vg = addPin(master, "VG", Use::kGround);
  const auto signal = addPin(master, "TIE", Use::kSignal);
  const auto well = library.masterTermStorage().createMasterTerm(master, {.name = "WELL", .use = Use::kGround});
  auto& nets = design.netlistStorage();
  const auto pad = nets.createInstance({.name = "pad", .master = master, .placement_status = DesignPlacementStatus::kFixed});
  const auto power = nets.createSpecialNet({.name = "VDDIO", .use = DesignSignalUse::kPower});
  const auto ground = nets.createSpecialNet({.name = "VSSIO", .use = DesignSignalUse::kGround});
  nets.connect(nets.findInstanceTerm(pad, vp), power);
  for (const auto term : {vg, signal, well})
    nets.connect(nets.findInstanceTerm(pad, term), ground);

  const auto projected = adapters::extractEmirDesign(context);
  const auto index = iemir::buildPGConnectivityIndex(projected);
  const auto id = pad.packed();
  EXPECT_FALSE(index.pin_connections.at({id, "TIE"}).connection.is_pg_use);
  EXPECT_FALSE(index.pin_connections.at({id, "WELL"}).connection.has_non_device_geometry);
  EXPECT_TRUE(index.pin_connections.at({id, "VG"}).connection.has_routing_metal);
  const auto binding = iemir::bindSupplyReturn(projected, index, id, "VP", "", 1.8, 0.001, 1, {{"VDDIO", "VSSIO"}});
  EXPECT_EQ(binding.ground_pin, "VG");
  EXPECT_EQ(binding.power_net, "VDDIO");
  EXPECT_EQ(binding.ground_net, "VSSIO");
}

}  // namespace
}  // namespace eccdb::test

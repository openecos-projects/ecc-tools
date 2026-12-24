// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences;
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

#include <gtest/gtest.h>

#include <cmath>
#include <filesystem>
#include <sstream>
#include <string>
#include <string_view>

#include "../def/RoutedDefFixture.h"
#include "session/ChipSession.h"
#include "tcl/MacroTclExporter.h"

namespace eccdb {

TEST(MacroTclExporterTest, MatchesIfpMacroLocationReader)
{
  ChipSession session;
  auto& design = session.design();
  design.globalStorage().setInfo({.name = "top", .database_units_per_micron = 2000});
  auto& masters = session.library().cellMasterStorage();
  auto add = [&](std::string name, LibraryCellMasterType type, DesignOrientation orientation,
                 DesignPlacementStatus status = DesignPlacementStatus::kFixed) {
    auto master = masters.createCellMaster({.name = name + "_master", .type = type, .width = 1000, .height = 2000});
    static_cast<void>(design.netlistStorage().createInstance(
        {.name = name, .master = master, .origin = {-2500, 4001}, .orientation = orientation, .placement_status = status}));
  };
  add("z_block", LibraryCellMasterType::kBlockSoft, DesignOrientation::kFE);
  add("a/block", LibraryCellMasterType::kBlock, DesignOrientation::kFS);
  add("logic", LibraryCellMasterType::kCore, DesignOrientation::kN);
  std::stringstream output;
  MacroTclExporter::write(output, design, session.library());

  // Same tokenization and orientation spelling as iFP readMacroPlacement.
  for (const auto& [expected_name, expected_orient] : {std::pair{"a/block", "MX"}, std::pair{"z_block", "MY90"}}) {
    std::string line;
    ASSERT_TRUE(std::getline(output, line));
    std::istringstream row(line);
    std::string command, name, orient, extra;
    double x = 0.0;
    double y = 0.0;
    ASSERT_TRUE(row >> command >> name >> x >> y >> orient);
    EXPECT_FALSE(row >> extra);
    EXPECT_EQ(command, "placeInstance");
    EXPECT_EQ(name, expected_name);
    EXPECT_EQ(orient, expected_orient);
    EXPECT_EQ(std::llround(x * 2000), -2500);
    EXPECT_EQ(std::llround(y * 2000), 4001);
  }
  std::string extra;
  EXPECT_FALSE(std::getline(output, extra));

  add("unplaced", LibraryCellMasterType::kBlock, DesignOrientation::kN, DesignPlacementStatus::kUnplaced);
  std::ostringstream partial;
  EXPECT_THROW(MacroTclExporter::write(partial, design, session.library()), std::invalid_argument);
  EXPECT_TRUE(partial.view().empty());
}

TEST(MacroTclExporterTest, WritesBlackboxOrientationsAndRetriesAfterOutputFailures)
{
  ChipSession session;
  auto& design = session.design();
  design.globalStorage().setInfo({.name = "top", .database_units_per_micron = 1000});
  const auto master = session.library().cellMasterStorage().createCellMaster(
      {.name = "ram", .type = LibraryCellMasterType::kBlockBlackbox, .width = 3000, .height = 5000});
  const auto add = [&](const char* name, DesignOrientation orientation) {
    static_cast<void>(design.netlistStorage().createInstance({.name = name,
                                                             .master = master,
                                                             .origin = {1250, -500},
                                                             .orientation = orientation,
                                                             .placement_status = DesignPlacementStatus::kPlaced}));
  };
  add("west", DesignOrientation::kW);
  add("south", DesignOrientation::kS);
  add("north", DesignOrientation::kN);
  add("flip_west", DesignOrientation::kFW);
  add("flip_north", DesignOrientation::kFN);
  add("east", DesignOrientation::kE);
  constexpr std::string_view expected = "placeInstance east 1.25 -0.5 R270\n"
                                        "placeInstance flip_north 1.25 -0.5 MY\n"
                                        "placeInstance flip_west 1.25 -0.5 MX90\n"
                                        "placeInstance north 1.25 -0.5 R0\n"
                                        "placeInstance south 1.25 -0.5 R180\n"
                                        "placeInstance west 1.25 -0.5 R90\n";
  std::ostringstream stream;
  stream.setstate(std::ios::badbit);
  EXPECT_THROW(MacroTclExporter::write(stream, design, session.library()), std::runtime_error);
  EXPECT_TRUE(stream.view().empty());
  stream.clear();
  MacroTclExporter::write(stream, design, session.library());
  EXPECT_EQ(stream.view(), expected);

  test::TemporaryDirectory files;
  const auto path = files.path("reports/macro_location.tcl");
  EXPECT_THROW(MacroTclExporter::write(path, design, session.library()), std::runtime_error);
  EXPECT_FALSE(std::filesystem::exists(path));
  if (std::filesystem::is_character_file("/dev/full")) {
    EXPECT_THROW(MacroTclExporter::write("/dev/full", design, session.library()), std::runtime_error);
  }
  ASSERT_TRUE(std::filesystem::create_directory(path.parent_path()));
  MacroTclExporter::write(path, design, session.library());
  EXPECT_EQ(test::read(path), expected);
}

TEST(MacroTclExporterTest, RejectsWhitespaceBeforeAppendingEvenTheFirstMacro)
{
  ChipSession session;
  auto& design = session.design();
  design.globalStorage().setInfo({.name = "top", .database_units_per_micron = 1000});
  const auto master = session.library().cellMasterStorage().createCellMaster(
      {.name = "block", .type = LibraryCellMasterType::kBlock, .width = 500, .height = 500});
  auto& netlist = design.netlistStorage();
  static_cast<void>(netlist.createInstance({.name = "first", .master = master, .placement_status = DesignPlacementStatus::kFixed}));
  const auto last = netlist.createInstance({.name = "last", .master = master, .placement_status = DesignPlacementStatus::kFixed});
  auto record = netlist.instance(last);
  std::ostringstream output;
  output << "existing\n";
  for (const auto separator : std::string_view{" \t\r\n\f\v"}) {
    SCOPED_TRACE(static_cast<int>(separator));
    record.name = std::string{"last"} + separator + "ram";
    netlist.updateInstance(last, record);
    EXPECT_THROW(MacroTclExporter::write(output, design, session.library()), std::invalid_argument);
    EXPECT_EQ(output.view(), "existing\n");
  }
  record.name = "last/ram";
  netlist.updateInstance(last, record);
  MacroTclExporter::write(output, design, session.library());
  EXPECT_EQ(output.view(), "existing\nplaceInstance first 0 0 R0\nplaceInstance last/ram 0 0 R0\n");
}

}  // namespace eccdb

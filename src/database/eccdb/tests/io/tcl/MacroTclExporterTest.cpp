// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences;
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

#include <gtest/gtest.h>

#include <cmath>
#include <sstream>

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

}  // namespace eccdb

// SPDX-License-Identifier: MulanPSL-2.0

#include <gtest/gtest.h>

#include <array>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <limits>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

#include "CtsEccdbAdapter.hh"
#include "Wrapper.hh"
#include "context/DatabaseContext.h"
#include "def/DefDesignImporter.h"
#include "design/DesignStore.h"
#include "library/LibraryStore.h"
#include "tech/TechStore.h"

namespace eccdb {
namespace {

using Orientation = ::icts::CellOrientation;
using Bounds = ::icts::Rect<int>;

class CtsEccdbPlacementTest : public testing::Test
{
 protected:
  void SetUp() override
  {
    site = library.siteStorage().createSite({.name = "CORE_200", .width = 200, .height = 1000, .site_class = LibrarySiteClass::kCore});
    cell = library.cellMasterStorage().createCellMaster(
        {.name = "CELL", .type = LibraryCellMasterType::kCore, .site = site, .width = 400, .height = 1000});
    wrapper.init(std::make_shared<adapter::icts::CtsEccdbAdapter>(context));
  }

  auto addRow() -> DesignRowId
  {
    return design.floorplanStorage().createRow({.name = "ROW_0",
                                                .site = site,
                                                .origin = {100, 200},
                                                .repeat_count_x = 20,
                                                .step_x = 200,
                                                .flags = DesignRowFlag::kHasDo | DesignRowFlag::kHasStep});
  }

  TechStore technology;
  LibraryStore library{technology.techRegistry()};
  DesignStore design{technology.techRegistry(), library.libraryRegistry()};
  DatabaseContext context{technology, library, design};
  LibrarySiteId site;
  LibraryCellMasterId cell;
  ::icts::Wrapper wrapper;
};

TEST_F(CtsEccdbPlacementTest, DerivesCoreFromRowsAndOwnsReturnedValues)
{
  EXPECT_FALSE(::icts::Wrapper{}.queryClockPlacementEnvironment());
  EXPECT_FALSE(wrapper.queryClockPlacementEnvironment());
  auto& floorplan = design.floorplanStorage();
  const auto pad = library.siteStorage().createSite({.name = "PAD", .width = 800, .height = 800, .site_class = LibrarySiteClass::kPad});
  ASSERT_TRUE(floorplan.createRow({.name = "PAD_ROW", .site = pad, .origin = {9000, 9000}}));
  EXPECT_FALSE(wrapper.queryClockPlacementEnvironment());

  const auto row = addRow();
  auto next = floorplan.row(row);
  next.name = "ROW_1";
  next.origin.y = 1200;
  next.orientation = DesignOrientation::kFS;
  ASSERT_TRUE(floorplan.createRow(next));
  ASSERT_FALSE(floorplan.hasCoreArea());
  const auto before = wrapper.queryClockPlacementEnvironment();
  ASSERT_TRUE(before);
  ASSERT_EQ(before->rows.size(), 2u);
  EXPECT_EQ(before->core, Bounds(100, 200, 4100, 2200));
  EXPECT_EQ(before->rows[0].name, "ROW_0");
  EXPECT_EQ(before->rows[0].site_name, "CORE_200");
  EXPECT_EQ(before->rows[0].pitch_x_dbu, 200);
  EXPECT_EQ(before->rows[0].pitch_y_dbu, 0);
  EXPECT_EQ(before->rows[0].count_y, 1);
  EXPECT_EQ(before->rows[0].site_width_dbu, 200);
  EXPECT_EQ(before->rows[0].site_height_dbu, 1000);
  EXPECT_EQ(before->rows[0].orientation, Orientation::kN);
  EXPECT_EQ(before->rows[1].orientation, Orientation::kFS);
  auto replacement = floorplan.row(row);
  replacement.origin.x = 300;
  replacement.repeat_count_x = 16;
  floorplan.updateRow(row, replacement);
  const auto after = wrapper.queryClockPlacementEnvironment();
  ASSERT_TRUE(after);
  ASSERT_EQ(after->rows.size(), 2u);
  EXPECT_EQ(after->rows[0].origin.get_x(), 300);
  EXPECT_EQ(after->rows[0].count_x, 16);
  EXPECT_EQ(before->rows[0].origin.get_x(), 100);
  EXPECT_EQ(before->rows[0].count_x, 20);
}

TEST_F(CtsEccdbPlacementTest, PreservesEightOrientationsAndBothFootprintModes)
{
  addRow();
  using D = DesignOrientation;
  constexpr std::array orientations{D::kN, D::kS, D::kFN, D::kFS, D::kE, D::kW, D::kFE, D::kFW};
  constexpr std::array expected{Orientation::kN, Orientation::kS, Orientation::kFN, Orientation::kFS,
                                Orientation::kE, Orientation::kW, Orientation::kFE, Orientation::kFW};
  auto& netlist = design.netlistStorage();
  for (std::size_t i = 0; i < orientations.size(); ++i) {
    const auto name = "cell_" + std::to_string(i);
    ASSERT_TRUE(netlist.createInstance({.name = name,
                                        .master = cell,
                                        .origin = {800, 400},
                                        .orientation = orientations[i],
                                        .placement_status = DesignPlacementStatus::kPlaced}));
    EXPECT_EQ(wrapper.queryInstOrientation(name), expected[i]);
  }
  EXPECT_FALSE(wrapper.queryInstOrientation("missing"));
  const auto macro
      = library.cellMasterStorage().createCellMaster({.name = "MACRO", .type = LibraryCellMasterType::kBlock, .width = 600, .height = 300});
  ASSERT_TRUE(netlist.createInstance({.name = "fixed", .master = cell, .placement_status = DesignPlacementStatus::kFixed}));
  ASSERT_TRUE(netlist.createInstance({.name = "cover", .master = cell, .placement_status = DesignPlacementStatus::kCover}));
  ASSERT_TRUE(netlist.createInstance({.name = "block", .master = macro, .placement_status = DesignPlacementStatus::kPlaced}));
  ASSERT_TRUE(netlist.createInstance({.name = "unplaced", .master = cell}));
  EXPECT_FALSE(wrapper.queryInstOrientation("unplaced"));
  const auto full = wrapper.queryClockPlacementEnvironment();
  const auto compact = wrapper.queryClockPlacementEnvironment(true);
  ASSERT_TRUE(full);
  ASSERT_TRUE(compact);
  ASSERT_EQ(full->input_instance_names.size(), 12u);
  EXPECT_EQ(full->input_instance_names.back(), "unplaced");
  EXPECT_EQ(full->input_instance_names, compact->input_instance_names);
  ASSERT_EQ(full->placed_instances.size(), 11u);
  EXPECT_TRUE(full->footprints.empty());
  ASSERT_EQ(compact->footprints.size(), 11u);
  EXPECT_TRUE(compact->placed_instances.empty());
  for (std::size_t i = 0; i < full->placed_instances.size(); ++i) {
    const auto& instance = full->placed_instances[i];
    if (i < expected.size()) {
      EXPECT_EQ(instance.orientation, expected[i]);
      EXPECT_EQ(instance.bounds, i < 4 ? Bounds(800, 400, 1200, 1400) : Bounds(800, 400, 1800, 800));
    }
    EXPECT_EQ(instance.hard_obstacle, i >= expected.size());
    EXPECT_EQ(compact->footprints[i].bounds, instance.bounds);
    EXPECT_EQ(compact->footprints[i].hard_obstacle, instance.hard_obstacle);
  }
}

TEST_F(CtsEccdbPlacementTest, ReadsOriginalOrientationAndFenceDuringWritebackAndFrozenQueries)
{
  const auto fence = design.constraintStorage().createRegion({.name = "fence", .rectangles = {{100, 200, 500, 1200}}});
  ASSERT_TRUE(design.netlistStorage().createInstance({.name = "neighbor",
                                                      .master = cell,
                                                      .origin = {100, 200},
                                                      .orientation = DesignOrientation::kFS,
                                                      .placement_status = DesignPlacementStatus::kPlaced,
                                                      .flags = DesignInstanceFlag::kHasRegion,
                                                      .region = fence}));
  const auto check = [&]() {
    EXPECT_EQ(wrapper.queryInstOrientation("neighbor"), Orientation::kFS);
    EXPECT_EQ(wrapper.queryInstFenceRects("neighbor"), (std::vector<Bounds>{Bounds(100, 200, 500, 1200)}));
  };
  {
    const auto write = context.writeGuard();
    check();
  }
  {
    const auto freeze = context.freezeReads();
    check();
  }
}

TEST_F(CtsEccdbPlacementTest, PreservesBlockageKindsAndRejectsNonFiniteDensity)
{
  addRow();
  auto& constraints = design.constraintStorage();
  const auto layer = technology.createRoutingLayer(TechLayerInfo{.name = "M1"},
                                                   TechRoutingLayer{.direction = TechRoutingDirection::kHorizontal, .width = 100});
  const PlanarGeometry geometry{.rects = {{100, 200, 300, 1200}}};
  ASSERT_TRUE(constraints.createBlockage({.kind = DesignBlockageKind::kRouting,
                                          .flags = DesignBlockageFlag::kHasLayer,
                                          .layer = TechLayerId{layer.entity()},
                                          .geometry = geometry}));
  ASSERT_TRUE(constraints.createBlockage({.geometry = geometry}));
  ASSERT_TRUE(constraints.createBlockage({.flags = DesignBlockageFlag::kSoft, .geometry = geometry}));
  ASSERT_TRUE(constraints.createBlockage({.flags = DesignBlockageFlag::kHasPartial, .partial = 50, .geometry = geometry}));
  ASSERT_TRUE(constraints.createBlockage({.flags = DesignBlockageFlag::kHasPartial, .partial = 0, .geometry = geometry}));
  const auto env = wrapper.queryClockPlacementEnvironment();
  ASSERT_TRUE(env);
  ASSERT_EQ(env->blockages.size(), 4u);
  EXPECT_EQ(env->blockages.front().bounds, Bounds(100, 200, 300, 1200));
  EXPECT_FALSE(env->blockages[0].soft);
  EXPECT_FALSE(env->blockages[0].max_density);
  EXPECT_TRUE(env->blockages[1].soft);
  EXPECT_FALSE(env->blockages[1].max_density);
  EXPECT_EQ(env->blockages[2].max_density, 50);
  EXPECT_EQ(env->blockages[3].max_density, 0);

  const auto blockage_count = constraints.blockageCount();
  const DesignBlockage invalid{
      .flags = DesignBlockageFlag::kHasPartial, .partial = std::numeric_limits<double>::quiet_NaN(), .geometry = geometry};
  EXPECT_THROW(static_cast<void>(constraints.createBlockage(invalid)), std::invalid_argument);
  EXPECT_EQ(constraints.blockageCount(), blockage_count);
  EXPECT_TRUE(wrapper.queryClockPlacementEnvironment().has_value());
}

TEST_F(CtsEccdbPlacementTest, ReadsParsedFenceMembershipAndRejectsAmbiguousAssignments)
{
  auto folder = (std::filesystem::temp_directory_path() / "eccdb-cts-placement-XXXXXX").string();
  ASSERT_NE(mkdtemp(folder.data()), nullptr);
  const auto path = std::filesystem::path(folder) / "groups.def";
  {
    std::ofstream out(path);
    out << R"(VERSION 5.8 ;
DESIGN group_fence_design ;
UNITS DISTANCE MICRONS 1000 ;
DIEAREA ( 0 0 ) ( 5000 4000 ) ;
ROW ROW_0 CORE_200 100 200 N DO 20 BY 1 STEP 200 0 ;
REGIONS 3 ;
- blk_fence ( 200 200 ) ( 1000 1200 ) ( 200 1200 ) ( 600 1600 ) + TYPE FENCE ;
- guide ( 1500 200 ) ( 2000 1200 ) + TYPE GUIDE ;
- empty_fence ( 2100 200 ) ( 2400 1200 ) + TYPE FENCE ;
END REGIONS
COMPONENTS 5 ;
- direct CELL + REGION blk_fence ;
- both CELL + REGION blk_fence ;
- grouped CELL + PLACED ( 400 200 ) N ;
- guided CELL + REGION guide ;
- local CELL + REGION ( 2600 200 ) ( 3000 1200 ) ;
END COMPONENTS
GROUPS 1 ;
- g grouped both + REGION blk_fence ;
END GROUPS
END DESIGN
)";
  }
  EXPECT_NO_THROW(DefDesignImporter(design).import(path));
  std::filesystem::remove_all(folder);
  const auto env = wrapper.queryClockPlacementEnvironment();
  ASSERT_TRUE(env);
  ASSERT_EQ(env->fence_regions.size(), 2u);
  EXPECT_EQ(env->fence_regions[0].region_name, "blk_fence");
  EXPECT_EQ(env->fence_regions[0].inst_names, (std::vector<std::string>{"both", "direct", "grouped"}));
  EXPECT_TRUE(env->fence_regions[1].inst_names.empty());
  ASSERT_EQ(env->reserved_rects.size(), 3u);
  EXPECT_EQ(env->reserved_rects.back(), Bounds(2100, 200, 2400, 1200));
  const auto direct = wrapper.queryInstFenceRects("direct");
  ASSERT_TRUE(direct);
  EXPECT_EQ(*direct, (std::vector<Bounds>{Bounds(200, 200, 1000, 1200), Bounds(200, 1200, 600, 1600)}));
  EXPECT_EQ(wrapper.queryInstFenceRects("grouped"), direct);
  EXPECT_EQ(wrapper.queryInstFenceRects("both"), direct);
  EXPECT_EQ(wrapper.queryInstFenceRects("guided"), std::vector<Bounds>{});
  EXPECT_EQ(wrapper.queryInstFenceRects("local"), std::vector<Bounds>{});

  auto& constraints = design.constraintStorage();
  ASSERT_TRUE(constraints.createGroup({.name = "second",
                                       .flags = DesignGroupFlag::kHasRegion,
                                       .region = constraints.findRegion("empty_fence"),
                                       .instances = {design.netlistStorage().findInstance("direct")}}));
  EXPECT_FALSE(wrapper.queryInstFenceRects("direct"));
  EXPECT_EQ(wrapper.queryInstFenceRects("grouped"), direct);
}

}  // namespace
}  // namespace eccdb

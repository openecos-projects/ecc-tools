// ***************************************************************************************
// Copyright (c) 2023-2025 Peng Cheng Laboratory
// Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip
//
// iEDA is licensed under Mulan PSL v2.
// You can use this software according to the terms and conditions of the Mulan PSL v2.
// You may obtain a copy of Mulan PSL v2 at:
// http://license.coscl.org.cn/MulanPSL2
//
// THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
// EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT,
// MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
//
// See the Mulan PSL v2 for more details.
// ***************************************************************************************
/**
 * @file WrapperPlacementTest.cc
 * @brief Actual row/site, footprint, orientation and constraint value contracts.
 */
#include <gtest/gtest.h>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <limits>
#include <stdexcept>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include "data_manager/PhysicalFixture.hh"
#include "data_manager/io/Wrapper.hh"
#include "design/CellPlacement.hh"
#include "design/GeometryTransform.h"

namespace icts_test {
namespace {

class WrapperPlacementTestInterface : public testing::Test
{
 protected:
  auto SetUp() -> void override
  {
    _wrapper.init(_db.source());
    _site = _db.library().siteStorage().createSite({.name = "CORE_200", .width = 200, .height = 1000, .site_class = eccdb::LibrarySiteClass::kCore});
    _row = floorplan().createRow({.name = "ROW_0", .site = _site, .origin = {100, 200}, .repeat_count_x = 20, .step_x = 200});
    ASSERT_TRUE(_row);
    ASSERT_TRUE(floorplan().createRow(
        {.name = "ROW_1", .site = _site, .origin = {100, 1200}, .orientation = eccdb::DesignOrientation::kFS, .repeat_count_x = 20, .step_x = 200}));
  }

  auto floorplan() -> eccdb::DesignFloorplanStorage& { return _db.design().floorplanStorage(); }
  icts::test::PhysicalFixture _db{1000};
  icts::Wrapper _wrapper;
  eccdb::LibrarySiteId _site;
  eccdb::DesignRowId _row;
};

TEST_F(WrapperPlacementTestInterface, CopiesRealRowOriginPitchSiteAndOrientation)
{
  const auto environment = _wrapper.queryClockPlacementEnvironment();
  if (!environment.has_value()) {
    FAIL() << "Expected placement environment.";
  }
  ASSERT_EQ(environment->rows.size(), 2U);
  EXPECT_EQ(environment->core, icts::Rect<int>(100, 200, 4100, 2200));
  const auto& row = environment->rows[0];
  EXPECT_EQ(row.name, "ROW_0");
  EXPECT_EQ(row.site_name, "CORE_200");
  EXPECT_EQ(row.origin.get_x(), 100);
  EXPECT_EQ(row.origin.get_y(), 200);
  EXPECT_EQ(row.count_x, 20);
  EXPECT_EQ(row.count_y, 1);
  EXPECT_EQ(row.pitch_x_dbu, 200);
  EXPECT_EQ(row.pitch_y_dbu, 0);
  EXPECT_EQ(row.site_width_dbu, 200);
  EXPECT_EQ(row.site_height_dbu, 1000);
  EXPECT_EQ(row.orientation, icts::CellOrientation::kN);
  EXPECT_EQ(environment->rows[1].orientation, icts::CellOrientation::kFS);
  EXPECT_TRUE(environment->placed_instances.empty());
}

TEST_F(WrapperPlacementTestInterface, ReturnsCurrentOwnedValuesWithoutChangingTheDatabase)
{
  const auto before = _wrapper.queryClockPlacementEnvironment();
  if (!before.has_value()) {
    FAIL() << "Expected initial placement environment.";
  }
  auto row = floorplan().row(_row);
  row.origin = {300, 400};
  row.repeat_count_x = 16;
  floorplan().updateRow(_row, row);
  const auto after = _wrapper.queryClockPlacementEnvironment();
  if (!after.has_value()) {
    FAIL() << "Expected updated placement environment.";
  }
  EXPECT_EQ(after->rows[0].origin.get_x(), 300);
  EXPECT_EQ(after->rows[0].count_x, 16);
  EXPECT_EQ(before->rows[0].origin.get_x(), 100);
  EXPECT_EQ(before->rows[0].count_x, 20);
  EXPECT_EQ(floorplan().row(_row).repeat_count_x, 16);
  _wrapper.reset();
  EXPECT_FALSE(_wrapper.queryClockPlacementEnvironment().has_value());
  EXPECT_EQ(after->rows[0].origin.get_x(), 300);
}

TEST_F(WrapperPlacementTestInterface, PreservesActualPlacedFootprintsAndHardSoftPartialSemantics)
{
  const auto master = _db.master("CELL", 600, 800);
  const auto inst = _db.place("placed", master, 800, 400, eccdb::DesignPlacementStatus::kPlaced, eccdb::DesignOrientation::kW);
  ASSERT_TRUE(_db.place("unplaced", master, 0, 0, eccdb::DesignPlacementStatus::kUnplaced));
  auto& constraints = _db.design().constraintStorage();
  ASSERT_TRUE(constraints.createBlockage({.geometry = {.rects = {{100, 200, 500, 1200}}}}));
  ASSERT_TRUE(constraints.createBlockage({.flags = eccdb::DesignBlockageFlag::kSoft, .geometry = {.rects = {{500, 200, 700, 1200}}}}));
  ASSERT_TRUE(constraints.createBlockage({.flags = eccdb::DesignBlockageFlag::kHasPartial, .partial = 50, .geometry = {.rects = {{1700, 200, 2100, 1200}}}}));
  ASSERT_TRUE(constraints.createRegion({.name = "reserved", .type = eccdb::DesignRegionType::kFence, .rectangles = {{2100, 200, 2500, 1200}}}));
  ASSERT_TRUE(constraints.createRegion({.name = "guide", .type = eccdb::DesignRegionType::kGuide, .rectangles = {{2500, 200, 2900, 1200}}}));
  const auto environment = _wrapper.queryClockPlacementEnvironment();
  if (!environment.has_value()) {
    FAIL() << "Expected placement environment.";
  }
  ASSERT_EQ(environment->placed_instances.size(), 1U);
  EXPECT_EQ(environment->input_instance_names, (std::vector<std::string>{"placed", "unplaced"}));
  EXPECT_EQ(environment->placed_instances[0].name, "placed");
  EXPECT_EQ(environment->placed_instances[0].cell_master, "CELL");
  EXPECT_EQ(environment->placed_instances[0].origin.get_x(), 800);
  EXPECT_EQ(environment->placed_instances[0].origin.get_y(), 400);
  EXPECT_EQ(environment->placed_instances[0].orientation, icts::CellOrientation::kW);
  ASSERT_EQ(environment->reserved_rects.size(), 1U);
  EXPECT_EQ(environment->placed_instances[0].bounds, icts::Rect<int>(800, 400, 1600, 1000));
  EXPECT_EQ(environment->reserved_rects[0], icts::Rect<int>(2100, 200, 2500, 1200));
  ASSERT_EQ(environment->blockages.size(), 3U);
  EXPECT_FALSE(environment->blockages[0].soft);
  EXPECT_FALSE(environment->blockages[0].max_density.has_value());
  EXPECT_TRUE(environment->blockages[1].soft);
  EXPECT_FALSE(environment->blockages[1].max_density.has_value());
  const auto& partial_density = environment->blockages[2].max_density;
  if (!partial_density.has_value()) {
    FAIL() << "Expected max_density on partial blockage.";
  }
  EXPECT_DOUBLE_EQ(*partial_density, 50);
  EXPECT_EQ(_db.nets().instance(inst).placement_status, eccdb::DesignPlacementStatus::kPlaced);
  EXPECT_EQ(_db.nets().instance(inst).orientation, eccdb::DesignOrientation::kW);
}

TEST_F(WrapperPlacementTestInterface, RejectsMissingAndMalformedGridRatherThanInventingAPitch)
{
  icts::Wrapper missing;
  EXPECT_FALSE(missing.queryClockPlacementEnvironment().has_value());
  // Native storage rejects these malformed rows before the wrapper can consume them.
  auto row = floorplan().row(_row);
  row.step_x = 0;
  EXPECT_THROW(floorplan().updateRow(_row, row), std::invalid_argument);
  EXPECT_EQ(floorplan().row(_row).step_x, 200);
  row.step_x = 200;
  row.orientation = static_cast<eccdb::DesignOrientation>(255);
  EXPECT_THROW(floorplan().updateRow(_row, row), std::invalid_argument);
  EXPECT_EQ(floorplan().row(_row).orientation, eccdb::DesignOrientation::kN);
  auto site = _db.library().siteStorage().site(_site);
  site.width = 0;
  _db.library().siteStorage().updateSite(_site, site);
  EXPECT_FALSE(_wrapper.queryClockPlacementEnvironment().has_value());
  static_cast<void>(floorplan().replaceRows({}));
  EXPECT_FALSE(_wrapper.queryClockPlacementEnvironment().has_value());
}

TEST_F(WrapperPlacementTestInterface, OnlyOrdinaryPlacedCoreCellsAreDeferredToExternalLegalization)
{
  const auto core = _db.master("CORE", 200, 1000);
  const auto macro = _db.master("MACRO", 400, 1000, eccdb::LibraryCellMasterType::kBlock);
  ASSERT_TRUE(_db.place("movable", core, 100, 200));
  ASSERT_TRUE(_db.place("fixed", core, 100, 200, eccdb::DesignPlacementStatus::kFixed));
  ASSERT_TRUE(_db.place("macro", macro, 100, 200));
  const auto environment = _wrapper.queryClockPlacementEnvironment();
  if (!environment.has_value()) {
    FAIL() << "Expected an owned placement environment.";
    return;
  }
  ASSERT_EQ(environment->placed_instances.size(), 3U);
  EXPECT_FALSE(environment->placed_instances[0].hard_obstacle);
  EXPECT_TRUE(environment->placed_instances[1].hard_obstacle);
  EXPECT_TRUE(environment->placed_instances[2].hard_obstacle);
  EXPECT_EQ(_db.nets().instance(_db.nets().findInstance("movable")).placement_status, eccdb::DesignPlacementStatus::kPlaced);
}

TEST_F(WrapperPlacementTestInterface, RejectsMalformedPlacedFootprintAndPartialDensity)
{
  // A dangling master is rejected by storage. A live zero-size master
  // exercises the wrapper's malformed placed-footprint guard.
  EXPECT_THROW(static_cast<void>(_db.place("unresolved", {}, 0, 0, eccdb::DesignPlacementStatus::kFixed)), std::invalid_argument);
  const auto inst = _db.place("unresolved_placed", _db.master("invalid", 0, 0), 0, 0, eccdb::DesignPlacementStatus::kFixed);
  EXPECT_FALSE(_wrapper.queryClockPlacementEnvironment().has_value());
  auto unplaced = _db.nets().instance(inst);
  unplaced.placement_status = eccdb::DesignPlacementStatus::kUnplaced;
  _db.nets().updateInstance(inst, unplaced);
  ASSERT_TRUE(_wrapper.queryClockPlacementEnvironment().has_value());

  auto& constraints = _db.design().constraintStorage();
  const auto blockage_count = constraints.blockageCount();
  const eccdb::DesignBlockage invalid{
      .flags = eccdb::DesignBlockageFlag::kHasPartial, .partial = std::numeric_limits<double>::quiet_NaN(), .geometry = {.rects = {{100, 200, 500, 1200}}}};
  EXPECT_THROW(static_cast<void>(constraints.createBlockage(invalid)), std::invalid_argument);
  EXPECT_EQ(constraints.blockageCount(), blockage_count);
  EXPECT_TRUE(_wrapper.queryClockPlacementEnvironment().has_value());
}

TEST(ClockCellGeometryTest, AllEightTerminalTransformsMatchTheDatabaseConvention)
{
  using O = icts::CellOrientation;
  const icts::ClockCellGeometry geometry{.width_dbu = 1200,
                                         .height_dbu = 900,
                                         .input_offset_dbu = {135, 210},
                                         .output_offset_dbu = {817, 680},
                                         .site_name = {},
                                         .symmetry_x = true,
                                         .symmetry_y = true,
                                         .symmetry_r90 = true};
  for (const auto& [orientation, native] : {std::pair{O::kN, eccdb::DesignOrientation::kN},
                                            {O::kS, eccdb::DesignOrientation::kS},
                                            {O::kFN, eccdb::DesignOrientation::kFN},
                                            {O::kFS, eccdb::DesignOrientation::kFS},
                                            {O::kE, eccdb::DesignOrientation::kE},
                                            {O::kW, eccdb::DesignOrientation::kW},
                                            {O::kFE, eccdb::DesignOrientation::kFE},
                                            {O::kFW, eccdb::DesignOrientation::kFW}}) {
    const auto oriented = icts::OrientClockCellGeometry(geometry, orientation);
    if (!oriented.has_value()) {
      FAIL() << "Expected oriented clock cell geometry.";
    }
    for (const bool input : {true, false}) {
      const auto point = input ? geometry.input_offset_dbu : geometry.output_offset_dbu;
      const auto expected = eccdb::placeMasterPoint({point.get_x(), point.get_y()}, {}, native, geometry.width_dbu, geometry.height_dbu);
      const auto actual = input ? oriented->input_offset_dbu : oriented->output_offset_dbu;
      EXPECT_EQ(actual.get_x(), expected.x);
      EXPECT_EQ(actual.get_y(), expected.y);
    }
    const bool swaps_axes = orientation == O::kE || orientation == O::kW || orientation == O::kFE || orientation == O::kFW;
    EXPECT_EQ(oriented->width_dbu, swaps_axes ? 900 : 1200);
    EXPECT_EQ(oriented->height_dbu, swaps_axes ? 1200 : 900);
  }
}

TEST(ClockCellGeometryTest, RespectsMasterSymmetryAndRejectsUnrepresentableOffsets)
{
  using O = icts::CellOrientation;
  icts::ClockCellGeometry geometry{.width_dbu = 1200, .height_dbu = 900, .input_offset_dbu = {135, 210}, .output_offset_dbu = {817, 680}, .site_name = {}};
  EXPECT_TRUE(icts::OrientClockCellGeometry(geometry, O::kN).has_value());
  EXPECT_FALSE(icts::OrientClockCellGeometry(geometry, O::kFS).has_value());
  EXPECT_FALSE(icts::OrientClockCellGeometry(geometry, O::kS).has_value());
  geometry.symmetry_x = true;
  EXPECT_TRUE(icts::OrientClockCellGeometry(geometry, O::kFS).has_value());
  EXPECT_FALSE(icts::OrientClockCellGeometry(geometry, O::kFN).has_value());
  geometry.symmetry_y = true;
  EXPECT_TRUE(icts::OrientClockCellGeometry(geometry, O::kS).has_value());
  EXPECT_FALSE(icts::OrientClockCellGeometry(geometry, O::kE).has_value());
  geometry.symmetry_r90 = true;
  EXPECT_TRUE(icts::OrientClockCellGeometry(geometry, O::kFE).has_value());
  geometry.input_offset_dbu.set_x(std::numeric_limits<int>::min());
  EXPECT_FALSE(icts::OrientClockCellGeometry(geometry, O::kFN).has_value());
}

TEST_F(WrapperPlacementTestInterface, ExtractsFenceRegionsAndInstFenceMembershipFromRegionAndGroup)
{
  auto& constraints = _db.design().constraintStorage();
  const auto fence = constraints.createRegion(
      {.name = "blk_fence", .type = eccdb::DesignRegionType::kFence, .rectangles = {{200, 200, 1000, 1200}, {200, 1200, 600, 1600}}});
  ASSERT_TRUE(fence);
  const auto master = _db.master("CELL", 200, 200);
  ASSERT_TRUE(_db.nets().createInstance({.name = "direct_fenced", .master = master, .flags = eccdb::DesignInstanceFlag::kHasRegion, .region = fence}));
  const auto group_inst = _db.nets().createInstance({.name = "group_fenced", .master = master});
  ASSERT_TRUE(constraints.createGroup({.name = "fence_group", .flags = eccdb::DesignGroupFlag::kHasRegion, .region = fence, .instances = {group_inst}}));
  ASSERT_TRUE(_db.nets().createInstance({.name = "free_inst", .master = master}));

  const auto env = _wrapper.queryClockPlacementEnvironment();
  ASSERT_TRUE(env.has_value());
  ASSERT_EQ(env->fence_regions.size(), 1U);
  EXPECT_EQ(env->fence_regions.front().region_name, "blk_fence");
  EXPECT_EQ(env->fence_regions.front().rects.size(), 2U);
  EXPECT_EQ(env->fence_regions.front().inst_names, (std::vector<std::string>{"direct_fenced", "group_fenced"}));
  EXPECT_EQ(env->reserved_rects.size(), 2U);

  const auto direct_rects = _wrapper.queryInstFenceRects("direct_fenced");
  ASSERT_TRUE(direct_rects.has_value());
  EXPECT_EQ(direct_rects->size(), 2U);

  const auto group_rects = _wrapper.queryInstFenceRects("group_fenced");
  ASSERT_TRUE(group_rects.has_value());
  EXPECT_EQ(group_rects->size(), 2U);

  const auto free_rects = _wrapper.queryInstFenceRects("free_inst");
  ASSERT_TRUE(free_rects.has_value());
  EXPECT_TRUE(free_rects->empty());
}

TEST_F(WrapperPlacementTestInterface, ExtractsGroupFenceMembershipFromParsedDefGroups)
{
  auto pattern = (std::filesystem::temp_directory_path() / "icts-fence-XXXXXX").string();
  ASSERT_NE(mkdtemp(pattern.data()), nullptr);
  struct TemporaryDirectory
  {
    std::filesystem::path path;
    ~TemporaryDirectory()
    {
      std::error_code ec;
      std::filesystem::remove_all(path, ec);
    }
  } directory{pattern};
  const auto def_path = directory.path / "design.def";
  const auto lef_path = directory.path / "library.lef";
  std::ofstream(lef_path) << R"(VERSION 5.8 ;
UNITS
  DATABASE MICRONS 1000 ;
END UNITS
SITE CORE_200
  CLASS CORE ;
  SIZE 0.2 BY 1 ;
END CORE_200
MACRO CELL
  CLASS CORE ;
  SIZE 0.2 BY 0.2 ;
END CELL
END LIBRARY
)";
  {
    std::ofstream def_file(def_path);
    def_file << "VERSION 5.8 ;\n"
                "DESIGN group_fence_design ;\n"
                "UNITS DISTANCE MICRONS 1000 ;\n"
                "DIEAREA ( 0 0 ) ( 4000 4000 ) ;\n"
                "ROW ROW_0 CORE_200 100 200 N DO 20 BY 1 STEP 200 0 ;\n"
                "ROW ROW_1 CORE_200 100 1200 FS DO 20 BY 1 STEP 200 0 ;\n"
                "REGIONS 1 ;\n"
                "- blk_fence ( 200 200 ) ( 1000 1200 ) + TYPE FENCE ;\n"
                "END REGIONS\n"
                "COMPONENTS 2 ;\n"
                "- u_mux CELL + PLACED ( 400 400 ) N ;\n"
                "- u_free CELL + PLACED ( 2000 2000 ) N ;\n"
                "END COMPONENTS\n"
                "GROUPS 1 ;\n"
                "- g u_mux + REGION blk_fence ;\n"
                "END GROUPS\n"
                "END DESIGN\n";
  }

  ASSERT_TRUE(_db.load({lef_path}, def_path));
  icts::Wrapper def_wrapper;
  def_wrapper.init(_db.source());

  const auto env = def_wrapper.queryClockPlacementEnvironment();
  ASSERT_TRUE(env.has_value());
  ASSERT_EQ(env->fence_regions.size(), 1U);
  EXPECT_EQ(env->fence_regions.front().inst_names, (std::vector<std::string>{"u_mux"}));

  const auto mux_fence = def_wrapper.queryInstFenceRects("u_mux");
  ASSERT_TRUE(mux_fence.has_value());
  ASSERT_EQ(mux_fence->size(), 1U);
  EXPECT_EQ(mux_fence->front(), (icts::Rect<int>{200, 200, 1000, 1200}));

  const auto free_fence = def_wrapper.queryInstFenceRects("u_free");
  ASSERT_TRUE(free_fence.has_value());
  EXPECT_TRUE(free_fence->empty());
}

}  // namespace
}  // namespace icts_test

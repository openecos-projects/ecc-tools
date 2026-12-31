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

#include <filesystem>
#include <fstream>
#include <limits>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include "IdbBlockages.h"
#include "IdbCellMaster.h"
#include "IdbDesign.h"
#include "IdbGroup.h"
#include "IdbHalo.h"
#include "IdbInstance.h"
#include "IdbLayout.h"
#include "IdbOrientTransform.h"
#include "IdbRegion.h"
#include "IdbRow.h"
#include "IdbSite.h"
#include "data_manager/io/Wrapper.hh"
#include "def_read.h"
#include "def_service.h"
#include "design/CellPlacement.hh"

namespace icts_test {
namespace {

class WrapperPlacementTestInterface : public testing::Test
{
 protected:
  WrapperPlacementTestInterface() : _design(&_layout) {}

  auto SetUp() -> void override
  {
    _wrapper.set_idb_layout(&_layout);
    _wrapper.set_idb_design(&_design);
    auto* site = _layout.get_sites()->add_site_list("CORE_200");
    site->set_type_core();
    site->set_width(200);
    site->set_height(1000);
    _row = _layout.get_rows()->createRow("ROW_0", site, 100, 200, idb::IdbOrient::kN_R0, 20, 1, 200, 0);
    ASSERT_NE(_row, nullptr);
    ASSERT_NE(_layout.get_rows()->createRow("ROW_1", site, 100, 1200, idb::IdbOrient::kFS_MX, 20, 1, 200, 0), nullptr);
  }

  idb::IdbLayout _layout;
  idb::IdbDesign _design;
  icts::Wrapper _wrapper;
  idb::IdbRow* _row = nullptr;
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
  _row->set_original_coordinate(300, 400);
  _row->set_row_num_x(16);
  _row->set_bounding_box();
  const auto after = _wrapper.queryClockPlacementEnvironment();
  if (!after.has_value()) {
    FAIL() << "Expected updated placement environment.";
  }
  EXPECT_EQ(after->rows[0].origin.get_x(), 300);
  EXPECT_EQ(after->rows[0].count_x, 16);
  EXPECT_EQ(before->rows[0].origin.get_x(), 100);
  EXPECT_EQ(before->rows[0].count_x, 20);
  EXPECT_EQ(_row->get_row_num_x(), 16);
  _wrapper.reset();
  EXPECT_FALSE(_wrapper.queryClockPlacementEnvironment().has_value());
  EXPECT_EQ(after->rows[0].origin.get_x(), 300);
}

TEST_F(WrapperPlacementTestInterface, PreservesActualPlacedFootprintsAndHardSoftPartialSemantics)
{
  auto* master = _layout.get_cell_master_list()->set_cell_master("CELL");
  master->set_width(600);
  master->set_height(800);
  auto* inst = _design.get_instance_list()->add_instance("placed");
  inst->set_cell_master(master);
  inst->set_orient(idb::IdbOrient::kW_R90);
  inst->set_status(idb::IdbPlacementStatus::kPlaced);
  inst->set_coodinate(800, 400, false);
  auto* unplaced = _design.get_instance_list()->add_instance("unplaced");
  unplaced->set_cell_master(master);
  unplaced->set_status(idb::IdbPlacementStatus::kUnplaced);
  auto* hard = _design.get_blockage_list()->add_blockage_placement();
  hard->add_rect(100, 200, 500, 1200);
  auto* soft = _design.get_blockage_list()->add_blockage_placement();
  soft->set_soft(true);
  soft->add_rect(500, 200, 700, 1200);
  auto* partial = _design.get_blockage_list()->add_blockage_placement();
  partial->set_fills(true);
  partial->set_max_density(50);
  partial->add_rect(1700, 200, 2100, 1200);
  auto* fence = _design.get_region_list()->add_region("reserved");
  fence->set_type(idb::IdbRegionType::kFence);
  fence->add_boundary(2100, 200, 2500, 1200);
  auto* guide = _design.get_region_list()->add_region("guide");
  guide->set_type(idb::IdbRegionType::kGuide);
  guide->add_boundary(2500, 200, 2900, 1200);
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
  auto* actual = inst->get_bounding_box();
  EXPECT_EQ(environment->placed_instances[0].bounds, icts::Rect<int>(actual->get_low_x(), actual->get_low_y(), actual->get_high_x(), actual->get_high_y()));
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
  EXPECT_EQ(inst->get_status(), idb::IdbPlacementStatus::kPlaced);
  EXPECT_EQ(inst->get_orient(), idb::IdbOrient::kW_R90);
}

TEST_F(WrapperPlacementTestInterface, RejectsMissingAndMalformedGridRatherThanInventingAPitch)
{
  icts::Wrapper missing;
  EXPECT_FALSE(missing.queryClockPlacementEnvironment().has_value());
  _row->set_step_x(0);
  EXPECT_FALSE(_wrapper.queryClockPlacementEnvironment().has_value());
  _row->set_step_x(200);
  _row->set_orient(idb::IdbOrient::kNone);
  EXPECT_FALSE(_wrapper.queryClockPlacementEnvironment().has_value());
  _row->set_orient(idb::IdbOrient::kN_R0);
  _row->get_site()->set_width(0);
  EXPECT_FALSE(_wrapper.queryClockPlacementEnvironment().has_value());
  _layout.get_rows()->reset();
  EXPECT_FALSE(_wrapper.queryClockPlacementEnvironment().has_value());
}

TEST_F(WrapperPlacementTestInterface, OnlyOrdinaryPlacedCoreCellsAreDeferredToExternalLegalization)
{
  auto* core = _layout.get_cell_master_list()->set_cell_master("CORE");
  core->set_type(idb::CellMasterType::kCore);
  core->set_width(200);
  core->set_height(1000);
  auto* macro = _layout.get_cell_master_list()->set_cell_master("MACRO");
  macro->set_type(idb::CellMasterType::kBlock);
  macro->set_width(400);
  macro->set_height(1000);
  for (const auto& [name, master, status] :
       {std::tuple{"movable", core, idb::IdbPlacementStatus::kPlaced}, std::tuple{"fixed", core, idb::IdbPlacementStatus::kFixed},
        std::tuple{"macro", macro, idb::IdbPlacementStatus::kPlaced}}) {
    auto* inst = _design.get_instance_list()->add_instance(name);
    inst->set_cell_master(master);
    ASSERT_TRUE(_design.placeInstance(name, 100, 200, idb::IdbOrient::kN_R0, status));
  }
  const auto environment = _wrapper.queryClockPlacementEnvironment();
  if (!environment.has_value()) {
    FAIL() << "Expected an owned placement environment.";
    return;
  }
  ASSERT_EQ(environment->placed_instances.size(), 3U);
  EXPECT_FALSE(environment->placed_instances[0].hard_obstacle);
  EXPECT_TRUE(environment->placed_instances[1].hard_obstacle);
  EXPECT_TRUE(environment->placed_instances[2].hard_obstacle);
  EXPECT_EQ(_design.get_instance_list()->find_instance("movable")->get_status(), idb::IdbPlacementStatus::kPlaced);
}

TEST_F(WrapperPlacementTestInterface, RejectsMalformedPlacedFootprintAndPartialDensity)
{
  auto* inst = _design.get_instance_list()->add_instance("unresolved_placed");
  inst->set_status(idb::IdbPlacementStatus::kFixed);
  EXPECT_FALSE(_wrapper.queryClockPlacementEnvironment().has_value());
  inst->set_status(idb::IdbPlacementStatus::kUnplaced);
  auto* partial = _design.get_blockage_list()->add_blockage_placement();
  partial->set_fills(true);
  partial->set_max_density(std::numeric_limits<double>::quiet_NaN());
  partial->add_rect(100, 200, 500, 1200);
  EXPECT_FALSE(_wrapper.queryClockPlacementEnvironment().has_value());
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
  for (const auto& [orientation, native] : {std::pair{O::kN, idb::IdbOrient::kN_R0},
                                            {O::kS, idb::IdbOrient::kS_R180},
                                            {O::kFN, idb::IdbOrient::kFN_MY},
                                            {O::kFS, idb::IdbOrient::kFS_MX},
                                            {O::kE, idb::IdbOrient::kE_R270},
                                            {O::kW, idb::IdbOrient::kW_R90},
                                            {O::kFE, idb::IdbOrient::kFE_MY90},
                                            {O::kFW, idb::IdbOrient::kFW_MX90}}) {
    const auto oriented = icts::OrientClockCellGeometry(geometry, orientation);
    if (!oriented.has_value()) {
      FAIL() << "Expected oriented clock cell geometry.";
    }
    idb::IdbCoordinate<int32_t> origin(0, 0);
    idb::IdbOrientTransform transform(native, &origin, geometry.width_dbu, geometry.height_dbu);
    for (const bool input : {true, false}) {
      const auto point = input ? geometry.input_offset_dbu : geometry.output_offset_dbu;
      idb::IdbCoordinate<int32_t> expected(point.get_x(), point.get_y());
      ASSERT_TRUE(transform.transformCoordinate(&expected));
      const auto actual = input ? oriented->input_offset_dbu : oriented->output_offset_dbu;
      EXPECT_EQ(actual.get_x(), expected.get_x());
      EXPECT_EQ(actual.get_y(), expected.get_y());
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
  auto* fence = _design.get_region_list()->add_region("blk_fence");
  ASSERT_NE(fence, nullptr);
  fence->set_type(idb::IdbRegionType::kFence);
  fence->add_boundary(200, 200, 1000, 1200);
  fence->add_boundary(200, 1200, 600, 1600);

  auto* master = _layout.get_cell_master_list()->set_cell_master("CELL");
  master->set_type(idb::CellMasterType::kCore);
  master->set_width(200);
  master->set_height(200);
  auto* direct_inst = _design.get_instance_list()->add_instance("direct_fenced");
  direct_inst->set_cell_master(master);
  direct_inst->set_region(fence);
  fence->add_instance(direct_inst);

  auto* group_inst = _design.get_instance_list()->add_instance("group_fenced");
  group_inst->set_cell_master(master);
  auto* group = _design.get_group_list()->add_group("fence_group");
  ASSERT_NE(group, nullptr);
  group->set_region(fence);
  group->add_instance(group_inst);

  auto* free_inst = _design.get_instance_list()->add_instance("free_inst");
  free_inst->set_cell_master(master);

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
  auto* master = _layout.get_cell_master_list()->set_cell_master("CELL");
  master->set_type(idb::CellMasterType::kCore);
  master->set_width(200);
  master->set_height(200);

  const auto def_path = std::filesystem::temp_directory_path() / "icts_wrapper_group_fence_test.def";
  {
    std::ofstream def_file(def_path);
    def_file << "VERSION 5.8 ;\n"
                "DESIGN group_fence_design ;\n"
                "UNITS DISTANCE MICRONS 1000 ;\n"
                "DIEAREA ( 0 0 ) ( 4000 4000 ) ;\n"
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

  idb::IdbDefService parsed_def(&_layout);
  idb::DefRead reader(&parsed_def);
  const bool ok = reader.createDb(def_path.c_str());
  std::filesystem::remove(def_path);
  ASSERT_TRUE(ok);

  icts::Wrapper def_wrapper;
  def_wrapper.set_idb_layout(&_layout);
  def_wrapper.set_idb_design(parsed_def.get_design());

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

TEST_F(WrapperPlacementTestInterface, ExtractsMacroPlacementHalosFromIdbAndParsedDef)
{
  auto* macro = _layout.get_cell_master_list()->set_cell_master("SRAM_BLK");
  macro->set_type(idb::CellMasterType::kBlock);
  macro->set_width(800);
  macro->set_height(600);

  auto* hard_inst = _design.get_instance_list()->add_instance("u_sram_hard");
  hard_inst->set_cell_master(macro);
  hard_inst->set_orient(idb::IdbOrient::kN_R0);
  hard_inst->set_status(idb::IdbPlacementStatus::kFixed);
  hard_inst->set_coodinate(1000, 600, false);
  hard_inst->set_bounding_box();
  auto* hard_halo = hard_inst->set_halo();
  ASSERT_NE(hard_halo, nullptr);
  hard_halo->set_soft(false);
  hard_halo->set_extend_lef(200);
  hard_halo->set_extend_bottom(100);
  hard_halo->set_extend_right(300);
  hard_halo->set_extend_top(400);

  auto* soft_inst = _design.get_instance_list()->add_instance("u_sram_soft");
  soft_inst->set_cell_master(macro);
  soft_inst->set_orient(idb::IdbOrient::kN_R0);
  soft_inst->set_status(idb::IdbPlacementStatus::kFixed);
  soft_inst->set_coodinate(2600, 600, false);
  soft_inst->set_bounding_box();
  auto* soft_halo = soft_inst->set_halo();
  ASSERT_NE(soft_halo, nullptr);
  soft_halo->set_soft(true);
  soft_halo->set_extend_lef(100);
  soft_halo->set_extend_bottom(100);
  soft_halo->set_extend_right(100);
  soft_halo->set_extend_top(100);

  for (const bool footprints_only : {false, true}) {
    const auto env = _wrapper.queryClockPlacementEnvironment(footprints_only);
    ASSERT_TRUE(env.has_value());
    if (footprints_only) {
      ASSERT_EQ(env->footprints.size(), 2U);
      EXPECT_EQ(env->footprints[0].bounds, (icts::Rect<int>{1000, 600, 1800, 1200}));
    } else {
      ASSERT_EQ(env->placed_instances.size(), 2U);
      EXPECT_EQ(env->placed_instances[0].bounds, (icts::Rect<int>{1000, 600, 1800, 1200}));
    }
    ASSERT_EQ(env->blockages.size(), 2U);
    EXPECT_EQ(env->blockages[0].bounds, (icts::Rect<int>{800, 500, 2100, 1600}));
    EXPECT_FALSE(env->blockages[0].soft);
    EXPECT_FALSE(env->blockages[0].max_density.has_value());
    EXPECT_EQ(env->blockages[1].bounds, (icts::Rect<int>{2500, 500, 3500, 1300}));
    EXPECT_TRUE(env->blockages[1].soft);
    EXPECT_FALSE(env->blockages[1].max_density.has_value());
  }

  const auto def_path = std::filesystem::temp_directory_path() / "icts_wrapper_macro_halo_test.def";
  {
    std::ofstream def_file(def_path);
    def_file << "VERSION 5.8 ;\n"
                "DESIGN macro_halo_design ;\n"
                "UNITS DISTANCE MICRONS 1000 ;\n"
                "DIEAREA ( 0 0 ) ( 4200 2400 ) ;\n"
                "COMPONENTS 2 ;\n"
                "- u_sram_hard SRAM_BLK + FIXED ( 1000 600 ) N + HALO 200 100 300 400 ;\n"
                "- u_sram_soft SRAM_BLK + FIXED ( 2600 600 ) N + HALO SOFT 100 100 100 100 ;\n"
                "END COMPONENTS\n"
                "END DESIGN\n";
  }

  idb::IdbDefService parsed_def(&_layout);
  idb::DefRead reader(&parsed_def);
  const bool ok = reader.createDb(def_path.c_str());
  std::filesystem::remove(def_path);
  ASSERT_TRUE(ok);

  icts::Wrapper def_wrapper;
  def_wrapper.set_idb_layout(&_layout);
  def_wrapper.set_idb_design(parsed_def.get_design());

  const auto def_env = def_wrapper.queryClockPlacementEnvironment();
  ASSERT_TRUE(def_env.has_value());
  ASSERT_EQ(def_env->blockages.size(), 2U);
  EXPECT_EQ(def_env->blockages[0].bounds, (icts::Rect<int>{800, 500, 2100, 1600}));
  EXPECT_FALSE(def_env->blockages[0].soft);
  EXPECT_EQ(def_env->blockages[1].bounds, (icts::Rect<int>{2500, 500, 3500, 1300}));
  EXPECT_TRUE(def_env->blockages[1].soft);
}

}  // namespace
}  // namespace icts_test

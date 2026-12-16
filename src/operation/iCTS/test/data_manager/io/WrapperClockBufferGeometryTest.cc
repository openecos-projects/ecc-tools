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
// See the Mulan PSL v2 for more details.
// ***************************************************************************************
/**
 * @file WrapperClockBufferGeometryTest.cc
 * @brief Physical pin geometry must remain distinct from an inserted instance origin.
 */

#include <gtest/gtest.h>

#include <cstdint>
#include <limits>
#include <string>

#include "IdbCellMaster.h"
#include "IdbDie.h"
#include "IdbLayout.h"
#include "IdbTerm.h"
#include "data_manager/io/Wrapper.hh"

namespace icts_test {
namespace {

class WrapperClockBufferGeometryTestInterface : public testing::Test
{
 protected:
  auto SetUp() -> void override
  {
    _wrapper.set_idb_layout(&_layout);
    _master = _layout.get_cell_master_list()->set_cell_master("BUF");
    ASSERT_NE(_master, nullptr);
    _master->set_width(1200);
    _master->set_height(900);
    _input = makePhysicalTerm("A", idb::IdbConnectDirection::kInput, 135, 210);
    _output = makePhysicalTerm("Y", idb::IdbConnectDirection::kOutput, 817, 680);
  }

  auto makePhysicalTerm(const std::string& name, idb::IdbConnectDirection direction, int32_t x, int32_t y) -> idb::IdbTerm*
  {
    auto* term = _master->add_term(name);
    term->set_direction(direction);
    term->set_average_position(x, y);
    term->set_bounding_box(x - 20, y - 20, x + 20, y + 20);
    term->add_port()->add_layer_shape()->add_rect(x - 20, y - 20, x + 20, y + 20);
    return term;
  }

  idb::IdbLayout _layout;
  icts::Wrapper _wrapper;
  idb::IdbCellMaster* _master = nullptr;
  idb::IdbTerm* _input = nullptr;
  idb::IdbTerm* _output = nullptr;
};

TEST_F(WrapperClockBufferGeometryTestInterface, KeepsDistinctPhysicalTerminalOffsets)
{
  const auto geometry = _wrapper.queryClockBufferGeometry("BUF", "A", "Y");
  if (!geometry.has_value()) {
    FAIL() << "Expected BUF clock buffer geometry.";
  }
  EXPECT_EQ(geometry->width_dbu, 1200);
  EXPECT_EQ(geometry->height_dbu, 900);
  EXPECT_EQ(geometry->input_offset_dbu.get_x(), 135);
  EXPECT_EQ(geometry->input_offset_dbu.get_y(), 210);
  EXPECT_EQ(geometry->output_offset_dbu.get_x(), 817);
  EXPECT_EQ(geometry->output_offset_dbu.get_y(), 680);
  EXPECT_EQ(_master->get_term_list().size(), 2U);
  EXPECT_EQ(_input->get_average_position().get_x(), 135);
  EXPECT_EQ(_output->get_average_position().get_x(), 817);
}

TEST_F(WrapperClockBufferGeometryTestInterface, RejectsUnresolvedNamesDirectionsAndFootprint)
{
  icts::Wrapper unavailable;
  EXPECT_FALSE(unavailable.queryClockBufferGeometry("BUF", "A", "Y").has_value());
  EXPECT_FALSE(_wrapper.queryClockBufferGeometry("unknown", "A", "Y").has_value());
  EXPECT_FALSE(_wrapper.queryClockBufferGeometry("BUF", "missing", "Y").has_value());
  EXPECT_FALSE(_wrapper.queryClockBufferGeometry("BUF", "A", "missing").has_value());
  EXPECT_FALSE(_wrapper.queryClockBufferGeometry("BUF", "A", "A").has_value());
  EXPECT_FALSE(_wrapper.queryClockBufferGeometry("BUF", "Y", "A").has_value());
  _master->set_width(0);
  EXPECT_FALSE(_wrapper.queryClockBufferGeometry("BUF", "A", "Y").has_value());
}

TEST_F(WrapperClockBufferGeometryTestInterface, DoesNotFabricateOffsetsForEmptyPhysicalPorts)
{
  _input->clear_port_list();
  EXPECT_FALSE(_wrapper.queryClockBufferGeometry("BUF", "A", "Y").has_value());
  auto* port = _input->add_port();
  EXPECT_FALSE(_wrapper.queryClockBufferGeometry("BUF", "A", "Y").has_value());
  port->add_layer_shape()->add_rect(115, 190, 155, 230);
  EXPECT_TRUE(_wrapper.queryClockBufferGeometry("BUF", "A", "Y").has_value());
}

TEST_F(WrapperClockBufferGeometryTestInterface, RejectsAverageOutsidePhysicalBounds)
{
  _input->set_average_position(9000, 9000);
  EXPECT_FALSE(_wrapper.queryClockBufferGeometry("BUF", "A", "Y").has_value());
}

TEST_F(WrapperClockBufferGeometryTestInterface, AcceptsARealZeroOffsetWithPhysicalGeometry)
{
  _input->set_average_position(0, 0);
  _input->set_bounding_box(-20, -20, 20, 20);
  _input->get_port_list().front()->get_layer_shape().front()->get_rect_list().front()->set_rect(-20, -20, 20, 20);
  const auto geometry = _wrapper.queryClockBufferGeometry("BUF", "A", "Y");
  if (!geometry.has_value()) {
    FAIL() << "Expected BUF clock buffer geometry with zero offset.";
  }
  EXPECT_EQ(geometry->input_offset_dbu.get_x(), 0);
  EXPECT_EQ(geometry->input_offset_dbu.get_y(), 0);
}

TEST_F(WrapperClockBufferGeometryTestInterface, ReadsCurrentPhysicalMasterAndReturnsOwnedValues)
{
  const auto before = _wrapper.queryClockBufferGeometry("BUF", "A", "Y");
  if (!before.has_value()) {
    FAIL() << "Expected initial BUF clock buffer geometry.";
  }
  _master->set_width(1600);
  _input->set_average_position(245, 335);
  _input->set_bounding_box(225, 315, 265, 355);
  _input->get_port_list().front()->get_layer_shape().front()->get_rect_list().front()->set_rect(225, 315, 265, 355);
  const auto after = _wrapper.queryClockBufferGeometry("BUF", "A", "Y");
  if (!after.has_value()) {
    FAIL() << "Expected updated BUF clock buffer geometry.";
  }
  EXPECT_EQ(after->width_dbu, 1600);
  EXPECT_EQ(after->input_offset_dbu.get_x(), 245);
  EXPECT_EQ(after->input_offset_dbu.get_y(), 335);
  EXPECT_EQ(before->width_dbu, 1200);
  EXPECT_EQ(before->input_offset_dbu.get_x(), 135);
  _wrapper.reset();
  EXPECT_FALSE(_wrapper.queryClockBufferGeometry("BUF", "A", "Y").has_value());
  EXPECT_EQ(after->input_offset_dbu.get_x(), 245);
}

TEST(ClockCellCoreGeometryTest, IncludesTheCompleteFootprintAndBothExternalTerminalOffsets)
{
  const icts::ClockCellGeometry geometry{.width_dbu = 20, .height_dbu = 10, .input_offset_dbu = {-3, 4}, .output_offset_dbu = {25, 14}, .site_name = {}};
  const icts::Rect<int> core(100, 200, 150, 240);
  const auto bounds = icts::ClockCellOriginBounds(geometry, core);
  if (!bounds.has_value()) {
    FAIL() << "Expected valid origin bounds.";
  }
  EXPECT_EQ(*bounds, icts::Rect<int>(103, 200, 125, 226));
  EXPECT_TRUE(icts::ClockCellFitsCore(geometry, core, {103, 200}));
  EXPECT_TRUE(icts::ClockCellFitsCore(geometry, core, {125, 226}));
  EXPECT_FALSE(icts::ClockCellFitsCore(geometry, core, {102, 200}));
  EXPECT_FALSE(icts::ClockCellFitsCore(geometry, core, {125, 227}));
  EXPECT_FALSE(icts::ClockCellFitsCore(geometry, core, {126, 200}));
  // Pin locations alone do not prove that a wider physical cell fits.
  const icts::ClockCellGeometry wide{.width_dbu = 60, .height_dbu = 10, .input_offset_dbu = {1, 1}, .output_offset_dbu = {2, 2}, .site_name = {}};
  EXPECT_FALSE(icts::ClockCellOriginBounds(wide, core).has_value());
}

TEST(ClockCellCoreGeometryTest, RejectsEmptyGeometryAndHandlesIntLimitsWithoutOverflow)
{
  icts::ClockCellGeometry geometry{.width_dbu = 20, .height_dbu = 10, .input_offset_dbu = {0, 0}, .output_offset_dbu = {20, 10}, .site_name = {}};
  EXPECT_EQ(icts::ClockCellOriginBounds(geometry, {0, 0, 20, 10}), icts::Rect<int>(0, 0, 0, 0));
  EXPECT_FALSE(icts::ClockCellOriginBounds(geometry, {0, 0, 19, 10}).has_value());
  EXPECT_FALSE(icts::ClockCellFitsCore(geometry, {-100, -100, 100, 100}, {-1, 0}));
  const auto max = std::numeric_limits<int>::max();
  EXPECT_TRUE(icts::ClockCellFitsCore(geometry, {0, 0, max, max}, {max - 20, max - 10}));
  EXPECT_FALSE(icts::ClockCellFitsCore(geometry, {0, 0, max, max}, {max - 19, max - 10}));
  geometry.input_offset_dbu = {std::numeric_limits<int>::min(), 0};
  EXPECT_FALSE(icts::ClockCellOriginBounds(geometry, {0, 0, max, max}).has_value());
  geometry.input_offset_dbu = {0, 0};
  geometry.width_dbu = 0;
  EXPECT_FALSE(icts::ClockCellOriginBounds(geometry, {0, 0, max, max}).has_value());
}

TEST(ClockCellCoreGeometryTest, OriginRegionMatchesIndependentCornerAndTerminalChecks)
{
  const icts::Rect<int> core(-2, 1, 12, 13);
  for (const int input : {-3, 0, 3, 9}) {
    for (const int output : {-2, 0, 6, 11}) {
      const icts::ClockCellGeometry geometry{
          .width_dbu = 6, .height_dbu = 4, .input_offset_dbu = {input, 2}, .output_offset_dbu = {output, 5}, .site_name = {}};
      const auto bounds = icts::ClockCellOriginBounds(geometry, core);
      for (int x = -4; x <= 15; ++x) {
        for (int y = -2; y <= 15; ++y) {
          const auto allowed = [&](int px, int py) -> bool { return px >= 0 && py >= 0 && core.contains({px, py}); };
          const bool expected = allowed(x, y) && allowed(x + 6, y + 4) && allowed(x + input, y + 2) && allowed(x + output, y + 5);
          EXPECT_EQ(bounds.has_value() && bounds->contains({x, y}), expected) << input << "," << output << " at " << x << "," << y;
        }
      }
    }
  }
}

}  // namespace
}  // namespace icts_test

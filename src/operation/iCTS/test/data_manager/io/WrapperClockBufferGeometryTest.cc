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

#include "data_manager/PhysicalFixture.hh"
#include "data_manager/io/CtsGeometrySource.hh"
#include "data_manager/io/Wrapper.hh"

namespace icts_test {
namespace {

class WrapperClockBufferGeometryTestInterface : public testing::Test
{
 protected:
  auto SetUp() -> void override
  {
    _layer = db.layer("M1", {.width = 100});
    _master = db.master("BUF", 1200, 900);
    ASSERT_TRUE(_master);
    _input = db.pin(_master, "A", eccdb::LibraryMasterTermDirection::kInput, _layer, {115, 190, 155, 230});
    _output = db.pin(_master, "Y", eccdb::LibraryMasterTermDirection::kOutput, _layer, {797, 660, 837, 700});
    _wrapper.init(db.source());
  }

  auto setWidth(uint32_t width) -> void
  {
    auto& storage = db.library().cellMasterStorage();
    auto master = storage.cellMaster(_master);
    master.width = width;
    storage.updateCellMaster(_master, std::move(master));
  }

  auto inputPort() -> eccdb::LibraryMasterPortId { return db.library().masterPortStorage().masterPorts(_input).at(0); }

  auto setInput(eccdb::Rect box) -> void
  {
    db.library().masterPortStorage().updateMasterPort(inputPort(),
                                                      {.layer_clauses = {{.layer = eccdb::TechLayerId{_layer.entity()}, .geometry = {.rects = {box}}}}});
  }

  icts::test::PhysicalFixture db{1000};
  icts::Wrapper _wrapper;
  eccdb::TechRoutingLayerId _layer;
  eccdb::LibraryCellMasterId _master;
  eccdb::LibraryMasterTermId _input;
  eccdb::LibraryMasterTermId _output;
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
  EXPECT_EQ(db.library().cellMasterStorage().cellMaster(_master).terms.size(), 2U);
  const auto& ports = db.library().masterPortStorage();
  const auto in = ports.boundingBox(inputPort());
  const auto out = ports.boundingBox(ports.masterPorts(_output).at(0));
  ASSERT_TRUE(in && out);
  EXPECT_EQ(in->center().x, 135);
  EXPECT_EQ(out->center().x, 817);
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
  setWidth(0);
  EXPECT_FALSE(_wrapper.queryClockBufferGeometry("BUF", "A", "Y").has_value());
}

TEST_F(WrapperClockBufferGeometryTestInterface, DoesNotFabricateOffsetsForEmptyPhysicalPorts)
{
  ASSERT_TRUE(db.library().masterPortStorage().destroyMasterPort(inputPort()));
  EXPECT_FALSE(_wrapper.queryClockBufferGeometry("BUF", "A", "Y").has_value());
  ASSERT_TRUE(db.library().masterPortStorage().createMasterPort(_input));
  EXPECT_FALSE(_wrapper.queryClockBufferGeometry("BUF", "A", "Y").has_value());
  setInput({115, 190, 155, 230});
  EXPECT_TRUE(_wrapper.queryClockBufferGeometry("BUF", "A", "Y").has_value());
}

TEST_F(WrapperClockBufferGeometryTestInterface, RejectsAverageOutsidePhysicalBounds)
{
  // ECCDB derives the average directly from the rectangles. Exercise
  // the same validation boundary with a deliberately stale average.
  EXPECT_FALSE(icts::CheckedClockPinOffset({9000, 9000}, {115, 190, 155, 230}));
  EXPECT_FALSE(icts::CheckedClockPinOffset({135, 210}, {115, 190, 115, 230}));
}

TEST_F(WrapperClockBufferGeometryTestInterface, PreservesMultiplePortsAndExternalPins)
{
  setInput({-60, 0, -40, 20});
  ASSERT_TRUE(db.library().masterPortStorage().createMasterPort(_input));
  ASSERT_TRUE(db.library().masterPortStorage().createMasterPort(
      _input, {.layer_clauses = {{.layer = eccdb::TechLayerId{_layer.entity()}, .geometry = {.rects = {{-30, 20, -10, 40}}}}}}));
  const auto geometry = _wrapper.queryClockBufferGeometry("BUF", "A", "Y");
  ASSERT_TRUE(geometry);
  EXPECT_EQ(geometry->input_offset_dbu.get_x(), -35);
  EXPECT_EQ(geometry->input_offset_dbu.get_y(), 20);
}

TEST_F(WrapperClockBufferGeometryTestInterface, AcceptsARealZeroOffsetWithPhysicalGeometry)
{
  setInput({-20, -20, 20, 20});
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
  setWidth(1600);
  setInput({225, 315, 265, 355});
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

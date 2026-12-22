// ***************************************************************************************
// Copyright (c) 2023-2025 Peng Cheng Laboratory
// Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip
//
// iEDA is licensed under Mulan PSL v2.
// You may use this software according to the terms and conditions of the Mulan PSL v2.
// You may obtain a copy of Mulan PSL v2 at:
// http://license.coscl.org.cn/MulanPSL2
//
// THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
// EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT,
// MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
//
// See the Mulan PSL v2 for more details.
// ***************************************************************************************
#include <gtest/gtest.h>
#include <unistd.h>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "Lib.hh"
#include "LibParserCpp.hh"

namespace {

class LibertyImplicitBusTest : public testing::Test
{
 protected:
  void SetUp() override
  {
    char path[] = "ieda-liberty-test-XXXXXX";
    const auto fd = mkstemp(path);
    ASSERT_GE(fd, 0);
    close(fd);
    _path = path;
  }

  void TearDown() override { std::filesystem::remove(_path); }

  auto read(int first, int last, int width, const std::string& contents) -> unsigned
  {
    std::ofstream file(_path);
    file << "library (test) { delay_model : table_lookup; time_unit : \"1ns\"; "
         << "type (bits) { base_type : array; data_type : bit; bit_width : " << width << "; bit_from : " << first << "; bit_to : " << last
         << "; } "
         << "cell (test_cell) { pin (A) { direction : input; } "
         << "bus (Q) { bus_type : bits; direction : output; " << contents << " } } }";
    file.close();
    eccdb::LibertyReader reader(_path.c_str());
    const auto status = reader.readAndLinkLib();
    _library = reader.takeLib();
    return status;
  }

  void checkPorts(const std::vector<std::string>& names)
  {
    ASSERT_NE(_library, nullptr);
    auto* cell = _library->findCell("test_cell");
    ASSERT_NE(cell, nullptr);
    ASSERT_EQ(cell->get_cell_buses().size(), 1U);
    const auto& ports = cell->get_cell_buses().front()->get_ports();
    ASSERT_EQ(ports.size(), names.size());
    for (std::size_t i = 0; i < names.size(); ++i) {
      EXPECT_EQ(ports[i]->get_port_name(), names[i]);
      EXPECT_EQ(ports[i]->get_ower_cell(), cell);
      EXPECT_TRUE(ports[i]->isOutput());
      EXPECT_TRUE(cell->findLibertyArcSet("A", names[i].c_str()).has_value());
    }
  }

  std::filesystem::path _path;
  std::unique_ptr<eccdb::LibLibrary> _library;
};

TEST_F(LibertyImplicitBusTest, KeepsExplicitPins)
{
  ASSERT_TRUE(read(0, 1, 2, "pin (\"Q[1]\") { timing () { related_pin : \"A\"; timing_sense : positive_unate; } }"));
  checkPorts({"Q[1]"});
}

TEST_F(LibertyImplicitBusTest, ExpandsAscendingAndDescendingBitsWithTimingGroups)
{
  const std::string timing = "timing () { related_pin : \"A\"; timing_sense : positive_unate; }";
  ASSERT_TRUE(read(2, 4, 3, timing));
  checkPorts({"Q[2]", "Q[3]", "Q[4]"});
  ASSERT_TRUE(read(4, 2, 3, timing));
  checkPorts({"Q[4]", "Q[3]", "Q[2]"});
  ASSERT_TRUE(read(-1, 1, 3, timing));
  checkPorts({"Q[-1]", "Q[0]", "Q[1]"});
}

TEST_F(LibertyImplicitBusTest, RejectsZeroAndMismatchedWidths)
{
  EXPECT_FALSE(read(1, 1, 0, ""));
  EXPECT_FALSE(read(1, 1, -1, ""));
  EXPECT_FALSE(read(1, 4, 2, ""));
}

TEST_F(LibertyImplicitBusTest, KeepsTimingInternalPowerAndLeakageConditionsInTheirOwnGroups)
{
  std::ofstream file(_path);
  file << R"lib(
library (condition_owners) {
  delay_model : table_lookup;
  time_unit : "1ns";
  leakage_power_unit : "1nW";
  cell (buffer) {
    pin (A) { direction : input; }
    pin (Y) {
      direction : output;
      timing () { related_pin : "A"; timing_sense : positive_unate; }
    }
  }
  cell (gated) {
    leakage_power () { related_pg_pin : "VDD"; when : "!E"; value : 1; }
    pin (A) { direction : input; }
    pin (E) { direction : input; }
    pin (Y) {
      direction : output;
      timing () { related_pin : "A"; timing_sense : positive_unate; when : "E"; }
      internal_power () { related_pin : "A"; related_pg_pin : "VDD"; when : "!E"; }
    }
  }
}
)lib";
  file.close();
  eccdb::LibertyReader reader(_path.c_str());
  ASSERT_TRUE(reader.readAndLinkLib());
  _library = reader.takeLib();
  ASSERT_NE(_library, nullptr);
  auto* buffer = _library->findCell("buffer");
  auto* gated = _library->findCell("gated");
  ASSERT_NE(buffer, nullptr);
  ASSERT_NE(gated, nullptr);
  const auto buffer_arc = buffer->findLibertyArcSet("A", "Y");
  const auto gated_arc = gated->findLibertyArcSet("A", "Y");
  const auto power_arc = gated->findLibertyPowerArcSet("A", "Y");
  ASSERT_TRUE(buffer_arc.has_value());
  ASSERT_TRUE(gated_arc.has_value());
  ASSERT_TRUE(power_arc.has_value());
  EXPECT_TRUE((*buffer_arc)->front()->get_when().empty());
  EXPECT_EQ((*gated_arc)->front()->get_when(), "E");
  ASSERT_EQ((*power_arc)->get_power_arcs().size(), 1U);
  EXPECT_EQ((*power_arc)->get_power_arcs().front()->get_when(), "!E");
  const auto leakage = gated->getLeakagePowerList();
  ASSERT_EQ(leakage.size(), 1U);
  EXPECT_EQ(leakage.front()->get_when(), "!E");
  EXPECT_STREQ(leakage.front()->get_related_pg_port(), "VDD");
}

}  // namespace

int main(int argc, char** argv)
{
  testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}

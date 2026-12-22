// SPDX-License-Identifier: MulanPSL-2.0
#include <filesystem>
#include <fstream>
#include <iterator>
#include <sstream>
#include <string>
#include <string_view>

#include <gtest/gtest.h>
#include <json.hpp>
#include <unistd.h>

#include "EccdbCommands.h"
#include "database/Database.h"

namespace {
namespace fs = std::filesystem;

class PwNativeAdapterTest : public testing::TestWithParam<bool>
{
 protected:
  void SetUp() override
  {
    auto path = (fs::current_path() / "pw-peak-XXXXXX").string();
    ASSERT_NE(mkdtemp(path.data()), nullptr);
    _dir = path;
  }

  void TearDown() override { fs::remove_all(_dir); }

  fs::path write(std::string_view name, std::string_view text)
  {
    const auto file = _dir / name;
    std::ofstream(file) << text;
    return file;
  }

  fs::path _dir;
};

TEST_P(PwNativeAdapterTest, RunsWithTransientLibertySpefAndVcdReleased)
{
  const auto lef = write("cells.lef", R"(
VERSION 5.8 ;
BUSBITCHARS "[]" ;
DIVIDERCHAR "/" ;
UNITS
 DATABASE MICRONS 1000 ;
END UNITS
MACRO BUF
 CLASS CORE ;
 ORIGIN 0 0 ;
 SIZE 1 BY 1 ;
 PIN A
  DIRECTION INPUT ;
  USE SIGNAL ;
 END A
 PIN Z
  DIRECTION OUTPUT ;
  USE SIGNAL ;
 END Z
END BUF
END LIBRARY
)");
  const auto verilog = write("top.v", "module top(input A, output Z); BUF u (.A(A), .Z(Z)); endmodule\n");
  const auto liberty = write("cells.lib", R"(
library(test) {
  time_unit : "1ns";
  capacitive_load_unit(1, pf);
  voltage_unit : "1V";
  leakage_power_unit : "1mW";
  nom_voltage : 1.0;
  cell(BUF) {
    area : 1;
    cell_leakage_power : 1.25;
    pin(A) { direction : input; capacitance : 0.001; }
    pin(Z) { direction : output; function : "A"; }
  }
  cell(DRIVER) {
    area : 1;
    pin(A) { direction : input; capacitance : 0.001; }
    pin(Z) {
      direction : output;
      function : "A";
      timing() {
        related_pin : "A";
        timing_sense : positive_unate;
        cell_rise(scalar) { values("0.02"); }
        cell_fall(scalar) { values("0.02"); }
        rise_transition(scalar) { values("0.01"); }
        fall_transition(scalar) { values("0.01"); }
      }
    }
  }
}
)");
  const auto sdc = write("top.sdc", "create_clock -name src -period 10 [get_ports A]\n"
                                   "set_driving_cell -lib_cell DRIVER -pin Z -from_pin A [get_ports A]\n");
  const auto spef = write("top.spef", R"(*SPEF "IEEE 1481-1998"
*DIVIDER /
*DELIMITER :
*T_UNIT 1 NS
*C_UNIT 1 PF
*R_UNIT 1 OHM
*D_NET Z 0.02
*CONN
*P Z O
*I u:Z O *D BUF
*CAP
1 u:Z 0.01
2 Z 0.01
*RES
1 u:Z Z 10.0
*END
)");
  const auto vcd = write("top.vcd", R"(
$timescale 1 ns $end
$scope module top $end
$var wire 1 ! A $end
$var wire 1 " Z $end
$upscope $end
$enddefinitions $end
#0
$dumpvars
0!
0"
$end
#4
1!
1"
#8
0!
0"
#12
1!
1"
#16
0!
0"
)");
  auto database = eccdb::Database::open({.input = eccdb::LefVerilogInput{{lef}, verilog, "top"}});
  const auto output = _dir / "run";
  const bool peak = GetParam();
  const nlohmann::json options{{"temp_directory_path", output.string()}, {"thread_number", 1}, {"peak", peak},
                              {"average", !peak}, {"liberty_files", {liberty.string()}},
                              {"sdc_file", sdc.string()}, {"spef_file", spef.string()}, {"vcd_file", vcd.string()}};
  if (peak) {
    auto explicit_mode = options;
    explicit_mode.erase("peak");
    explicit_mode.erase("average");
    explicit_mode["mode"] = "windowed";
    explicit_mode["temp_directory_path"] = (_dir / "windowed").string();
    EXPECT_THROW(ecc::scripting::runTool(database, "pw", {}, explicit_mode.dump()), std::invalid_argument);
    explicit_mode["window_ns"] = 4.0;
    ASSERT_NO_THROW(ecc::scripting::runTool(database, "pw", {}, explicit_mode.dump()));
  }
  ASSERT_NO_THROW(ecc::scripting::runTool(database, "pw", {}, options.dump()));
  for (const auto& path : fs::recursive_directory_iterator(output)) {
    if (path.path().filename() != "power.rpt") continue;
    std::ifstream report(path.path());
    const std::string text{std::istreambuf_iterator<char>(report), {}};
    EXPECT_EQ(text.find("Peak Power") != std::string::npos, peak);
    EXPECT_EQ(text.find("Peak Time") != std::string::npos, peak);
    const std::string_view power_label = peak ? "Peak Power" : "Net Switching Power";
    const auto label_pos = text.find(power_label);
    ASSERT_NE(label_pos, std::string::npos) << power_label;
    std::istringstream power_line(text.substr(label_pos + power_label.size()));
    char equals = '\0';
    double power = 0.0;
    std::string unit;
    ASSERT_TRUE(power_line >> equals >> power >> unit) << power_label;
    ASSERT_EQ(equals, '=') << power_label;
    if (peak) {
      EXPECT_EQ(unit, "W");
      EXPECT_GT(power, 0.0) << power_label;
    } else {
      // 0.5 * 0.02 pF * (1 V)^2 * (4 transitions / 16 ns) = 2.5 uW.
      EXPECT_EQ(unit, "uW");
      EXPECT_DOUBLE_EQ(power, 2.5) << power_label;
    }
    return;
  }
  FAIL() << "power.rpt was not generated";
}

INSTANTIATE_TEST_SUITE_P(PowerModes, PwNativeAdapterTest, testing::Bool());

}  // namespace

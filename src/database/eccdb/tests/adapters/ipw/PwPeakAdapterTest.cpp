// SPDX-License-Identifier: MulanPSL-2.0
#include <filesystem>
#include <fstream>
#include <iterator>

#include <gtest/gtest.h>
#include <json.hpp>
#include <unistd.h>

#include "EccdbCommands.h"
#include "database/Database.h"

namespace {
namespace fs = std::filesystem;

class PwPeakAdapterTest : public testing::Test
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

TEST_F(PwPeakAdapterTest, RunToolPassesVcdThroughPeakOnlyMode)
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
}
)");
  const auto sdc = write("top.sdc", "create_clock -name src -period 10 [get_ports A]\n");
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
#5
1!
1"
#10
0!
0"
#15
1!
1"
#20
0!
0"
)");
  auto database = eccdb::Database::open({.input = eccdb::LefVerilogInput{{lef}, verilog, "top"}});
  const auto output = _dir / "run";
  const nlohmann::json options{{"temp_directory_path", output.string()}, {"thread_number", 1}, {"peak", true},
                              {"average", false}, {"liberty_files", {liberty.string()}},
                              {"sdc_file", sdc.string()}, {"vcd_file", vcd.string()}};
  ASSERT_NO_THROW(ecc::scripting::runTool(database, "pw", {}, options.dump()));
  for (const auto& path : fs::recursive_directory_iterator(output)) {
    if (path.path().filename() != "power.rpt") continue;
    std::ifstream report(path.path());
    const std::string text{std::istreambuf_iterator<char>(report), {}};
    EXPECT_NE(text.find("Peak Power"), std::string::npos);
    EXPECT_NE(text.find("Peak Time"), std::string::npos);
    return;
  }
  FAIL() << "power.rpt was not generated";
}

}  // namespace

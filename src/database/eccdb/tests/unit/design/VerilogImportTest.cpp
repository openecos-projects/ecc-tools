// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences; Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

#include <filesystem>
#include <fstream>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include <gtest/gtest.h>

#include "database/Database.h"
#include "design/DesignStore.h"
#include "import/verilog/VerilogNetlistImportService.h"
#include "session/ChipSession.h"

namespace eccdb {
namespace {

class TemporaryFixture
{
 public:
  TemporaryFixture(std::string_view filename, std::string_view contents)
      : _path(std::filesystem::temp_directory_path() / filename)
  {
    std::ofstream output(_path);
    if (!output) {
      throw std::runtime_error("failed to create temporary import fixture");
    }
    output << contents;
  }

  ~TemporaryFixture()
  {
    std::error_code ignored;
    std::filesystem::remove(_path, ignored);
  }

  [[nodiscard]] const std::filesystem::path& path() const noexcept { return _path; }

 private:
  std::filesystem::path _path;
};

[[nodiscard]] Database openLefVerilog(const std::filesystem::path& verilog, std::string_view top_module = {})
{
  TemporaryFixture synthetic{verilog.filename().string() + ".lef", R"(VERSION 5.8 ;
UNITS
  DATABASE MICRONS 1000 ;
END UNITS
LAYER M1
  TYPE ROUTING ;
  DIRECTION HORIZONTAL ;
  PITCH 0.1 ;
  WIDTH 0.05 ;
END M1
MACRO XOR2X1
  CLASS CORE ;
  SIZE 1 BY 1 ;
  PIN A
    DIRECTION INPUT ;
  END A
  PIN B
    DIRECTION INPUT ;
  END B
  PIN Y
    DIRECTION OUTPUT ;
  END Y
END XOR2X1
END LIBRARY
)"};
  return Database::open(Config{.input = LefVerilogInput{
                                   .lef_files = {synthetic.path()}, .verilog_file = verilog, .top_module = std::string(top_module)}});
}

TEST(VerilogImportTest, ImportsInstancesTermsAndConnectivity)
{
  TemporaryFixture verilog{"eccdb-verilog-import-test.v", R"(module top (A, Y);
input A;
output Y;
wire N;
XOR2X1 u0 (.A(A), .B(A), .Y(N));
XOR2X1 u1 (.A(N), .B(A), .Y(Y));
endmodule
)"};
  auto database = openLefVerilog(verilog.path(), "top");
  const auto& result = database.context().design().netlistStorage();
  EXPECT_EQ(result.instances().size(), 2u);
  EXPECT_EQ(result.blockTerms().size(), 2u);
  EXPECT_EQ(result.nets().size(), 3u);

  const auto net_a = result.findNet("A");
  ASSERT_TRUE(net_a);
  EXPECT_EQ(result.instanceTerms(net_a).size(), 3u);
  EXPECT_EQ(result.blockTerms(net_a).size(), 1u);
}

TEST(VerilogImportTest, SelectsSingleEscapedTopModuleAutomatically)
{
  TemporaryFixture verilog{"eccdb-verilog-escaped-auto-top.v", R"(module \top ;
endmodule
)"};

  auto database = openLefVerilog(verilog.path());
  ASSERT_TRUE(database.context().design().globalStorage().hasInfo());
  EXPECT_EQ(database.context().design().globalStorage().info().name, "top");
}

TEST(VerilogImportTest, SelectsEscapedTopModuleExplicitlyAndFlattensByRawSpelling)
{
  TemporaryFixture verilog{"eccdb-verilog-escaped-explicit-top.v", R"(module \top ;
  LEAF u0 ();
endmodule
module LEAF ;
endmodule
)"};

  auto database = openLefVerilog(verilog.path(), "top");
  ASSERT_TRUE(database.context().design().globalStorage().hasInfo());
  EXPECT_EQ(database.context().design().globalStorage().info().name, "top");
  EXPECT_TRUE(database.context().design().netlistStorage().instances().empty());
}

TEST(VerilogImportTest, PreservesLiteralLeadingSlashInEscapedTopModuleName)
{
  TemporaryFixture verilog{"eccdb-verilog-escaped-literal-slash-top.v", R"(module \\literal_top ;
endmodule
)"};
  constexpr std::string_view semantic_top = R"(\literal_top)";

  auto automatic = openLefVerilog(verilog.path());
  ASSERT_TRUE(automatic.context().design().globalStorage().hasInfo());
  EXPECT_EQ(automatic.context().design().globalStorage().info().name, semantic_top);

  auto explicit_top = openLefVerilog(verilog.path(), semantic_top);
  ASSERT_TRUE(explicit_top.context().design().globalStorage().hasInfo());
  EXPECT_EQ(explicit_top.context().design().globalStorage().info().name, semantic_top);
}

TEST(VerilogImportTest, PreservesAliasGroupWithPhysicalRepresentative)
{
  for (const auto* assignments : {"assign OUT=alias; assign alias=physical; assign SECOND=physical;",
                                  "assign SECOND=physical; assign alias=physical; assign OUT=alias;"}) {
    TemporaryFixture verilog{"eccdb-verilog-alias-group.v",
                              std::string("module top(input A, output OUT, output SECOND); wire alias, physical; ")
                                  + assignments + " XOR2X1 u0(.A(A),.B(A),.Y(physical)); endmodule"};
    auto database = openLefVerilog(verilog.path());
    const auto& netlist = database.context().design().netlistStorage();
    const auto net = netlist.findNet("physical");
    ASSERT_TRUE(net);
    const auto* aliases = netlist.netAliases(net);
    ASSERT_NE(aliases, nullptr);
    EXPECT_EQ(std::set<std::string>(aliases->names.begin(), aliases->names.end()),
              (std::set<std::string>{"OUT", "SECOND", "alias", "physical"}));
    EXPECT_EQ(netlist.blockTerms(net).size(), 2u);
    EXPECT_EQ(netlist.instanceTerms(net).size(), 1u);
    EXPECT_FALSE(netlist.findNet("OUT"));
    EXPECT_EQ(netlist.netAliases(netlist.findNet("A")), nullptr);
  }
}

TEST(VerilogImportTest, SharesInputAliasAndInputWidthRules)
{
  TemporaryFixture verilog{"eccdb-verilog-input-alias-width.v", R"(module top(input [1:0] A, output Y);
wire internal;
assign internal=A[0];
XOR2X1 u0(.A(A),.B(internal),.Y(Y));
endmodule
)"};
  auto database = openLefVerilog(verilog.path());
  const auto& netlist = database.context().design().netlistStorage();
  const auto net = netlist.findNet("internal");
  ASSERT_TRUE(net);
  EXPECT_EQ(netlist.instanceTerms(net).size(), 2u);
  EXPECT_EQ(netlist.blockTerms(net).size(), 1u);
  const auto* aliases = netlist.netAliases(net);
  ASSERT_NE(aliases, nullptr);
  EXPECT_EQ(std::set<std::string>(aliases->names.begin(), aliases->names.end()),
            (std::set<std::string>{"A[0]", "internal"}));
}

TEST(VerilogImportTest, RejectsAssignmentDriverConflictsBeforeMutation)
{
  TemporaryFixture empty{"eccdb-verilog-empty-base.v", "module top; endmodule"};
  auto database = openLefVerilog(empty.path());
  TemporaryFixture invalid{"eccdb-verilog-driver-conflict.v", R"(module top(input A, output Y);
assign Y=A;
XOR2X1 u0(.A(A),.B(A),.Y(Y));
endmodule
)"};
  VerilogNetlistImportService importer(database.context());
  EXPECT_THROW(static_cast<void>(importer.import(invalid.path(), "top")), VerilogNetlistImportError);
  const auto& netlist = database.context().design().netlistStorage();
  EXPECT_TRUE(netlist.nets().empty());
  EXPECT_TRUE(netlist.instances().empty());
  EXPECT_TRUE(netlist.blockTerms().empty());
}

TEST(VerilogImportTest, MapsContiguousMasterBusInDescendingOrderAndPreservesLiteralPins)
{
  ChipSession session;
  auto& library = session.library();
  const auto master = library.cellMasterStorage().createCellMaster({.name = "PACK"});
  auto& terms = library.masterTermStorage();
  for (const auto* name : {"D[2]", "D[3]", "D[-1]", "[0]", "empty[]", "suffix[0]x", "text[x]", "partial[1x]", "single",
                           "single[0]", "sparse[0]", "sparse[2]", "oversize[1048577]"}) {
    static_cast<void>(terms.createMasterTerm(master, {.name = name, .direction = LibraryMasterTermDirection::kInput}));
  }
  static_cast<void>(terms.createMasterTerm(master, {.name = "PAD", .direction = LibraryMasterTermDirection::kInOut}));
  static_cast<void>(terms.createMasterTerm(master, {.name = "UNUSED"}));
  TemporaryFixture verilog{"eccdb-verilog-master-bus.v", R"(module top(input [1:0] data, inout pad);
    PACK inst(.D(data), .PAD(pad), .single(data[0]), .\single[0] (data[1]),
              .\D[-1] (data[0]), .\[0] (data[0]), .\empty[] (data[0]), .\suffix[0]x (data[0]),
              .\text[x] (data[0]), .\partial[1x] (data[0]), .\sparse[0] (data[0]),
              .\sparse[2] (data[0]), .\oversize[1048577] (data[0]));
  endmodule)"};
  VerilogNetlistImportService importer(session.context());
  const auto imported = importer.import(verilog.path());
  EXPECT_EQ(imported.instance_terms, 14u);
  const auto& netlist = session.design().netlistStorage();
  const auto instance = netlist.findInstance("inst");
  ASSERT_TRUE(instance);
  const auto connection = [&](const char* pin) { return netlist.instanceTerm(netlist.findInstanceTerm(instance, pin)).net; };
  const auto low = netlist.findRegularNet("data[0]");
  const auto high = netlist.findRegularNet("data[1]");
  ASSERT_TRUE(low);
  ASSERT_TRUE(high);
  EXPECT_EQ(connection("D[3]"), high);
  EXPECT_EQ(connection("single[0]"), high);
  for (const auto* pin : {"D[2]", "single", "D[-1]", "[0]", "empty[]", "suffix[0]x", "text[x]", "partial[1x]", "sparse[0]",
                          "sparse[2]", "oversize[1048577]"}) {
    EXPECT_EQ(connection(pin), low) << pin;
  }
  EXPECT_FALSE(connection("UNUSED"));
  EXPECT_EQ(connection("PAD"), netlist.findRegularNet("pad"));
  EXPECT_EQ(netlist.blockTerm(netlist.findBlockTerm("pad")).direction, DesignBlockTermDirection::kInOut);
}

TEST(VerilogImportTest, RejectsMixedMasterBusDirectionsBeforeCreatingDesignInfo)
{
  ChipSession session;
  auto& library = session.library();
  const auto master = library.cellMasterStorage().createCellMaster({.name = "MIXED"});
  auto& terms = library.masterTermStorage();
  static_cast<void>(terms.createMasterTerm(master, {.name = "D[1]", .direction = LibraryMasterTermDirection::kInput}));
  static_cast<void>(terms.createMasterTerm(master, {.name = "D[0]", .direction = LibraryMasterTermDirection::kOutput}));
  TemporaryFixture verilog{"eccdb-verilog-mixed-bus.v", "module top(input [1:0] data); MIXED inst(.D(data)); endmodule"};
  VerilogNetlistImportService importer(session.context());
  try {
    static_cast<void>(importer.import(verilog.path()));
    FAIL() << "Expected incompatible LEF bus directions to be rejected";
  } catch (const VerilogNetlistImportError& error) {
    EXPECT_NE(std::string_view(error.what()).find("inconsistent LEF bus directions: master=MIXED, port=D"), std::string_view::npos);
  }
  EXPECT_FALSE(session.design().globalStorage().hasInfo());
  EXPECT_TRUE(session.design().netlistStorage().nets().empty());
}

TEST(VerilogImportTest, KeepsConstantDrivenOutputPortsAsSignals)
{
  ChipSession session;
  TemporaryFixture verilog{"eccdb-verilog-constant-ports.v", R"(module top(output high, output low);
    assign high = 1'b1;
    assign low = 1'b0;
  endmodule)"};
  VerilogNetlistImportService importer(session.context());
  const auto imported = importer.import(verilog.path());
  EXPECT_EQ(imported.nets, 2u);
  EXPECT_EQ(imported.aliases, 2u);
  const auto& netlist = session.design().netlistStorage();
  for (const auto& [name, use] : {std::pair{"high", DesignSignalUse::kPower}, std::pair{"low", DesignSignalUse::kGround}}) {
    const auto& port = netlist.blockTerm(netlist.findBlockTerm(name));
    EXPECT_EQ(port.use, DesignSignalUse::kSignal);
    EXPECT_EQ(netlist.net(port.net).use, use);
  }
}

TEST(VerilogImportTest, RequiresInputAndLibraryBeforeParsing)
{
  ChipSession session;
  DatabaseContext context{session.design()};
  VerilogNetlistImportService importer(context);
  for (const auto& [path, diagnostic] : {std::pair{"", "Verilog input path is empty"},
                                         std::pair{"top.v", "Verilog import requires a loaded EccDB library"}}) {
    try {
      static_cast<void>(importer.import(std::filesystem::path(path)));
      FAIL() << "Expected a missing input diagnostic";
    } catch (const VerilogNetlistImportError& error) {
      EXPECT_EQ(error.line(), 0u);
      EXPECT_STREQ(error.what(), diagnostic);
    }
  }
  EXPECT_FALSE(session.design().globalStorage().hasInfo());
}

}  // namespace
}  // namespace eccdb

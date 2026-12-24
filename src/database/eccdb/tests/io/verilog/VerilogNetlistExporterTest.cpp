// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences;
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

#include <gtest/gtest.h>

#include <algorithm>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>

#include "VerilogFrontend.hh"
#include "session/ChipSession.h"
#include "verilog/VerilogNetlistExporter.h"

namespace eccdb {

TEST(VerilogNetlistExporterTest, RoundTripsPlainAndGzipWithEscapedNamesAndFiltering)
{
  ChipSession session;
  auto& library = session.library();
  auto& design = session.design();
  auto& netlist = design.netlistStorage();
  design.globalStorage().setInfo({.name = "top/core", .database_units_per_micron = 1000});
  auto master = [&](const char* name, LibraryCellMasterType type) {
    return library.cellMasterStorage().createCellMaster({.name = name, .type = type});
  };
  const auto gate = master("gate/type", LibraryCellMasterType::kCore);
  const auto filler = master("FILL", LibraryCellMasterType::kCoreSpacer);
  const auto high = master("TIEHI", LibraryCellMasterType::kCoreTieHigh);
  const auto low = master("TIELO", LibraryCellMasterType::kCoreTieLow);

  auto term = [&](auto cell, const char* name, LibraryMasterTermDirection dir, LibraryMasterTermUse use = LibraryMasterTermUse::kSignal) {
    static_cast<void>(library.masterTermStorage().createMasterTerm(cell, {.name = name, .direction = dir, .use = use}));
  };
  term(gate, "module", LibraryMasterTermDirection::kInput);
  term(gate, "Y", LibraryMasterTermDirection::kOutput);
  term(gate, "VDD", LibraryMasterTermDirection::kInOut, LibraryMasterTermUse::kPower);
  term(high, "Y", LibraryMasterTermDirection::kOutput);
  term(low, "Y", LibraryMasterTermDirection::kOutput);

  const auto input = netlist.createNet({.name = "data[1]"});
  const auto second = netlist.createNet({.name = "data[0]"});
  const auto output = netlist.createNet({.name = "result/wire"});
  const auto hi = netlist.createNet({.name = "const[1]"});
  const auto lo = netlist.createNet({.name = "const[0]"});
  const auto vdd = netlist.createSpecialNet({.name = "VDD", .use = DesignSignalUse::kPower});
  for (const auto& [name, net] : {std::pair{"data[1]", input}, std::pair{"data[0]", second}}) {
    netlist.connect(netlist.createBlockTerm({.name = name, .direction = DesignBlockTermDirection::kInput}), net);
  }
  netlist.connect(netlist.createBlockTerm({.name = "result!", .direction = DesignBlockTermDirection::kOutput}), output);
  netlist.connect(netlist.createBlockTerm({.name = "VDD", .direction = DesignBlockTermDirection::kInOut, .use = DesignSignalUse::kPower}), vdd);
  const auto instance = netlist.createInstance({.name = "u/0", .master = gate});
  netlist.connect(netlist.findInstanceTerm(instance, "module"), input);
  netlist.connect(netlist.findInstanceTerm(instance, "VDD"), vdd);
  netlist.connect(netlist.findInstanceTerm(instance, "Y"), output);
  for (const auto& [name, cell, net] : {std::tuple{"hi", high, hi}, std::tuple{"lo", low, lo}}) {
    const auto tie = netlist.createInstance({.name = name, .master = cell});
    netlist.connect(netlist.findInstanceTerm(tie, "Y"), net);
  }
  static_cast<void>(netlist.createInstance({.name = "filler", .master = filler}));

  const VerilogExportOptions options{.exclude_cell_names = {"FILL"}};
  const auto plain = std::filesystem::path(testing::TempDir()) / "eccdb-wp06b1-netlist.v";
  const auto gzip = std::filesystem::path(testing::TempDir()) / "eccdb-wp06b1-netlist.v.gz";
  for (const auto& path : {plain, gzip}) {
    VerilogNetlistExporter::write(path, design, library, options);
    const auto parsed = eccdb::verilog::compileFiles({path.string()});
    std::filesystem::remove(path);
    ASSERT_TRUE(parsed) << (parsed.diagnostics.empty() ? "" : parsed.diagnostics.front().message);
    EXPECT_EQ(parsed.design->top, "top/core");
    ASSERT_EQ(parsed.design->instances.size(), 1u);
    EXPECT_EQ(parsed.design->instances.front().name, "u/0");
    EXPECT_EQ(parsed.design->instances.front().type, "gate/type");
    ASSERT_EQ(parsed.design->ports.size(), 2u);
    EXPECT_EQ(parsed.design->ports.front().range, (std::pair{1, 0}));
    EXPECT_TRUE(std::ranges::any_of(parsed.design->assignments, [](const auto& a) { return a.source == eccdb::verilog::oneBit; }));
    EXPECT_TRUE(std::ranges::any_of(parsed.design->assignments, [](const auto& a) { return a.source == eccdb::verilog::zeroBit; }));
  }

  std::ostringstream pg;
  VerilogNetlistExporter::write(pg, design, library, {.exclude_cell_names = {"FILL"}, .include_pg_nets = true});
  const auto parsed_pg = eccdb::verilog::compile(pg.view());
  ASSERT_TRUE(parsed_pg) << (parsed_pg.diagnostics.empty() ? "" : parsed_pg.diagnostics.front().message);
  EXPECT_EQ(parsed_pg.design->instances.size(), 3u);
  EXPECT_TRUE(std::ranges::any_of(parsed_pg.design->ports, [](const auto& port) { return port.name == "VDD"; }));
}

TEST(VerilogNetlistExporterTest, KeepsBufferedOutputSeparateFromItsFormerNet)
{
  ChipSession session;
  auto& design = session.design();
  auto& library = session.library();
  auto& netlist = design.netlistStorage();
  design.globalStorage().setInfo({.name = "top", .database_units_per_micron = 1000});
  const auto master = library.cellMasterStorage().createCellMaster({.name = "BUF", .type = LibraryCellMasterType::kCore});
  auto& terms = library.masterTermStorage();
  static_cast<void>(terms.createMasterTerm(master, {.name = "A", .direction = LibraryMasterTermDirection::kInput}));
  static_cast<void>(terms.createMasterTerm(master, {.name = "Y", .direction = LibraryMasterTermDirection::kOutput}));

  // Sizing moves both output ports to the buffer output but leaves the
  // original port name on its input net.
  const auto source = netlist.createNet({.name = "src"});
  const auto internal = netlist.createNet({.name = "data"});
  const auto buffered = netlist.createNet({.name = "copy"});
  static_cast<void>(netlist.createNet({.name = "data_internal"}));
  netlist.connect(netlist.createBlockTerm({.name = "src", .direction = DesignBlockTermDirection::kInput}), source);
  for (const auto* name : {"data", "copy"}) {
    netlist.connect(netlist.createBlockTerm({.name = name, .direction = DesignBlockTermDirection::kOutput}), buffered);
  }
  auto add_buffer = [&](const char* name, DesignNetId input, DesignNetId output) {
    const auto inst = netlist.createInstance({.name = name, .master = master});
    netlist.connect(netlist.findInstanceTerm(inst, "A"), input);
    netlist.connect(netlist.findInstanceTerm(inst, "Y"), output);
    return inst;
  };
  const auto first = add_buffer("u1", source, internal);
  add_buffer("u2", internal, buffered);

  std::ostringstream text;
  VerilogNetlistExporter::write(text, design, library);
  EXPECT_NE(text.view().find("assign data = copy;"), std::string_view::npos);
  EXPECT_NE(text.view().find("wire data_internal_1;"), std::string_view::npos);
  EXPECT_NE(text.view().find("u1 (.A(src), .Y(data_internal_1))"), std::string_view::npos);
  EXPECT_NE(text.view().find("u2 (.A(data_internal_1), .Y(copy))"), std::string_view::npos);
  EXPECT_EQ(netlist.net(internal).name, "data");
  EXPECT_TRUE(eccdb::verilog::compile(text.view()));

  netlist.connect(netlist.createBlockTerm({.name = "data_internal_1", .direction = DesignBlockTermDirection::kOutput}), buffered);
  auto renamed = netlist.instance(first);
  renamed.name = "data_internal_2";
  netlist.updateInstance(first, renamed);
  std::ostringstream occupied;
  VerilogNetlistExporter::write(occupied, design, library);
  EXPECT_NE(occupied.view().find("assign data_internal_1 = copy;"), std::string_view::npos);
  EXPECT_NE(occupied.view().find("wire data_internal_3;"), std::string_view::npos);
  EXPECT_NE(occupied.view().find("data_internal_2 (.A(src), .Y(data_internal_3))"), std::string_view::npos);
  EXPECT_NE(occupied.view().find("u2 (.A(data_internal_3), .Y(copy))"), std::string_view::npos);
  EXPECT_TRUE(eccdb::verilog::compile(occupied.view()));
}

TEST(VerilogNetlistExporterTest, GroupsOnlyCanonicalContiguousBitsWithMatchingDirections)
{
  ChipSession session;
  auto& design = session.design();
  auto& netlist = design.netlistStorage();
  design.globalStorage().setInfo({.name = "top$9", .database_units_per_micron = 1000});
  const auto scalars = {"[1]", "empty[]", "tail[2]x", "bad[x]", "partial[3x]", "padded[00]", "same[0]", "gap[0]", "gap[2]", "end~"};
  for (const auto* name : scalars) {
    static_cast<void>(netlist.createNet({.name = name}));
  }
  static_cast<void>(netlist.createNet({.name = "same"}));
  static_cast<void>(netlist.createBlockTerm({.name = "mixed[1]", .direction = DesignBlockTermDirection::kInput}));
  static_cast<void>(netlist.createBlockTerm({.name = "mixed[0]", .direction = DesignBlockTermDirection::kOutput}));
  static_cast<void>(netlist.createBlockTerm({.name = "io[3]"}));
  static_cast<void>(netlist.createBlockTerm({.name = "io[2]", .direction = DesignBlockTermDirection::kInOut}));

  std::ostringstream output;
  VerilogNetlistExporter::write(output, design, session.library());
  for (const auto* name : scalars) {
    EXPECT_NE(output.view().find(std::string("wire \\") + name + " ;"), std::string_view::npos) << name;
  }
  EXPECT_NE(output.view().find("wire same;"), std::string_view::npos);
  EXPECT_NE(output.view().find("input \\mixed[1] ;"), std::string_view::npos);
  EXPECT_NE(output.view().find("output \\mixed[0] ;"), std::string_view::npos);
  EXPECT_NE(output.view().find("inout [3:2] io;"), std::string_view::npos);
  const auto parsed = eccdb::verilog::compile(output.view());
  ASSERT_TRUE(parsed) << output.str();
  EXPECT_EQ(parsed.design->top, "top$9");
  EXPECT_EQ(parsed.design->ports.size(), 3u);
}

TEST(VerilogNetlistExporterTest, RejectsUnrepresentableNamesAndFailedStreams)
{
  ChipSession session;
  auto& design = session.design();
  std::ostringstream output;
  for (const auto* name : {"bad name", "bad\x7f"}) {
    design.globalStorage().setInfo({.name = name, .database_units_per_micron = 1000});
    EXPECT_THROW(VerilogNetlistExporter::write(output, design, session.library()), std::invalid_argument);
  }
  design.globalStorage().setInfo({.name = "top", .database_units_per_micron = 1000});
  output.setstate(std::ios::badbit);
  EXPECT_THROW(VerilogNetlistExporter::write(output, design, session.library()), std::runtime_error);
  for (const auto* filename : {"netlist.v", "netlist.v.gz"}) {
    const auto path = std::filesystem::path(__FILE__) / filename;
    EXPECT_THROW(VerilogNetlistExporter::write(path, design, session.library()), std::runtime_error);
  }
}

TEST(VerilogNetlistExporterTest, RejectsRestoredEmptyModuleNameAndRetriesAfterRepair)
{
  ChipSession session;
  auto& design = session.design();
  const DesignInfo info{.name = "top", .database_units_per_micron = 1000};
  design.globalStorage().setInfo(info);
  design.designRegistry().registry().get<DesignInfo>(design.rootId().entity()).name.clear();
  std::ostringstream failed;
  try {
    VerilogNetlistExporter::write(failed, design, session.library());
    FAIL() << "accepted an empty module name";
  } catch (const std::invalid_argument& error) {
    EXPECT_NE(std::string_view(error.what()).find("Verilog identifier"), std::string_view::npos) << error.what();
  }

  design.globalStorage().setInfo(info);
  std::ostringstream output;
  VerilogNetlistExporter::write(output, design, session.library());
  const auto parsed = eccdb::verilog::compile(output.view());
  ASSERT_TRUE(parsed) << output.str();
  EXPECT_EQ(parsed.design->top, info.name);
}

TEST(VerilogNetlistExporterTest, DecodesOnlyCompleteDefNumericSubscripts)
{
  ChipSession session;
  auto& design = session.design();
  auto& netlist = design.netlistStorage();
  design.globalStorage().setInfo({.name = "top", .database_units_per_micron = 1000});
  const auto master = session.library().cellMasterStorage().createCellMaster({.name = "BUF"});
  const auto literals = {R"(trail\)", R"(other\!)", R"(empty\[\])", R"(text\[a\])", R"(negative\[-1\])", R"(end\[12)",
                         R"(raw\[3]_x)", R"(wrong\[4\})"};
  for (const auto* name : literals) {
    static_cast<void>(netlist.createInstance({.name = name, .master = master, .flags = DesignInstanceFlag::kDefNameEscapes}));
  }
  static_cast<void>(netlist.createInstance({.name = R"(rf\[12\]_reg)", .master = master, .flags = DesignInstanceFlag::kDefNameEscapes}));
  static_cast<void>(netlist.createInstance({.name = R"(native\[12\]_reg)", .master = master}));

  std::ostringstream output;
  VerilogNetlistExporter::write(output, design, session.library());
  const auto parsed = eccdb::verilog::compile(output.view());
  ASSERT_TRUE(parsed) << output.str();
  std::set<std::string> names;
  for (const auto& instance : parsed.design->instances) names.insert(instance.name);
  std::set<std::string> expected(literals.begin(), literals.end());
  expected.insert("rf[12]_reg");
  expected.insert(R"(native\[12\]_reg)");
  EXPECT_EQ(names, expected);
}

TEST(VerilogNetlistExporterTest, RejectsAmbiguousDecodedInstanceNames)
{
  ChipSession session;
  auto& design = session.design();
  auto& netlist = design.netlistStorage();
  design.globalStorage().setInfo({.name = "top", .database_units_per_micron = 1000});
  const auto master = session.library().cellMasterStorage().createCellMaster({.name = "BUF"});
  const auto add = [&](const char* name) {
    return netlist.createInstance({.name = name, .master = master, .flags = DesignInstanceFlag::kDefNameEscapes});
  };
  add(R"(rf\[0\][1]_reg)");
  std::ostringstream output;
  for (const auto* name : {"rf[0][1]_reg", R"(rf[0]\[1\]_reg)"}) {
    const auto collision = add(name);
    EXPECT_THROW(VerilogNetlistExporter::write(output, design, session.library()), std::invalid_argument);
    ASSERT_TRUE(netlist.destroyInstance(collision));
  }
  static_cast<void>(netlist.createNet({.name = "rf[0][1]_reg"}));
  EXPECT_THROW(VerilogNetlistExporter::write(output, design, session.library()), std::invalid_argument);
  EXPECT_TRUE(output.view().empty());
}

TEST(VerilogNetlistExporterTest, AliasesBidirectionalWiresAndRejectsCompetingPortNames)
{
  ChipSession session;
  auto& design = session.design();
  auto& netlist = design.netlistStorage();
  design.globalStorage().setInfo({.name = "top", .database_units_per_micron = 1000});
  const auto internal = netlist.createNet({.name = "internal"});
  netlist.connect(netlist.createBlockTerm({.name = "pad", .direction = DesignBlockTermDirection::kInOut}), internal);
  netlist.connect(netlist.createBlockTerm({.name = "sense", .direction = DesignBlockTermDirection::kOutput}), internal);
  const auto wire = netlist.createNet({.name = "wire_in"});
  netlist.connect(netlist.createBlockTerm({.name = "src", .direction = DesignBlockTermDirection::kInput}), wire);
  std::ostringstream output;
  VerilogNetlistExporter::write(output, design, session.library());
  EXPECT_NE(output.view().find("assign wire_in = src;"), std::string_view::npos);
  EXPECT_NE(output.view().find("assign sense = pad;"), std::string_view::npos);
  EXPECT_EQ(output.view().find("internal"), std::string_view::npos);
  EXPECT_TRUE(eccdb::verilog::compile(output.view()));

  const auto second = netlist.createBlockTerm({.name = "second", .direction = DesignBlockTermDirection::kInOut});
  netlist.connect(second, internal);
  EXPECT_THROW(VerilogNetlistExporter::write(output, design, session.library()), std::invalid_argument);
  netlist.disconnect(second);
  static_cast<void>(netlist.createBlockTerm({.name = "internal", .direction = DesignBlockTermDirection::kInput}));
  EXPECT_THROW(VerilogNetlistExporter::write(output, design, session.library()), std::invalid_argument);
}

TEST(VerilogNetlistExporterTest, HidesRegularGroundNetsAndFoldsOnlyTieOutputs)
{
  ChipSession session;
  auto& design = session.design();
  auto& netlist = design.netlistStorage();
  auto& library = session.library();
  design.globalStorage().setInfo({.name = "top", .database_units_per_micron = 1000});
  const auto master = library.cellMasterStorage().createCellMaster({.name = "TIELO", .type = LibraryCellMasterType::kCoreTieLow});
  auto& terms = library.masterTermStorage();
  static_cast<void>(terms.createMasterTerm(master, {.name = "VSS", .direction = LibraryMasterTermDirection::kInOut,
                                                    .use = LibraryMasterTermUse::kGround}));
  static_cast<void>(terms.createMasterTerm(master, {.name = "EN", .direction = LibraryMasterTermDirection::kInput}));
  static_cast<void>(terms.createMasterTerm(master, {.name = "Y", .direction = LibraryMasterTermDirection::kOutput}));
  const auto tie = netlist.createInstance({.name = "tie", .master = master});
  const auto ground = netlist.createNet({.name = "VSS", .use = DesignSignalUse::kGround});
  netlist.connect(netlist.createBlockTerm({.name = "VSS", .use = DesignSignalUse::kGround}), ground);
  netlist.connect(netlist.findInstanceTerm(tie, "VSS"), ground);
  netlist.connect(netlist.findInstanceTerm(tie, "EN"), netlist.createNet({.name = "enable"}));
  netlist.connect(netlist.findInstanceTerm(tie, "Y"), netlist.createNet({.name = "low"}));
  std::ostringstream folded;
  VerilogNetlistExporter::write(folded, design, library);
  EXPECT_EQ(folded.str(), "module top();\n  wire enable;\n  wire low;\n  assign low = 1'b0;\nendmodule\n");
  std::ostringstream physical;
  VerilogNetlistExporter::write(physical, design, library, {.include_pg_nets = true});
  EXPECT_NE(physical.view().find("TIELO tie (.EN(enable), .VSS(VSS), .Y(low))"), std::string_view::npos);
  EXPECT_TRUE(eccdb::verilog::compile(physical.view()));
}

}  // namespace eccdb

// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences;
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

#include <gtest/gtest.h>

#include <algorithm>
#include <sstream>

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
    const auto parsed = idb::verilog::compileFiles({path.string()});
    std::filesystem::remove(path);
    ASSERT_TRUE(parsed) << (parsed.diagnostics.empty() ? "" : parsed.diagnostics.front().message);
    EXPECT_EQ(parsed.design->top, "top/core");
    ASSERT_EQ(parsed.design->instances.size(), 1u);
    EXPECT_EQ(parsed.design->instances.front().name, "u/0");
    EXPECT_EQ(parsed.design->instances.front().type, "gate/type");
    ASSERT_EQ(parsed.design->ports.size(), 2u);
    EXPECT_EQ(parsed.design->ports.front().range, (std::pair{1, 0}));
    EXPECT_TRUE(std::ranges::any_of(parsed.design->assignments, [](const auto& a) { return a.source == idb::verilog::oneBit; }));
    EXPECT_TRUE(std::ranges::any_of(parsed.design->assignments, [](const auto& a) { return a.source == idb::verilog::zeroBit; }));
  }

  std::ostringstream pg;
  VerilogNetlistExporter::write(pg, design, library, {.exclude_cell_names = {"FILL"}, .include_pg_nets = true});
  const auto parsed_pg = idb::verilog::compile(pg.view());
  ASSERT_TRUE(parsed_pg) << (parsed_pg.diagnostics.empty() ? "" : parsed_pg.diagnostics.front().message);
  EXPECT_EQ(parsed_pg.design->instances.size(), 3u);
  EXPECT_TRUE(std::ranges::any_of(parsed_pg.design->ports, [](const auto& port) { return port.name == "VDD"; }));
}

}  // namespace eccdb

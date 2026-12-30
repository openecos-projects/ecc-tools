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
 * @file NativeStaConstraintsTest.cc
 * @brief Import and snapshot the actual loaded native Network/Liberty/SDC session.
 */
#include <algorithm>
#include <any>
#include <array>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <map>
#include <optional>
#include <ranges>
#include <set>
#include <string>
#include <system_error>
#include <vector>

#include "Config.hh"
#include "ConstraintBudgets.hh"
#include "CtsDesignSource.hh"
#include "DataManager.hpp"
#include "Database.hpp"
#include "EccdbFixture.hh"
#include "IstaConstraintReader.hh"
#include "STAInterface.hpp"
#include "TimingConstraints.hh"
#include "adapters/ista/STAInterfaceEccdb.h"
#include "graph/Graph.hpp"
#include "gtest/gtest.h"
#include "liberty/LibertyCell.hpp"
#include "liberty/LibertyLibrary.hpp"
#include "network/Network.hpp"
#include "sdc/Sdc.hpp"
#include "session/ChipSession.h"

namespace icts_test {
namespace {

constexpr const char* kLibrary = R"lib(
library(L) {
  time_unit : "1ns";
  capacitive_load_unit(1, pf);
  nom_process : 1;
  nom_voltage : 1;
  nom_temperature : 25;
  cell(BUF) {
    area : 1;
    pin(A) { direction : input; capacitance : 0.01; max_transition : 0.3; }
    pin(Y) { direction : output; function : "A"; max_capacitance : 0.2; }
  }
}
)lib";

class NativeStaConstraintsTestInterface : public testing::Test
{
 protected:
  void SetUp() override
  {
    ASSERT_FALSE(ista::DataManager::isInitialized());
    auto directory = (std::filesystem::temp_directory_path() / "icts-native-constraints-XXXXXX").string();
    ASSERT_NE(mkdtemp(directory.data()), nullptr);
    _directory = directory;
    _db.design().globalStorage().setInfo({.name = "top", .database_units_per_micron = 1000});
    const auto buf = addCell("BUF", {"A"}, {"Y"});
    const auto inst = instance("u0", buf);
    const auto mid_driver = instance("u_mid_drv", buf);
    const auto mid_load = instance("u_mid_load", buf);
    const auto mid = net("mid");
    connect(mid_driver, "Y", mid);
    connect(mid_load, "A", mid);
    for (const std::string name : {"clk", "out", "mode", "extra"}) {
      const auto signal = net(name);
      port(name, signal, name == "out");
      if (name == "clk")
        connect(inst, "A", signal);
      if (name == "out")
        connect(inst, "Y", signal);
      if (name == "extra")
        connect(mid_driver, "A", signal);
    }
    ASSERT_TRUE(loadLibrary(kLibrary));
  }

  void TearDown() override
  {
    auto& sta = ista::STAInterface::getInst();
    sta.abortSTA();
    eccdb::adapters::bindStaSource(sta, nullptr);
    std::error_code error;
    std::filesystem::remove_all(_directory, error);
  }

  auto loadLibrary(const std::string& contents) -> bool
  {
    const auto path = (_directory / "test.lib").string();
    std::ofstream(path) << contents;
    return _db.loadLiberty({path});
  }

  auto addCell(const std::string& name, std::initializer_list<std::string> inputs, std::initializer_list<std::string> outputs) -> eccdb::LibraryCellMasterId
  {
    auto& library = _db.library();
    const auto master
        = library.cellMasterStorage().createCellMaster({.name = name, .type = eccdb::LibraryCellMasterType::kCore, .width = 1000, .height = 1000});
    for (const auto& pin : inputs) {
      EXPECT_TRUE(library.masterTermStorage().createMasterTerm(
          master, {.name = pin,
                   .direction = eccdb::LibraryMasterTermDirection::kInput,
                   .use = pin == "CK" ? eccdb::LibraryMasterTermUse::kClock : eccdb::LibraryMasterTermUse::kSignal}));
    }
    for (const auto& pin : outputs) {
      EXPECT_TRUE(library.masterTermStorage().createMasterTerm(master, {.name = pin, .direction = eccdb::LibraryMasterTermDirection::kOutput}));
    }
    return master;
  }

  auto instance(const std::string& name, eccdb::LibraryCellMasterId master) -> eccdb::DesignInstanceId
  {
    return _db.design().netlistStorage().createInstance({.name = name, .master = master});
  }

  auto net(const std::string& name, eccdb::DesignSignalUse use = eccdb::DesignSignalUse::kSignal) -> eccdb::DesignNetId
  {
    return _db.design().netlistStorage().createNet({.name = name, .use = use});
  }

  void port(const std::string& name, eccdb::DesignNetId id, bool output = false)
  {
    auto& nets = _db.design().netlistStorage();
    const auto pin = nets.createBlockTerm(
        {.name = name, .direction = output ? eccdb::DesignBlockTermDirection::kOutput : eccdb::DesignBlockTermDirection::kInput, .use = nets.net(id).use});
    nets.connect(pin, id);
  }

  void connect(eccdb::DesignInstanceId inst, const std::string& pin, eccdb::DesignNetId id)
  {
    auto& nets = _db.design().netlistStorage();
    nets.connect(nets.findInstanceTerm(inst, pin), id);
  }

  void bind(const std::string& path)
  {
    eccdb::adapters::bindStaSource(ista::STAInterface::getInst(), &_db.context(), {.liberty_libraries = _db.libraries(), .sdc_path = path});
  }

  auto read(const std::string& commands) -> icts::SdcClockData
  {
    const auto path = (_directory / "test.sdc").string();
    std::ofstream(path) << commands;
    const auto libraries = _db.libraries();
    const auto result = _db.source(path)->readClockData(_directory.string());
    EXPECT_FALSE(ista::DataManager::isInitialized());
    EXPECT_FALSE(ista::STAInterface::getInst().isInitialized());
    EXPECT_FALSE(ista::STAInterface::getInst().isModelReady());
    EXPECT_FALSE(ista::STAInterface::getInst().isTimingReady());
    EXPECT_EQ(_db.libraries(), libraries);
    return result;
  }

  icts::test::EccdbFixture _db;
  std::filesystem::path _directory;
};

TEST_F(NativeStaConstraintsTestInterface, PinTargetsPreserveTopLevelNamesAndExcludeNonSignalPorts)
{
  auto& nets = _db.design().netlistStorage();
  const auto leaf = net("leaf", eccdb::DesignSignalUse::kClock);
  const auto ff = instance("hier/u_reg", addCell("FF", {"CK"}, {"Q"}));
  connect(ff, "CK", leaf);
  port("clk/io", leaf);
  port("clk:port", leaf);
  // A mixed-use connection does not turn a non-signal terminal into an SDC source.
  for (const auto& [name, use] : {std::pair{"power", eccdb::DesignSignalUse::kPower}, std::pair{"ground", eccdb::DesignSignalUse::kGround},
                                  std::pair{"analog", eccdb::DesignSignalUse::kAnalog}}) {
    const auto term = nets.createBlockTerm({.name = name, .direction = eccdb::DesignBlockTermDirection::kInput, .use = use});
    nets.connect(term, leaf);
  }
  auto source = _db.source();
  const auto trace = [&](const std::string& name) {
    icts::SdcClockData data;
    data.clocks.push_back({.kind = icts::SdcClockDecl::Kind::kPrimary, .clock_name = "CLK", .targets = {{.kind = icts::SdcObjectKind::kPin, .name = name}}});
    return source->traceSdcClocks({.clock_data = &data});
  };
  for (const auto* name : {"hier/u_reg/CK", "hier/u_reg:CK", "clk/io", "clk:port"}) {
    const auto result = trace(name);
    EXPECT_TRUE(result.ok());
    EXPECT_EQ(result.output.clock_targets.size(), 1U) << name;
  }
  for (const auto* name : {"power", "ground", "analog"}) {
    const auto result = trace(name);
    EXPECT_TRUE(result.output.clock_targets.empty()) << name;
  }
}

TEST_F(NativeStaConstraintsTestInterface, SinglePassReadResolvesEditProtectionIncludesAndGlobs)
{
  const auto script = _directory / "included.tcl";
  std::ofstream(script) << "# set_dont_touch [get_cells unknown]\nset_size_only [get_cells u?]\n";
  const auto facts = read("source \"" + script.string() + "\"\n" + "set_dont_touch \\\n  [get_pins {u0/Y}]\nset_dont_touch_network [get_nets \"mo*\"]\n"
                          + "create_clock -period 2 [get_ports clk]\n" + "set_max_capacitance 0.2 [get_ports extra]\n");
  ASSERT_TRUE(facts.ok()) << (facts.diagnostics.empty() ? "" : facts.diagnostics.front());
  EXPECT_TRUE(facts.edit_constraints_resolved);
  EXPECT_EQ(facts.dont_touch_insts, (std::set<std::string>{"u0"}));
  EXPECT_EQ(facts.size_only_insts, (std::set<std::string>{"u0"}));
  EXPECT_EQ(facts.dont_touch_nets, (std::set<std::string>{"mode", "out"}));
  EXPECT_EQ(facts.constrained_nets, (std::set<std::string>{"clk", "extra", "mode", "out"}));
}

TEST_F(NativeStaConstraintsTestInterface, BareAndTypedSetLoadProduceIdenticalConstrainedNets)
{
  const auto bare = read("create_clock -period 2 [get_ports clk]\nset_load 0.1 mid\n");
  const auto typed = read("create_clock -period 2 [get_ports clk]\nset_load 0.1 [get_nets mid]\n");
  ASSERT_TRUE(bare.ok());
  ASSERT_TRUE(typed.ok());
  EXPECT_TRUE(bare.edit_constraints_resolved);
  EXPECT_TRUE(typed.edit_constraints_resolved);
  EXPECT_EQ(bare.constrained_nets, typed.constrained_nets);
  EXPECT_TRUE(bare.constrained_nets.contains("mid"));
}

TEST_F(NativeStaConstraintsTestInterface, DynamicTclControlFlowResolvesEditProtectionAndRejectsInvalidCommands)
{
  const auto dynamic = read(
      "set c [get_cells u0]\n"
      "set_dont_touch $c\n"
      "if {1} {set_size_only $c}\n"
      "set f 100\n"
      "set_max_fanout 32 [get_designs {top}]\n"
      "set p [expr 1000.0 / $f]\n"
      "set n [get_object_name [get_ports clk]]\n");
  ASSERT_TRUE(dynamic.ok());
  EXPECT_TRUE(dynamic.edit_constraints_resolved);
  EXPECT_EQ(dynamic.dont_touch_insts, (std::set<std::string>{"u0"}));
  EXPECT_EQ(dynamic.size_only_insts, (std::set<std::string>{"u0"}));

  const auto released = read("set_dont_touch [get_cells u0]\nset_dont_touch [get_cells u0] false\n");
  ASSERT_TRUE(released.ok());
  EXPECT_TRUE(released.edit_constraints_resolved);
  EXPECT_FALSE(released.dont_touch_insts.contains("u0"));

  for (const auto* invalid : {"set_dont_touch [get_cells missing_cell]\n", "unknown_edit_cmd [get_cells u0]\n"}) {
    const auto bad = read(invalid);
    EXPECT_FALSE(bad.ok()) << invalid;
  }
}

TEST_F(NativeStaConstraintsTestInterface, CurrentDesignAndLiteralDesignNameAreNativeEquivalent)
{
  const auto current = read("set_max_fanout 8 [current_design]\nset_max_transition 0.5 [current_design]\nset_max_capacitance 0.4 [current_design]\n");
  const auto literal = read("set_max_fanout 8 top\nset_max_transition 0.5 top\nset_max_capacitance 0.4 top\n");
  ASSERT_TRUE(current.ok());
  ASSERT_TRUE(literal.ok());
  ASSERT_EQ(current.electrical_limits.size(), 3U);
  EXPECT_EQ(current.electrical_limits, literal.electrical_limits);
  icts::Config config;
  config.set_max_fanout(2U);
  config.set_max_buf_tran(0.1);
  config.set_max_sink_tran(0.1);
  config.set_max_cap(0.1);
  const auto budgets = icts::ApplyConstraintBudgets(literal.electrical_limits, config);
  EXPECT_EQ(config.get_max_fanout(), 8U);
  EXPECT_DOUBLE_EQ(config.get_max_buf_tran(), 0.5);
  EXPECT_DOUBLE_EQ(config.get_max_sink_tran(), 0.5);
  EXPECT_DOUBLE_EQ(config.get_max_cap(), 0.4);
  EXPECT_TRUE(std::ranges::all_of(budgets, [](const auto& row) -> bool { return row.from_sdc; }));
}

TEST_F(NativeStaConstraintsTestInterface, TclControlFlowAndSourcedFilesStayNative)
{
  std::ofstream(_directory / "child.sdc") << "set_max_fanout 7 [current_design]\n";
  const auto data = read("set target [current_design]\nif {[get_object_name $target] eq {top}} {source {" + (_directory / "child.sdc").string()
                         + "}}\ncreate_clock -name C -period 10 [get_ports clk]\nset_input_delay -clock C 1 [get_ports mode]\n");
  ASSERT_TRUE(data.ok());
  ASSERT_EQ(data.electrical_limits.size(), 1U);
  EXPECT_DOUBLE_EQ(data.electrical_limits.front().value, 7.0);
  ASSERT_EQ(data.clocks.size(), 1U);
  EXPECT_EQ(data.clocks.front().targets.front().name, "clk");
  EXPECT_EQ(data.input_delay_ports, (std::set<std::string>{"mode"}));
}

TEST_F(NativeStaConstraintsTestInterface, ScopedLimitsKeepIdentitySelectorsAndForce)
{
  const auto data = read(
      "create_clock -name C -period 10 [get_ports clk]\n"
      "set_max_fanout 3 [get_ports clk]\n"
      "set_max_transition 0.4 [current_design]\n"
      "set_max_transition -force 0.2 [get_ports mode]\n"
      "set_max_capacitance -force 0.1 [get_pins u0/Y]\n"
      "set_max_transition 0.15 [get_lib_pins BUF/A]\n"
      "set_max_transition -clock_path -rise 0.25 [get_clocks C]\n");
  ASSERT_TRUE(data.ok()) << (data.diagnostics.empty() ? "" : data.diagnostics.front());
  EXPECT_EQ(data.electrical_limits.size(), 6U);
  const auto find = [&](icts::SdcElectricalScope scope) -> std::vector<icts::SdcElectricalLimit>::const_iterator {
    return std::ranges::find(data.electrical_limits, scope, &icts::SdcElectricalLimit::scope);
  };
  const auto pin = find(icts::SdcElectricalScope::kPin);
  ASSERT_NE(pin, data.electrical_limits.end());
  EXPECT_EQ(pin->object_name, "u0/Y");
  EXPECT_TRUE(pin->force);
  const auto clock = find(icts::SdcElectricalScope::kClock);
  ASSERT_NE(clock, data.electrical_limits.end());
  EXPECT_EQ(clock->object_name, "C");
  EXPECT_TRUE(clock->clock_path);
  EXPECT_EQ(clock->transition, icts::SdcTransition::kRise);
  const auto lib_pin = find(icts::SdcElectricalScope::kLibPin);
  ASSERT_NE(lib_pin, data.electrical_limits.end());
  EXPECT_EQ(lib_pin->object_name, "L/BUF/A");
  icts::Config config;
  const auto rows = icts::ApplyConstraintBudgets(data.electrical_limits, config);
  EXPECT_EQ(config.get_max_fanout(), 32U);
  EXPECT_DOUBLE_EQ(config.get_sdc_max_transition_ns(), 0.4);
  EXPECT_FALSE(config.has_sdc_max_cap());
  EXPECT_FALSE(data.ignored.empty());
}

TEST_F(NativeStaConstraintsTestInterface, CaseTransitionsAreNotCoercedToConstants)
{
  const auto data = read("set_case_analysis rise [get_ports mode]\nset_case_analysis fall [get_pins u0/A]\nset_case_analysis 0 [get_ports extra]\n");
  ASSERT_TRUE(data.ok());
  ASSERT_EQ(data.case_analyses.size(), 3U);
  const auto find = [&](const std::string& name) -> std::vector<icts::SdcCaseAnalysis>::const_iterator {
    return std::ranges::find_if(data.case_analyses, [&](const auto& entry) -> bool { return entry.objects.front().name == name; });
  };
  ASSERT_NE(find("mode"), data.case_analyses.end());
  ASSERT_NE(find("u0/A"), data.case_analyses.end());
  ASSERT_NE(find("extra"), data.case_analyses.end());
  EXPECT_EQ(find("mode")->value, icts::SdcCaseValue::kRise);
  EXPECT_EQ(find("u0/A")->value, icts::SdcCaseValue::kFall);
  EXPECT_EQ(find("extra")->value, icts::SdcCaseValue::kZero);
  EXPECT_EQ(find("mode")->objects.front().kind, icts::SdcObjectKind::kPort);
  EXPECT_EQ(find("u0/A")->objects.front().kind, icts::SdcObjectKind::kPin);
}

TEST_F(NativeStaConstraintsTestInterface, GeneratedClockSnapshotOwnsNativeWaveformsAndDefinitions)
{
  const auto data = read(
      "create_clock -name C -period 10 -waveform {1 4} [get_ports clk]\n"
      "create_generated_clock -name G -source [get_ports clk] -master_clock C -edges {1 3 5} -edge_shift {0.1 0.2 0.3} [get_pins u0/Y]\n"
      "set_propagated_clock [get_clocks {C G}]\nset_clock_transition -rise -max 0.12 [get_clocks G]\n");
  ASSERT_TRUE(data.ok());
  ASSERT_EQ(data.clocks.size(), 2U);
  const auto generated = std::ranges::find(data.clocks, std::string("G"), &icts::SdcClockDecl::clock_name);
  ASSERT_NE(generated, data.clocks.end());
  EXPECT_EQ(generated->master_clock_name, "C");
  EXPECT_EQ(generated->generated_edges, (std::vector<double>{1, 3, 5}));
  EXPECT_EQ(generated->generated_edge_shifts_ns, (std::vector<double>{0.1, 0.2, 0.3}));
  EXPECT_TRUE(generated->waveform_resolved);
  EXPECT_NEAR(generated->period_ns, 20.2, 1e-12);
  EXPECT_EQ(data.propagated_clocks.size(), 2U);
  ASSERT_EQ(data.clock_transitions.size(), 1U);
  EXPECT_EQ(data.clock_transitions.front().transition, icts::SdcTransition::kRise);
  EXPECT_FALSE(data.clock_transitions.front().min);
  EXPECT_TRUE(data.clock_transitions.front().max);
}

TEST_F(NativeStaConstraintsTestInterface, GeneratedTransformFlagsRemainNativeFacts)
{
  const auto data = read(
      "create_clock -name C -period 10 [get_ports clk]\n"
      "create_generated_clock -name D -source [get_ports clk] -master_clock C -divide_by 2 -preinvert -add [get_pins u0/Y]\n"
      "create_generated_clock -name M -source [get_ports clk] -master_clock C -multiply_by 2 -duty_cycle 25 -invert -add [get_pins u0/Y]\n"
      "create_generated_clock -name B -source [get_ports clk] -master_clock C -combinational -add [get_pins u0/Y]\n");
  ASSERT_TRUE(data.ok());
  const auto find = [&](const std::string& name) -> std::vector<icts::SdcClockDecl>::const_iterator {
    return std::ranges::find(data.clocks, name, &icts::SdcClockDecl::clock_name);
  };
  const auto divide = find("D");
  const auto multiply = find("M");
  const auto combinational = find("B");
  ASSERT_NE(divide, data.clocks.end());
  ASSERT_NE(multiply, data.clocks.end());
  ASSERT_NE(combinational, data.clocks.end());
  EXPECT_TRUE(divide->divide_by_explicit);
  EXPECT_FALSE(divide->multiply_by_explicit);
  EXPECT_TRUE(divide->preinvert);
  EXPECT_DOUBLE_EQ(divide->divide_by, 2.0);
  EXPECT_EQ(divide->targets.front().name, "u0/Y");
  EXPECT_EQ(divide->targets.front().kind, icts::SdcObjectKind::kPin);
  EXPECT_TRUE(multiply->multiply_by_explicit);
  EXPECT_TRUE(multiply->invert);
  EXPECT_TRUE(multiply->add);
  EXPECT_EQ(multiply->duty_cycle_percent, std::optional<double>{25.0});
  EXPECT_TRUE(combinational->combinational);
  EXPECT_TRUE(combinational->waveform_resolved);
}

TEST_F(NativeStaConstraintsTestInterface, NativeLibertyUnitsNormalizeExactlyOnce)
{
  std::string library = kLibrary;
  library.replace(library.find("1ns"), 3U, "1ps");
  library.replace(library.find("(1, pf)"), 7U, "(1, ff)");
  ASSERT_TRUE(loadLibrary(library));
  const auto data = read("create_clock -name C -period 1000 [get_ports clk]\nset_max_transition 200 top\nset_max_capacitance 300 top\n");
  ASSERT_TRUE(data.ok());
  ASSERT_EQ(data.clocks.size(), 1U);
  EXPECT_DOUBLE_EQ(data.clocks.front().period_ns, 1.0);
  icts::Config config;
  static_cast<void>(icts::ApplyConstraintBudgets(data.electrical_limits, config));
  EXPECT_DOUBLE_EQ(config.get_sdc_max_transition_ns(), 0.2);
  EXPECT_DOUBLE_EQ(config.get_sdc_max_cap_pf(), 0.3);
}

TEST_F(NativeStaConstraintsTestInterface, NativeErrorsRejectAllPartialFactsAndRecover)
{
  for (const auto* command : {"unknown_sdc_command", "set_max_fanout -1 top", "set_max_transition 1 missing_design", "set_max_capacitance bad top"}) {
    SCOPED_TRACE(command);
    const auto invalid = read(std::string("create_clock -name C -period 10 [get_ports clk]\n") + command + "\n");
    EXPECT_FALSE(invalid.ok());
    EXPECT_FALSE(invalid.diagnostics.empty());
    EXPECT_TRUE(invalid.clocks.empty());
    EXPECT_TRUE(invalid.electrical_limits.empty());
    EXPECT_TRUE(read("set_max_fanout 8 top\n").ok());
  }
}

TEST_F(NativeStaConstraintsTestInterface, NeverDestroysAnotherOwnersSession)
{
  ista::DataManager::initInst();
  auto& network = ista::DataManager::getInst().getDatabase().network();
  network.setName("external_owner");
  const auto data = _db.source((_directory / "missing.sdc").string())->readClockData(_directory.string());
  EXPECT_FALSE(data.ok());
  EXPECT_TRUE(ista::DataManager::isInitialized());
  EXPECT_EQ(network.name(), "external_owner");
  ASSERT_FALSE(data.diagnostics.empty());
  EXPECT_EQ(data.diagnostics.front(), "native_sta_import:ista_session_in_use");
}

TEST_F(NativeStaConstraintsTestInterface, FailedNativeInitializationCanBeCleanedBeforeCalculatorExists)
{
  const auto sdc = (_directory / "valid.sdc").string();
  std::ofstream(sdc) << "set_max_fanout 8 top\n";
  const auto obstruction = (_directory / "obstruction").string();
  std::ofstream(obstruction) << "not a directory";
  const auto failed = _db.source(sdc)->readClockData(obstruction);
  EXPECT_FALSE(failed.ok());
  EXPECT_FALSE(ista::DataManager::isInitialized());
  EXPECT_FALSE(ista::STAInterface::getInst().isInitialized());
  EXPECT_TRUE(read("set_max_fanout 8 top\n").ok());
}

TEST_F(NativeStaConstraintsTestInterface, NativeNetworkErrorsReturnStatusWithoutExiting)
{
  auto& nets = _db.design().netlistStorage();
  const auto id = nets.findBlockTerm("clk");
  auto term = nets.blockTerm(id);
  term.direction = eccdb::DesignBlockTermDirection::kNone;
  nets.updateBlockTerm(id, term);
  const auto failed = read("set_max_fanout 8 top\n");
  EXPECT_FALSE(failed.ok());
  EXPECT_TRUE(failed.clocks.empty());
  term.direction = eccdb::DesignBlockTermDirection::kInput;
  nets.updateBlockTerm(id, term);
  EXPECT_TRUE(read("set_max_fanout 8 top\n").ok());
}

TEST_F(NativeStaConstraintsTestInterface, ConstraintInitializationLinksButDoesNotBuildTimingGraph)
{
  const auto path = (_directory / "model.sdc").string();
  std::ofstream(path) << "create_clock -name C -period 10 [get_ports clk]\n";
  bind(path);
  auto& sta = ista::STAInterface::getInst();
  std::string diagnostic;
  ASSERT_TRUE(sta.tryInitConstraints({{"-temp_directory_path", _directory.string()}, {"-thread_number", int32_t{1}}}, diagnostic)) << diagnostic;
  auto& database = ista::DataManager::getInst().getDatabase();
  EXPECT_EQ(database.network().name(), "top");
  EXPECT_TRUE(database.liberty().get_cell_map().contains("BUF"));
  EXPECT_TRUE(database.graph().vertices().empty());
  EXPECT_FALSE(sta.isModelReady());
  EXPECT_FALSE(sta.isTimingReady());
  const auto snapshot = icts::IstaConstraintReader::snapshot(database);
  sta.destroySTA();
  ASSERT_EQ(snapshot.clocks.size(), 1U);
  EXPECT_EQ(snapshot.clocks.front().clock_name, "C");
  EXPECT_EQ(snapshot.clocks.front().targets.front().name, "clk");
}

TEST_F(NativeStaConstraintsTestInterface, PortConstraintsMatchLinkedNetworkAndRetainTimingFacts)
{
  const auto path = (_directory / "port_timing.sdc").string();
  std::ofstream(path) << R"sdc(
create_clock -name C -period 10 [get_ports clk]
create_clock -name V -period 12
set inputs [remove_from_collection [all_inputs] [get_ports clk]]
set_input_delay 0.5 -max -rise -clock V -add_delay $inputs
set_output_delay 0.8 -min -fall -clock C [all_outputs]
set_multicycle_path 4 -setup -end -from [all_inputs] -to [all_outputs]
set_multicycle_path 3 -hold -end -from [all_inputs] -to [all_outputs]
set_false_path -rise_from [get_ports extra] -through [get_ports mode] -fall_through [get_ports clk] -to [all_outputs]
set_clock_groups -asynchronous -group [get_clocks C] -group [get_clocks V]
set_clock_uncertainty -setup 0.2 [get_clocks C]
set_clock_uncertainty -hold -rise_from [get_clocks V] -fall_to [get_clocks C] 0.1
set_load -max 0.02 [all_outputs]
set_load -min 0.01 [all_outputs]
foreach name {C V} {
  set timing_clock [get_clocks $name]
  set_max_transition 0.5 -clock_path $timing_clock
  set_max_transition 0.7 -data_path $timing_clock
}
set_max_capacitance -force 0.4 [get_ports out]
set_timing_derate -clock -late -rise 1.07
set_timing_derate -data -early -fall 0.95
set_max_fanout 8 [current_design]
)sdc";
  bind(path);
  const std::map<std::string, std::any> config{{"-temp_directory_path", _directory.string()}, {"-thread_number", int32_t{1}}};
  auto& sta = ista::STAInterface::getInst();
  std::string diagnostic;
  ASSERT_TRUE(sta.tryInitConstraints(config, diagnostic)) << diagnostic;
  const auto linked = icts::IstaConstraintReader::snapshot(STADM.getDatabase());
  const auto linked_derates = STADM.getDatabase().sdc().timingDerates().entries();
  const auto loads = [](const auto& sdc) {
    const auto& port = sdc.get_port_constraint_map().at("out");
    return std::array{port.get_load(ista::AnalysisType::kMin, ista::TransType::kRise), port.get_load(ista::AnalysisType::kMax, ista::TransType::kRise)};
  };
  const auto linked_loads = loads(STADM.getDatabase().sdc());
  sta.destroySTA();

  ASSERT_TRUE(sta.tryInitConstraints(config, diagnostic, true)) << diagnostic;
  EXPECT_TRUE(STADM.hasDeferredSdcNetwork());
  EXPECT_EQ(STADM.sdcNetworkRequests(), 0U);
  EXPECT_TRUE(STADM.firstSdcNetworkPromotionCommand().empty());
  EXPECT_EQ(STADM.getDatabase().sdc().timingDerates().entries(), linked_derates);
  EXPECT_FALSE(linked_derates.empty());
  EXPECT_EQ(loads(STADM.getDatabase().sdc()), linked_loads);
  EXPECT_EQ(linked_loads, (std::array{0.01, 0.02}));
  EXPECT_TRUE(STADM.getDatabase().network().instances().empty());
  const auto ports = icts::IstaConstraintReader::snapshot(STADM.getDatabase());
  sta.destroySTA();
  EXPECT_EQ(ports, linked);
  EXPECT_EQ(ports.clock_path_derate[0], (std::array{1.0, 1.0}));
  EXPECT_EQ(ports.clock_path_derate[1], (std::array{1.07, 1.0}));
  EXPECT_EQ(ports.data_path_derate[0], (std::array{1.0, 0.95}));
  EXPECT_EQ(ports.data_path_derate[1], (std::array{1.0, 1.0}));
  ASSERT_EQ(ports.io_delays.size(), 3U);
  EXPECT_EQ(ports.io_delays.front().clock_name, "V");
  EXPECT_DOUBLE_EQ(ports.io_delays.front().delay_ns, 0.5);
  const auto setup = std::ranges::find_if(ports.path_exceptions, [](const auto& path) { return path.setup_multiplier == 4; });
  ASSERT_NE(setup, ports.path_exceptions.end());
  EXPECT_TRUE(setup->setup_use_end_clock);
  const auto hold = std::ranges::find_if(ports.path_exceptions, [](const auto& path) { return path.hold_multiplier == 3; });
  ASSERT_NE(hold, ports.path_exceptions.end());
  EXPECT_TRUE(hold->hold_use_end_clock);
  const auto& through = ports.path_exceptions.back().through;
  ASSERT_EQ(through.size(), 2U);
  ASSERT_EQ(through[0].objects.size(), 1U);
  ASSERT_EQ(through[1].objects.size(), 1U);
  EXPECT_EQ(through[0].objects[0], (icts::SdcObjectRef{icts::SdcObjectKind::kPort, "mode"}));
  EXPECT_EQ(through[1].objects[0], (icts::SdcObjectRef{icts::SdcObjectKind::kPort, "clk"}));
  EXPECT_EQ(through[1].transition, icts::SdcTransition::kFall);
  ASSERT_EQ(ports.clocks.size(), 2U);
  EXPECT_DOUBLE_EQ(ports.clocks.front().setup_uncertainty_ns, 0.2);
  ASSERT_EQ(ports.clock_groups.size(), 1U);
  EXPECT_EQ(ports.clock_groups.front().groups, (std::vector<std::set<std::string>>{{"C"}, {"V"}}));
  ASSERT_EQ(ports.clock_uncertainties.size(), 1U);
  EXPECT_EQ(ports.clock_uncertainties.front().to_transition, icts::SdcTransition::kFall);
}

TEST_F(NativeStaConstraintsTestInterface, RecordsFirstFullNetworkPromotion)
{
  const auto path = (_directory / "promotion.sdc").string();
  std::ofstream(path) << "set inputs [get_ports clk]\ncreate_clock -name C -period 10 $inputs\n"
                         "get_nets *\nget_cells *\nset_case_analysis 0 $inputs\n";
  bind(path);
  auto& sta = ista::STAInterface::getInst();
  std::string diagnostic;
  ASSERT_TRUE(sta.tryInitConstraints({{"-temp_directory_path", _directory.string()}, {"-thread_number", int32_t{1}}}, diagnostic, true)) << diagnostic;
  EXPECT_FALSE(STADM.hasDeferredSdcNetwork());
  EXPECT_EQ(STADM.sdcNetworkRequests(), 1U);
  EXPECT_EQ(STADM.firstSdcNetworkPromotionCommand(), "get_nets");
  EXPECT_TRUE(STADM.getDatabase().network().instances().contains("u0"));
  const auto snapshot = icts::IstaConstraintReader::snapshot(STADM.getDatabase());
  ASSERT_EQ(snapshot.clocks.size(), 1U);
  EXPECT_EQ(snapshot.clocks.front().clock_name, "C");
  ASSERT_EQ(snapshot.case_analyses.size(), 1U);
  ASSERT_EQ(snapshot.case_analyses.front().objects.size(), 1U);
  EXPECT_EQ(snapshot.case_analyses.front().objects.front().name, "clk");
  sta.destroySTA();
}

TEST_F(NativeStaConstraintsTestInterface, KeepsBoundLibraryAndRejectsMissingSignalModel)
{
  const auto path = (_directory / "stale.sdc").string();
  std::ofstream(path) << "set_max_fanout 8 top\n";
  const auto original = _db.source(path);
  std::string other = kLibrary;
  other.replace(other.find("BUF"), 3, "INV");
  ASSERT_TRUE(loadLibrary(other));
  const auto data = _db.source(path)->readClockData(_directory.string());
  EXPECT_FALSE(data.ok());
  EXPECT_FALSE(ista::DataManager::isInitialized());
  EXPECT_TRUE(data.electrical_limits.empty());
  ASSERT_FALSE(data.diagnostics.empty());
  EXPECT_NE(data.diagnostics.front().find("BUF"), std::string::npos);
  EXPECT_TRUE(original->readClockData(_directory.string()).ok());
}

TEST_F(NativeStaConstraintsTestInterface, RepeatedDesignConstraintsKeepTheNativeLastValue)
{
  const auto data = read(
      "set_max_fanout 2 top\nset_max_fanout 8 [current_design]\n"
      "set_max_transition 0.1 top\nset_max_transition 0.5 top\n"
      "set_max_capacitance 0.1 top\nset_max_capacitance 0.6 top\n");
  ASSERT_TRUE(data.ok());
  icts::Config config;
  static_cast<void>(icts::ApplyConstraintBudgets(data.electrical_limits, config));
  EXPECT_EQ(config.get_max_fanout(), 8U);
  EXPECT_DOUBLE_EQ(config.get_max_buf_tran(), 0.5);
  EXPECT_DOUBLE_EQ(config.get_max_cap(), 0.6);
}

TEST_F(NativeStaConstraintsTestInterface, MissingFileDoesNotCreateSession)
{
  const auto data = _db.source((_directory / "missing.sdc").string())->readClockData(_directory.string());
  EXPECT_FALSE(data.ok());
  EXPECT_FALSE(ista::DataManager::isInitialized());
  EXPECT_TRUE(data.clocks.empty());
}

TEST_F(NativeStaConstraintsTestInterface, DontTouchNetworkPropagatesAcrossCombinationalBuffersAndStopsAtSequentialPins)
{
  const auto master = _db.library().cellMasterStorage().findCellMaster("BUF");
  ASSERT_TRUE(master);
  const auto ff_master = addCell("DFF", {"CK", "D"}, {"Q"});
  const std::string chain_lib = std::string(kLibrary).substr(0, std::string(kLibrary).rfind('}'))
                                + "  cell(DFF) {\n"
                                  "    area : 2;\n"
                                  "    ff(IQ, IQN) { clocked_on : \"CK\"; next_state : \"D\"; }\n"
                                  "    pin(CK) { direction : input; clock : true; capacitance : 0.01; }\n"
                                  "    pin(D) {\n"
                                  "      direction : input;\n"
                                  "      capacitance : 0.01;\n"
                                  "      timing() {\n"
                                  "        related_pin : \"CK\";\n"
                                  "        timing_type : setup_rising;\n"
                                  "        rise_constraint(scalar) { values(\"0.1\"); }\n"
                                  "        fall_constraint(scalar) { values(\"0.1\"); }\n"
                                  "      }\n"
                                  "    }\n"
                                  "    pin(Q) { direction : output; function : \"IQ\"; }\n"
                                  "  }\n}\n";
  ASSERT_TRUE(loadLibrary(chain_lib));

  const auto b1 = instance("u_chain_b1", master);
  const auto b2 = instance("u_chain_b2", master);
  const auto ff = instance("u_chain_ff", ff_master);
  const auto net0 = net("chain_src", eccdb::DesignSignalUse::kClock);
  const auto net1 = net("chain_n1", eccdb::DesignSignalUse::kClock);
  const auto net2 = net("chain_n2", eccdb::DesignSignalUse::kClock);
  port("chain_clk", net0);
  connect(b1, "A", net0);
  connect(b1, "Y", net1);
  connect(b2, "A", net1);
  connect(b2, "Y", net2);
  connect(ff, "CK", net2);
  connect(ff, "Q", net("chain_q"));
  const auto data = read("create_clock -name CHAIN -period 4 [get_ports chain_clk]\nset_dont_touch_network [get_clocks CHAIN]\n");
  ASSERT_TRUE(data.ok()) << (data.diagnostics.empty() ? "" : data.diagnostics.front());
  EXPECT_TRUE(data.dont_touch_nets.contains("chain_src"));
  EXPECT_TRUE(data.dont_touch_nets.contains("chain_n1"));
  EXPECT_TRUE(data.dont_touch_nets.contains("chain_n2"));
  EXPECT_TRUE(data.dont_touch_insts.contains("u_chain_b1"));
  EXPECT_TRUE(data.dont_touch_insts.contains("u_chain_b2"));
  EXPECT_FALSE(data.dont_touch_insts.contains("u_chain_ff"));
  EXPECT_FALSE(data.dont_touch_nets.contains("chain_q"));
}

TEST_F(NativeStaConstraintsTestInterface, DontTouchNetworkIsolatesMultiOutputArcsAndAvoidsPortNetNameCollisions)
{
  const auto dual_master = addCell("DUAL_BUF", {"A", "B"}, {"Y", "Z"});
  const auto ff_master = addCell("DFF", {"CK", "D"}, {"Q"});
  const std::string ext_lib
      = std::string(kLibrary).substr(0, std::string(kLibrary).rfind('}'))
        + "  cell(DUAL_BUF) {\n"
          "    area : 2;\n"
          "    pin(A) { direction : input; capacitance : 0.01; }\n"
          "    pin(B) { direction : input; capacitance : 0.01; }\n"
          "    pin(Y) {\n"
          "      direction : output; function : \"A\";\n"
          "      timing() { related_pin : \"A\"; timing_sense : positive_unate; cell_rise(scalar) { values(\"0.1\"); } }\n"
          "    }\n"
          "    pin(Z) {\n"
          "      direction : output; function : \"B\";\n"
          "      timing() { related_pin : \"B\"; timing_sense : positive_unate; cell_rise(scalar) { values(\"0.1\"); } }\n"
          "    }\n"
          "  }\n"
          "  cell(DFF) {\n"
          "    area : 2;\n"
          "    ff(IQ, IQN) { clocked_on : \"CK\"; next_state : \"D\"; }\n"
          "    pin(CK) { direction : input; clock : true; capacitance : 0.01; }\n"
          "    pin(D) {\n"
          "      direction : input; capacitance : 0.01;\n"
          "      timing() { related_pin : \"CK\"; timing_type : setup_rising; rise_constraint(scalar) { values(\"0.1\"); } fall_constraint(scalar) { values(\"0.1\"); } }\n"
          "    }\n"
          "    pin(Q) { direction : output; function : \"IQ\"; }\n"
          "  }\n}\n";
  ASSERT_TRUE(loadLibrary(ext_lib));

  const auto dual = instance("u_dual", dual_master);
  const auto ff = instance("u_col_ff", ff_master);
  const auto n_port = net("col_port_net", eccdb::DesignSignalUse::kClock);
  const auto n_b = net("b_in_net", eccdb::DesignSignalUse::kClock);
  port("COL_CLK", n_port);
  port("B_CLK", n_b);
  connect(dual, "A", n_port);
  connect(dual, "B", n_b);
  connect(dual, "Y", net("y_out_net", eccdb::DesignSignalUse::kClock));
  connect(dual, "Z", net("z_out_net", eccdb::DesignSignalUse::kClock));
  connect(ff, "CK", net("COL_CLK", eccdb::DesignSignalUse::kClock));
  const auto clock_only = read("create_clock -name C_COL -period 4 [get_ports COL_CLK]\n");
  ASSERT_TRUE(clock_only.ok());
  EXPECT_EQ(clock_only.constrained_nets, (std::set<std::string>{"col_port_net"}));

  const auto data = read(
      "create_clock -name C_COL -period 4 [get_ports COL_CLK]\n"
      "set_dont_touch_network [get_clocks C_COL]\n");
  ASSERT_TRUE(data.ok()) << (data.diagnostics.empty() ? "" : data.diagnostics.front());
  EXPECT_TRUE(data.dont_touch_nets.contains("col_port_net"));
  EXPECT_TRUE(data.dont_touch_nets.contains("y_out_net"));
  EXPECT_FALSE(data.dont_touch_nets.contains("b_in_net"));
  EXPECT_FALSE(data.dont_touch_nets.contains("z_out_net"));
  EXPECT_FALSE(data.dont_touch_nets.contains("COL_CLK"));
}

}  // namespace
}  // namespace icts_test

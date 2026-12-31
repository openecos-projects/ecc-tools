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
 * @file FastSTAInputFactsTest.cc
 * @author Dawn Li (dawnli619215645@gmail.com)
 * @date 2026-09-13
 * @brief Parsed Liberty and SDC facts must retain their meaning through timing evaluation.
 */

#include <unistd.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <iterator>
#include <map>
#include <optional>
#include <ranges>
#include <string>
#include <system_error>
#include <unordered_map>
#include <utility>
#include <vector>

#include "DataManager.hpp"
#include "Database.hpp"
#if __has_include(<tcl8.6/tcl.h>)
#include <tcl8.6/tcl.h>
#else
#include <tcl.h>
#endif

#include "FastSTA.hh"
#include "FastSTAConstraints.hh"
#include "FastSTALogicAnalysis.hh"
#include "FastSTAPower.hh"
#include "FastSTATiming.hh"
#include "IdbCellMaster.h"
#include "IdbLayout.h"
#include "IdbUnits.h"
#include "IstaConstraintReader.hh"
#include "SdcCommand.hpp"
#include "TimingConstraints.hh"
#include "dm_config.h"
#include "fixture/FastSTATestModel.hh"
#include "gtest/gtest.h"
#include "idm.h"
#include "io/Wrapper.hh"
#include "liberty/FastSTALiberty.hh"
#include "liberty/Lib.hh"
#include "liberty_model/FastSTALibertyModel.hh"
#include "network/Instance.hpp"
#include "network/Net.hpp"
#include "network/Network.hpp"
#include "network/Pin.hpp"
#include "state/FastSTAClockNetParasitic.hh"
#include "state/FastSTAClockState.hh"
#include "timing/FastSTADmpCeff.hh"

namespace icts_test {
namespace {

// Set up native Network objects for value-consumer tests. Parsing is exclusively
// iSTA's frontend; the production loaded-iDB lifecycle has its own adapter tests.
auto NativeConstraintFacts(const std::string& path, const std::vector<std::string>& extra_pin_names = {},
                           const std::vector<std::string>& extra_inst_names = {}, const std::vector<std::string>& extra_net_names = {}) -> icts::SdcClockData
{
  EXPECT_FALSE(ista::DataManager::isInitialized());
  ista::DataManager::initInst();
  struct OwnedDatabase
  {
    ~OwnedDatabase() { ista::DataManager::destroyInst(); }
  } owned;
  auto& database = ista::DataManager::getInst().getDatabase();
  database.network().setName("input_facts");
  for (const std::string name : {"clk", "clkA", "clkB", "out", "branch", "nested", "inst/A", "buf/A", "buf/Y"}) {
    auto& pin = database.network().pins()[name];
    pin.set_full_name(name);
    pin.set_pin_name(name);
    pin.set_is_port(name.find('/') == std::string::npos);
    if (!pin.get_is_port()) {
      pin.set_instance_name(name == "inst/A" ? "inst" : "buf");
      pin.set_pin_name(name == "buf/Y" ? "Y" : "A");
    }
  }
  for (const auto& name : extra_pin_names) {
    auto& pin = database.network().pins()[name];
    pin.set_full_name(name);
    pin.set_pin_name(name);
    pin.set_is_port(name.find('/') == std::string::npos);
    const auto separator = name.find('/');
    if (separator != std::string::npos) {
      pin.set_instance_name(name.substr(0U, separator));
      pin.set_pin_name(name.substr(separator + 1U));
    }
  }
  // Match the root fanout in ParsedClockGraph during SDC source resolution.
  auto& root = database.network().nets()["root"];
  root.set_net_name("root");
  root.set_pin_name_list({"clkB", "out", "branch"});
  for (const auto& name : root.get_pin_name_list()) {
    auto& pin = database.network().pins().at(name);
    pin.set_net_name(database.strings(), "root");
    pin.set_direction(name == "clkB" ? ista::PinDirection::kInput : ista::PinDirection::kOutput);
  }
  if (database.network().pins().contains("u_div/CK")) {
    auto& clk_src = database.network().nets()["clk_src"];
    clk_src.set_net_name("clk_src");
    clk_src.set_pin_name_list({"clk", "u_div/CK"});
    auto& clk_port = database.network().pins().at("clk");
    clk_port.set_net_name(database.strings(), "clk_src");
    clk_port.set_direction(ista::PinDirection::kInput);
    auto& div_ck = database.network().pins().at("u_div/CK");
    div_ck.set_net_name(database.strings(), "clk_src");
    div_ck.set_direction(ista::PinDirection::kInput);
  }
  for (const auto& name : extra_inst_names) {
    auto& inst = database.network().instances()[name];
    inst.set_instance_name(name);
  }
  for (const auto& name : extra_net_names) {
    auto& net = database.network().nets()[name];
    net.set_net_name(name);
  }
  ista::SdcCommand interpreter;
  ista::sdc::registerSdcCommands(interpreter);
  EXPECT_EQ(interpreter.evalScriptFile(path), TCL_OK) << Tcl_GetStringResult(interpreter.getInterp());
  return icts::IstaConstraintReader::snapshot(database);
}

class ScopedTimingInput
{
 public:
  explicit ScopedTimingInput(const std::string& text)
  {
    auto name = (std::filesystem::temp_directory_path() / "icts-input-facts-XXXXXX").string();
    const auto descriptor = mkstemp(name.data());
    if (descriptor >= 0) {
      close(descriptor);
      _path = std::move(name);
      std::ofstream stream(_path);
      stream << text;
      _ready = stream.good();
    }
  }
  ~ScopedTimingInput()
  {
    std::error_code error;
    std::filesystem::remove(_path, error);
  }
  auto path() const -> const std::string& { return _path; }
  auto ready() const -> bool { return _ready; }

 private:
  std::string _path;
  bool _ready = false;
};

auto ReplaceInput(std::string text, const std::string& from, const std::string& to) -> std::string
{
  const auto position = text.find(from);
  EXPECT_NE(position, std::string::npos);
  if (position != std::string::npos) {
    text.replace(position, from.size(), to);
  }
  return text;
}

class FastSTAInputFactsTestInterface : public ::testing::Test
{
 protected:
  void SetUp() override
  {
    std::ifstream stream(std::filesystem::path(__FILE__).parent_path() / "FastSTAContracts.lib");
    ASSERT_TRUE(stream.good());
    _library.assign(std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>());
    _layout.get_units()->set_microns_dbu(1000);
    auto* master = _layout.get_cell_master_list()->set_cell_master("GOODBUF");
    master->set_width(1000U);
    master->set_height(1000U);
    _wrapper.set_idb_layout(&_layout);
  }

  auto loadModel(const std::string& text) -> std::optional<icts::FastStaLibertyCell>
  {
    const ScopedTimingInput input(text);
    if (!input.ready()) {
      ADD_FAILURE() << "Could not write Liberty input";
      return std::nullopt;
    }
    dmInst->get_config().set_lib_paths({input.path()});
    if (!dmInst->readLib({input.path()})) {
      ADD_FAILURE() << "Could not parse Liberty input";
      return std::nullopt;
    }
    return icts::FastStaLiberty::extractBufferCell(_wrapper, "GOODBUF");
  }

  std::string _library;
  idb::IdbLayout _layout;
  icts::Wrapper _wrapper;
};

TEST_F(FastSTAInputFactsTestInterface, ConstructionAndPropagationShareTableSlewAcrossDeratesAndTimeUnits)
{
  for (const double derate : {0.5, 1.0, 2.0}) {
    for (const bool picoseconds : {false, true}) {
      SCOPED_TRACE(::testing::Message() << "derate=" << derate << ", ps=" << picoseconds);
      auto text
          = ReplaceInput(_library, "delay_model : table_lookup;", "delay_model : table_lookup;\n  slew_derate_from_library : " + std::to_string(derate) + ";");
      if (picoseconds)
        text = ReplaceInput(std::move(text), "time_unit : \"1ns\";", "time_unit : \"1ps\";");
      const auto model = loadModel(text);
      if (!model.has_value()) {
        ADD_FAILURE() << "Expected the parsed derated Liberty model";
        return;
      }
      const double unit = picoseconds ? 0.001 : 1.0;
      // This fixture declares constant rise/fall values 0.04/0.08. The
      // construction scalar is their maximum in the propagated table units.
      double maximum_slew = 0.0;
      const icts::FastStaPiModel pi{.near_cap_pf = 0.1};
      for (const auto edge : {icts::FastStaTransition::kRise, icts::FastStaTransition::kFall}) {
        const auto propagated = icts::FastStaDmpCeff::calcDriverTiming(*model, pi, edge, 0.05);
        ASSERT_TRUE(propagated.valid);
        maximum_slew = std::max(maximum_slew, propagated.driver_slew_ns);
      }
      EXPECT_NEAR(maximum_slew, 0.08 * unit, 1e-12);
    }
  }
}

TEST_F(FastSTAInputFactsTestInterface, SourceToSequentialPinsUsesTheirLibraryWithUnrelatedIoLoaded)
{
  const ScopedTimingInput standard_cells(ReplaceInput(_library, "nom_voltage : 1;", "nom_voltage : 1.08;"));
  const ScopedTimingInput io_cells("library(IO) { nom_voltage : 2.97; cell(IOPAD) { area : 1; } }");
  ASSERT_TRUE(standard_cells.ready());
  ASSERT_TRUE(io_cells.ready());
  icts::FastStaContext context;
  context.wrapper = &_wrapper;
  context.clock_period_ns = 10.0;
  context.clock_timing_valid = true;
  icts::FastStaNode clock_source;
  clock_source.kind = icts::FastStaNodeKind::kSource;
  clock_source.setName("clk");
  icts::FastStaNode clock_sink;
  clock_sink.kind = icts::FastStaNodeKind::kSink;
  clock_sink.setName("ff/CLK");
  clock_sink.setCellMaster("SEQ");
  context.nodes = {std::move(clock_source), std::move(clock_sink)};
  icts::FastStaNet clock_net;
  clock_net.setName("clk");
  clock_net.driver_node_id = 0U;
  clock_net.mutableLoads() = {1U};
  clock_net.load_cap_pf = 0.01;
  context.nets = {std::move(clock_net)};
  ASSERT_TRUE(context.liberty_cell_by_master.empty());

  // Loading order must not select a different supply for the same clock net.
  for (const auto& paths :
       {std::vector<std::string>{standard_cells.path(), io_cells.path()}, std::vector<std::string>{io_cells.path(), standard_cells.path()}}) {
    dmInst->get_config().set_lib_paths(paths);
    ASSERT_TRUE(dmInst->readLib(paths));
    ASSERT_TRUE(icts::FastStaPower::update(context));
    EXPECT_NEAR(context.power.switching_power_w, 0.01e-12 * 1.08 * 1.08 / 10e-9, 1e-18);
  }
}

TEST_F(FastSTAInputFactsTestInterface, ParsedLeakageDistinguishesMissingZeroPositiveAndInvalid)
{
  const auto zero = loadModel(_library);
  if (!zero.has_value()) {
    FAIL() << "Expected zero to have a value.";
  }
  if (!zero->leakage_power_w.has_value()) {
    FAIL() << "Expected zero->leakage_power_w to have a value.";
  }
  EXPECT_DOUBLE_EQ(*zero->leakage_power_w, 0.0);
  EXPECT_TRUE(_wrapper.findLibertyCell("GOODBUF")->has_cell_leakage_power());

  const auto missing = loadModel(ReplaceInput(_library, "cell_leakage_power : 0;", ""));
  if (!missing.has_value()) {
    FAIL() << "Expected missing to have a value.";
  }
  EXPECT_FALSE(missing->leakage_power_w.has_value());
  EXPECT_FALSE(_wrapper.findLibertyCell("GOODBUF")->has_cell_leakage_power());

  const auto positive = loadModel(ReplaceInput(_library, "cell_leakage_power : 0;", "cell_leakage_power : 2000000;"));
  if (!positive.has_value()) {
    FAIL() << "Expected positive to have a value.";
  }
  if (!positive->leakage_power_w.has_value()) {
    FAIL() << "Expected positive->leakage_power_w to have a value.";
  }
  EXPECT_DOUBLE_EQ(*positive->leakage_power_w, 0.002);

  const auto invalid = loadModel(ReplaceInput(_library, "cell_leakage_power : 0;", "cell_leakage_power : -1; leakage_power() { value : 0; }"));
  if (!invalid.has_value()) {
    FAIL() << "Expected invalid to have a value.";
  }
  EXPECT_FALSE(invalid->leakage_power_w.has_value());

  const auto group = loadModel(ReplaceInput(_library, "cell_leakage_power : 0;", "leakage_power() { value : 0; }"));
  if (!group.has_value()) {
    FAIL() << "Expected group to have a value.";
  }
  if (!group->leakage_power_w.has_value()) {
    FAIL() << "Expected group->leakage_power_w to have a value.";
  }
  EXPECT_DOUBLE_EQ(*group->leakage_power_w, 0.0);
}

TEST(FastSTAParsedInputTest, LeakagePresenceSurvivesMove)
{
  idb::LibCell original("original", nullptr);
  EXPECT_FALSE(original.has_cell_leakage_power());
  original.set_cell_leakage_power(0.0);
  idb::LibCell moved(std::move(original));
  EXPECT_TRUE(moved.has_cell_leakage_power());
  EXPECT_DOUBLE_EQ(moved.get_cell_leakage_power(), 0.0);
  idb::LibCell assigned("assigned", nullptr);
  assigned = std::move(moved);
  EXPECT_TRUE(assigned.has_cell_leakage_power());
  EXPECT_DOUBLE_EQ(assigned.get_cell_leakage_power(), 0.0);
  idb::LibCell absent("absent", nullptr);
  assigned = std::move(absent);
  EXPECT_FALSE(assigned.has_cell_leakage_power());
}

TEST_F(FastSTAInputFactsTestInterface, ExplicitSdcUnitsCannotSupplyMissingLibertyUnits)
{
  const ScopedTimingInput sdc("set_units -time ns -capacitance pf\ncreate_clock -name clk -period 10\n");
  ASSERT_TRUE(sdc.ready());
  const auto constraints = NativeConstraintFacts(sdc.path());
  ASSERT_EQ(constraints.clocks.size(), 1U);
  EXPECT_DOUBLE_EQ(constraints.clocks.front().period_ns, 10.0);
  EXPECT_FALSE(loadModel(ReplaceInput(_library, "time_unit : \"1ns\";", "")).has_value());
  EXPECT_FALSE(loadModel(ReplaceInput(_library, "capacitive_load_unit(1, pf);", "")).has_value());
  // Unsupported multipliers are rejected by the shared parser before model extraction.
  const ScopedTimingInput unsupported_units(ReplaceInput(_library, "capacitive_load_unit(1, pf);", "capacitive_load_unit(1.5, pf);"));
  ASSERT_TRUE(unsupported_units.ready());
  EXPECT_FALSE(dmInst->readLib({unsupported_units.path()}));
  EXPECT_TRUE(loadModel(_library).has_value());
}

TEST(FastSTAParsedInputTest, NativeBoundNamesAreExactIdentitiesNotPatterns)
{
  icts::FastStaContext context;
  context.nodes.resize(2U);
  context.nodes.at(0U).setName("bus[0]");
  context.nodes.at(0U).top_level = true;
  context.nodes.at(1U).setName("bus0");
  context.nodes.at(1U).top_level = true;
  const icts::SdcObjectRef bound{.kind = icts::SdcObjectKind::kPort, .name = "bus[0]"};
  EXPECT_TRUE(icts::FastStaConstraints::matches(context, bound, 0U));
  EXPECT_FALSE(icts::FastStaConstraints::matches(context, bound, 1U));
  const icts::SdcObjectRef literal_star{.kind = icts::SdcObjectKind::kClock, .name = "*"};
  EXPECT_FALSE(icts::FastStaConstraints::matches(context, literal_star, 0U, "C"));
}

auto MakeNamedNet(std::string name, icts::FastStaNodeId driver, std::initializer_list<icts::FastStaNodeId> loads) -> icts::FastStaNet
{
  icts::FastStaNet net;
  net.setName(std::move(name));
  net.setDriver(driver);
  net.mutableLoads() = loads;
  return net;
}

auto ParsedClockGraph(const std::string& commands) -> icts::FastStaContext
{
  const ScopedTimingInput sdc("create_clock -name A -period 10 [get_ports clkA]\ncreate_clock -name B -period 20 [get_ports clkB]\n" + commands);
  EXPECT_TRUE(sdc.ready());
  icts::FastStaContext context;
  context.constraints = NativeConstraintFacts(sdc.path());
  EXPECT_TRUE(context.constraints.ok());
  for (const auto* name : {"clkA", "clkB", "out", "branch", "nested", "inst/A"}) {
    icts::FastStaNode node;
    node.setName(name);
    node.top_level = node.name() != "inst/A";
    node.input = node.name() == "clkA" || node.name() == "clkB" || !node.top_level;
    node.output = !node.input;
    node.domain = icts::FastStaNodeDomain::kLogic;
    node.kind = node.input ? icts::FastStaNodeKind::kSource : icts::FastStaNodeKind::kSink;
    node.input_cap_profile_available = true;
    context.node_id_by_name[node.name()] = context.nodes.size();
    context.nodes.push_back(std::move(node));
  }
  context.nodes.at(1U).output_net_ids = {0U};
  context.nodes.at(2U).incoming_net_id = 0U;
  context.nodes.at(3U).incoming_net_id = 0U;
  context.nodes.at(2U).output_net_ids = {1U};
  context.nodes.at(4U).incoming_net_id = 1U;
  context.nets = {MakeNamedNet("root", 1U, {2U, 3U}), MakeNamedNet("child", 2U, {4U})};
  return context;
}

TEST(FastSTAParsedInputTest, GeneratedClockRequiresItsActualMasterAndSourcePath)
{
  const auto correct = std::string("create_generated_clock -name G -source [get_ports clkB] -master_clock B -divide_by 2 [get_ports out]\n");
  auto context = ParsedClockGraph(correct);
  const auto good_error = icts::FastStaConstraints::prepare(context);
  ASSERT_FALSE(good_error.has_value()) << good_error.value_or("");
  const auto* generated = icts::FastStaConstraints::clock(context, "G");
  ASSERT_NE(generated, nullptr);
  EXPECT_DOUBLE_EQ(generated->period_ns, 40.0);
  EXPECT_EQ(context.nodes.at(2U).side().clock_name, "G");

  // The reader rejects unreachable masters. Inject inconsistent snapshots after
  // parsing to exercise FastSTA's independent graph checks.
  auto wrong_master = ParsedClockGraph(correct);
  auto mismatched = std::ranges::find(wrong_master.constraints.clocks, "G", &icts::SdcClockDecl::clock_name);
  ASSERT_NE(mismatched, wrong_master.constraints.clocks.end());
  mismatched->master_clock_name = "A";
  const auto master_error = icts::FastStaConstraints::prepare(wrong_master);
  if (!master_error.has_value()) {
    FAIL() << "Expected master_error to have a value.";
  }
  EXPECT_EQ(*master_error, "generated_clock_source_master_mismatch:G");

  // A target the clock graph cannot reach from the source is a warning, not an error:
  // a black-box boundary (e.g. a PLL output) sits in between, and the waveform is
  // resolved from the declaration itself.
  auto wrong_branch = ParsedClockGraph(ReplaceInput(correct, "[get_ports clkB]", "[get_ports branch]"));
  const auto path_error = icts::FastStaConstraints::prepare(wrong_branch);
  ASSERT_FALSE(path_error.has_value()) << path_error.value_or("");
  ASSERT_NE(icts::FastStaConstraints::clock(wrong_branch, "G"), nullptr);
  EXPECT_DOUBLE_EQ(icts::FastStaConstraints::clock(wrong_branch, "G")->period_ns, 40.0);

  auto no_clock = ParsedClockGraph(correct);
  auto missing = std::ranges::find(no_clock.constraints.clocks, "G", &icts::SdcClockDecl::clock_name);
  ASSERT_NE(missing, no_clock.constraints.clocks.end());
  missing->generated_sources = {{.kind = icts::SdcObjectKind::kPin, .name = "inst/A"}};
  const auto missing_error = icts::FastStaConstraints::prepare(no_clock);
  if (!missing_error.has_value()) {
    FAIL() << "Expected missing_error to have a value.";
  }
  EXPECT_EQ(*missing_error, "generated_clock_source_unavailable:G");

  auto implicit = ParsedClockGraph(ReplaceInput(correct, "-master_clock B ", ""));
  const auto implicit_error = icts::FastStaConstraints::prepare(implicit);
  ASSERT_FALSE(implicit_error.has_value()) << implicit_error.value_or("");
  EXPECT_EQ(icts::FastStaConstraints::clock(implicit, "G")->master_clock_name, "B");

  auto nested = ParsedClockGraph(correct + "create_generated_clock -name H -source [get_ports out] -master_clock G -divide_by 2 [get_ports nested]\n");
  const auto nested_error = icts::FastStaConstraints::prepare(nested);
  ASSERT_FALSE(nested_error.has_value()) << nested_error.value_or("");
  EXPECT_DOUBLE_EQ(icts::FastStaConstraints::clock(nested, "H")->period_ns, 80.0);
  EXPECT_EQ(nested.nodes.at(4U).side().clock_name, "H");
}

TEST(FastSTAParsedInputTest, GeneratedClockSeedsBlackBoxTargetAndDownstreamClockTree)
{
  const ScopedTimingInput sdc(
      "create_clock -name REF -period 10 [get_ports ref]\n"
      "create_generated_clock -name PLL -source [get_ports ref] -master_clock REF -divide_by 2 [get_pins PLL/CKOUT]\n");
  ASSERT_TRUE(sdc.ready());
  icts::FastStaContext context;
  context.constraints = NativeConstraintFacts(sdc.path(), {"ref", "PLL/CKOUT"});
  ASSERT_TRUE(context.constraints.ok());
  context.nodes = {
      icts::MakeFastStaNode({.kind = icts::FastStaNodeKind::kSource,
                             .name = "ref",
                             .output_net_ids = {},
                             .top_level = true,
                             .domain = icts::FastStaNodeDomain::kLogic,
                             .input = true}),
      icts::MakeFastStaNode(
          {.kind = icts::FastStaNodeKind::kSink, .name = "PLL/CKOUT", .output_net_ids = {}, .domain = icts::FastStaNodeDomain::kLogic, .output = true}),
      icts::MakeFastStaNode({.kind = icts::FastStaNodeKind::kBufferInput,
                             .name = "buf/A",
                             .inst_name = "buf",
                             .output_net_ids = {},
                             .domain = icts::FastStaNodeDomain::kLogic,
                             .input = true}),
      icts::MakeFastStaNode({.kind = icts::FastStaNodeKind::kBufferOutput,
                             .name = "buf/Y",
                             .inst_name = "buf",
                             .output_net_ids = {},
                             .domain = icts::FastStaNodeDomain::kLogic,
                             .output = true}),
      icts::MakeFastStaNode({.kind = icts::FastStaNodeKind::kSink,
                             .name = "sink/CLK",
                             .inst_name = "sink",
                             .output_net_ids = {},
                             .domain = icts::FastStaNodeDomain::kLogic,
                             .input = true}),
  };
  context.nodes[2].setPinName("A");
  context.nodes[3].setPinName("Y");
  context.nodes[4].setPinName("CLK");
  context.nodes.at(0U).output_net_ids = {};
  context.nodes.at(1U).output_net_ids = {0U};
  context.nodes.at(2U).incoming_net_id = 0U;
  context.nodes.at(3U).output_net_ids = {1U};
  context.nodes.at(4U).incoming_net_id = 1U;
  context.nets = {
      MakeNamedNet("pll_clock", 1U, {2U}),
      MakeNamedNet("leaf_clock", 3U, {4U}),
  };
  context.buffer_input_node_id_by_inst = {{"buf", 2U}};
  context.buffer_output_node_id_by_inst = {{"buf", 3U}};

  const auto error = icts::FastStaConstraints::prepare(context);
  ASSERT_FALSE(error.has_value()) << error.value_or("");
  EXPECT_EQ(context.nodes.at(1U).kind, icts::FastStaNodeKind::kSource);
  EXPECT_EQ(context.nodes.at(1U).domain, icts::FastStaNodeDomain::kClock);
  EXPECT_EQ(context.nodes.at(1U).side().clock_name, "PLL");
  for (const auto node_id : {2U, 3U, 4U}) {
    EXPECT_EQ(context.nodes.at(node_id).domain, icts::FastStaNodeDomain::kClock);
    EXPECT_EQ(context.nodes.at(node_id).side().clock_name, "PLL");
  }
  EXPECT_NE(std::ranges::find(context.clock_source_node_ids, 1U), context.clock_source_node_ids.end());
}

TEST_F(FastSTAInputFactsTestInterface, ResolveClockArcCellSelectsActiveConditionalArcOrUnconstrainedSet)
{
  const std::string cond_cell = R"lib(
  cell(CONDPAD) {
    area : 2;
    cell_leakage_power : 0;
    pin(PAD) { direction : input; capacitance : 0; }
    pin(CS) { direction : input; capacitance : 0; }
    pin(C) {
      direction : output;
      function : "PAD";
      max_capacitance : 1;
      timing() {
        related_pin : "PAD";
        when : "!CS";
        timing_sense : positive_unate;
        timing_type : combinational;
        cell_rise(delay) { values("0.1, 0.1", "0.1, 0.1"); }
        cell_fall(delay) { values("0.2, 0.2", "0.2, 0.2"); }
        rise_transition(delay) { values("0.04, 0.04", "0.04, 0.04"); }
        fall_transition(delay) { values("0.05, 0.05", "0.05, 0.05"); }
      }
      timing() {
        related_pin : "PAD";
        when : "CS";
        timing_sense : positive_unate;
        timing_type : combinational;
        cell_rise(delay) { values("0.3, 0.3", "0.3, 0.3"); }
        cell_fall(delay) { values("0.4, 0.4", "0.4, 0.4"); }
        rise_transition(delay) { values("0.08, 0.08", "0.08, 0.08"); }
        fall_transition(delay) { values("0.09, 0.09", "0.09, 0.09"); }
      }
      internal_power() {
        related_pin : "PAD";
        rise_power(power) { values("0, 0", "0, 0"); }
        fall_power(power) { values("0, 0", "0, 0"); }
      }
    }
  }
)lib";
  const ScopedTimingInput lib_file(ReplaceInput(_library, "  cell(GOODBUF) {", cond_cell + "\n  cell(GOODBUF) {"));
  ASSERT_TRUE(lib_file.ready());
  dmInst->get_config().set_lib_paths({lib_file.path()});
  ASSERT_TRUE(dmInst->readLib({lib_file.path()}));
  auto* pad_master = _layout.get_cell_master_list()->set_cell_master("CONDPAD");
  pad_master->set_width(1000U);
  pad_master->set_height(1000U);

  icts::WrapperTimingGraph graph;
  graph.status = icts::WrapperTimingGraphStatus::kComplete;
  graph.nodes = {
      {.pin_name = "clk", .input = true, .top_level = true},
      {.pin_name = "up/PAD",
       .inst_name = "up",
       .cell_master = "CONDPAD",
       .x_dbu = 1000,
       .input = true,
       .port_name = "PAD",
       .input_cap_profile_available = true},
      {.pin_name = "up/CS", .inst_name = "up", .cell_master = "CONDPAD", .x_dbu = 1000, .input = true, .port_name = "CS", .input_cap_profile_available = true},
      {.pin_name = "up/C", .inst_name = "up", .cell_master = "CONDPAD", .x_dbu = 1000, .output = true, .port_name = "C", .logic_function = "PAD"},
      {.pin_name = "sink",
       .x_dbu = 2000,
       .input_cap_pf = 0.01,
       .input_cap_pf_by_timing = {{{0.01, 0.01}, {0.01, 0.01}}},
       .output = true,
       .top_level = true,
       .input_cap_profile_available = true}};
  graph.nets = {{.net_name = "clk",
                 .driver_pin = "clk",
                 .load_pins = {"up/PAD"},
                 .rc_segments = {{.begin_x_dbu = 0, .end_x_dbu = 1000, .resistance_ohm = 10, .capacitance_pf = 0.01}}},
                {.net_name = "leaf",
                 .driver_pin = "up/C",
                 .load_pins = {"sink"},
                 .rc_segments = {{.begin_x_dbu = 1000, .end_x_dbu = 2000, .resistance_ohm = 10, .capacitance_pf = 0.01}}}};
  graph.arcs = {{.inst_name = "up",
                 .cell_master = "CONDPAD",
                 .input_port = "PAD",
                 .output_port = "C",
                 .input_pin = "up/PAD",
                 .output_pin = "up/C",
                 .positive_unate = true}};

  for (const bool constrained : {true, false}) {
    SCOPED_TRACE(constrained);
    const std::string sdc_text = std::string("create_clock -name ROOT -period 10 [get_ports clk]\nset_propagated_clock [get_clocks ROOT]\n")
                                 + (constrained ? "set_case_analysis 1 [get_pins up/CS]\n" : "");
    const ScopedTimingInput sdc(sdc_text);
    ASSERT_TRUE(sdc.ready());
    const auto constraints = NativeConstraintFacts(sdc.path(), {"up/PAD", "up/CS", "up/C"});
    ASSERT_TRUE(constraints.ok());
    icts::FastSTA authority;
    authority.bindEnvironment(
        {.wrapper = &_wrapper, .dbu_per_um = 1000, .routing_layer = 1, .root_input_slew_ns = 0.03, .worker_count = icts::Wrapper::queryParallelWorkerCount()});
    const auto built = authority.buildContext({.timing_graph = &graph, .constraints = &constraints, .require_power = false});
    if (!built.context_id.has_value()) {
      FAIL() << built.failure_reason;
    }
    icts::FastStaLibertyCell resolved;
    ASSERT_TRUE(authority.resolveClockArcCell(*built.context_id, "up", "CONDPAD", "PAD", "C", resolved));
    EXPECT_FALSE(resolved.timing_arc.conditional);
    if (constrained) {
      ASSERT_EQ(resolved.timing_arcs.size(), 1U);
      EXPECT_EQ(resolved.timing_arc.when, "CS");
      EXPECT_DOUBLE_EQ(resolved.timing_arc.delay_tables.front().values.front(), 0.3);
    } else {
      EXPECT_EQ(resolved.timing_arcs.size(), 2U);
      EXPECT_TRUE(std::ranges::none_of(resolved.timing_arcs, [](const auto& arc) -> bool { return arc.conditional; }));
    }
  }
}

TEST_F(FastSTAInputFactsTestInterface, ResolveClockArcCellKeepsOneEdgeClockGateArcWhenBothEdgesSurvive)
{
  const std::string icg_cell = R"lib(
  cell(CONDICG) {
    area : 2;
    cell_leakage_power : 0;
    clock_gating_integrated_cell : "latch_posedge_precontrol";
    latch(M, MN) {
      data_in : "E | TE";
      enable : "!CK";
    }
    pin(CK) { direction : input; clock : true; capacitance : 0.01; }
    pin(E) { direction : input; capacitance : 0.01; clock_gate_enable_pin : true; }
    pin(TE) { direction : input; capacitance : 0.01; clock_gate_test_pin : true; }
    pin(Q) {
      direction : output;
      function : "CK & M";
      max_capacitance : 1;
      timing() {
        related_pin : "CK";
        when : "E&!TE";
        timing_sense : positive_unate;
        timing_type : combinational;
        cell_rise(delay) { values("0.1, 0.1", "0.1, 0.1"); }
        cell_fall(delay) { values("0.2, 0.2", "0.2, 0.2"); }
        rise_transition(delay) { values("0.04, 0.04", "0.04, 0.04"); }
        fall_transition(delay) { values("0.05, 0.05", "0.05, 0.05"); }
      }
      timing() {
        related_pin : "CK";
        when : "!E&!TE";
        timing_sense : positive_unate;
        timing_type : combinational_fall;
        cell_fall(delay) { values("0.3, 0.3", "0.3, 0.3"); }
        fall_transition(delay) { values("0.09, 0.09", "0.09, 0.09"); }
      }
      internal_power() {
        related_pin : "CK";
        rise_power(power) { values("0, 0", "0, 0"); }
        fall_power(power) { values("0, 0", "0, 0"); }
      }
    }
  }
)lib";
  const ScopedTimingInput lib_file(ReplaceInput(_library, "  cell(GOODBUF) {", icg_cell + "\n  cell(GOODBUF) {"));
  ASSERT_TRUE(lib_file.ready());
  dmInst->get_config().set_lib_paths({lib_file.path()});
  ASSERT_TRUE(dmInst->readLib({lib_file.path()}));
  auto* icg_master = _layout.get_cell_master_list()->set_cell_master("CONDICG");
  icg_master->set_width(1000U);
  icg_master->set_height(1000U);

  icts::WrapperTimingGraph graph;
  graph.status = icts::WrapperTimingGraphStatus::kComplete;
  graph.nodes = {
      {.pin_name = "clk", .input = true, .top_level = true},
      {.pin_name = "up/CK", .inst_name = "up", .cell_master = "CONDICG", .x_dbu = 1000, .input = true, .port_name = "CK", .input_cap_profile_available = true},
      {.pin_name = "up/E", .inst_name = "up", .cell_master = "CONDICG", .x_dbu = 1000, .input = true, .port_name = "E", .input_cap_profile_available = true},
      {.pin_name = "up/TE", .inst_name = "up", .cell_master = "CONDICG", .x_dbu = 1000, .input = true, .port_name = "TE", .input_cap_profile_available = true},
      {.pin_name = "up/Q", .inst_name = "up", .cell_master = "CONDICG", .x_dbu = 1000, .output = true, .port_name = "Q", .logic_function = "CK & M"},
      {.pin_name = "sink",
       .x_dbu = 2000,
       .input_cap_pf = 0.01,
       .input_cap_pf_by_timing = {{{0.01, 0.01}, {0.01, 0.01}}},
       .output = true,
       .top_level = true,
       .input_cap_profile_available = true}};
  graph.nets = {{.net_name = "clk",
                 .driver_pin = "clk",
                 .load_pins = {"up/CK"},
                 .rc_segments = {{.begin_x_dbu = 0, .end_x_dbu = 1000, .resistance_ohm = 10, .capacitance_pf = 0.01}}},
                {.net_name = "leaf",
                 .driver_pin = "up/Q",
                 .load_pins = {"sink"},
                 .rc_segments = {{.begin_x_dbu = 1000, .end_x_dbu = 2000, .resistance_ohm = 10, .capacitance_pf = 0.01}}}};
  graph.arcs = {{.inst_name = "up",
                 .cell_master = "CONDICG",
                 .input_port = "CK",
                 .output_port = "Q",
                 .input_pin = "up/CK",
                 .output_pin = "up/Q",
                 .positive_unate = true,
                 .clock_gate_boundary = true}};

  for (const bool enable_disabled : {false, true}) {
    SCOPED_TRACE(enable_disabled);
    const std::string sdc_text
        = std::string("create_clock -name ROOT -period 10 [get_ports clk]\nset_propagated_clock [get_clocks ROOT]\nset_case_analysis 0 [get_pins up/TE]\n")
          + (enable_disabled ? "set_case_analysis 0 [get_pins up/E]\n" : "");
    const ScopedTimingInput sdc(sdc_text);
    ASSERT_TRUE(sdc.ready());
    const auto constraints = NativeConstraintFacts(sdc.path(), {"up/CK", "up/E", "up/TE", "up/Q"});
    ASSERT_TRUE(constraints.ok());
    icts::FastSTA authority;
    authority.bindEnvironment(
        {.wrapper = &_wrapper, .dbu_per_um = 1000, .routing_layer = 1, .root_input_slew_ns = 0.03, .worker_count = icts::Wrapper::queryParallelWorkerCount()});
    const auto built = authority.buildContext({.timing_graph = &graph, .constraints = &constraints, .require_power = false});
    ASSERT_TRUE(built.context_id.has_value()) << built.failure_reason;
    icts::FastStaLibertyCell resolved;
    const bool ok = authority.resolveClockArcCell(*built.context_id, "up", "CONDICG", "CK", "Q", resolved);
    if (enable_disabled) {
      EXPECT_FALSE(ok);
    } else {
      ASSERT_TRUE(ok);
      ASSERT_EQ(resolved.timing_arcs.size(), 2U);
      EXPECT_FALSE(resolved.timing_arc.fall_only);
      EXPECT_FALSE(resolved.timing_arc.rise_only);
      EXPECT_TRUE(std::ranges::none_of(resolved.timing_arcs, [](const auto& arc) -> bool { return arc.conditional; }));
    }
  }
}

TEST_F(FastSTAInputFactsTestInterface, CrprParityMatchesOpenStaAcrossBuffersIcgInvertersGenClkAndReconvergentHold)
{
  const std::string oracle_lib = R"lib(
library(crpr_oracle) {
  delay_model : table_lookup;
  time_unit : "1ns";
  voltage_unit : "1V";
  current_unit : "1mA";
  capacitive_load_unit(1, pf);
  nom_process : 1.0;
  nom_temperature : 25.0;
  nom_voltage : 1.0;
  input_threshold_pct_rise : 50.0;
  input_threshold_pct_fall : 50.0;
  output_threshold_pct_rise : 50.0;
  output_threshold_pct_fall : 50.0;
  slew_lower_threshold_pct_rise : 30.0;
  slew_upper_threshold_pct_rise : 70.0;
  slew_lower_threshold_pct_fall : 30.0;
  slew_upper_threshold_pct_fall : 70.0;
  slew_derate_from_library : 1.0;

  lu_table_template(delay_2x2) {
    variable_1 : input_net_transition;
    variable_2 : total_output_net_capacitance;
    index_1 ("0.02, 0.50");
    index_2 ("0.01, 0.50");
  }
  lu_table_template(check_2x2) {
    variable_1 : constrained_pin_transition;
    variable_2 : related_pin_transition;
    index_1 ("0.02, 0.50");
    index_2 ("0.02, 0.50");
  }

  cell(CLKBUF_X1) {
    area : 2.0;
    pin(A) { direction : input; capacitance : 0.04; }
    pin(Y) {
      direction : output;
      function : "A";
      max_capacitance : 2.0;
      timing() {
        related_pin : "A";
        timing_sense : positive_unate;
        cell_rise(delay_2x2) { values("0.080, 0.200", "0.140, 0.260"); }
        cell_fall(delay_2x2) { values("0.110, 0.250", "0.180, 0.320"); }
        rise_transition(delay_2x2) { values("0.040, 0.160", "0.080, 0.200"); }
        fall_transition(delay_2x2) { values("0.055, 0.195", "0.105, 0.245"); }
      }
    }
  }

  cell(CLKINV_X1) {
    area : 1.5;
    pin(A) { direction : input; capacitance : 0.03; }
    pin(Y) {
      direction : output;
      function : "!A";
      max_capacitance : 2.0;
      timing() {
        related_pin : "A";
        timing_sense : negative_unate;
        cell_rise(delay_2x2) { values("0.065, 0.175", "0.120, 0.230"); }
        cell_fall(delay_2x2) { values("0.095, 0.225", "0.160, 0.290"); }
        rise_transition(delay_2x2) { values("0.035, 0.145", "0.075, 0.185"); }
        fall_transition(delay_2x2) { values("0.050, 0.180", "0.095, 0.225"); }
      }
    }
  }

  cell(ICG_X1) {
    area : 4.0;
    clock_gating_integrated_cell : "latch_posedge_precontrol";
    latch(IQ, IQN) {
      data_in : "EN";
      enable : "!CK";
    }
    pin(CK) { direction : input; capacitance : 0.05; clock : true; clock_gate_clock_pin : true; }
    pin(EN) { direction : input; capacitance : 0.02; clock_gate_enable_pin : true; }
    pin(GCLK) {
      direction : output;
      function : "CK & IQ";
      clock_gate_out_pin : true;
      max_capacitance : 2.0;
      timing() {
        related_pin : "CK";
        timing_sense : positive_unate;
        cell_rise(delay_2x2) { values("0.105, 0.245", "0.175, 0.315"); }
        cell_fall(delay_2x2) { values("0.135, 0.285", "0.215, 0.365"); }
        rise_transition(delay_2x2) { values("0.045, 0.175", "0.090, 0.220"); }
        fall_transition(delay_2x2) { values("0.060, 0.210", "0.115, 0.265"); }
      }
    }
  }

  cell(BUF_FAST) {
    area : 1.0;
    pin(A) { direction : input; capacitance : 0.02; }
    pin(Y) {
      direction : output;
      function : "A";
      max_capacitance : 2.0;
      timing() {
        related_pin : "A";
        timing_sense : positive_unate;
        cell_rise(delay_2x2) { values("0.060, 0.140", "0.090, 0.170"); }
        cell_fall(delay_2x2) { values("0.065, 0.145", "0.095, 0.175"); }
        rise_transition(delay_2x2) { values("0.030, 0.110", "0.050, 0.130"); }
        fall_transition(delay_2x2) { values("0.035, 0.115", "0.055, 0.135"); }
      }
    }
  }

  cell(OR2_X1) {
    area : 2.0;
    pin(A) { direction : input; capacitance : 0.02; }
    pin(B) { direction : input; capacitance : 0.02; }
    pin(Y) {
      direction : output;
      function : "A | B";
      max_capacitance : 2.0;
      timing() {
        related_pin : "A";
        timing_sense : positive_unate;
        cell_rise(delay_2x2) { values("0.070, 0.150", "0.100, 0.180"); }
        cell_fall(delay_2x2) { values("0.075, 0.155", "0.105, 0.185"); }
        rise_transition(delay_2x2) { values("0.030, 0.110", "0.050, 0.130"); }
        fall_transition(delay_2x2) { values("0.035, 0.115", "0.055, 0.135"); }
      }
      timing() {
        related_pin : "B";
        timing_sense : positive_unate;
        cell_rise(delay_2x2) { values("0.070, 0.150", "0.100, 0.180"); }
        cell_fall(delay_2x2) { values("0.075, 0.155", "0.105, 0.185"); }
        rise_transition(delay_2x2) { values("0.030, 0.110", "0.050, 0.130"); }
        fall_transition(delay_2x2) { values("0.035, 0.115", "0.055, 0.135"); }
      }
    }
  }

  cell(DFF_X1) {
    area : 5.0;
    ff(IQ, IQN) { clocked_on : "CK"; next_state : "D"; }
    pin(CK) { direction : input; capacitance : 0.03; clock : true; }
    pin(D) {
      direction : input;
      capacitance : 0.02;
      timing() {
        related_pin : "CK";
        timing_type : setup_rising;
        rise_constraint(check_2x2) { values("0.080, 0.120", "0.100, 0.140"); }
        fall_constraint(check_2x2) { values("0.090, 0.130", "0.110, 0.150"); }
      }
      timing() {
        related_pin : "CK";
        timing_type : hold_rising;
        rise_constraint(check_2x2) { values("0.180, 0.220", "0.200, 0.240"); }
        fall_constraint(check_2x2) { values("0.185, 0.225", "0.205, 0.245"); }
      }
    }
    pin(Q) {
      direction : output;
      function : "IQ";
      max_capacitance : 2.0;
      timing() {
        related_pin : "CK";
        timing_type : rising_edge;
        cell_rise(delay_2x2) { values("0.120, 0.220", "0.160, 0.260"); }
        cell_fall(delay_2x2) { values("0.135, 0.235", "0.175, 0.275"); }
        rise_transition(delay_2x2) { values("0.035, 0.135", "0.065, 0.165"); }
        fall_transition(delay_2x2) { values("0.040, 0.140", "0.070, 0.170"); }
      }
    }
  }

  cell(DFFN_X1) {
    area : 5.0;
    ff(IQ, IQN) { clocked_on : "!CK"; next_state : "D"; }
    pin(CK) { direction : input; capacitance : 0.03; clock : true; }
    pin(D) {
      direction : input;
      capacitance : 0.02;
      timing() {
        related_pin : "CK";
        timing_type : setup_falling;
        rise_constraint(check_2x2) { values("0.085, 0.125", "0.105, 0.145"); }
        fall_constraint(check_2x2) { values("0.095, 0.135", "0.115, 0.155"); }
      }
      timing() {
        related_pin : "CK";
        timing_type : hold_falling;
        rise_constraint(check_2x2) { values("0.040, 0.060", "0.050, 0.070"); }
        fall_constraint(check_2x2) { values("0.045, 0.065", "0.055, 0.075"); }
      }
    }
    pin(Q) {
      direction : output;
      function : "IQ";
      max_capacitance : 2.0;
      timing() {
        related_pin : "CK";
        timing_type : falling_edge;
        cell_rise(delay_2x2) { values("0.125, 0.225", "0.165, 0.265"); }
        cell_fall(delay_2x2) { values("0.140, 0.240", "0.180, 0.280"); }
        rise_transition(delay_2x2) { values("0.035, 0.135", "0.065, 0.165"); }
        fall_transition(delay_2x2) { values("0.040, 0.140", "0.070, 0.170"); }
      }
    }
  }
}
)lib";
  const ScopedTimingInput lib_file(oracle_lib);
  ASSERT_TRUE(lib_file.ready());
  dmInst->get_config().set_lib_paths({lib_file.path()});
  ASSERT_TRUE(dmInst->readLib({lib_file.path()}));
  for (const char* name : {"CLKBUF_X1", "CLKINV_X1", "ICG_X1", "BUF_FAST", "OR2_X1", "DFF_X1", "DFFN_X1"}) {
    auto* m = _layout.get_cell_master_list()->set_cell_master(name);
    m->set_width(1000U);
    m->set_height(1000U);
  }

  const auto load_cells = [&](icts::FastStaContext& ctx) {
    ctx.wrapper = &_wrapper;
    ctx.propagate_all_clocks = true;
    const auto clkbuf = icts::FastStaLiberty::extractCellArc(_wrapper, "CLKBUF_X1", "A", "Y");
    const auto clkinv = icts::FastStaLiberty::extractCellArc(_wrapper, "CLKINV_X1", "A", "Y");
    const auto icg = icts::FastStaLiberty::extractCellArc(_wrapper, "ICG_X1", "CK", "GCLK");
    const auto bfast = icts::FastStaLiberty::extractCellArc(_wrapper, "BUF_FAST", "A", "Y");
    auto or2 = icts::FastStaLiberty::extractCellArc(_wrapper, "OR2_X1", "A", "Y");
    const auto or2_b = icts::FastStaLiberty::extractCellArc(_wrapper, "OR2_X1", "B", "Y");
    const auto dff = icts::FastStaLiberty::extractLaunchArc(_wrapper, "DFF_X1", "CK", "Q", icts::FastStaTransition::kRise);
    const auto dffn = icts::FastStaLiberty::extractLaunchArc(_wrapper, "DFFN_X1", "CK", "Q", icts::FastStaTransition::kFall);
    ASSERT_TRUE(clkbuf && clkinv && icg && bfast && or2 && or2_b && dff && dffn);
    for (const auto& arc : or2_b->timing_arcs) {
      or2->timing_arcs.push_back(arc);
    }
    ctx.liberty_cell_by_master["CLKBUF_X1"] = *clkbuf;
    ctx.liberty_cell_by_master["CLKINV_X1"] = *clkinv;
    ctx.liberty_cell_by_master["ICG_X1"] = *icg;
    ctx.liberty_cell_by_master["BUF_FAST"] = *bfast;
    ctx.liberty_cell_by_master["OR2_X1"] = *or2;
    ctx.liberty_cell_by_master["DFF_X1"] = *dff;
    ctx.liberty_cell_by_master["DFFN_X1"] = *dffn;
  };

  const auto make_rc_net = [&](icts::FastStaContext& ctx, const std::string& net_name, icts::FastStaNodeId drv, double drv_wire_cap,
                               const std::vector<std::tuple<icts::FastStaNodeId, double, double, double>>& loads,
                               icts::FastStaNetDomain domain) -> icts::FastStaNetId {
    const auto net_id = ctx.nets.size();
    std::vector<icts::FastStaNodeId> load_ids;
    std::vector<icts::FastStaRcNode> rc_nodes;
    std::vector<icts::FastStaRcEdge> rc_edges;
    auto rc0 = MakeRcNode(net_name + "@0", drv_wire_cap, 0.0, drv_wire_cap, 0.0, drv);
    rc0.driver_wire_cap_pf = drv_wire_cap;
    rc_nodes.push_back(std::move(rc0));
    for (std::size_t i = 0U; i < loads.size(); ++i) {
      const auto [lid, r_ohm, w_cap, p_cap] = loads[i];
      load_ids.push_back(lid);
      auto rcn = MakeRcNode(net_name + "@" + std::to_string(i + 1U), w_cap, p_cap, w_cap + p_cap, 0.0, lid);
      rcn.driver_wire_cap_pf = w_cap;
      rc_nodes.push_back(std::move(rcn));
      rc_edges.push_back({.from = 0U, .to = i + 1U, .resistance_ohm = r_ohm});
      ctx.nodes[lid].incoming_net_id = net_id;
    }
    ctx.nodes[drv].output_net_ids.push_back(net_id);
    auto net = MakeNet(net_name, drv, std::move(load_ids), 2.0, MakeParasitic(std::move(rc_nodes), std::move(rc_edges), 0U));
    net.domain = domain;
    ctx.net_id_by_name.emplace(net_name, net_id);
    ctx.nets.push_back(std::move(net));
    return net_id;
  };

  const auto add_pin = [&](icts::FastStaContext& ctx, icts::FastStaNodeKind kind, const std::string& name, const std::string& inst, const std::string& port,
                           const std::string& master, double cap, icts::FastStaNodeDomain domain, bool top = false) -> icts::FastStaNodeId {
    const auto id = ctx.nodes.size();
    auto n = MakeNode(kind, name, inst, port, master, {}, cap, icts::kInvalidFastStaNetId, {});
    n.domain = domain;
    n.top_level = top;
    n.input = (kind == icts::FastStaNodeKind::kBufferInput || kind == icts::FastStaNodeKind::kSink || (top && kind == icts::FastStaNodeKind::kSource));
    n.output = (kind == icts::FastStaNodeKind::kBufferOutput || (!top && kind == icts::FastStaNodeKind::kSource));
    ctx.node_id_by_name.emplace(name, id);
    ctx.nodes.push_back(std::move(n));
    return id;
  };

  const auto find_worst_rel = [](const icts::FastStaContext& ctx, icts::FastStaTimingCheckKind kind, std::string_view launch_pin,
                                 std::string_view capture_pin) -> const icts::FastStaTimingRelationFact* {
    const icts::FastStaTimingRelationFact* best = nullptr;
    for (const auto& rel : ctx.timing_relations) {
      if (rel.check != kind || rel.capture_pin_name != capture_pin) {
        continue;
      }
      if (!launch_pin.empty() && rel.launch_pin_name != launch_pin) {
        continue;
      }
      if (best == nullptr || rel.slack_ns < best->slack_ns) {
        best = &rel;
      }
    }
    return best;
  };

  constexpr double kParityTolNs = 1e-3;  // Strict < 1 ps OpenSTA parity requirement.
  const bool print_parity = std::getenv("FASTSTA_PRINT_PARITY") != nullptr;
  const auto check_parity = [&](const char* label, const icts::FastStaTimingRelationFact* rel, double opensta_crpr_ns, double opensta_slack_ns) {
    ASSERT_NE(rel, nullptr) << label;
    const double d_crpr_ps = std::abs(rel->crpr_ns - opensta_crpr_ns) * 1e3;
    const double d_slack_ps = std::abs(rel->slack_ns - opensta_slack_ns) * 1e3;
    if (print_parity) {
      std::printf("PARITY | %-32s | FastSTA_CRPR=%9.6f | OpenSTA_CRPR=%9.6f | dCRPR=%6.4f ps | FastSTA_Slack=%10.6f | OpenSTA_Slack=%10.6f | dSlack=%6.4f ps\n",
                  label, rel->crpr_ns, opensta_crpr_ns, d_crpr_ps, rel->slack_ns, opensta_slack_ns, d_slack_ps);
    }
    EXPECT_NEAR(rel->crpr_ns, opensta_crpr_ns, kParityTolNs) << label;
    EXPECT_NEAR(rel->slack_ns, opensta_slack_ns, kParityTolNs) << label;
  };

  // ==================== Case 1: Multi-level BUF + ICG + Asymmetric Rise/Fall Early/Late Derates & Slews ====================
  {
    const ScopedTimingInput sdc(R"sdc(
create_clock -name clk -period 10.0 -waveform {0.0 5.0} [get_ports clk]
set_propagated_clock [get_clocks clk]
set_clock_transition -rise -min 0.03 [get_clocks clk]
set_clock_transition -rise -max 0.09 [get_clocks clk]
set_clock_transition -fall -min 0.04 [get_clocks clk]
set_clock_transition -fall -max 0.11 [get_clocks clk]
set_case_analysis 1 [get_pins u_icg/EN]
set_timing_derate -early -clock -cell_delay -rise 0.90
set_timing_derate -early -clock -cell_delay -fall 0.85
set_timing_derate -late  -clock -cell_delay -rise 1.12
set_timing_derate -late  -clock -cell_delay -fall 1.15
set_timing_derate -early -clock -net_delay  -rise 0.92
set_timing_derate -early -clock -net_delay  -fall 0.88
set_timing_derate -late  -clock -net_delay  -rise 1.08
set_timing_derate -late  -clock -net_delay  -fall 1.11
set_timing_derate -early -data  -cell_delay -rise 0.95
set_timing_derate -early -data  -cell_delay -fall 0.93
set_timing_derate -late  -data  -cell_delay -rise 1.05
set_timing_derate -late  -data  -cell_delay -fall 1.07
set_timing_derate -early -data  -net_delay  -rise 0.94
set_timing_derate -early -data  -net_delay  -fall 0.92
set_timing_derate -late  -data  -net_delay  -rise 1.06
set_timing_derate -late  -data  -net_delay  -fall 1.08
set_timing_derate -early -cell_check -rise 0.95
set_timing_derate -early -cell_check -fall 0.94
set_timing_derate -late  -cell_check -rise 1.05
set_timing_derate -late  -cell_check -fall 1.06
)sdc");
    ASSERT_TRUE(sdc.ready());
    icts::FastStaContext ctx;
    load_cells(ctx);
    ctx.constraints = NativeConstraintFacts(sdc.path(), {"u_icg/EN"});
    ASSERT_TRUE(ctx.constraints.ok());
    ASSERT_FALSE(ctx.constraints.timing_derates.empty());

    const auto clk = add_pin(ctx, icts::FastStaNodeKind::kSource, "clk", "", "clk", "", 0.0, icts::FastStaNodeDomain::kClock, true);
    const auto b1_a = add_pin(ctx, icts::FastStaNodeKind::kBufferInput, "u_buf1/A", "u_buf1", "A", "CLKBUF_X1", 0.04, icts::FastStaNodeDomain::kClock);
    const auto b1_y = add_pin(ctx, icts::FastStaNodeKind::kBufferOutput, "u_buf1/Y", "u_buf1", "Y", "CLKBUF_X1", 0.0, icts::FastStaNodeDomain::kClock);
    const auto icg_ck = add_pin(ctx, icts::FastStaNodeKind::kBufferInput, "u_icg/CK", "u_icg", "CK", "ICG_X1", 0.05, icts::FastStaNodeDomain::kClock);
    const auto icg_en = add_pin(ctx, icts::FastStaNodeKind::kSink, "u_icg/EN", "u_icg", "EN", "ICG_X1", 0.02, icts::FastStaNodeDomain::kLogic);
    (void) icg_en;
    const auto icg_g = add_pin(ctx, icts::FastStaNodeKind::kBufferOutput, "u_icg/GCLK", "u_icg", "GCLK", "ICG_X1", 0.0, icts::FastStaNodeDomain::kClock);
    const auto b2_a = add_pin(ctx, icts::FastStaNodeKind::kBufferInput, "u_buf2/A", "u_buf2", "A", "CLKBUF_X1", 0.04, icts::FastStaNodeDomain::kClock);
    const auto b2_y = add_pin(ctx, icts::FastStaNodeKind::kBufferOutput, "u_buf2/Y", "u_buf2", "Y", "CLKBUF_X1", 0.0, icts::FastStaNodeDomain::kClock);
    const auto bs_a = add_pin(ctx, icts::FastStaNodeKind::kBufferInput, "u_side/A", "u_side", "A", "CLKBUF_X1", 0.04, icts::FastStaNodeDomain::kClock);
    const auto bs_y = add_pin(ctx, icts::FastStaNodeKind::kBufferOutput, "u_side/Y", "u_side", "Y", "CLKBUF_X1", 0.0, icts::FastStaNodeDomain::kClock);
    const auto ffa_ck = add_pin(ctx, icts::FastStaNodeKind::kSink, "u_ff_a/CK", "u_ff_a", "CK", "DFF_X1", 0.03, icts::FastStaNodeDomain::kClock);
    const auto ffc_ck = add_pin(ctx, icts::FastStaNodeKind::kSink, "u_ff_cap/CK", "u_ff_cap", "CK", "DFF_X1", 0.03, icts::FastStaNodeDomain::kClock);
    const auto ffsc_ck = add_pin(ctx, icts::FastStaNodeKind::kSink, "u_ff_sc/CK", "u_ff_sc", "CK", "DFF_X1", 0.03, icts::FastStaNodeDomain::kClock);
    const auto ffs_ck = add_pin(ctx, icts::FastStaNodeKind::kSink, "u_ff_s/CK", "u_ff_s", "CK", "DFF_X1", 0.03, icts::FastStaNodeDomain::kClock);
    const auto ffa_q = add_pin(ctx, icts::FastStaNodeKind::kSource, "u_ff_a/Q", "u_ff_a", "Q", "DFF_X1", 0.0, icts::FastStaNodeDomain::kLogic);
    const auto ffc_d = add_pin(ctx, icts::FastStaNodeKind::kSink, "u_ff_cap/D", "u_ff_cap", "D", "DFF_X1", 0.02, icts::FastStaNodeDomain::kLogic);
    const auto ffs_q = add_pin(ctx, icts::FastStaNodeKind::kSource, "u_ff_s/Q", "u_ff_s", "Q", "DFF_X1", 0.0, icts::FastStaNodeDomain::kLogic);
    const auto ffsc_d = add_pin(ctx, icts::FastStaNodeKind::kSink, "u_ff_sc/D", "u_ff_sc", "D", "DFF_X1", 0.02, icts::FastStaNodeDomain::kLogic);
    ctx.source_node_id = clk;
    ctx.clock_name = "clk";
    ctx.clock_period_ns = 10.0;
    ctx.buffer_input_node_id_by_inst = {{"u_buf1", b1_a}, {"u_icg", icg_ck}, {"u_buf2", b2_a}, {"u_side", bs_a}};
    ctx.buffer_output_node_id_by_inst = {{"u_buf1", b1_y}, {"u_icg", icg_g}, {"u_buf2", b2_y}, {"u_side", bs_y}};

    make_rc_net(ctx, "clk", clk, 0.03, {{b1_a, 120.0, 0.05, 0.04}}, icts::FastStaNetDomain::kClock);
    make_rc_net(ctx, "n_mid", b1_y, 0.02, {{icg_ck, 150.0, 0.07, 0.05}, {bs_a, 90.0, 0.05, 0.04}}, icts::FastStaNetDomain::kClock);
    make_rc_net(ctx, "n_icg", icg_g, 0.02, {{b2_a, 160.0, 0.08, 0.04}}, icts::FastStaNetDomain::kClock);
    make_rc_net(ctx, "n_leaf", b2_y, 0.02, {{ffa_ck, 60.0, 0.03, 0.03}, {ffc_ck, 80.0, 0.04, 0.03}, {ffsc_ck, 70.0, 0.03, 0.03}},
                icts::FastStaNetDomain::kClock);
    make_rc_net(ctx, "n_side", bs_y, 0.02, {{ffs_ck, 50.0, 0.04, 0.03}}, icts::FastStaNetDomain::kClock);
    make_rc_net(ctx, "d_a", ffa_q, 0.01, {{ffc_d, 40.0, 0.03, 0.02}}, icts::FastStaNetDomain::kLogic);
    make_rc_net(ctx, "d_side", ffs_q, 0.01, {{ffsc_d, 40.0, 0.03, 0.02}}, icts::FastStaNetDomain::kLogic);

    auto& lg = ctx.editLogicGraph();
    lg.launches.push_back({icts::FastStaPointIndexOf(ffa_q), icts::FastStaPointIndexOf(ffa_ck), ctx.intern("DFF_X1"), ctx.intern("CK"), ctx.intern("Q"),
                           icts::FastStaTransition::kRise});
    lg.launches.push_back({icts::FastStaPointIndexOf(ffs_q), icts::FastStaPointIndexOf(ffs_ck), ctx.intern("DFF_X1"), ctx.intern("CK"), ctx.intern("Q"),
                           icts::FastStaTransition::kRise});
    for (const auto kind : {icts::FastStaTimingCheckKind::kHold, icts::FastStaTimingCheckKind::kSetup}) {
      lg.checks.push_back({icts::FastStaPointIndexOf(ffc_d), icts::FastStaPointIndexOf(ffc_ck), ctx.intern("DFF_X1"), ctx.intern("CK"), ctx.intern("D"), kind,
                           icts::FastStaTransition::kRise});
      lg.checks.push_back({icts::FastStaPointIndexOf(ffsc_d), icts::FastStaPointIndexOf(ffsc_ck), ctx.intern("DFF_X1"), ctx.intern("CK"), ctx.intern("D"),
                           kind, icts::FastStaTransition::kRise});
    }
    ASSERT_TRUE(icts::FastStaTiming::update(ctx)) << ctx.timing_summary.fallback_reason;

    const auto* c1_sl_hold = find_worst_rel(ctx, icts::FastStaTimingCheckKind::kHold, "u_ff_a/Q", "u_ff_cap/D");
    const auto* c1_sl_setup = find_worst_rel(ctx, icts::FastStaTimingCheckKind::kSetup, "u_ff_a/Q", "u_ff_cap/D");
    const auto* c1_cb_hold = find_worst_rel(ctx, icts::FastStaTimingCheckKind::kHold, "u_ff_s/Q", "u_ff_sc/D");
    const auto* c1_cb_setup = find_worst_rel(ctx, icts::FastStaTimingCheckKind::kSetup, "u_ff_s/Q", "u_ff_sc/D");
    check_parity("C1_same_leaf_hold", c1_sl_hold, 0.108324, -0.049513);
    check_parity("C1_same_leaf_setup", c1_sl_setup, 0.108324, 9.737074);
    check_parity("C1_cross_branch_hold", c1_cb_hold, 0.038915, -0.304634);
    check_parity("C1_cross_branch_setup", c1_cb_setup, 0.038915, 9.897557);
  }

  // ==================== Case 2: 3-Stage Inverter Chain + Half-Cycle (same_pin vs same_transition) ====================
  {
    const ScopedTimingInput sdc(R"sdc(
create_clock -name clk -period 10.0 -waveform {0.0 5.0} [get_ports clk]
set_propagated_clock [get_clocks clk]
set_clock_transition -rise -min 0.04 [get_clocks clk]
set_clock_transition -rise -max 0.08 [get_clocks clk]
set_clock_transition -fall -min 0.03 [get_clocks clk]
set_clock_transition -fall -max 0.10 [get_clocks clk]
set_timing_derate -early -clock -cell_delay -rise 0.88
set_timing_derate -early -clock -cell_delay -fall 0.82
set_timing_derate -late  -clock -cell_delay -rise 1.10
set_timing_derate -late  -clock -cell_delay -fall 1.18
set_timing_derate -early -clock -net_delay  -rise 0.90
set_timing_derate -early -clock -net_delay  -fall 0.86
set_timing_derate -late  -clock -net_delay  -rise 1.10
set_timing_derate -late  -clock -net_delay  -fall 1.14
)sdc");
    ASSERT_TRUE(sdc.ready());
    icts::FastStaContext ctx;
    load_cells(ctx);
    ctx.constraints = NativeConstraintFacts(sdc.path());
    ASSERT_TRUE(ctx.constraints.ok());

    const auto clk = add_pin(ctx, icts::FastStaNodeKind::kSource, "clk", "", "clk", "", 0.0, icts::FastStaNodeDomain::kClock, true);
    const auto i1_a = add_pin(ctx, icts::FastStaNodeKind::kBufferInput, "u_inv1/A", "u_inv1", "A", "CLKINV_X1", 0.03, icts::FastStaNodeDomain::kClock);
    const auto i1_y = add_pin(ctx, icts::FastStaNodeKind::kBufferOutput, "u_inv1/Y", "u_inv1", "Y", "CLKINV_X1", 0.0, icts::FastStaNodeDomain::kClock);
    const auto i2_a = add_pin(ctx, icts::FastStaNodeKind::kBufferInput, "u_inv2/A", "u_inv2", "A", "CLKINV_X1", 0.03, icts::FastStaNodeDomain::kClock);
    const auto i2_y = add_pin(ctx, icts::FastStaNodeKind::kBufferOutput, "u_inv2/Y", "u_inv2", "Y", "CLKINV_X1", 0.0, icts::FastStaNodeDomain::kClock);
    const auto i3_a = add_pin(ctx, icts::FastStaNodeKind::kBufferInput, "u_inv3/A", "u_inv3", "A", "CLKINV_X1", 0.03, icts::FastStaNodeDomain::kClock);
    const auto i3_y = add_pin(ctx, icts::FastStaNodeKind::kBufferOutput, "u_inv3/Y", "u_inv3", "Y", "CLKINV_X1", 0.0, icts::FastStaNodeDomain::kClock);
    const auto p1_ck = add_pin(ctx, icts::FastStaNodeKind::kSink, "u_ff_p1/CK", "u_ff_p1", "CK", "DFF_X1", 0.03, icts::FastStaNodeDomain::kClock);
    const auto p2_ck = add_pin(ctx, icts::FastStaNodeKind::kSink, "u_ff_p2/CK", "u_ff_p2", "CK", "DFF_X1", 0.03, icts::FastStaNodeDomain::kClock);
    const auto n1_ck = add_pin(ctx, icts::FastStaNodeKind::kSink, "u_ff_n1/CK", "u_ff_n1", "CK", "DFFN_X1", 0.03, icts::FastStaNodeDomain::kClock);
    const auto p1_q = add_pin(ctx, icts::FastStaNodeKind::kSource, "u_ff_p1/Q", "u_ff_p1", "Q", "DFF_X1", 0.0, icts::FastStaNodeDomain::kLogic);
    const auto p2_d = add_pin(ctx, icts::FastStaNodeKind::kSink, "u_ff_p2/D", "u_ff_p2", "D", "DFF_X1", 0.02, icts::FastStaNodeDomain::kLogic);
    const auto p2_q = add_pin(ctx, icts::FastStaNodeKind::kSource, "u_ff_p2/Q", "u_ff_p2", "Q", "DFF_X1", 0.0, icts::FastStaNodeDomain::kLogic);
    const auto n1_d = add_pin(ctx, icts::FastStaNodeKind::kSink, "u_ff_n1/D", "u_ff_n1", "D", "DFFN_X1", 0.02, icts::FastStaNodeDomain::kLogic);
    ctx.source_node_id = clk;
    ctx.clock_name = "clk";
    ctx.clock_period_ns = 10.0;
    ctx.buffer_input_node_id_by_inst = {{"u_inv1", i1_a}, {"u_inv2", i2_a}, {"u_inv3", i3_a}};
    ctx.buffer_output_node_id_by_inst = {{"u_inv1", i1_y}, {"u_inv2", i2_y}, {"u_inv3", i3_y}};

    make_rc_net(ctx, "clk", clk, 0.02, {{i1_a, 100.0, 0.04, 0.03}}, icts::FastStaNetDomain::kClock);
    make_rc_net(ctx, "n1", i1_y, 0.02, {{i2_a, 120.0, 0.06, 0.03}}, icts::FastStaNetDomain::kClock);
    make_rc_net(ctx, "n2", i2_y, 0.02, {{i3_a, 140.0, 0.07, 0.03}}, icts::FastStaNetDomain::kClock);
    make_rc_net(ctx, "n3", i3_y, 0.02, {{p1_ck, 50.0, 0.03, 0.03}, {p2_ck, 60.0, 0.03, 0.03}, {n1_ck, 70.0, 0.03, 0.03}},
                icts::FastStaNetDomain::kClock);
    make_rc_net(ctx, "d_same", p1_q, 0.01, {{p2_d, 40.0, 0.03, 0.02}}, icts::FastStaNetDomain::kLogic);
    make_rc_net(ctx, "d_half", p2_q, 0.01, {{n1_d, 40.0, 0.03, 0.02}}, icts::FastStaNetDomain::kLogic);

    auto& lg = ctx.editLogicGraph();
    lg.launches.push_back({icts::FastStaPointIndexOf(p1_q), icts::FastStaPointIndexOf(p1_ck), ctx.intern("DFF_X1"), ctx.intern("CK"), ctx.intern("Q"),
                           icts::FastStaTransition::kRise});
    lg.launches.push_back({icts::FastStaPointIndexOf(p2_q), icts::FastStaPointIndexOf(p2_ck), ctx.intern("DFF_X1"), ctx.intern("CK"), ctx.intern("Q"),
                           icts::FastStaTransition::kRise});
    for (const auto kind : {icts::FastStaTimingCheckKind::kHold, icts::FastStaTimingCheckKind::kSetup}) {
      lg.checks.push_back({icts::FastStaPointIndexOf(p2_d), icts::FastStaPointIndexOf(p2_ck), ctx.intern("DFF_X1"), ctx.intern("CK"), ctx.intern("D"), kind,
                           icts::FastStaTransition::kRise});
      lg.checks.push_back({icts::FastStaPointIndexOf(n1_d), icts::FastStaPointIndexOf(n1_ck), ctx.intern("DFFN_X1"), ctx.intern("CK"), ctx.intern("D"), kind,
                           icts::FastStaTransition::kFall});
    }

    ctx.crpr_mode = icts::FastStaCrprMode::kSamePin;
    ASSERT_TRUE(icts::FastStaTiming::update(ctx)) << ctx.timing_summary.fallback_reason;
    const auto* sp_se_hold = find_worst_rel(ctx, icts::FastStaTimingCheckKind::kHold, "u_ff_p1/Q", "u_ff_p2/D");
    const auto* sp_se_setup = find_worst_rel(ctx, icts::FastStaTimingCheckKind::kSetup, "u_ff_p1/Q", "u_ff_p2/D");
    const auto* sp_hc_hold = find_worst_rel(ctx, icts::FastStaTimingCheckKind::kHold, "u_ff_p2/Q", "u_ff_n1/D");
    const auto* sp_hc_setup = find_worst_rel(ctx, icts::FastStaTimingCheckKind::kSetup, "u_ff_p2/Q", "u_ff_n1/D");
    check_parity("C2_same_pin_same_edge_hold", sp_se_hold, 0.118455, -0.050457);
    check_parity("C2_same_pin_same_edge_setup", sp_se_setup, 0.118455, 9.751243);
    check_parity("C2_same_pin_half_cycle_hold", sp_hc_hold, 0.107402, 5.050003);
    check_parity("C2_same_pin_half_cycle_setup", sp_hc_setup, 0.107402, 4.774616);

    ctx.crpr_mode = icts::FastStaCrprMode::kSameTransition;
    ASSERT_TRUE(icts::FastStaTiming::update(ctx)) << ctx.timing_summary.fallback_reason;
    const auto* st_se_hold = find_worst_rel(ctx, icts::FastStaTimingCheckKind::kHold, "u_ff_p1/Q", "u_ff_p2/D");
    const auto* st_hc_hold = find_worst_rel(ctx, icts::FastStaTimingCheckKind::kHold, "u_ff_p2/Q", "u_ff_n1/D");
    const auto* st_hc_setup = find_worst_rel(ctx, icts::FastStaTimingCheckKind::kSetup, "u_ff_p2/Q", "u_ff_n1/D");
    check_parity("C2_same_trans_same_edge_hold", st_se_hold, 0.118455, -0.050457);
    check_parity("C2_same_trans_half_cycle_hold", st_hc_hold, 0.000000, 4.942600);
    check_parity("C2_same_trans_half_cycle_setup", st_hc_setup, 0.000000, 4.667214);
    EXPECT_DOUBLE_EQ(st_hc_hold->crpr_ns, 0.0);
    EXPECT_DOUBLE_EQ(st_hc_setup->crpr_ns, 0.0);
  }

  // ==================== Case 3: Generated Clock (divide_by 2) Master->Gen & Gen->Gen ====================
  {
    const ScopedTimingInput sdc(R"sdc(
create_clock -name clk -period 10.0 -waveform {0.0 5.0} [get_ports clk]
create_generated_clock -name gclk -source [get_pins u_div/CK] -divide_by 2 [get_pins u_div/Q]
set_propagated_clock [get_clocks {clk gclk}]
set_clock_transition 0.05 [get_clocks clk]
set_timing_derate -early -clock -cell_delay 0.88
set_timing_derate -late  -clock -cell_delay 1.14
set_timing_derate -early -clock -net_delay  0.90
set_timing_derate -late  -clock -net_delay  1.12
)sdc");
    ASSERT_TRUE(sdc.ready());
    icts::FastStaContext ctx;
    load_cells(ctx);
    ctx.constraints = NativeConstraintFacts(sdc.path(), {"u_div/CK", "u_div/Q"});
    ASSERT_TRUE(ctx.constraints.ok());

    const auto clk = add_pin(ctx, icts::FastStaNodeKind::kSource, "clk", "", "clk", "", 0.0, icts::FastStaNodeDomain::kClock, true);
    const auto r_a = add_pin(ctx, icts::FastStaNodeKind::kBufferInput, "u_root/A", "u_root", "A", "CLKBUF_X1", 0.04, icts::FastStaNodeDomain::kClock);
    const auto r_y = add_pin(ctx, icts::FastStaNodeKind::kBufferOutput, "u_root/Y", "u_root", "Y", "CLKBUF_X1", 0.0, icts::FastStaNodeDomain::kClock);
    const auto div_ck = add_pin(ctx, icts::FastStaNodeKind::kBufferInput, "u_div/CK", "u_div", "CK", "DFF_X1", 0.03, icts::FastStaNodeDomain::kClock);
    const auto div_q = add_pin(ctx, icts::FastStaNodeKind::kBufferOutput, "u_div/Q", "u_div", "Q", "DFF_X1", 0.0, icts::FastStaNodeDomain::kClock);
    const auto div_d = add_pin(ctx, icts::FastStaNodeKind::kSink, "u_div/D", "u_div", "D", "DFF_X1", 0.02, icts::FastStaNodeDomain::kLogic);
    const auto g_a = add_pin(ctx, icts::FastStaNodeKind::kBufferInput, "u_gen/A", "u_gen", "A", "CLKBUF_X1", 0.04, icts::FastStaNodeDomain::kClock);
    const auto g_y = add_pin(ctx, icts::FastStaNodeKind::kBufferOutput, "u_gen/Y", "u_gen", "Y", "CLKBUF_X1", 0.0, icts::FastStaNodeDomain::kClock);
    const auto fm_ck = add_pin(ctx, icts::FastStaNodeKind::kSink, "u_ff_m/CK", "u_ff_m", "CK", "DFF_X1", 0.03, icts::FastStaNodeDomain::kClock);
    const auto fg1_ck = add_pin(ctx, icts::FastStaNodeKind::kSink, "u_ff_g1/CK", "u_ff_g1", "CK", "DFF_X1", 0.03, icts::FastStaNodeDomain::kClock);
    const auto fg2_ck = add_pin(ctx, icts::FastStaNodeKind::kSink, "u_ff_g2/CK", "u_ff_g2", "CK", "DFF_X1", 0.03, icts::FastStaNodeDomain::kClock);
    const auto fm_q = add_pin(ctx, icts::FastStaNodeKind::kSource, "u_ff_m/Q", "u_ff_m", "Q", "DFF_X1", 0.0, icts::FastStaNodeDomain::kLogic);
    const auto fg1_d = add_pin(ctx, icts::FastStaNodeKind::kSink, "u_ff_g1/D", "u_ff_g1", "D", "DFF_X1", 0.02, icts::FastStaNodeDomain::kLogic);
    const auto fg1_q = add_pin(ctx, icts::FastStaNodeKind::kSource, "u_ff_g1/Q", "u_ff_g1", "Q", "DFF_X1", 0.0, icts::FastStaNodeDomain::kLogic);
    const auto fg2_d = add_pin(ctx, icts::FastStaNodeKind::kSink, "u_ff_g2/D", "u_ff_g2", "D", "DFF_X1", 0.02, icts::FastStaNodeDomain::kLogic);
    ctx.source_node_id = clk;
    ctx.clock_name = "clk";
    ctx.clock_period_ns = 10.0;
    ctx.root_input_slew_ns = 0.05;
    ctx.buffer_input_node_id_by_inst = {{"u_root", r_a}, {"u_gen", g_a}};
    ctx.buffer_output_node_id_by_inst = {{"u_root", r_y}, {"u_gen", g_y}};

    make_rc_net(ctx, "clk", clk, 0.02, {{r_a, 110.0, 0.05, 0.04}}, icts::FastStaNetDomain::kClock);
    make_rc_net(ctx, "n_root", r_y, 0.02, {{div_ck, 90.0, 0.05, 0.03}, {fm_ck, 60.0, 0.04, 0.03}}, icts::FastStaNetDomain::kClock);
    make_rc_net(ctx, "n_div", div_q, 0.02, {{div_d, 30.0, 0.02, 0.02}, {g_a, 100.0, 0.05, 0.04}}, icts::FastStaNetDomain::kClock);
    make_rc_net(ctx, "n_gen", g_y, 0.02, {{fg1_ck, 70.0, 0.04, 0.03}, {fg2_ck, 80.0, 0.04, 0.03}}, icts::FastStaNetDomain::kClock);
    make_rc_net(ctx, "d_mg", fm_q, 0.01, {{fg1_d, 40.0, 0.03, 0.02}}, icts::FastStaNetDomain::kLogic);
    make_rc_net(ctx, "d_gg", fg1_q, 0.01, {{fg2_d, 40.0, 0.03, 0.02}}, icts::FastStaNetDomain::kLogic);

    auto& lg = ctx.editLogicGraph();
    lg.launches.push_back({icts::FastStaPointIndexOf(div_q), icts::FastStaPointIndexOf(div_ck), ctx.intern("DFF_X1"), ctx.intern("CK"), ctx.intern("Q"),
                           icts::FastStaTransition::kRise});
    lg.launches.push_back({icts::FastStaPointIndexOf(fm_q), icts::FastStaPointIndexOf(fm_ck), ctx.intern("DFF_X1"), ctx.intern("CK"), ctx.intern("Q"),
                           icts::FastStaTransition::kRise});
    lg.launches.push_back({icts::FastStaPointIndexOf(fg1_q), icts::FastStaPointIndexOf(fg1_ck), ctx.intern("DFF_X1"), ctx.intern("CK"), ctx.intern("Q"),
                           icts::FastStaTransition::kRise});
    for (const auto kind : {icts::FastStaTimingCheckKind::kHold, icts::FastStaTimingCheckKind::kSetup}) {
      lg.checks.push_back({icts::FastStaPointIndexOf(fg1_d), icts::FastStaPointIndexOf(fg1_ck), ctx.intern("DFF_X1"), ctx.intern("CK"), ctx.intern("D"), kind,
                           icts::FastStaTransition::kRise});
      lg.checks.push_back({icts::FastStaPointIndexOf(fg2_d), icts::FastStaPointIndexOf(fg2_ck), ctx.intern("DFF_X1"), ctx.intern("CK"), ctx.intern("D"), kind,
                           icts::FastStaTransition::kRise});
    }
    ASSERT_TRUE(icts::FastStaTiming::update(ctx)) << ctx.timing_summary.fallback_reason;

    const auto* mg_hold = find_worst_rel(ctx, icts::FastStaTimingCheckKind::kHold, "u_ff_m/Q", "u_ff_g1/D");
    const auto* mg_setup = find_worst_rel(ctx, icts::FastStaTimingCheckKind::kSetup, "u_ff_m/Q", "u_ff_g1/D");
    const auto* gg_hold = find_worst_rel(ctx, icts::FastStaTimingCheckKind::kHold, "u_ff_g1/Q", "u_ff_g2/D");
    const auto* gg_setup = find_worst_rel(ctx, icts::FastStaTimingCheckKind::kSetup, "u_ff_g1/Q", "u_ff_g2/D");
    check_parity("C3_master_to_gen_hold", mg_hold, 0.033370, -0.380737);
    check_parity("C3_master_to_gen_setup", mg_setup, 0.033370, 10.006502);
    check_parity("C3_gen_to_gen_hold", gg_hold, 0.108054, -0.051048);
    check_parity("C3_gen_to_gen_setup", gg_setup, 0.108054, 19.751196);
  }

  // ==================== Case 4: Reconvergent Hold Masking (Cell/Net-Scoped Derates, 0 False Hold Masking) ====================
  {
    const ScopedTimingInput sdc(R"sdc(
create_clock -name clk -period 10.0 -waveform {0.0 5.0} [get_ports clk]
set_propagated_clock [get_clocks clk]
set_clock_transition 0.05 [get_clocks clk]
set_timing_derate -early -clock -cell_delay 0.70 [get_cells {u_sh1 u_sh2}]
set_timing_derate -late  -clock -cell_delay 1.50 [get_cells {u_sh1 u_sh2}]
set_timing_derate -early -clock -net_delay  0.70 [get_nets {n_sh1 n_sh2}]
set_timing_derate -late  -clock -net_delay  1.50 [get_nets {n_sh1 n_sh2}]
)sdc");
    ASSERT_TRUE(sdc.ready());
    icts::FastStaContext ctx;
    load_cells(ctx);
    ctx.constraints = NativeConstraintFacts(sdc.path(), {}, {"u_sh1", "u_sh2"}, {"n_sh1", "n_sh2"});
    ASSERT_TRUE(ctx.constraints.ok());
    ASSERT_FALSE(ctx.constraints.timing_derates.empty());

    const auto clk = add_pin(ctx, icts::FastStaNodeKind::kSource, "clk", "", "clk", "", 0.0, icts::FastStaNodeDomain::kClock, true);
    const auto sh1_a = add_pin(ctx, icts::FastStaNodeKind::kBufferInput, "u_sh1/A", "u_sh1", "A", "CLKBUF_X1", 0.04, icts::FastStaNodeDomain::kClock);
    const auto sh1_y = add_pin(ctx, icts::FastStaNodeKind::kBufferOutput, "u_sh1/Y", "u_sh1", "Y", "CLKBUF_X1", 0.0, icts::FastStaNodeDomain::kClock);
    const auto sh2_a = add_pin(ctx, icts::FastStaNodeKind::kBufferInput, "u_sh2/A", "u_sh2", "A", "CLKBUF_X1", 0.04, icts::FastStaNodeDomain::kClock);
    const auto sh2_y = add_pin(ctx, icts::FastStaNodeKind::kBufferOutput, "u_sh2/Y", "u_sh2", "Y", "CLKBUF_X1", 0.0, icts::FastStaNodeDomain::kClock);
    const auto o1_a = add_pin(ctx, icts::FastStaNodeKind::kBufferInput, "u_o1/A", "u_o1", "A", "CLKBUF_X1", 0.04, icts::FastStaNodeDomain::kClock);
    const auto o1_y = add_pin(ctx, icts::FastStaNodeKind::kBufferOutput, "u_o1/Y", "u_o1", "Y", "CLKBUF_X1", 0.0, icts::FastStaNodeDomain::kClock);
    const auto o2_a = add_pin(ctx, icts::FastStaNodeKind::kBufferInput, "u_o2/A", "u_o2", "A", "CLKBUF_X1", 0.04, icts::FastStaNodeDomain::kClock);
    const auto o2_y = add_pin(ctx, icts::FastStaNodeKind::kBufferOutput, "u_o2/Y", "u_o2", "Y", "CLKBUF_X1", 0.0, icts::FastStaNodeDomain::kClock);
    const auto ffs_ck = add_pin(ctx, icts::FastStaNodeKind::kSink, "u_ff_same/CK", "u_ff_same", "CK", "DFF_X1", 0.03, icts::FastStaNodeDomain::kClock);
    const auto ffc_ck = add_pin(ctx, icts::FastStaNodeKind::kSink, "u_ff_cap/CK", "u_ff_cap", "CK", "DFF_X1", 0.03, icts::FastStaNodeDomain::kClock);
    const auto ffo_ck = add_pin(ctx, icts::FastStaNodeKind::kSink, "u_ff_other/CK", "u_ff_other", "CK", "DFF_X1", 0.03, icts::FastStaNodeDomain::kClock);

    const auto ffs_q = add_pin(ctx, icts::FastStaNodeKind::kSource, "u_ff_same/Q", "u_ff_same", "Q", "DFF_X1", 0.0, icts::FastStaNodeDomain::kLogic);
    const auto ffo_q = add_pin(ctx, icts::FastStaNodeKind::kSource, "u_ff_other/Q", "u_ff_other", "Q", "DFF_X1", 0.0, icts::FastStaNodeDomain::kLogic);
    const auto df_a = add_pin(ctx, icts::FastStaNodeKind::kBufferInput, "u_dly_fast/A", "u_dly_fast", "A", "BUF_FAST", 0.02, icts::FastStaNodeDomain::kLogic);
    const auto df_y = add_pin(ctx, icts::FastStaNodeKind::kBufferOutput, "u_dly_fast/Y", "u_dly_fast", "Y", "BUF_FAST", 0.0, icts::FastStaNodeDomain::kLogic);
    const auto do_a = add_pin(ctx, icts::FastStaNodeKind::kBufferInput, "u_dly_oth/A", "u_dly_oth", "A", "BUF_FAST", 0.02, icts::FastStaNodeDomain::kLogic);
    const auto do_y = add_pin(ctx, icts::FastStaNodeKind::kBufferOutput, "u_dly_oth/Y", "u_dly_oth", "Y", "BUF_FAST", 0.0, icts::FastStaNodeDomain::kLogic);
    const auto or_a = add_pin(ctx, icts::FastStaNodeKind::kBufferInput, "u_or/A", "u_or", "A", "OR2_X1", 0.02, icts::FastStaNodeDomain::kLogic);
    const auto or_b = add_pin(ctx, icts::FastStaNodeKind::kBufferInput, "u_or/B", "u_or", "B", "OR2_X1", 0.02, icts::FastStaNodeDomain::kLogic);
    const auto or_y = add_pin(ctx, icts::FastStaNodeKind::kBufferOutput, "u_or/Y", "u_or", "Y", "OR2_X1", 0.0, icts::FastStaNodeDomain::kLogic);
    const auto ffc_d = add_pin(ctx, icts::FastStaNodeKind::kSink, "u_ff_cap/D", "u_ff_cap", "D", "DFF_X1", 0.02, icts::FastStaNodeDomain::kLogic);

    ctx.source_node_id = clk;
    ctx.clock_name = "clk";
    ctx.clock_period_ns = 10.0;
    ctx.root_input_slew_ns = 0.05;
    ctx.buffer_input_node_id_by_inst = {{"u_sh1", sh1_a}, {"u_sh2", sh2_a}, {"u_o1", o1_a}, {"u_o2", o2_a}};
    ctx.buffer_output_node_id_by_inst = {{"u_sh1", sh1_y}, {"u_sh2", sh2_y}, {"u_o1", o1_y}, {"u_o2", o2_y}};

    make_rc_net(ctx, "clk", clk, 0.02, {{sh1_a, 120.0, 0.06, 0.04}, {o1_a, 120.0, 0.06, 0.04}}, icts::FastStaNetDomain::kClock);
    make_rc_net(ctx, "n_sh1", sh1_y, 0.02, {{sh2_a, 250.0, 0.12, 0.04}}, icts::FastStaNetDomain::kClock);
    make_rc_net(ctx, "n_sh2", sh2_y, 0.02, {{ffs_ck, 50.0, 0.04, 0.03}, {ffc_ck, 50.0, 0.04, 0.03}}, icts::FastStaNetDomain::kClock);
    make_rc_net(ctx, "n_o1", o1_y, 0.02, {{o2_a, 250.0, 0.12, 0.04}}, icts::FastStaNetDomain::kClock);
    make_rc_net(ctx, "n_o2", o2_y, 0.02, {{ffo_ck, 50.0, 0.04, 0.03}}, icts::FastStaNetDomain::kClock);
    make_rc_net(ctx, "q_same", ffs_q, 0.01, {{df_a, 30.0, 0.03, 0.02}}, icts::FastStaNetDomain::kLogic);
    make_rc_net(ctx, "q_oth", ffo_q, 0.01, {{do_a, 30.0, 0.03, 0.02}}, icts::FastStaNetDomain::kLogic);
    make_rc_net(ctx, "a_in", df_y, 0.01, {{or_a, 30.0, 0.03, 0.02}}, icts::FastStaNetDomain::kLogic);
    make_rc_net(ctx, "b_in", do_y, 0.01, {{or_b, 30.0, 0.03, 0.02}}, icts::FastStaNetDomain::kLogic);
    make_rc_net(ctx, "or_y", or_y, 0.01, {{ffc_d, 30.0, 0.03, 0.02}}, icts::FastStaNetDomain::kLogic);

    auto& lg = ctx.editLogicGraph();
    lg.launches.push_back({icts::FastStaPointIndexOf(ffs_q), icts::FastStaPointIndexOf(ffs_ck), ctx.intern("DFF_X1"), ctx.intern("CK"), ctx.intern("Q"),
                           icts::FastStaTransition::kRise});
    lg.launches.push_back({icts::FastStaPointIndexOf(ffo_q), icts::FastStaPointIndexOf(ffo_ck), ctx.intern("DFF_X1"), ctx.intern("CK"), ctx.intern("Q"),
                           icts::FastStaTransition::kRise});
    lg.arcs.push_back({icts::FastStaPointIndexOf(df_a), icts::FastStaPointIndexOf(df_y), ctx.intern("BUF_FAST"), ctx.intern("A"), ctx.intern("Y"), true});
    lg.arcs.push_back({icts::FastStaPointIndexOf(do_a), icts::FastStaPointIndexOf(do_y), ctx.intern("BUF_FAST"), ctx.intern("A"), ctx.intern("Y"), true});
    lg.arcs.push_back({icts::FastStaPointIndexOf(or_a), icts::FastStaPointIndexOf(or_y), ctx.intern("OR2_X1"), ctx.intern("A"), ctx.intern("Y"), true});
    lg.arcs.push_back({icts::FastStaPointIndexOf(or_b), icts::FastStaPointIndexOf(or_y), ctx.intern("OR2_X1"), ctx.intern("B"), ctx.intern("Y"), true});
    lg.checks.push_back({icts::FastStaPointIndexOf(ffc_d), icts::FastStaPointIndexOf(ffc_ck), ctx.intern("DFF_X1"), ctx.intern("CK"), ctx.intern("D"),
                         icts::FastStaTimingCheckKind::kHold, icts::FastStaTransition::kRise});

    ASSERT_TRUE(icts::FastStaTiming::update(ctx)) << ctx.timing_summary.fallback_reason;
    // Confirm u_ff_same genuinely won raw early arrival at u_ff_cap/D (so naive CRPR would mask u_ff_other's violation!).
    ASSERT_EQ(ctx.nodeTiming(ffc_d, true)[0].launch_clock_node_id, ffs_ck);

    const auto* same_hold = find_worst_rel(ctx, icts::FastStaTimingCheckKind::kHold, "u_ff_same/Q", "u_ff_cap/D");
    const auto* other_hold = find_worst_rel(ctx, icts::FastStaTimingCheckKind::kHold, "u_ff_other/Q", "u_ff_cap/D");
    const auto* ep_worst = find_worst_rel(ctx, icts::FastStaTimingCheckKind::kHold, "", "u_ff_cap/D");
    ASSERT_TRUE(same_hold && other_hold && ep_worst);
    EXPECT_EQ(ep_worst->launch_pin_name, "u_ff_other/Q");
    check_parity("C4_reconv_same_branch_hold", same_hold, 0.222521, 0.100017);
    check_parity("C4_reconv_other_branch_hold", other_hold, 0.000000, -0.056263);
    EXPECT_DOUBLE_EQ(other_hold->crpr_ns, 0.0);
    EXPECT_EQ(ctx.timing_summary.hold_violation_count, 1U);
    EXPECT_NEAR(ctx.timing_summary.hold_wns_ns, -0.056263, kParityTolNs);
  }
}

}  // namespace
}  // namespace icts_test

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
#include "FastSTAPower.hh"
#include "IdbCellMaster.h"
#include "IdbLayout.h"
#include "IdbUnits.h"
#include "IstaConstraintReader.hh"
#include "SdcCommand.hpp"
#include "TimingConstraints.hh"
#include "dm_config.h"
#include "gtest/gtest.h"
#include "idm.h"
#include "io/Wrapper.hh"
#include "liberty/FastSTALiberty.hh"
#include "liberty/Lib.hh"
#include "liberty_model/FastSTALibertyModel.hh"
#include "network/Network.hpp"
#include "network/Pin.hpp"
#include "state/FastSTAClockNetParasitic.hh"
#include "state/FastSTAClockState.hh"
#include "timing/FastSTADmpCeff.hh"

namespace icts_test {
namespace {

// Set up native Network objects for value-consumer tests. Parsing is exclusively
// iSTA's frontend; the production loaded-iDB lifecycle has its own adapter tests.
auto NativeConstraintFacts(const std::string& path, const std::vector<std::string>& extra_pin_names = {}) -> icts::SdcClockData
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

}  // namespace
}  // namespace icts_test

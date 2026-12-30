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
 * @file ClockTraceTest.cc
 * @author Dawn Li (dawnli619215645@gmail.com)
 * @date 2026-08-14
 * @brief Native ownership tests for explicit SDC clock propagation evidence.
 */

#include <stdint.h>

#include <cstddef>
#include <map>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "ClockTrace.hh"
#include "ClockTraceNetlist.hh"
#include "Lib.hh"
#include "LibParserCpp.hh"
#include "TimingConstraints.hh"
#include "gtest/gtest.h"

namespace icts_test {
namespace {

enum class Use
{
  kSignal,
  kClock
};

struct PortSpec
{
  std::string name;
  icts::TraceDirection direction = icts::TraceDirection::kInput;
  Use type = Use::kSignal;
  bool liberty_clock = false;
};

enum class LogicKind
{
  kPlain,
  kBuffer,
  kInverter,
  kClockGate,
};

class ClockTraceFixtureInterface : public testing::Test
{
 protected:
  struct Master
  {
    std::string name;
    bool block;
    std::vector<PortSpec> ports;
  };
  std::map<std::string, Master> _masters;

  auto addMaster(const std::string& name, const std::vector<PortSpec>& ports, LogicKind kind = LogicKind::kPlain, bool block = false) -> Master*
  {
    auto* master = &_masters.try_emplace(name, name, block, ports).first->second;
    auto lib_cell = std::make_unique<eccdb::LibCell>(name.c_str(), nullptr);
    for (const auto& port : ports) {
      auto lib_port = std::make_unique<eccdb::LibPort>(port.name.c_str());
      lib_port->set_port_type(port.direction == icts::TraceDirection::kOutput ? eccdb::LibPort::LibertyPortType::kOutput : eccdb::LibPort::LibertyPortType::kInput);
      lib_port->set_is_clock(port.liberty_clock);
      lib_port->set_is_clock_pin(port.liberty_clock);
      if (kind == LogicKind::kClockGate && port.liberty_clock) {
        lib_port->set_clock_gate_clock_pin(true);
      }
      if (port.direction == icts::TraceDirection::kOutput && (kind == LogicKind::kBuffer || kind == LogicKind::kPlain)) {
        lib_port->set_func_expr(liberty_convert_expr(liberty_parse_expr("A")));
      } else if (port.direction == icts::TraceDirection::kOutput && kind == LogicKind::kInverter) {
        lib_port->set_func_expr(liberty_convert_expr(liberty_parse_expr("!A")));
      }
      lib_cell->addLibertyPort(std::move(lib_port));
    }
    if (kind == LogicKind::kClockGate) {
      lib_cell->set_is_clock_gating_integrated_cell(true);
    }
    _lib_cells[name] = lib_cell.get();
    _owned_lib_cells.push_back(std::move(lib_cell));
    return master;
  }

  auto addInst(const std::string& name, Master* master, bool sequential = false) -> icts::TraceInstance*
  {
    auto* inst = _design.addInstance(name, master->name);
    inst->macro = master->block;
    inst->sequential = sequential;
    for (const auto& port : master->ports) {
      _design.addPin(port.name, port.direction, port.type == Use::kClock, inst, nullptr);
    }
    return inst;
  }

  static auto pin(icts::TraceInstance* inst, const std::string& name) -> icts::TracePin*
  {
    for (auto* p : inst->pins)
      if (p->name == name)
        return p;
    ADD_FAILURE() << "Unrecognized pin " << name;
    return nullptr;
  }

  auto connect(const std::string& name, const std::vector<icts::TracePin*>& pins) -> icts::TraceNet*
  {
    auto* net = _design.addNet(name, true);
    for (auto* p : pins) {
      EXPECT_NE(p, nullptr);
      if (!p)
        continue;
      EXPECT_EQ(p->net, nullptr);
      p->net = net;
      net->pins.push_back(p);
    }
    return net;
  }

  static auto primaryClock(const std::string& clock_name, const std::string& net_name) -> icts::SdcClockDecl
  {
    return icts::SdcClockDecl{
        .kind = icts::SdcClockDecl::Kind::kPrimary,
        .clock_name = clock_name,
        .targets = {{.kind = icts::SdcObjectKind::kNet, .name = net_name}},
        .generated_sources = {},
        .master_clock_name = {},
        .period_ns = 10.0,
        .period_resolved = true,
        .divide_by = 1,
        .multiply_by = 1,
        .invert = false,
        .is_virtual = false,
        .waveform_ns = {},
        .generated_edges = {},
        .generated_edge_shifts_ns = {},
    };
  }

  static auto generatedClock(const std::string& clock_name, const std::string& net_name, const std::string& master_name) -> icts::SdcClockDecl
  {
    return icts::SdcClockDecl{
        .kind = icts::SdcClockDecl::Kind::kGenerated,
        .clock_name = clock_name,
        .targets = {{.kind = icts::SdcObjectKind::kNet, .name = net_name}},
        .generated_sources = {},
        .master_clock_name = master_name,
        .period_ns = 10.0,
        .period_resolved = true,
        .divide_by = 1,
        .multiply_by = 1,
        .invert = false,
        .is_virtual = false,
        .waveform_ns = {},
        .generated_edges = {},
        .generated_edge_shifts_ns = {},
    };
  }

  static auto clockData(std::vector<icts::SdcClockDecl> clocks) -> icts::SdcClockData
  {
    icts::SdcClockData data;
    data.clocks = std::move(clocks);
    return data;
  }

  auto trace(const icts::SdcClockData& data, std::size_t max_fanout = 32U) -> icts::ClockTraceBuild
  {
    const icts::SdcLibertyCellLookup lookup = [this](const std::string& master_name) -> eccdb::LibCell* {
      const auto iter = _lib_cells.find(master_name);
      return iter == _lib_cells.end() ? nullptr : iter->second;
    };
    return icts::ClockTraceResolver::resolve(data, _design, lookup, max_fanout);
  }

  static auto findRecord(const icts::ClockTraceBuild& build, const std::string& clock_name, const std::string& net_name, const std::string& status)
      -> const icts::ClockTraceRecord*
  {
    for (const auto& record : build.summary.records) {
      if (record.clock_name == clock_name && record.net_name == net_name && record.status == status) {
        return &record;
      }
    }
    return nullptr;
  }

  icts::ClockTraceNetlist _design;
  std::vector<std::unique_ptr<eccdb::LibCell>> _owned_lib_cells;
  std::map<std::string, eccdb::LibCell*> _lib_cells;
};

TEST_F(ClockTraceFixtureInterface, InputOnlyPhysicalBuffersRemainTerminalWithoutPropagationEvidence)
{
  auto* source_master = addMaster("CLK_SOURCE", {{"Y", icts::TraceDirection::kOutput}});
  auto* buffer_master = addMaster("BUF_X1", {{"A"}, {"Y", icts::TraceDirection::kOutput}}, LogicKind::kBuffer);
  auto* inverter_master = addMaster("INV_X1", {{"A"}, {"Y", icts::TraceDirection::kOutput}}, LogicKind::kInverter);
  auto* sink_master = addMaster("DFF_X1", {{"CLK", icts::TraceDirection::kInput, Use::kClock, true}});
  auto* source = addInst("source", source_master);
  auto* buffer = addInst("boundary_buf", buffer_master);
  auto* inverter = addInst("boundary_inv", inverter_master);
  auto* sink = addInst("sink", sink_master, true);
  connect("clk", {pin(source, "Y"), pin(buffer, "A"), pin(inverter, "A"), pin(sink, "CLK")});

  const auto build = trace(clockData({primaryClock("clk", "clk")}));

  ASSERT_EQ(build.output.clock_targets.size(), 1U);
  EXPECT_EQ(build.output.clock_targets.front().terminal_net_names, std::vector<std::string>{"clk"});
  EXPECT_TRUE(build.output.clock_targets.front().propagation_steps.empty());
  const auto* accepted = findRecord(build, "clk", "clk", "accepted");
  ASSERT_NE(accepted, nullptr);
  EXPECT_TRUE(accepted->propagation_steps.empty());
}

TEST_F(ClockTraceFixtureInterface, CompleteLibertyBufferAndInverterTransitionsProduceTypedSteps)
{
  auto* source_master = addMaster("CLK_SOURCE", {{"Y", icts::TraceDirection::kOutput}});
  auto* buffer_master = addMaster("BUF_X1", {{"A"}, {"Y", icts::TraceDirection::kOutput}}, LogicKind::kBuffer);
  auto* inverter_master = addMaster("INV_X1", {{"A"}, {"Y", icts::TraceDirection::kOutput}}, LogicKind::kInverter);
  auto* sink_master = addMaster("DFF_X1", {{"CLK", icts::TraceDirection::kInput, Use::kClock, true}});
  auto* source = addInst("source", source_master);
  auto* buffer = addInst("buf", buffer_master);
  auto* inverter = addInst("inv", inverter_master);
  auto* sink = addInst("sink", sink_master, true);
  connect("root", {pin(source, "Y"), pin(buffer, "A")});
  connect("middle", {pin(buffer, "Y"), pin(inverter, "A")});
  connect("leaf", {pin(inverter, "Y"), pin(sink, "CLK")});

  const auto build = trace(clockData({primaryClock("clk", "root")}));

  ASSERT_EQ(build.output.clock_targets.size(), 1U);
  const auto& target = build.output.clock_targets.front();
  ASSERT_EQ(target.propagation_steps.size(), 2U);
  EXPECT_EQ(target.terminal_net_names, (std::vector<std::string>{"leaf", "middle", "root"}));
  EXPECT_EQ(target.propagation_steps[0].clock_name, "clk");
  EXPECT_EQ(target.propagation_steps[0].inst_name, "buf");
  EXPECT_EQ(target.propagation_steps[0].input_pin_name, "A");
  EXPECT_EQ(target.propagation_steps[0].output_pin_name, "Y");
  EXPECT_EQ(target.propagation_steps[0].input_net_name, "root");
  EXPECT_EQ(target.propagation_steps[0].output_net_name, "middle");
  EXPECT_EQ(target.propagation_steps[0].kind, icts::ClockTracePropagationKind::kBuffer);
  EXPECT_EQ(target.propagation_steps[1].inst_name, "inv");
  EXPECT_EQ(target.propagation_steps[1].input_net_name, "middle");
  EXPECT_EQ(target.propagation_steps[1].output_net_name, "leaf");
  EXPECT_EQ(target.propagation_steps[1].kind, icts::ClockTracePropagationKind::kInverter);
  EXPECT_EQ(target.propagation_steps[0].ownership_reason, "sdc_reachable_owned_transition");
  EXPECT_EQ(target.propagation_steps[1].ownership_reason, "sdc_reachable_owned_transition");
}

TEST_F(ClockTraceFixtureInterface, TruePropagationPreservesInputOnlySameClockBoundaryNet)
{
  auto* source_master = addMaster("CLK_SOURCE", {{"Y", icts::TraceDirection::kOutput}});
  auto* buffer_master = addMaster("BUF_X1", {{"A"}, {"Y", icts::TraceDirection::kOutput}}, LogicKind::kBuffer);
  auto* inverter_master = addMaster("INV_X1", {{"A"}, {"Y", icts::TraceDirection::kOutput}}, LogicKind::kInverter);
  auto* sink_master = addMaster("DFF_X1", {{"CLK", icts::TraceDirection::kInput, Use::kClock, true}});
  auto* source = addInst("source", source_master);
  auto* buffer = addInst("propagating_buf", buffer_master);
  auto* boundary = addInst("input_only_inv", inverter_master);
  auto* sink = addInst("sink", sink_master, true);
  connect("root", {pin(source, "Y"), pin(buffer, "A"), pin(boundary, "A")});
  connect("leaf", {pin(buffer, "Y"), pin(sink, "CLK")});

  const auto build = trace(clockData({primaryClock("clk", "root")}));

  ASSERT_TRUE(build.ok());
  ASSERT_EQ(build.output.clock_targets.size(), 1U);
  const auto& target = build.output.clock_targets.front();
  ASSERT_EQ(target.propagation_steps.size(), 1U);
  EXPECT_EQ(target.propagation_steps.front().inst_name, "propagating_buf");
  EXPECT_EQ(target.propagation_steps.front().input_net_name, "root");
  EXPECT_EQ(target.propagation_steps.front().output_net_name, "leaf");
  EXPECT_EQ(target.terminal_net_names, (std::vector<std::string>{"leaf", "root"}));
}

TEST_F(ClockTraceFixtureInterface, DirectSourceSinksRemainOwnedIndependentOfSynthesisFanout)
{
  auto* source_master = addMaster("CLK_SOURCE", {{"Y", icts::TraceDirection::kOutput}});
  auto* buffer_master = addMaster("BUF_X1", {{"A"}, {"Y", icts::TraceDirection::kOutput}}, LogicKind::kBuffer);
  auto* sink_master = addMaster("DFF_X1", {{"CLK", icts::TraceDirection::kInput, Use::kClock, true}});
  auto* source = addInst("source", source_master);
  auto* buffer = addInst("buf", buffer_master);
  auto* direct_sink = addInst("direct_sink", sink_master, true);
  connect("root", {pin(source, "Y"), pin(buffer, "A"), pin(direct_sink, "CLK")});

  std::vector<icts::TracePin*> leaf_pins{pin(buffer, "Y")};
  for (std::size_t index = 0U; index < 5U; ++index) {
    auto* sink = addInst("leaf_sink_" + std::to_string(index), sink_master, true);
    leaf_pins.push_back(pin(sink, "CLK"));
  }
  connect("leaf", leaf_pins);
  const auto data = clockData({primaryClock("clk", "root")});

  const auto low_fanout_build = trace(data, 1U);
  const auto high_fanout_build = trace(data, 128U);

  ASSERT_TRUE(low_fanout_build.ok());
  ASSERT_TRUE(high_fanout_build.ok());
  ASSERT_EQ(low_fanout_build.output.clock_targets.size(), 1U);
  ASSERT_EQ(high_fanout_build.output.clock_targets.size(), 1U);
  EXPECT_EQ(low_fanout_build.output.clock_targets.front().terminal_net_names, (std::vector<std::string>{"leaf", "root"}));
  EXPECT_EQ(high_fanout_build.output.clock_targets.front().terminal_net_names, low_fanout_build.output.clock_targets.front().terminal_net_names);
  EXPECT_NE(findRecord(low_fanout_build, "clk", "root", "accepted"), nullptr);
  EXPECT_NE(findRecord(high_fanout_build, "clk", "root", "accepted"), nullptr);
}

TEST_F(ClockTraceFixtureInterface, AmbiguousOwnershipRejectsTheWholeTraceInputDeterministically)
{
  auto* source_master = addMaster("CLK_SOURCE", {{"Y", icts::TraceDirection::kOutput}});
  auto* sink_master = addMaster("DFF_X1", {{"CLK", icts::TraceDirection::kInput, Use::kClock, true}});
  auto* source = addInst("source", source_master);
  auto* sink = addInst("sink", sink_master, true);
  connect("shared", {pin(source, "Y"), pin(sink, "CLK")});
  auto left = primaryClock("left", "shared");
  auto right = primaryClock("right", "shared");

  const auto forward = trace(clockData({left, right}));
  const auto reverse = trace(clockData({right, left}));

  EXPECT_EQ(forward.status, icts::ClockTraceBuildStatusCode::kAmbiguousOwnership);
  EXPECT_EQ(forward.message, "clock_trace_ambiguous_ownership");
  EXPECT_TRUE(forward.output.clock_targets.empty());
  ASSERT_EQ(forward.summary.records.size(), 2U);
  const auto* left_record = findRecord(forward, "left", "shared", "ambiguous");
  const auto* right_record = findRecord(forward, "right", "shared", "ambiguous");
  ASSERT_NE(left_record, nullptr);
  ASSERT_NE(right_record, nullptr);
  EXPECT_EQ(left_record->reason, "target_net_reachable_from_multiple_sdc_clocks");
  EXPECT_EQ(right_record->reason, "target_net_reachable_from_multiple_sdc_clocks");
  ASSERT_EQ(reverse.summary.records.size(), forward.summary.records.size());
  for (std::size_t index = 0U; index < forward.summary.records.size(); ++index) {
    EXPECT_EQ(reverse.summary.records[index].clock_name, forward.summary.records[index].clock_name);
    EXPECT_EQ(reverse.summary.records[index].net_name, forward.summary.records[index].net_name);
    EXPECT_EQ(reverse.summary.records[index].status, forward.summary.records[index].status);
    EXPECT_EQ(reverse.summary.records[index].reason, forward.summary.records[index].reason);
  }
}

TEST_F(ClockTraceFixtureInterface, ClockGateLatchAndMacroAreTerminalWhileAnUnpinnedStagePassesThePrimaryClock)
{
  auto* source_master = addMaster("CLK_SOURCE", {{"Y", icts::TraceDirection::kOutput}});
  auto* icg_master
      = addMaster("ICG_X1", {{"CK", icts::TraceDirection::kInput, Use::kSignal, true}, {"EN"}, {"Q", icts::TraceDirection::kOutput}}, LogicKind::kClockGate);
  auto* mux_master = addMaster("MUX_X1", {{"A"}, {"B"}, {"Y", icts::TraceDirection::kOutput}});
  auto* latch_master = addMaster("LATCH_X1", {{"G", icts::TraceDirection::kInput, Use::kClock, true}});
  auto* macro_master = addMaster("MACRO", {{"CLK", icts::TraceDirection::kInput, Use::kSignal, true}}, LogicKind::kPlain, true);
  auto* sink_master = addMaster("DFF_X1", {{"CLK", icts::TraceDirection::kInput, Use::kClock, true}});
  auto* source = addInst("source", source_master);
  auto* icg = addInst("icg", icg_master);
  auto* mux = addInst("mux", mux_master);
  auto* latch = addInst("latch", latch_master, true);
  auto* macro = addInst("macro", macro_master);
  auto* icg_sink = addInst("icg_sink", sink_master, true);
  auto* mux_sink = addInst("mux_sink", sink_master, true);
  connect("root", {pin(source, "Y"), pin(icg, "CK"), pin(mux, "A"), pin(latch, "G"), pin(macro, "CLK")});
  connect("icg_leaf", {pin(icg, "Q"), pin(icg_sink, "CLK")});
  connect("mux_leaf", {pin(mux, "Y"), pin(mux_sink, "CLK")});

  const auto build = trace(clockData({primaryClock("clk", "root")}));

  const auto* accepted = findRecord(build, "clk", "root", "accepted");
  ASSERT_NE(accepted, nullptr);
  EXPECT_EQ(accepted->sequential_clock_sinks, 1U);
  EXPECT_EQ(accepted->macro_clock_sinks, 1U);
  EXPECT_TRUE(accepted->propagation_steps.empty());
  const auto* icg_stop = findRecord(build, "clk", "icg_leaf", "trace_stop");
  ASSERT_NE(icg_stop, nullptr);
  EXPECT_EQ(icg_stop->reason, "non_propagation_clock_boundary");
  EXPECT_EQ(findRecord(build, "clk", "icg_leaf", "accepted"), nullptr);

  // The mux's select is not pinned by SDC, so which clock reaches its output is
  // undecidable. Ownership stays with the declared primary clock, which claims the
  // downstream net as its own stage rather than stopping at the boundary.
  const auto* mux_accept = findRecord(build, "clk", "mux_leaf", "accepted");
  ASSERT_NE(mux_accept, nullptr);
  ASSERT_EQ(mux_accept->propagation_steps.size(), 1U);
  EXPECT_EQ(mux_accept->propagation_steps.front().kind, icts::ClockTracePropagationKind::kClockMux);
  EXPECT_EQ(findRecord(build, "clk", "mux_leaf", "trace_stop"), nullptr);
}

TEST_F(ClockTraceFixtureInterface, CaseSelectedMuxTracesTheInvertedInputAndDoesNotClaimOrdinaryGates)
{
  auto* source_master = addMaster("CLK_SOURCE", {{"Y", icts::TraceDirection::kOutput}});
  auto* inverter_master = addMaster("INV_X1", {{"A"}, {"Y", icts::TraceDirection::kOutput}}, LogicKind::kInverter);
  auto* sink_master = addMaster("DFF_X1", {{"CK", icts::TraceDirection::kInput, Use::kClock, true}});
  auto* source = addInst("source", source_master);
  auto* mode_source = addInst("mode_source", source_master);
  auto* inverter = addInst("inv", inverter_master);
  auto* direct_sink = addInst("direct_sink", sink_master, true);
  auto* root = connect("root", {pin(source, "Y"), pin(inverter, "A"), pin(direct_sink, "CK")});
  auto* mode = connect("mode", {pin(mode_source, "Y")});

  const auto set_function = [&](const std::string& master, const char* function) -> void {
    auto* port = _lib_cells.at(master)->get_cell_port_or_port_bus("Y");
    port->set_func_expr(liberty_convert_expr(liberty_parse_expr(function)));
    port->set_func_expr_str(function);
  };
  auto* mux_master = addMaster("MUX", {{"A"}, {"B"}, {"S"}, {"Y", icts::TraceDirection::kOutput}});
  set_function("MUX", "(A & !S) | (B & S)");
  auto* mux = addInst("mux", mux_master);
  auto* inverted_sink = addInst("inverted_sink", sink_master, true);
  connect(root->name, {pin(mux, "B")});
  connect(mode->name, {pin(mux, "S")});
  connect("inverted", {pin(inverter, "Y"), pin(mux, "A")});
  connect("mux_leaf", {pin(mux, "Y"), pin(inverted_sink, "CK")});

  for (const auto& [name, function] : {std::pair{"and", "A & S"}, std::pair{"nand", "!(A & S)"}, std::pair{"xor", "A ^ S"}}) {
    auto* master = addMaster(name, {{"A"}, {"S"}, {"Y", icts::TraceDirection::kOutput}});
    set_function(name, function);
    auto* gate = addInst(name, master);
    auto* sink = addInst(std::string(name) + "_sink", sink_master, true);
    connect(root->name, {pin(gate, "A")});
    connect(mode->name, {pin(gate, "S")});
    connect(std::string(name) + "_leaf", {pin(gate, "Y"), pin(sink, "CK")});
  }

  auto data = clockData({primaryClock("clk", "root")});
  for (const auto value : {icts::SdcCaseValue::kZero, icts::SdcCaseValue::kOne}) {
    // A case on the actual driver constrains all of this net's selectors.
    data.case_analyses = {{.value = value, .objects = {{.kind = icts::SdcObjectKind::kPin, .name = "mode_source/Y"}}}};
    const auto build = trace(data);
    ASSERT_TRUE(build.ok());
    const auto* accepted = findRecord(build, "clk", "mux_leaf", "accepted");
    ASSERT_NE(accepted, nullptr);
    const bool inverted = value == icts::SdcCaseValue::kZero;
    ASSERT_EQ(accepted->propagation_steps.size(), inverted ? 2U : 1U);
    if (inverted) {
      EXPECT_EQ(accepted->propagation_steps.front().kind, icts::ClockTracePropagationKind::kInverter);
    }
    const auto& step = accepted->propagation_steps.back();
    EXPECT_EQ(step.input_pin_name, inverted ? "A" : "B");
    EXPECT_EQ(step.kind, icts::ClockTracePropagationKind::kModeSelectedMux);
    for (const auto* name : {"and_leaf", "nand_leaf", "xor_leaf"}) {
      EXPECT_EQ(findRecord(build, "clk", name, "accepted"), nullptr) << name;
    }
  }
}

TEST_F(ClockTraceFixtureInterface, LibertyClockGateArcCrossesMisdeclaredLefOutput)
{
  auto* source_master = addMaster("CLK_SOURCE", {{"Y", icts::TraceDirection::kOutput}});
  auto* gate_master = addMaster("ICG_X1", {{"CK", icts::TraceDirection::kInput, Use::kClock, true}, {"E"}, {"ECK", icts::TraceDirection::kInput, Use::kClock}});
  auto* sink_master = addMaster("DFF_X1", {{"CK", icts::TraceDirection::kInput, Use::kClock, true}});
  auto* lib_cell = _lib_cells.at("ICG_X1");
  lib_cell->get_cell_port_or_port_bus("ECK")->set_port_type(eccdb::LibPort::LibertyPortType::kOutput);
  const auto add_arc = [lib_cell](const char* source, const char* sink, const char* timing_type) -> void {
    auto arc = std::make_unique<eccdb::LibArc>();
    arc->set_src_port(source);
    arc->set_snk_port(sink);
    arc->set_timing_type(timing_type);
    arc->set_timing_sense("positive_unate");
    arc->set_owner_cell(lib_cell);
    lib_cell->addLibertyArc(std::move(arc));
  };
  add_arc("CK", "ECK", "combinational");
  add_arc("CK", "E", "setup_rising");
  ASSERT_TRUE(lib_cell->isICG());

  auto* source = addInst("source", source_master);
  auto* gate = addInst("gate", gate_master);
  auto* sink = addInst("sink", sink_master, true);
  connect("root", {pin(source, "Y"), pin(gate, "CK")});
  connect("gated", {pin(gate, "ECK"), pin(sink, "CK")});

  const auto build = trace(clockData({primaryClock("clk", "root")}));
  ASSERT_EQ(build.output.clock_targets.size(), 1U);
  const auto& target = build.output.clock_targets.front();
  ASSERT_EQ(target.propagation_steps.size(), 1U);
  EXPECT_EQ(target.propagation_steps.front().kind, icts::ClockTracePropagationKind::kClockGate);
  EXPECT_EQ(target.propagation_steps.front().input_pin_name, "CK");
  EXPECT_EQ(target.propagation_steps.front().output_pin_name, "ECK");
  const auto* root_record = findRecord(build, "clk", "root", "accepted");
  ASSERT_NE(root_record, nullptr);
  EXPECT_EQ(root_record->target_kind, "clock_gate_ck");
  ASSERT_NE(findRecord(build, "clk", "gated", "accepted"), nullptr);

  const auto generated = trace(clockData({primaryClock("clk", "root"), generatedClock("gclk", "gated", "clk")}));
  ASSERT_EQ(generated.output.clock_targets.size(), 2U);
  const auto* generated_master_root = findRecord(generated, "clk", "root", "accepted");
  ASSERT_NE(generated_master_root, nullptr);
  EXPECT_EQ(generated_master_root->target_kind, "clock_gate_ck");
  EXPECT_EQ(findRecord(generated, "clk", "gated", "accepted"), nullptr);
  ASSERT_NE(findRecord(generated, "gclk", "gated", "accepted"), nullptr);

  auto stopped = clockData({primaryClock("clk", "root")});
  stopped.case_analyses.push_back({.value = icts::SdcCaseValue::kZero, .objects = {{.kind = icts::SdcObjectKind::kPin, .name = "gate:CK"}}});
  EXPECT_EQ(findRecord(trace(stopped), "clk", "gated", "accepted"), nullptr);
}

TEST_F(ClockTraceFixtureInterface, RejectsConflictingGeneratedClockOwnersRegardlessOfDeclarationOrder)
{
  auto* master = addMaster("FF", {{"CK", icts::TraceDirection::kInput, Use::kClock, true}});
  auto* sink = addInst("sink", master, true);
  connect("leaf", {pin(sink, "CK")});
  auto one = generatedClock("slow", "leaf", "master");
  auto two = generatedClock("fast", "leaf", "master");
  for (const auto& data : {clockData({one, two}), clockData({two, one})}) {
    const auto build = trace(data);
    EXPECT_EQ(build.status, icts::ClockTraceBuildStatusCode::kAmbiguousOwnership);
    EXPECT_TRUE(build.output.clock_targets.empty());
    EXPECT_NE(findRecord(build, "slow", "leaf", "ambiguous"), nullptr);
    EXPECT_NE(findRecord(build, "fast", "leaf", "ambiguous"), nullptr);
  }
}

TEST_F(ClockTraceFixtureInterface, AdditiveGeneratedClockSharesTheTargetInEitherDeclarationOrder)
{
  auto* master = addMaster("FF", {{"CK", icts::TraceDirection::kInput, Use::kClock, true}});
  connect("leaf", {pin(addInst("sink", master, true), "CK")});
  auto one = generatedClock("slow", "leaf", "master");
  auto two = generatedClock("fast", "leaf", "master");
  two.add = true;
  for (const auto& data : {clockData({one, two}), clockData({two, one})}) {
    const auto build = trace(data);
    ASSERT_TRUE(build.ok()) << build.message;
    EXPECT_EQ(build.output.clock_targets.size(), 2U);
    EXPECT_NE(findRecord(build, "slow", "leaf", "accepted"), nullptr);
    EXPECT_NE(findRecord(build, "fast", "leaf", "accepted"), nullptr);
  }
}

TEST_F(ClockTraceFixtureInterface, MacroClockEvidenceCanComeFromAnEdgeOrCheckArc)
{
  for (const std::string name : {"rising_edge", "falling_edge", "setup_rising", "combinational"}) {
    auto* master = addMaster(name, {{"CK"}, {"Q", icts::TraceDirection::kOutput}}, LogicKind::kPlain, true);
    auto* cell = _lib_cells.at(name);
    auto arc = std::make_unique<eccdb::LibArc>();
    arc->set_src_port("CK");
    arc->set_snk_port("Q");
    arc->set_timing_type(name.c_str());
    arc->set_owner_cell(cell);
    cell->addLibertyArc(std::move(arc));
    connect(name, {pin(addInst(name, master), "CK")});
    const auto build = trace(clockData({primaryClock("clk", name)}));
    EXPECT_EQ(findRecord(build, "clk", name, "accepted") != nullptr, name != "combinational") << name;
  }
}

TEST_F(ClockTraceFixtureInterface, DoesNotClaimPhysicalClockGateWithTwoClockInputs)
{
  auto* master = addMaster(
      "ICG",
      {{"CK", icts::TraceDirection::kInput, Use::kClock, true}, {"CK2", icts::TraceDirection::kInput, Use::kClock}, {"Q", icts::TraceDirection::kOutput}},
      LogicKind::kClockGate);
  auto* gate = addInst("grp/gate", master);
  auto* lib = _lib_cells.at("ICG");
  for (auto* source : {"CK", "CK2"}) {
    auto arc = std::make_unique<eccdb::LibArc>();
    arc->set_src_port(source);
    arc->set_snk_port("Q");
    arc->set_timing_type("combinational");
    arc->set_timing_sense("positive_unate");
    arc->set_owner_cell(lib);
    lib->addLibertyArc(std::move(arc));
  }
  auto* ff = addMaster("FF", {{"CK", icts::TraceDirection::kInput, Use::kClock, true}});
  auto* sink = addInst("sink", ff, true);
  connect("root", {pin(gate, "CK")});
  connect("alt", {pin(gate, "CK2")});
  connect("leaf", {pin(gate, "Q"), pin(sink, "CK")});
  const auto build = trace(clockData({primaryClock("clk", "root")}));
  ASSERT_TRUE(build.ok());
  ASSERT_EQ(build.output.clock_targets.size(), 1U);
  EXPECT_TRUE(build.output.clock_targets.front().propagation_steps.empty());
  EXPECT_EQ(findRecord(build, "clk", "leaf", "accepted"), nullptr);
}

TEST_F(ClockTraceFixtureInterface, GeneratedClockTargetStopsMasterClockOwnershipBeforeItsBoundary)
{
  auto* source_master = addMaster("CLK_SOURCE", {{"Y", icts::TraceDirection::kOutput}});
  auto* buffer_master = addMaster("BUF_X1", {{"A"}, {"Y", icts::TraceDirection::kOutput}}, LogicKind::kBuffer);
  auto* sink_master = addMaster("DFF_X1", {{"CLK", icts::TraceDirection::kInput, Use::kClock, true}});
  auto* source = addInst("source", source_master);
  auto* buffer = addInst("gen_driver", buffer_master);
  auto* sink = addInst("sink", sink_master, true);
  connect("root", {pin(source, "Y"), pin(buffer, "A")});
  connect("generated", {pin(buffer, "Y"), pin(sink, "CLK")});
  auto primary = primaryClock("master", "root");
  auto generated = generatedClock("generated", "generated", "master");

  const auto build = trace(clockData({primary, generated}));

  const auto* master_stop = findRecord(build, "master", "generated", "trace_stop");
  ASSERT_NE(master_stop, nullptr);
  EXPECT_EQ(master_stop->target_kind, "generated_clock_boundary");
  EXPECT_EQ(master_stop->reason, "generated");
  EXPECT_EQ(findRecord(build, "master", "generated", "accepted"), nullptr);
  const auto* generated_accept = findRecord(build, "generated", "generated", "accepted");
  ASSERT_NE(generated_accept, nullptr);
  EXPECT_TRUE(generated_accept->propagation_steps.empty());
}

TEST_F(ClockTraceFixtureInterface, AnUnpinnedStageStopsAGeneratedClock)
{
  auto* source_master = addMaster("CLK_SOURCE", {{"Y", icts::TraceDirection::kOutput}});
  auto* buffer_master = addMaster("BUF_X1", {{"A"}, {"Y", icts::TraceDirection::kOutput}}, LogicKind::kBuffer);
  auto* mux_master = addMaster("MUX_X1", {{"A"}, {"B"}, {"Y", icts::TraceDirection::kOutput}});
  auto* sink_master = addMaster("DFF_X1", {{"CLK", icts::TraceDirection::kInput, Use::kClock, true}});
  auto* source = addInst("source", source_master);
  auto* buffer = addInst("gen_driver", buffer_master);
  auto* mux = addInst("mux", mux_master);
  auto* sink = addInst("mux_sink", sink_master, true);
  connect("root", {pin(source, "Y"), pin(buffer, "A"), pin(mux, "B")});
  connect("gen_clk", {pin(buffer, "Y"), pin(mux, "A")});
  connect("mux_leaf", {pin(mux, "Y"), pin(sink, "CLK")});
  auto primary = primaryClock("master", "root");
  auto generated = generatedClock("generated", "gen_clk", "master");

  const auto build = trace(clockData({primary, generated}));

  const auto* generated_stop = findRecord(build, "generated", "mux_leaf", "trace_stop");
  ASSERT_NE(generated_stop, nullptr);
  EXPECT_EQ(generated_stop->target_kind, "clock_mux_select_undecidable_generated_clock");
  EXPECT_EQ(findRecord(build, "generated", "mux_leaf", "accepted"), nullptr);
}

TEST_F(ClockTraceFixtureInterface, LeafBufferDriversStayPropagationStepsAndTerminalNets)
{
  auto* source_master = addMaster("CLK_SOURCE", {{"Y", icts::TraceDirection::kOutput}});
  auto* buffer_master = addMaster("BUF_X1", {{"A"}, {"Y", icts::TraceDirection::kOutput}}, LogicKind::kBuffer);
  auto* sink_master = addMaster("DFF_X1", {{"CLK", icts::TraceDirection::kInput, Use::kClock, true}});
  auto* source = addInst("source", source_master);
  auto* left = addInst("left_buffer", buffer_master);
  auto* right = addInst("right_buffer", buffer_master);
  auto* left_sink = addInst("left_sink", sink_master, true);
  auto* right_sink = addInst("right_sink", sink_master, true);
  connect("root", {pin(source, "Y"), pin(left, "A"), pin(right, "A")});
  connect("left_leaf", {pin(left, "Y"), pin(left_sink, "CLK")});
  connect("right_leaf", {pin(right, "Y"), pin(right_sink, "CLK")});

  const auto build = trace(clockData({primaryClock("clk", "root")}));

  ASSERT_EQ(build.output.clock_targets.size(), 1U);
  const auto& target = build.output.clock_targets.front();
  EXPECT_EQ(target.clock_net_name, "root");
  ASSERT_EQ(target.propagation_steps.size(), 2U);
  EXPECT_EQ(target.propagation_steps[0].inst_name, "left_buffer");
  EXPECT_EQ(target.propagation_steps[0].input_net_name, "root");
  EXPECT_EQ(target.propagation_steps[0].output_net_name, "left_leaf");
  EXPECT_EQ(target.propagation_steps[0].kind, icts::ClockTracePropagationKind::kBuffer);
  EXPECT_EQ(target.propagation_steps[1].inst_name, "right_buffer");
  EXPECT_EQ(target.propagation_steps[1].input_net_name, "root");
  EXPECT_EQ(target.propagation_steps[1].output_net_name, "right_leaf");
  EXPECT_EQ(target.propagation_steps[1].kind, icts::ClockTracePropagationKind::kBuffer);
  ASSERT_EQ(target.terminal_net_names.size(), 3U);
  EXPECT_EQ(target.terminal_net_names[0], "left_leaf");
  EXPECT_EQ(target.terminal_net_names[1], "right_leaf");
  EXPECT_EQ(target.terminal_net_names[2], "root");
}

TEST_F(ClockTraceFixtureInterface, MultipleResolvedSeedsDoNotCreateCompatibilityClockTargets)
{
  auto* source_master = addMaster("CLK_SOURCE", {{"Y", icts::TraceDirection::kOutput}});
  auto* sink_master = addMaster("DFF_X1", {{"CLK", icts::TraceDirection::kInput, Use::kClock, true}});
  auto* left_source = addInst("left_source", source_master);
  auto* right_source = addInst("right_source", source_master);
  auto* left_sink = addInst("left_sink", sink_master, true);
  auto* right_sink = addInst("right_sink", sink_master, true);
  connect("left", {pin(left_source, "Y"), pin(left_sink, "CLK")});
  connect("right", {pin(right_source, "Y"), pin(right_sink, "CLK")});
  auto clock = primaryClock("clk", "left");
  clock.targets.push_back({.kind = icts::SdcObjectKind::kNet, .name = "right"});

  const auto build = trace(clockData({clock}));

  EXPECT_NE(findRecord(build, "clk", "left", "accepted"), nullptr);
  EXPECT_NE(findRecord(build, "clk", "right", "accepted"), nullptr);
  EXPECT_TRUE(build.output.clock_targets.empty());
}

TEST_F(ClockTraceFixtureInterface, ParallelScanPreservesUnownedSinkOrderAcrossGrowth)
{
  auto* sink = addMaster("FF", {{"CK", icts::TraceDirection::kInput, Use::kClock, true}});
  for (std::size_t i = 0; i < 1025; ++i) {
    auto* ff = addInst("ff_" + std::to_string(i), sink, true);
    connect("clock_" + std::to_string(i), {pin(ff, "CK")});
  }
  const auto data = clockData({primaryClock("clk", "clock_0")});
  const auto serial = icts::ClockTraceResolver::resolve(data, _design, {}, 0, 1);
  const auto parallel = icts::ClockTraceResolver::resolve(data, _design, {}, 0, 4);
  ASSERT_TRUE(serial.ok());
  ASSERT_TRUE(parallel.ok());
  const auto& expected = serial.summary.unowned_clock_like_records;
  const auto& observed = parallel.summary.unowned_clock_like_records;
  ASSERT_EQ(expected.size(), 1024U);
  ASSERT_EQ(observed.size(), expected.size());
  for (std::size_t i = 0; i < expected.size(); ++i) {
    EXPECT_EQ(observed[i].net_name, expected[i].net_name);
    EXPECT_EQ(observed[i].sequential_clock_sinks, 1U);
  }
}

}  // namespace
}  // namespace icts_test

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
 * @file FastSTAIncrementalTest.cc
 * @author Dawn Li (dawnli619215645@gmail.com)
 * @date 2026-09-13
 * @brief Incremental timing equivalence, batch rollback and scaling regressions.
 */

#include <cmath>
#include <cstddef>
#include <initializer_list>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "FastSTA.hh"
#include "FastSTAClockTiming.hh"
#include "FastSTAConstraints.hh"
#include "FastSTADirtyRegion.hh"
#include "FastSTADmpCeff.hh"
#include "FastSTADriverResponseMemo.hh"
#include "FastSTAPower.hh"
#include "FastSTATiming.hh"
#include "builder/FastSTAGraphImport.hh"
#include "fixture/FastSTATestModel.hh"
#include "gtest/gtest.h"
#include "io/Wrapper.hh"
#include "liberty_model/FastSTACondition.hh"
#include "liberty_model/FastSTALibertyModel.hh"
#include "state/FastSTAClockState.hh"
#include "timing/FastSTAElectrical.hh"
#include "timing/FastSTALogicAnalysis.hh"

namespace icts_test {
namespace {

TEST(FastSTATest, CompiledConditionSyntaxRetainsCurrentCaseFactsAndSwitchingPin)
{
  std::unordered_map<std::string, bool> facts{{"A", true}, {"B", false}};
  const auto lookup = [&](const std::string& name) -> std::optional<bool> {
    const auto found = facts.find(name);
    return found == facts.end() ? std::nullopt : std::optional<bool>{found->second};
  };
  using Value = icts::FastStaLogicValue;
  EXPECT_EQ(icts::FastStaCondition::evaluate("A & B", lookup), Value::kZero);
  facts["B"] = true;
  EXPECT_EQ(icts::FastStaCondition::evaluate("A & B", lookup), Value::kOne);
  facts.erase("A");
  EXPECT_EQ(icts::FastStaCondition::evaluate("A & B", lookup), Value::kUnknown);
  EXPECT_EQ(icts::FastStaCondition::isSensitized("A & B", "A", lookup), Value::kOne);
  EXPECT_EQ(icts::FastStaCondition::isSensitized("A & B", "B", lookup), Value::kUnknown);
  facts["B"] = false;
  EXPECT_EQ(icts::FastStaCondition::isSensitized("A & B", "A", lookup), Value::kZero);
  EXPECT_EQ(icts::FastStaCondition::evaluate("A &", lookup), Value::kInvalid);
  facts["A"] = false;
  EXPECT_EQ(icts::FastStaCondition::evaluate("A & B", lookup), Value::kZero);
}

TEST(FastSTATest, ExactDriverMemoUsesModelValuesAndExactWaveKeysAcrossFrames)
{
  auto memo = std::make_shared<icts::FastStaDriverResponseMemo>();
  auto cell = MakeCell("BUF_X1", 0.20, 1.5, 0.01);
  cell.timing_arcs = {cell.timing_arc};
  const auto original = cell;
  const auto frame = memo->prepare({{cell.cell_master, cell}});
  const icts::FastStaPiModel pi{.near_cap_pf = 0.01, .resistance_ohm = 20.0, .far_cap_pf = 0.03};
  const auto cold = icts::FastStaDmpCeff::calcDriverTiming(cell, cell.timing_arcs.front(), pi, icts::FastStaTransition::kRise, 0.1);
  ASSERT_TRUE(cold.valid);
  EXPECT_EQ(frame.calculate(7U, cell, 0U, pi, icts::FastStaTransition::kRise, 0.1), cold);
  EXPECT_EQ(memo->counters().hits, 0U);
  const auto copied = cell;  // A new value-owned context must share the exact response.
  const auto next = memo->prepare({{copied.cell_master, copied}});
  EXPECT_EQ(next.calculate(7U, copied, 0U, pi, icts::FastStaTransition::kRise, 0.1), cold);
  EXPECT_EQ(memo->counters().hits, 1U);
  const auto nearby = std::nextafter(0.1, 1.0);
  EXPECT_EQ(next.calculate(7U, copied, 0U, pi, icts::FastStaTransition::kRise, nearby),
            icts::FastStaDmpCeff::calcDriverTiming(copied, copied.timing_arcs.front(), pi, icts::FastStaTransition::kRise, nearby));
  EXPECT_EQ(memo->counters().hits, 1U);  // No rounding into a neighboring key.
  auto changed_pi = pi;
  changed_pi.resistance_ohm += 0.01;
  EXPECT_EQ(next.calculate(7U, copied, 0U, changed_pi, icts::FastStaTransition::kRise, 0.1),
            icts::FastStaDmpCeff::calcDriverTiming(copied, copied.timing_arcs.front(), changed_pi, icts::FastStaTransition::kRise, 0.1));
  EXPECT_EQ(memo->counters().hits, 1U);
  cell.output_threshold_rise -= 0.03;
  cell.timing_arcs.front().delay_tables.front().values.front() += 0.05;
  const auto changed = memo->prepare({{cell.cell_master, cell}});
  const auto updated = icts::FastStaDmpCeff::calcDriverTiming(cell, cell.timing_arcs.front(), pi, icts::FastStaTransition::kRise, 0.1);
  EXPECT_EQ(changed.calculate(7U, cell, 0U, pi, icts::FastStaTransition::kRise, 0.1), updated);
  EXPECT_NE(updated, cold);
  EXPECT_EQ(memo->counters().hits, 1U);
  EXPECT_EQ(frame.calculate(7U, original, 0U, pi, icts::FastStaTransition::kRise, 0.1), cold);
}

TEST(FastSTATest, ExactDriverMemoEvictionAndCompleteLogicRemainColdEquivalent)
{
  auto memo = std::make_shared<icts::FastStaDriverResponseMemo>();
  auto cell = MakeCell("BUF_X1", 0.20, 1.5, 0.01);
  cell.timing_arcs = {cell.timing_arc};
  const auto frame = memo->prepare({{cell.cell_master, cell}});
  const icts::FastStaPiModel pi{.near_cap_pf = 0.01, .resistance_ohm = 20.0, .far_cap_pf = 0.03};
  for (const auto slew : {0.1, 0.2, 0.3, 0.4, 0.5, 0.1})
    EXPECT_EQ(frame.calculate(7U, cell, 0U, pi, icts::FastStaTransition::kRise, slew),
              icts::FastStaDmpCeff::calcDriverTiming(cell, cell.timing_arcs.front(), pi, icts::FastStaTransition::kRise, slew));
  EXPECT_EQ(memo->counters().entries, 4U);
  const auto make_context = []() -> icts::FastStaContext {
    auto context = MakeClockAndLogicContext();
    // The base fixture connects its launch directly to a cell arc. Add an
    // actual RC net so this control exercises receiver waveform propagation.
    const auto driver = context.logicGraph().arcs.back().from_node_id;
    const auto receiver = context.nodes.size();
    const auto net_id = context.nets.size();
    context.nodes.push_back(MakeNode(icts::FastStaNodeKind::kBufferInput, "logic_input/A", "logic_input", "A", "BUF_X1", {}, 0.1, net_id, {}));
    context.nodes.back().domain = icts::FastStaNodeDomain::kLogic;
    context.node_id_by_name.emplace("logic_input/A", receiver);
    context.nodes.at(driver).output_net_ids.push_back(net_id);
    context.editLogicGraph().arcs.back().from_node_id = receiver;
    auto net = MakeNet("logic_wire", driver, {receiver}, 3.0,
                       MakeParasitic({MakeRcNode("logic_wire@0", 0.01, 0.0, 0.01, 0.0, driver), MakeRcNode("logic_wire@1", 0.01, 0.1, 0.11, 0.0, receiver)},
                                     {icts::FastStaRcEdge{.from = 0U, .to = 1U, .resistance_ohm = 100.0}}, 0U));
    net.domain = icts::FastStaNetDomain::kLogic;
    context.net_id_by_name.emplace(net.name(), net_id);
    context.nets.push_back(std::move(net));
    return context;
  };
  auto cold = make_context();
  ASSERT_TRUE(icts::FastStaTiming::update(cold));
  auto first = make_context();
  first.driver_response_memo = memo;
  ASSERT_TRUE(icts::FastStaTiming::update(first));
  EXPECT_TRUE(TimingStatesMatch(first, cold));
  const auto before = memo->counters();
  auto repeated = make_context();
  repeated.driver_response_memo = memo;
  ASSERT_TRUE(icts::FastStaTiming::update(repeated));
  EXPECT_TRUE(TimingStatesMatch(repeated, cold));
  EXPECT_GT(memo->counters().hits, before.hits);
  EXPECT_GT(memo->counters().load_hits, before.load_hits);
  repeated.root_input_slew_ns += 0.2;
  auto changed_cold = repeated;
  changed_cold.driver_response_memo.reset();
  ASSERT_TRUE(icts::FastStaTiming::update(repeated));
  ASSERT_TRUE(icts::FastStaTiming::update(changed_cold));
  EXPECT_TRUE(TimingStatesMatch(repeated, changed_cold));
  ASSERT_EQ(repeated.timing_relations.size(), changed_cold.timing_relations.size());
  for (std::size_t i = 0U; i < repeated.timing_relations.size(); ++i) {
    EXPECT_EQ(repeated.timing_relations[i].relation_id, changed_cold.timing_relations[i].relation_id);
    EXPECT_DOUBLE_EQ(repeated.timing_relations[i].slack_ns, changed_cold.timing_relations[i].slack_ns);
  }
  ASSERT_TRUE(icts::FastStaPower::update(repeated));
  ASSERT_TRUE(icts::FastStaPower::update(changed_cold));
  EXPECT_DOUBLE_EQ(repeated.power.total_power_w, changed_cold.power.total_power_w);
}

TEST(FastSTATest, ExactLoadMemoVerifiesWaveformElmoreAndReceiverThresholdModel)
{
  icts::FastStaDriverResponseMemo memo;
  auto cell = MakeCell("BUF_X1", 0.20, 1.5, 0.01);
  cell.library_name = "driver_library";
  cell.timing_arcs = {cell.timing_arc};
  auto receiver = MakeCell("LOAD_X1", 0.20, 1.5, 0.01);
  receiver.library_name = "receiver_library";
  const auto frame = memo.prepare({{cell.cell_master, cell}, {receiver.cell_master, receiver}});
  const icts::FastStaPiModel pi{.near_cap_pf = 0.01, .resistance_ohm = 20.0, .far_cap_pf = 0.03};
  const auto waveform = frame.calculate(7U, cell, 0U, pi, icts::FastStaTransition::kRise, 0.1);
  ASSERT_TRUE(waveform.valid);
  const auto check = [&](const auto& view, const auto& wave, double elmore, const auto* load) -> void {
    const auto expected = icts::FastStaDmpCeff::calcLoadDelaySlew(wave, elmore, load);
    const auto actual = view.calculateLoad(7U, 8U, wave, elmore, load);
    EXPECT_EQ(actual.valid, expected.valid);
    EXPECT_DOUBLE_EQ(actual.wire_delay_ns, expected.wire_delay_ns);
    EXPECT_DOUBLE_EQ(actual.load_slew_ns, expected.load_slew_ns);
  };
  check(frame, waveform, 0.03, &receiver);
  EXPECT_EQ(memo.counters().load_hits, 0U);
  check(frame, waveform, 0.03, &receiver);
  EXPECT_EQ(memo.counters().load_hits, 1U);
  check(frame, waveform, std::nextafter(0.03, 1.0), &receiver);
  EXPECT_EQ(memo.counters().load_hits, 1U);
  EXPECT_EQ(memo.counters().load_entries, 1U);  // RC changes replace this receiver's prior entry.
  receiver.input_threshold_rise = 0.4;
  receiver.slew_upper_threshold_rise = 0.8;
  const auto changed = memo.prepare({{cell.cell_master, cell}, {receiver.cell_master, receiver}});
  check(changed, waveform, 0.03, &receiver);
  EXPECT_EQ(memo.counters().load_hits, 1U);
  const auto changed_wave = changed.calculate(7U, cell, 0U, pi, icts::FastStaTransition::kRise, 0.2);
  ASSERT_NE(changed_wave, waveform);
  check(changed, changed_wave, 0.03, &receiver);
  EXPECT_EQ(memo.counters().load_hits, 1U);
  check(changed, changed_wave, 0.03, static_cast<const icts::FastStaLibertyCell*>(nullptr));
  EXPECT_EQ(memo.counters().load_hits, 1U);
}

TEST(FastSTATest, ExactLoadMemoKeepsFiniteWaveHistoryAndRebuildsEvictedResponses)
{
  icts::FastStaDriverResponseMemo memo;
  auto cell = MakeCell("BUF_X1", 0.20, 1.5, 0.01);
  cell.timing_arcs = {cell.timing_arc};
  const auto frame = memo.prepare({{cell.cell_master, cell}});
  const icts::FastStaPiModel pi{.near_cap_pf = 0.01, .resistance_ohm = 20.0, .far_cap_pf = 0.03};
  for (const auto slew : {0.1, 0.2, 0.3, 0.4, 0.5, 0.1}) {
    const auto wave = frame.calculate(7U, cell, 0U, pi, icts::FastStaTransition::kRise, slew);
    ASSERT_TRUE(wave.valid);
    const auto expected = icts::FastStaDmpCeff::calcLoadDelaySlew(wave, 0.03, &cell);
    const auto actual = frame.calculateLoad(7U, 8U, wave, 0.03, &cell);
    EXPECT_EQ(actual.valid, expected.valid);
    EXPECT_DOUBLE_EQ(actual.wire_delay_ns, expected.wire_delay_ns);
    EXPECT_DOUBLE_EQ(actual.load_slew_ns, expected.load_slew_ns);
  }
  EXPECT_EQ(memo.counters().load_entries, 4U);
}

TEST(FastSTATest, CasePropagationSettlesReverseControlChainAndRebuildsChangedAssignments)
{
  auto context = MakeClockAndLogicContext();
  constexpr std::size_t stages = 65U;
  std::unordered_map<std::string, icts::FastStaNodeId> pins;
  const auto append = [&](const std::string& inst, const std::string& port, const std::string& function) -> void {
    auto node = MakeNode(icts::FastStaNodeKind::kSink, inst + "/" + port, inst, port, "", {}, 0.0, icts::kInvalidFastStaNetId, {});
    node.domain = icts::FastStaNodeDomain::kLogic;
    node.setPortName(port);
    node.setLogicFunction(function);
    const auto id = context.nodes.size();
    pins.emplace(node.name(), id);
    context.node_id_by_name.emplace(node.name(), id);
    context.nodes.push_back(std::move(node));
  };
  // Place later stages first: correctness must not depend on storage order or
  // on a fixed number of whole-graph sweeps through this control path.
  for (auto stage = stages; stage > 0U; --stage) {
    const auto inst = "control_" + std::to_string(stage - 1U);
    append(inst, "A", "");
    append(inst, "Y", "!A");
  }
  append("constant", "Y", "U | !U");
  append("join", "A", "");
  append("join", "B", "");
  append("join", "Y", "A ^ B");
  append("unknown", "Y", "U");
  const auto connect = [&](const std::string& name, const std::string& from, const std::string& to) -> void {
    icts::FastStaNet net;
    net.setName(name);
    net.domain = icts::FastStaNetDomain::kLogic;
    net.setDriver(pins.at(from));
    net.mutableLoads() = {pins.at(to)};
    context.nets.push_back(std::move(net));
  };
  for (auto stage = stages - 1U; stage > 0U; --stage)
    connect("control_net_" + std::to_string(stage), "control_" + std::to_string(stage - 1U) + "/Y", "control_" + std::to_string(stage) + "/A");
  connect("join_from_chain", "control_64/Y", "join/A");
  connect("join_from_constant", "constant/Y", "join/B");
  for (const bool input : {false, true}) {
    context.constraints.case_analyses
        = {{.value = input ? icts::SdcCaseValue::kOne : icts::SdcCaseValue::kZero, .objects = {{icts::SdcObjectKind::kPin, "control_0/A"}}}};
    const auto failure = icts::FastStaConstraints::prepare(context);
    ASSERT_FALSE(failure.has_value()) << failure.value_or("");
    for (std::size_t stage = 0U; stage < stages; ++stage) {
      const bool expected = input != ((stage + 1U) % 2U != 0U);
      EXPECT_EQ(context.nodes.at(pins.at("control_" + std::to_string(stage) + "/Y")).case_value, expected);
    }
    EXPECT_EQ(context.nodes.at(pins.at("constant/Y")).case_value, true);
    EXPECT_EQ(context.nodes.at(pins.at("join/Y")).case_value, input);
    EXPECT_FALSE(context.nodes.at(pins.at("unknown/Y")).case_value.has_value());
  }
}

TEST(FastSTATest, TopologyLaunchWaveformFilteringMatchesColdForUnchangedSlewAndCases)
{
  enum class Change
  {
    kUnchanged,
    kSlew,
    kCases
  };
  for (const auto change : {Change::kUnchanged, Change::kSlew, Change::kCases}) {
    SCOPED_TRACE(static_cast<int>(change));
    auto context = MakeClockAndLogicContext();
    ASSERT_TRUE(icts::FastStaTiming::update(context)) << context.timing_summary.fallback_reason;
    const auto previous = icts::FastStaTiming::captureLaunchClocks(context);
    ASSERT_TRUE(previous.reusable);
    if (change == Change::kSlew)
      context.root_input_slew_ns += 0.2;
    if (change == Change::kCases)
      context.case_values["changed_control"] = true;
    auto cold = context;
    ASSERT_TRUE(icts::FastStaTiming::update(cold));
    const icts::FastStaDirtyRegion region{.valid = true, .node_ids = {0U, 1U, 2U, 3U}, .net_ids = {0U, 1U}, .load_update_net_ids = {}, .start_node_ids = {}};
    const auto prior_logic = context;
    bool snapshot_called = false;
    std::size_t journal_nodes = 0U;
    const auto snapshot = [&](const icts::fast_sta::LogicAnalysis& analysis) -> void {
      snapshot_called = true;
      for (icts::FastStaNodeId id = 0U; id < context.nodes.size(); ++id) {
        if (analysis.includes(id) && context.nodes.at(id).domain == icts::FastStaNodeDomain::kLogic) {
          ++journal_nodes;
          EXPECT_DOUBLE_EQ(context.nodes.at(id).clockTiming().arrival_ns, prior_logic.nodes.at(id).clockTiming().arrival_ns);
          EXPECT_DOUBLE_EQ(context.nodes.at(id).clockTiming().slew_ns, prior_logic.nodes.at(id).clockTiming().slew_ns);
        }
      }
    };
    ASSERT_TRUE(icts::FastStaTiming::updateClockTopology(context, region, &previous, snapshot));
    EXPECT_TRUE(snapshot_called);
    EXPECT_EQ(journal_nodes, context.timing_summary.updated_logic_node_count);
    EXPECT_TRUE(TimingStatesMatch(context, cold));
    ASSERT_EQ(context.timing_relations.size(), cold.timing_relations.size());
    for (std::size_t index = 0U; index < cold.timing_relations.size(); ++index) {
      EXPECT_EQ(context.timing_relations[index].relation_id, cold.timing_relations[index].relation_id);
      EXPECT_DOUBLE_EQ(context.timing_relations[index].slack_ns, cold.timing_relations[index].slack_ns);
    }
    if (change == Change::kUnchanged)
      EXPECT_EQ(context.timing_summary.updated_logic_node_count, 0U);
    else
      EXPECT_GT(context.timing_summary.updated_logic_node_count, 0U);
    ASSERT_TRUE(icts::FastStaPower::update(context));
    ASSERT_TRUE(icts::FastStaPower::update(cold));
    EXPECT_DOUBLE_EQ(context.power.total_power_w, cold.power.total_power_w);
  }
}

TEST(FastSTATest, NativeDesignLimitsAlsoBoundImportedLogicPinsAndNets)
{
  auto context = MakeTwoLevelContext();
  context.sdc_max_transition_ns = 0.2;
  context.sdc_max_cap_pf = 0.4;
  context.liberty_cell_by_master.at("BUF_X1").output_cap_limit_pf = 0.1;
  icts::Wrapper wrapper;
  context.wrapper = &wrapper;
  context.electrical_limits = std::make_shared<icts::ScopedElectricalLimits>();
  icts::FastStaEnvironment environment{.wrapper = &wrapper, .max_fanout = 8};
  icts::WrapperTimingGraph graph;
  graph.status = icts::WrapperTimingGraphStatus::kComplete;
  for (const auto& node : context.nodes) {
    graph.nodes.push_back(
        {.pin_name = node.name(), .inst_name = node.instName(), .cell_master = node.cellMaster(), .max_slew_ns = node.name() == "buf2/A" ? 0.05 : 0.3});
  }
  for (auto& net : context.nets) {
    net.domain = icts::FastStaNetDomain::kLogic;
  }
  std::string failure;
  ASSERT_TRUE(icts::fast_sta::AppendTimingGraph(environment, graph, context, failure)) << failure;
  EXPECT_EQ(icts::fast_sta::ResolvePinSlewLimit(context, context.nodes.at(1U), {}, false, 0U).value, 0.2);
  EXPECT_EQ(icts::fast_sta::ResolvePinSlewLimit(context, context.nodes.at(3U), {}, false, 0U).value, 0.05);
  EXPECT_EQ(icts::fast_sta::ResolveNetCapLimit(context, context.nets.at(0U), {}, false, 0U).net.value, 0.4);
  EXPECT_EQ(icts::fast_sta::ResolveNetCapLimit(context, context.nets.at(1U), {}, false, 0U).net.value, 0.1);
  EXPECT_DOUBLE_EQ(context.nets.at(1U).maxFanout(), 8.0);
}

}  // namespace
}  // namespace icts_test

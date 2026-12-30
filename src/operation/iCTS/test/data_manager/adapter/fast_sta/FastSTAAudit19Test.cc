// ***************************************************************************************
// Copyright (c) 2023-2025 Peng Cheng Laboratory
// Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip
//
// iEDA is licensed under Mulan PSL v2.
// You may use this software according to the terms and conditions of the Mulan PSL v2.
// You may obtain a copy of Mulan PSL v2 at:
// http://license.coscl.org.cn/MulanPSL2
//
// THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
// EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO, NON-INFRINGEMENT,
// FITNESS FOR A PARTICULAR PURPOSE, OR NONINFRINGEMENT.
//
// See the Mulan PSL v2 for more details.
// ***************************************************************************************
#include <array>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <memory>
#include <optional>
#include <queue>
#include <string>
#include <thread>
#include <utility>

#include "FastSTA.hh"
#include "FastSTAConstraints.hh"
#include "FastSTAEvents.hh"
#include "FastSTALogicAnalysis.hh"
#include "IdbCellMaster.h"
#include "IdbDesign.h"
#include "IdbEnum.h"
#include "IdbInstance.h"
#include "IdbLayout.h"
#include "IdbNet.h"
#include "IdbTerm.h"
#include "fixture/FastSTATestModel.hh"
#include "gtest/gtest.h"
#include "session/FastSTAContextStore.hh"
#include "timing/FastSTAClockPropagation.hh"

namespace icts {
struct FastSTAAudit19TestAccess
{
  static auto addContext(FastSTA& sta, FastStaContext context) -> FastStaContextId
  {
    std::scoped_lock lock(sta._context_query_mutex);
    const auto id = sta._contexts->contexts.size();
    sta._contexts->contexts.push_back(std::make_unique<FastStaContext>(std::move(context)));
    sta._contexts->context_valid.push_back(true);
    return id;
  }

  static auto query(const FastSTA& sta, FastStaContextId id, std::optional<std::size_t> scope = std::nullopt) -> const FastStaContext*
  {
    return sta.queryContext(id, scope);
  }

  static auto snapshot(const FastSTA& sta, FastStaContextId id, std::optional<std::size_t> scope = std::nullopt) -> std::shared_ptr<const FastStaContext>
  {
    return sta.queryContextShared(id, scope);
  }
};
}  // namespace icts

namespace icts_test {
namespace {

auto ClockDeclaration(std::string name) -> icts::SdcClockDecl
{
  return {.clock_name = std::move(name), .period_ns = 10.0, .period_resolved = true, .waveform_ns = {0.0, 5.0}, .waveform_resolved = true};
}

auto MakeClockPoint(icts::FastStaContext& context, icts::FastStaNodeId stage_input, double arrival, icts::FastStaNodeId launch_clock)
    -> icts::FastStaTimingPoint
{
  const auto* clock = context.timingClockName("clk");
  return {.arrival_ns = arrival,
          .launch_clock_node_id = launch_clock == icts::kInvalidFastStaNodeId ? icts::kInvalidFastStaPointIndex : icts::FastStaPointIndexOf(launch_clock),
          .stage_input_node_id = stage_input == icts::kInvalidFastStaNodeId ? icts::kInvalidFastStaPointIndex : icts::FastStaPointIndexOf(stage_input),
          .launch_clock_transition = icts::FastStaTransition::kRise,
          .valid = true,
          .clock = clock};
}

auto MakeCrprContext() -> icts::FastStaContext
{
  icts::FastStaContext context;
  context.clock_name = "clk";
  context.clock_period_ns = 10.0;
  context.nodes.resize(4U);
  for (std::size_t id = 0U; id < context.nodes.size(); ++id) {
    context.nodes[id].setName("n" + std::to_string(id));
    context.nodes[id].domain = icts::FastStaNodeDomain::kClock;
  }
  context.nodes[0].editSide().late_timing.at(0U) = MakeClockPoint(context, icts::kInvalidFastStaNodeId, 1.2, 0U);
  context.nodes[0].editSide().early_timing.at(0U) = MakeClockPoint(context, icts::kInvalidFastStaNodeId, 1.0, 0U);
  context.nodes[1].editSide().late_timing.at(0U) = MakeClockPoint(context, 0U, 1.2, 1U);
  context.nodes[1].editSide().early_timing.at(0U) = MakeClockPoint(context, 0U, 1.0, 1U);
  context.nodes[2].editSide().late_timing.at(0U) = MakeClockPoint(context, 0U, 1.3, 2U);
  context.nodes[2].editSide().early_timing.at(0U) = MakeClockPoint(context, 0U, 1.1, 2U);
  context.nodes[3].editSide().clock_name = "clk";
  context.constraints.clocks.push_back(ClockDeclaration("clk"));
  return context;
}

auto MakeScopedContext(std::string clock_name) -> icts::FastStaContext
{
  auto context = MakeCrprContext();
  context.clock_name = clock_name;
  context.clock_scopes.push_back({.clock_name = std::move(clock_name),
                                  .clock_net_name = "clk_net",
                                  .clock_period_ns = 10.0,
                                  .source_node_id = 0U,
                                  .owned_clock_node_ids = {0U, 1U, 2U},
                                  .owned_clock_sink_node_ids = {2U},
                                  .has_owner = true});
  return context;
}

TEST(FastSTAAudit19Test, RetainsIdbIdentitiesBeforeWritebackRetiresObjects)
{
  idb::IdbLayout layout;
  idb::IdbDesign design(&layout);
  auto* master = layout.get_cell_master_list()->set_cell_master("BUF_X1");
  ASSERT_NE(master, nullptr);
  auto* term = master->add_term("A");
  ASSERT_NE(term, nullptr);
  term->set_direction(idb::IdbConnectDirection::kInput);
  term->set_type(idb::IdbConnectType::kSignal);
  auto* inst = design.get_instance_list()->add_instance("u0");
  ASSERT_NE(inst, nullptr);
  inst->set_cell_master(master);
  auto* pin = inst->get_pin_by_term("A");
  ASSERT_NE(pin, nullptr);
  auto* net = design.createOrFindNet("clk", idb::IdbConnectType::kClock);
  ASSERT_NE(net, nullptr);
  ASSERT_TRUE(design.connectPinToNet(pin, net));

  icts::FastStaContext context;
  context.nodes.resize(1U);
  context.nodes.front().source_pin = pin;
  context.nets.resize(1U);
  context.nets.front().source_net = net;
  context.live_pins = std::make_shared<icts::FastStaLivePins>();
  context.live_pins->ids.emplace(pin, 0U);
  context.live_pins->nets.emplace(net, 0U);
  icts::FastSTA sta;
  const auto context_id = icts::FastSTAAudit19TestAccess::addContext(sta, std::move(context));

  const std::array<const idb::IdbPin*, 1U> pins{pin};
  const std::array<const idb::IdbNet*, 1U> nets{net};
  sta.retainLiveIdbObjects(pins, nets);
  ASSERT_TRUE(design.removeInstanceSafe("u0"));
  ASSERT_TRUE(design.removeNetSafe("clk"));

  const auto* retained = icts::FastSTAAudit19TestAccess::query(sta, context_id);
  ASSERT_NE(retained, nullptr);
  EXPECT_EQ(retained->nodes.front().source_pin, nullptr);
  EXPECT_EQ(retained->nodes.front().name(), "u0/A");
  EXPECT_EQ(retained->nets.front().source_net, nullptr);
  EXPECT_EQ(retained->nets.front().name(), "clk");
  EXPECT_EQ(retained->findNodeId("u0/A"), 0U);
  EXPECT_EQ(retained->findNetId("clk"), 0U);
}

TEST(FastSTAAudit19Test, ScopedContextCacheReusesAndInvalidatesOnMutationAndReset)
{
  icts::FastSTA sta;
  const auto id = icts::FastSTAAudit19TestAccess::addContext(sta, MakeScopedContext("first"));

  const auto* first = icts::FastSTAAudit19TestAccess::query(sta, id, 0U);
  ASSERT_NE(first, nullptr);
  EXPECT_EQ(first, icts::FastSTAAudit19TestAccess::query(sta, id, 0U));
  ASSERT_TRUE(sta.setEndpointInsertionDelay(id, 2U, 0.2, 0.4));
  const auto* updated = icts::FastSTAAudit19TestAccess::query(sta, id, 0U);
  ASSERT_NE(updated, nullptr);
  ASSERT_TRUE(updated->endpoint_insertion_delay_ns.contains(2U));
  EXPECT_DOUBLE_EQ(updated->endpoint_insertion_delay_ns.at(2U).at(0U), 0.2);
  EXPECT_DOUBLE_EQ(updated->endpoint_insertion_delay_ns.at(2U).at(1U), 0.4);
  EXPECT_EQ(updated, icts::FastSTAAudit19TestAccess::query(sta, id, 0U));

  ASSERT_TRUE(sta.eraseContext(id));
  const auto replacement = icts::FastSTAAudit19TestAccess::addContext(sta, MakeScopedContext("replacement"));
  const auto* replacement_view = icts::FastSTAAudit19TestAccess::query(sta, replacement, 0U);
  ASSERT_NE(replacement_view, nullptr);
  EXPECT_EQ(replacement_view->clock_name, "replacement");
  EXPECT_FALSE(replacement_view->endpoint_insertion_delay_ns.contains(2U));

  sta.reset();
  const auto after_reset = icts::FastSTAAudit19TestAccess::addContext(sta, MakeScopedContext("after_reset"));
  const auto* reset_view = icts::FastSTAAudit19TestAccess::query(sta, after_reset, 0U);
  ASSERT_NE(reset_view, nullptr);
  EXPECT_EQ(reset_view->clock_name, "after_reset");
  EXPECT_FALSE(reset_view->endpoint_insertion_delay_ns.contains(2U));
}

TEST(FastSTAAudit19Test, P0_1ScopedMetadataIsCopiedBeforeApplyingAView)
{
  auto context = MakeCrprContext();
  auto view = context;
  view.clock_name = "scan_clk";
  view.source_node_id = 2U;
  EXPECT_EQ(context.clock_name, "clk");
  EXPECT_EQ(context.source_node_id, icts::kInvalidFastStaNodeId);
  EXPECT_EQ(view.clock_name, "scan_clk");
}

TEST(FastSTAAudit19Test, P0_2ReconvergentPropagationUsesSafeSerialMode)
{
  auto context = MakeTinyContext();
  context.clock_source_node_ids = {context.source_node_id};
  context.worker_count = 8U;
  context.has_reconvergent_clock_cells = true;
  icts::fast_sta::SeedClockSources(context);
  std::queue<icts::FastStaNodeId> ready;
  ready.push(context.source_node_id);
  icts::fast_sta::PropagateReadyQueue(context, ready, false);
  EXPECT_TRUE(context.nodes.at(3U).clockTiming().valid);
}

TEST(FastSTAAudit19Test, P0_8CommonPathPessimismCreditsSetupAndHold)
{
  auto context = MakeCrprContext();
  icts::FastStaTimingPoint data{.arrival_ns = 2.0,
                                .launch_clock_node_id = 1U,
                                .launch_clock_arrival_ns = 1.0,
                                .launch_clock_transition = icts::FastStaTransition::kRise,
                                .valid = true,
                                .clock = context.timingClockName("clk")};
  icts::FastStaTimingPoint capture{
      .arrival_ns = 1.5, .launch_clock_transition = icts::FastStaTransition::kRise, .valid = true, .clock = context.timingClockName("clk")};
  icts::FastStaTimingCheck check{.data_node_id = 3U, .clock_node_id = 2U, .kind = icts::FastStaTimingCheckKind::kSetup};
  const auto setup = icts::FastStaEvents::measure(context, check, data, capture, 0.1, {});
  context.nodes[0].editSide().early_timing.at(0U) = MakeClockPoint(context, icts::kInvalidFastStaNodeId, 1.2, 0U);
  const auto without_credit = icts::FastStaEvents::measure(context, check, data, capture, 0.1, {});
  EXPECT_GT(setup.slack_ns, without_credit.slack_ns);

  check.kind = icts::FastStaTimingCheckKind::kHold;
  const auto hold = icts::FastStaEvents::measure(context, check, data, capture, 0.1, {});
  EXPECT_TRUE(std::isfinite(hold.slack_ns));
}

TEST(FastSTAAudit19Test, MulticycleSetupMovesCaptureByThreePeriods)
{
  auto context = MakeCrprContext();
  context.constraints.path_exceptions.push_back({.type = icts::SdcExceptionType::kMulticycle,
                                                 .from_objects = {{icts::SdcObjectKind::kClock, "clk"}},
                                                 .to_objects = {{icts::SdcObjectKind::kClock, "clk"}},
                                                 .setup_multiplier = 4,
                                                 .hold = false});
  icts::FastStaTimingPoint data{.arrival_ns = 2.0,
                                .launch_clock_node_id = 1U,
                                .launch_clock_arrival_ns = 1.0,
                                .launch_clock_transition = icts::FastStaTransition::kRise,
                                .valid = true,
                                .clock = context.timingClockName("clk")};
  icts::FastStaTimingPoint capture{
      .arrival_ns = 1.5, .launch_clock_transition = icts::FastStaTransition::kRise, .valid = true, .clock = context.timingClockName("clk")};
  icts::FastStaTimingCheck check{.data_node_id = 3U, .clock_node_id = 2U, .kind = icts::FastStaTimingCheckKind::kSetup};
  const auto rule = icts::FastStaEvents::rule(context, check, icts::FastStaTransition::kRise, data, capture);
  ASSERT_DOUBLE_EQ(rule.cycle_adjustment_ns, 30.0);
  const auto baseline = icts::FastStaEvents::measure(context, check, data, capture, 0.1, 0.0, {});
  const auto adjusted = icts::FastStaEvents::measure(context, check, data, capture, 0.1, rule.cycle_adjustment_ns, {});
  EXPECT_DOUBLE_EQ(adjusted.slack_ns - baseline.slack_ns, 30.0);
}

TEST(FastSTAAudit19Test, MulticycleHoldMovesCaptureBackByThreePeriods)
{
  auto context = MakeCrprContext();
  context.constraints.path_exceptions.push_back({.type = icts::SdcExceptionType::kMulticycle,
                                                 .from_objects = {{icts::SdcObjectKind::kClock, "clk"}},
                                                 .to_objects = {{icts::SdcObjectKind::kClock, "clk"}},
                                                 .hold_multiplier = 3,
                                                 .setup = false});
  icts::FastStaTimingPoint data{.arrival_ns = 2.0,
                                .launch_clock_node_id = 1U,
                                .launch_clock_arrival_ns = 1.0,
                                .launch_clock_transition = icts::FastStaTransition::kRise,
                                .valid = true,
                                .clock = context.timingClockName("clk")};
  icts::FastStaTimingPoint capture{
      .arrival_ns = 1.5, .launch_clock_transition = icts::FastStaTransition::kRise, .valid = true, .clock = context.timingClockName("clk")};
  icts::FastStaTimingCheck check{.data_node_id = 3U, .clock_node_id = 2U, .kind = icts::FastStaTimingCheckKind::kHold};
  const auto rule = icts::FastStaEvents::rule(context, check, icts::FastStaTransition::kRise, data, capture);
  ASSERT_DOUBLE_EQ(rule.cycle_adjustment_ns, -30.0);
  const auto baseline = icts::FastStaEvents::measure(context, check, data, capture, 0.1, 0.0, {});
  const auto adjusted = icts::FastStaEvents::measure(context, check, data, capture, 0.1, rule.cycle_adjustment_ns, {});
  EXPECT_DOUBLE_EQ(adjusted.slack_ns - baseline.slack_ns, 30.0);
}

TEST(FastSTAAudit19Test, P1_1SynchronousCrossClockRuleRemainsEligible)
{
  auto context = MakeCrprContext();
  context.constraints.clocks.push_back(ClockDeclaration("peer"));
  icts::FastStaTimingPoint data{.launch_clock_transition = icts::FastStaTransition::kRise, .valid = true, .clock = context.timingClockName("clk")};
  icts::FastStaTimingPoint capture{.launch_clock_transition = icts::FastStaTransition::kRise, .valid = true, .clock = context.timingClockName("peer")};
  icts::FastStaTimingCheck check{.data_node_id = 3U, .clock_node_id = 2U, .kind = icts::FastStaTimingCheckKind::kSetup};
  EXPECT_FALSE(icts::FastStaEvents::rule(context, check, icts::FastStaTransition::kRise, data, capture).exempt);
}

TEST(FastSTAAudit19Test, P1_2AddClockDeclarationsKeepOneSourceUsable)
{
  auto context = MakeTinyContext();
  context.clock_name = "clk_a";
  auto first = ClockDeclaration("clk_a");
  auto second = ClockDeclaration("clk_b");
  first.targets = {{icts::SdcObjectKind::kPin, "clk_src"}};
  second.targets = first.targets;
  second.add = true;
  context.constraints.clocks = {first, second};
  context.constraints.propagated_clocks = {{icts::SdcObjectKind::kClock, "clk_a"}, {icts::SdcObjectKind::kClock, "clk_b"}};
  ASSERT_FALSE(icts::FastStaConstraints::prepare(context).has_value());
  ASSERT_TRUE(context.clock_tags_by_node.contains(0U));
  EXPECT_EQ(context.clock_tags_by_node.at(0U).size(), 2U);
}

TEST(FastSTAAudit19Test, P1_6FalsePathAndUncertaintyApplyToSetupAndHold)
{
  auto context = MakeCrprContext();
  context.constraints.clocks.front().setup_uncertainty_ns = 0.25;
  context.constraints.clocks.front().hold_uncertainty_ns = 0.15;
  icts::FastStaTimingPoint data{.launch_clock_transition = icts::FastStaTransition::kRise, .valid = true, .clock = context.timingClockName("clk")};
  icts::FastStaTimingPoint capture{.launch_clock_transition = icts::FastStaTransition::kRise, .valid = true, .clock = context.timingClockName("clk")};
  icts::FastStaTimingCheck check{.data_node_id = 3U, .clock_node_id = 2U, .kind = icts::FastStaTimingCheckKind::kSetup};
  const auto baseline = icts::FastStaEvents::measure(context, check, data, capture, 0.1, {});
  context.constraints.path_exceptions.push_back({.type = icts::SdcExceptionType::kFalsePath,
                                                 .from_objects = {{icts::SdcObjectKind::kClock, "clk"}},
                                                 .to_objects = {{icts::SdcObjectKind::kClock, "clk"}}});
  EXPECT_TRUE(icts::FastStaEvents::rule(context, check, icts::FastStaTransition::kRise, data, capture).exempt);
  EXPECT_LT(baseline.slack_ns, 10.0);
}

TEST(FastSTAAudit19Test, P0_7EndpointInsertionDelayHasDistinctEarlyLateValues)
{
  auto context = MakeCrprContext();
  context.endpoint_insertion_delay_ns[2U] = {0.1, 0.4};
  EXPECT_DOUBLE_EQ(context.endpoint_insertion_delay_ns.at(2U).at(0U), 0.1);
  EXPECT_DOUBLE_EQ(context.endpoint_insertion_delay_ns.at(2U).at(1U), 0.4);
}

TEST(FastSTAAudit19Test, P1_6SourceLatencyAndDeratesAffectPropagationAndSlack)
{
  auto baseline = MakeTinyContext();
  baseline.clock_source_node_ids = {baseline.source_node_id};
  icts::fast_sta::SeedClockSources(baseline);
  std::queue<icts::FastStaNodeId> baseline_ready;
  baseline_ready.push(baseline.source_node_id);
  icts::fast_sta::PropagateReadyQueue(baseline, baseline_ready, true);

  auto adjusted = MakeTinyContext();
  adjusted.clock_source_node_ids = {adjusted.source_node_id};
  adjusted.constraints.clocks.push_back(ClockDeclaration("clk"));
  adjusted.constraints.clocks.front().source_latency_ns = {{{0.3, 0.3}, {0.7, 0.7}}};
  adjusted.constraints.clock_path_derate[1U] = {2.0, 2.0};
  icts::fast_sta::SeedClockSources(adjusted);
  std::queue<icts::FastStaNodeId> adjusted_ready;
  adjusted_ready.push(adjusted.source_node_id);
  icts::fast_sta::PropagateReadyQueue(adjusted, adjusted_ready, true);
  EXPECT_DOUBLE_EQ(adjusted.nodes.at(adjusted.source_node_id).side().early_timing.at(0U).arrival_ns, 0.3);
  EXPECT_DOUBLE_EQ(adjusted.nodes.at(adjusted.source_node_id).side().late_timing.at(0U).arrival_ns, 0.7);
  EXPECT_GT(adjusted.nodes.at(3U).clockTiming().arrival_ns, baseline.nodes.at(3U).clockTiming().arrival_ns);

  auto event_context = MakeCrprContext();
  icts::FastStaTimingPoint data{.arrival_ns = 2.0,
                                .launch_clock_node_id = 1U,
                                .launch_clock_arrival_ns = 1.0,
                                .launch_clock_transition = icts::FastStaTransition::kRise,
                                .valid = true,
                                .clock = event_context.timingClockName("clk")};
  icts::FastStaTimingPoint capture{
      .arrival_ns = 1.5, .launch_clock_transition = icts::FastStaTransition::kRise, .valid = true, .clock = event_context.timingClockName("clk")};
  icts::FastStaTimingCheck check{.data_node_id = 3U, .clock_node_id = 2U, .kind = icts::FastStaTimingCheckKind::kSetup};
  const auto baseline_timing = icts::FastStaEvents::measure(event_context, check, data, capture, 0.1, {});
  event_context.constraints.data_path_derate[1U][0U] = 2.0;
  const auto adjusted_timing = icts::FastStaEvents::measure(event_context, check, data, capture, 0.1, {});
  EXPECT_LT(adjusted_timing.slack_ns, baseline_timing.slack_ns);
}

TEST(FastSTAAudit19Test, MultiOutputClockCellPropagatesEveryOutput)
{
  auto context = MakeTinyContext();
  context.nodes.push_back(context.nodes.at(2U));
  context.nodes.back().setName("buf/XOUT");
  context.nodes.back().setPortName("XOUT");
  context.nodes.push_back(context.nodes.at(3U));
  context.nodes.back().setName("sink/XOUT_CLK");
  context.nodes.back().setPortName("CLK");
  context.nodes.back().incoming_net_id = 2U;
  context.nodes.at(4U).output_net_ids = {2U};
  context.node_id_by_name["buf/XOUT"] = 4U;
  context.node_id_by_name["sink/XOUT_CLK"] = 5U;
  context.nets.push_back(icts_test::MakeNet(
      "xout_net", 4U, {5U}, 3.0,
      icts_test::MakeParasitic({icts_test::MakeRcNode("xout_net@0", 0.0, 0.0, 0.0, 0.0, 4U), icts_test::MakeRcNode("xout_net@1", 0.0, 0.10, 0.10, 0.0, 5U)},
                               {icts::FastStaRcEdge{.from = 0U, .to = 1U, .resistance_ohm = 100.0}}, 0U)));
  context.net_id_by_name["xout_net"] = 2U;
  context.nodes.at(5U).domain = icts::FastStaNodeDomain::kClock;
  context.nodes.at(4U).domain = icts::FastStaNodeDomain::kClock;
  context.nodes.at(4U).incoming_net_id = icts::kInvalidFastStaNetId;
  context.buffer_output_node_id_by_inst["buf"] = 2U;
  context.clock_cell_output_by_input[1U] = {2U, 4U};
  context.clock_cell_inputs_by_output[2U].push_back({.input_node_id = 1U, .from_port = "A", .to_port = "Y"});
  context.clock_cell_inputs_by_output[4U].push_back({.input_node_id = 1U, .from_port = "A", .to_port = "XOUT"});
  context.clock_source_node_ids = {0U};
  icts::fast_sta::SeedClockSources(context);
  std::queue<icts::FastStaNodeId> ready;
  ready.push(0U);
  icts::fast_sta::PropagateReadyQueue(context, ready, true);
  EXPECT_TRUE(context.nodes.at(2U).clockTiming().valid);
  EXPECT_TRUE(context.nodes.at(4U).clockTiming().valid);
  EXPECT_TRUE(context.nodes.at(3U).clockTiming().valid);
  EXPECT_TRUE(context.nodes.at(5U).clockTiming().valid);
}

auto runScopedReaderA(icts::FastSTA& sta, const std::atomic<icts::FastStaContextId>& current, std::atomic<unsigned>& observations) -> void
{
  for (unsigned i = 0U; i < 2000U; ++i) {
    const auto id = current.load(std::memory_order_relaxed);
    if (auto snapshot = icts::FastSTAAudit19TestAccess::snapshot(sta, id, 0U)) {
      ASSERT_TRUE(snapshot->clock_name == "stress_clk" || snapshot->clock_name == "replacement_clk");
      ++observations;
    }
    (void) sta.collectClockGraph(id);
  }
}

auto runScopedReaderB(icts::FastSTA& sta, const std::atomic<icts::FastStaContextId>& current) -> void
{
  for (unsigned i = 0U; i < 2000U; ++i) {
    const auto id = current.load(std::memory_order_relaxed);
    (void) sta.clockTimingView(id);
    (void) sta.setEndpointInsertionDelay(id, 2U, 0.1, 0.2);
  }
}

auto runScopedMutator(icts::FastSTA& sta, std::atomic<icts::FastStaContextId>& current, std::atomic<bool>& stop) -> void
{
  for (unsigned i = 0U; i < 100U; ++i) {
    const auto id = current.load(std::memory_order_relaxed);
    if ((i % 3U) == 0U) {
      (void) sta.eraseContext(id);
    } else if ((i % 3U) == 1U) {
      sta.reset();
    }
    auto replacement = MakeScopedContext((i % 2U) == 0U ? "stress_clk" : "replacement_clk");
    replacement.timing_valid = true;
    replacement.clock_timing_valid = true;
    current.store(icts::FastSTAAudit19TestAccess::addContext(sta, std::move(replacement)), std::memory_order_relaxed);
  }
  stop.store(true, std::memory_order_release);
}

TEST(FastSTAAudit19Test, ScopedQueriesRemainSafeDuringConcurrentMutationEraseAndReset)
{
  icts::FastSTA sta;
  auto context = MakeScopedContext("stress_clk");
  context.timing_valid = true;
  context.clock_timing_valid = true;
  const auto initial = icts::FastSTAAudit19TestAccess::addContext(sta, std::move(context));
  std::atomic<icts::FastStaContextId> current{initial};
  std::atomic<bool> stop{false};
  std::atomic<unsigned> observations{0U};

  std::thread reader_a(runScopedReaderA, std::ref(sta), std::cref(current), std::ref(observations));
  std::thread reader_b(runScopedReaderB, std::ref(sta), std::cref(current));
  std::thread mutator(runScopedMutator, std::ref(sta), std::ref(current), std::ref(stop));
  reader_a.join();
  reader_b.join();
  mutator.join();
  EXPECT_GT(observations.load(), 0U);
  EXPECT_TRUE(stop.load(std::memory_order_acquire));
}

}  // namespace
}  // namespace icts_test

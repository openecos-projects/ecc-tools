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
// SPDX-License-Identifier: MulanPSL-2.0
#include <algorithm>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <unordered_set>
#include <vector>

#include "data_manager/adapter/fast_sta/state/FastSTAClockState.hh"
#include "data_manager/adapter/fast_sta/state/FastSTAClockTiming.hh"
#include "data_manager/adapter/fast_sta/timing/FastSTAClockGateResizePrivate.hh"
#include "data_manager/constraints/TimingConstraints.hh"
#include "data_manager/design/CellPlacement.hh"
#include "data_manager/design/Clock.hh"
#include "data_manager/design/ClockLayout.hh"
#include "data_manager/design/Design.hh"
#include "data_manager/design/Inst.hh"
#include "data_manager/design/Net.hh"
#include "data_manager/design/Pin.hh"
#include "gtest/gtest.h"
#include "module/synthesis/conditioning/ClockGateResize.hh"
#include "module/synthesis/conditioning/ClockGateResizeRestore.hh"

namespace icts {
namespace {

auto MakeReceipt(const std::string& gate) -> ClockGateResizeReceipt
{
  ClockGateResizeReceipt receipt;
  receipt.gate = gate;
  return receipt;
}

}  // namespace

TEST(ClockGateResizeSurgicalTest, RanksByLoadAndSpanBeforeApplyingDeterministicBudget)
{
  std::vector<detail::GatePriority> gates{{"gate_b", 2, 10}, {"gate_a", 2, 10}, {"long", 2, 100}};
  detail::rankAndLimitGates(gates);
  ASSERT_EQ(gates.size(), 3U);
  EXPECT_EQ(gates[0].name, "long");
  EXPECT_EQ(gates[1].name, "gate_a");
  EXPECT_EQ(gates[2].name, "gate_b");

  for (std::size_t i = 3; i < 128; ++i)
    gates.push_back({"high_" + std::to_string(i), i, 1});
  detail::rankAndLimitGates(gates);
  ASSERT_EQ(gates.size(), 128U);
  EXPECT_EQ(gates.back().name, "gate_b");
  EXPECT_FALSE(detail::gateTimeBudgetExpired(128, 127, 1000.0));

  gates.push_back({"highest", 500, 1});
  gates.push_back({"low", 1, 1000});
  auto reversed = gates;
  std::ranges::reverse(reversed);
  detail::rankAndLimitGates(gates);
  detail::rankAndLimitGates(reversed);
  ASSERT_EQ(gates.size(), 128U);
  EXPECT_EQ(gates.front().name, "highest");
  EXPECT_EQ(gates.back().name, "gate_a");
  EXPECT_TRUE(std::ranges::equal(gates, reversed, {}, &detail::GatePriority::name, &detail::GatePriority::name));
  EXPECT_FALSE(detail::gateTimeBudgetExpired(130, 0, 151.0));
  EXPECT_FALSE(detail::gateTimeBudgetExpired(130, 1, 149.9));
  EXPECT_TRUE(detail::gateTimeBudgetExpired(130, 1, 150.0));
}

TEST(ClockGateResizeSurgicalTest, CountsUniqueRestoredGateNamesAcrossDuplicateReceipts)
{
  const std::vector<ClockGateResizeReceipt> receipts{MakeReceipt("gate_a"), MakeReceipt("gate_a"), MakeReceipt("gate_b")};
  const std::unordered_set<std::string> restore_targets{"gate_a", "gate_b"};
  EXPECT_EQ(detail::CountRestoredGateNames(receipts, restore_targets), restore_targets.size());
}

TEST(FastSTAClockGateResizeSurgicalTest, SkipsOnlyUnclockedPrimaryInputsWithoutRealSdcReference)
{
  FastStaContext context;
  FastStaNode launch;
  launch.setName("external_enable");
  launch.top_level = true;
  launch.input = true;
  launch.domain = FastStaNodeDomain::kLogic;
  context.nodes.push_back(launch);

  FastStaTimingPoint point;
  point.valid = true;
  const std::string no_clock;
  point.clock = &no_clock;
  EXPECT_TRUE(skipUnconstrainedPrimaryInput(context, point, &context.nodes.front()));

  context.constraints.input_delay_ports.insert("external_enable");
  context.constraints.clocks.push_back({.clock_name = "virtual_ref", .is_virtual = true});
  context.constraints.io_delays.push_back({.port = {.kind = SdcObjectKind::kPort, .name = "external_enable"}, .clock_name = "virtual_ref", .input = true});
  EXPECT_TRUE(skipUnconstrainedPrimaryInput(context, point, &context.nodes.front()));

  context.constraints.clocks.front().is_virtual = false;
  EXPECT_FALSE(skipUnconstrainedPrimaryInput(context, point, &context.nodes.front()));
  point.clock = nullptr;
  EXPECT_FALSE(skipUnconstrainedPrimaryInput(context, point, &context.nodes.front()));
}

TEST(ClockGateResizeSurgicalTest, OriginalElectricalIllegalityOverridesCapOnlyRestoreDecision)
{
  constexpr double max_cap_pf = 0.07115;
  constexpr double root_load_pf = 0.0482;
  EXPECT_TRUE(detail::shouldRestoreBufferedBaseline(true, true, true, max_cap_pf, root_load_pf));
  EXPECT_FALSE(detail::shouldRestoreBufferedBaseline(true, false, true, max_cap_pf, root_load_pf));
}

TEST(ClockGateResizeSurgicalTest, RestoresOriginalBufferedSubtreeAfterDetachingCurrentTree)
{
  Design design;
  auto* clock = design.makeClock("test_clock", "root");
  auto* gate = design.makeInst("gate");
  gate->set_cell_master("ICG_ORIGINAL");
  gate->set_location({100, 100});
  auto* gate_output = design.commitPin(std::make_unique<Pin>("Y", PinType::kOut, Point<int>{100, 100}, gate));
  gate->add_pin(gate_output);
  auto* root = design.makeNet("root");
  root->set_driver(gate_output);
  gate_output->set_net(root);

  auto* stage = design.makeInst("stage");
  stage->set_type(InstType::kBuffer);
  stage->set_cell_master("BUF_X1");
  stage->set_location({200, 100});
  auto* stage_input = design.commitPin(std::make_unique<Pin>("A", PinType::kIn, Point<int>{200, 100}, stage));
  auto* stage_output = design.commitPin(std::make_unique<Pin>("Y", PinType::kOut, Point<int>{210, 100}, stage));
  stage->add_pin(stage_input);
  stage->add_pin(stage_output);
  root->add_load(stage_input);
  stage_input->set_net(root);

  auto* sink = design.makeInst("sink");
  auto* sink_input = design.commitPin(std::make_unique<Pin>("C", PinType::kIn, Point<int>{300, 100}, sink));
  sink->add_pin(sink_input);
  auto* leaf = design.makeNet("leaf");
  leaf->set_driver(stage_output);
  stage_output->set_net(leaf);
  leaf->add_load(sink_input);
  sink_input->set_net(leaf);
  clock->add_load(sink_input);

  auto* downstream = design.makeInst("downstream");
  downstream->set_type(InstType::kClockGate);
  downstream->set_cell_master("ICG_PREEXISTING");
  auto* downstream_input = design.commitPin(std::make_unique<Pin>("D", PinType::kIn, Point<int>{300, 110}, downstream));
  auto* downstream_output = design.commitPin(std::make_unique<Pin>("Q", PinType::kOut, Point<int>{310, 110}, downstream));
  downstream->add_pin(downstream_input);
  downstream->add_pin(downstream_output);
  leaf->add_load(downstream_input);
  downstream_input->set_net(leaf);
  auto* downstream_net = design.makeNet("downstream_leaf");
  downstream_net->set_driver(downstream_output);
  downstream_output->set_net(downstream_net);
  clock->add_net(downstream_net);
  clock->add_net(root);
  clock->add_net(leaf);
  const auto arc_status = clock->addPropagationArc({.inst = stage, .input_pin = stage_input, .output_pin = stage_output});
  ASSERT_TRUE(arc_status.ok()) << arc_status.message;
  const auto downstream_arc_status = clock->addPropagationArc({.inst = downstream,
                                                               .input_pin = downstream_input,
                                                               .output_pin = downstream_output,
                                                               .kind = ClockPropagationKind::kClockGate,
                                                               .origin = ClockPropagationOrigin::kTracedInput});
  ASSERT_TRUE(downstream_arc_status.ok()) << downstream_arc_status.message;
  const auto original_load_count = clock->get_loads().size();

  ClockGateResizeBaseline::Connection plan{.clock = "test_clock", .source = "root", .net = "root", .roots = {"stage/A"}};
  plan.branches.push_back({.instance = "stage",
                           .master = "BUF_X1",
                           .input = "A",
                           .output = "Y",
                           .net = "leaf",
                           .origin = {100, 0},
                           .input_offset = {0, 0},
                           .output_offset = {10, 0},
                           .orientation = CellOrientation::kN,
                           .inverted = false,
                           .loads = {"sink/C", "downstream/D"}});
  ClockLayout layout;
  layout.ensureClock("test_clock", "root", 0U);
  const auto failure = ClockGateResize::restoreBaseline(design, layout, plan);
  ASSERT_FALSE(failure.has_value()) << failure.value_or("");
  EXPECT_NE(design.findInst("stage"), nullptr);
  EXPECT_NE(design.findNet("leaf"), nullptr);
  EXPECT_EQ(design.findInst("stage")->get_cell_master(), "BUF_X1");
  EXPECT_EQ(clock->get_loads().size(), original_load_count);
  EXPECT_TRUE(clock->containsLoad(sink_input));
  EXPECT_NE(clock->findPropagationArc(downstream), nullptr);
  EXPECT_EQ(downstream_input->get_net(), design.findNet("leaf"));
}

}  // namespace icts

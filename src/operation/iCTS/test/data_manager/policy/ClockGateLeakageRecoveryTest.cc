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
 * @file ClockGateLeakageRecoveryTest.cc @brief Monotonic recovery policy tests. */
#include <array>
#include <vector>

#include "data_manager/adapter/fast_sta/state/FastSTATypes.hh"
#include "data_manager/adapter/fast_sta/timing/FastSTAClockGateResizePrivate.hh"
#include "data_manager/policy/ClockCellPolicy.hh"
#include "gtest/gtest.h"
#include "synthesis/conditioning/ClockGateLeakageRecovery.hh"

namespace {

auto makeLocalRelation(const icts::FastStaContext& context, icts::FastStaNodeId capture, double slack, bool asynchronous) -> icts::FastStaTimingRelationFact
{
  icts::FastStaTimingRelationFact fact;
  fact.clock_gating = true;
  fact.asynchronous = asynchronous;
  fact.capture_clock_node_id = 0U;
  fact.capture_node_id = capture;
  fact.capture_pin_name = context.nodes.at(capture).name();
  fact.check = icts::FastStaTimingCheckKind::kSetup;
  fact.slack_ns = slack;
  return fact;
}

TEST(ClockGateLeakageRecoveryTest, DontTouchAndSizeOnlyAuthorityAreExplicit)
{
  EXPECT_FALSE(icts::ClockCellPolicy::mayEdit(icts::ClockInstanceAuthority::kDontTouch, false));
  EXPECT_TRUE(icts::ClockCellPolicy::mayEdit(icts::ClockInstanceAuthority::kSizeOnly, false));
  EXPECT_FALSE(icts::ClockCellPolicy::mayEdit(icts::ClockInstanceAuthority::kSizeOnly, true));
}

TEST(ClockGateLeakageRecoveryTest, RecoveryCandidateMustLowerLeakage)
{
  icts::ClockCellCandidate current{
      .name = "current",
      .family_key = "gate_family",
      .role = icts::ClockCellRole::kClockGate,
      .metrics
      = {.drive_limit = 1.0, .delay_ns = {1.0, 1.0}, .slew_ns = {1.0, 1.0}, .input_pin_cap_pf = 1.0, .area_um2 = 1.0, .leakage = 3.0, .characterized = true}};
  auto lower = current;
  lower.name = "lower_leakage";
  lower.metrics.leakage = 2.0;
  auto higher = current;
  higher.name = "higher_leakage";
  higher.metrics.leakage = 4.0;
  const auto result = icts::ClockCellPolicy::build({current, lower, higher}, {});
  const auto candidates = icts::ClockCellPolicy::lowerLeakageCandidates(current, result);
  ASSERT_EQ(candidates.size(), 1U);
  EXPECT_EQ(candidates.front().name, "lower_leakage");
}

TEST(ClockGateLeakageRecoveryTest, PositiveMarginsAndCertificationAreRequired)
{
  icts::ClockCellCandidate current{
      .name = "current",
      .family_key = "gate_family",
      .role = icts::ClockCellRole::kClockGate,
      .metrics
      = {.drive_limit = 1.0, .delay_ns = {1.0, 1.0}, .slew_ns = {1.0, 1.0}, .input_pin_cap_pf = 1.0, .area_um2 = 1.0, .leakage = 3.0, .characterized = true}};
  auto lower = current;
  lower.name = "lower";
  lower.metrics.leakage = 1.0;
  const std::array candidates{lower};
  const icts::LeakageRecoveryMargins margins{.setup_slack_ns = 1.0, .hold_slack_ns = 1.0, .pulse_margin_ns = 1.0, .slew_margin_ns = 1.0, .cap_margin_pf = 1.0};
  bool certified = false;
  const auto result = icts::RecoverClockGateLeakage(current, candidates, margins, [&](const auto& name) -> bool {
    certified = name == "lower";
    return certified;
  });
  EXPECT_TRUE(result.accepted);
  EXPECT_TRUE(certified);
}

TEST(ClockGateLeakageRecoveryTest, ProductionClosureOutlivesRequestCollectionAndPreservesLocks)
{
  const auto requests = icts::optimization::makeClockGateLeakageRecoveryTestRequests();
  ASSERT_EQ(requests.size(), 6U);
  EXPECT_TRUE(requests.front().certify("test_gate_low_leakage"));
  EXPECT_TRUE(requests[1].size_only);
  EXPECT_TRUE(requests[2].dont_touch);
  EXPECT_TRUE(requests[3].placement_locked);
  EXPECT_TRUE(requests[4].placement_locked);
  EXPECT_TRUE(requests[5].placement_locked);
  const auto result = icts::RunClockGateLeakageRecovery(requests);
  EXPECT_EQ(result.total_gates, 6U);
  EXPECT_EQ(result.skipped_dont_touch, 1U);
  EXPECT_EQ(result.attempted, 2U);
  EXPECT_EQ(result.accepted, 2U);
  EXPECT_EQ(result.leakage_before, 18.0);
  EXPECT_EQ(result.leakage_after, 14.0);
  EXPECT_EQ(result.rejected_by_reason.at("placement_locked"), 3U);
}

TEST(ClockGateLeakageRecoveryTest, MeasurementUnavailableIsDistinctFromNegativeLocalMargin)
{
  icts::ClockCellCandidate current{
      .name = "gate_svt",
      .family_key = "gate_family",
      .role = icts::ClockCellRole::kClockGate,
      .metrics
      = {.drive_limit = 1.0, .delay_ns = {1.0, 1.0}, .slew_ns = {1.0, 1.0}, .input_pin_cap_pf = 1.0, .area_um2 = 2.0, .leakage = 3.0, .characterized = true}};
  auto lower = current;
  lower.name = "gate_lvt";
  lower.metrics.leakage = 1.0;
  auto unavailable
      = icts::LeakageRecoveryMargins{.setup_slack_ns = 1.0, .hold_slack_ns = 1.0, .pulse_margin_ns = 1.0, .slew_margin_ns = 1.0, .cap_margin_pf = 1.0};
  unavailable.setup_available = false;
  const std::array missing = {icts::ClockGateLeakageRecoveryRequest{
      .instance_name = "missing", .current = current, .candidates = {lower}, .margins = unavailable, .certify = [](const auto&) -> bool { return true; }}};
  const auto missing_result = icts::RunClockGateLeakageRecovery(missing);
  EXPECT_EQ(missing_result.rejected_by_reason.at("measurement_unavailable"), 1U);
  auto negative
      = icts::LeakageRecoveryMargins{.setup_slack_ns = -0.1, .hold_slack_ns = 1.0, .pulse_margin_ns = 1.0, .slew_margin_ns = 1.0, .cap_margin_pf = 1.0};
  const std::array rejected = {icts::ClockGateLeakageRecoveryRequest{
      .instance_name = "negative", .current = current, .candidates = {lower}, .margins = negative, .certify = [](const auto&) -> bool { return true; }}};
  const auto rejected_result = icts::RunClockGateLeakageRecovery(rejected);
  EXPECT_EQ(rejected_result.rejected_by_reason.at("margins_not_strictly_positive"), 1U);
}

TEST(ClockGateLeakageRecoveryTest, NonPositivePulseMarginRejectsAsMeasured)
{
  const icts::ClockCellCandidate current{
      .name = "gate_svt", .family_key = "gate_family", .role = icts::ClockCellRole::kClockGate, .metrics = {.leakage = 3.0, .characterized = true}};
  auto lower = current;
  lower.name = "gate_hvt";
  lower.metrics.leakage = 1.0;
  const auto margins
      = icts::LeakageRecoveryMargins{.setup_slack_ns = 1.0, .hold_slack_ns = 1.0, .pulse_margin_ns = 0.0, .slew_margin_ns = 1.0, .cap_margin_pf = 1.0};
  const std::array request = {icts::ClockGateLeakageRecoveryRequest{
      .instance_name = "pulse_bad", .current = current, .candidates = {lower}, .margins = margins, .certify = [](const auto&) -> bool { return true; }}};
  const auto result = icts::RunClockGateLeakageRecovery(request);
  EXPECT_EQ(result.rejected_by_reason.at("margins_not_strictly_positive"), 1U);
}

TEST(ClockGateLeakageRecoveryTest, LocalMarginNegativeSlackRemainsObservedAndFailsStrictPositivity)
{
  icts::FastStaClockGateLocalMargins local;
  local.setup_available = true;
  local.hold_available = true;
  local.pulse_available = true;
  local.slew_available = true;
  local.cap_available = true;
  local.setup_slack_ns = 1.0;
  local.hold_slack_ns = -0.1;
  local.pulse_margin_ns = 1.0;
  local.slew_margin_ns = 1.0;
  local.cap_margin_pf = 1.0;
  EXPECT_TRUE(local.hold_available);
  EXPECT_LE(local.hold_slack_ns, 0.0);
  const icts::LeakageRecoveryMargins margins{.setup_slack_ns = local.setup_slack_ns,
                                             .hold_slack_ns = local.hold_slack_ns,
                                             .pulse_margin_ns = local.pulse_margin_ns,
                                             .slew_margin_ns = local.slew_margin_ns,
                                             .cap_margin_pf = local.cap_margin_pf};
  EXPECT_FALSE(margins.positive());
}

TEST(ClockGateLeakageRecoveryTest, LocalMeasurementFiltersUnrelatedAndAsyncRelations)
{
  icts::FastStaContext context;
  context.nodes.resize(4U);
  context.nodes[0].setName("gate/CK");
  context.nodes[0].setInstName("gate");
  context.nodes[1].setName("gate/E");
  context.nodes[1].setInstName("gate");
  context.nodes[2].setName("gate/Y");
  context.nodes[2].setInstName("gate");
  context.nodes[3].setName("other/E");
  context.nodes[3].setInstName("other");
  const icts::FastStaGateResizeTarget target{.clock_pin = "gate/CK", .output_pin = "gate/Y", .control_pins = {"gate/E"}, .changed_instances = {"gate"}};
  std::vector facts{makeLocalRelation(context, 1U, 0.7, false), makeLocalRelation(context, 1U, -8.0, true), makeLocalRelation(context, 3U, -9.0, false)};
  icts::FastStaClockGateLocalMargins local;
  icts::detail::collectLocalGatingMargins(context, target, facts, 0U, 2U, std::array<icts::FastStaNodeId, 1U>{1U}, local);
  EXPECT_TRUE(local.setup_available);
  EXPECT_DOUBLE_EQ(local.setup_slack_ns, 0.7);
  local = {};
  const std::array wrong_control{makeLocalRelation(context, 3U, -9.0, false)};
  icts::detail::collectLocalGatingMargins(context, target, wrong_control, 0U, 2U, std::array<icts::FastStaNodeId, 1U>{3U}, local);
  EXPECT_FALSE(local.setup_available);

  facts.front().check = icts::FastStaTimingCheckKind::kHold;
  facts.front().slack_ns = -0.25;
  local = {};
  icts::detail::collectLocalGatingMargins(context, target, facts, 0U, 2U, std::array<icts::FastStaNodeId, 1U>{1U}, local);
  EXPECT_TRUE(local.hold_available);
  EXPECT_DOUBLE_EQ(local.hold_slack_ns, -0.25);
  const icts::LeakageRecoveryMargins margins{
      .setup_slack_ns = 1.0, .hold_slack_ns = local.hold_slack_ns, .pulse_margin_ns = 1.0, .slew_margin_ns = 1.0, .cap_margin_pf = 1.0};
  EXPECT_FALSE(margins.positive());
  icts::ClockCellCandidate current{
      .name = "gate_svt", .family_key = "gate_family", .role = icts::ClockCellRole::kClockGate, .metrics = {.leakage = 3.0, .characterized = true}};
  auto lower = current;
  lower.name = "gate_hvt";
  lower.metrics.leakage = 1.0;
  const std::array request = {icts::ClockGateLeakageRecoveryRequest{
      .instance_name = "negative_local", .current = current, .candidates = {lower}, .margins = margins, .certify = [](const auto&) -> bool { return true; }}};
  const auto recovery = icts::RunClockGateLeakageRecovery(request);
  EXPECT_EQ(recovery.rejected_by_reason.at("margins_not_strictly_positive"), 1U);
}

}  // namespace

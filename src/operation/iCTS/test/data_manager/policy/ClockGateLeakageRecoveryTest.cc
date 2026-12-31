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

#include "data_manager/policy/ClockCellPolicy.hh"
#include "gtest/gtest.h"
#include "synthesis/conditioning/ClockGateLeakageRecovery.hh"

namespace {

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
  const icts::LeakageRecoveryMargins margins{.setup_slack_ns = 1.0, .hold_slack_ns = 1.0, .slew_margin_ns = 1.0, .cap_margin_pf = 1.0};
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

}  // namespace

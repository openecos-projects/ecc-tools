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
 * @file ClockCellPolicyTest.cc @brief Cell policy contract tests. */
#include <algorithm>
#include <ranges>

#include "data_manager/policy/ClockCellPolicy.hh"
#include "gtest/gtest.h"

namespace {

using icts::ClockCellCandidate;
using icts::ClockCellMetrics;
using icts::ClockCellPolicy;
using icts::ClockCellPolicyConfig;
using icts::ClockCellRole;
using icts::ClockInstanceAuthority;

auto cell(const char* name, double delay, double leakage) -> ClockCellCandidate
{
  return ClockCellCandidate{.name = name,
                            .family_key = "icg_and_active_high",
                            .source_class = "fixture",
                            .threshold_voltage_group = "",
                            .role = ClockCellRole::kClockGate,
                            .metrics = ClockCellMetrics{.drive_limit = 1.0,
                                                        .delay_ns = {delay, delay},
                                                        .slew_ns = {delay, delay},
                                                        .input_pin_cap_pf = 1.0,
                                                        .area_um2 = 1.0,
                                                        .leakage = leakage,
                                                        .characterized = true}};
}

TEST(ClockCellPolicyTest, SeparatesTimingAndRecoveryFrontiers)
{
  const auto fast_leaky = cell("fast_leaky", 1.0, 10.0);
  const auto slow_quiet = cell("slow_quiet", 2.0, 1.0);
  const auto weak_slow = cell("weak_slow", 3.0, 20.0);
  const auto result = ClockCellPolicy::build({fast_leaky, slow_quiet, weak_slow}, {});

  EXPECT_EQ(result.timing_active_pool.size(), 1U);
  EXPECT_EQ(result.leakage_recovery_pool.size(), 2U);
  EXPECT_TRUE(std::ranges::any_of(result.timing_active_pool, [](const auto& item) -> bool { return item.name == "fast_leaky"; }));
  EXPECT_FALSE(std::ranges::any_of(result.timing_active_pool, [](const auto& item) -> bool { return item.name == "weak_slow"; }));
}

TEST(ClockCellPolicyTest, AppliesDontUseAndRoleAllowList)
{
  auto blocked = cell("blocked", 1.0, 1.0);
  blocked.dont_use = true;
  const auto allowed = cell("allowed", 1.0, 1.0);
  ClockCellPolicyConfig config;
  config.clock_gate_types.insert("allowed");
  const auto result = ClockCellPolicy::build({blocked, allowed, cell("unlisted", 1.0, 1.0)}, config);
  EXPECT_EQ(result.timing_active_pool.size(), 1U);
  EXPECT_EQ(result.timing_active_pool.front().name, "allowed");
}

TEST(ClockCellPolicyTest, BlankAndDeclaredVTStayInOneStructuralFamily)
{
  auto blank = cell("blank_vt", 1.0, 2.0);
  auto declared = cell("declared_vt", 1.1, 1.0);
  declared.threshold_voltage_group = "declared_class";
  EXPECT_TRUE(ClockCellPolicy::structurallyEquivalent(blank, declared));
  const auto result = ClockCellPolicy::build({blank, declared}, {});
  EXPECT_EQ(result.timing_active_pool.size(), 1U);
  EXPECT_EQ(result.timing_active_pool.front().name, "blank_vt");
  EXPECT_EQ(result.leakage_recovery_pool.size(), 2U);
}

TEST(ClockCellPolicyTest, AuthorityPreservesSizeOnlyTopologyRule)
{
  EXPECT_FALSE(ClockCellPolicy::mayEdit(ClockInstanceAuthority::kDontTouch, false));
  EXPECT_TRUE(ClockCellPolicy::mayEdit(ClockInstanceAuthority::kSizeOnly, false));
  EXPECT_FALSE(ClockCellPolicy::mayEdit(ClockInstanceAuthority::kSizeOnly, true));
  EXPECT_TRUE(ClockCellPolicy::mayEdit(ClockInstanceAuthority::kMutable, true));
}

}  // namespace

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
 * @file ClockCellPolicyBlankVTTest.cc @brief Blank VT metadata policy tests. */
#include "data_manager/policy/ClockCellPolicy.hh"
#include "gtest/gtest.h"

namespace {

TEST(ClockCellPolicyBlankVTTest, BlankGroupsRemainCrossVTEquivalent)
{
  icts::ClockCellCandidate blank{
      .name = "blank",
      .family_key = "buffer_family",
      .source_class = "library_a",
      .role = icts::ClockCellRole::kBuffer,
      .metrics
      = {.drive_limit = 2.0, .delay_ns = {1.0, 1.0}, .slew_ns = {1.0, 1.0}, .input_pin_cap_pf = 1.0, .area_um2 = 1.0, .leakage = 2.0, .characterized = true}};
  icts::ClockCellCandidate explicit_vt = blank;
  explicit_vt.name = "explicit";
  explicit_vt.source_class = "library_b";
  explicit_vt.threshold_voltage_group = "declared_vt";
  EXPECT_TRUE(icts::ClockCellPolicy::structurallyEquivalent(blank, explicit_vt));
}

TEST(ClockCellPolicyBlankVTTest, BlankMetadataDoesNotCreateARecoveryDirection)
{
  icts::ClockCellCandidate current{
      .name = "current",
      .family_key = "gate_family",
      .role = icts::ClockCellRole::kClockGate,
      .metrics
      = {.drive_limit = 1.0, .delay_ns = {1.0, 1.0}, .slew_ns = {1.0, 1.0}, .input_pin_cap_pf = 1.0, .area_um2 = 1.0, .leakage = 2.0, .characterized = true}};
  icts::ClockCellCandidate candidate = current;
  candidate.name = "candidate";
  candidate.metrics.leakage = 1.0;
  const auto result = icts::ClockCellPolicy::build({current, candidate}, {});
  EXPECT_EQ(icts::ClockCellPolicy::lowerLeakageCandidates(current, result).size(), 1U);
}

}  // namespace

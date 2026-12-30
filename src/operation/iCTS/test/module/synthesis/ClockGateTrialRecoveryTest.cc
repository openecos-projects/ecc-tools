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
#include <string>
#include <unordered_set>

#include "design/Design.hh"
#include "gtest/gtest.h"
#include "synthesis/optimization/ClockOptimizer.hh"

namespace icts::optimization {
namespace {

auto MakeReceipt(const std::string& gate) -> ClockGateResizeReceipt
{
  ClockGateResizeReceipt receipt;
  receipt.gate = gate;
  return receipt;
}

}  // namespace

TEST(ClockGateTrialRecoveryTest, CollectsRemainingGateResizeSourcesByUniqueGate)
{
  PreexistingClockEdits edits;
  edits.gate_resizes = {MakeReceipt("gate_a"), MakeReceipt("gate_a"), MakeReceipt("gate_b")};
  const auto remaining = CollectRemainingGateResizeSources(edits);
  EXPECT_EQ(remaining, (std::unordered_set<std::string>{"gate_a", "gate_b"}));
}

}  // namespace icts::optimization

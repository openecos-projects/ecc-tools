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
 * @file InstantiationTest.cc
 * @brief Unit tests for the CTS instantiation module entry.
 */

#include <gtest/gtest.h>

#include "data_manager/DataManager.hh"
#include "design/Design.hh"
#include "module/instantiation/Instantiation.hh"

namespace icts_test {
namespace {

class InstantiationTestInterface : public ::testing::Test
{
 protected:
  void SetUp() override { CTSDM.reset(); }
  void TearDown() override { CTSDM.reset(); }
};

TEST_F(InstantiationTestInterface, RunFailsWithDesignNotReadyOnEmptyDataManager)
{
  ASSERT_EQ(CTSDM.getState(), icts::CTSRunState::kEmpty);

  const auto summary = icts::Instantiation::run();

  EXPECT_FALSE(summary.design_ready);
  EXPECT_FALSE(summary.success);
  EXPECT_EQ(summary.clock_count, 0U);
  EXPECT_EQ(summary.inserted_inst_count, 0U);
  EXPECT_EQ(summary.inserted_net_count, 0U);
  EXPECT_EQ(summary.failure_reason, "design_not_ready");
  EXPECT_EQ(CTSDM.getState(), icts::CTSRunState::kEmpty);
}

TEST_F(InstantiationTestInterface, RunReportsClockCountWhenDesignWrapperIsNotReady)
{
  ASSERT_NE(CTSDM.getDesign().makeClock("clk_a", "clk_a_net"), nullptr);

  const auto summary = icts::Instantiation::run();

  EXPECT_FALSE(summary.design_ready);
  EXPECT_FALSE(summary.success);
  EXPECT_EQ(summary.clock_count, 1U);
  EXPECT_EQ(summary.failure_reason, "design_not_ready");
  EXPECT_EQ(CTSDM.getState(), icts::CTSRunState::kEmpty);
}

}  // namespace
}  // namespace icts_test

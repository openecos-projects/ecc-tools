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
 * @file EvaluationTest.cc
 * @brief Unit tests for the CTS evaluation facade.
 */

#include <gtest/gtest.h>

#include "data_manager/DataManager.hh"
#include "module/evaluation/Evaluation.hh"
#include "summary/StageSummary.hh"

namespace icts_test {
namespace {

class EvaluationTestInterface : public ::testing::Test
{
 protected:
  void SetUp() override { CTSDM.reset(); }
  void TearDown() override { CTSDM.reset(); }
};

TEST_F(EvaluationTestInterface, IsEvaluationReadyRequiresBothSummaryFlagAndValidStatistics)
{
  icts::EvaluationState state;
  EXPECT_FALSE(icts::Evaluation::isEvaluationReady(state));

  state.summary.has_evaluation_result = true;
  EXPECT_FALSE(icts::Evaluation::isEvaluationReady(state));

  state.summary.has_evaluation_result = false;
  state.statistics.valid = true;
  EXPECT_FALSE(icts::Evaluation::isEvaluationReady(state));

  state.summary.has_evaluation_result = true;
  state.statistics.valid = true;
  EXPECT_TRUE(icts::Evaluation::isEvaluationReady(state));
}

TEST_F(EvaluationTestInterface, RunFailsGracefullyOnEmptyDataManagerWithoutCommitting)
{
  ASSERT_EQ(CTSDM.getState(), icts::CTSRunState::kEmpty);

  const auto build = icts::Evaluation::run();

  EXPECT_FALSE(build.summary.evaluation_ready);
  EXPECT_EQ(build.summary.status, "failed");
  EXPECT_FALSE(icts::Evaluation::isEvaluationReady(build.output.state));
  EXPECT_EQ(CTSDM.getState(), icts::CTSRunState::kEmpty);
  EXPECT_FALSE(CTSDM.hasCommittedEvaluation());
}

}  // namespace
}  // namespace icts_test

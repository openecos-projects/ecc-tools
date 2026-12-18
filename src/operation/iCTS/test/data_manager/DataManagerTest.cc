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
 * @file DataManagerTest.cc
 * @author Dawn Li (dawnli619215645@gmail.com)
 * @date 2026-07-30
 * @brief Tests for process-wide CTS state ownership and reset behavior.
 */

#include <chrono>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include "CTSAPI.hh"
#include "ClockLayout.hh"
#include "Design.hh"
#include "QOR.hh"
#include "data_manager/DataManager.hh"
#include "design/ClockLeafTiming.hh"
#include "gtest/gtest.h"
#include "module/synthesis/Synthesis.hh"
#include "stage/StageSummary.hh"

namespace icts_test {
namespace {

auto MakeUniqueOutputDir() -> std::filesystem::path
{
  const auto suffix = std::chrono::steady_clock::now().time_since_epoch().count();
  return std::filesystem::temp_directory_path() / ("icts_data_manager_" + std::to_string(suffix));
}

TEST(CTSAPILifecycleTest, OutputClockGraphRequiresInitialization)
{
  ASSERT_TRUE(icts::CTSAPI::destroyCTS().ok());
  const auto exported = icts::CTSAPI::outputClockGraph();
  EXPECT_FALSE(exported.ok());
  EXPECT_EQ(exported.status.code, icts::CTSStatusCode::kNotInitialized);
  EXPECT_FALSE(exported.status.message.empty());
  EXPECT_TRUE(exported.graph.clocks.empty());
}

TEST(CTSAPILifecycleTest, FailedInitializationLeavesNoActiveDesignOrStaleExports)
{
  const auto output_dir = MakeUniqueOutputDir();
  ASSERT_TRUE(std::filesystem::create_directories(output_dir));
  const auto config = output_dir / "cts.json";
  std::ofstream(config) << R"({"obsolete_key":true})";
  const auto status = icts::CTSAPI::init(config.string(), output_dir.string());
  ASSERT_FALSE(status.diagnostics.empty());
  EXPECT_NE(status.diagnostics.front().find("obsolete_key"), std::string::npos);
  EXPECT_EQ(status.code, icts::CTSStatusCode::kConfigError);
  EXPECT_FALSE(icts::DataManager::hasInst());
  const auto snapshot = icts::CTSAPI::lastStatusSnapshot();
  EXPECT_EQ(snapshot.status.message, status.message);
  EXPECT_EQ(snapshot.init_diagnostics, status.diagnostics);
  EXPECT_EQ(icts::CTSAPI::runCTS().code, icts::CTSStatusCode::kNotInitialized);
  EXPECT_EQ(icts::CTSAPI::initDiagnostics(), status.diagnostics);
  EXPECT_TRUE(icts::CTSAPI::outputClockTimingResult().clocks.empty());
  EXPECT_EQ(icts::CTSAPI::outputSummaryResult().summary.buffer_num, 0);
  EXPECT_TRUE(icts::CTSAPI::destroyCTS().ok());
  EXPECT_TRUE(icts::CTSAPI::initDiagnostics().empty());
  std::filesystem::remove_all(output_dir);
}

TEST(DataManagerTest, LeafSkewKeepsGateObservationsSeparate)
{
  const std::vector<icts::FastStaClockSinkArrival> arrivals{{.sink_name = "gate/CK", .arrival_ns = 0.1, .is_leaf = false},
                                                            {.sink_name = "direct/CK", .arrival_ns = 0.55},
                                                            {.sink_name = "gated/CK", .arrival_ns = 0.6}};
  const auto leaves = icts::measureLeafTiming(arrivals, {"gate/CK"});
  EXPECT_EQ(leaves.count, 2U);
  EXPECT_EQ(leaves.gate_count, 1U);
  EXPECT_NEAR(leaves.skew(), 0.05, 1e-12);
  // A mux/pad boundary is also a non-leaf, even though it is not an ICG.
  EXPECT_NEAR(icts::measureLeafTiming(arrivals, {}).skew(), 0.05, 1e-12);
  EXPECT_EQ(icts::measureLeafTiming(std::vector<icts::FastStaClockSinkArrival>{arrivals.front()}, {}).count, 0U);
}

TEST(DataManagerTest, MixedBranchPreviewRejectsCoverageLossAndNewEndpointViolations)
{
  using Preview = icts::DataManager::ClockPreview;
  Preview base;
  base.timing.setup_relation_count = 1;
  base.timing.hold_relation_count = 1;
  base.gating_checks = 1;
  const Preview::Endpoint gate{"gate/E", icts::FastStaTimingCheckKind::kHold, icts::FastStaTransition::kRise, true};
  base.slack[gate] = 0.0;
  auto trial = base;
  EXPECT_TRUE(trial.preservesTiming(base));
  trial.slack[gate] = -0.001;
  EXPECT_FALSE(trial.preservesTiming(base));
  trial = base;
  trial.gating_checks = 0;
  EXPECT_FALSE(trial.preservesTiming(base));
  trial = base;
  trial.timing.slew_violation_count = 1;
  EXPECT_FALSE(trial.preservesTiming(base));
  trial = base;
  trial.timing.hold_relation_count = 0;
  EXPECT_FALSE(trial.preservesTiming(base));
  trial = base;
  trial.slack.clear();
  EXPECT_FALSE(trial.preservesTiming(base));
}

TEST(DataManagerTest, OwnsOneProcessWideCTSState)
{
  auto* design_inst = CTSDM.getDesign().makeInst("session_one_buffer");
  ASSERT_NE(design_inst, nullptr);
  EXPECT_EQ(CTSDM.getDesign().findInst("session_one_buffer"), design_inst);

  icts::DataManager::destroyInst();
  icts::DataManager::initInst();

  EXPECT_EQ(CTSDM.getState(), icts::CTSRunState::kEmpty);
  EXPECT_EQ(CTSDM.getDesign().findInst("session_one_buffer"), nullptr);
  EXPECT_TRUE(CTSDM.getDesign().get_insts().empty());
}

TEST(DataManagerTest, ResetClearsAllStageOwnedState)
{
  ASSERT_NE(CTSDM.getDesign().makeInst("temporary_buffer"), nullptr);

  CTSDM.reset();

  EXPECT_EQ(CTSDM.getState(), icts::CTSRunState::kEmpty);
  EXPECT_TRUE(CTSDM.getDesign().get_insts().empty());
  EXPECT_FALSE(CTSDM.getEvaluationState().summary.has_evaluation_result);
  EXPECT_FALSE(CTSDM.getClockLayout().isInstantiationDone());
}

TEST(DataManagerTest, ReadyShapedEvaluationIsNotCommittedWithoutCommittedRunState)
{
  icts::EvaluationState ready_shaped_state;
  ready_shaped_state.summary.has_evaluation_result = true;
  ready_shaped_state.statistics.valid = true;

  const auto status = CTSDM.commitEvaluation(std::move(ready_shaped_state));

  EXPECT_EQ(status.code, icts::DataManagerStatusCode::kInvalidState);
  EXPECT_FALSE(CTSDM.hasCommittedEvaluation());
  EXPECT_EQ(CTSDM.getCommittedEvaluationState(), nullptr);
}

TEST(DataManagerTest, RejectsOutOfOrderStageCommitWithoutMutatingDesign)
{
  ASSERT_NE(CTSDM.getDesign().makeInst("committed_buffer"), nullptr);
  auto candidate = CTSDM.cloneDesign();
  ASSERT_NE(candidate, nullptr);
  ASSERT_NE(candidate->makeInst("candidate_buffer"), nullptr);

  icts::SynthesisTraceSummary candidate_summary;
  candidate_summary.success = true;
  candidate_summary.outcome = icts::SynthesisOutcome::kFinished;
  icts::DataManagerStatus status;
  const auto returned_summary = icts::CommitSynthesisCandidate(CTSDM, std::move(candidate), icts::ClockLayout{}, std::move(candidate_summary), status);

  EXPECT_EQ(status.code, icts::DataManagerStatusCode::kInvalidState);
  EXPECT_FALSE(returned_summary.success);
  EXPECT_EQ(returned_summary.outcome, icts::SynthesisOutcome::kFailed);
  EXPECT_EQ(returned_summary.commit_status, "rejected");
  EXPECT_EQ(returned_summary.failure_reason, status.message);
  EXPECT_EQ(CTSDM.getState(), icts::CTSRunState::kEmpty);
  EXPECT_NE(CTSDM.getDesign().findInst("committed_buffer"), nullptr);
  EXPECT_EQ(CTSDM.getDesign().findInst("candidate_buffer"), nullptr);
  EXPECT_EQ(CTSDM.getSynthesisSummary().commit_status, "not_attempted");
}

TEST(DataManagerTest, DerivesSingleLogPathFromWorkDirectory)
{
  const auto output_dir = MakeUniqueOutputDir();
  const auto missing_config = output_dir / "missing_config.json";

  const auto status = CTSDM.input(icts::DataManagerInput{.config_file = missing_config.string(), .work_dir = output_dir.string()});

  EXPECT_EQ(status.code, icts::DataManagerStatusCode::kConfigError);
  EXPECT_EQ(CTSDM.getState(), icts::CTSRunState::kFailed);
  EXPECT_EQ(CTSDM.getLogPath(), (output_dir / "cts.log").string());
  EXPECT_TRUE(std::filesystem::exists(output_dir / "cts.log"));
  std::size_t regular_file_count = 0U;
  for (const auto& entry : std::filesystem::directory_iterator(output_dir)) {
    regular_file_count += entry.is_regular_file() ? 1U : 0U;
  }
  EXPECT_EQ(regular_file_count, 1U);

  std::error_code error_code;
  std::filesystem::remove_all(output_dir, error_code);
}

}  // namespace
}  // namespace icts_test

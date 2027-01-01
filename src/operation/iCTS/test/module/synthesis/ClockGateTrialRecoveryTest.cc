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
#include <array>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

#include "UnifiedOptTestFixtures.hh"
#include "design/Design.hh"
#include "gtest/gtest.h"
#include "synthesis/optimization/ClockOptSession.hh"

namespace icts {

struct DesignClockGraphTestAccess
{
  static void recordResize(Design& design, ClockGateResizeReceipt receipt) { design._preexisting_clock_edits.gate_resizes.push_back(std::move(receipt)); }
};

}  // namespace icts

namespace icts::optimization {
namespace {

auto MakeReceipt(const std::string& gate) -> ClockGateResizeReceipt
{
  ClockGateResizeReceipt receipt;
  receipt.gate = gate;
  return receipt;
}

using unified_opt_test_fixtures::OptimizationCheckpointTest;

void VerifySharedClockBufferUpgrade(Design& design, ClockLayout& layout)
{
  auto& wrapper = CTSDM.getWrapper();
  auto* inverter = wrapper.findLibertyCell("CAPTIGHTBUF");
  ASSERT_TRUE(inverter && inverter->isInverter());
  ASSERT_GT(wrapper.queryCellOutPinCapTableAxisMax("CAPTIGHTBUF"), wrapper.queryCellOutPinCapTableAxisMax("GOODBUF"));
  ASSERT_GT(wrapper.queryCellAreaUm2("CAPTIGHTBUF"), wrapper.queryCellAreaUm2("GOODBUF"));

  // A setup loss at sink shares the buffer with the resized neighbor heavy.
  auto receipt = MakeReceipt("heavy");
  receipt.resized_instances = {"heavy"};
  DesignClockGraphTestAccess::recordResize(design, std::move(receipt));
  FastStaGateBatch batch;
  batch.phase = FastStaGateBatch::Phase::kTrial;
  batch.failed_clock_pins = {"sink/CLK"};
  std::get<3>(batch.rejected) = FastStaTimingCheckKind::kSetup;
  ClockPlacementCache cache;
  const std::array<std::string, 2> candidates{"CAPTIGHTBUF", "CAPLOOSEBUF"};
  unsigned captures = 0;
  ASSERT_TRUE(RunClockGateTrial(design, layout, CTSDM.getDesign(), wrapper, &cache, nullptr, candidates, batch, [&] { return ++captures == 2; }));
  EXPECT_EQ(design.findInst("buffer")->get_cell_master(), "CAPLOOSEBUF");
}

TEST_F(OptimizationCheckpointTest, SharedClockBufferUpgradeSkipsLargerInverter)
{
  ASSERT_NO_FATAL_FAILURE(initialize(Scenario::kSharedBufferPolarity));
  const auto model = FastStaLiberty::extractBufferCell(CTSDM.getWrapper(), "CAPTIGHTBUF");
  ASSERT_TRUE(model && model->timing_arc.negative_unate);
  std::unique_ptr<Design> design;
  ClockLayout layout;
  ASSERT_NO_FATAL_FAILURE(prepare(design, layout));
  VerifySharedClockBufferUpgrade(*design, layout);
}

TEST_F(OptimizationCheckpointTest, SharedClockBufferUpgradeSkipsInverterWithOmittedTimingSense)
{
  ASSERT_NO_FATAL_FAILURE(initialize(Scenario::kSharedBufferOmittedSense));
  const auto model = FastStaLiberty::extractBufferCell(CTSDM.getWrapper(), "CAPTIGHTBUF");
  ASSERT_TRUE(model && model->timing_arc.positive_unate);
  std::unique_ptr<Design> design;
  ClockLayout layout;
  ASSERT_NO_FATAL_FAILURE(prepare(design, layout));
  VerifySharedClockBufferUpgrade(*design, layout);
}

class ClockPassTest : public ::testing::Test
{
 protected:
  std::unique_ptr<Design> design = std::make_unique<Design>();
  ClockLayout layout;
  std::optional<ClockOptContext> facts{std::in_place};
  std::optional<std::vector<ClockEvalState>> retained{std::in_place};
  ScopedFastStaContext context;
  FastStaGateBatch batch;
  EditCounts edits;
  std::vector<double> delay, area, recovered;
  std::vector<std::optional<std::size_t>> depth;
  std::vector<std::optional<double>> skew;
  std::vector<bool> reclaim, coupled, hidden, optimized;
  std::map<ClockOptKey, std::vector<ClockGateHoldCheck>> checks;
  ClockOptTrialState trial{CTSDM,   design,  layout, false,     nullptr, facts, retained, context, delay, area, depth, skew, recovered,
                           reclaim, coupled, hidden, optimized, checks,  batch, {},       {},      {},    {},   {},    {},   {}};
  ClockOptPassState pass{CTSDM, design, layout, false,     nullptr, facts, retained, context, batch, coupled, hidden, optimized, edits, delay,
                         area,  depth,  skew,   recovered, checks,  trial, {},       {},      {},    {},      {},     {},        {}};
};

TEST_F(ClockPassTest, ElectricalClosureSkipsLegalIndependentClocksWithTrackPromotion)
{
  auto tech = std::make_shared<ClockWireTechnology>();
  tech->dbu_per_um = 100;
  tech->layers.resize(2);
  tech->layers.front().preferred_pitch_dbu = 20;
  tech->layers.back().macro_bypass_eligible = true;
  tech->vias.emplace_back(ClockWireVia{});
  const std::array signals{ClockWireRect{100, 100, 200, 200}};
  const auto occupancy = ClockWireOccupancyMap::build({0, 0, 3200, 1600}, signals, *tech);
  ASSERT_TRUE(occupancy);
  const ClockRouteSegmentRc rc{.dbu_per_um = 100, .coupling_layer = DescribeClockWireCoupling(*tech, 0)};
  facts->routing = std::make_unique<RouteEstimator>(rc, ClockRouteObstructions{}, ClockRouteObstructions{},
                                                    std::make_shared<const ClockWireOccupancyMap>(*occupancy), tech);
  ASSERT_TRUE(facts->routing->hasTrackPromotion());
  for (const auto* name : {"first", "second"}) {
    design->makeClock(name, name);
    auto& clock = retained->emplace_back();
    clock.clock_name = name;
    clock.independent_routes = true;
    optimized.push_back(false);
    ASSERT_EQ(clock.violations.total(), 0U);
    EXPECT_EQ(pass.advance(Checkpoint::kElectricalClosure).physical, 0U);
    EXPECT_FALSE(optimized.back());
  }
  EXPECT_EQ(edits.physical, 0U);
}

TEST_F(ClockPassTest, FinalTimingRejectionRestoresPreResizeCheckpointAfterZeroEditClosure)
{
  using Phase = FastStaGateBatch::Phase;
  const FastStaGateBatch::Group group{"clk", "clk", FastStaLaunchRole::kRegister, FastStaTimingCheckKind::kSetup, false, false, false, 0U};
  const auto measure = [&](Phase phase, double slack) {
    batch.begin(phase, 2U);
    batch.observe(group, 1U, 1U, 0U, 0.5, 0.5, 0.5, 0.0, "sync");
    batch.observe(group, 1U, 1U, 1U, slack, slack, slack, 0.0, "sync");
    return batch.finish();
  };
  ASSERT_TRUE(measure(Phase::kInput, -0.25));
  ASSERT_TRUE(measure(Phase::kReference, -0.25));
  const auto& state = batch.groups.at(group);
  const auto original_key = state.pages.at(0U).keys.back();

  std::vector<ClockCheckpoint> history;
  std::vector<ClockOptPassState::Progress> progress;
  std::vector<ClockOptKey> resized{{"earlier", "other_net"}};
  const ClockOptKey key{"clk", "net"};
  design->makeClock("clk", "net");
  design->makeInst("gate")->set_cell_master("initial");
  layout.ensureClock("clk", "net", 0U);
  auto& clock = retained->emplace_back();
  clock.clock_name = "clk";
  optimized.push_back(false);
  facts->path_limits[key].pins.push_back("gate/CK");
  CellPlacementEnvironment rows;
  rows.core = {0, 0, 40, 4};
  rows.rows.push_back({"row", "site", {0, 0}, 10, 1, 4, 4, 4, 4});
  const auto placement = LocalLegalization::prepareCellEnvironment(rows);
  facts->environment.placement = placement;

  ASSERT_EQ(pass.advanceWithCheckpoint(Checkpoint::kElectricalClosure, history, progress).physical, 0U);
  ASSERT_TRUE(history.empty());
  ASSERT_TRUE(progress.empty());

  const auto failure = pass.runPreCp2WithCheckpoint(history, progress, resized, [&]() -> std::optional<OptimizationSummary> {
    EXPECT_EQ(history.size(), 1U);
    EXPECT_EQ(progress.size(), 1U);
    design->findInst("gate")->set_cell_master("resized");
    DesignClockGraphTestAccess::recordResize(*design, MakeReceipt("gate"));
    layout.reset();
    EXPECT_TRUE(measure(Phase::kTrial, 0.1));
    const std::array relocated{LocalLegalization::CellPlacement{{4, 0}, CellOrientation::kN, {4, 4, {1, 1}, {3, 1}, "site"}}};
    facts->environment.placement = LocalLegalization::reserveCellPlacements(placement, relocated);
    facts->path_limits[key].pins.clear();
    facts->balancing_cells.insert("new_buffer");
    checks[key].emplace_back().minimum_slack_ns.emplace("gate_hold", 0.0);
    resized.push_back(key);
    return std::nullopt;
  });
  ASSERT_FALSE(failure);
  ASSERT_EQ(history.size(), 1U);
  ASSERT_EQ(history.back().pass, 0U);
  ASSERT_EQ(progress.size(), history.size());
  ASSERT_NE(state.pages.at(0U).keys.back(), original_key);
  ASSERT_EQ(state.retained[0].worst, 0.0);
  ASSERT_FALSE(batch.recovered.empty());
  ASSERT_NE(facts->environment.placement, placement);
  ASSERT_EQ(resized.size(), 2U);

  unsigned attempts = 0;
  EXPECT_TRUE(VerifyClockCheckpoints(design, layout, history, [&] {
    ++attempts;
    if (progress.size() != history.size() && !pass.restoreProgress(progress, &resized))
      return false;
    const bool accepted = measure(Phase::kFinal, -0.25);
    if (attempts == 1U) {
      EXPECT_FALSE(accepted);
      EXPECT_EQ(batch.reason, "new_negative");
    }
    return accepted;
  }));
  EXPECT_EQ(attempts, 2U);
  EXPECT_TRUE(history.empty());
  EXPECT_TRUE(progress.empty());
  EXPECT_EQ(design->findInst("gate")->get_cell_master(), "initial");
  EXPECT_TRUE(design->preexisting_clock_edits().gate_resizes.empty());
  EXPECT_NE(layout.findClock(0U), nullptr);
  EXPECT_EQ(state.pages.at(0U).keys.back(), original_key);
  EXPECT_EQ(state.retained[0].worst, -0.25);
  EXPECT_EQ(state.retained[1].sum, -0.25);
  EXPECT_EQ(facts->environment.placement, placement);
  EXPECT_EQ(facts->path_limits.at(key).pins, std::vector<std::string>{"gate/CK"});
  EXPECT_TRUE(facts->balancing_cells.empty());
  EXPECT_TRUE(checks.empty());
  EXPECT_EQ(resized, (std::vector<ClockOptKey>{{"earlier", "other_net"}}));
}

TEST_F(ClockPassTest, UncachedResizeRollbackRebuildsClockGraphAndRestoresResizeCount)
{
  auto* clock = design->makeClock("clk", "net");
  auto* source = design->makePin("src");
  auto* net = design->makeNet("net");
  source->set_type(PinType::kOut);
  source->set_net(net);
  net->set_driver(source);
  clock->set_clock_source(source);
  clock->set_clock_source_net(net);
  ASSERT_TRUE(design->rebuildClockDAG());
  std::vector<ClockCheckpoint> history;
  std::vector<ClockOptPassState::Progress> progress;
  std::vector<ClockOptKey> resized{{"earlier", "other_net"}};
  const ClockOptKey key{"clk", "net"};
  facts.emplace().path_limits[key].pins.emplace_back("src");
  const auto resize = [&]() -> std::optional<OptimizationSummary> {
    EXPECT_FALSE(progress.back().pre_resize_paths.has_value());
    EXPECT_FALSE(history.back().design->get_clock_dag().is_built());
    DesignClockGraphTestAccess::recordResize(*design, MakeReceipt("gate"));
    resized.push_back(key);
    return std::nullopt;
  };
  ASSERT_FALSE(pass.runPreCp2WithCheckpoint(history, progress, resized, resize, false));
  ASSERT_TRUE(VerifyClockCheckpoints(design, layout, history, [&]() -> bool { return history.empty() && pass.restoreProgress(progress, &resized); }));
  EXPECT_TRUE(design->get_clock_dag().is_valid());
  EXPECT_TRUE(design->preexisting_clock_edits().gate_resizes.empty());
  EXPECT_EQ(resized, (std::vector<ClockOptKey>{{"earlier", "other_net"}}));
}

TEST_F(ClockPassTest, LaterRollbackKeepsCertifiedGateChecksAndRestoresEditCounts)
{
  std::vector<ClockCheckpoint> history;
  std::vector<ClockOptPassState::Progress> progress;
  retained->emplace_back();
  optimized.push_back(false);
  DesignClockGraphTestAccess::recordResize(*design, MakeReceipt("gate"));
  const ClockOptKey key{"clk", "net"};
  checks[key].emplace_back().minimum_slack_ns.emplace("gate_hold", 0.125);
  ASSERT_TRUE(pass.saveCheckpoint(1U, history, progress));

  edits = {2U, 1U};
  optimized.front() = true;
  checks.clear();
  EXPECT_TRUE(VerifyClockCheckpoints(design, layout, history, [&]() -> bool { return progress.size() != history.size() && pass.restoreProgress(progress); }));
  EXPECT_EQ(edits.physical, 0U);
  EXPECT_EQ(edits.sizing, 0U);
  EXPECT_FALSE(optimized.front());
  ASSERT_EQ(checks.at(key).size(), 1U);
  EXPECT_EQ(checks.at(key).front().minimum_slack_ns.at("gate_hold"), 0.125);
}

TEST_F(ClockPassTest, PreResizeCheckpointSkipsIllegalClocksAndDropsUnusedSnapshots)
{
  std::vector<ClockCheckpoint> history;
  std::vector<ClockOptPassState::Progress> progress;
  std::vector<ClockOptKey> resized;
  auto& clock = retained->emplace_back();
  clock.violations.cap = 1;
  EXPECT_FALSE(pass.saveCheckpoint(0U, history, progress));
  EXPECT_TRUE(history.empty());
  EXPECT_TRUE(progress.empty());

  clock.violations.cap = 0;
  for (bool fail : {false, true}) {
    const auto failure = pass.runPreCp2WithCheckpoint(history, progress, resized, [&]() -> std::optional<OptimizationSummary> {
      EXPECT_EQ(history.size(), 1U);
      if (fail)
        return makeFailureSummary("resize_failed");
      return std::nullopt;
    });
    EXPECT_EQ(failure.has_value(), fail);
    EXPECT_TRUE(history.empty());
    EXPECT_TRUE(progress.empty());
  }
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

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

#include <cstddef>
#include <string>
#include <utility>

#include "FastSTAClockState.hh"
#include "FastSTADirtyRegion.hh"
#include "FastSTALogicAnalysis.hh"
#include "FastSTATiming.hh"
#include "fixture/FastSTATestModel.hh"
#include "gtest/gtest.h"

namespace icts {
namespace {

auto MakePreparationFixture() -> FastStaContext
{
  FastStaContext context;
  for (std::size_t id = 0U; id < 6U; ++id) {
    FastStaNode node;
    node.setName("node_" + std::to_string(id));
    node.domain = id < 2U ? FastStaNodeDomain::kClock : FastStaNodeDomain::kLogic;
    context.nodes.push_back(std::move(node));
  }
  const auto make_net = [](std::string name, FastStaNodeId driver, FastStaNodeId load, FastStaNetDomain domain) -> FastStaNet {
    FastStaNet net;
    net.setName(std::move(name));
    net.setDriver(driver);
    net.mutableLoads() = {load};
    net.editParasitic().valid = true;
    net.domain = domain;
    return net;
  };
  context.nets = {make_net("clock", 0U, 1U, FastStaNetDomain::kClock), make_net("input", 2U, 3U, FastStaNetDomain::kLogic),
                  make_net("output", 4U, 5U, FastStaNetDomain::kLogic)};
  context.editLogicGraph().arcs = {FastStaTimingArc{.from_node_id = 3U, .to_node_id = 4U}};
  return context;
}

auto ExpectSamePreparation(const FastStaLogicPreparation& actual, const FastStaLogicPreparation& cold) -> void
{
  EXPECT_EQ(actual.diagnostic, cold.diagnostic);
  EXPECT_EQ(actual.disabled_loop_edge_count, cold.disabled_loop_edge_count);
  EXPECT_EQ(actual.node_domains, cold.node_domains);
  EXPECT_EQ(actual.traversal.nodes_by_level, cold.traversal.nodes_by_level);
  const auto same_edge = [](const auto& lhs, const auto& rhs) -> void {
    EXPECT_EQ(lhs.to_node_id, rhs.to_node_id);
    EXPECT_EQ(lhs.model_index, rhs.model_index);
    EXPECT_EQ(lhs.load_index, rhs.load_index);
    EXPECT_EQ(lhs.isNet(), rhs.isNet());
  };
  ASSERT_EQ(actual.outgoing.size(), cold.outgoing.size());
  ASSERT_EQ(actual.traversal.incoming.size(), cold.traversal.incoming.size());
  for (std::size_t id = 0U; id < cold.outgoing.size(); ++id) {
    const auto& lhs = actual.outgoing.at(id);
    const auto& rhs = cold.outgoing.at(id);
    ASSERT_EQ(lhs.size(), rhs.size());
    for (std::size_t edge = 0U; edge < rhs.size(); ++edge) {
      same_edge(lhs[edge], rhs[edge]);
    }
  }
  for (std::size_t id = 0U; id < cold.traversal.incoming.size(); ++id) {
    const auto& lhs_in = actual.traversal.incoming.at(id);
    const auto& rhs_in = cold.traversal.incoming.at(id);
    ASSERT_EQ(lhs_in.size(), rhs_in.size());
    for (std::size_t edge = 0U; edge < rhs_in.size(); ++edge) {
      EXPECT_EQ(lhs_in[edge].first, rhs_in[edge].first);
      same_edge(lhs_in[edge].second, rhs_in[edge].second);
    }
  }
}

auto ExpectColdOutcome(FastStaContext& context) -> void
{
  const auto cold = fast_sta::MakeLogicPreparation(context);
  EXPECT_EQ(fast_sta::PrepareLogicTopology(context), cold->diagnostic.empty());
  ASSERT_NE(context.logic_preparation, nullptr);
  ExpectSamePreparation(*context.logic_preparation, *cold);
}

TEST(FastSTALogicPreparationTest, UnchangedLaunchSeedsDoNotRemoveDirectClockToDataDependencies)
{
  auto context = MakePreparationFixture();
  context.editLogicGraph().arcs.push_back({.from_node_id = 1U, .to_node_id = 4U});
  context.editLogicGraph().launches.push_back({.output_node_id = 2U, .clock_node_id = 1U});
  // Exercise dependency closure on an explicit prepared adjacency. Domain
  // preparation and clock-cell classification have their own input contract.
  const FastStaLogicAdjacency<FastStaLogicEdge> outgoing{
      .offsets = {0U, 0U, 1U, 2U, 3U, 4U, 4U},
      .edges = {{.to_node_id = 4U}, {.to_node_id = 3U}, {.to_node_id = 4U}, {.to_node_id = 5U}},
  };
  const FastStaDirtyRegion region{.valid = true, .node_ids = {0U, 1U}, .net_ids = {0U}, .load_update_net_ids = {}, .start_node_ids = {}};
  const std::vector<FastStaNodeId> unchanged;
  const auto direct = fast_sta::AffectedLogicNodes(context, region, outgoing, &unchanged);
  EXPECT_FALSE(direct[2U]);
  EXPECT_FALSE(direct[3U]);
  EXPECT_TRUE(direct[4U]);
  EXPECT_TRUE(direct[5U]);
  const std::vector<FastStaNodeId> changed{1U};
  const auto with_launch = fast_sta::AffectedLogicNodes(context, region, outgoing, &changed);
  EXPECT_TRUE(with_launch[2U]);
  EXPECT_TRUE(with_launch[3U]);
  EXPECT_TRUE(with_launch[4U]);
  EXPECT_TRUE(with_launch[5U]);
}

TEST(FastSTALogicPreparationTest, IdenticalGraphReusesOwnedPreparationWithoutPublishingTimingOrPower)
{
  auto context = MakePreparationFixture();
  ExpectColdOutcome(context);
  const auto before = context.logic_preparation;
  ASSERT_TRUE(fast_sta::PrepareLogicTopology(context));
  EXPECT_EQ(context.logic_preparation, before);
  EXPECT_FALSE(context.timing_valid);
  EXPECT_FALSE(context.clock_timing_valid);
  EXPECT_FALSE(context.power_valid);
}

TEST(FastSTALogicPreparationTest, ChangingDynamicFactsDoesNotReuseTheirValuesOrInvalidateUnchangedPureGraph)
{
  auto context = MakePreparationFixture();
  ExpectColdOutcome(context);
  const auto before = context.logic_preparation;
  context.clock_period_ns = 13.0;
  ++context.liberty_revision;
  context.nodes.at(0U).setCellMaster("changed_clock_master");
  context.nodes.at(0U).editSide().slew_seed_late_ns = 0.7;
  context.nodes.at(2U).case_value = false;
  context.nodes.at(5U).editSide().internal_power_w = 0.125;
  context.nets.at(2U).wire_cap_pf = 0.04;
  ExpectColdOutcome(context);
  EXPECT_EQ(context.logic_preparation, before);
  EXPECT_EQ(context.nodes.at(0U).cellMaster(), "changed_clock_master");
  EXPECT_DOUBLE_EQ(context.nodes.at(0U).side().slew_seed_late_ns, 0.7);
  EXPECT_EQ(context.nodes.at(2U).case_value, false);
  EXPECT_DOUBLE_EQ(context.nodes.at(5U).side().internal_power_w, 0.125);
  EXPECT_DOUBLE_EQ(context.nets.at(2U).wire_cap_pf, 0.04);
  EXPECT_FALSE(context.timing_valid);
  EXPECT_FALSE(context.power_valid);
}

TEST(FastSTALogicPreparationTest, NodeCountAndIndexedDomainChangesFallBackToColdAuthority)
{
  auto context = MakePreparationFixture();
  ExpectColdOutcome(context);
  auto before = context.logic_preparation;
  FastStaNode extra;
  extra.domain = FastStaNodeDomain::kLogic;
  context.nodes.push_back(std::move(extra));
  ExpectColdOutcome(context);
  EXPECT_NE(context.logic_preparation, before);
  before = context.logic_preparation;
  context.nodes.back().domain = FastStaNodeDomain::kClock;
  ExpectColdOutcome(context);
  EXPECT_NE(context.logic_preparation, before);
}

TEST(FastSTALogicPreparationTest, ReusesPreparationAcrossClockOnlySuffixAndRebuildsForNewLogicDependencies)
{
  auto context = MakePreparationFixture();
  ASSERT_TRUE(fast_sta::PrepareLogicTopology(context));
  const auto prepared = context.logic_preparation;
  FastStaNode clock;
  clock.domain = FastStaNodeDomain::kClock;
  context.nodes.push_back(std::move(clock));
  ASSERT_TRUE(fast_sta::PrepareLogicTopology(context));
  EXPECT_EQ(context.logic_preparation, prepared);

  const FastStaDirtyRegion region{.valid = true, .node_ids = {6U}, .net_ids = {}, .load_update_net_ids = {}, .start_node_ids = {}};
  const auto affected = fast_sta::AffectedLogicNodes(context, region, prepared->outgoing);
  EXPECT_TRUE(affected.at(6U));
  EXPECT_FALSE(affected.at(5U));

  context.editLogicGraph().arcs.push_back({.from_node_id = 6U, .to_node_id = 5U});
  EXPECT_TRUE(fast_sta::PrepareLogicTopology(context));
  EXPECT_NE(context.logic_preparation, prepared);
  EXPECT_EQ(context.logic_preparation->diagnostic, fast_sta::MakeLogicPreparation(context)->diagnostic);
  const auto updated_affected = fast_sta::AffectedLogicNodes(context, region, context.logic_preparation->outgoing);
  EXPECT_TRUE(updated_affected.at(5U));
}

TEST(FastSTALogicPreparationTest, ArcEndpointsAndModelIndexOrderAreExactDependencies)
{
  auto context = MakePreparationFixture();
  context.editLogicGraph().arcs.push_back(FastStaTimingArc{.from_node_id = 2U, .to_node_id = 4U});
  ExpectColdOutcome(context);
  auto before = context.logic_preparation;
  std::swap(context.editLogicGraph().arcs.at(0U), context.editLogicGraph().arcs.at(1U));
  ExpectColdOutcome(context);
  EXPECT_NE(context.logic_preparation, before);
  before = context.logic_preparation;
  context.editLogicGraph().arcs.at(0U).to_node_id = 5U;
  ExpectColdOutcome(context);
  EXPECT_NE(context.logic_preparation, before);
}

TEST(FastSTALogicPreparationTest, LogicNetIdentityDomainDriverOrderedLoadsAndLoadIndicesAreExactDependencies)
{
  auto context = MakePreparationFixture();
  context.nets.at(1U).mutableLoads().push_back(4U);
  ExpectColdOutcome(context);
  auto before = context.logic_preparation;
  std::swap(context.nets.at(1U).mutableLoads().at(0U), context.nets.at(1U).mutableLoads().at(1U));
  ExpectColdOutcome(context);
  EXPECT_NE(context.logic_preparation, before);
  before = context.logic_preparation;
  context.nets.at(1U).driver_node_id = 0U;
  ExpectColdOutcome(context);
  EXPECT_NE(context.logic_preparation, before);
  context = MakePreparationFixture();
  ExpectColdOutcome(context);
  before = context.logic_preparation;
  context.nets.at(1U).domain = FastStaNetDomain::kClock;
  ExpectColdOutcome(context);
  EXPECT_NE(context.logic_preparation, before);
  before = context.logic_preparation;
  std::swap(context.nets.at(0U), context.nets.at(2U));
  ExpectColdOutcome(context);
  EXPECT_NE(context.logic_preparation, before);
}

TEST(FastSTALogicPreparationTest, MissingParasiticsAndMalformedBoundsKeepExactColdDiagnosticsNotCachedSuccess)
{
  for (std::size_t variant = 0U; variant < 4U; ++variant) {
    auto context = MakePreparationFixture();
    ExpectColdOutcome(context);
    const auto before = context.logic_preparation;
    if (variant == 0U) {
      context.nets.at(1U).editParasitic().valid = false;
    } else if (variant == 1U) {
      context.nets.at(1U).driver_node_id = FastStaPointIndexOf(context.nodes.size());
    } else if (variant == 2U) {
      context.nets.at(1U).mutableLoads().push_back(context.nodes.size());
    } else {
      context.editLogicGraph().arcs.at(0U).to_node_id = context.nodes.size();
    }
    ExpectColdOutcome(context);
    EXPECT_NE(context.logic_preparation, before);
    EXPECT_FALSE(context.logic_preparation->diagnostic.empty());
    EXPECT_FALSE(context.timing_valid);
    EXPECT_FALSE(context.power_valid);
  }
}

TEST(FastSTALogicPreparationTest, ExistingDeterministicLoopBreakingAndTraversalAreRetainedExactly)
{
  auto context = MakePreparationFixture();
  context.editLogicGraph().arcs.push_back(FastStaTimingArc{.from_node_id = 5U, .to_node_id = 2U});
  ExpectColdOutcome(context);
  ASSERT_TRUE(context.logic_preparation->diagnostic.empty());
  EXPECT_GT(context.logic_preparation->disabled_loop_edge_count, 0U);
  const auto before = context.logic_preparation;
  ExpectColdOutcome(context);
  EXPECT_EQ(context.logic_preparation, before);
}

TEST(FastSTALogicPreparationTest, StableDagEdgeSubsetsAgreeWithColdPreparationBeforeAndAfterStructuralChanges)
{
  for (std::size_t mask = 0U; mask < 64U; ++mask) {
    auto context = MakePreparationFixture();
    context.editLogicGraph().arcs.clear();
    context.nets.resize(1U);
    std::size_t bit = 0U;
    for (FastStaNodeId from = 2U; from < 6U; ++from) {
      for (FastStaNodeId to = from + 1U; to < 6U; ++to, ++bit) {
        if ((mask & (1U << bit)) != 0U) {
          context.editLogicGraph().arcs.push_back(FastStaTimingArc{.from_node_id = FastStaPointIndexOf(from), .to_node_id = FastStaPointIndexOf(to)});
        }
      }
    }
    ExpectColdOutcome(context);
    ExpectColdOutcome(context);
    context.editLogicGraph().arcs.push_back(FastStaTimingArc{.from_node_id = 2U, .to_node_id = 5U});
    ExpectColdOutcome(context);
  }
}

TEST(FastSTALogicPreparationTest, LogicNetWithClockDomainLoadCompletesOrdering)
{
  auto context = MakePreparationFixture();
  context.nets.at(1U).setName("clk_o");
  context.nets.at(1U).mutableLoads().push_back(1U);
  ExpectColdOutcome(context);
  ASSERT_NE(context.logic_preparation, nullptr);
  EXPECT_TRUE(context.logic_preparation->diagnostic.empty());
  EXPECT_EQ(context.logic_preparation->traversal.incoming.at(1U).size(), 0U);
  EXPECT_EQ(context.logic_preparation->traversal.nodes_by_level.size(), 4U);
}

TEST(FastSTALogicPreparationTest, ClockDomainSourceToLogicTargetCompletesOrderingAndFeedsTraversal)
{
  auto context = MakePreparationFixture();
  // Bidirectional IO pads with a generated clock on PAD and a case-disabled or
  // clock-as-data receiver C expose a kClock -> kLogic cell arc.
  context.nodes.at(1U).setName("u_spi_sck_pad.u_PDBSDU/PAD");
  context.nodes.at(2U).setName("u_spi_sck_pad.u_PDBSDU/C");
  context.editLogicGraph().arcs.push_back(FastStaTimingArc{.from_node_id = 1U, .to_node_id = 2U});
  ExpectColdOutcome(context);
  ASSERT_NE(context.logic_preparation, nullptr);
  EXPECT_TRUE(context.logic_preparation->diagnostic.empty());
  EXPECT_EQ(context.logic_preparation->traversal.incoming.at(2U).size(), 1U);
  ASSERT_EQ(context.logic_preparation->outgoing.at(1U).size(), 1U);
  EXPECT_EQ(context.logic_preparation->outgoing.at(1U).front().to_node_id, 2U);
  ASSERT_EQ(context.logic_preparation->traversal.incoming.at(2U).size(), 1U);
  EXPECT_EQ(context.logic_preparation->traversal.incoming.at(2U).front().first, 1U);
  EXPECT_EQ(context.logic_preparation->traversal.nodes_by_level.size(), 4U);
}

TEST(FastSTALogicPreparationTest, JointGateTrialPreservesPathsAndCompactChecks)
{
  auto context = icts_test::MakeClockAndLogicContext();
  context.editLogicGraph().launches.front().clock_node_id = 1U;
  ASSERT_TRUE(FastStaTiming::update(context));
  FastStaGateBatch reference;
  FastStaClockPathCapture original{.clock_name = context.clock_name, .limits = {}, .batch = &reference};
  for (const auto phase : {FastStaGateBatch::Phase::kInput, FastStaGateBatch::Phase::kReference}) {
    reference.begin(phase, context.nodes.size());
    ASSERT_TRUE(fast_sta::AnalyzeLogic(context, {}, std::span{&original, 1U}).complete());
  }
  ASSERT_FALSE(original.limits.checks.empty());
  auto trial = reference;
  trial.begin(FastStaGateBatch::Phase::kTrial, context.nodes.size());
  FastStaClockPathCapture capture{.clock_name = context.clock_name, .limits = {}, .batch = &trial, .retain_gate_timing = true};
  auto analysis = fast_sta::AnalyzeLogic(context, {}, std::span{&capture, 1U}, true, true, false);
  ASSERT_TRUE(analysis.complete()) << analysis.diagnostic;
  EXPECT_EQ(reference.phase, FastStaGateBatch::Phase::kReference);
  EXPECT_EQ(trial.count, reference.count);
  EXPECT_EQ(capture.limits.pins, original.limits.pins);
  EXPECT_EQ(capture.limits.checks.size(), original.limits.checks.size());
  EXPECT_EQ(capture.limits.windows.size(), original.limits.windows.size());
  EXPECT_EQ(capture.limits.window_merges.size(), original.limits.window_merges.size());
  ASSERT_FALSE(analysis.stored_checks.empty());
  const auto expected = context.timing_relations;
  fast_sta::PublishLogicAnalysis(context, std::move(analysis));
  ASSERT_TRUE(context.compact_logic_timing);
  const auto actual = context.materializeTimingRelations();
  ASSERT_EQ(actual.size(), expected.size());
  for (std::size_t i = 0; i < actual.size(); ++i) {
    EXPECT_EQ(actual[i].relation_id, expected[i].relation_id);
    EXPECT_EQ(actual[i].slack_ns, expected[i].slack_ns);
  }
}

}  // namespace
}  // namespace icts

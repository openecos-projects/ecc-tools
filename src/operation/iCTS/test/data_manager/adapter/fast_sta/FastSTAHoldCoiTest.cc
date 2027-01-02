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
 * @file FastSTAHoldCoiTest.cc
 * @brief Structural COI certificates and fail-closed oracle fallbacks.
 */

#include <array>
#include <ranges>
#include <string>
#include <utility>
#include <vector>

#include "FastSTAClockState.hh"
#include "FastSTAHoldCoiGraph.hh"
#include "FastSTALogicAnalysis.hh"
#include "gtest/gtest.h"

namespace icts {
namespace {

auto nodePort(std::size_t id) -> std::string
{
  switch (id) {
    case 0U:
      return "CLK";
    case 1U:
      return "Y";
    case 2U:
      return "D";
    case 3U:
      return "Q";
    default:
      return "CK";
  }
}

auto nodeInstance(std::size_t id) -> std::string
{
  if (id == 1U) {
    return "icg0";
  }
  if (id == 2U) {
    return "logic0";
  }
  if (id == 3U) {
    return "ff0";
  }
  return {};
}

auto nodeDomain(std::size_t id) -> FastStaNodeDomain
{
  return id == 0U || id == 4U ? FastStaNodeDomain::kClock : FastStaNodeDomain::kLogic;
}

auto MakeContext() -> FastStaContext
{
  FastStaContext context;
  for (std::size_t id = 0U; id < 5U; ++id) {
    FastStaNode node;
    node.setName("u" + std::to_string(id) + "/" + nodePort(id));
    node.setInstName(nodeInstance(id));
    node.domain = nodeDomain(id);
    context.node_id_by_name.emplace(node.name(), id);
    context.nodes.push_back(std::move(node));
  }
  FastStaNet clock;
  clock.setName("clk_net");
  clock.setDriver(0U);
  clock.mutableLoads() = {1U, 4U};
  clock.domain = FastStaNetDomain::kClock;
  FastStaNet data;
  data.setName("data_net");
  data.setDriver(2U);
  data.mutableLoads() = {3U};
  data.domain = FastStaNetDomain::kLogic;
  data.editParasitic().valid = true;
  context.nets = {std::move(clock), std::move(data)};
  context.nodes[0].output_net_ids = {0U};
  context.nodes[2].output_net_ids = {1U};
  context.editLogicGraph().arcs = {{.from_node_id = 1U, .to_node_id = 2U}, {.from_node_id = 2U, .to_node_id = 3U}};
  context.editLogicGraph().launches = {{.output_node_id = 2U, .clock_node_id = 4U}};
  context.timing_relations.push_back({.relation_id = "clk|clk|u2/D|u3/Q|hold|rise|rise|rise|u3/CK|u0/CLK|rise",
                                      .launch_node_id = 2U,
                                      .capture_node_id = 3U,
                                      .launch_clock_node_id = 4U,
                                      .capture_clock_node_id = 1U,
                                      .check = FastStaTimingCheckKind::kHold,
                                      .slack_ns = 0.1});
  context.timing_valid = true;
  context.clock_timing_valid = true;
  context.logic_tags_valid = true;
  context.clock_domain_initialized = true;
  context.clock_source_node_ids = {0U};
  context.timing_relations.front().launch_clock_name = "clk";
  context.timing_relations.front().capture_clock_name = "clk";
  context.logic_preparation = fast_sta::MakeLogicPreparation(context);
  return context;
}

auto MakeTarget() -> FastStaGateResizeTarget
{
  return {.clock_pin = "u0/CLK", .output_pin = "u1/Y", .changed_instances = {"icg0"}};
}

TEST(FastSTAHoldCoiTest, SimpleClockConeIsCertified)
{
  auto context = MakeContext();
  const auto target = MakeTarget();
  const std::string relation = context.timing_relations.front().relation_id;
  const auto result = BuildFastStaHoldCoiCertificate(context, {&target, 1U}, {&relation, 1U});
  EXPECT_TRUE(result.certified);
  EXPECT_EQ(result.stats.selected_relation_count, 1U);
  EXPECT_GT(result.stats.workspace_bytes, 0U);
}

TEST(FastSTAHoldCoiTest, RestrictedAnalysisIndexExcludesUnrelatedClockNodes)
{
  auto context = MakeContext();
  std::vector<bool> affected(context.nodes.size(), false);
  affected[1U] = true;
  fast_sta::LogicAnalysis analysis;
  analysis.initialize(context, false, &affected, false, false, {}, &context.logic_preparation->traversal, false, false);
  EXPECT_TRUE(analysis.includes(1U));
  EXPECT_FALSE(analysis.includes(0U));
  EXPECT_FALSE(analysis.includes(4U));
}

auto makeLatchContext() -> FastStaContext
{
  auto context = MakeContext();
  const auto append_node = [&](std::string name, std::string instance, FastStaNodeDomain domain) -> FastStaNodeId {
    const auto id = static_cast<FastStaNodeId>(context.nodes.size());
    FastStaNode node;
    node.setName(std::move(name));
    node.setInstName(std::move(instance));
    node.domain = domain;
    context.node_id_by_name.emplace(node.name(), id);
    context.nodes.push_back(std::move(node));
    return id;
  };
  const auto dff_q = append_node("dff0/Q", "dff0", FastStaNodeDomain::kLogic);
  const auto latch_d = append_node("lat0/D", "lat0", FastStaNodeDomain::kLogic);
  const auto latch_q = append_node("lat0/Q", "lat0", FastStaNodeDomain::kLogic);
  context.editLogicGraph().arcs.push_back({.from_node_id = static_cast<FastStaPointIndex>(dff_q), .to_node_id = static_cast<FastStaPointIndex>(latch_d)});
  context.editLogicGraph().arcs.push_back({.from_node_id = static_cast<FastStaPointIndex>(latch_d), .to_node_id = static_cast<FastStaPointIndex>(latch_q)});
  context.editLogicGraph().arcs.push_back({.from_node_id = static_cast<FastStaPointIndex>(latch_q), .to_node_id = 2U});
  context.timing_relations.clear();
  for (std::size_t index = 0U; index < 4U; ++index) {
    auto& relation = context.timing_relations.emplace_back();
    relation.relation_id = "clk|clk|dff0/Q|u2/D|hold|" + std::to_string(index);
    relation.launch_node_id = index % 2U == 0U ? dff_q : latch_q;
    relation.capture_node_id = 2U;
    relation.launch_clock_node_id = 4U;
    relation.capture_clock_node_id = 1U;
    relation.check = FastStaTimingCheckKind::kHold;
    relation.clock_gating = true;
    relation.slack_ns = 0.257621 + static_cast<double>(index) * 1.0e-13;
    relation.launch_clock_name = "clk";
    relation.capture_clock_name = "clk";
  }
  context.logic_preparation = fast_sta::MakeLogicPreparation(context);
  return context;
}

TEST(FastSTAHoldCoiTest, TransparentLatchWithUpstreamDffKeepsAllHoldRelations)
{
  auto context = makeLatchContext();
  const FastStaGateResizeTarget target{.clock_pin = "u0/CLK", .output_pin = "u1/Y", .control_pins = {"u2/D"}, .changed_instances = {"icg0"}};
  const auto result = BuildFastStaHoldCoiCertificate(context, {&target, 1U}, {});
  ASSERT_TRUE(result.certified);
  ASSERT_EQ(result.stats.selected_relation_count, 4U);
  ASSERT_EQ(result.relation_ids.size(), 4U);
  for (const auto& relation : context.timing_relations) {
    EXPECT_NE(std::ranges::find(result.relation_ids, relation.relation_id), result.relation_ids.end());
    EXPECT_NEAR(relation.slack_ns, 0.257621, 1.0e-12);
  }
}

TEST(FastSTAHoldCoiTest, EmptyTargetsFallBack)
{
  const auto result = BuildFastStaHoldCoiCertificate(MakeContext(), {}, {});
  EXPECT_FALSE(result.certified);
  EXPECT_EQ(result.stats.fallback_reason, "coi_targets_empty");
}

TEST(FastSTAHoldCoiTest, MissingChangedInstanceFallsBack)
{
  auto context = MakeContext();
  auto target = MakeTarget();
  target.changed_instances = {"missing"};
  const auto result = BuildFastStaHoldCoiCertificate(context, {&target, 1U}, {});
  EXPECT_FALSE(result.certified);
  EXPECT_EQ(result.stats.fallback_reason, "coi_changed_instance_unavailable");
}

TEST(FastSTAHoldCoiTest, CrprReconvergenceFallsBack)
{
  auto context = MakeContext();
  context.has_reconvergent_crpr_winners = true;
  const auto target = MakeTarget();
  const auto result = BuildFastStaHoldCoiCertificate(context, {&target, 1U}, {});
  EXPECT_FALSE(result.certified);
  EXPECT_EQ(result.stats.fallback_reason, "coi_crpr_reconvergence_requires_oracle");
}

TEST(FastSTAHoldCoiTest, RelationCoverageIsExact)
{
  auto context = MakeContext();
  const auto target = MakeTarget();
  const std::string missing = "missing_relation";
  const auto result = BuildFastStaHoldCoiCertificate(context, {&target, 1U}, {&missing, 1U});
  EXPECT_FALSE(result.certified);
  EXPECT_EQ(result.stats.fallback_reason, "coi_relation_coverage_incomplete");
}

TEST(FastSTAHoldCoiTest, NegativeHoldRelationRemainsSelected)
{
  auto context = MakeContext();
  context.timing_relations.front().slack_ns = -0.1;
  const auto target = MakeTarget();
  const auto result = BuildFastStaHoldCoiCertificate(context, {&target, 1U}, {});
  ASSERT_TRUE(result.certified);
  EXPECT_EQ(result.relation_ids.front(), context.timing_relations.front().relation_id);
}

TEST(FastSTAHoldCoiTest, BatchTargetsUseUnionClosure)
{
  auto context = MakeContext();
  auto first = MakeTarget();
  auto second = MakeTarget();
  second.output_pin = "u2/D";
  second.changed_instances = {"logic0"};
  const std::array targets{first, second};
  const auto result = BuildFastStaHoldCoiCertificate(context, targets, {});
  EXPECT_TRUE(result.certified);
  EXPECT_EQ(result.stats.selected_relation_count, 1U);
}

TEST(FastSTAHoldCoiTest, LaunchNodeIsRequiredForCertification)
{
  auto context = MakeContext();
  context.timing_relations.front().launch_node_id = kInvalidFastStaNodeId;
  const auto target = MakeTarget();
  const auto result = BuildFastStaHoldCoiCertificate(context, {&target, 1U}, {});
  EXPECT_FALSE(result.certified);
  EXPECT_EQ(result.stats.fallback_reason, "coi_capture_launch_swap_ambiguous");
}

TEST(FastSTAHoldCoiTest, MultiClockDomainFallsBackConservatively)
{
  auto context = MakeContext();
  context.clock_source_node_ids = {0U, 4U};
  const auto target = MakeTarget();
  const auto result = BuildFastStaHoldCoiCertificate(context, {&target, 1U}, {});
  EXPECT_FALSE(result.certified);
  EXPECT_EQ(result.stats.fallback_reason, "coi_multi_clock_domain_ambiguous");
}

TEST(FastSTAHoldCoiTest, GeneratedClockAmbiguityFallsBack)
{
  auto context = MakeContext();
  context.timing_relations.front().capture_clock_name = "generated_clk";
  const auto target = MakeTarget();
  const auto result = BuildFastStaHoldCoiCertificate(context, {&target, 1U}, {});
  EXPECT_FALSE(result.certified);
  EXPECT_EQ(result.stats.fallback_reason, "coi_generated_clock_ambiguity");
}

TEST(FastSTAHoldCoiTest, IncompleteTimingFallsBack)
{
  auto context = MakeContext();
  context.logic_tags_valid = false;
  const auto target = MakeTarget();
  const auto result = BuildFastStaHoldCoiCertificate(context, {&target, 1U}, {});
  EXPECT_FALSE(result.certified);
  EXPECT_EQ(result.stats.fallback_reason, "coi_source_timing_incomplete");
}

TEST(FastSTAHoldCoiTest, WorkspaceReportsVisitedLogicNodes)
{
  const auto context = MakeContext();
  const auto target = MakeTarget();
  const auto result = BuildFastStaHoldCoiCertificate(context, {&target, 1U}, {});
  ASSERT_TRUE(result.certified);
  EXPECT_GT(result.stats.visited_logic_node_count, 0U);
  EXPECT_GE(result.stats.boundary_count, 0U);
}

TEST(FastSTAHoldCoiTest, LoopPreparationFallsBack)
{
  auto context = MakeContext();
  context.editLogicGraph().arcs.push_back({.from_node_id = 3U, .to_node_id = 1U});
  context.logic_preparation = fast_sta::MakeLogicPreparation(context);
  const auto target = MakeTarget();
  const auto result = BuildFastStaHoldCoiCertificate(context, {&target, 1U}, {});
  EXPECT_FALSE(result.certified);
  EXPECT_EQ(result.stats.fallback_reason, "coi_logic_order_unavailable");
}

}  // namespace
}  // namespace icts

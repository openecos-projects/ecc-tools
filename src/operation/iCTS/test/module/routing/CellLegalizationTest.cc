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
 * @file CellLegalizationTest.cc
 * @brief Real-site footprint, density, orientation and all-or-nothing contracts.
 */
#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <optional>
#include <string>
#include <vector>

#include "routing/legalization/LocalLegalization.hh"

namespace icts_test {
namespace {
using Legalizer = icts::LocalLegalization;
using Rect = icts::Rect<int>;
using Point = icts::Point<int>;

auto makeProblem() -> Legalizer::CellProblem
{
  Legalizer::CellProblem problem;
  problem.environment.core = Rect(0, 0, 100, 30);
  problem.environment.rows
      = {{.name = "bottom", .site_name = "S", .origin = {0, 0}, .count_x = 10, .count_y = 1, .pitch_x_dbu = 10, .site_width_dbu = 10, .site_height_dbu = 10},
         {.name = "middle",
          .site_name = "S",
          .origin = {0, 10},
          .count_x = 10,
          .count_y = 1,
          .pitch_x_dbu = 10,
          .site_width_dbu = 10,
          .site_height_dbu = 10,
          .orientation = icts::CellOrientation::kFS},
         {.name = "top", .site_name = "S", .origin = {0, 20}, .count_x = 10, .count_y = 1, .pitch_x_dbu = 10, .site_width_dbu = 10, .site_height_dbu = 10}};
  return problem;
}

auto makeCell(const std::string& name, Point desired) -> Legalizer::CellRequest
{
  return {.name = name,
          .desired_output = desired,
          .geometry = {.width_dbu = 20,
                       .height_dbu = 10,
                       .input_offset_dbu = {2, 3},
                       .output_offset_dbu = {18, 7},
                       .site_name = "S",
                       .symmetry_x = true,
                       .symmetry_y = true}};
}

auto overlap(const Rect& a, const Rect& b) -> int64_t
{
  const auto x = std::max(0, std::min(a.get_max_x(), b.get_max_x()) - std::max(a.get_min_x(), b.get_min_x()));
  const auto y = std::max(0, std::min(a.get_max_y(), b.get_max_y()) - std::max(a.get_min_y(), b.get_min_y()));
  return static_cast<int64_t>(x) * y;
}

auto footprint(const Legalizer::CellPlacement& cell) -> Rect
{
  return Rect(cell.origin.get_x(), cell.origin.get_y(), cell.origin.get_x() + cell.geometry.width_dbu, cell.origin.get_y() + cell.geometry.height_dbu);
}

TEST(CellLegalizationTest, NetBoundsUseLegalSitesAcrossTheWholeWirelengthPlateau)
{
  auto problem = makeProblem();
  auto cell = makeCell("plateau", {18, 7});
  cell.output_net_bounds = Rect(58, 7, 88, 7);
  problem.cells = {cell};
  const auto output = Legalizer::planCellAnchors(problem);
  ASSERT_TRUE(output.success) << output.failure_reason;
  ASSERT_EQ(output.placements.size(), 1U);
  EXPECT_EQ(output.placements.front().origin, (Point(40, 0)));
  // The reporting field still measures actual displacement from the request.
  EXPECT_EQ(output.total_displacement, 40);
}

TEST(CellLegalizationTest, PreparedSnapshotOwnsRowsAndOccupancyAndSurvivesRejectedProposals)
{
  auto original = makeProblem();
  original.environment.placed_instances
      = {{.name = "soft",
          .cell_master = "MOVABLE",
          .origin = {0, 0},
          .orientation = icts::CellOrientation::kN,
          .bounds = Rect(0, 0, 30, 10),
          .hard_obstacle = false},
         {.name = "macro", .cell_master = "BLOCK", .origin = {80, 0}, .orientation = icts::CellOrientation::kN, .bounds = Rect(80, 0, 100, 30)}};
  original.cells = {makeCell("a", {18, 7}), makeCell("b", {38, 7})};
  const auto expected = Legalizer::planCellAnchors(original);
  ASSERT_TRUE(expected.success);
  Legalizer::CellProblem cached{
      .cells = original.cells, .prepared_environment = Legalizer::prepareCellEnvironment(original.environment), .additional_reserved_rects = {}};
  original.environment.rows.clear();
  original.environment.placed_instances.front().hard_obstacle = true;
  original.environment.reserved_rects = {original.environment.core};
  EXPECT_FALSE(Legalizer::planCellAnchors(original).success);
  cached.additional_reserved_rects = {Rect(0, 0, 100, 30)};
  EXPECT_FALSE(Legalizer::planCellAnchors(cached).success);
  cached.additional_reserved_rects.clear();
  for (int repeat = 0; repeat < 2; ++repeat) {
    const auto actual = Legalizer::planCellAnchors(cached);
    ASSERT_TRUE(actual.success) << actual.failure_reason;
    ASSERT_EQ(actual.placements.size(), expected.placements.size());
    EXPECT_EQ(actual.total_displacement, expected.total_displacement);
    for (std::size_t index = 0U; index < actual.placements.size(); ++index) {
      EXPECT_EQ(actual.placements[index].origin, expected.placements[index].origin);
      EXPECT_EQ(actual.placements[index].orientation, expected.placements[index].orientation);
    }
  }
}

TEST(CellLegalizationTest, PreparedAdditionalReservationsMatchFreshPlanningAndChecking)
{
  auto original = makeProblem();
  original.environment.placed_instances
      = {{.name = "soft",
          .cell_master = "MOVABLE",
          .origin = {20, 0},
          .orientation = icts::CellOrientation::kN,
          .bounds = Rect(20, 0, 50, 20),
          .hard_obstacle = false},
         {.name = "fixed", .cell_master = "FIXED", .origin = {80, 0}, .orientation = icts::CellOrientation::kN, .bounds = Rect(80, 0, 100, 30)}};
  original.environment.blockages = {{.bounds = Rect(0, 0, 60, 10), .max_density = 80}};
  const auto prepared = Legalizer::prepareCellEnvironment(original.environment);
  const Rect reserved(0, 10, 30, 20);
  original.environment.reserved_rects.push_back(reserved);
  for (int x = -7; x < 107; x += 13) {
    for (int y = -7; y < 37; y += 11) {
      original.cells = {makeCell("a", {x, y}), makeCell("b", {x + 10, y})};
      const Legalizer::CellProblem cached{.cells = original.cells, .prepared_environment = prepared, .additional_reserved_rects = {reserved}};
      for (const bool check_only : {false, true}) {
        const auto fresh = check_only ? Legalizer::checkCellAnchors(original) : Legalizer::planCellAnchors(original);
        const auto reused = check_only ? Legalizer::checkCellAnchors(cached) : Legalizer::planCellAnchors(cached);
        ASSERT_EQ(reused.success, fresh.success);
        EXPECT_EQ(reused.failure_reason, fresh.failure_reason);
        EXPECT_EQ(reused.total_displacement, fresh.total_displacement);
        ASSERT_EQ(reused.placements.size(), fresh.placements.size());
        for (std::size_t index = 0U; index < reused.placements.size(); ++index) {
          EXPECT_EQ(reused.placements[index].origin, fresh.placements[index].origin);
          EXPECT_EQ(reused.placements[index].orientation, fresh.placements[index].orientation);
        }
      }
    }
  }
}

TEST(CellLegalizationTest, InvalidPreparedEnvironmentRetainsItsTypedFailure)
{
  auto original = makeProblem();
  original.environment.rows.front().pitch_x_dbu = 0;
  original.cells = {makeCell("a", {18, 7})};
  const auto expected = Legalizer::planCellAnchors(original);
  const Legalizer::CellProblem cached{
      .cells = original.cells, .prepared_environment = Legalizer::prepareCellEnvironment(original.environment), .additional_reserved_rects = {}};
  const auto actual = Legalizer::planCellAnchors(cached);
  EXPECT_FALSE(actual.success);
  EXPECT_EQ(actual.failure_reason, expected.failure_reason);
  EXPECT_TRUE(actual.placements.empty());
}

TEST(CellLegalizationTest, OrdinaryPlacedOccupancyDoesNotForceAnAnchorToADistantRow)
{
  auto problem = makeProblem();
  problem.environment.placed_instances.push_back({.name = "movable",
                                                  .cell_master = "OCCUPANT",
                                                  .origin = {0, 0},
                                                  .orientation = icts::CellOrientation::kN,
                                                  .bounds = Rect(0, 0, 100, 30),
                                                  .hard_obstacle = false});
  problem.cells = {makeCell("anchor", {18, 7})};
  const auto planned = Legalizer::planCellAnchors(problem);
  ASSERT_TRUE(planned.success) << planned.failure_reason;
  EXPECT_EQ(planned.placements.front().origin, (Point(0, 0)));
  problem.environment.placed_instances.front().hard_obstacle = true;
  const auto blocked = Legalizer::planCellAnchors(problem);
  EXPECT_FALSE(blocked.success);
  EXPECT_TRUE(blocked.placements.empty());
}

TEST(CellLegalizationTest, NearbyWhitespaceIsPreferredWithoutMakingOrdinaryOccupancyAHardObstacle)
{
  auto problem = makeProblem();
  problem.environment.placed_instances.push_back({.name = "movable",
                                                  .cell_master = "OCCUPANT",
                                                  .origin = {0, 0},
                                                  .orientation = icts::CellOrientation::kN,
                                                  .bounds = Rect(0, 0, 20, 10),
                                                  .hard_obstacle = false});
  problem.cells = {makeCell("anchor", {18, 7})};
  const auto planned = Legalizer::planCellAnchors(problem);
  ASSERT_TRUE(planned.success) << planned.failure_reason;
  EXPECT_EQ(planned.placements.front().origin, (Point(0, 10)));
}

TEST(CellLegalizationTest, BatchedFootprintChecksMatchIndependentChecksAndKeepHardObstacleFailuresAtomic)
{
  auto problem = makeProblem();
  problem.environment.blockages.push_back({.bounds = Rect(40, 0, 80, 30), .soft = false, .max_density = std::nullopt});
  for (const auto* name : {"first", "second"}) {
    auto cell = makeCell(name, {18, 7});
    cell.required_pose = Legalizer::CellPose({0, 0}, icts::CellOrientation::kN);
    problem.cells.push_back(cell);
  }
  const auto together = Legalizer::checkCellAnchors(problem);
  ASSERT_TRUE(together.success) << together.failure_reason;
  ASSERT_EQ(together.placements.size(), 2U);
  for (std::size_t i = 0U; i < problem.cells.size(); ++i) {
    const auto alone = Legalizer::checkCellAnchors(
        {.environment = problem.environment, .cells = {problem.cells[i]}, .prepared_environment = {}, .additional_reserved_rects = {}});
    ASSERT_TRUE(alone.success) << alone.failure_reason;
    EXPECT_EQ(together.placements[i].origin, alone.placements.front().origin);
  }
  problem.cells.back().required_pose = Legalizer::CellPose({50, 0}, icts::CellOrientation::kN);
  const auto blocked = Legalizer::checkCellAnchors(problem);
  EXPECT_FALSE(blocked.success);
  EXPECT_TRUE(blocked.placements.empty());
}

TEST(CellLegalizationTest, AdjacentNetObjectiveUsesTheSeparateInputAndOutputOffsets)
{
  auto problem = makeProblem();
  auto cell = makeCell("two_nets", {68, 7});
  cell.output_net_bounds = Rect(58, 7, 58, 7);
  cell.input_net_bounds = Rect(52, 3, 52, 3);
  problem.cells = {cell};
  const auto output = Legalizer::planCellAnchors(problem);
  ASSERT_TRUE(output.success) << output.failure_reason;
  EXPECT_EQ(output.placements.front().origin, (Point(50, 0)));
}

TEST(CellLegalizationTest, RequiredPoseRemainsHardWhenAProposalSuppliesNetBounds)
{
  auto problem = makeProblem();
  auto cell = makeCell("fixed_pose", {18, 7});
  cell.output_net_bounds = Rect(58, 7, 88, 7);
  cell.required_pose = Legalizer::CellPose({0, 0}, icts::CellOrientation::kN);
  problem.cells = {cell};
  const auto output = Legalizer::planCellAnchors(problem);
  ASSERT_TRUE(output.success) << output.failure_reason;
  EXPECT_EQ(output.placements.front().origin, (Point(0, 0)));
}

TEST(CellLegalizationTest, RequiredOrientationPreservesFacingWithoutFixingTheOrigin)
{
  auto problem = makeProblem();
  auto cell = makeCell("constrained", {18, 13});
  cell.required_orientation = icts::CellOrientation::kN;
  problem.cells = {cell};
  const auto output = Legalizer::planCellAnchors(problem);
  ASSERT_TRUE(output.success) << output.failure_reason;
  ASSERT_EQ(output.placements.size(), 1U);
  EXPECT_EQ(output.placements[0].orientation, icts::CellOrientation::kN);
  EXPECT_EQ(output.placements[0].origin, (Point(0, 0)));
}

TEST(CellLegalizationTest, ContradictoryPoseAndFacingConstraintsFailWithoutPartialOutput)
{
  auto problem = makeProblem();
  auto cell = makeCell("constrained", {18, 13});
  cell.required_orientation = icts::CellOrientation::kN;
  cell.required_pose = Legalizer::CellPose({0, 10}, icts::CellOrientation::kFS);
  problem.cells = {cell};
  const auto output = Legalizer::planCellAnchors(problem);
  EXPECT_FALSE(output.success);
  EXPECT_TRUE(output.placements.empty());
  EXPECT_EQ(output.failure_reason, "cell_placement_orientation_constraint_conflict:constrained");
}

TEST(CellLegalizationTest, RequiredPoseKeepsExactOriginAndFacingInsteadOfNearestOutput)
{
  auto problem = makeProblem();
  auto cell = makeCell("required", {98, 27});
  cell.required_pose = Legalizer::CellPose({10, 10}, icts::CellOrientation::kFS);
  problem.cells = {cell};
  const auto output = Legalizer::planCellAnchors(problem);
  ASSERT_TRUE(output.success) << output.failure_reason;
  ASSERT_EQ(output.placements.size(), 1U);
  EXPECT_EQ(output.placements[0].origin, (Point(10, 10)));
  EXPECT_EQ(output.placements[0].orientation, icts::CellOrientation::kFS);
  EXPECT_EQ(output.placements[0].geometry.input_offset_dbu, (Point(2, 7)));
  EXPECT_EQ(output.placements[0].geometry.output_offset_dbu, (Point(18, 3)));
  EXPECT_EQ(output.total_displacement, std::abs((10 + 18) - 98) + std::abs((10 + 3) - 27));
}

TEST(CellLegalizationTest, RequiredPoseDoesNotSnapAnOffGridOriginIntoSuccess)
{
  auto problem = makeProblem();
  auto cell = makeCell("required", {21, 7});
  cell.required_pose = Legalizer::CellPose({3, 0}, icts::CellOrientation::kN);
  problem.cells = {cell};
  const auto output = Legalizer::planCellAnchors(problem);
  EXPECT_FALSE(output.success);
  EXPECT_TRUE(output.placements.empty());
}

TEST(CellLegalizationTest, RequiredPoseCannotSwitchAnUnsupportedFacingIntoSuccess)
{
  auto problem = makeProblem();
  auto cell = makeCell("required", {28, 13});
  cell.geometry.symmetry_x = false;
  cell.required_pose = Legalizer::CellPose({10, 10}, icts::CellOrientation::kFS);
  problem.cells = {cell};
  const auto output = Legalizer::planCellAnchors(problem);
  EXPECT_FALSE(output.success);
  EXPECT_TRUE(output.placements.empty());
}

TEST(CellLegalizationTest, RequiredCellsReserveTheirSitesBeforeLargerMovableRequests)
{
  auto problem = makeProblem();
  problem.environment.rows.resize(1);
  problem.environment.rows[0].count_x = 3;
  problem.environment.core = Rect(0, 0, 30, 10);
  auto movable = makeCell("movable", {18, 7});
  auto required = makeCell("required", {8, 7});
  required.geometry.width_dbu = 10;
  required.geometry.output_offset_dbu = {8, 7};
  required.required_pose = Legalizer::CellPose({0, 0}, icts::CellOrientation::kN);
  problem.cells = {movable, required};
  const auto output = Legalizer::planCellAnchors(problem);
  ASSERT_TRUE(output.success) << output.failure_reason;
  ASSERT_EQ(output.placements.size(), 2U);
  EXPECT_EQ(output.placements[0].origin, (Point(10, 0)));
  EXPECT_EQ(output.placements[1].origin, (Point(0, 0)));
}

TEST(CellLegalizationTest, RequiredPoseConflictDoesNotPublishAPartialPlacementOrMoveAnObstacle)
{
  auto problem = makeProblem();
  problem.environment.placed_instances
      = {{.name = "original", .cell_master = "ORIGINAL", .origin = {20, 0}, .orientation = icts::CellOrientation::kN, .bounds = Rect(20, 0, 40, 10)}};
  auto first = makeCell("first", {18, 7});
  auto blocked = makeCell("blocked", {58, 7});
  first.required_pose = Legalizer::CellPose({0, 0}, icts::CellOrientation::kN);
  blocked.required_pose = Legalizer::CellPose({20, 0}, icts::CellOrientation::kN);
  problem.cells = {first, blocked};
  const auto output = Legalizer::planCellAnchors(problem);
  EXPECT_FALSE(output.success);
  EXPECT_TRUE(output.placements.empty());
  EXPECT_EQ(problem.environment.placed_instances[0].bounds, (Rect(20, 0, 40, 10)));
}

TEST(CellLegalizationTest, RequiredPoseRejectsAnUnavailableOrientation)
{
  auto problem = makeProblem();
  auto cell = makeCell("required", {18, 7});
  cell.required_pose = Legalizer::CellPose({0, 0}, std::nullopt);
  problem.cells = {cell};
  const auto output = Legalizer::planCellAnchors(problem);
  EXPECT_FALSE(output.success);
  EXPECT_TRUE(output.placements.empty());
  EXPECT_EQ(output.failure_reason, "cell_placement_required_pose_invalid:required");
}

TEST(CellLegalizationTest, AlignsFootprintsAndPinsWithoutMovingFixedObjects)
{
  auto problem = makeProblem();
  problem.environment.placed_instances = {{.name = "fixed", .cell_master = {}, .origin = {0, 0}, .bounds = Rect(30, 10, 60, 20)}};
  problem.environment.reserved_rects = {Rect(0, 20, 40, 30)};
  problem.cells = {makeCell("a", {48, 13}), makeCell("b", {48, 13}), makeCell("c", {68, 27})};
  const auto before = problem.environment.placed_instances[0].bounds;
  const auto output = Legalizer::planCellAnchors(problem);
  ASSERT_TRUE(output.success) << output.failure_reason;
  ASSERT_EQ(output.placements.size(), problem.cells.size());
  int64_t displacement = 0;
  for (std::size_t i = 0; i < output.placements.size(); ++i) {
    const auto& placed = output.placements[i];
    const auto bounds = footprint(placed);
    EXPECT_EQ(placed.origin.get_x() % 10, 0);
    EXPECT_EQ(placed.origin.get_y() % 10, 0);
    EXPECT_TRUE(problem.environment.core.contains(bounds.get_lower_left()));
    EXPECT_TRUE(problem.environment.core.contains(bounds.get_upper_right()));
    EXPECT_EQ(placed.orientation, placed.origin.get_y() == 10 ? icts::CellOrientation::kFS : icts::CellOrientation::kN);
    for (const auto& fixed : problem.environment.placed_instances) {
      EXPECT_EQ(overlap(bounds, fixed.bounds), 0);
    }
    for (const auto& fixed : problem.environment.reserved_rects) {
      EXPECT_EQ(overlap(bounds, fixed), 0);
    }
    for (std::size_t j = 0; j < i; ++j) {
      EXPECT_EQ(overlap(bounds, footprint(output.placements[j])), 0);
    }
    displacement
        += std::abs(static_cast<int64_t>(placed.origin.get_x()) + placed.geometry.output_offset_dbu.get_x() - problem.cells[i].desired_output.get_x())
           + std::abs(static_cast<int64_t>(placed.origin.get_y()) + placed.geometry.output_offset_dbu.get_y() - problem.cells[i].desired_output.get_y());
  }
  EXPECT_EQ(output.total_displacement, displacement);
  EXPECT_EQ(problem.environment.placed_instances[0].bounds, before);
}

TEST(CellLegalizationTest, AllowsAbutmentAndPublishesNoPartialFailure)
{
  auto problem = makeProblem();
  problem.environment.rows.resize(1);
  problem.environment.core = Rect(0, 0, 60, 10);
  problem.environment.rows[0].count_x = 6;
  problem.environment.placed_instances = {{.name = "fixed", .cell_master = {}, .origin = {0, 0}, .bounds = Rect(0, 0, 20, 10)}};
  problem.cells = {makeCell("a", {38, 7}), makeCell("b", {58, 7})};
  const auto output = Legalizer::planCellAnchors(problem);
  ASSERT_TRUE(output.success) << output.failure_reason;
  EXPECT_EQ(output.placements[0].origin.get_x(), 20);
  EXPECT_EQ(output.placements[1].origin.get_x(), 40);
  EXPECT_EQ(output.total_displacement, 0);
  problem.cells.push_back(makeCell("c", {18, 7}));
  const auto failure = Legalizer::planCellAnchors(problem);
  EXPECT_FALSE(failure.success);
  EXPECT_TRUE(failure.placements.empty());
  EXPECT_FALSE(failure.failure_reason.empty());
}

TEST(CellLegalizationTest, KeepsDeclaredPartialDensityAndFindsAnotherOriginInTheSameFreeBlock)
{
  auto problem = makeProblem();
  problem.environment.rows.resize(1);
  problem.environment.core = Rect(0, 0, 100, 10);
  problem.environment.blockages = {{.bounds = Rect(0, 0, 60, 10), .max_density = 50}};
  auto a = makeCell("a", {0, 0});
  auto b = makeCell("b", {20, 0});
  a.geometry.output_offset_dbu = {0, 0};
  b.geometry.output_offset_dbu = {0, 0};
  problem.cells = {a, b};
  const auto output = Legalizer::planCellAnchors(problem);
  ASSERT_TRUE(output.success) << output.failure_reason;
  EXPECT_EQ(output.placements[0].origin.get_x(), 0);
  EXPECT_EQ(output.placements[1].origin.get_x(), 50);
  EXPECT_EQ(overlap(footprint(output.placements[0]), Rect(0, 0, 60, 10)) + overlap(footprint(output.placements[1]), Rect(0, 0, 60, 10)), 300);
  EXPECT_EQ(output.total_displacement, 30);
}

TEST(CellLegalizationTest, DistinguishesSoftRefinementFromHardBlockage)
{
  auto problem = makeProblem();
  problem.cells = {makeCell("a", {18, 7})};
  problem.environment.blockages = {{.bounds = problem.environment.core, .soft = true, .max_density = std::nullopt}};
  const auto soft = Legalizer::planCellAnchors(problem);
  ASSERT_TRUE(soft.success);
  EXPECT_EQ(soft.total_displacement, 0);
  problem.environment.blockages[0].soft = false;
  const auto hard = Legalizer::planCellAnchors(problem);
  EXPECT_FALSE(hard.success);
  EXPECT_TRUE(hard.placements.empty());
  problem.environment.blockages[0].max_density = std::numeric_limits<double>::quiet_NaN();
  EXPECT_FALSE(Legalizer::planCellAnchors(problem).success);
}

TEST(CellLegalizationTest, RespectsSiteSymmetryRowHeightAndNoncontiguousSitePatterns)
{
  auto problem = makeProblem();
  problem.environment.rows = {problem.environment.rows[1]};
  auto cell = makeCell("a", {18, 13});
  cell.geometry.symmetry_x = false;
  cell.geometry.symmetry_y = false;
  problem.cells = {cell};
  EXPECT_FALSE(Legalizer::planCellAnchors(problem).success);
  problem.cells[0].geometry.symmetry_x = true;
  EXPECT_TRUE(Legalizer::planCellAnchors(problem).success);
  problem.cells[0].geometry.height_dbu = 20;
  EXPECT_FALSE(Legalizer::planCellAnchors(problem).success);
  problem.cells[0].geometry.height_dbu = 10;
  problem.cells[0].geometry.site_name = "another_site";
  EXPECT_FALSE(Legalizer::planCellAnchors(problem).success);
  problem.cells[0].geometry.site_name = "S";
  problem.environment.rows[0].pitch_x_dbu = 20;
  EXPECT_FALSE(Legalizer::planCellAnchors(problem).success);
  problem.cells[0].geometry.width_dbu = 10;
  problem.cells[0].geometry.output_offset_dbu = {8, 7};
  EXPECT_TRUE(Legalizer::planCellAnchors(problem).success);
}

TEST(CellLegalizationTest, ClosestSingleCellMatchesExhaustiveLegalSiteOracle)
{
  auto problem = makeProblem();
  problem.environment.placed_instances = {{.name = "fixed0", .cell_master = {}, .origin = {0, 0}, .bounds = Rect(20, 0, 40, 10)},
                                          {.name = "fixed1", .cell_master = {}, .origin = {0, 0}, .bounds = Rect(30, 10, 60, 20)}};
  problem.environment.reserved_rects = {Rect(0, 20, 30, 30)};
  problem.environment.blockages = {{.bounds = Rect(60, 0, 100, 30), .max_density = 10}};
  for (int x = -7; x < 107; x += 7) {
    for (int y = -7; y < 37; y += 5) {
      problem.cells = {makeCell("probe", {x, y})};
      int64_t optimum = std::numeric_limits<int64_t>::max();
      for (const auto& row : problem.environment.rows) {
        const auto shape = icts::OrientClockCellGeometry(problem.cells[0].geometry, row.orientation);
        if (!shape.has_value()) {
          FAIL() << "Expected oriented clock cell geometry.";
        }
        for (int slot = 0; slot < row.count_x; ++slot) {
          const Point origin(row.origin.get_x() + slot * row.pitch_x_dbu, row.origin.get_y());
          const Rect cell(origin.get_x(), origin.get_y(), origin.get_x() + shape->width_dbu, origin.get_y() + shape->height_dbu);
          bool legal = problem.environment.core.contains(cell.get_lower_left()) && problem.environment.core.contains(cell.get_upper_right());
          for (const auto& fixed : problem.environment.placed_instances) {
            legal = legal && overlap(cell, fixed.bounds) == 0;
          }
          for (const auto& fixed : problem.environment.reserved_rects) {
            legal = legal && overlap(cell, fixed) == 0;
          }
          const auto& partial = problem.environment.blockages[0];
          int64_t used = 0;
          for (const auto& fixed : problem.environment.placed_instances) {
            used += overlap(fixed.bounds, partial.bounds);
          }
          legal = legal && (used + overlap(cell, partial.bounds)) * 100 <= overlap(partial.bounds, partial.bounds) * 10;
          if (legal) {
            const int64_t distance
                = std::abs(origin.get_x() + shape->output_offset_dbu.get_x() - x) + std::abs(origin.get_y() + shape->output_offset_dbu.get_y() - y);
            optimum = std::min(optimum, distance);
          }
        }
      }
      const auto actual = Legalizer::planCellAnchors(problem);
      ASSERT_TRUE(actual.success) << actual.failure_reason << " desired=" << x << "," << y;
      EXPECT_EQ(actual.total_displacement, optimum) << " desired=" << x << "," << y;
    }
  }
}

TEST(CellLegalizationTest, RejectsMalformedInputsAndDuplicateIdentitiesWithoutPartialOutput)
{
  auto problem = makeProblem();
  problem.cells = {makeCell("same", {18, 7}), makeCell("same", {38, 7})};
  auto output = Legalizer::planCellAnchors(problem);
  EXPECT_FALSE(output.success);
  EXPECT_TRUE(output.placements.empty());
  problem.cells.resize(1);
  problem.environment.rows[0].pitch_x_dbu = 0;
  EXPECT_FALSE(Legalizer::planCellAnchors(problem).success);
  problem.environment.rows[0].pitch_x_dbu = 10;
  problem.environment.reserved_rects = {Rect(20, 0, 20, 10)};
  EXPECT_FALSE(Legalizer::planCellAnchors(problem).success);
  problem.environment.reserved_rects.clear();
  problem.cells[0].geometry.site_name.clear();
  EXPECT_FALSE(Legalizer::planCellAnchors(problem).success);
}

TEST(CellLegalizationTest, RespectsAllowedRegionRectUnionIncludingLShapedAndRejectsOutOfBounds)
{
  auto problem = makeProblem();
  // Single rectangle restriction shifts desired cell into [40, 80] x [10, 20].
  auto single = makeCell("single_fence", {18, 7});
  single.allowed_region_rects = {Rect(40, 10, 80, 20)};
  problem.cells = {single};
  const auto single_out = Legalizer::planCellAnchors(problem);
  ASSERT_TRUE(single_out.success) << single_out.failure_reason;
  ASSERT_EQ(single_out.placements.size(), 1U);
  EXPECT_TRUE(icts::RectContainedInRectUnion(footprint(single_out.placements.front()), single.allowed_region_rects));

  // L-shaped region: bottom/middle allow [20, 60] while y=20 only permits [20, 40].
  // With y=[0, 20) occupied, desired={90, 27} on y=20 must clamp inside [20, 40] x [20, 30].
  auto l_problem = makeProblem();
  l_problem.environment.placed_instances = {{.name = "lower_occ", .cell_master = {}, .origin = {0, 0}, .bounds = Rect(0, 0, 100, 20)}};
  auto l_shaped = makeCell("l_fence", {90, 27});
  l_shaped.allowed_region_rects = {Rect(20, 0, 60, 20), Rect(20, 20, 40, 30)};
  l_problem.cells = {l_shaped};
  const auto l_out = Legalizer::planCellAnchors(l_problem);
  ASSERT_TRUE(l_out.success) << l_out.failure_reason;
  ASSERT_EQ(l_out.placements.size(), 1U);
  EXPECT_EQ(l_out.placements.front().origin, (Point(20, 20)));
  EXPECT_TRUE(icts::RectContainedInRectUnion(footprint(l_out.placements.front()), l_shaped.allowed_region_rects));

  // Verify unconstrained desired={50, 27} can also still choose {40, 10} inside the lower arm [20, 60] x [0, 20].
  auto l_lower = makeCell("l_fence_lower", {65, 13});
  l_lower.allowed_region_rects = l_shaped.allowed_region_rects;
  problem.cells = {l_lower};
  const auto l_lower_out = Legalizer::planCellAnchors(problem);
  ASSERT_TRUE(l_lower_out.success) << l_lower_out.failure_reason;
  EXPECT_EQ(l_lower_out.placements.front().origin, (Point(40, 10)));
  EXPECT_TRUE(icts::RectContainedInRectUnion(footprint(l_lower_out.placements.front()), l_lower.allowed_region_rects));

  // Narrow allowed region smaller than cell width cannot fit any site.
  auto narrow = makeCell("narrow_fence", {48, 17});
  narrow.allowed_region_rects = {Rect(35, 10, 45, 20)};
  problem.cells = {narrow};
  EXPECT_FALSE(Legalizer::planCellAnchors(problem).success);

  // Degenerate allowed region fails input validation cleanly.
  auto invalid = makeCell("invalid_fence", {28, 17});
  invalid.allowed_region_rects = {Rect(20, 10, 20, 20)};
  problem.cells = {invalid};
  EXPECT_FALSE(Legalizer::planCellAnchors(problem).success);
}

}  // namespace
}  // namespace icts_test

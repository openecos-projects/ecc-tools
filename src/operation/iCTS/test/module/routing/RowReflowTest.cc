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
 * @file RowReflowTest.cc
 * @brief Fixed-insertion reflow against a bounded exhaustive placement oracle.
 */
#include <gtest/gtest.h>

#include <algorithm>
#include <cstdlib>
#include <functional>
#include <limits>
#include <numeric>
#include <optional>
#include <string>
#include <vector>

#include "routing/legalization/LocalLegalization.hh"

namespace icts_test {
namespace {
using Legalizer = icts::LocalLegalization;

auto problem(int sites, int insertion, int width) -> Legalizer::RowReflowProblem
{
  Legalizer::RowReflowProblem result;
  result.row = {
      .name = "row", .site_name = "core", .origin = {100, 50}, .count_x = sites, .count_y = 1, .pitch_x_dbu = 10, .site_width_dbu = 10, .site_height_dbu = 20};
  result.inserted_name = "new";
  result.inserted_bounds = {100 + insertion * 10, 50, 100 + (insertion + width) * 10, 70};
  return result;
}

auto add(Legalizer::RowReflowProblem& input, const std::string& name, int site, int width, bool movable) -> void
{
  input.cells.push_back({.name = name, .bounds = {100 + site * 10, 50, 100 + (site + width) * 10, 70}, .movable = movable});
}

auto oracle(const Legalizer::RowReflowProblem& input, std::optional<int> limit = std::nullopt) -> std::optional<int64_t>
{
  const auto& row = input.row;
  std::vector<std::size_t> order(input.cells.size());
  std::iota(order.begin(), order.end(), std::size_t{0});
  std::ranges::sort(order, [&](auto left, auto right) -> bool { return input.cells[left].bounds.get_min_x() < input.cells[right].bounds.get_min_x(); });
  std::optional<int64_t> best;
  std::function<void(std::size_t, int, int64_t)> visit;
  visit = [&](std::size_t slot, int first_site, int64_t cost) -> void {
    if (slot == order.size()) {
      if (!best || cost < *best) {
        best = cost;
      }
      return;
    }
    const auto& cell = input.cells[order[slot]];
    const auto width = (cell.bounds.get_max_x() - cell.bounds.get_min_x()) / row.pitch_x_dbu;
    for (int site = first_site; site + width <= row.count_x; ++site) {
      const auto x = row.origin.get_x() + site * row.pitch_x_dbu;
      if ((!cell.movable && x != cell.bounds.get_min_x()) || (limit && std::abs(x - cell.bounds.get_min_x()) > *limit)) {
        continue;
      }
      if (x < input.inserted_bounds.get_max_x() && x + width * row.pitch_x_dbu > input.inserted_bounds.get_min_x()) {
        continue;
      }
      visit(slot + 1U, site + width, cost + std::abs(static_cast<int64_t>(x) - cell.bounds.get_min_x()));
    }
  };
  visit(0U, 0, 0);
  return best;
}

auto check(const Legalizer::RowReflowProblem& input, const Legalizer::RowReflowOutput& output) -> void
{
  const auto expected = oracle(input);
  ASSERT_EQ(output.success, expected.has_value());
  if (!expected) {
    EXPECT_TRUE(output.original_origins.empty());
    EXPECT_FALSE(output.failure_reason.empty());
    return;
  }
  ASSERT_EQ(output.original_origins.size(), input.cells.size());
  EXPECT_EQ(output.total_displacement, *expected);
  EXPECT_EQ(output.inserted_origin, input.inserted_bounds.get_lower_left());
  int64_t measured = 0;
  for (std::size_t i = 0U; i < input.cells.size(); ++i) {
    const auto width = input.cells[i].bounds.get_max_x() - input.cells[i].bounds.get_min_x();
    const auto x = output.original_origins[i].get_x();
    EXPECT_EQ(output.original_origins[i].get_y(), input.row.origin.get_y());
    EXPECT_EQ((x - input.row.origin.get_x()) % input.row.pitch_x_dbu, 0);
    EXPECT_GE(x, input.row.origin.get_x());
    EXPECT_LE(x + width, input.row.origin.get_x() + input.row.count_x * input.row.pitch_x_dbu);
    EXPECT_TRUE(x + width <= input.inserted_bounds.get_min_x() || x >= input.inserted_bounds.get_max_x());
    if (!input.cells[i].movable) {
      EXPECT_EQ(x, input.cells[i].bounds.get_min_x());
    }
    measured += std::abs(static_cast<int64_t>(x) - input.cells[i].bounds.get_min_x());
    for (std::size_t j = 0U; j < i; ++j) {
      const auto wj = input.cells[j].bounds.get_max_x() - input.cells[j].bounds.get_min_x();
      const auto xj = output.original_origins[j].get_x();
      EXPECT_TRUE(x + width <= xj || xj + wj <= x);
      EXPECT_EQ(input.cells[i].bounds.get_min_x() < input.cells[j].bounds.get_min_x(), x < xj);
    }
  }
  EXPECT_EQ(measured, output.total_displacement);
}

TEST(RowReflowTest, FixedInsertionMatchesExhaustiveOracleForSmallRows)
{
  std::size_t checked = 0U;
  for (int sites = 1; sites <= 7; ++sites) {
    std::vector<Legalizer::RowReflowProblem> layouts;
    layouts.push_back(problem(sites, 0, 1));
    for (int wa = 1; wa <= 2; ++wa) {
      for (int xa = 0; xa + wa <= sites; ++xa) {
        for (int mask = 0; mask < 2; ++mask) {
          auto one = problem(sites, 0, 1);
          add(one, "a", xa, wa, mask != 0);
          layouts.push_back(one);
        }
        for (int wb = 1; wb <= 2; ++wb) {
          for (int xb = xa + wa; xb + wb <= sites; ++xb) {
            for (int mask = 0; mask < 4; ++mask) {
              auto two = problem(sites, 0, 1);
              add(two, "a", xa, wa, (mask & 1) != 0);
              add(two, "b", xb, wb, (mask & 2) != 0);
              layouts.push_back(two);
            }
          }
        }
      }
    }
    for (auto layout : layouts) {
      for (int width = 1; width <= 3 && width <= sites; ++width) {
        for (int x = 0; x + width <= sites; ++x) {
          layout.inserted_bounds = {100 + x * 10, 50, 100 + (x + width) * 10, 70};
          const auto before = layout.cells;
          check(layout, Legalizer::reflowRow(layout));
          for (std::size_t i = 0U; i < before.size(); ++i) {
            EXPECT_EQ(layout.cells[i].bounds, before[i].bounds);
            EXPECT_EQ(layout.cells[i].movable, before[i].movable);
          }
          ++checked;
        }
      }
    }
  }
  EXPECT_GT(checked, 1000U);
}

TEST(RowReflowTest, NearestBoundedSlotMatchesExhaustiveSiteAndDisplacementSearch)
{
  for (int mask = 0; mask < 8; ++mask) {
    for (int width = 1; width <= 4; ++width) {
      for (int target = 0; target + width <= 12; ++target) {
        auto input = problem(12, target, width);
        add(input, "wide", 4, 4, mask & 1);
        add(input, "first", 1, 2, mask & 2);
        add(input, "last", 9, 2, mask & 4);
        std::optional<std::pair<int, int64_t>> best;
        for (int start = 0; start + width <= 12; ++start) {
          auto at = input;
          at.inserted_bounds = problem(12, start, width).inserted_bounds;
          if (const auto cost = oracle(at, width * 10)) {
            const auto key = std::pair{std::abs(start - target) * 10, *cost};
            if (!best || key < *best)
              best = key;
          }
        }
        const auto actual = Legalizer::reflowRow(input, Legalizer::RowInsertion::kNearestBounded);
        ASSERT_EQ(actual.success, best.has_value());
        if (!best) {
          EXPECT_TRUE(actual.original_origins.empty());
          continue;
        }
        EXPECT_EQ(std::abs(actual.inserted_origin.get_x() - input.inserted_bounds.get_min_x()), best->first);
        EXPECT_EQ(actual.total_displacement, best->second);
        ASSERT_EQ(actual.original_origins.size(), input.cells.size());
        for (std::size_t i = 0; i < input.cells.size(); ++i) {
          const auto dx = actual.original_origins[i].get_x() - input.cells[i].bounds.get_min_x();
          EXPECT_LE(std::abs(dx), input.cells[i].movable ? width * 10 : 0);
        }
      }
    }
  }
}

TEST(RowReflowTest, CascadedMovesPreserveFixedAnchorsAndInputOrder)
{
  auto input = problem(12, 2, 2);
  add(input, "right", 10, 2, false);
  add(input, "c", 6, 2, true);
  add(input, "b", 4, 2, true);
  add(input, "a", 2, 2, true);
  add(input, "left", 0, 1, false);
  const auto output = Legalizer::reflowRow(input);
  check(input, output);
  ASSERT_TRUE(output.success);
  EXPECT_EQ(output.total_displacement, 60);
  EXPECT_EQ(output.original_origins[0].get_x(), 200);
  EXPECT_EQ(output.original_origins[1].get_x(), 180);
  EXPECT_EQ(output.original_origins[2].get_x(), 160);
  EXPECT_EQ(output.original_origins[3].get_x(), 140);
  EXPECT_EQ(output.original_origins[4].get_x(), 100);
}

TEST(RowReflowTest, EqualCostRanksAreStableAndNoSpacePublishesNoPartialMoves)
{
  auto input = problem(5, 2, 1);
  add(input, "a", 2, 1, true);
  const auto first = Legalizer::reflowRow(input);
  const auto second = Legalizer::reflowRow(input);
  check(input, first);
  ASSERT_TRUE(first.success);
  EXPECT_EQ(first.original_origins, second.original_origins);
  EXPECT_EQ(first.original_origins.front().get_x(), 130);
  auto full = problem(4, 1, 1);
  add(full, "a", 0, 2, true);
  add(full, "b", 2, 2, true);
  check(full, Legalizer::reflowRow(full));
}

TEST(RowReflowTest, MalformedRowsCellsAndOffSiteInsertionAreTypedFailures)
{
  auto input = problem(5, 2, 1);
  const auto fails = [](const auto& value) -> void {
    const auto result = Legalizer::reflowRow(value);
    EXPECT_FALSE(result.success);
    EXPECT_TRUE(result.original_origins.empty());
    EXPECT_FALSE(result.failure_reason.empty());
  };
  auto bad = input;
  bad.row.count_y = 2;
  fails(bad);
  bad = input;
  bad.row.pitch_x_dbu = 11;
  fails(bad);
  bad = input;
  bad.inserted_bounds = {121, 50, 131, 70};
  fails(bad);
  bad = input;
  add(bad, "a", 1, 2, true);
  add(bad, "b", 2, 1, true);
  fails(bad);
  bad = input;
  add(bad, "new", 0, 1, false);
  fails(bad);
}

TEST(RowReflowTest, RealOriginMayBeNegativeAndAuthorityIsNotInferred)
{
  auto input = problem(5, 1, 1);
  input.row.origin = {-30, -20};
  input.inserted_bounds = {-20, -20, -10, 0};
  input.cells = {{.name = "fixed", .bounds = {-20, -20, -10, 0}, .movable = false}};
  const auto denied = Legalizer::reflowRow(input);
  EXPECT_FALSE(denied.success);
  input.cells.front().movable = true;
  const auto moved = Legalizer::reflowRow(input);
  ASSERT_TRUE(moved.success);
  EXPECT_EQ(moved.total_displacement, 10);
  EXPECT_EQ(moved.original_origins.front().get_x(), -10);
}

}  // namespace
}  // namespace icts_test

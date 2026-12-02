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
 * @file RowReflow.cc
 * @brief Exact fixed-insertion L1 reflow in one initially legal row.
 */

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <limits>
#include <numeric>
#include <optional>
#include <set>
#include <utility>
#include <vector>

#include "LocalLegalization.hh"

namespace icts {

auto LocalLegalization::reflowRow(const RowReflowProblem& problem) -> RowReflowOutput
{
  const auto reject = [](const char* reason) -> RowReflowOutput { return {.failure_reason = reason, .original_origins = {}}; };
  const auto& row = problem.row;
  const auto pitch = static_cast<int64_t>(row.pitch_x_dbu);
  const auto begin = static_cast<int64_t>(row.origin.get_x());
  const auto bottom = static_cast<int64_t>(row.origin.get_y());
  const auto end = begin + static_cast<int64_t>(row.count_x) * pitch;
  const auto top = bottom + row.site_height_dbu;
  if (row.name.empty() || row.site_name.empty() || row.count_x <= 0 || row.count_y != 1 || pitch <= 0 || row.site_width_dbu != pitch || row.site_height_dbu <= 0
      || end > std::numeric_limits<int>::max() || top > std::numeric_limits<int>::max()) {
    return reject("row_reflow_row_geometry_unavailable");
  }
  const auto interval = [&](const RectType& bounds) -> std::optional<std::pair<int64_t, int64_t>> {
    const auto x = static_cast<int64_t>(bounds.get_min_x());
    const auto width = static_cast<int64_t>(bounds.get_max_x()) - x;
    if (bounds.get_min_y() != bottom || bounds.get_max_y() != top || x < begin || bounds.get_max_x() > end || width <= 0 || (x - begin) % pitch != 0
        || width % pitch != 0) {
      return std::nullopt;
    }
    return std::pair{(x - begin) / pitch, width / pitch};
  };
  const auto inserted = interval(problem.inserted_bounds);
  if (problem.inserted_name.empty() || !inserted.has_value()) {
    return reject("row_reflow_insertion_unavailable");
  }
  std::set<std::string> names{problem.inserted_name};
  std::vector<int64_t> original;
  std::vector<int64_t> widths;
  for (const auto& cell : problem.cells) {
    const auto span = interval(cell.bounds);
    if (cell.name.empty() || !names.insert(cell.name).second || !span.has_value()) {
      return reject("row_reflow_cell_invalid");
    }
    original.push_back(span->first);
    widths.push_back(span->second);
  }
  std::vector<std::size_t> order(problem.cells.size());
  std::iota(order.begin(), order.end(), std::size_t{0});
  std::ranges::sort(order, [&](std::size_t left, std::size_t right) -> bool { return original[left] < original[right]; });
  for (std::size_t slot = 1U; slot < order.size(); ++slot) {
    if (original[order[slot - 1U]] + widths[order[slot - 1U]] > original[order[slot]]) {
      return reject("row_reflow_initial_overlap");
    }
  }
  const auto insertion_begin = inserted->first;
  const auto insertion_end = inserted->first + inserted->second;
  std::size_t first_rank = 0U;
  while (first_rank < order.size() && original[order[first_rank]] + widths[order[first_rank]] <= insertion_begin) {
    ++first_rank;
  }
  std::size_t last_rank = order.size();
  while (last_rank > first_rank && original[order[last_rank - 1U]] >= insertion_end) {
    --last_rank;
  }
  // Assigning an already disjoint left cell to the right (or vice versa) can
  // only add displacement. Only ranks induced by overlapping input cells remain.
  std::optional<int64_t> best_cost;
  std::vector<int64_t> best;
  bool overflow = false;
  for (std::size_t rank = first_rank; rank <= last_rank; ++rank) {
    auto candidate = original;
    auto boundary = insertion_begin;
    bool feasible = true;
    for (std::size_t slot = rank; slot > 0U; --slot) {
      const auto index = order[slot - 1U];
      const auto x = std::min(original[index], boundary - widths[index]);
      if (x < 0 || (!problem.cells[index].movable && x != original[index])) {
        feasible = false;
        break;
      }
      candidate[index] = x;
      boundary = x;
    }
    boundary = insertion_end;
    for (std::size_t slot = rank; feasible && slot < order.size(); ++slot) {
      const auto index = order[slot];
      const auto x = std::max(original[index], boundary);
      if (x > static_cast<int64_t>(row.count_x) - widths[index] || (!problem.cells[index].movable && x != original[index])) {
        feasible = false;
        break;
      }
      candidate[index] = x;
      boundary = x + widths[index];
    }
    if (!feasible) {
      continue;
    }
    int64_t cost = 0;
    for (std::size_t index = 0U; index < candidate.size(); ++index) {
      const auto distance = std::abs(candidate[index] - original[index]) * pitch;
      if (cost > std::numeric_limits<int64_t>::max() - distance) {
        overflow = true;
        feasible = false;
        break;
      }
      cost += distance;
    }
    if (feasible && (!best_cost.has_value() || cost < *best_cost)) {
      best = std::move(candidate);
      best_cost = cost;
    }
  }
  if (!best_cost.has_value()) {
    return reject(overflow ? "row_reflow_displacement_overflow" : "row_reflow_no_feasible_rank");
  }
  RowReflowOutput result{.success = true,
                         .failure_reason = {},
                         .original_origins = {},
                         .inserted_origin = problem.inserted_bounds.get_lower_left(),
                         .total_displacement = *best_cost};
  for (const auto x : best) {
    result.original_origins.emplace_back(static_cast<int>(begin + x * pitch), row.origin.get_y());
  }
  return result;
}

}  // namespace icts

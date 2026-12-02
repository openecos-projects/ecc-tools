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
 * @file CellLegalization.cc
 * @brief CTS anchor planning against hard obstacles on actual row/site intervals.
 */
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <limits>
#include <map>
#include <memory>
#include <numeric>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "LocalLegalization.hh"
#include "design/CellPlacement.hh"

namespace icts {
namespace {
using Coord = int64_t;

struct RowBand
{
  const PlacementRow* row = nullptr;
  int y = 0;
  int height = 0;
  int site_width = 0;
  std::map<int, int> free_intervals;  // Half-open physical x intervals, not grid indices.
  const std::map<int, int>* whitespace_intervals = nullptr;
};

struct DensityLimit
{
  Rect<int> bounds;
  long double area_limit = 0;
  long double used_area = 0;
};

auto AreaOverlap(const Rect<int>& a, const Rect<int>& b) -> long double
{
  const Coord x = static_cast<Coord>(std::min(a.get_max_x(), b.get_max_x())) - std::max(a.get_min_x(), b.get_min_x());
  const Coord y = static_cast<Coord>(std::min(a.get_max_y(), b.get_max_y())) - std::max(a.get_min_y(), b.get_min_y());
  return x > 0 && y > 0 ? static_cast<long double>(x) * y : 0;
}

auto FloorDiv(Coord value, Coord divisor) -> Coord
{
  return value / divisor - (value % divisor < 0 ? 1 : 0);
}

auto RemoveInterval(std::map<int, int>& intervals, int lo, int hi) -> void
{
  auto iter = intervals.upper_bound(lo);
  if (iter != intervals.begin()) {
    --iter;
  }
  while (iter != intervals.end() && iter->first < hi) {
    const auto [begin, end] = *iter;
    if (end <= lo) {
      ++iter;
      continue;
    }
    iter = intervals.erase(iter);
    if (begin < lo) {
      intervals.emplace(begin, lo);
    }
    if (end > hi) {
      intervals.emplace(hi, end);
      break;
    }
  }
}

// Row y bounds are indexed once. A footprint only visits potentially intersecting
// row bands, including overlapping/multi-pattern rows, rather than the whole die.
auto Reserve(std::vector<RowBand>& bands, const std::vector<int>& prefix_max_y, const Rect<int>& rect, bool occupancy_only = false,
             std::vector<std::map<int, int>>* whitespace = nullptr) -> void
{
  const auto first = std::ranges::upper_bound(prefix_max_y, rect.get_min_y());
  for (auto index = static_cast<std::size_t>(first - prefix_max_y.begin()); index < bands.size() && bands[index].y < rect.get_max_y(); ++index) {
    auto& band = bands[index];
    if (static_cast<Coord>(band.y) + band.height > rect.get_min_y()) {
      if (!occupancy_only)
        RemoveInterval(band.free_intervals, rect.get_min_x(), rect.get_max_x());
      if (whitespace != nullptr)
        RemoveInterval((*whitespace)[index], rect.get_min_x(), rect.get_max_x());
    }
  }
}

// Partial density reduces the allowed origin intervals analytically. It must not
// discard a whole free block just because its closest point exceeds the density.
auto AllowedOrigins(Coord lo, Coord hi, const ClockCellGeometry& geometry, int y, const std::vector<DensityLimit>& densities)
    -> std::vector<std::pair<Coord, Coord>>
{
  std::vector<std::pair<Coord, Coord>> spans{{lo, hi}};
  for (const auto& density : densities) {
    const Coord height = std::min(static_cast<Coord>(y) + geometry.height_dbu, static_cast<Coord>(density.bounds.get_max_y()))
                         - std::max(static_cast<Coord>(y), static_cast<Coord>(density.bounds.get_min_y()));
    if (height <= 0) {
      continue;
    }
    const Coord possible = std::min(static_cast<Coord>(geometry.width_dbu), static_cast<Coord>(density.bounds.get_max_x()) - density.bounds.get_min_x());
    const auto remaining = std::max(0.0L, density.area_limit - density.used_area);
    if (remaining >= static_cast<long double>(possible) * height) {
      continue;
    }
    const auto overlap = static_cast<Coord>(std::floor(remaining / height));
    const Coord forbidden_lo = static_cast<Coord>(density.bounds.get_min_x()) + overlap - geometry.width_dbu + 1;
    const Coord forbidden_hi = static_cast<Coord>(density.bounds.get_max_x()) - overlap - 1;
    std::vector<std::pair<Coord, Coord>> next;
    for (const auto& [begin, end] : spans) {
      if (forbidden_hi < begin || forbidden_lo > end) {
        next.emplace_back(begin, end);
      } else {
        if (begin < forbidden_lo) {
          next.emplace_back(begin, forbidden_lo - 1);
        }
        if (end > forbidden_hi) {
          next.emplace_back(forbidden_hi + 1, end);
        }
      }
    }
    spans = std::move(next);
  }
  return spans;
}

auto IntersectXIntervals(const std::vector<std::pair<Coord, Coord>>& lhs, const std::vector<std::pair<Coord, Coord>>& rhs)
    -> std::vector<std::pair<Coord, Coord>>
{
  std::vector<std::pair<Coord, Coord>> result;
  std::size_t i = 0U;
  std::size_t j = 0U;
  while (i < lhs.size() && j < rhs.size()) {
    const Coord lo = std::max(lhs[i].first, rhs[j].first);
    const Coord hi = std::min(lhs[i].second, rhs[j].second);
    if (lo < hi) {
      result.emplace_back(lo, hi);
    }
    if (lhs[i].second < rhs[j].second) {
      ++i;
    } else {
      ++j;
    }
  }
  return result;
}

auto AllowedRegionOriginSpans(Coord lo, Coord hi, const ClockCellGeometry& geometry, int y, const std::vector<Rect<int>>& allowed_region_rects)
    -> std::vector<std::pair<Coord, Coord>>
{
  if (allowed_region_rects.empty()) {
    return {{lo, hi}};
  }
  if (lo > hi || geometry.width_dbu <= 0 || geometry.height_dbu <= 0) {
    return {};
  }
  const Coord fy0 = static_cast<Coord>(y);
  const Coord fy1 = fy0 + geometry.height_dbu;
  const Coord fx0 = lo;
  const Coord fx1 = hi + geometry.width_dbu;
  std::vector<Coord> ys{fy0, fy1};
  for (const auto& rect : allowed_region_rects) {
    const Coord ry0 = std::max(fy0, static_cast<Coord>(rect.get_min_y()));
    const Coord ry1 = std::min(fy1, static_cast<Coord>(rect.get_max_y()));
    if (ry0 < ry1) {
      ys.push_back(ry0);
      ys.push_back(ry1);
    }
  }
  std::sort(ys.begin(), ys.end());
  ys.erase(std::unique(ys.begin(), ys.end()), ys.end());

  std::vector<std::pair<Coord, Coord>> covered_x{{fx0, fx1}};
  for (std::size_t index = 0U; index + 1U < ys.size(); ++index) {
    const Coord sy0 = ys[index];
    const Coord sy1 = ys[index + 1U];
    std::vector<std::pair<Coord, Coord>> strip_x;
    for (const auto& rect : allowed_region_rects) {
      if (static_cast<Coord>(rect.get_min_y()) <= sy0 && static_cast<Coord>(rect.get_max_y()) >= sy1) {
        const Coord rx0 = std::max(fx0, static_cast<Coord>(rect.get_min_x()));
        const Coord rx1 = std::min(fx1, static_cast<Coord>(rect.get_max_x()));
        if (rx0 < rx1) {
          strip_x.emplace_back(rx0, rx1);
        }
      }
    }
    if (strip_x.empty()) {
      return {};
    }
    std::sort(strip_x.begin(), strip_x.end());
    std::vector<std::pair<Coord, Coord>> merged;
    for (const auto& interval : strip_x) {
      if (merged.empty() || interval.first > merged.back().second) {
        merged.push_back(interval);
      } else {
        merged.back().second = std::max(merged.back().second, interval.second);
      }
    }
    covered_x = IntersectXIntervals(covered_x, merged);
    if (covered_x.empty()) {
      return {};
    }
  }

  std::vector<std::pair<Coord, Coord>> origin_spans;
  for (const auto& [ax, bx] : covered_x) {
    const Coord span_lo = std::max(lo, ax);
    const Coord span_hi = std::min(hi, bx - geometry.width_dbu);
    if (span_lo <= span_hi) {
      origin_spans.emplace_back(span_lo, span_hi);
    }
  }
  return origin_spans;
}

}  // namespace

struct LocalLegalization::PreparedCellEnvironment
{
  Rect<int> core;
  std::vector<PlacementRow> rows;
  std::vector<RowBand> bands;
  std::vector<std::map<int, int>> whitespace;
  std::vector<int> prefix_max_y;
  std::vector<DensityLimit> densities;
  std::string failure_reason;
};

auto LocalLegalization::planCellAnchors(const CellProblem& problem) -> CellOutput
{
  return planCellAnchorsImpl(problem, true);
}

auto LocalLegalization::checkCellAnchors(const CellProblem& problem) -> CellOutput
{
  return planCellAnchorsImpl(problem, false);
}

auto LocalLegalization::prepareCellEnvironment(const CellPlacementEnvironment& environment) -> std::shared_ptr<const PreparedCellEnvironment>
{
  auto prepared = std::make_shared<PreparedCellEnvironment>();
  prepared->core = environment.core;
  prepared->rows = environment.rows;
  const auto& core = prepared->core;
  const auto reject = [&](std::string reason) -> std::shared_ptr<const PreparedCellEnvironment> {
    prepared->failure_reason = std::move(reason);
    return prepared;
  };
  if (core.get_min_x() >= core.get_max_x() || core.get_min_y() >= core.get_max_y()) {
    return reject("cell_placement_core_unavailable");
  }
  const auto valid_rect = [](const auto& rect) -> bool { return rect.get_min_x() < rect.get_max_x() && rect.get_min_y() < rect.get_max_y(); };
  if (!std::ranges::all_of(environment.placed_instances, [&](const auto& inst) -> bool { return valid_rect(inst.bounds); })
      || !std::ranges::all_of(environment.reserved_rects, valid_rect)
      || !std::ranges::all_of(environment.blockages, [&](const auto& blockage) -> bool { return valid_rect(blockage.bounds); })) {
    return reject("cell_placement_obstacle_invalid");
  }
  auto& bands = prepared->bands;
  for (const auto& row : prepared->rows) {
    const auto orientation = static_cast<std::size_t>(row.orientation);
    if (row.site_name.empty() || row.count_x <= 0 || row.count_y <= 0 || row.site_width_dbu <= 0 || row.site_height_dbu <= 0
        || (row.count_x > 1 && row.pitch_x_dbu <= 0) || (row.count_y > 1 && row.pitch_y_dbu <= 0) || orientation >= 8U) {
      return reject("cell_placement_row_invalid:" + row.name);
    }
    const bool swaps = row.orientation == CellOrientation::kE || row.orientation == CellOrientation::kW || row.orientation == CellOrientation::kFE
                       || row.orientation == CellOrientation::kFW;
    const auto site_width = swaps ? row.site_height_dbu : row.site_width_dbu;
    const auto site_height = swaps ? row.site_width_dbu : row.site_height_dbu;
    const Coord end = static_cast<Coord>(row.origin.get_x()) + static_cast<Coord>(row.count_x - 1) * row.pitch_x_dbu + site_width;
    for (int index = 0; index < row.count_y; ++index) {
      const Coord y = static_cast<Coord>(row.origin.get_y()) + static_cast<Coord>(index) * row.pitch_y_dbu;
      if (y < core.get_min_y() || y + site_height > core.get_max_y()) {
        continue;
      }
      const Coord lo = std::max(static_cast<Coord>(row.origin.get_x()), static_cast<Coord>(core.get_min_x()));
      const Coord hi = std::min(end, static_cast<Coord>(core.get_max_x()));
      if (lo < hi) {
        bands.push_back({.row = &row,
                         .y = static_cast<int>(y),
                         .height = site_height,
                         .site_width = site_width,
                         .free_intervals = {{static_cast<int>(lo), static_cast<int>(hi)}}});
      }
    }
  }
  std::ranges::stable_sort(bands, [](const auto& lhs, const auto& rhs) -> bool { return lhs.y < rhs.y; });
  auto& whitespace = prepared->whitespace;
  whitespace.reserve(bands.size());
  for (const auto& band : bands)
    whitespace.push_back(band.free_intervals);
  for (std::size_t index = 0U; index < bands.size(); ++index)
    bands[index].whitespace_intervals = &whitespace[index];
  auto& prefix_max_y = prepared->prefix_max_y;
  for (const auto& band : bands) {
    prefix_max_y.push_back(std::max(prefix_max_y.empty() ? std::numeric_limits<int>::min() : prefix_max_y.back(), band.y + band.height));
  }
  for (const auto& rect : environment.placed_instances) {
    Reserve(bands, prefix_max_y, rect.bounds, !rect.hard_obstacle, &whitespace);
  }
  for (const auto& rect : environment.reserved_rects) {
    Reserve(bands, prefix_max_y, rect, false, &whitespace);
  }
  auto& densities = prepared->densities;
  for (const auto& blockage : environment.blockages) {
    if (blockage.max_density.has_value()) {
      if (blockage.soft || !std::isfinite(*blockage.max_density) || *blockage.max_density < 0 || *blockage.max_density > 100) {
        return reject("cell_placement_density_invalid");
      }
      DensityLimit density{.bounds = blockage.bounds, .area_limit = AreaOverlap(blockage.bounds, blockage.bounds) * *blockage.max_density / 100.0L};
      for (const auto& rect : environment.placed_instances) {
        density.used_area += AreaOverlap(rect.bounds, density.bounds);
      }
      densities.push_back(density);
    } else if (!blockage.soft) {
      Reserve(bands, prefix_max_y, blockage.bounds, false, &whitespace);
    }
  }
  return prepared;
}

auto LocalLegalization::planCellAnchorsImpl(const CellProblem& problem, bool reserve_cells) -> CellOutput
{
  if (problem.cells.empty()) {
    return {.success = true, .failure_reason = {}, .placements = {}};
  }
  const auto prepared = problem.prepared_environment ? problem.prepared_environment : prepareCellEnvironment(problem.environment);
  if (!prepared || !prepared->failure_reason.empty())
    return {.failure_reason = prepared ? prepared->failure_reason : "cell_placement_environment_unavailable", .placements = {}};
  const auto& core = prepared->core;
  // A single-cell query has no subsequent cell to reserve space for.
  // Borrow the prepared index unless this invocation needs to mutate it.
  const bool reserve_between_cells = reserve_cells && problem.cells.size() > 1U;
  const bool needs_reservations = reserve_between_cells || !problem.additional_reserved_rects.empty();
  auto local_bands = needs_reservations ? prepared->bands : std::vector<RowBand>{};
  const auto& bands = needs_reservations ? local_bands : prepared->bands;
  const auto& prefix_max_y = prepared->prefix_max_y;
  auto local_densities = reserve_between_cells ? prepared->densities : std::vector<DensityLimit>{};
  const auto& densities = reserve_between_cells ? local_densities : prepared->densities;
  for (const auto& rect : problem.additional_reserved_rects) {
    if (rect.get_min_x() >= rect.get_max_x() || rect.get_min_y() >= rect.get_max_y())
      return {.failure_reason = "cell_placement_obstacle_invalid", .placements = {}};
    Reserve(local_bands, prefix_max_y, rect);
  }
  std::set<std::string> identities;
  for (const auto& cell : problem.cells) {
    if (cell.name.empty() || !identities.insert(cell.name).second || cell.geometry.site_name.empty()) {
      return {.failure_reason = "cell_placement_identity_or_site_unavailable:" + cell.name, .placements = {}};
    }
    if (cell.required_pose.has_value() && (!cell.required_pose->orientation.has_value() || static_cast<std::size_t>(*cell.required_pose->orientation) >= 8U)) {
      return {.failure_reason = "cell_placement_required_pose_invalid:" + cell.name, .placements = {}};
    }
    if (cell.required_orientation.has_value() && static_cast<std::size_t>(*cell.required_orientation) >= 8U) {
      return {.failure_reason = "cell_placement_required_orientation_invalid:" + cell.name, .placements = {}};
    }
    if (cell.required_pose.has_value() && cell.required_orientation.has_value() && cell.required_pose->orientation != cell.required_orientation) {
      return {.failure_reason = "cell_placement_orientation_constraint_conflict:" + cell.name, .placements = {}};
    }
    for (const auto& bounds : {cell.output_net_bounds, cell.input_net_bounds})
      if (bounds.has_value() && (bounds->get_min_x() > bounds->get_max_x() || bounds->get_min_y() > bounds->get_max_y()))
        return {.failure_reason = "cell_placement_net_bounds_invalid:" + cell.name, .placements = {}};
    for (const auto& rect : cell.allowed_region_rects) {
      if (rect.get_min_x() >= rect.get_max_x() || rect.get_min_y() >= rect.get_max_y()) {
        return {.failure_reason = "cell_placement_allowed_region_invalid:" + cell.name, .placements = {}};
      }
    }
  }
  std::vector<std::size_t> order(problem.cells.size());
  std::iota(order.begin(), order.end(), 0U);
  std::ranges::stable_sort(order, [&](auto lhs, auto rhs) -> bool {
    const bool lhs_required = problem.cells[lhs].required_pose.has_value();
    const bool rhs_required = problem.cells[rhs].required_pose.has_value();
    if (lhs_required != rhs_required) {
      return lhs_required;
    }
    const auto& a = problem.cells[lhs].geometry;
    const auto& b = problem.cells[rhs].geometry;
    return static_cast<Coord>(a.width_dbu) * a.height_dbu > static_cast<Coord>(b.width_dbu) * b.height_dbu;
  });
  CellOutput output;
  output.placements.resize(problem.cells.size());
  for (const auto index : order) {
    const auto& cell = problem.cells[index];
    const bool net_objective = cell.output_net_bounds.has_value() || cell.input_net_bounds.has_value();
    const auto distance_to = [](Coord value, Coord lo, Coord hi) -> Coord { return std::abs(value - std::clamp(value, lo, hi)); };
    const auto net_distance = [&](const ClockCellGeometry& shape, Coord origin, bool along_x) -> Coord {
      Coord result = 0;
      if (cell.output_net_bounds.has_value()) {
        const auto& box = *cell.output_net_bounds;
        result += distance_to(origin + (along_x ? shape.output_offset_dbu.get_x() : shape.output_offset_dbu.get_y()),
                              along_x ? box.get_min_x() : box.get_min_y(), along_x ? box.get_max_x() : box.get_max_y());
      }
      if (cell.input_net_bounds.has_value()) {
        const auto& box = *cell.input_net_bounds;
        result += distance_to(origin + (along_x ? shape.input_offset_dbu.get_x() : shape.input_offset_dbu.get_y()), along_x ? box.get_min_x() : box.get_min_y(),
                              along_x ? box.get_max_x() : box.get_max_y());
      }
      return result;
    };
    std::array<std::optional<ClockCellGeometry>, 8U> geometry;
    for (std::size_t facing = 0U; facing < geometry.size(); ++facing) {
      geometry[facing] = OrientClockCellGeometry(cell.geometry, static_cast<CellOrientation>(facing));
    }
    struct CandidateRow
    {
      std::size_t band;
      const ClockCellGeometry* geometry;
      Coord distance_y;
    };
    std::vector<CandidateRow> candidates;
    for (std::size_t band_index = 0U; band_index < bands.size(); ++band_index) {
      const auto& band = bands[band_index];
      if (cell.required_orientation.has_value() && band.row->orientation != *cell.required_orientation) {
        continue;
      }
      if (cell.required_pose.has_value() && (band.y != cell.required_pose->origin.get_y() || band.row->orientation != cell.required_pose->orientation)) {
        continue;
      }
      const auto& shape = geometry[static_cast<std::size_t>(band.row->orientation)];
      if (!shape.has_value() || band.row->site_name != shape->site_name || shape->height_dbu > band.height
          || (band.row->count_x > 1 && band.row->pitch_x_dbu > band.site_width && shape->width_dbu > band.site_width)) {
        continue;
      }
      const Coord input_y = static_cast<Coord>(band.y) + shape->input_offset_dbu.get_y();
      const Coord output_y = static_cast<Coord>(band.y) + shape->output_offset_dbu.get_y();
      if (input_y < core.get_min_y() || input_y > core.get_max_y() || output_y < core.get_min_y() || output_y > core.get_max_y()) {
        continue;
      }
      candidates.push_back({band_index, &*shape, net_objective ? net_distance(*shape, band.y, false) : std::abs(output_y - cell.desired_output.get_y())});
    }
    std::ranges::stable_sort(candidates, [](const auto& a, const auto& b) -> bool { return a.distance_y < b.distance_y; });
    Coord best_distance = std::numeric_limits<Coord>::max();
    Coord best_overlap = std::numeric_limits<Coord>::max();
    Coord best_displacement = std::numeric_limits<Coord>::max();
    std::optional<CellPlacement> best;
    for (const auto& candidate : candidates) {
      if (candidate.distance_y > best_distance) {
        break;
      }
      const auto& band = bands[candidate.band];
      const auto& shape = *candidate.geometry;
      const Coord desired_x = static_cast<Coord>(cell.desired_output.get_x()) - shape.output_offset_dbu.get_x();
      const Coord search_x = cell.required_pose.has_value() ? cell.required_pose->origin.get_x() : desired_x;
      for (const auto& [begin, end] : band.free_intervals) {
        const Coord lo = std::max({static_cast<Coord>(begin), static_cast<Coord>(core.get_min_x()) - shape.input_offset_dbu.get_x(),
                                   static_cast<Coord>(core.get_min_x()) - shape.output_offset_dbu.get_x()});
        const Coord hi = std::min({static_cast<Coord>(end) - shape.width_dbu, static_cast<Coord>(core.get_max_x()) - shape.input_offset_dbu.get_x(),
                                   static_cast<Coord>(core.get_max_x()) - shape.output_offset_dbu.get_x()});
        if (lo > hi || (!net_objective && candidate.distance_y + std::abs(std::clamp(desired_x, lo, hi) - desired_x) > best_distance)) {
          continue;
        }
        for (const auto& [reg_lo, reg_hi] : AllowedRegionOriginSpans(lo, hi, shape, band.y, cell.allowed_region_rects)) {
          for (const auto& [span_lo, span_hi] : AllowedOrigins(reg_lo, reg_hi, shape, band.y, densities)) {
            const Coord pitch = band.row->count_x > 1 ? band.row->pitch_x_dbu : 1;
            const Coord base = band.row->origin.get_x();
            const Coord first = std::max<Coord>(0, -FloorDiv(base - span_lo, pitch));
            const Coord last = std::min<Coord>(band.row->count_x - 1, FloorDiv(span_hi - base, pitch));
            if (first > last) {
              continue;
            }
            std::vector<Coord> events{search_x};
            const auto add_event = [&](Coord value) -> void {
              if (std::ranges::find(events, value) == events.end())
                events.push_back(value);
            };
            if (net_objective && !cell.required_pose.has_value()) {
              for (const auto& [bounds, offset] :
                   {std::pair{cell.output_net_bounds, shape.output_offset_dbu.get_x()}, std::pair{cell.input_net_bounds, shape.input_offset_dbu.get_x()}}) {
                if (bounds.has_value()) {
                  add_event(static_cast<Coord>(bounds->get_min_x()) - offset);
                  add_event(static_cast<Coord>(bounds->get_max_x()) - offset);
                }
              }
            }
            if (!cell.required_pose.has_value()) {
              // Occupancy is a placement cost, not a hard exclusion. Consider the
              // nearest fitting whitespace on either side of each geometric event;
              // no whole-row candidate cloud or empirical distance limit is needed.
              const auto seed_count = events.size();
              for (std::size_t seed_index = 0U; seed_index < seed_count; ++seed_index) {
                const Coord seed = events[seed_index];
                const auto split = band.whitespace_intervals->lower_bound(static_cast<int>(std::clamp<Coord>(seed, span_lo, span_hi)));
                auto right = split;
                while (right != band.whitespace_intervals->end() && right->first <= span_hi) {
                  const Coord begin = std::max<Coord>(right->first, span_lo);
                  const Coord end = std::min<Coord>(static_cast<Coord>(right->second) - shape.width_dbu, span_hi);
                  if (begin <= end) {
                    add_event(std::clamp(seed, begin, end));
                    break;
                  }
                  ++right;
                }
                auto left = split;
                while (left != band.whitespace_intervals->begin()) {
                  --left;
                  if (left->second < span_lo)
                    break;
                  const Coord begin = std::max<Coord>(left->first, span_lo);
                  const Coord end = std::min<Coord>(static_cast<Coord>(left->second) - shape.width_dbu, span_hi);
                  if (begin <= end) {
                    add_event(std::clamp(seed, begin, end));
                    break;
                  }
                }
              }
            }
            for (const auto event : events) {
              const Coord nearest = FloorDiv(event - base, pitch);
              Coord previous_slot = std::numeric_limits<Coord>::min();
              for (const auto slot : {std::clamp(nearest, first, last), std::clamp(nearest + 1, first, last)}) {
                if (slot == previous_slot)
                  continue;
                previous_slot = slot;
                const Coord x = base + slot * pitch;
                if (cell.required_pose.has_value() && x != cell.required_pose->origin.get_x()) {
                  continue;
                }
                const Coord displacement
                    = std::abs(static_cast<Coord>(band.y) + shape.output_offset_dbu.get_y() - cell.desired_output.get_y()) + std::abs(x - desired_x);
                Coord overlap = shape.width_dbu;
                auto white = band.whitespace_intervals->upper_bound(static_cast<int>(x));
                if (white != band.whitespace_intervals->begin())
                  --white;
                for (; white != band.whitespace_intervals->end() && white->first < x + shape.width_dbu; ++white)
                  overlap -= std::max<Coord>(0, std::min<Coord>(x + shape.width_dbu, white->second) - std::max<Coord>(x, white->first));
                // Projected occupied length is a geometry-derived movement-risk
                // proxy in the same DBU units as wire/displacement cost. It cannot
                // certify external legalization; that stage remains authoritative.
                const Coord distance = candidate.distance_y + (net_objective ? net_distance(shape, x, true) : std::abs(x - desired_x)) + overlap;
                if (distance < best_distance
                    || (distance == best_distance && (overlap < best_overlap || (overlap == best_overlap && displacement < best_displacement)))) {
                  best_distance = distance;
                  best_overlap = overlap;
                  best_displacement = displacement;
                  best = CellPlacement{.origin = PointType(static_cast<int>(x), band.y), .orientation = band.row->orientation, .geometry = shape};
                }
              }
            }
          }
        }
      }
    }
    if (!best.has_value()) {
      return {.failure_reason = "cell_placement_no_available_compatible_site:" + cell.name, .placements = {}};
    }
    const Rect<int> occupied(best->origin.get_x(), best->origin.get_y(), best->origin.get_x() + best->geometry.width_dbu,
                             best->origin.get_y() + best->geometry.height_dbu);
    if (!cell.allowed_region_rects.empty() && !RectContainedInRectUnion(occupied, cell.allowed_region_rects)) {
      return {.failure_reason = "cell_placement_allowed_region_violated:" + cell.name, .placements = {}};
    }
    output.placements[index] = *best;
    if (reserve_between_cells) {
      Reserve(local_bands, prefix_max_y, occupied);
      for (auto& density : local_densities)
        density.used_area += AreaOverlap(occupied, density.bounds);
    }
    if (output.total_displacement > std::numeric_limits<Coord>::max() - best_displacement) {
      return {.failure_reason = "cell_placement_displacement_overflow", .placements = {}};
    }
    output.total_displacement += best_displacement;
  }
  output.success = true;
  return output;
}

}  // namespace icts

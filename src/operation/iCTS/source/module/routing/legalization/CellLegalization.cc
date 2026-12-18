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
#include <boost/container/small_vector.hpp>
#include <cmath>
#include <cstdint>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <numeric>
#include <optional>
#include <queue>
#include <set>
#include <span>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "LocalLegalization.hh"
#include "design/CellPlacement.hh"

namespace icts {
namespace {
using Coord = int64_t;
using OriginSpans = boost::container::small_vector<std::pair<Coord, Coord>, 4U>;

struct WhitespaceIndex
{
  using Interval = std::pair<int, int>;
  std::vector<Interval> intervals;
  std::vector<std::uint32_t> maximum_width;
  std::size_t leaf_count = 1U;

  explicit WhitespaceIndex(std::vector<Interval> spans) : intervals(std::move(spans))
  {
    while (leaf_count < intervals.size()) {
      leaf_count *= 2U;
    }
    maximum_width.resize(2U * leaf_count);
    for (std::size_t index = 0U; index < intervals.size(); ++index) {
      maximum_width[leaf_count + index] = static_cast<Coord>(intervals[index].second) - intervals[index].first;
    }
    for (auto index = leaf_count - 1U; index != 0U; --index) {
      maximum_width[index] = std::max(maximum_width[2U * index], maximum_width[2U * index + 1U]);
    }
  }

  auto find(std::size_t begin, std::size_t end, Coord width, bool reverse) const -> std::size_t
  {
    return begin < end ? findInRange(1U, 0U, leaf_count, begin, end, width, reverse) : intervals.size();
  }

 private:
  auto findInRange(std::size_t node, std::size_t lo, std::size_t hi, std::size_t begin, std::size_t end, Coord width, bool reverse) const -> std::size_t
  {
    if (hi <= begin || lo >= end || static_cast<Coord>(maximum_width[node]) < width) {
      return intervals.size();
    }
    if (hi - lo == 1U) {
      return lo;
    }
    const auto middle = std::midpoint(lo, hi);
    const auto first
        = reverse ? findInRange(2U * node + 1U, middle, hi, begin, end, width, true) : findInRange(2U * node, lo, middle, begin, end, width, false);
    if (first < intervals.size()) {
      return first;
    }
    return reverse ? findInRange(2U * node, lo, middle, begin, end, width, true) : findInRange(2U * node + 1U, middle, hi, begin, end, width, false);
  }
};

struct RowBand
{
  const PlacementRow* row = nullptr;
  int y = 0;
  int height = 0;
  int site_width = 0;
  std::map<int, int> free_intervals;  // Half-open physical x intervals, not grid indices.
  const WhitespaceIndex* whitespace = nullptr;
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
auto VisitIntersectingRows(const std::vector<RowBand>& bands, const std::vector<int>& prefix_max_y, const Rect<int>& rect, const auto& visit) -> void
{
  const auto first = std::ranges::upper_bound(prefix_max_y, rect.get_min_y());
  for (auto index = static_cast<std::size_t>(first - prefix_max_y.begin()); index < bands.size() && bands[index].y < rect.get_max_y(); ++index) {
    const auto& band = bands[index];
    if (static_cast<Coord>(band.y) + band.height > rect.get_min_y()) {
      visit(index);
    }
  }
}

auto Reserve(std::vector<RowBand>& bands, const std::vector<int>& prefix_max_y, const Rect<int>& rect, bool occupancy_only,
             std::vector<std::vector<WhitespaceIndex::Interval>>* occupied) -> void
{
  VisitIntersectingRows(bands, prefix_max_y, rect, [&](auto index) {
    if (!occupancy_only) {
      RemoveInterval(bands[index].free_intervals, rect.get_min_x(), rect.get_max_x());
    }
    (*occupied)[index].emplace_back(rect.get_min_x(), rect.get_max_x());
  });
}

// Partial density reduces the allowed origin intervals analytically. It must not
// discard a whole free block just because its closest point exceeds the density.
auto AllowedOrigins(Coord lo, Coord hi, const ClockCellGeometry& geometry, int y, const std::vector<DensityLimit>& densities) -> OriginSpans
{
  OriginSpans spans{{lo, hi}};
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
    OriginSpans next;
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

// Both footprints are half-open. For a block [left,right), the last
// permissible origin on its left is left-width, and the first on its right
// is right. Work in wide coordinates before projecting onto the site grid.
auto UnreservedOrigins(Coord lo, Coord hi, Coord width, const OriginSpans& blocks) -> OriginSpans
{
  OriginSpans result;
  for (const auto& [left, right] : blocks) {
    if (left >= hi + width)
      break;
    if (lo <= left - width)
      result.emplace_back(lo, left - width);
    lo = std::max(lo, right);
    if (lo > hi)
      return result;
  }
  result.emplace_back(lo, hi);
  return result;
}

auto AllowedRegionOriginSpans(Coord lo, Coord hi, const ClockCellGeometry& geometry, int y, const std::vector<Rect<int>>& allowed_region_rects) -> OriginSpans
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

  OriginSpans origin_spans;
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
  std::map<std::string, std::array<std::vector<std::size_t>, 8U>, std::less<>> bands_by_site;
  std::vector<WhitespaceIndex> whitespace;
  std::vector<int> prefix_max_y;
  std::vector<DensityLimit> densities;
  // The row pointers in bands refer to the owning preparation. Keep that
  // object alive and index only new obstacles in a derived preparation.
  std::shared_ptr<const PreparedCellEnvironment> base;
  std::unordered_map<std::size_t, OriginSpans> reserved;
  std::string failure_reason;
};

void LocalLegalization::OccupiedRows::insert(std::size_t id, const CellPlacement& pose)
{
  const auto& body = pose.geometry;
  _width = std::max(_width, body.width_dbu);
  _height = std::max(_height, body.height_dbu);
  _sites[pose.origin.get_y()].insert_or_assign(Key{pose.origin.get_x(), id}, RectType{pose.origin, pose.origin + PointType{body.width_dbu, body.height_dbu}});
}

void LocalLegalization::OccupiedRows::erase(std::size_t id, const CellPlacement& pose)
{
  const auto row = _sites.find(pose.origin.get_y());
  if (row != _sites.end()) {
    row->second.erase({pose.origin.get_x(), id});
    if (row->second.empty()) {
      _sites.erase(row);
    }
  }
}

template <class Visitor>
void LocalLegalization::OccupiedRows::visit(const CellPlacement& pose, std::int64_t halo, std::span<const std::size_t> moving, const Visitor& visitor) const
{
  const auto lower
      = [halo](int origin, int span) { return static_cast<int>(std::max<Coord>(std::numeric_limits<int>::min(), Coord{origin} - span - halo + 1)); };
  const Coord x = pose.origin.get_x();
  const Coord y = pose.origin.get_y();
  for (auto row = _sites.lower_bound(lower(pose.origin.get_y(), _height)); row != _sites.end() && row->first < y + pose.geometry.height_dbu + halo; ++row) {
    const auto& sites = row->second;
    for (auto it = sites.lower_bound({lower(pose.origin.get_x(), _width), 0U}); it != sites.end() && it->first.first < x + pose.geometry.width_dbu + halo;
         ++it) {
      const auto& [key, rect] = *it;
      if (rect.get_max_x() > x - halo && rect.get_max_y() > y - halo && std::ranges::find(moving, key.second) == moving.end()) {
        visitor(key.second, rect);
      }
    }
  }
}

auto LocalLegalization::OccupiedRows::overlaps(const CellPlacement& pose, std::span<const std::size_t> moving) const -> std::size_t
{
  std::size_t hits = 0;
  visit(pose, 0, moving, [&](auto, const auto&) { ++hits; });
  return hits;
}

auto LocalLegalization::OccupiedRows::plan(CellProblem problem, std::span<const std::size_t> moving) const -> CellOutput
{
  // Each unsuccessful iteration adds at least one previously unseen obstacle.
  // Nearby cells are batched to avoid walking a packed row site by site.
  std::unordered_set<std::size_t> excluded;
  for (;;) {
    auto placed = planCellAnchors(problem);
    if (!placed.success) {
      return placed;
    }
    const auto previous = excluded.size();
    const auto block = [&](std::size_t id, const RectType& rect) {
      if (excluded.insert(id).second) {
        problem.additional_reserved_rects.push_back(rect);
      }
    };
    for (std::size_t i = 0; i < placed.placements.size(); ++i) {
      const auto& cell = placed.placements[i];
      const auto count = excluded.size();
      visit(cell, 0, moving, block);
      if (excluded.size() != count) {
        const auto pin = cell.origin + cell.geometry.output_offset_dbu;
        const auto& target = problem.cells[i].desired_output;
        const Coord distance = std::abs(Coord{target.get_x()} - pin.get_x()) + std::abs(Coord{target.get_y()} - pin.get_y());
        visit(cell, distance + cell.geometry.width_dbu + cell.geometry.height_dbu, moving, block);
      }
    }
    if (excluded.size() == previous) {
      return placed;
    }
  }
}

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
  bool valid_footprints = true;
  environment.visitFootprints([&](const auto& bounds, bool) { valid_footprints &= valid_rect(bounds); });
  if (!valid_footprints || !std::ranges::all_of(environment.reserved_rects, valid_rect)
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
  for (std::size_t index = 0U; index < bands.size(); ++index) {
    const auto& row = *bands[index].row;
    prepared->bands_by_site[row.site_name][static_cast<std::size_t>(row.orientation)].push_back(index);
  }
  std::vector<std::vector<WhitespaceIndex::Interval>> occupied(bands.size());
  std::vector<WhitespaceIndex::Interval> row_extents;
  row_extents.reserve(bands.size());
  for (const auto& band : bands) {
    row_extents.emplace_back(*band.free_intervals.begin());
  }
  auto& prefix_max_y = prepared->prefix_max_y;
  for (const auto& band : bands) {
    prefix_max_y.push_back(std::max(prefix_max_y.empty() ? std::numeric_limits<int>::min() : prefix_max_y.back(), band.y + band.height));
  }
  environment.visitFootprints([&](const auto& bounds, bool hard_obstacle) { Reserve(bands, prefix_max_y, bounds, !hard_obstacle, &occupied); });
  for (const auto& rect : environment.reserved_rects) {
    Reserve(bands, prefix_max_y, rect, false, &occupied);
  }
  auto& densities = prepared->densities;
  for (const auto& blockage : environment.blockages) {
    if (blockage.max_density.has_value()) {
      if (blockage.soft || !std::isfinite(*blockage.max_density) || *blockage.max_density < 0 || *blockage.max_density > 100) {
        return reject("cell_placement_density_invalid");
      }
      DensityLimit density{.bounds = blockage.bounds, .area_limit = AreaOverlap(blockage.bounds, blockage.bounds) * *blockage.max_density / 100.0L};
      environment.visitFootprints([&](const auto& bounds, bool) { density.used_area += AreaOverlap(bounds, density.bounds); });
      densities.push_back(density);
    } else if (!blockage.soft) {
      Reserve(bands, prefix_max_y, blockage.bounds, false, &occupied);
    }
  }
  prepared->whitespace.reserve(bands.size());
  for (std::size_t index = 0U; index < bands.size(); ++index) {
    auto& blocked = occupied[index];
    std::ranges::sort(blocked);
    auto [cursor, end] = row_extents[index];
    std::vector<WhitespaceIndex::Interval> gaps;
    for (const auto& [lo, hi] : blocked) {
      if (lo >= end) {
        break;
      }
      if (lo > cursor) {
        gaps.emplace_back(cursor, lo);
      }
      cursor = std::max(cursor, hi);
    }
    if (cursor < end) {
      gaps.emplace_back(cursor, end);
    }
    std::vector<WhitespaceIndex::Interval>{}.swap(blocked);
    bands[index].whitespace = &prepared->whitespace.emplace_back(std::move(gaps));
  }
  return prepared;
}

auto LocalLegalization::reserveCellPlacements(std::shared_ptr<const PreparedCellEnvironment> prepared, std::span<const CellPlacement> cells)
    -> std::shared_ptr<const PreparedCellEnvironment>
{
  if (!prepared || !prepared->failure_reason.empty() || cells.empty()) {
    return prepared;
  }
  auto overlay = std::make_shared<PreparedCellEnvironment>();
  overlay->base = prepared->base ? prepared->base : prepared;
  overlay->densities = prepared->densities;
  overlay->reserved = prepared->reserved;
  for (const auto& cell : cells) {
    const auto& shape = cell.geometry;
    const Rect<int> rect(cell.origin, cell.origin + Point<int>{shape.width_dbu, shape.height_dbu});
    VisitIntersectingRows(overlay->base->bands, overlay->base->prefix_max_y, rect,
                          [&](auto index) { overlay->reserved[index].emplace_back(rect.get_min_x(), rect.get_max_x()); });
    for (auto& density : overlay->densities) {
      density.used_area += AreaOverlap(rect, density.bounds);
    }
  }
  for (auto& [index, spans] : overlay->reserved) {
    std::ranges::sort(spans);
  }
  return overlay;
}

auto LocalLegalization::planCellAnchorsImpl(const CellProblem& problem, bool reserve_cells) -> CellOutput
{
  if (problem.cells.empty()) {
    return {.success = true, .failure_reason = {}, .placements = {}};
  }
  const auto prepared = problem.prepared_environment ? problem.prepared_environment : prepareCellEnvironment(problem.environment);
  if (!prepared || !prepared->failure_reason.empty())
    return {.failure_reason = prepared ? prepared->failure_reason : "cell_placement_environment_unavailable", .placements = {}};
  const auto& row_index = prepared->base ? *prepared->base : *prepared;
  const auto& core = row_index.core;
  const bool reserve_between_cells = reserve_cells && problem.cells.size() > 1U;
  const auto& bands = row_index.bands;
  const auto& prefix_max_y = row_index.prefix_max_y;
  // Keep trial cuts on fragmented rows instead of cloning an entire
  // interval tree to reserve a small chain. For dense batches use the
  // free list, so that the search does not scan every preceding cell.
  const auto max_cuts = problem.additional_reserved_rects.size() + (reserve_between_cells ? problem.cells.size() : 0U);
  std::unordered_map<std::size_t, OriginSpans> cuts;
  std::unordered_map<std::size_t, std::map<int, int>> reserved_rows;
  const auto reserve = [&](const Rect<int>& rect) {
    VisitIntersectingRows(bands, prefix_max_y, rect, [&](auto index) {
      const auto& intervals = bands[index].free_intervals;
      if (reserve_between_cells && intervals.size() <= max_cuts) {
        const auto row = reserved_rows.try_emplace(index, intervals).first;
        RemoveInterval(row->second, rect.get_min_x(), rect.get_max_x());
        return;
      }
      auto [row, inserted] = cuts.try_emplace(index);
      auto& blocks = row->second;
      if (inserted) {
        if (const auto prior = prepared->reserved.find(index); prior != prepared->reserved.end()) {
          blocks = prior->second;
        }
      }
      const OriginSpans::value_type cut{rect.get_min_x(), rect.get_max_x()};
      blocks.insert(std::upper_bound(blocks.begin(), blocks.end(), cut), cut);
    });
  };
  auto local_densities = reserve_between_cells ? prepared->densities : std::vector<DensityLimit>{};
  const auto& densities = reserve_between_cells ? local_densities : prepared->densities;
  for (const auto& rect : problem.additional_reserved_rects) {
    if (rect.get_min_x() >= rect.get_max_x() || rect.get_min_y() >= rect.get_max_y())
      return {.failure_reason = "cell_placement_obstacle_invalid", .placements = {}};
    reserve(rect);
  }
  const OriginSpans empty;
  std::set<std::string> identities;
  for (const auto& cell : problem.cells) {
    if (cell.name.empty() || (problem.cells.size() > 1U && !identities.insert(cell.name).second) || cell.geometry.site_name.empty()) {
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
  boost::container::small_vector<std::size_t, 1U> order(problem.cells.size());
  std::iota(order.begin(), order.end(), 0U);
  if (order.size() > 1U) {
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
  }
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
    const auto candidate_for = [&](std::size_t band_index) -> std::optional<CandidateRow> {
      const auto& band = bands[band_index];
      const auto& shape = geometry[static_cast<std::size_t>(band.row->orientation)];
      if (shape->height_dbu > band.height || (band.row->count_x > 1 && band.row->pitch_x_dbu > band.site_width && shape->width_dbu > band.site_width)) {
        return std::nullopt;
      }
      const Coord input_y = static_cast<Coord>(band.y) + shape->input_offset_dbu.get_y();
      const Coord output_y = static_cast<Coord>(band.y) + shape->output_offset_dbu.get_y();
      if (input_y < core.get_min_y() || input_y > core.get_max_y() || output_y < core.get_min_y() || output_y > core.get_max_y()) {
        return std::nullopt;
      }
      return CandidateRow{band_index, &*shape, net_objective ? net_distance(*shape, band.y, false) : std::abs(output_y - cell.desired_output.get_y())};
    };
    const auto row_rank = [](const CandidateRow& row) { return std::pair{row.distance_y, row.band}; };
    boost::container::small_vector<CandidateRow, 8U> candidates;
    struct RowCursor
    {
      CandidateRow row;
      std::span<const std::size_t> rows;
      std::span<const std::size_t> same_y;
      bool descending;
    };
    const auto later = [&](const RowCursor& lhs, const RowCursor& rhs) { return row_rank(lhs.row) > row_rank(rhs.row); };
    using RowQueue = std::priority_queue<RowCursor, boost::container::small_vector<RowCursor, 2U * std::tuple_size_v<decltype(geometry)>>, decltype(later)>;
    RowQueue nearby(later);
    const auto row_y = [&](auto band) { return bands[band].y; };
    // Scan equal-y bands in their original order on both sides. Each cursor
    // contributes only its next row to the priority queue.
    const auto advance = [&](std::span<const std::size_t> rows, bool descending, std::span<const std::size_t> same_y = {}) {
      while (!rows.empty() || !same_y.empty()) {
        if (same_y.empty()) {
          if (descending) {
            const auto first = std::ranges::lower_bound(rows, row_y(rows.back()), {}, row_y);
            same_y = rows.subspan(first - rows.begin());
            rows = rows.first(first - rows.begin());
          } else {
            same_y = rows.first(1U);
            rows = rows.subspan(1U);
          }
        }
        const auto id = same_y.front();
        same_y = same_y.subspan(1U);
        if (auto candidate = candidate_for(id)) {
          nearby.push({*candidate, rows, same_y, descending});
          return;
        }
      }
    };
    for (std::size_t facing = 0U; facing < geometry.size(); ++facing) {
      if (!geometry[facing] || (cell.required_orientation && facing != static_cast<std::size_t>(*cell.required_orientation))
          || (cell.required_pose && facing != static_cast<std::size_t>(*cell.required_pose->orientation))) {
        continue;
      }
      const auto site = row_index.bands_by_site.find(geometry[facing]->site_name);
      if (site == row_index.bands_by_site.end()) {
        continue;
      }
      const std::span<const std::size_t> rows = site->second[facing];
      if (cell.required_pose) {
        const auto same_y = std::ranges::equal_range(rows, cell.required_pose->origin.get_y(), {}, row_y);
        for (const auto id : same_y) {
          if (auto candidate = candidate_for(id)) {
            candidates.push_back(*candidate);
          }
        }
      } else {
        auto origin = static_cast<Coord>(cell.desired_output.get_y()) - geometry[facing]->output_offset_dbu.get_y();
        if (net_objective) {
          // The sum of distances to the two shifted net intervals is convex.
          // Split at the left end of its minimum interval, so the cursors
          // enumerate both sides by exactly the same (cost, band) rank.
          boost::container::small_vector<Coord, 4U> bounds;
          const auto add_bounds = [&](const std::optional<Rect<int>>& box, Coord offset) {
            if (box) {
              bounds.push_back(static_cast<Coord>(box->get_min_y()) - offset);
              bounds.push_back(static_cast<Coord>(box->get_max_y()) - offset);
            }
          };
          add_bounds(cell.output_net_bounds, geometry[facing]->output_offset_dbu.get_y());
          add_bounds(cell.input_net_bounds, geometry[facing]->input_offset_dbu.get_y());
          std::ranges::sort(bounds);
          origin = bounds[bounds.size() / 2U - 1U];
        }
        const auto split = std::ranges::lower_bound(rows, origin, {}, row_y);
        advance(rows.first(split - rows.begin()), true);
        advance(rows.subspan(split - rows.begin()), false);
      }
    }
    std::ranges::sort(candidates, {}, row_rank);
    Coord best_distance = std::numeric_limits<Coord>::max();
    Coord best_overlap = std::numeric_limits<Coord>::max();
    Coord best_displacement = std::numeric_limits<Coord>::max();
    std::optional<CellPlacement> best;
    auto next_row = candidates.begin();
    while (next_row != candidates.end() || !nearby.empty()) {
      auto candidate = next_row == candidates.end() ? nearby.top().row : *next_row;
      if (candidate.distance_y > best_distance) {
        break;
      }
      if (next_row != candidates.end()) {
        ++next_row;
      } else {
        const auto cursor = nearby.top();
        nearby.pop();
        advance(cursor.rows, cursor.descending, cursor.same_y);
      }
      const auto& band = bands[candidate.band];
      const auto& shape = *candidate.geometry;
      const Coord desired_x = static_cast<Coord>(cell.desired_output.get_x()) - shape.output_offset_dbu.get_x();
      const Coord search_x = cell.required_pose.has_value() ? cell.required_pose->origin.get_x() : desired_x;
      const Coord pin_lo = std::max(static_cast<Coord>(core.get_min_x()) - shape.input_offset_dbu.get_x(),
                                    static_cast<Coord>(core.get_min_x()) - shape.output_offset_dbu.get_x());
      const Coord pin_hi = std::min(static_cast<Coord>(core.get_max_x()) - shape.input_offset_dbu.get_x(),
                                    static_cast<Coord>(core.get_max_x()) - shape.output_offset_dbu.get_x());
      const auto reserved = reserved_rows.find(candidate.band);
      const auto& free = reserved == reserved_rows.end() ? band.free_intervals : reserved->second;
      const auto& exclusions = cuts.contains(candidate.band) ? cuts : prepared->reserved;
      const auto cut = exclusions.find(candidate.band);
      const auto& blocks = cut == exclusions.end() ? empty : cut->second;
      const auto interval_at = [&](Coord x) {
        auto interval = free.upper_bound(static_cast<int>(std::clamp<Coord>(x, std::numeric_limits<int>::min(), std::numeric_limits<int>::max())));
        return interval == free.begin() ? interval : std::prev(interval);
      };
      const auto origin_span = [&](const auto& interval) {
        return std::pair{std::max<Coord>(interval.first, pin_lo), std::min<Coord>(static_cast<Coord>(interval.second) - shape.width_dbu, pin_hi)};
      };
      // One shifted pin interval gives a lower bound on the sum of all
      // horizontal net distances. For displacement alone it is a point.
      // Keep ties so the existing overlap and displacement ordering applies.
      const auto& box = cell.output_net_bounds ? cell.output_net_bounds : cell.input_net_bounds;
      const Coord offset = cell.output_net_bounds ? shape.output_offset_dbu.get_x() : shape.input_offset_dbu.get_x();
      const Coord left = box ? box->get_min_x() - offset : desired_x;
      const Coord right = box ? box->get_max_x() - offset : desired_x;
      const auto horizontal_cost = [&](Coord x) { return net_objective ? net_distance(shape, x, true) : std::abs(x - desired_x); };
      auto score_bound = best_distance;
      // A feasible grid seed gives a cost upper bound even before the
      // original ordered interval scan has selected its first placement.
      if (!cell.required_pose && cell.allowed_region_rects.empty() && densities.empty() && !free.empty()) {
        auto interval = interval_at(desired_x);
        for (std::size_t side = 0; interval != free.end() && side < 2U; ++side, ++interval) {
          const auto [lo, hi] = origin_span(*interval);
          if (lo > hi) {
            continue;
          }
          for (const auto& [start, end] : UnreservedOrigins(lo, hi, shape.width_dbu, blocks)) {
            const Coord pitch = band.row->count_x > 1 ? band.row->pitch_x_dbu : 1;
            const Coord base = band.row->origin.get_x();
            const Coord first = std::max<Coord>(0, -FloorDiv(base - start, pitch));
            const Coord last = std::min<Coord>(band.row->count_x - 1, FloorDiv(end - base, pitch));
            if (first <= last) {
              const Coord near = FloorDiv(desired_x - base, pitch);
              const Coord a = base + std::clamp(near, first, last) * pitch;
              const Coord b = base + std::clamp(near + 1, first, last) * pitch;
              score_bound = std::min(score_bound, candidate.distance_y + std::min(horizontal_cost(a), horizontal_cost(b)) + shape.width_dbu);
            }
          }
        }
      }
      auto interval = free.begin();
      if (cell.required_pose) {
        interval = interval_at(search_x);
      } else if (score_bound != std::numeric_limits<Coord>::max()) {
        interval = interval_at(left - (score_bound - candidate.distance_y));
      }
      for (; interval != free.end(); ++interval) {
        score_bound = std::min(score_bound, best_distance);
        if ((cell.required_pose && interval->first > search_x) || interval->first - right > score_bound - candidate.distance_y) {
          break;
        }
        const auto [lo, hi] = origin_span(*interval);
        if (lo > hi || candidate.distance_y + std::max<Coord>({0, left - hi, lo - right}) > score_bound) {
          continue;
        }
        for (const auto& [start, end] : UnreservedOrigins(lo, hi, shape.width_dbu, blocks)) {
          for (const auto& [reg_lo, reg_hi] : AllowedRegionOriginSpans(start, end, shape, band.y, cell.allowed_region_rects)) {
            for (const auto& [span_lo, span_hi] : AllowedOrigins(reg_lo, reg_hi, shape, band.y, densities)) {
              const Coord pitch = band.row->count_x > 1 ? band.row->pitch_x_dbu : 1;
              const Coord base = band.row->origin.get_x();
              const Coord first = std::max<Coord>(0, -FloorDiv(base - span_lo, pitch));
              const Coord last = std::min<Coord>(band.row->count_x - 1, FloorDiv(span_hi - base, pitch));
              if (first > last) {
                continue;
              }
              const auto consider_event = [&](const Coord event) {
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
                  const auto& whites = band.whitespace->intervals;
                  auto white = std::ranges::upper_bound(whites, x, {}, &WhitespaceIndex::Interval::second);
                  for (; white != whites.end() && white->first < x + shape.width_dbu; ++white)
                    overlap -= std::max<Coord>(0, std::min<Coord>(x + shape.width_dbu, white->second) - std::max<Coord>(x, white->first));
                  // Projected occupied length is a geometry-derived movement-risk
                  // proxy in the same DBU units as wire/displacement cost. It cannot
                  // certify external legalization; that stage remains authoritative.
                  const Coord distance = candidate.distance_y + horizontal_cost(x) + overlap;
                  if (distance < best_distance
                      || (distance == best_distance && (overlap < best_overlap || (overlap == best_overlap && displacement < best_displacement)))) {
                    best_distance = distance;
                    best_overlap = overlap;
                    best_displacement = displacement;
                    best = CellPlacement{.origin = PointType(static_cast<int>(x), band.y), .orientation = band.row->orientation, .geometry = shape};
                  }
                }
              };
              // The desired origin is the first event in the exhaustive
              // ordering. Its actual overlap gives a bound before searching
              // for whitespace. No later event can win when the nearest
              // grid point attains the geometric lower bound at zero overlap.
              consider_event(search_x);
              const Coord nearest = FloorDiv(desired_x - base, pitch);
              const Coord first_x = base + std::clamp(nearest, first, last) * pitch;
              const Coord second_x = base + std::clamp(nearest + 1, first, last) * pitch;
              const Coord lower_bound = candidate.distance_y + std::min(std::abs(first_x - desired_x), std::abs(second_x - desired_x));
              if (!net_objective && (best_distance < lower_bound || (best_distance == lower_bound && best_overlap == 0))) {
                continue;
              }
              constexpr std::size_t endpoints_per_net = 2U;
              constexpr std::size_t geometric_events = 1U + endpoints_per_net * 2U;
              constexpr std::size_t whitespace_events_per_seed = 2U;
              boost::container::small_vector<Coord, geometric_events * (1U + whitespace_events_per_seed)> events{search_x};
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
                  const auto& index = *band.whitespace;
                  const auto& whites = index.intervals;
                  const auto pivot = static_cast<int>(std::clamp<Coord>(seed, span_lo, span_hi));
                  const auto middle = static_cast<std::size_t>(std::ranges::lower_bound(whites, pivot, {}, &WhitespaceIndex::Interval::first) - whites.begin());
                  auto low_end = span_lo + shape.width_dbu;
                  auto high_begin = span_hi;
                  if (!net_objective) {
                    // Snapping an event to either neighboring grid slot can
                    // move it by less than one pitch. Farther whitespace
                    // cannot improve the current score, even at zero overlap.
                    const Coord radius = best_distance - candidate.distance_y + pitch;
                    low_end = std::max(low_end, desired_x - radius + shape.width_dbu);
                    high_begin = std::min(high_begin, desired_x + radius);
                  }
                  // A gap can fit an origin in the span exactly when it
                  // meets both endpoint constraints and its own width fits.
                  const auto first_gap
                      = static_cast<std::size_t>(std::ranges::lower_bound(whites, low_end, {}, &WhitespaceIndex::Interval::second) - whites.begin());
                  const auto after_last
                      = static_cast<std::size_t>(std::ranges::upper_bound(whites, high_begin, {}, &WhitespaceIndex::Interval::first) - whites.begin());
                  const auto right = index.find(std::max(first_gap, middle), after_last, shape.width_dbu, false);
                  const auto left = index.find(first_gap, std::min(middle, after_last), shape.width_dbu, true);
                  for (const auto gap : {right, left}) {
                    if (gap < whites.size()) {
                      const Coord begin = std::max<Coord>(whites[gap].first, span_lo);
                      const Coord end = std::min<Coord>(static_cast<Coord>(whites[gap].second) - shape.width_dbu, span_hi);
                      add_event(std::clamp(seed, begin, end));
                    }
                  }
                }
              }
              for (const auto event : std::span<const Coord>(events).subspan(1U)) {
                consider_event(event);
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
      reserve(occupied);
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

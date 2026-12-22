// SPDX-License-Identifier: MulanPSL-2.0
#pragma once

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <string>
#include <vector>

#include "FPInterface.hpp"
#include "common/GeometryTypes.h"
#include "tech/cut_layer/storage/CutLayerStorage.h"

namespace ifp::eccdb_detail {

inline PGCutSpacingRule cutSpacings(const eccdb::TechCutLayerStorage& storage, eccdb::TechCutLayerId cut)
{
  int32_t diff_spacing = -1;
  int32_t same_spacing = -1;
  for (auto id : storage.spacingRules(cut)) {
    const auto& entry = storage.spacingRule(id);
    if (entry.flags & eccdb::TechCutSpacingRuleFlag::kHasAdjacentCuts)
      continue;
    auto& spacing = (entry.flags & eccdb::TechCutSpacingRuleFlag::kSameNet) ? same_spacing : diff_spacing;
    spacing = std::max(spacing, entry.spacing);
  }
  PGCutSpacingRule rule;
  rule.diff_net = std::max(0, diff_spacing);
  // Use the first class of the last same-layer table only in the absence of plain SPACING.
  if (diff_spacing < 0) {
    for (auto id : storage.lef58SpacingTableRules(cut)) {
      const auto& table = storage.lef58SpacingTableRule(id);
      if ((table.flags & eccdb::TechCutLef58SpacingTableRuleFlag::kHasSecondLayer) || !table.class1Count() || !table.class2Count()
          || table.cells.empty())
        continue;
      const auto& cell = table.cells.front();
      const bool prl = table.flags & eccdb::TechCutLef58SpacingTableRuleFlag::kHasPrl;
      rule.diff_net = cell.has_cut_spacing1 ? std::max(0, cell.cut_spacing1) : 0;
      rule.prl = prl ? table.prl : -1;
      rule.prl_spacing = prl && cell.has_cut_spacing2 ? cell.cut_spacing2 : -1;
    }
  }
  rule.has_same_net = same_spacing >= 0;
  rule.same_net = rule.has_same_net ? same_spacing : rule.diff_net;
  return rule;
}

inline int32_t resolveCutPitch(const PGCutSpacingRule& limits, int32_t step, int32_t size, int32_t parallel)
{
  int64_t gap = std::max(1, limits.same_net);
  if (limits.sameNetUsesPrl()) {
    gap = std::max(gap, -int64_t(limits.prl));
    if (parallel > limits.prl)
      gap = std::max<int64_t>(gap, limits.prl_spacing);
  }
  return static_cast<int32_t>(std::clamp<int64_t>(size + gap, step, INT32_MAX));
}

// DEF export centers the array without an ORIGIN offset. For a grid-aligned
// starting edge, the span must have an integral half-span in grid units.
// Try both pitch parities and keep the largest array that fits.
inline std::pair<int32_t, int32_t> fitCutAxis(int64_t available, int32_t size, int32_t min_pitch, int32_t grid)
{
  if (size % grid != 0 || available < size) {
    return {};
  }
  int32_t best_count = 0;
  int32_t best_pitch = 0;
  const int64_t first = (int64_t(min_pitch) + grid - 1) / grid * grid;
  for (int64_t pitch : {first, first + grid}) {
    if (pitch > INT32_MAX) {
      continue;
    }
    int32_t count = 1 + (available - size) / pitch;
    auto aligned = [&](int32_t n) { return ((size + (n - 1) * pitch) / 2) % grid == 0; };
    if (!aligned(count)) {
      --count;
    }
    if (count > best_count && aligned(count)) {
      best_count = count;
      best_pitch = static_cast<int32_t>(pitch);
    }
  }
  return {best_count, best_pitch};
}

// True when a cut of a row_num x col_num array at this pitch breaks the rule:
// it has at least adjacent_cuts cuts closer than cut_within, and one of them is
// closer than the rule spacing. Distances are edge to edge, as in iDRC.
inline bool violatesAdjacentCuts(const eccdb::TechCutSpacingRule& rule, int32_t row_num, int32_t col_num, int32_t cut_size_x,
                                 int32_t cut_size_y, int32_t cut_pitch_x, int32_t cut_pitch_y)
{
  if (!(rule.flags & eccdb::TechCutSpacingRuleFlag::kHasAdjacentCuts) || row_num <= 0 || col_num <= 0 || cut_pitch_x <= 0
      || cut_pitch_y <= 0) {
    return false;
  }
  const int64_t within = rule.adjacent_cut_within;
  const int64_t spacing = rule.spacing;
  if (within <= 0 || spacing <= 0)
    return false;
  if ((col_num == 1 || int64_t{cut_pitch_x} - cut_size_x >= spacing) && (row_num == 1 || int64_t{cut_pitch_y} - cut_size_y >= spacing))
    return false;
  const auto gap = [](int32_t steps, int32_t pitch, int32_t size) { return std::max<int64_t>(0, int64_t{steps} * pitch - size); };
  const int32_t reach_x = static_cast<int32_t>(std::min<int64_t>(col_num - 1, within / cut_pitch_x + 1));
  const int32_t reach_y = static_cast<int32_t>(std::min<int64_t>(row_num - 1, within / cut_pitch_y + 1));
  // The centre cut of the array has the most neighbours; others have a subset.
  const int32_t row = row_num / 2;
  const int32_t col = col_num / 2;
  uint32_t count = 0;
  bool too_close = false;
  for (int32_t dr = -std::min(row, reach_y); dr <= std::min(row_num - row - 1, reach_y); ++dr) {
    for (int32_t dc = -std::min(col, reach_x); dc <= std::min(col_num - col - 1, reach_x); ++dc) {
      if (dr == 0 && dc == 0) {
        continue;
      }
      const int64_t dx = gap(std::abs(dc), cut_pitch_x, cut_size_x);
      const int64_t dy = gap(std::abs(dr), cut_pitch_y, cut_size_y);
      const int64_t distance_sq = dx * dx + dy * dy;
      if (distance_sq < within * within) {
        ++count;
        too_close = too_close || distance_sq < spacing * spacing;
        if (too_close && count >= rule.adjacent_cut_count)
          return true;
      }
    }
  }
  return false;
}

struct CutArrayFit
{
  int32_t row_num = 0;
  int32_t col_num = 0;
  int32_t cut_pitch_x = 0;
  int32_t cut_pitch_y = 0;
};

// Fits a grid-aligned cut array and widens the pitch floor until no
// ADJACENTCUTS rule of the layer binds the resulting array.
inline CutArrayFit resolveCutArray(const eccdb::TechCutLayerStorage& storage, eccdb::TechCutLayerId layer, int32_t cut_size_x,
                                   int32_t cut_size_y, int64_t available_x, int64_t available_y, int32_t min_pitch_x, int32_t min_pitch_y,
                                   int32_t grid)
{
  const auto spacings = storage.spacingRules(layer);
  int32_t floor_x = min_pitch_x;
  int32_t floor_y = min_pitch_y;
  // Each pass strictly raises at least one pitch floor to a rule's spacing,
  // so this ends after at most one pass per ADJACENTCUTS rule.
  while (true) {
    const auto [col_num, cut_pitch_x] = fitCutAxis(available_x, cut_size_x, floor_x, grid);
    const auto [row_num, cut_pitch_y] = fitCutAxis(available_y, cut_size_y, floor_y, grid);
    if (col_num == 0 || row_num == 0) {
      return {};
    }
    bool changed = false;
    for (auto id : spacings) {
      const auto& rule = storage.spacingRule(id);
      if (!violatesAdjacentCuts(rule, row_num, col_num, cut_size_x, cut_size_y, cut_pitch_x, cut_pitch_y)) {
        continue;
      }
      const int32_t next_x
          = static_cast<int32_t>(std::min<int64_t>(INT32_MAX, std::max<int64_t>(floor_x, int64_t(cut_size_x) + rule.spacing)));
      const int32_t next_y
          = static_cast<int32_t>(std::min<int64_t>(INT32_MAX, std::max<int64_t>(floor_y, int64_t(cut_size_y) + rule.spacing)));
      if (next_x > floor_x || next_y > floor_y) {
        floor_x = next_x;
        floor_y = next_y;
        changed = true;
        break;
      }
    }
    if (!changed) {
      return {row_num, col_num, cut_pitch_x, cut_pitch_y};
    }
  }
}

inline uint32_t arrayCutMinimum(const eccdb::TechCutLayerStorage& storage, eccdb::TechCutLayerId cut)
{
  const auto id = storage.arraySpacingRule(cut);
  if (!id)
    return 0;
  const auto& items = storage.arraySpacingRule(id).items;
  // Storage requires strictly increasing ARRAYCUTS counts.
  return items.empty() ? 0 : items.front().array_cut_count;
}

// Each group omits every Nth column, and every Nth row is empty.
// Bits in a row are packed from the most significant bit of each hex digit.
inline std::string cutPattern(uint32_t rows, uint32_t columns, uint32_t period)
{
  if (period <= 1 || rows <= period || columns <= period)
    return {};
  constexpr char hex[] = "0123456789ABCDEF";
  const uint32_t digits = (columns + 3) / 4;
  std::string row(digits, '0');
  unsigned bits = 0;
  for (uint32_t col = 0; col < columns; ++col) {
    if (col % 4 == 0)
      bits = 0;
    if ((col + 1) % period != 0)
      bits |= 8u >> (col % 4);
    row[col / 4] = hex[bits];
  }
  // The R count is one hex digit. Use literal zeros for wider separators.
  const auto repeat = columns / period + 1;
  const auto separator = repeat >= digits && repeat <= 15 ? std::string("R") + hex[repeat] + "0" : std::string(digits, '0');
  std::string pattern;
  for (uint32_t first = 0; first < rows;) {
    if (first)
      pattern += '_';
    const auto count = std::min(rows - first, period - 1);
    for (auto left = count; left;) {
      const auto run = std::min(left, 15u);
      if (left != count)
        pattern += '_';
      pattern += hex[run];
      pattern += '_';
      pattern += row;
      left -= run;
    }
    first += count;
    if (first < rows) {
      pattern += "_1_" + separator;
      ++first;
    }
  }
  return pattern;
}

inline bool validFixedCuts(std::vector<eccdb::Rect>& cuts, const PGCutSpacingRule& rule)
{
  const int64_t spacing = rule.same_net;
  const int64_t prl = -int64_t(rule.prl);
  const int64_t reach = rule.sameNetUsesPrl() ? std::max({spacing, prl, int64_t(rule.prl_spacing)}) : spacing;
  std::ranges::sort(cuts, {}, &eccdb::Rect::ll_x);
  for (size_t i = 0; i < cuts.size(); ++i) {
    const auto& a = cuts[i];
    for (size_t j = i + 1; j < cuts.size(); ++j) {
      const auto& b = cuts[j];
      // Signed gaps preserve parallel overlap for the two iDRC PRL windows.
      const int64_t dx = int64_t(b.ll_x) - a.ur_x;
      if (dx > reach) {
        break;
      }
      const int64_t dy = int64_t(std::max(a.ll_y, b.ll_y)) - std::min(a.ur_y, b.ur_y);
      if ((dx <= 0 && dy <= 0) || (rule.sameNetUsesPrl() && ((dx < prl && dy < rule.prl_spacing) || (dy < prl && dx < rule.prl_spacing)))) {
        return false;
      }
      const int64_t x = std::max<int64_t>(0, dx);
      const int64_t y = std::max<int64_t>(0, dy);
      if (x < spacing && y < spacing && x * x + y * y < spacing * spacing) {
        return false;
      }
    }
  }
  return true;
}

}  // namespace ifp::eccdb_detail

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
#pragma once

#include <algorithm>
#include <boost/container/small_vector.hpp>
#include <cmath>
#include <cstdint>
#include <span>
#include <utility>
#include <vector>

#include "CutLayer.hpp"

namespace irt {

// CutLayer stores negated PRL thresholds; negative extensions shrink the open window.
struct CutSpacingRules
{
  int32_t spacing = 0;
  int32_t prl = 0;
  int32_t prl_spacing = 0;
  int64_t eol_extension = 0;
  int32_t eol_prl_spacing = 0;
  bool adjacent = false;
  int32_t adjacentPRLSpacing() const { return prl_spacing > 0 ? prl_spacing : spacing; }

  int64_t reach() const
  {
    int64_t radius = std::max(0, spacing);
    if (prl_spacing > 0) {
      radius = std::max<int64_t>(radius, adjacent ? prl_spacing : std::max(prl, prl_spacing));
    }
    if (eol_prl_spacing > 0) {
      radius = std::max({radius, eol_extension, int64_t{eol_prl_spacing}});
    }
    return radius;
  }
};

inline CutSpacingRules getCutSpacingRules(const CutLayer& layer, int32_t layer_delta)
{
  if (layer_delta == 0) {
    return {std::max(layer.get_curr_spacing(), layer.get_curr_eol_spacing()), layer.get_curr_prl(), layer.get_curr_prl_spacing(),
            std::abs(int64_t{layer.get_curr_eol_prl()}), layer.get_curr_eol_prl_spacing()};
  }
  if (layer_delta == -1) {
    return {layer.get_below_spacing(),
            layer.get_below_prl(),
            layer.get_below_prl_spacing() > 0 ? layer.get_below_prl_spacing() : layer.get_below_spacing(),
            0,
            0,
            true};
  }
  if (layer_delta == 1) {
    return {layer.get_above_spacing(),
            layer.get_above_prl(),
            layer.get_above_prl_spacing() > 0 ? layer.get_above_prl_spacing() : layer.get_above_spacing(),
            0,
            0,
            true};
  }
  return {};
}

struct CutGaps
{
  CutGaps(const PlanarRect& a, const PlanarRect& b)
      : x(std::max(int64_t{a.get_ll_x()} - b.get_ur_x(), int64_t{b.get_ll_x()} - a.get_ur_x())),
        y(std::max(int64_t{a.get_ll_y()} - b.get_ur_y(), int64_t{b.get_ll_y()} - a.get_ur_y()))
  {
  }

  bool overlap() const { return x <= 0 && y <= 0; }

  bool closerThan(int64_t spacing) const
  {
    const int64_t dx = std::max<int64_t>(0, x);
    const int64_t dy = std::max<int64_t>(0, y);
    return spacing > 0 && dx < spacing && dy < spacing && dx * dx + dy * dy < spacing * spacing;
  }

  bool inWindow(int64_t extension, int32_t spacing) const { return spacing > 0 && ((x < extension && y < spacing) || (x < spacing && y < extension)); }

  int64_t x;
  int64_t y;
};

inline void deduplicateCutRects(std::vector<PlanarRect>& cuts)
{
  std::ranges::sort(cuts, CmpPlanarRectByXASC());
  cuts.erase(std::unique(cuts.begin(), cuts.end()), cuts.end());
}

inline bool hasCutSpacingConflict(const PlanarRect& a, const PlanarRect& b, const CutSpacingRules& rules)
{
  const CutGaps gap(a, b);
  if (rules.adjacent) {
    // Different-layer spacing excludes closed overlap and selects one radius
    // by actual parallel length, including containment and diagonal gaps.
    if (gap.overlap()) {
      return false;
    }
    const int64_t px = int64_t{std::min(a.get_ur_x(), b.get_ur_x())} - std::max(a.get_ll_x(), b.get_ll_x());
    const int64_t py = int64_t{std::min(a.get_ur_y(), b.get_ur_y())} - std::max(a.get_ll_y(), b.get_ll_y());
    return gap.closerThan(std::max(px, py) > -int64_t{rules.prl} ? rules.adjacentPRLSpacing() : rules.spacing);
  }
  return gap.closerThan(rules.spacing) || gap.inWindow(rules.prl, rules.prl_spacing) || gap.inWindow(rules.eol_extension, rules.eol_prl_spacing);
}

// Refine integer sqrt at exact square boundaries; inputs fit in int64_t.
inline int64_t maxCutVerticalGap(int64_t dx, int64_t spacing)
{
  if (spacing <= 0 || dx < 0 || dx >= spacing) {
    return -1;
  }
  const int64_t limit = spacing * spacing - dx * dx - 1;
  int64_t root = static_cast<int64_t>(std::sqrt(static_cast<double>(limit)));
  while (root * root > limit) {
    --root;
  }
  while ((root + 1) * (root + 1) <= limit) {
    ++root;
  }
  return root;
}

// Axis-aligned 1D projection inputs: stationary `a` vs moving `b` translated by +t along the move axis.
struct CutAxisGeometry
{
  int64_t fixed_lo_a = 0;
  int64_t fixed_hi_a = 0;
  int64_t move_lo_a = 0;
  int64_t move_hi_a = 0;
  int64_t fixed_lo_b = 0;
  int64_t fixed_hi_b = 0;
  int64_t move_lo_b = 0;
  int64_t move_hi_b = 0;
};

template <typename Emit>
void emitCutSpacingIntervals(const CutAxisGeometry& g, const CutSpacingRules& rules, Emit&& emit)
{
  const int64_t reach = rules.reach();
  if (reach <= 0) {
    return;
  }
  const int64_t x = std::max(g.fixed_lo_a - g.fixed_hi_b, g.fixed_lo_b - g.fixed_hi_a);
  if (x >= reach) {
    return;
  }
  const int64_t dx = std::max<int64_t>(0, x);
  const int64_t bottom = g.move_lo_a - g.move_hi_b;
  const int64_t top = g.move_hi_a - g.move_lo_b;
  if (rules.adjacent) {
    // Partition signed move-axis gaps at the PRL threshold. An overlap longer
    // than the threshold must fit in both move-axis spans.
    const int64_t px = std::min(g.fixed_hi_a, g.fixed_hi_b) - std::max(g.fixed_lo_a, g.fixed_lo_b);
    const int64_t threshold = -int64_t{rules.prl};
    const bool use_prl_x = px > threshold;
    const bool can_use_prl_y = (g.move_hi_a - g.move_lo_a) > threshold && (g.move_hi_b - g.move_lo_b) > threshold;
    const int64_t min_gap = x <= 0 ? 1 : -((top - bottom) / 2);
    const auto band = [&](int64_t lo, int64_t hi) {
      lo = std::max(lo, min_gap);
      if (lo <= hi) {
        emit(bottom - hi, bottom - lo);
        emit(top + lo, top + hi);
      }
    };
    if (use_prl_x || can_use_prl_y) {
      const int64_t radius = maxCutVerticalGap(dx, rules.adjacentPRLSpacing());
      if (radius >= 0) {
        band(min_gap, use_prl_x ? radius : std::min(radius, int64_t{rules.prl} - 1));
      }
    }
    if (!use_prl_x) {
      const int64_t radius = maxCutVerticalGap(dx, rules.spacing);
      if (radius >= 0) {
        band(can_use_prl_y ? rules.prl : min_gap, radius);
      }
    }
    return;
  }
  const int64_t radius = maxCutVerticalGap(dx, rules.spacing);
  const int64_t min_gap = -((top - bottom) / 2);
  int64_t gap = radius >= 0 ? radius : min_gap - 1;
  const auto include_window = [&](int64_t extension, int32_t spacing) {
    if (spacing > 0 && x < extension) {
      gap = std::max(gap, int64_t{spacing} - 1);
    }
    if (spacing > 0 && x < spacing) {
      gap = std::max(gap, extension - 1);
    }
  };
  include_window(rules.prl, rules.prl_spacing);
  include_window(rules.eol_extension, rules.eol_prl_spacing);
  if (gap >= min_gap) {
    emit(bottom - gap, top + gap);
  }
}

// Emit each covered grid point once per sorted column.
template <typename Fn>
void projectCutSpacingColumns(const PlanarRect& src, std::span<const PlanarRect> cuts, const CutSpacingRules& rules, std::span<const int32_t> xs,
                              std::span<const int32_t> ys, Fn&& fn)
{
  const int64_t reach = rules.reach();
  if (reach <= 0 || cuts.empty() || xs.empty() || ys.empty()) {
    return;
  }
  int64_t left = cuts.front().get_ll_x();
  int64_t right = cuts.front().get_ur_x();
  for (const auto& cut : cuts) {
    left = std::min<int64_t>(left, cut.get_ll_x());
    right = std::max<int64_t>(right, cut.get_ur_x());
  }
  const auto first = std::lower_bound(xs.begin(), xs.end(), src.get_ll_x() - right - reach + 1);
  const auto end = std::upper_bound(first, xs.end(), src.get_ur_x() - left + reach - 1);
  boost::container::small_vector<std::pair<int32_t, int32_t>, 8> rows;
  for (auto it = first; it != end; ++it) {
    rows.clear();
    const auto append = [&](int64_t lo, int64_t hi) {
      if (lo > hi || hi < ys.front() || lo > ys.back()) {
        return;
      }
      const auto begin = std::lower_bound(ys.begin(), ys.end(), lo);
      const auto past = std::upper_bound(begin, ys.end(), hi);
      if (begin != past) {
        rows.emplace_back(begin - ys.begin(), past - ys.begin() - 1);
      }
    };
    for (const auto& cut : cuts) {
      emitCutSpacingIntervals({src.get_ll_x(), src.get_ur_x(), src.get_ll_y(), src.get_ur_y(), int64_t{*it} + cut.get_ll_x(), int64_t{*it} + cut.get_ur_x(),
                               cut.get_ll_y(), cut.get_ur_y()},
                              rules, append);
    }
    if (rows.empty()) {
      continue;
    }
    std::sort(rows.begin(), rows.end());
    const int32_t gx = static_cast<int32_t>(it - xs.begin());
    auto [lo, hi] = rows.front();
    for (size_t i = 1; i < rows.size(); ++i) {
      if (rows[i].first > hi + 1) {
        fn(gx, lo, hi);
        lo = rows[i].first;
      }
      hi = std::max(hi, rows[i].second);
    }
    fn(gx, lo, hi);
  }
}

}  // namespace irt

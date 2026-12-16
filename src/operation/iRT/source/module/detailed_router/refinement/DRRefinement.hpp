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
#include <array>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <stdexcept>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <vector>

#include "AccessPoint.hpp"
#include "DRBoxId.hpp"
#include "DRIterParam.hpp"
#include "LayerCoord.hpp"
#include "LayerRect.hpp"
#include "PlanarRect.hpp"
#include "Segment.hpp"
#include "ViaMaster.hpp"
#include "Violation.hpp"
#include "refinement/RefinementToolkit.hpp"

namespace irt {

class DRBox;
class DRModel;
class DRModelResult;

inline constexpr size_t kDRMegaNetThreshold = 200000;

// Restore each marker's physical layer before deduplicating its routing penalty copies.
inline std::vector<Violation> deduplicatePhysicalViolations(const std::vector<Violation>& violations)
{
  std::set<Violation, CmpViolation> physical_violations;
  for (const auto& violation : violations) {
    Violation physical = violation;
    const int32_t origin_layer = violation.get_origin_layer_idx();
    const bool origin_routing = violation.get_origin_is_routing();
    physical.get_violation_shape().set_layer_idx(origin_layer);
    physical.set_is_routing(origin_routing);
    physical.set_origin_layer(origin_layer, origin_routing);
    physical_violations.insert(std::move(physical));
  }
  return {physical_violations.begin(), physical_violations.end()};
}

inline size_t countPhysicalViolations(const std::vector<Violation>& violations)
{
  return deduplicatePhysicalViolations(violations).size();
}

inline constexpr size_t getScaledFinalCleanRepairLimit(size_t active_net_num)
{
  return std::max<size_t>(64, active_net_num / 400);
}

inline constexpr bool shouldRunFinalCleanRepair(bool connected, size_t before_drc, size_t after_drc, size_t repair_cap)
{
  return connected && after_drc > 0 && (before_drc == 0 || after_drc <= repair_cap);
}

inline constexpr bool shouldRunFocusedRepairFollowUp(bool any_iter_improved, int32_t last_expand_size, int32_t focused_expand_size,
                                                     size_t residual_physical_drc)
{
  if (last_expand_size <= focused_expand_size || residual_physical_drc == 0 || residual_physical_drc > 64) {
    return false;
  }
  return any_iter_improved || last_expand_size >= 2 * int64_t{focused_expand_size};
}

inline std::vector<int32_t> selectAlternativeViaMasterIndices(const std::vector<ViaMaster>& masters, int32_t current_via_idx, int32_t target_layer_idx = -1,
                                                              bool target_is_routing = true)
{
  if (masters.size() <= 1) {
    return {};
  }
  const auto cuts = [](const ViaMaster& master) -> const std::vector<PlanarRect>& {
    return const_cast<ViaMaster&>(master).get_cut_shape_list();
  };
  const auto sameGeometry = [&](const ViaMaster& lhs, const ViaMaster& rhs) {
    return lhs.get_below_enclosure().get_rect() == rhs.get_below_enclosure().get_rect()
           && lhs.get_above_enclosure().get_rect() == rhs.get_above_enclosure().get_rect()
           && std::is_permutation(cuts(lhs).begin(), cuts(lhs).end(), cuts(rhs).begin(), cuts(rhs).end());
  };
  const auto enclosureRank = [](const PlanarRect& cand, const PlanarRect& cur) {
    const int32_t cand_x = cand.getXSpan();
    const int32_t cand_y = cand.getYSpan();
    if (cand_x == cur.getYSpan() && cand_y == cur.getXSpan() && cand_x != cand_y) {
      return 0;
    }
    return cand_x < cur.getXSpan() || cand_y < cur.getYSpan() ? 1 : 2;
  };

  const int32_t cur_idx = (current_via_idx >= 0 && static_cast<size_t>(current_via_idx) < masters.size()) ? current_via_idx : 0;
  const auto& cur = masters[cur_idx];
  const auto& cur_below = cur.get_below_enclosure().get_rect();
  const auto& cur_above = cur.get_above_enclosure().get_rect();
  const size_t base_cut_count = cuts(masters.front()).size();
  const bool target_routing_layer = target_is_routing && target_layer_idx >= 0;
  const bool target_below = target_routing_layer && target_layer_idx == cur.get_below_enclosure().get_layer_idx();
  const bool target_above = target_routing_layer && !target_below && target_layer_idx == cur.get_above_enclosure().get_layer_idx();
  std::vector<std::tuple<int, int, int32_t>> ranked;
  for (size_t i = 0; i < masters.size(); ++i) {
    const int32_t cand_idx = static_cast<int32_t>(i);
    const auto& cand = masters[i];
    if (cand_idx == cur_idx || cuts(cand).size() != base_cut_count || sameGeometry(cand, cur)) {
      continue;
    }
    const auto& below = cand.get_below_enclosure().get_rect();
    const auto& above = cand.get_above_enclosure().get_rect();
    const bool below_changed = below != cur_below;
    const bool above_changed = above != cur_above;
    if ((target_below && !below_changed) || (target_above && !above_changed)) {
      continue;
    }
    if (std::ranges::any_of(ranked, [&](const auto& entry) { return sameGeometry(cand, masters[std::get<2>(entry)]); })) {
      continue;
    }
    const int priority = below_changed != above_changed ? 0 : 1;
    int rank = 2;
    if (!target_above) {
      rank = enclosureRank(below, cur_below);
    }
    if (!target_below) {
      rank = std::min(rank, enclosureRank(above, cur_above));
    }
    ranked.emplace_back(priority, rank, cand_idx);
  }
  std::ranges::sort(ranked);
  std::vector<int32_t> indices;
  indices.reserve(ranked.size());
  for (const auto& entry : ranked) {
    indices.push_back(std::get<2>(entry));
  }
  return indices;
}

struct DRLateStageTracker
{
  int32_t anchor_drc = std::numeric_limits<int32_t>::max();
  int stagnant_iters = 0;
  int32_t severe_anchor_drc = std::numeric_limits<int32_t>::max();
  int severe_stagnant_iters = 0;

  bool observe(int32_t iter, int32_t box_size, int32_t curr_drc, int32_t repair_limit)
  {
    if (curr_drc <= repair_limit) {
      severe_anchor_drc = std::numeric_limits<int32_t>::max();
      severe_stagnant_iters = 0;
    }
    if (box_size < 20 || curr_drc <= 0) {
      return false;
    }

    const int32_t min_meaningful_drop = std::max<int32_t>(4, anchor_drc / 12);
    if (anchor_drc == std::numeric_limits<int32_t>::max() || anchor_drc - curr_drc >= min_meaningful_drop) {
      anchor_drc = curr_drc;
      stagnant_iters = 0;
    } else {
      ++stagnant_iters;
    }
    if (curr_drc <= repair_limit) {
      return iter >= 9 && stagnant_iters >= 2;
    }

    const int32_t min_severe_drop = std::max<int32_t>(4, severe_anchor_drc / 25);
    if (severe_anchor_drc == std::numeric_limits<int32_t>::max() || severe_anchor_drc - curr_drc >= min_severe_drop) {
      severe_anchor_drc = curr_drc;
      severe_stagnant_iters = 0;
    } else {
      ++severe_stagnant_iters;
    }
    return iter >= 11 && severe_stagnant_iters >= 2;
  }
};

std::vector<LayerRect> mergeOverlappingLayerRects(std::vector<LayerRect> rects);

std::set<int32_t> getDisconnectedNets(DRModel& dr_model, const std::vector<int32_t>* candidate_nets = nullptr);

template <typename OwnerColor, typename FinalViolations>
std::vector<Violation> replayDRBoxViolations(const std::vector<Violation>& initial, const std::vector<std::vector<DRBoxId>>& colors, OwnerColor ownerColor,
                                             FinalViolations finalViolations)
{
  std::set<Violation, CmpViolation> violations(initial.begin(), initial.end());
  for (size_t color = 0; color < colors.size(); ++color) {
    std::erase_if(violations, [&](const Violation& violation) { return ownerColor(violation) == static_cast<int>(color); });
    for (const DRBoxId& id : colors[color]) {
      const auto& final = finalViolations(id);
      violations.insert(final.begin(), final.end());
    }
  }
  return {violations.begin(), violations.end()};
}

// Extend only the current wave so windows with overlapping safety margins execute in input order.
inline std::vector<std::vector<size_t>> groupDisjointRepairWaves(const std::vector<PlanarRect>& bounds)
{
  const auto overlaps = [](const PlanarRect& a, const PlanarRect& b) {
    return a.get_ll_x() <= b.get_ur_x() && b.get_ll_x() <= a.get_ur_x() && a.get_ll_y() <= b.get_ur_y() && b.get_ll_y() <= a.get_ur_y();
  };
  std::vector<std::vector<size_t>> waves;
  for (size_t i = 0; i < bounds.size(); ++i) {
    if (waves.empty() || std::ranges::any_of(waves.back(), [&](size_t j) { return overlaps(bounds[i], bounds[j]); })) {
      waves.emplace_back();
    }
    waves.back().push_back(i);
  }
  return waves;
}

inline std::vector<std::vector<size_t>> packDisjointRepairWaves(const std::vector<PlanarRect>& bounds)
{
  const auto overlaps = [](const PlanarRect& a, const PlanarRect& b) {
    return a.get_ll_x() <= b.get_ur_x() && b.get_ll_x() <= a.get_ur_x() && a.get_ll_y() <= b.get_ur_y() && b.get_ll_y() <= a.get_ur_y();
  };
  std::vector<std::vector<size_t>> waves;
  for (size_t i = 0; i < bounds.size(); ++i) {
    auto wave = std::ranges::find_if(
        waves, [&](const auto& indices) { return std::ranges::none_of(indices, [&](size_t j) { return overlaps(bounds[i], bounds[j]); }); });
    if (wave == waves.end()) {
      waves.push_back({i});
    } else {
      wave->push_back(i);
    }
  }
  return waves;
}

struct DRRoutableRepairBoxes
{
  std::vector<PlanarRect> boxes;
  std::vector<PlanarRect> skipped_boxes;
  int32_t min_expand_used = 0;
  int32_t max_expand_used = 0;
};

void mergeAdjacentRepairBoxes(std::vector<PlanarRect>& rects);

inline DRRoutableRepairBoxes buildRoutableRepairBoxes(const std::vector<PlanarRect>& violation_grid_rects, int32_t gcell_x_size, int32_t gcell_y_size,
                                                      int32_t initial_expand_size, int32_t min_expand_size, int32_t max_box_size,
                                                      size_t max_box_violations = std::numeric_limits<size_t>::max())
{
  if (violation_grid_rects.empty() || gcell_x_size <= 0 || gcell_y_size <= 0 || initial_expand_size <= 0 || max_box_size <= 0) {
    return {};
  }
  min_expand_size = std::clamp(min_expand_size, 1, initial_expand_size);
  DRRoutableRepairBoxes result;
  const auto collect = [&](const auto& self, const std::vector<PlanarRect>& subset, int32_t expand_size) -> void {
    std::vector<PlanarRect> merged;
    merged.reserve(subset.size());
    for (const PlanarRect& v : subset) {
      merged.emplace_back(std::clamp<int64_t>(int64_t(v.get_ll_x()) - expand_size, 0, gcell_x_size - 1),
                          std::clamp<int64_t>(int64_t(v.get_ll_y()) - expand_size, 0, gcell_y_size - 1),
                          std::clamp<int64_t>(int64_t(v.get_ur_x()) + expand_size, 0, gcell_x_size - 1),
                          std::clamp<int64_t>(int64_t(v.get_ur_y()) + expand_size, 0, gcell_y_size - 1));
    }
    mergeAdjacentRepairBoxes(merged);
    for (const PlanarRect& rect : merged) {
      const int32_t x_size = rect.getXSpan() + 1;
      const int32_t y_size = rect.getYSpan() + 1;
      const bool fits = x_size <= max_box_size && y_size <= max_box_size;
      if (expand_size > min_expand_size && (!fits || max_box_violations < std::numeric_limits<size_t>::max())) {
        std::vector<PlanarRect> child_subset;
        for (const PlanarRect& v : subset) {
          if (v.get_ll_x() <= rect.get_ur_x() && rect.get_ll_x() <= v.get_ur_x() && v.get_ll_y() <= rect.get_ur_y() && rect.get_ll_y() <= v.get_ur_y()) {
            child_subset.push_back(v);
          }
        }
        if ((!fits && !child_subset.empty()) || (child_subset.size() > max_box_violations && child_subset.size() > 1)) {
          self(self, child_subset, std::max(min_expand_size, expand_size / 2));
          continue;
        }
      }
      if (fits) {
        result.boxes.push_back(rect);
        result.min_expand_used = result.min_expand_used == 0 ? expand_size : std::min(result.min_expand_used, expand_size);
        result.max_expand_used = std::max(result.max_expand_used, expand_size);
      } else if (expand_size == min_expand_size) {
        result.skipped_boxes.push_back(rect);
      }
    }
  };
  collect(collect, violation_grid_rects, initial_expand_size);
  std::sort(result.boxes.begin(), result.boxes.end(), CmpPlanarRectByXASC());
  std::sort(result.skipped_boxes.begin(), result.skipped_boxes.end(), CmpPlanarRectByXASC());
  return result;
}

// Bound residual-violation windows so dense clusters can be repaired in local batches.
inline std::vector<PlanarRect> buildResidualMicroWindows(const std::vector<PlanarRect>& violation_grid_rects, int32_t gcell_x_size, int32_t gcell_y_size,
                                                         int32_t expand_size, int32_t max_box_size, size_t max_windows)
{
  if (violation_grid_rects.empty() || gcell_x_size <= 0 || gcell_y_size <= 0 || expand_size <= 0 || max_box_size <= 0 || max_windows == 0) {
    return {};
  }
  const auto windowAxis = [&](int32_t lower, int32_t upper, int32_t grid_size) {
    auto ll = std::clamp<int64_t>(int64_t{lower} - expand_size, 0, grid_size - 1);
    auto ur = std::clamp<int64_t>(int64_t{upper} + expand_size, 0, grid_size - 1);
    if (ur - ll + 1 > max_box_size) {
      const int32_t width = std::min(max_box_size, grid_size);
      const int64_t mid = (int64_t{lower} + upper) / 2;
      ll = std::clamp<int64_t>(mid - width / 2, 0, grid_size - width);
      ur = ll + width - 1;
    }
    return std::pair{static_cast<int32_t>(ll), static_cast<int32_t>(ur)};
  };
  const auto makeWindow = [&](const PlanarRect& violation) {
    const auto [ll_x, ur_x] = windowAxis(violation.get_ll_x(), violation.get_ur_x(), gcell_x_size);
    const auto [ll_y, ur_y] = windowAxis(violation.get_ll_y(), violation.get_ur_y(), gcell_y_size);
    return PlanarRect(ll_x, ll_y, ur_x, ur_y);
  };
  const size_t violation_count = violation_grid_rects.size();
  using Cell = std::vector<size_t>;
  std::unordered_map<uint64_t, Cell> cells;
  const auto cellKey = [gcell_y_size](int32_t x, int32_t y) { return uint64_t(x) * gcell_y_size + y; };
  struct Candidate
  {
    PlanarRect rect;
    std::vector<size_t> members;
    std::vector<const Cell*> cells;
    size_t first_uncovered = 0;
  };
  std::vector<Candidate> candidates;
  std::map<PlanarRect, size_t, CmpPlanarRectByXASC> candidate_indices;
  for (size_t idx = 0; idx < violation_count; ++idx) {
    const auto& violation = violation_grid_rects[idx];
    const auto rect = makeWindow(violation);
    const auto [entry, inserted] = candidate_indices.try_emplace(rect, candidates.size());
    if (inserted) {
      candidates.push_back({rect, {}, {}});
    }
    candidates[entry->second].members.push_back(idx);
    for (int32_t x = std::max(0, violation.get_ll_x()); x <= std::min(gcell_x_size - 1, violation.get_ur_x()); ++x) {
      for (int32_t y = std::max(0, violation.get_ll_y()); y <= std::min(gcell_y_size - 1, violation.get_ur_y()); ++y) {
        cells[cellKey(x, y)].push_back(idx);
      }
    }
  }
  for (auto& candidate : candidates) {
    const auto& rect = candidate.rect;
    for (int32_t x = rect.get_ll_x(); x <= rect.get_ur_x(); ++x) {
      for (int32_t y = rect.get_ll_y(); y <= rect.get_ur_y(); ++y) {
        if (const auto cell = cells.find(cellKey(x, y)); cell != cells.end()) {
          candidate.cells.push_back(&cell->second);
        }
      }
    }
  }
  std::vector<uint8_t> covered(violation_count, 0);
  std::vector<size_t> seen(violation_count, 0);
  size_t stamp = 0;
  const auto visitUncovered = [&](const Candidate& candidate, const auto& visit) {
    ++stamp;
    for (const Cell* cell : candidate.cells) {
      for (size_t idx : *cell) {
        if (!covered[idx] && seen[idx] != stamp) {
          seen[idx] = stamp;
          visit(idx);
        }
      }
    }
  };
  std::vector<PlanarRect> windows;
  windows.reserve(std::min(violation_count, max_windows));
  while (windows.size() < max_windows) {
    const Candidate* best = nullptr;
    std::tuple<size_t, int32_t, int32_t, size_t> best_score{};
    for (auto& candidate : candidates) {
      while (candidate.first_uncovered < candidate.members.size() && covered[candidate.members[candidate.first_uncovered]]) {
        ++candidate.first_uncovered;
      }
      if (candidate.first_uncovered == candidate.members.size()) {
        continue;
      }
      size_t uncovered_count = 0;
      visitUncovered(candidate, [&](size_t) { ++uncovered_count; });
      const size_t idx = candidate.members[candidate.first_uncovered];
      const auto score = std::tuple{uncovered_count, -candidate.rect.get_ll_x(), -candidate.rect.get_ll_y(), violation_count - idx};
      if (!best || score > best_score) {
        best = &candidate;
        best_score = score;
      }
    }
    if (!best) {
      break;
    }
    const auto& best_rect = best->rect;
    windows.push_back(best_rect);

    PlanarRect inner_core = best_rect;
    if (expand_size >= 2) {
      const int32_t ll_x = std::min(best_rect.get_ur_x(), best_rect.get_ll_x() + (best_rect.get_ll_x() > 0 ? 1 : 0));
      const int32_t ll_y = std::min(best_rect.get_ur_y(), best_rect.get_ll_y() + (best_rect.get_ll_y() > 0 ? 1 : 0));
      inner_core.set_ll(ll_x, ll_y);
      inner_core.set_ur(std::max(ll_x, best_rect.get_ur_x() - (best_rect.get_ur_x() + 1 < gcell_x_size ? 1 : 0)),
                        std::max(ll_y, best_rect.get_ur_y() - (best_rect.get_ur_y() + 1 < gcell_y_size ? 1 : 0)));
    }
    covered[best->members[best->first_uncovered]] = 1;
    visitUncovered(*best, [&](size_t j) {
      const auto& v = violation_grid_rects[j];
      if (inner_core.get_ll_x() <= v.get_ll_x() && v.get_ur_x() <= inner_core.get_ur_x() && inner_core.get_ll_y() <= v.get_ll_y()
          && v.get_ur_y() <= inner_core.get_ur_y()) {
        covered[j] = 1;
      }
    });
  }
  return windows;
}

struct DRResidualMicroPassSpec
{
  int32_t expand_size = 3;
  int32_t max_box_size = 7;
  size_t max_windows = 8;
  size_t max_waves = 6;
  bool conditional = false;
};

inline std::vector<DRResidualMicroPassSpec> planResidualMicroWindowPasses(size_t physical_drc)
{
  if (physical_drc == 0) {
    return {};
  }
  const size_t broad_max_windows = 384;
  const size_t wide_max_windows = 96;
  const size_t broad_max_waves = 18;
  const size_t medium_max_waves = 8;
  const size_t wide_max_waves = 6;
  return {{3, 7, std::clamp<size_t>(physical_drc / 2, 16, broad_max_windows), broad_max_waves, false},
          {4, 9, std::clamp<size_t>(physical_drc / 3, 16, 160), medium_max_waves, false},
          {5, 11, std::clamp<size_t>(physical_drc / 4, 12, wide_max_windows), wide_max_waves, true},
          {3, 7, std::clamp<size_t>(physical_drc / 3, 16, 160), medium_max_waves, true},
          {4, 9, std::clamp<size_t>(physical_drc / 4, 12, wide_max_windows), wide_max_waves, true}};
}

inline constexpr bool isMeaningfulMicroWaveProgress(size_t pass_idx, size_t before_phys_drc, size_t after_phys_drc)
{
  if (after_phys_drc >= before_phys_drc) {
    return false;
  }
  return pass_idx == 0 || before_phys_drc < 100 || before_phys_drc - after_phys_drc >= std::max<size_t>(2, before_phys_drc / 500);
}

inline size_t drMicroWindowRouteBudget(size_t input_physical_drc)
{
  // Saturate the marker count before multiplying to avoid unsigned wraparound.
  const size_t bounded_drc = std::min<size_t>(input_physical_drc, (480 - 180) / 2);
  return std::clamp<size_t>(180 + 2 * bounded_drc, 200, 480);
}

// Penalize a congested layer only if the same-direction layer two levels above is in range and has fewer violations.
inline uint64_t selectCongestedLayerLiftMask(const std::vector<size_t>& layer_violation_counts, int32_t bottom_routing_layer_idx, int32_t top_routing_layer_idx)
{
  uint64_t mask = 0;
  const int32_t start = std::max<int32_t>(0, bottom_routing_layer_idx);
  const int32_t limit = std::min<int32_t>(top_routing_layer_idx, 63);
  const auto count = [&](int32_t layer) { return static_cast<size_t>(layer) < layer_violation_counts.size() ? layer_violation_counts[layer] : size_t{0}; };
  for (int32_t layer = start; layer <= limit && layer + 2 <= limit; ++layer) {
    const size_t cur = count(layer);
    if (cur > 0 && cur > count(layer + 2)) {
      mask |= uint64_t{1} << layer;
    }
  }
  return mask;
}

inline uint64_t selectCongestedSameDirLayerMask(const std::vector<size_t>& layer_violation_counts, const std::vector<uint64_t>& higher_same_dir_layer_mask,
                                                int32_t bottom_routing_layer_idx, int32_t top_routing_layer_idx)
{
  uint64_t mask = 0;
  const int32_t start = std::max(0, bottom_routing_layer_idx);
  const int32_t limit = std::min(top_routing_layer_idx, 63);
  const auto count = [&](int32_t layer) { return static_cast<size_t>(layer) < layer_violation_counts.size() ? layer_violation_counts[layer] : size_t{0}; };
  for (int32_t layer = start; layer < limit && static_cast<size_t>(layer) < higher_same_dir_layer_mask.size(); ++layer) {
    const size_t current = count(layer);
    if (current < 2) {
      continue;
    }
    const size_t max_higher_count = 2 * (current / 3) + (current % 3) / 2;
    const uint64_t within_top = ~uint64_t{0} >> (63 - limit);
    uint64_t higher = higher_same_dir_layer_mask[layer] & within_top & (~uint64_t{1} << layer);
    for (; higher != 0; higher &= higher - 1) {
      const size_t higher_count = count(std::countr_zero(higher));
      if (higher_count == 0 || (current >= 3 && higher_count <= max_higher_count)) {
        mask |= uint64_t{1} << layer;
        break;
      }
    }
  }
  return mask;
}

struct DRCongestedLayerGuidanceWeights
{
  double demotion_weight = 0.0;
  double lift_weight = 0.0;
};

// Bound each soft layer penalty over one GCell span below the iteration's routed-rectangle cost.
inline DRCongestedLayerGuidanceWeights drCongestedLayerGuidanceWeights(double routed_rect_unit, double via_unit, double prefer_wire_unit, double gcell_span_dbu)
{
  if (routed_rect_unit <= 0.0 || via_unit <= 0.0 || prefer_wire_unit <= 0.0 || gcell_span_dbu <= 0.0) {
    return {};
  }
  const double short_unit_per_dbu = routed_rect_unit / (prefer_wire_unit * gcell_span_dbu);
  const double ramp = std::clamp((routed_rect_unit / via_unit - 0.50) / 0.80, 0.40, 1.0);
  return {
      std::min(1.25, 0.95 * ramp * short_unit_per_dbu),
      std::min(0.75, 0.60 * ramp * short_unit_per_dbu),
  };
}

inline constexpr double drSearchViaUnit(int32_t track_pitch_dbu)
{
  return 3.0 * DRWireViaCost::non_prefer_wire_unit * track_pitch_dbu;
}

// Increase the marginal cost of consecutive wrong-way wire after the first pitch, with lower rates on pin-access layers.
// Cleanup allows the base wrong-way rate for the first five pitches on pin-access layers.
inline constexpr double drNonPreferWireCost(int32_t prev_non_prefer_len_dbu, int32_t edge_len_dbu, int32_t track_pitch_dbu, double non_prefer_wire_unit,
                                            bool is_pin_access_layer, bool allow_pin_short_jog = false)
{
  if (edge_len_dbu <= 0) {
    return 0.0;
  }
  if (track_pitch_dbu <= 0) {
    return static_cast<double>(edge_len_dbu) * non_prefer_wire_unit;
  }
  const int64_t pitch = track_pitch_dbu;
  const int64_t start = prev_non_prefer_len_dbu > 0 ? static_cast<int64_t>(prev_non_prefer_len_dbu) : 0;
  const int64_t end = start + static_cast<int64_t>(edge_len_dbu);
  if (allow_pin_short_jog && is_pin_access_layer) {
    const int64_t base_rate_end = 5 * pitch;
    const int64_t base_len = start < base_rate_end ? std::min(end, base_rate_end) - start : 0;
    return non_prefer_wire_unit * (static_cast<double>(base_len) + 4.0 * static_cast<double>(edge_len_dbu - base_len));
  }
  const int64_t band1_end = pitch;
  const int64_t band2_end = 2 * pitch;
  const int64_t len1 = start < band1_end ? std::min(end, band1_end) - start : 0;
  const int64_t b2_start = std::max(start, band1_end);
  const int64_t b2_stop = std::min(end, band2_end);
  const int64_t len2 = b2_stop > b2_start ? b2_stop - b2_start : 0;
  const int64_t b3_start = std::max(start, band2_end);
  const int64_t len3 = end > b3_start ? end - b3_start : 0;
  const double mult2 = is_pin_access_layer ? 3.0 : 4.0;
  const double mult3 = is_pin_access_layer ? 4.0 : 6.0;
  return non_prefer_wire_unit * (static_cast<double>(len1) + mult2 * static_cast<double>(len2) + mult3 * static_cast<double>(len3));
}

enum class DRRouteGeometryMode
{
  kAllPlanarDisplacement,
  kWireOnlyOnSameLayer
};

struct DRRouteGeometry
{
  int64_t wire_dbu = 0;
  int64_t via_steps = 0;

  bool operator==(const DRRouteGeometry&) const = default;

  bool dominates(const DRRouteGeometry& other) const
  {
    return wire_dbu <= other.wire_dbu && via_steps <= other.via_steps && (wire_dbu < other.wire_dbu || via_steps < other.via_steps);
  }
};

inline DRRouteGeometry routeGeometry(const std::vector<Segment<LayerCoord>>& segments, DRRouteGeometryMode mode = DRRouteGeometryMode::kAllPlanarDisplacement)
{
  DRRouteGeometry result;
  for (const auto& segment : segments) {
    const auto& a = segment.get_first();
    const auto& b = segment.get_second();
    if (mode == DRRouteGeometryMode::kAllPlanarDisplacement || a.get_layer_idx() == b.get_layer_idx()) {
      result.wire_dbu += std::abs(int64_t(a.get_x()) - b.get_x()) + std::abs(int64_t(a.get_y()) - b.get_y());
    }
    result.via_steps += std::abs(a.get_layer_idx() - b.get_layer_idx());
  }
  return result;
}

inline DRRouteGeometry routeGeometry(const std::map<int32_t, std::vector<Segment<LayerCoord>>>& routes,
                                     DRRouteGeometryMode mode = DRRouteGeometryMode::kAllPlanarDisplacement)
{
  DRRouteGeometry result;
  for (const auto& [idx, segments] : routes) {
    auto net = routeGeometry(segments, mode);
    result.wire_dbu += net.wire_dbu;
    result.via_steps += net.via_steps;
  }
  return result;
}

DRRouteGeometry routeGeometry(const DRModelResult& result, DRRouteGeometryMode mode = DRRouteGeometryMode::kAllPlanarDisplacement);

// The wire and via acceptance constraints are additive, so merging accepted edits preserves their improvement.
inline std::optional<double> cleanGeometrySaving(const DRRouteGeometry& before, const DRRouteGeometry& after, const DRIterParam& param)
{
  const int64_t wire_saved = before.wire_dbu - after.wire_dbu;
  const int64_t vias_saved = before.via_steps - after.via_steps;
  if (wire_saved < 0) {
    if (param.get_allow_pin_short_jog() && vias_saved > 0) {
      const double wire_growth_cost = static_cast<double>(-wire_saved) * param.get_prefer_wire_unit();
      if (wire_growth_cost <= 0.25 * static_cast<double>(vias_saved) * param.get_via_unit()) {
        const double saving = static_cast<double>(vias_saved) * param.get_via_unit() - wire_growth_cost;
        return saving > 0.0 ? std::optional<double>{saving} : std::nullopt;
      }
    }
    return std::nullopt;
  }
  const double saving
      = static_cast<double>(wire_saved) * param.get_prefer_wire_unit() + static_cast<double>(vias_saved) * acceptanceViaCost(param.get_via_unit());
  return saving > 0.0 ? std::optional<double>{saving} : std::nullopt;
}

inline constexpr bool shouldRunExtraFinalCleanPass(const DRRouteGeometry& before_pass2, const DRRouteGeometry& after_pass2, bool pre_cleaned)
{
  if (after_pass2.wire_dbu > before_pass2.wire_dbu) {
    return false;
  }
  const int64_t wire_saved = before_pass2.wire_dbu - after_pass2.wire_dbu;
  const int64_t via_saved = before_pass2.via_steps - after_pass2.via_steps;
  if (wire_saved <= 0 && via_saved <= 0) {
    return false;
  }
  const int64_t wire_bps = pre_cleaned ? 8 : 3;
  const int64_t via_permille = pre_cleaned ? 8 : 3;
  const bool strong_wire
      = before_pass2.wire_dbu > 0 && wire_saved > 0 && static_cast<__int128>(wire_saved) * 10000 >= static_cast<__int128>(before_pass2.wire_dbu) * wire_bps;
  const bool strong_via
      = before_pass2.via_steps > 0 && via_saved > 0 && static_cast<__int128>(via_saved) * 1000 >= static_cast<__int128>(before_pass2.via_steps) * via_permille;
  return strong_wire || strong_via;
}

// The positive gap between the highest group minimum and lowest group maximum bounds route span from below.
struct DRCleanSpanBounds
{
  int64_t max_of_min_x = std::numeric_limits<int64_t>::min();
  int64_t min_of_max_x = std::numeric_limits<int64_t>::max();
  int64_t max_of_min_y = std::numeric_limits<int64_t>::min();
  int64_t min_of_max_y = std::numeric_limits<int64_t>::max();
  int64_t max_of_min_layer = std::numeric_limits<int64_t>::min();
  int64_t min_of_max_layer = std::numeric_limits<int64_t>::max();
  int64_t min_wire_floor = 0;
  int64_t min_via_floor = 0;
  int group_count = 0;
  bool has_multi_point_group = false;

  void addGroupBounds(int32_t g_min_x, int32_t g_max_x, int32_t g_min_y, int32_t g_max_y, int32_t g_min_layer, int32_t g_max_layer, bool multi_point)
  {
    max_of_min_x = std::max(max_of_min_x, int64_t{g_min_x});
    min_of_max_x = std::min(min_of_max_x, int64_t{g_max_x});
    max_of_min_y = std::max(max_of_min_y, int64_t{g_min_y});
    min_of_max_y = std::min(min_of_max_y, int64_t{g_max_y});
    max_of_min_layer = std::max(max_of_min_layer, int64_t{g_min_layer});
    min_of_max_layer = std::min(min_of_max_layer, int64_t{g_max_layer});
    ++group_count;
    has_multi_point_group |= multi_point;
  }

  void tightenMinBounds(int64_t wire_dbu, int64_t via_steps)
  {
    min_wire_floor = std::max(min_wire_floor, wire_dbu);
    min_via_floor = std::max(min_via_floor, via_steps);
  }

  int64_t minWireDbu() const
  {
    return group_count < 2 ? 0
                           : std::max(min_wire_floor, std::max<int64_t>(0, max_of_min_x - min_of_max_x) + std::max<int64_t>(0, max_of_min_y - min_of_max_y));
  }

  int64_t minViaSteps() const { return group_count < 2 ? 0 : std::max(min_via_floor, std::max<int64_t>(0, max_of_min_layer - min_of_max_layer)); }

  bool isMinimal(int64_t wire_dbu, int64_t via_steps) const
  {
    return group_count >= 2 && wire_dbu <= minWireDbu() && via_steps <= minViaSteps();
  }
};

std::vector<int32_t> selectCleanCandidates(DRBox& box);

inline std::set<int32_t> collectViolationNets(const std::vector<Violation>& violations)
{
  std::set<int32_t> nets;
  for (const auto& violation : violations) {
    for (int32_t net : violation.get_violation_net_set()) {
      if (net >= 0) {
        nets.insert(net);
      }
    }
  }
  return nets;
}

inline std::vector<const Violation*> cleanSubsetBlockingViolations(const std::set<Violation, CmpViolation>& original, size_t original_count,
                                                                   const std::vector<Violation>& current)
{
  std::vector<const Violation*> blocking;
  for (const Violation& violation : current) {
    if (!original.contains(violation)) {
      blocking.push_back(&violation);
    }
  }
  // A higher count also blocks acceptance when the extra markers match existing ones.
  if (blocking.empty() && current.size() > original_count) {
    for (const Violation& violation : current) {
      blocking.push_back(&violation);
    }
  }
  return blocking;
}

// Track conflicts in the cleanup candidate because the saved solution starts at zero DRC.
struct DRCleanProgress
{
  size_t best_count = std::numeric_limits<size_t>::max();
  int64_t work_since_best = 0;
  int64_t work_budget = 0;
  int stagnant_batches = 0;

  bool observe(size_t current_count, size_t conflict_nets, int completed_work, bool more_work)
  {
    if (!more_work || current_count == 0) {
      return false;
    }
    if (current_count < best_count) {
      best_count = current_count;
      work_since_best = 0;
      stagnant_batches = 0;
      // Freeze the work budget at each improvement so new conflicts cannot extend it.
      work_budget = 2 * static_cast<int64_t>(std::max<size_t>(1, conflict_nets));
      return false;
    }
    work_since_best += completed_work;
    ++stagnant_batches;
    return stagnant_batches >= 2 && work_since_best >= work_budget;
  }
};

bool observeCleanProgress(DRCleanProgress& progress, DRBox& box, int completed_work, bool more_work);

struct DRProgressGuard
{
  size_t best_count = std::numeric_limits<size_t>::max();
  size_t best_target_remaining = std::numeric_limits<size_t>::max();
  int64_t work_since_best = 0;
  int64_t work_budget = 0;
  int64_t min_work_budget = 0;
  int64_t max_work_budget = std::numeric_limits<int64_t>::max();
  int reroutes_per_unresolved_net = 2;
  int batches_since_best = 0;
  std::vector<int32_t> first_schedule;
  bool yielded = false;
  bool stop_on_stagnant_budget = false;
  int min_stagnant_batches = 3;
  bool rank_by_physical_drc = false;

  bool observe(size_t current_count, size_t saved_best_count, size_t best_net_count, int completed_work, bool more_work,
               std::optional<size_t> target_remaining = std::nullopt)
  {
    // Freeze the scoped repair targets until the best conflict count drops so migrating markers cannot reset the allowance.
    const bool target_improved
        = target_remaining && saved_best_count == best_count && current_count <= saved_best_count && *target_remaining < best_target_remaining;
    if (saved_best_count < best_count || target_improved) {
      best_count = saved_best_count;
      best_target_remaining = target_remaining.value_or(std::numeric_limits<size_t>::max());
      work_since_best = 0;
      batches_since_best = 0;
      const int64_t raw_budget = reroutes_per_unresolved_net * static_cast<int64_t>(std::max<size_t>(1, best_net_count));
      work_budget = std::min(max_work_budget, std::max(min_work_budget, raw_budget));
      return false;
    }
    work_since_best += completed_work;
    ++batches_since_best;
    const bool regressed = current_count > saved_best_count && current_count - saved_best_count >= saved_best_count;
    const bool stalled_repair = target_remaining && current_count >= saved_best_count;
    const bool stagnant_budget = stop_on_stagnant_budget && current_count >= saved_best_count && batches_since_best >= min_stagnant_batches;
    const bool stop = more_work && batches_since_best >= 2 && work_since_best >= work_budget && (regressed || stalled_repair || stagnant_budget);
    yielded |= stop;
    return stop;
  }
};

enum class DRMiddlePassKind
{
  kNormal,
  kRepair
};

// Identify conflicts by rule, layer type and index, physical GCell, and nets across shifted windows.
using DRMiddleProblem = std::tuple<int, int, bool, int, int, std::vector<int32_t>>;
using DRMiddleProblems = std::set<DRMiddleProblem>;

struct DRMiddleWatch
{
  DRMiddlePassKind kind = DRMiddlePassKind::kNormal;
  DRProgressGuard progress;
  bool require_worse_for_yield = false;
  bool requested = false;
  bool yielded = false;
  int clean_neighbors = 0;
  int batches = 0;
  int stagnant_batches = 0;
  int64_t work = 0;
  int64_t stagnant_work = 0;
  size_t best_count = std::numeric_limits<size_t>::max();
  DRMiddleProblems repeated;
  DRMiddleProblems excluded;
  DRMiddleProblems repair_requests;
  std::shared_ptr<const DRMiddleProblems> shared_excluded;
  DRMiddleProblems repair_targets;
  std::set<int32_t> stagnant_nets;

  bool isExcluded(const DRMiddleProblem& problem) const { return excluded.contains(problem) || (shared_excluded && shared_excluded->contains(problem)); }

  // Called only after a completed batch, never while a path is under construction.
  bool observe(const DRMiddleProblems& problems, int completed_work, bool more_work, bool worse_than_best = false)
  {
    ++batches;
    work += completed_work;
    if (requested) {
      return false;
    }
    if (problems.size() < best_count) {
      repair_requests.clear();
      best_count = problems.size();
      stagnant_batches = 0;
      stagnant_work = 0;
      stagnant_nets.clear();
      repeated = problems;
    } else {
      ++stagnant_batches;
      stagnant_work += completed_work;
      DRMiddleProblems intersection;
      std::set_intersection(repeated.begin(), repeated.end(), problems.begin(), problems.end(), std::inserter(intersection, intersection.end()));
      repeated.swap(intersection);
      if (repeated.empty()) {
        // A different conflict must establish its own persistence history.
        repeated = problems;
        stagnant_batches = 0;
        stagnant_work = 0;
        stagnant_nets.clear();
        repair_requests.clear();
      }
    }
    for (const auto& problem : problems) {
      for (int net : std::get<5>(problem)) {
        if (net >= 0) {
          stagnant_nets.insert(net);
        }
      }
    }
    if (problems.empty() || stagnant_batches < 2 || stagnant_work < 2 * static_cast<int64_t>(std::max<size_t>(1, stagnant_nets.size()))) {
      return false;
    }
    // Persistent conflicts can request direct repair even when no cleanup window is eligible.
    if (kind == DRMiddlePassKind::kNormal) {
      repair_requests = repeated;
    }
    if (clean_neighbors == 0) {
      return false;
    }
    DRMiddleProblems actionable;
    for (const auto& problem : repeated) {
      if (!isExcluded(problem)) {
        actionable.insert(actionable.end(), problem);
      }
    }
    if (actionable.empty()) {
      return false;
    }
    // During cleanup cooldown, yield only if the candidate has regressed from its best result.
    if (require_worse_for_yield && !worse_than_best) {
      return false;
    }
    repeated.swap(actionable);
    requested = true;
    yielded = more_work;
    return yielded;
  }
};

struct DRMiddleController
{
  int cleans = 0;
  int cooldown = 0;
  int budget = 4;
  DRMiddleProblems handled;

  bool mayClean() const { return cooldown == 0 && cleans < budget; }
  void completedNormalPass()
  {
    if (cooldown > 0) {
      --cooldown;
    }
  }
  void recordClean(const DRMiddleProblems& problems, bool useful)
  {
    ++cleans;
    handled.insert(problems.begin(), problems.end());
    cooldown = useful ? 1 : 2;
  }
};

using DRMiddleIntervals = std::vector<std::pair<int32_t, int32_t>>;

inline DRMiddleIntervals mergeMiddleIntervals(DRMiddleIntervals intervals)
{
  for (auto& [a, b] : intervals) {
    if (a > b) {
      std::swap(a, b);
    }
  }
  std::sort(intervals.begin(), intervals.end());
  DRMiddleIntervals result;
  for (auto interval : intervals) {
    if (interval.first == interval.second) {
      continue;
    }
    if (result.empty() || result.back().second < interval.first) {
      result.push_back(interval);
    } else {
      result.back().second = std::max(result.back().second, interval.second);
    }
  }
  return result;
}

// Use merged intervals and report only the wire subspans that changed.
inline DRMiddleIntervals subtractMiddleIntervals(const DRMiddleIntervals& a, const DRMiddleIntervals& b)
{
  DRMiddleIntervals result;
  size_t first = 0;
  for (auto [lo, hi] : a) {
    while (first < b.size() && b[first].second <= lo) {
      ++first;
    }
    for (size_t i = first; i < b.size() && b[i].first < hi; ++i) {
      if (lo < b[i].first) {
        result.emplace_back(lo, b[i].first);
      }
      lo = std::max(lo, b[i].second);
      if (lo >= hi) {
        break;
      }
    }
    if (lo < hi) {
      result.emplace_back(lo, hi);
    }
  }
  return result;
}

// Canonicalize local geometry by net, layer, wire interval, via master, and patch so segment splitting leaves it unchanged.
using DRLocalGeometry = std::vector<std::array<int32_t, 9>>;
using DRRepairRegion = std::array<int32_t, 4>;

struct DRDynamicRepairState
{
  // Remember every attempted local state to prevent repair cycles.
  std::map<DRRepairRegion, std::set<DRLocalGeometry>> attempted;

  bool claim(const DRRepairRegion& region, const DRLocalGeometry& geometry) { return attempted[region].insert(geometry).second; }
};

using DRMiddleBoxSet = std::set<DRBoxId, CmpDRBoxId>;
using DRMiddleRepairScope = DRMiddleBoxSet;

struct DRMiddleGeometryDelta
{
  std::vector<PlanarRect> rects;
  std::set<int32_t> nets;
};

DRMiddleGeometryDelta middleGeometryDelta(const DRModelResult& before, const DRModelResult& after);

bool observeMiddleBatch(DRBox& box, int completed_work, bool more_work);

struct DRRepairAreaCache
{
  bool matchesAreaClearRoute(int32_t net, const std::vector<Segment<LayerCoord>>& wires) const;
  void recordAreaCheck(int32_t net, const std::vector<Segment<LayerCoord>>& wires, bool clear);
  void clear() { decltype(clear_routes){}.swap(clear_routes); }

 private:
  std::unordered_map<int32_t, std::vector<Segment<LayerCoord>>> clear_routes;
};

struct DRWindowRefinement
{
  DRMiddleWatch watch;
  DRRepairAreaCache area;
};

struct DRRepairNoPath : std::runtime_error
{
  explicit DRRepairNoPath(int net) : std::runtime_error("No collision-free repair path"), net(net) {}
  int net;
};

struct DRPeelRouteBudget
{
  size_t total_routes = 0;
  size_t stagnant_routes = 0;
  size_t stagnant_limit = 0;
  size_t total_limit = 0;

  static DRPeelRouteBudget create(size_t initial_conflict_nets, bool has_next_range)
  {
    const size_t nets = std::max<size_t>(1, initial_conflict_nets);
    const size_t stagnant_limit = std::clamp<size_t>(nets * (has_next_range ? 4 : 6), 64, 240);
    const size_t total_limit = std::clamp<size_t>(nets * (has_next_range ? 10 : 16), has_next_range ? 160 : 280, has_next_range ? 480 : 800);
    return {0, 0, stagnant_limit, total_limit};
  }

  bool exhausted() const { return stagnant_routes >= stagnant_limit || total_routes >= total_limit; }

  bool canAfford(size_t routes) const { return !exhausted() && routes <= total_limit - total_routes && routes <= stagnant_limit - stagnant_routes; }

  void recordRoutes(size_t routes)
  {
    total_routes += routes;
    stagnant_routes += routes;
  }

  void recordWin() { stagnant_routes = 0; }
};

struct DRPeelStagnationGuard
{
  size_t max_consecutive_rejects = 64;
  size_t consecutive_rejects = 0;

  void recordWin() { consecutive_rejects = 0; }
  bool recordReject()
  {
    ++consecutive_rejects;
    return exhausted();
  }
  bool exhausted() const { return consecutive_rejects >= max_consecutive_rejects; }
};

inline std::vector<int> drRepairPrimarySeed(const std::vector<int>& task_order, const std::set<int>& original_conflicts)
{
  for (int net : task_order) {
    if (net >= 0 && original_conflicts.contains(net)) {
      return {net};
    }
  }
  return {};
}

// Limit alternate seeds to the initial conflict and keep them in task priority order.
inline std::vector<int> drRepairAlternativeSeeds(const std::vector<int>& task_order, const std::set<int>& original_conflicts,
                                                 const std::vector<int>& first_schedule)
{
  std::set<int> tried(first_schedule.begin(), first_schedule.end());
  std::vector<int> result;
  for (int net : task_order) {
    if (net >= 0 && original_conflicts.contains(net) && tried.insert(net).second) {
      result.push_back(net);
    }
  }
  return result;
}

bool observeRepairProgress(DRProgressGuard& guard, DRBox& box, int completed_work, bool more_work);

}

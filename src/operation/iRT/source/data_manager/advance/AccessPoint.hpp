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
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <functional>
#include <limits>
#include <map>
#include <optional>
#include <utility>
#include <vector>

#include "EXTLayerCoord.hpp"
#include "LayerCoord.hpp"
#include "Orientation.hpp"
#include "PlanarRect.hpp"
#include "RTHeader.hpp"
#include "SortStatus.hpp"
#include "ViaMasterIdx.hpp"

namespace irt {

enum class PALandingTier : uint8_t
{
  kEnclosureInPin = 0,
  kCutInPin = 1,
  kUncertifiedFallback = 2
};

class AccessPoint : public EXTLayerCoord
{
 public:
  AccessPoint() = default;
  AccessPoint(int32_t pin_idx, const LayerCoord& coord)
  {
    _pin_idx = pin_idx;
    set_real_coord(coord);
    set_layer_idx(coord.get_layer_idx());
  }
  ~AccessPoint() = default;
  // getter
  int32_t get_pin_idx() const { return _pin_idx; }
  PALandingTier get_landing_tier() const { return _landing_tier; }
  double get_init_cost() const { return _init_cost; }
  std::vector<ViaMasterIdx>& get_candidate_via_list() { return _candidate_via_list; }
  const std::vector<ViaMasterIdx>& get_candidate_via_list() const { return _candidate_via_list; }
  // setter
  void set_pin_idx(const int32_t pin_idx) { _pin_idx = pin_idx; }
  void set_landing_tier(const PALandingTier landing_tier) { _landing_tier = landing_tier; }
  void set_init_cost(const double init_cost) { _init_cost = init_cost; }
  void set_candidate_via_list(const std::vector<ViaMasterIdx>& candidate_via_list) { _candidate_via_list = candidate_via_list; }
  // function
  LayerCoord getGridLayerCoord() { return LayerCoord(get_grid_coord(), get_layer_idx()); }
  LayerCoord getRealLayerCoord() const { return LayerCoord(get_real_coord(), get_layer_idx()); }

 private:
  int32_t _pin_idx = -1;
  PALandingTier _landing_tier = PALandingTier::kEnclosureInPin;
  double _init_cost = 0.0;
  std::vector<ViaMasterIdx> _candidate_via_list;
};

inline bool accessPointRequiresNonDefaultVia(const AccessPoint& ap, int32_t min_routing_layer_idx = 0,
                                             int32_t max_routing_layer_idx = std::numeric_limits<int32_t>::max())
{
  const auto& vias = ap.get_candidate_via_list();
  if (vias.empty()) {
    return false;
  }

  const int32_t ap_layer_idx = ap.get_layer_idx();
  bool has_above_escape = false;
  bool has_below_escape = false;
  bool has_other_layer = false;
  bool above_escape_has_default = false;
  bool below_escape_has_default = false;
  bool other_layer_has_default = false;
  for (const ViaMasterIdx& via : vias) {
    const int32_t below_layer_idx = via.get_below_layer_idx();
    const bool is_default = via.get_via_idx() == 0;
    if (below_layer_idx == ap_layer_idx) {
      const int64_t target_layer_idx = static_cast<int64_t>(ap_layer_idx) + 1;
      if (target_layer_idx < min_routing_layer_idx || target_layer_idx > max_routing_layer_idx) {
        continue;
      }
      has_above_escape = true;
      above_escape_has_default |= is_default;
    } else if (static_cast<int64_t>(below_layer_idx) + 1 == ap_layer_idx) {
      if (below_layer_idx < min_routing_layer_idx || below_layer_idx > max_routing_layer_idx) {
        continue;
      }
      has_below_escape = true;
      below_escape_has_default |= is_default;
    } else {
      has_other_layer = true;
      other_layer_has_default |= is_default;
    }
  }
  if (!has_above_escape && !has_below_escape && !has_other_layer) {
    return true;
  }
  return (has_above_escape && !above_escape_has_default) || (has_below_escape && !below_escape_has_default)
         || (has_other_layer && !other_layer_has_default);
}

inline int32_t selectDefaultEscapeTargetLayer(int32_t curr_layer_idx, int32_t bottom_routing_layer_idx, int32_t top_routing_layer_idx, int32_t layer_num)
{
  if (layer_num <= 1) {
    return curr_layer_idx;
  }
  const int32_t effective_bottom = std::clamp(bottom_routing_layer_idx, 0, layer_num - 1);
  const int32_t effective_top = std::clamp(top_routing_layer_idx, 0, layer_num - 1);
  if (curr_layer_idx < effective_bottom || curr_layer_idx < effective_top) {
    return curr_layer_idx + 1;
  }
  return curr_layer_idx > effective_bottom ? curr_layer_idx - 1 : curr_layer_idx;
}

struct PinEscapePlan
{
  int32_t target_layer_idx = -1;
  std::optional<int32_t> first_via_below_layer_idx;
  bool isPlanar() const { return !first_via_below_layer_idx.has_value(); }
};

inline PinEscapePlan selectPinEscapePlan(bool is_core, int32_t curr_layer_idx, int32_t bottom_routing_layer_idx, int32_t top_routing_layer_idx,
                                         int32_t layer_num)
{
  if (layer_num <= 1)
    return {curr_layer_idx, std::nullopt};

  const int32_t bottom = std::clamp(bottom_routing_layer_idx, 0, layer_num - 1);
  const int32_t top = std::clamp(top_routing_layer_idx, bottom, layer_num - 1);
  if (!is_core) {
    const int32_t target = std::clamp(curr_layer_idx, bottom, top);
    if (target == curr_layer_idx)
      return {target, std::nullopt};
    return {target, curr_layer_idx < target ? curr_layer_idx : curr_layer_idx - 1};
  }

  int32_t target = curr_layer_idx < top ? curr_layer_idx + 1 : curr_layer_idx - 1;
  if (curr_layer_idx < bottom)
    target = bottom + 1;
  else if (curr_layer_idx > top)
    target = top - 1;

  int32_t adjacent = selectDefaultEscapeTargetLayer(curr_layer_idx, bottom, top, layer_num);
  // A single-layer routing window requires an adjacent layer for core-pin escape.
  if (adjacent == curr_layer_idx)
    adjacent = curr_layer_idx > 0 ? curr_layer_idx - 1 : curr_layer_idx + 1;
  return {std::clamp(target, 0, layer_num - 1), std::min(curr_layer_idx, adjacent)};
}

struct StratifiedPlanarCoord
{
  LayerCoord coord;
  int32_t track_num = 0;
};

inline std::vector<LayerCoord> sampleStratifiedPlanarCoords(const std::vector<StratifiedPlanarCoord>& ranked_coords, int32_t max_candidate_point_num)
{
  if (ranked_coords.empty() || max_candidate_point_num <= 0) {
    return {};
  }

  std::map<LayerCoord, int32_t, CmpLayerCoordByXASC> unique_coords;
  for (const auto& [coord, track_num] : ranked_coords) {
    auto [it, inserted] = unique_coords.try_emplace(coord, track_num);
    if (!inserted) {
      it->second = std::max(it->second, track_num);
    }
  }
  std::map<int32_t, std::vector<LayerCoord>, std::greater<int32_t>> tiers;
  for (const auto& [coord, track_num] : unique_coords) {
    tiers[track_num].push_back(coord);
  }

  const size_t budget = static_cast<size_t>(max_candidate_point_num);
  std::vector<LayerCoord> selected;
  selected.reserve(std::min(budget, unique_coords.size()));
  for (auto& tier_entry : tiers) {
    auto& tier = tier_entry.second;
    const size_t remaining = budget - selected.size();
    if (remaining == 0) {
      break;
    }
    if (tier.size() <= remaining) {
      selected.insert(selected.end(), tier.begin(), tier.end());
      continue;
    }

    const int32_t min_x = tier.front().get_x();
    const int32_t max_x = tier.back().get_x();
    int32_t min_y = tier.front().get_y();
    int32_t max_y = min_y;
    for (const LayerCoord& pt : tier) {
      min_y = std::min(min_y, pt.get_y());
      max_y = std::max(max_y, pt.get_y());
    }
    const int64_t dx = static_cast<int64_t>(max_x) - min_x;
    const int64_t dy = static_cast<int64_t>(max_y) - min_y;
    const auto sortByDominantAxis = [dx, dy](std::vector<LayerCoord>& points) {
      if (dy > dx) {
        std::sort(points.begin(), points.end(), CmpLayerCoordByYASC());
      } else {
        std::sort(points.begin(), points.end(), CmpLayerCoordByXASC());
      }
    };
    std::vector<LayerCoord> picked;
    picked.reserve(remaining);
    const auto stridePick = [&picked](const std::vector<LayerCoord>& sorted_pts, size_t count) {
      const size_t n = sorted_pts.size();
      if (count == 1) {
        picked.push_back(sorted_pts[(n - 1) / 2]);
        return;
      }
      for (size_t j = 0; j < count; ++j) {
        const size_t idx = static_cast<size_t>((static_cast<int64_t>(j) * static_cast<int64_t>(n - 1)) / static_cast<int64_t>(count - 1));
        picked.push_back(sorted_pts[idx]);
      }
    };

    if (remaining == 1 || dx == 0 || dy == 0) {
      sortByDominantAxis(tier);
      stridePick(tier, remaining);
    } else {
      const int32_t k = static_cast<int32_t>(remaining);
      const double ratio = static_cast<double>(dx) / static_cast<double>(dy);
      const double ideal_nx = std::sqrt(static_cast<double>(k) * ratio);
      int32_t nx = static_cast<int32_t>(std::lround(std::clamp(ideal_nx, 1.0, static_cast<double>(k))));
      int32_t ny = std::max(1, k / nx);
      if (ny == 1) {
        nx = k;
      } else if (nx == 1) {
        ny = k;
      }

      std::vector<uint8_t> visited(static_cast<size_t>(nx) * static_cast<size_t>(ny), 0);
      std::vector<LayerCoord> unpicked;
      // Take the first coordinate in sorted order from each occupied bucket.
      for (const LayerCoord& pt : tier) {
        const int32_t gx = std::clamp(static_cast<int32_t>(((static_cast<int64_t>(pt.get_x()) - min_x) * nx) / (dx + 1)), 0, nx - 1);
        const int32_t gy = std::clamp(static_cast<int32_t>(((static_cast<int64_t>(pt.get_y()) - min_y) * ny) / (dy + 1)), 0, ny - 1);
        const size_t bucket = static_cast<size_t>(gy) * static_cast<size_t>(nx) + static_cast<size_t>(gx);
        if (!visited[bucket]) {
          visited[bucket] = 1;
          picked.push_back(pt);
        } else {
          unpicked.push_back(pt);
        }
      }
      if (picked.size() < remaining) {
        sortByDominantAxis(unpicked);
        stridePick(unpicked, remaining - picked.size());
      }
    }
    std::sort(picked.begin(), picked.end(), CmpLayerCoordByXASC());
    selected.insert(selected.end(), picked.begin(), picked.end());
    break;
  }
  return selected;
}

struct PreferredCandidateVia
{
  bool valid;
  std::optional<ViaMasterIdx> via;
};

inline auto candidateViaRank(const ViaMasterIdx& via)
{
  return std::pair{via.get_via_idx(), via.get_below_layer_idx()};
}

inline PreferredCandidateVia selectPreferredCandidateVia(const AccessPoint& candidate, int32_t min_routing_layer_idx, int32_t max_routing_layer_idx)
{
  const auto& vias = candidate.get_candidate_via_list();
  if (vias.empty()) {
    return {true, std::nullopt};
  }
  const int64_t layer = candidate.get_layer_idx();
  bool has_above_default = false;
  bool has_below_default = false;
  std::optional<ViaMasterIdx> best;
  for (const ViaMasterIdx& via : vias) {
    const int64_t below = via.get_below_layer_idx();
    if (!via.isValid() || (below != layer && below + 1 != layer)) {
      continue;
    }
    const int64_t target = below == layer ? layer + 1 : below;
    if (target < min_routing_layer_idx || target > max_routing_layer_idx) {
      continue;
    }
    if (via.get_via_idx() == 0) {
      (below == layer ? has_above_default : has_below_default) = true;
    }
    if (!best || candidateViaRank(via) < candidateViaRank(*best)) {
      best = via;
    }
  }
  if (has_above_default && has_below_default) {
    return {true, std::nullopt};
  }
  return {best.has_value(), best};
}

inline void appendOnTrackAlternates(const AccessPoint& primary, const std::vector<AccessPoint>& candidates, size_t max_candidates,
                                    int32_t min_routing_layer_idx, int32_t max_routing_layer_idx, bool clean_only, std::vector<AccessPoint>& selected)
{
  struct Alternate
  {
    std::optional<ViaMasterIdx> via;
    PALandingTier tier;
  };
  std::map<PlanarCoord, Alternate, CmpPlanarCoordByXASC> alternates;
  for (const AccessPoint& candidate : candidates) {
    if (candidate.get_layer_idx() != primary.get_layer_idx() || candidate.get_init_cost() != 0.0
        || candidate.get_grid_coord() != primary.get_grid_coord()
        || std::any_of(selected.begin(), selected.end(), [&](const AccessPoint& point) { return point.get_real_coord() == candidate.get_real_coord(); })
        || (clean_only && accessPointRequiresNonDefaultVia(candidate, min_routing_layer_idx, max_routing_layer_idx))) {
      continue;
    }
    const auto [valid, via] = selectPreferredCandidateVia(candidate, min_routing_layer_idx, max_routing_layer_idx);
    if (!valid) {
      continue;
    }
    auto [it, inserted] = alternates.try_emplace(candidate.get_real_coord(), Alternate{via, candidate.get_landing_tier()});
    if (!inserted && it->second.via && (!via || candidateViaRank(*via) < candidateViaRank(*it->second.via))) {
      it->second = {via, candidate.get_landing_tier()};
    }
  }

  selected.reserve(std::min(max_candidates, selected.size() + alternates.size()));
  for (bool non_default : {false, true}) {
    while (selected.size() < max_candidates && !alternates.empty()) {
      auto farthest = alternates.end();
      int64_t farthest_distance = -1;
      for (auto it = alternates.begin(); it != alternates.end(); ++it) {
        const auto& [coord, alt] = *it;
        if ((alt.via && alt.via->get_via_idx() > 0) != non_default) {
          continue;
        }
        int64_t nearest_distance = std::numeric_limits<int64_t>::max();
        for (const AccessPoint& point : selected) {
          const int64_t dx = static_cast<int64_t>(coord.get_x()) - point.get_real_x();
          const int64_t dy = static_cast<int64_t>(coord.get_y()) - point.get_real_y();
          nearest_distance = std::min(nearest_distance, std::abs(dx) + std::abs(dy));
        }
        if (nearest_distance > farthest_distance) {
          farthest = it;
          farthest_distance = nearest_distance;
        }
      }
      if (farthest == alternates.end()) {
        break;
      }
      AccessPoint& alternate = selected.emplace_back(primary.get_pin_idx(), LayerCoord(farthest->first, primary.get_layer_idx()));
      alternate.set_grid_coord(primary.get_grid_coord());
      alternate.set_landing_tier(farthest->second.tier);
      if (farthest->second.via) {
        alternate.get_candidate_via_list().push_back(*farthest->second.via);
      }
      alternates.erase(farthest);
    }
  }
}

struct TieredCandidateAccessPoints
{
  std::vector<AccessPoint> candidates;
  size_t early_count = 0;
};

inline TieredCandidateAccessPoints selectTieredOnTrackCandidateAccessPoints(
    const AccessPoint& primary, const std::vector<AccessPoint>& early_candidates, const std::vector<AccessPoint>& clean_candidates,
    size_t max_candidates = 4, int32_t min_routing_layer_idx = 0, int32_t max_routing_layer_idx = std::numeric_limits<int32_t>::max())
{
  if (max_candidates < 2) {
    return {{}, 0};
  }
  // Pin access pays extra for an off-track point, so the on-track ones were worse, for example too close to a neighbour's via.
  if (primary.get_init_cost() > 0.0) {
    return {{}, 0};
  }
  std::vector<AccessPoint> selected{primary};
  appendOnTrackAlternates(primary, early_candidates, max_candidates, min_routing_layer_idx, max_routing_layer_idx, false, selected);
  const size_t early_count = selected.size();
  if (early_count < max_candidates && !clean_candidates.empty()
      && !accessPointRequiresNonDefaultVia(primary, min_routing_layer_idx, max_routing_layer_idx)) {
    appendOnTrackAlternates(primary, clean_candidates, max_candidates, min_routing_layer_idx, max_routing_layer_idx, true, selected);
  }
  if (selected.size() < 2) {
    return {{}, 0};
  }
  return {std::move(selected), early_count};
}

struct CmpAccessPoint
{
  bool operator()(const AccessPoint& a, const AccessPoint& b) const
  {
    SortStatus sort_status = SortStatus::kEqual;

    if (sort_status == SortStatus::kEqual) {
      int32_t a_pin_idx = a.get_pin_idx();
      int32_t b_pin_idx = b.get_pin_idx();
      if (a_pin_idx < b_pin_idx) {
        sort_status = SortStatus::kTrue;
      } else if (a_pin_idx == b_pin_idx) {
        sort_status = SortStatus::kEqual;
      } else {
        sort_status = SortStatus::kFalse;
      }
    }

    if (sort_status == SortStatus::kEqual) {
      int32_t a_layer_idx = a.get_layer_idx();
      int32_t b_layer_idx = b.get_layer_idx();
      if (a_layer_idx < b_layer_idx) {
        sort_status = SortStatus::kTrue;
      } else if (a_layer_idx == b_layer_idx) {
        sort_status = SortStatus::kEqual;
      } else {
        sort_status = SortStatus::kFalse;
      }
    }

    if (sort_status == SortStatus::kEqual) {
      const PlanarCoord& a_real_coord = a.get_real_coord();
      const PlanarCoord& b_real_coord = b.get_real_coord();
      if (a_real_coord != b_real_coord) {
        if (CmpPlanarCoordByXASC()(a_real_coord, b_real_coord)) {
          sort_status = SortStatus::kTrue;
        } else {
          sort_status = SortStatus::kFalse;
        }
      } else {
        sort_status = SortStatus::kEqual;
      }
    }

    if (sort_status == SortStatus::kEqual) {
      const PlanarCoord& a_grid_coord = a.get_grid_coord();
      const PlanarCoord& b_grid_coord = b.get_grid_coord();
      if (a_grid_coord != b_grid_coord) {
        if (CmpPlanarCoordByXASC()(a_grid_coord, b_grid_coord)) {
          sort_status = SortStatus::kTrue;
        } else {
          sort_status = SortStatus::kFalse;
        }
      } else {
        sort_status = SortStatus::kEqual;
      }
    }

    if (sort_status == SortStatus::kTrue) {
      return true;
    } else if (sort_status == SortStatus::kFalse) {
      return false;
    }
    return false;
  }

  bool operator()(const AccessPoint* a, const AccessPoint* b) const { return operator()(*a, *b); }
};

/// Compute relaxed pin-shrink insets for manufacturing-grid micro-shifted via
/// landings when every strict cut-in-pin landing is clipped by adjacent obstacles.
/// Keeps every inset non-negative so the via center stays strictly inside the pin
/// span while allowing enough shift to clear via-enclosure overhang past the cut.
inline std::array<int32_t, 4> computeCutMicroShiftInsets(const std::array<int32_t, 4>& cut_insets,
                                                         const PlanarRect& enclosure,
                                                         int32_t manufacture_grid)
{
  const int32_t mfg_grid = std::max(1, manufacture_grid);
  const std::array<int32_t, 4> overhang{
      std::max(0, -enclosure.get_ll_x() - cut_insets[0]),
      std::max(0, -enclosure.get_ll_y() - cut_insets[1]),
      std::max(0, enclosure.get_ur_x() - cut_insets[2]),
      std::max(0, enclosure.get_ur_y() - cut_insets[3]),
  };
  std::array<int32_t, 4> relaxed = cut_insets;
  for (size_t side = 0; side < 4; ++side) {
    const int32_t cut_i = std::max(0, cut_insets[side]);
    const int32_t max_shift = std::min(cut_i, std::max({mfg_grid, overhang[side], cut_i / 2}));
    relaxed[side] = cut_i - max_shift;
  }
  return relaxed;
}

}  // namespace irt

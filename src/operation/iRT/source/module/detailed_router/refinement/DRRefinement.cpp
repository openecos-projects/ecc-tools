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
#include "DRRefinement.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <compare>
#include <condition_variable>
#include <cstdlib>
#include <exception>
#include <memory>
#include <mutex>
#include <numeric>
#include <ranges>
#include <span>
#include <unordered_map>
#include <unordered_set>

#include "DRCEngine.hpp"
#include "DataManager.hpp"
#include "DetailedRouter.hpp"
#include "GridMap.hpp"
#include "Logger.hpp"
#include "Monitor.hpp"
#include "RTInterface.hpp"
#include "ReplayCapture.h"
#include "Utility.hpp"

namespace irt {

void mergeAdjacentRepairBoxes(std::vector<PlanarRect>& rects)
{
  using Point = boost::geometry::model::point<int64_t, 2, boost::geometry::cs::cartesian>;
  using Box = boost::geometry::model::box<Point>;
  using Entry = std::pair<Box, size_t>;
  const auto bounds = [](const PlanarRect& rect, int64_t padding = 0) {
    return Box(Point(rect.get_ll_x() - padding, rect.get_ll_y() - padding), Point(rect.get_ur_x() + padding, rect.get_ur_y() + padding));
  };

  std::vector<Entry> entries;
  entries.reserve(rects.size());
  for (size_t i = 0; i < rects.size(); ++i) {
    entries.emplace_back(bounds(rects[i]), i);
  }
  boost::geometry::index::rtree<Entry, boost::geometry::index::quadratic<16>> index(entries.begin(), entries.end());
  std::vector<uint8_t> active(rects.size(), 1);
  for (size_t i = 0; i < rects.size(); ++i) {
    if (!active[i]) {
      continue;
    }
    PlanarRect& rect = rects[i];
    index.remove(Entry(bounds(rect), i));
    // Restart the search after merging bounds because the larger rectangle can overlap earlier inputs.
    while (true) {
      const auto found = index.qbegin(boost::geometry::index::intersects(bounds(rect, 1)));
      if (found == index.qend()) {
        break;
      }
      const Entry neighbor = *found;
      index.remove(neighbor);
      active[neighbor.second] = 0;
      const auto& other = rects[neighbor.second];
      rect.set_ll(std::min(rect.get_ll_x(), other.get_ll_x()), std::min(rect.get_ll_y(), other.get_ll_y()));
      rect.set_ur(std::max(rect.get_ur_x(), other.get_ur_x()), std::max(rect.get_ur_y(), other.get_ur_y()));
    }
    index.insert(Entry(bounds(rect), i));
  }

  size_t output = 0;
  for (size_t i = 0; i < rects.size(); ++i) {
    if (active[i]) {
      rects[output++] = rects[i];
    }
  }
  rects.resize(output);
  std::sort(rects.begin(), rects.end(), CmpPlanarRectByXASC());
}

namespace {

struct MaxActiveLevelsGuard
{
  const int previous_levels = omp_get_max_active_levels();
  const bool changed;

  explicit MaxActiveLevelsGuard(int max_threads) : changed(previous_levels < 2 && max_threads > 1)
  {
    if (changed) {
      omp_set_max_active_levels(2);
    }
  }
  ~MaxActiveLevelsGuard()
  {
    if (changed) {
      omp_set_max_active_levels(previous_levels);
    }
  }
};

size_t getActiveDRNetNum(const DRModel& model)
{
  const auto& nets = const_cast<DRModel&>(model).get_dr_net_list();
  const auto& region_route = RTDM.getDatabase().get_region_route();
  size_t active_net_num = nets.size();
  if (region_route.get_enable()) {
    active_net_num = static_cast<size_t>(std::ranges::count_if(nets, [&](const DRNet& net) { return region_route.isActiveNet(net.get_net_idx()); }));
  }
  return active_net_num;
}

int32_t getScaledRepairViolationLimit(size_t active_net_num, int32_t floor_limit)
{
  return std::max<int32_t>(floor_limit, static_cast<int32_t>(active_net_num / 20));
}

std::pair<size_t, size_t> violationScore(const std::vector<Violation>& violations)
{
  return {countPhysicalViolations(violations), violations.size()};
}

PlanarRect getSegmentRect(const Segment<LayerCoord>& segment)
{
  const auto& first = segment.get_first();
  const auto& second = segment.get_second();
  return PlanarRect(std::min(first.get_x(), second.get_x()), std::min(first.get_y(), second.get_y()), std::max(first.get_x(), second.get_x()),
                    std::max(first.get_y(), second.get_y()));
}

std::set<int32_t> collectAdjacentBlockerNets(const DRBox& box, const std::set<int32_t>& conflict_nets, size_t max_blockers)
{
  struct Blocker
  {
    int32_t net_idx;
    size_t hit_count = 0;
    int32_t min_dist = std::numeric_limits<int32_t>::max();
  };
  const auto& result = box.get_curr_result();
  const int32_t pitch = RTDM.getOnlyPitch();
  std::map<int32_t, Blocker> blockers;
  const auto physical_violations = deduplicatePhysicalViolations(result.get_route_violation_list());
  for (const Violation& violation : physical_violations) {
    const auto& shape = violation.get_violation_shape();
    const auto& rect = shape.get_real_rect();
    const PlanarRect query_rect = RTUTIL.getEnlargedRect(rect, 2 * pitch);
    const PlanarCoord center = rect.getMidPoint();
    const int64_t layer = shape.get_layer_idx();
    const int32_t cut_span = violation.get_violation_type() == ViolationType::kDifferentLayerCutSpacing ? 2 : 1;
    for (const auto& [net_idx, segments] : result.get_net_own_result_map()) {
      if (conflict_nets.contains(net_idx)) {
        continue;
      }
      for (const auto& segment : segments) {
        const int32_t l1 = segment.get_first().get_layer_idx();
        const int32_t l2 = segment.get_second().get_layer_idx();
        const int32_t below = std::min(l1, l2);
        // A cut violation spans one or two via levels and the routing layers on either side.
        const int64_t last_layer = layer + cut_span - (l1 != l2);
        const bool matches_layer = violation.get_is_routing() ? (l1 == layer || l2 == layer) : (layer <= below && below <= last_layer);
        if (!matches_layer) {
          continue;
        }
        const PlanarRect seg_rect = getSegmentRect(segment);
        if (RTUTIL.isClosedOverlap(query_rect, seg_rect)) {
          auto& blocker = blockers.try_emplace(net_idx, Blocker{net_idx}).first->second;
          ++blocker.hit_count;
          blocker.min_dist = std::min(blocker.min_dist, RTUTIL.getManhattanDistance(seg_rect.getMidPoint(), center));
        }
      }
    }
  }
  std::vector<Blocker> ranked;
  ranked.reserve(blockers.size());
  for (const auto& [_, blocker] : blockers) {
    ranked.push_back(blocker);
  }
  const size_t count = std::min(max_blockers, ranked.size());
  std::ranges::partial_sort(ranked, ranked.begin() + count, [](const Blocker& lhs, const Blocker& rhs) {
    if (lhs.hit_count != rhs.hit_count) {
      return lhs.hit_count > rhs.hit_count;
    }
    return std::tie(lhs.min_dist, lhs.net_idx) < std::tie(rhs.min_dist, rhs.net_idx);
  });
  std::set<int32_t> selected;
  for (size_t i = 0; i < count; ++i) {
    selected.insert(ranked[i].net_idx);
  }
  return selected;
}

std::vector<int32_t> collectSpatialKnotNeighbors(const DRBox& box, const Violation& violation, const std::set<int32_t>& exclude_nets,
                                                 const std::set<int32_t>& priority_conflict_nets, int32_t margin_pitches, size_t max_neighbors)
{
  struct Neighbor
  {
    int32_t net_idx;
    bool is_conflict;
    size_t hit_count = 0;
    int32_t min_dist = std::numeric_limits<int32_t>::max();
  };
  const auto& shape = violation.get_violation_shape();
  const auto& rect = shape.get_real_rect();
  const PlanarRect query_rect = RTUTIL.getEnlargedRect(rect, margin_pitches * RTDM.getOnlyPitch());
  const PlanarCoord center = rect.getMidPoint();
  const int32_t layer = shape.get_layer_idx();
  const bool include_adjacent_layers = margin_pitches >= 3;
  const bool include_adjacent_cuts = include_adjacent_layers || violation.get_violation_type() == ViolationType::kDifferentLayerCutSpacing;
  std::vector<Neighbor> ranked;
  for (const auto& [net_idx, segments] : box.get_curr_result().get_net_own_result_map()) {
    if (exclude_nets.contains(net_idx)) {
      continue;
    }
    Neighbor neighbor{net_idx, priority_conflict_nets.contains(net_idx)};
    for (const auto& segment : segments) {
      const int32_t l1 = segment.get_first().get_layer_idx();
      const int32_t l2 = segment.get_second().get_layer_idx();
      bool matches_layer;
      if (violation.get_is_routing()) {
        matches_layer = l1 == layer || l2 == layer || (l1 == l2 && include_adjacent_layers && std::abs(l1 - layer) <= 1);
      } else if (l1 == l2) {
        matches_layer = l1 == layer || l1 == layer + 1 || (include_adjacent_layers && layer - 1 <= l1 && l1 <= layer + 2);
      } else {
        matches_layer = std::min(l1, l2) == layer || (include_adjacent_cuts && layer <= std::min(l1, l2) && std::max(l1, l2) <= layer + 2);
      }
      if (!matches_layer) {
        continue;
      }
      const PlanarRect seg_rect = getSegmentRect(segment);
      if (RTUTIL.isClosedOverlap(query_rect, seg_rect)) {
        ++neighbor.hit_count;
        neighbor.min_dist = std::min(neighbor.min_dist, RTUTIL.getManhattanDistance(seg_rect.getMidPoint(), center));
      }
    }
    if (neighbor.hit_count > 0) {
      ranked.push_back(neighbor);
    }
  }
  const size_t count = std::min(max_neighbors, ranked.size());
  std::ranges::partial_sort(ranked, ranked.begin() + count, [](const Neighbor& lhs, const Neighbor& rhs) {
    if (lhs.is_conflict != rhs.is_conflict) {
      return lhs.is_conflict > rhs.is_conflict;
    }
    if (lhs.hit_count != rhs.hit_count) {
      return lhs.hit_count > rhs.hit_count;
    }
    return std::tie(lhs.min_dist, lhs.net_idx) < std::tie(rhs.min_dist, rhs.net_idx);
  });
  std::vector<int32_t> selected;
  selected.reserve(count);
  for (size_t i = 0; i < count; ++i) {
    selected.push_back(ranked[i].net_idx);
  }
  return selected;
}

int64_t coreWireLength(const std::vector<Segment<LayerCoord>>& segments, const PlanarRect& core, uint64_t layer_mask)
{
  int64_t length = 0;
  for (const auto& segment : segments) {
    const int32_t layer = segment.get_first().get_layer_idx();
    if (layer < 0 || layer >= 64 || layer != segment.get_second().get_layer_idx() || (layer_mask & (uint64_t{1} << layer)) == 0) {
      continue;
    }
    const PlanarRect overlap = RTUTIL.getOverlap(core, getSegmentRect(segment));
    length += static_cast<int64_t>(overlap.get_ur_x()) - overlap.get_ll_x() + static_cast<int64_t>(overlap.get_ur_y()) - overlap.get_ll_y();
  }
  return length;
}

std::vector<PlanarRect> getViolationGridRects(const std::vector<Violation>& violations, ScaleAxis& gcell_axis)
{
  std::vector<PlanarRect> rects;
  rects.reserve(violations.size());
  for (const auto& violation : violations) {
    rects.push_back(RTUTIL.getClosedGCellGridRect(violation.get_violation_shape().get_real_rect(), gcell_axis));
  }
  return rects;
}

std::vector<PlanarRect> getOverlappingViolationRects(const std::vector<PlanarRect>& violation_rects, const std::vector<PlanarRect>& bounds)
{
  std::vector<PlanarRect> overlapping;
  std::ranges::copy_if(violation_rects, std::back_inserter(overlapping), [&](const PlanarRect& violation) {
    return std::ranges::any_of(bounds, [&](const PlanarRect& rect) { return RTUTIL.isClosedOverlap(violation, rect); });
  });
  return overlapping;
}

struct RankedRepairBox
{
  PlanarRect rect;
  size_t violation_count;
};

std::vector<RankedRepairBox> rankRepairBoxes(const std::vector<PlanarRect>& boxes, const std::vector<PlanarRect>& violation_grid_rects, size_t min_violations,
                                             size_t max_boxes)
{
  std::vector<RankedRepairBox> ranked;
  ranked.reserve(boxes.size());
  for (const auto& rect : boxes) {
    const auto count = std::ranges::count_if(violation_grid_rects, [&](const PlanarRect& grid_rect) { return RTUTIL.isClosedOverlap(grid_rect, rect); });
    if (static_cast<size_t>(count) >= min_violations) {
      ranked.push_back({rect, static_cast<size_t>(count)});
    }
  }
  const size_t selected_count = std::min(max_boxes, ranked.size());
  std::ranges::partial_sort(ranked, ranked.begin() + selected_count, [](const RankedRepairBox& lhs, const RankedRepairBox& rhs) {
    if (lhs.violation_count != rhs.violation_count) {
      return lhs.violation_count > rhs.violation_count;
    }
    return CmpPlanarRectByXASC()(lhs.rect, rhs.rect);
  });
  ranked.resize(selected_count);
  return ranked;
}

template <typename Map>
void restoreMapEntry(Map& target, const Map& source, int32_t net)
{
  if (auto found = source.find(net); found != source.end()) {
    target[net] = found->second;
  } else {
    target.erase(net);
  }
}

void restoreCleanupNet(DRModelResult& result, const DRModelResult& original, int32_t net_idx)
{
  result.bumpGeometryVersion();
  result.invalidateFullRouteViolations();
  restoreMapEntry(result.get_net_detailed_result_map(), original.get_net_detailed_result_map(), net_idx);
  restoreMapEntry(result.get_net_detailed_patch_map(), original.get_net_detailed_patch_map(), net_idx);
}

struct DRMiddleOutcome
{
  DRMiddleProblems stalled;
  std::vector<PlanarRect> repaired_regions;
};

struct DRMiddlePass
{
  GridMap<DRWindowRefinement> windows;
  DRMiddlePassKind kind = DRMiddlePassKind::kNormal;
  DRIterParam clean_param;
  std::shared_ptr<const DRMiddleProblems> shared_excluded;
  DRMiddleProblems requests;
  DRMiddleProblems repair_requests;
  DRMiddleBoxSet yielded_ids;
  bool require_worse_for_yield = false;
  int requested_boxes = 0;
  int yielded_boxes = 0;
  int64_t work = 0;
};

}

std::vector<LayerRect> mergeOverlappingLayerRects(std::vector<LayerRect> rects)
{
  const auto key = [](const LayerRect& rect) { return std::tuple{rect.get_layer_idx(), rect.get_ll_x(), rect.get_ll_y(), rect.get_ur_x(), rect.get_ur_y()}; };
  std::ranges::sort(rects, {}, key);
  std::vector<LayerRect> merged;
  merged.reserve(rects.size());
  size_t layer_begin = 0;
  for (LayerRect& rect : rects) {
    if (!merged.empty() && rect.get_layer_idx() != merged.back().get_layer_idx()) {
      layer_begin = merged.size();
    }
    for (size_t i = layer_begin; i < merged.size();) {
      if (RTUTIL.isClosedOverlap(rect, merged[i])) {
        ids::extendRegionBounds(rect, merged[i]);
        merged[i] = merged.back();
        merged.pop_back();
        i = layer_begin;
      } else {
        ++i;
      }
    }
    merged.push_back(rect);
  }
  std::ranges::sort(merged, {}, key);
  return merged;
}

struct FinalCleanPassState;

struct DRRefinementImpl
{
  explicit DRRefinementImpl(DetailedRouter& router) : _router(router) {}

  bool routeOptimizedDRModel(DRModel& dr_model, std::vector<DRIterParam>& normal_params, std::vector<DRIterParam>& repair_params);
  bool routeNormalBoxes(DRModel& model);

 private:
  DetailedRouter& _router;

  struct ViaSite
  {
    int32_t net_idx;
    int32_t below_layer_idx;
    int32_t x;
    int32_t y;

    auto operator<=>(const ViaSite&) const = default;
    PlanarCoord coord() const { return PlanarCoord(x, y); }
  };
  struct ViaTouches
  {
    size_t count = 0;
    int32_t routing_layer = -1;

    void add(const Violation& violation)
    {
      const int32_t layer = violation.get_is_routing() ? violation.get_violation_shape().get_layer_idx() : -1;
      if (count == 0) {
        routing_layer = layer;
      } else if (routing_layer != layer) {
        routing_layer = -1;
      }
      ++count;
    }
  };
  using ViaPair = std::pair<ViaSite, ViaSite>;
  struct ViaCandidates
  {
    std::map<ViaSite, ViaTouches> sites;
    std::set<ViaPair> pairs;
  };
  struct ViaLayerBoxes
  {
    PlanarRect below;
    PlanarRect above;
    std::map<int32_t, PlanarRect> cuts;
  };
  struct ViaMasterEdit
  {
    using SavedSegment = std::pair<Segment<LayerCoord>*, ViaMasterIdx>;
    ViaSite site;
    std::vector<SavedSegment> own;
    std::vector<SavedSegment> components;
  };
  struct DRViaOptStats
  {
    size_t single_wins = 0;
    size_t pair_wins = 0;

    size_t wins() const { return single_wins + pair_wins; }
  };

  static bool isAPConstrainedVia(DRModel& model, const ViaSite& site, const LayerCoord& first, const LayerCoord& second);
  static std::vector<ViaLayerBoxes> getViaLayerBoxes();
  static bool touchesVia(const ViaSite& site, const Violation& violation, const ViaLayerBoxes& boxes);
  static ViaCandidates collectViaCandidates(DRModel& model, const DRBox& box, const std::vector<Violation>& violations,
                                            const std::vector<ViaLayerBoxes>& layer_boxes, int32_t pitch, bool collect_pairs);
  static std::vector<ViaSite> rankViaSites(const std::map<ViaSite, ViaTouches>& sites, size_t limit);
  static std::vector<LayerRect> getViaCheckRegions(std::span<const ViaSite> sites, int32_t margin);
  static ViaMasterEdit saveViaMasterEdit(DRBox& box, const ViaSite& site, bool update_graph);
  static std::vector<int32_t> getViaAlternatives(const ViaMasterEdit& edit, int32_t routing_layer);
  void applyViaMasterOwnOnly(DRBox& box, const ViaMasterEdit& edit, std::optional<int32_t> via_idx);
  void commitViaMasterToGraph(DRBox& box, const ViaMasterEdit& edit, int32_t accepted_via_idx);
  std::vector<Violation> getLocalViaViolations(DRBox& box, const std::set<int32_t>& subset_nets, const std::vector<LayerRect>& check_regions);
  std::vector<Violation> getSubsetViolationsFast(DRBox& box, const std::set<int32_t>& subset_nets);
  std::optional<int32_t> trySingleViaMaster(DRBox& box, const ViaMasterEdit& edit, int32_t routing_layer, const std::set<int32_t>& subset_nets,
                                            int32_t check_margin);
  DRViaOptStats optimizeBoxViaMasters(DRModel& model, DRBox& box, std::vector<Violation>& cur_violations, bool update_graph, size_t max_passes = 2,
                                      size_t max_single_vias = 48, size_t max_pairs = 24);

  class DRBoxDAGSchedule;
  void runDRIteration(DRModel& model, int iter, DRIterParam& param, DRMiddlePass* pass = nullptr, const DRMiddleRepairScope* repair_scope = nullptr);
  void scopeMegaCleanPass(DRModel& model);
  void filterMiddleRepairSchedule(DRModel& model, const DRMiddleRepairScope& scope);
  std::vector<PlanarRect> runScopedMiddleRepair(DRModel& model, int iter, DRIterParam& param, const DRMiddlePass& interrupted,
                                                const DRMiddleGeometryDelta& clean_delta);
  void prepareMiddlePass(DRModel& model, DRMiddlePass& pass);
  void collectMiddlePass(DRModel& model, DRMiddlePass& pass);
  DRMiddleOutcome runMiddleAwareIteration(DRModel& model, int iter, DRIterParam& param, DRIterParam& clean_param, DRMiddleController& controller);
  void runDynamicRepair(DRModel& model, int iter, DRIterParam& param, const DRMiddleOutcome& outcome, DRDynamicRepairState& state);
  void routeCleanBoxes(DRModel& model, bool merge_violations, const char* label, FinalCleanPassState* pass_state = nullptr);
  void ensureFullRouteViolations(DRModel& model);
  void repairViolation(DRModel& dr_model, std::vector<DRIterParam>& repair_params);
  void routeDynamicRepairWindow(DRModel& model, DRBox& box);
  DRBoxResult routeRepairWindowPrepared(DRModel& model, DRBox& prepared, bool has_next_range, int inner_seed_threads = 1,
                                        const std::atomic<int32_t>* active_box_counter = nullptr);
  bool evacuateHotspotClusters(DRModel& dr_model, DRIterParam& base_param, int32_t stage_iter, bool allow_parallel = true);
  bool runPreRepairClean(DRModel& dr_model);
  void repairFinalCleanViolations(DRModel& model, const std::vector<Violation>& new_violations, const DRIterParam& base_param);
  bool runFinalClean(DRModel& dr_model, bool pre_cleaned, bool single_pass_clean_only = false);
  bool runResidualMicroWindowRepair(DRModel& dr_model);
};

namespace {

std::optional<DRCleanSpanBounds> taskLowerBound(const DRTask& task)
{
  DRCleanSpanBounds bounds;
  const auto& groups = task.get_dr_group_list();
  for (const auto& group : groups) {
    const auto& points = group.get_coord_direction_map();
    if (points.empty()) {
      return std::nullopt;
    }
    const auto& first = points.begin()->first;
    int32_t min_x = first.get_x();
    int32_t max_x = min_x;
    int32_t min_y = first.get_y();
    int32_t max_y = min_y;
    int32_t min_layer = first.get_layer_idx();
    int32_t max_layer = min_layer;
    for (const auto& [point, directions] : points) {
      min_x = std::min(min_x, point.get_x());
      max_x = std::max(max_x, point.get_x());
      min_y = std::min(min_y, point.get_y());
      max_y = std::max(max_y, point.get_y());
      min_layer = std::min(min_layer, point.get_layer_idx());
      max_layer = std::max(max_layer, point.get_layer_idx());
    }
    bounds.addGroupBounds(min_x, max_x, min_y, max_y, min_layer, max_layer, points.size() != 1);
  }
  if (groups.size() == 2 && bounds.has_multi_point_group) {
    const auto& p0 = groups[0].get_coord_direction_map();
    const auto& p1 = groups[1].get_coord_direction_map();
    if (p0.size() <= 64 / p1.size()) {
      int64_t exact_min_wire = std::numeric_limits<int64_t>::max();
      int64_t exact_min_via = std::numeric_limits<int64_t>::max();
      for (const auto& [a, a_directions] : p0) {
        for (const auto& [b, b_directions] : p1) {
          exact_min_wire = std::min(exact_min_wire, std::abs(int64_t{a.get_x()} - b.get_x()) + std::abs(int64_t{a.get_y()} - b.get_y()));
          exact_min_via = std::min(exact_min_via, std::abs(int64_t{a.get_layer_idx()} - b.get_layer_idx()));
        }
      }
      bounds.tightenMinBounds(exact_min_wire, exact_min_via);
    }
  }
  return bounds.group_count >= 2 ? std::optional{bounds} : std::nullopt;
}

std::optional<DRRouteGeometry> taskRouteGeometry(DRBox& box, const DRTask& task)
{
  const auto& components = box.get_net_component_result_map();
  const auto net = components.find(task.get_net_idx());
  if (net == components.end()) {
    return std::nullopt;
  }
  const auto component = net->second.find(task.get_component_idx());
  if (component == net->second.end() || component->second.empty()) {
    return std::nullopt;
  }
  return routeGeometry(component->second);
}

}

std::vector<int32_t> selectCleanCandidates(DRBox& box)
{
  struct CleanCandidate
  {
    bool needs_clean = false;
    double excess_cost = 0.0;
  };

  const auto& param = *box.get_dr_iter_param();
  std::vector<int32_t> order;
  std::map<int32_t, CleanCandidate> net_candidates;
  for (int32_t index : box.get_task_order_list()) {
    const auto& task = box.get_dr_task_list()[index];
    const int32_t net_idx = task.get_net_idx();
    auto [entry, inserted] = net_candidates.try_emplace(net_idx);
    if (inserted) {
      order.push_back(net_idx);
    }
    auto& candidate = entry->second;
    const auto bounds = taskLowerBound(task);
    const auto geometry = bounds ? taskRouteGeometry(box, task) : std::nullopt;
    if (!bounds || !geometry) {
      // Keep unknown components eligible without guessing their excess cost.
      candidate.needs_clean = true;
      continue;
    }
    candidate.needs_clean |= !bounds->isMinimal(geometry->wire_dbu, geometry->via_steps);
    const int64_t excess_wire = std::max<int64_t>(0, geometry->wire_dbu - bounds->minWireDbu());
    const int64_t excess_via = std::max<int64_t>(0, geometry->via_steps - bounds->minViaSteps());
    candidate.excess_cost += excess_wire * param.get_prefer_wire_unit() + excess_via * param.get_via_unit();
  }
  std::vector<std::pair<int32_t, double>> ranked;
  ranked.reserve(order.size());
  for (int32_t net : order) {
    const auto& candidate = net_candidates.at(net);
    if (candidate.needs_clean) {
      ranked.emplace_back(net, candidate.excess_cost);
    }
  }
  std::stable_sort(ranked.begin(), ranked.end(), [](const auto& a, const auto& b) { return a.second > b.second; });
  std::vector<int32_t> candidates;
  candidates.reserve(ranked.size());
  for (const auto& [net, excess_cost] : ranked) {
    candidates.push_back(net);
  }
  return candidates;
}

bool observeCleanProgress(DRCleanProgress& progress, DRBox& box, int completed_work, bool more_work)
{
  const auto& violations = box.get_curr_result().get_route_violation_list();
  const auto conflict_nets = collectViolationNets(violations);
  return progress.observe(violations.size(), conflict_nets.size(), completed_work, more_work);
}

namespace {

DRRouteGeometry netGeometry(const DRBoxResult& result, int32_t net)
{
  const auto& routes = result.get_net_own_result_map();
  auto found = routes.find(net);
  return found == routes.end() ? DRRouteGeometry() : routeGeometry(found->second);
}

void restoreNet(DRBox& box, const DRBoxResult& original, int32_t net)
{
  auto& candidate = box.get_curr_result();
  box.markDRCCacheNetDirty(net);
  // Restore each net with all its local components, via masters, and patches.
  restoreMapEntry(candidate.get_net_own_result_map(), original.get_net_own_result_map(), net);
  restoreMapEntry(candidate.get_net_own_patch_map(), original.get_net_own_patch_map(), net);
}

}

bool DetailedRouter::retainCleanSubset(DRBox& box)
{
  // Keep the saved result immutable until a subset is accepted.
  const DRBoxResult& original = box.get_best_result();
  if (!original.get_valid()) {
    RTLOG.error(Loc::current(), "Clean subset requires a saved box result");
  }
  const auto& orig_violations = original.get_route_violation_list();
  const std::set<Violation, CmpViolation> orig_violation_set(orig_violations.begin(), orig_violations.end());
  const auto frozen_nets = collectViolationNets(orig_violations);
  // Clear the routed index before subset recovery replaces vectors it borrows.
  box.get_routed_shape_index().clear();
  auto& candidate = box.get_curr_result();
  std::set<int32_t> nets;
  for (const auto& [net, _] : original.get_net_own_result_map()) {
    nets.insert(net);
  }
  for (const auto& [net, _] : candidate.get_net_own_result_map()) {
    nets.insert(net);
  }
  for (const auto& [net, _] : original.get_net_own_patch_map()) {
    nets.insert(net);
  }
  for (const auto& [net, _] : candidate.get_net_own_patch_map()) {
    nets.insert(net);
  }
  const auto& param = *box.get_dr_iter_param();
  std::map<int32_t, double> retained;
  for (int32_t net : nets) {
    if (frozen_nets.contains(net)) {
      restoreNet(box, original, net);
      continue;
    }
    auto old = netGeometry(original, net);
    auto now = netGeometry(candidate, net);
    if (auto saving = cleanGeometrySaving(old, now, param)) {
      retained.emplace(net, *saving);
    } else {
      restoreNet(box, original, net);
    }
  }
  const auto before = routeGeometry(original.get_net_own_result_map());
  // Each failed subset check removes at least one changed net.
  auto& curr_violations = candidate.get_route_violation_list();
  while (!retained.empty()) {
    curr_violations = getIncrementalBoxRouteViolationList(box);
    const auto blocking = cleanSubsetBlockingViolations(orig_violation_set, orig_violations.size(), curr_violations);
    if (blocking.empty()) {
      auto after = routeGeometry(candidate.get_net_own_result_map());
      if (!cleanGeometrySaving(before, after, param)) {
        RTLOG.error(Loc::current(), "Clean subset lost its geometry improvement");
      }
      if (updateBestResult(box)) {
        return true;
      }
      break;
    }
    std::set<int32_t> restore;
    for (const Violation* violation : blocking) {
      int32_t selected = -1;
      double smallest_saving = std::numeric_limits<double>::infinity();
      for (int32_t net : violation->get_violation_net_set()) {
        auto found = retained.find(net);
        if (found != retained.end() && found->second < smallest_saving) {
          selected = net;
          smallest_saving = found->second;
        }
      }
      if (selected < 0) {
        candidate = original;
        box.invalidateDRCCacheOwn();
        return false;
      }
      restore.insert(selected);
    }
    for (int32_t net : restore) {
      restoreNet(box, original, net);
      retained.erase(net);
    }
  }
  candidate = original;
  box.invalidateDRCCacheOwn();
  return false;
}

bool observeRepairProgress(DRProgressGuard& guard, DRBox& box, int completed_work, bool more_work)
{
  const auto& best = box.get_best_result();
  if (!best.get_valid()) {
    return false;
  }
  const auto& current_violations = box.get_curr_result().get_route_violation_list();
  const auto& best_violations = best.get_route_violation_list();
  const auto best_nets = collectViolationNets(best_violations);
  const size_t current_count = guard.rank_by_physical_drc ? countPhysicalViolations(current_violations) : current_violations.size();
  const size_t best_count = guard.rank_by_physical_drc ? countPhysicalViolations(best_violations) : best_violations.size();
  if (!guard.observe(current_count, best_count, best_nets.size(), completed_work, more_work)) {
    return false;
  }
#pragma omp critical(irt_parallel_dr_log)
  {
    RTLOG.info(Loc::current(), "RepairProgress expand box=", box.get_dr_box_id().get_x(), ",", box.get_dr_box_id().get_y(),
               " best_drc=", best_violations.size(), " current_drc=", current_violations.size(), " stagnant_batches=", guard.batches_since_best,
               " work_since_best=", guard.work_since_best, " work_budget=", guard.work_budget, "; restore best and yield this repair attempt");
  }
  return true;
}

namespace {
using WireKey = std::tuple<int32_t, int32_t, bool, int32_t>;  // net, layer, horizontal, fixed coordinate
using ViaKey = std::tuple<int32_t, int32_t, int32_t, int32_t, int32_t, int32_t, int32_t>;
using PatchKey = std::tuple<int32_t, int32_t, int32_t, int32_t, int32_t, int32_t>;
struct Geometry
{
  std::map<WireKey, DRMiddleIntervals> wires;
  std::map<ViaKey, Segment<LayerCoord>> vias;
  std::set<PatchKey> patches;
};

template <typename Wires, typename Patches>
Geometry canonicalGeometry(const Wires& wires, const Patches& patches_by_net, const PlanarRect* region)
{
  Geometry geometry;
  for (const auto& [net, segments] : wires) {
    for (const auto& segment : segments) {
      if (region) {
        bool overlaps = false;
        auto shape_segment = segment;
        for (const auto& shape : RTDM.getNetDetailedShapeList(net, shape_segment)) {
          overlaps |= RTUTIL.isClosedOverlap(*region, shape.get_rect());
        }
        if (!overlaps) {
          continue;
        }
      }
      const auto& a = segment.get_first();
      const auto& b = segment.get_second();
      if (a.get_layer_idx() != b.get_layer_idx() || a.get_planar_coord() == b.get_planar_coord()) {
        const auto& master = segment.get_via_master_idx();
        geometry.vias.emplace(ViaKey{net, a.get_x(), a.get_y(), std::min(a.get_layer_idx(), b.get_layer_idx()), std::max(a.get_layer_idx(), b.get_layer_idx()),
                                     master.get_below_layer_idx(), master.get_via_idx()},
                              segment);
      } else {
        bool horizontal = a.get_y() == b.get_y();
        if (!horizontal && a.get_x() != b.get_x()) {
          RTLOG.error(Loc::current(), "Non-Manhattan wire in middle clean geometry comparison");
        }
        int32_t lo = std::min(horizontal ? a.get_x() : a.get_y(), horizontal ? b.get_x() : b.get_y());
        int32_t hi = std::max(horizontal ? a.get_x() : a.get_y(), horizontal ? b.get_x() : b.get_y());
        if (region) {
          lo = std::max(lo, horizontal ? region->get_ll_x() : region->get_ll_y());
          hi = std::min(hi, horizontal ? region->get_ur_x() : region->get_ur_y());
          if (lo >= hi) {
            continue;
          }
        }
        geometry.wires[{net, a.get_layer_idx(), horizontal, horizontal ? a.get_y() : a.get_x()}].emplace_back(lo, hi);
      }
    }
  }
  for (auto& [key, intervals] : geometry.wires) {
    intervals = mergeMiddleIntervals(std::move(intervals));
  }
  for (const auto& [net, patches] : patches_by_net) {
    for (const auto& patch : patches) {
      const auto& r = patch.get_real_rect();
      if (region && !RTUTIL.isClosedOverlap(*region, r)) {
        continue;
      }
      geometry.patches.emplace(net, patch.get_layer_idx(), region ? std::max(region->get_ll_x(), r.get_ll_x()) : r.get_ll_x(),
                               region ? std::max(region->get_ll_y(), r.get_ll_y()) : r.get_ll_y(),
                               region ? std::min(region->get_ur_x(), r.get_ur_x()) : r.get_ur_x(),
                               region ? std::min(region->get_ur_y(), r.get_ur_y()) : r.get_ur_y());
    }
  }
  return geometry;
}

void addSegment(DRMiddleGeometryDelta& delta, int32_t net, Segment<LayerCoord> segment)
{
  delta.nets.insert(net);
  for (const auto& shape : RTDM.getNetDetailedShapeList(net, segment)) {
    delta.rects.push_back(shape.get_rect());
  }
}

void addDifference(DRMiddleGeometryDelta& delta, const Geometry& a, const Geometry& b)
{
  const DRMiddleIntervals empty;
  for (const auto& [key, intervals] : a.wires) {
    auto found = b.wires.find(key);
    auto [net, layer, horizontal, fixed] = key;
    for (auto [lo, hi] : subtractMiddleIntervals(intervals, found == b.wires.end() ? empty : found->second)) {
      LayerCoord first(horizontal ? lo : fixed, horizontal ? fixed : lo, layer);
      LayerCoord second(horizontal ? hi : fixed, horizontal ? fixed : hi, layer);
      addSegment(delta, net, Segment<LayerCoord>(first, second));
    }
  }
  for (const auto& [key, via] : a.vias) {
    if (!b.vias.count(key)) {
      addSegment(delta, std::get<0>(key), via);
    }
  }
  for (const auto& key : a.patches) {
    if (b.patches.count(key)) {
      continue;
    }
    auto [net, layer, lx, ly, ux, uy] = key;
    delta.nets.insert(net);
    delta.rects.emplace_back(lx, ly, ux, uy);
  }
}

template <typename Map>
auto entriesForNet(const Map& values, int net)
{
  auto found = values.find(net);
  return std::ranges::subrange(found, found == values.end() ? found : std::next(found));
}

template <typename Entries, typename Same>
bool sameRawGeometry(const Entries& before, const Entries& after, Same same)
{
  if (before.empty() || after.empty()) {
    return (before.empty() || before.begin()->second.empty()) && (after.empty() || after.begin()->second.empty());
  }
  return std::ranges::equal(before.begin()->second, after.begin()->second, same);
}

bool sameWire(const Segment<LayerCoord>& a, const Segment<LayerCoord>& b)
{
  return a.get_first() == b.get_first() && a.get_second() == b.get_second() && a.get_via_master_idx() == b.get_via_master_idx();
}

bool samePatch(const EXTLayerRect& a, const EXTLayerRect& b)
{
  return a.get_layer_idx() == b.get_layer_idx() && a.get_real_rect() == b.get_real_rect();
}

struct NetDelta
{
  bool changed = false;
  std::vector<PlanarRect> rects;
};

NetDelta compareNet(const DRModelResult& before, const DRModelResult& after, int net)
{
  auto old_wires = entriesForNet(before.get_net_detailed_result_map(), net);
  auto new_wires = entriesForNet(after.get_net_detailed_result_map(), net);
  auto old_patches = entriesForNet(before.get_net_detailed_patch_map(), net);
  auto new_patches = entriesForNet(after.get_net_detailed_patch_map(), net);
  if (sameRawGeometry(old_wires, new_wires, sameWire) && sameRawGeometry(old_patches, new_patches, samePatch)) {
    return {};
  }

  auto old_geometry = canonicalGeometry(old_wires, old_patches, nullptr);
  auto new_geometry = canonicalGeometry(new_wires, new_patches, nullptr);
  DRMiddleGeometryDelta delta;
  addDifference(delta, old_geometry, new_geometry);
  addDifference(delta, new_geometry, old_geometry);
  return {!delta.nets.empty(), std::move(delta.rects)};
}
bool isMegaDesign(DRModel& model)
{
  return model.get_dr_net_list().size() > kDRMegaNetThreshold;
}

class RepairSnapshot
{
 public:
  explicit RepairSnapshot(DRModel& model, RepairSnapshot* parent = nullptr, bool force_sparse = false)
      : _result(model.get_curr_result()), _parent(parent), _sparse(force_sparse || isMegaDesign(model))
  {
    if (!_sparse) {
      assignResultParallel(_before, _result);
    } else if (_result.get_full_violations_fresh()) {
      _before.set_full_route_violation_list(_result.get_route_violation_list());
    } else {
      _before.get_route_violation_list() = _result.get_route_violation_list();
    }
  }

  void save(int32_t net)
  {
    if (!_sparse || !_saved.insert(net).second) {
      return;
    }
    if (_parent) {
      _parent->save(net);
    }
    restoreMapEntry(_before.get_net_detailed_result_map(), _result.get_net_detailed_result_map(), net);
    restoreMapEntry(_before.get_net_detailed_patch_map(), _result.get_net_detailed_patch_map(), net);
  }

  void save(const std::vector<int32_t>& nets)
  {
    for (int32_t net : nets) {
      save(net);
    }
  }

  void save(const DRBoxResult& box)
  {
    for (const auto& [net, segments] : box.get_net_own_result_map()) {
      save(net);
    }
    for (const auto& [net, patches] : box.get_net_own_patch_map()) {
      save(net);
    }
  }

  std::vector<int32_t> nets() const
  {
    std::vector<int32_t> result(_saved.begin(), _saved.end());
    std::ranges::sort(result);
    return result;
  }

  std::vector<PlanarRect> dirtyRegions(std::span<DRBox> boxes) const
  {
    std::vector<PlanarRect> regions;
    regions.reserve(boxes.size());
    for (auto& box : boxes) {
      regions.push_back(box.get_box_rect().get_real_rect());
    }
    const auto edited = nets();
    std::vector<NetDelta> changes(edited.size());
#pragma omp parallel for schedule(dynamic, 16)
    for (size_t i = 0; i < edited.size(); ++i) {
      changes[i] = compareNet(_before, _result, edited[i]);
    }
    for (auto& change : changes) {
      regions.insert(regions.end(), change.rects.begin(), change.rects.end());
    }
    return regions;
  }

  void restore()
  {
    if (!_sparse) {
      _result = std::move(_before);
      return;
    }
    const auto restore_entries = [&](auto& target, auto& saved) {
      for (int32_t net : _saved) {
        target.erase(net);
      }
      target.merge(saved);
    };
    _result.bumpGeometryVersion();
    restore_entries(_result.get_net_detailed_result_map(), _before.get_net_detailed_result_map());
    restore_entries(_result.get_net_detailed_patch_map(), _before.get_net_detailed_patch_map());
    if (_before.get_full_violations_fresh()) {
      _result.set_full_route_violation_list(std::move(_before.get_route_violation_list()));
    } else {
      _result.invalidateFullRouteViolations();
      _result.get_route_violation_list() = std::move(_before.get_route_violation_list());
    }
  }

 private:
  DRModelResult& _result;
  RepairSnapshot* _parent;
  bool _sparse;
  std::unordered_set<int32_t> _saved;
  DRModelResult _before;
};

}

bool DRRepairAreaCache::matchesAreaClearRoute(int32_t net_idx, const std::vector<Segment<LayerCoord>>& wires) const
{
  auto found = clear_routes.find(net_idx);
  return found != clear_routes.end() && std::ranges::equal(found->second, wires, sameWire);
}

void DRRepairAreaCache::recordAreaCheck(int32_t net_idx, const std::vector<Segment<LayerCoord>>& wires, bool clear)
{
  if (clear) {
    clear_routes.insert_or_assign(net_idx, wires);
  } else {
    clear_routes.erase(net_idx);
  }
}

DRMiddleGeometryDelta middleGeometryDelta(const DRModelResult& before, const DRModelResult& after)
{
  std::vector<int> nets;
  auto collect = [&](const auto& geometry) {
    for (const auto& entry : geometry) {
      nets.push_back(entry.first);
    }
  };
  collect(before.get_net_detailed_result_map());
  collect(after.get_net_detailed_result_map());
  collect(before.get_net_detailed_patch_map());
  collect(after.get_net_detailed_patch_map());
  std::ranges::sort(nets);
  nets.erase(std::unique(nets.begin(), nets.end()), nets.end());

  std::vector<NetDelta> changes(nets.size());
  std::exception_ptr error;
#pragma omp parallel for schedule(dynamic, 16)
  for (size_t i = 0; i < nets.size(); ++i) {
    try {
      changes[i] = compareNet(before, after, nets[i]);
    } catch (...) {
#pragma omp critical(irt_middle_geometry_error)
      {
        if (!error) {
          error = std::current_exception();
        }
      }
    }
  }
  if (error) {
    std::rethrow_exception(error);
  }

  DRMiddleGeometryDelta result;
  size_t count = 0;
  for (const auto& change : changes) {
    count += change.rects.size();
  }
  result.rects.reserve(count);
  for (size_t i = 0; i < nets.size(); ++i) {
    if (changes[i].changed) {
      result.nets.insert(result.nets.end(), nets[i]);
    }
    result.rects.insert(result.rects.end(), changes[i].rects.begin(), changes[i].rects.end());
  }
  std::ranges::sort(result.rects, CmpPlanarRectByXASC{});
  result.rects.erase(std::unique(result.rects.begin(), result.rects.end()), result.rects.end());
  return result;
}

namespace {

DRLocalGeometry middleRegionGeometry(DRBox& box)
{
  DRModelResult local;
  for (const auto& [net, segments] : box.get_net_env_result_map()) {
    auto& entries = local.get_net_detailed_result_map()[net];
    entries.reserve(segments.size());
    for (const auto* segment : segments) {
      entries.push_back(*segment);
    }
  }
  for (const auto& [net, patches] : box.get_net_env_patch_map()) {
    auto& entries = local.get_net_detailed_patch_map()[net];
    entries.reserve(patches.size());
    for (const auto* patch : patches) {
      entries.push_back(*patch);
    }
  }
  auto geometry = canonicalGeometry(local.get_net_detailed_result_map(), local.get_net_detailed_patch_map(), &box.get_box_rect().get_real_rect());
  DRLocalGeometry records;
  for (const auto& [key, intervals] : geometry.wires) {
    auto [net, layer, horizontal, fixed] = key;
    for (auto [lo, hi] : intervals) {
      records.push_back({0, net, layer, horizontal, fixed, lo, hi, 0, 0});
    }
  }
  for (const auto& [key, segment] : geometry.vias) {
    auto [net, x, y, lo, hi, master_layer, master] = key;
    records.push_back({1, net, x, y, lo, hi, master_layer, master, 0});
  }
  for (const auto& key : geometry.patches) {
    auto [net, layer, lx, ly, ux, uy] = key;
    records.push_back({2, net, layer, lx, ly, ux, uy, 0, 0});
  }
  return records;
}

}

struct FinalCleanPassState
{
  struct Box
  {
    bool clean_prev = false;
    uint32_t net_count = 0;
    uint64_t net_hash = 0;
    std::vector<int32_t> nets;
  };

  std::vector<Box> boxes[2];
  std::vector<uint8_t> net_modified_since_pass[2];
  size_t pass_idx = 0;
  std::vector<uint8_t> connectivity_dirty;
  bool connectivity_needs_full_check = false;

  void markNet(int32_t net)
  {
    for (auto& modified : net_modified_since_pass) {
      std::atomic_ref<uint8_t>(modified[net]).store(1, std::memory_order_relaxed);
    }
  }

  bool isModified(int32_t net) { return std::atomic_ref<uint8_t>(net_modified_since_pass[pass_idx % 2][net]).load(std::memory_order_relaxed) != 0; }

  void markChanges(const DRModelResult& original, const DRModelResult& current)
  {
    const auto compare = [&](const auto& before, const auto& after, auto same_item) {
      const auto mark_nonempty = [&](const auto& entry) {
        if (!entry.second.empty()) {
          markNet(entry.first);
        }
      };
      auto old = before.begin();
      auto now = after.begin();
      while (old != before.end() && now != after.end()) {
        if (old->first < now->first) {
          mark_nonempty(*old++);
        } else if (now->first < old->first) {
          mark_nonempty(*now++);
        } else {
          const int32_t net = old->first;
          if ((!net_modified_since_pass[0][net] || !net_modified_since_pass[1][net]) && !std::ranges::equal(old->second, now->second, same_item)) {
            markNet(net);
          }
          ++old;
          ++now;
        }
      }
      for (; old != before.end(); ++old) {
        mark_nonempty(*old);
      }
      for (; now != after.end(); ++now) {
        mark_nonempty(*now);
      }
    };
    compare(original.get_net_detailed_result_map(), current.get_net_detailed_result_map(), sameWire);
    compare(original.get_net_detailed_patch_map(), current.get_net_detailed_patch_map(),
            [](const auto& a, const auto& b) { return samePatch(a, b) && a.get_grid_rect() == b.get_grid_rect(); });
  }
};

// A window reads committed geometry from earlier colors and saved inputs from later colors.
class DRRefinementImpl::DRBoxDAGSchedule
{
 public:
  enum class Mode
  {
    kNormal,
    kClean,
    kCleanWithViolations
  };

  DRBoxDAGSchedule(DetailedRouter& router, DRModel& model, Mode mode, FinalCleanPassState* pass_state = nullptr)
      : _router(router),
        _model(model),
        _grid(model.get_dr_box_map()),
        _windows(static_cast<size_t>(_grid.get_x_size()) * _grid.get_y_size()),
        _distance(RTDM.getDatabase().get_detection_distance()),
        _mode(mode),
        _pass_state(pass_state)
  {
    if (_pass_state) {
      _pass_state->boxes[_pass_state->pass_idx % 2].resize(_windows.size());
    }
  }

  bool run()
  {
    const auto& colors = _model.get_dr_box_id_list_list();
    for (size_t color = 0; color < colors.size(); ++color) {
      for (const DRBoxId& id : colors[color]) {
        window(id).color = static_cast<int>(color);
        ++_active_count;
      }
    }
    if (_active_count == 0) {
      return true;
    }
    auto& model_vios = _model.get_curr_result().get_route_violation_list();
    std::vector<Violation> initial_model_vios;
    if (isNormal()) {
      initial_model_vios = model_vios;
      for (const Violation& violation : initial_model_vios) {
        const int owner = index(_router.getViolationOwnerBoxId(_model, violation));
        if (owner >= 0 && _windows[owner].color >= 0) {
          _windows[owner].initial_violations.push_back(violation);
        }
      }
    }
    collectInputs();

    ReadyQueue ready{ReadyOrder{isNormal() && _model.get_initial_routing()}};
    for (int owner = 0; owner < size(); ++owner) {
      const Window& source = _windows[owner];
      if (source.color < 0) {
        // A partial pass still sees the unchanged geometry of unlisted boxes.
        for (const auto& entry : source.initial_boundary) {
          _windows[entry.first].sources.push_back(owner);
        }
        continue;
      }
      for (int target : source.reach) {
        _windows[target].sources.push_back(owner);
        if (source.color < _windows[target].color) {
          _windows[owner].successors.push_back(target);
          ++_windows[target].pending;
        }
      }
    }
    if (isMegaDesign(_model)) {
      for (int owner = 0; owner < size(); ++owner) {
        Window& source = _windows[owner];
        for (const auto& [target, boundary] : source.initial_boundary) {
          if (source.color > _windows[target].color) {
            ++source.initial_readers;
            _windows[target].borrowed_initial_sources.push_back(owner);
          }
        }
      }
    }
    for (int id = 0; id < size(); ++id) {
      if (_windows[id].color >= 0 && _windows[id].pending == 0) {
        ready.insert(readyItem(id));
      }
    }
    try {
      routeReadyWindows(ready);
    } catch (...) {
      restoreInputs();
      throw;
    }
    if (std::ranges::any_of(_windows, &Window::escaped)) {
      restoreInputs();
      if (isNormal()) {
        model_vios = std::move(initial_model_vios);
      }
      return false;
    }
    for (auto& w : _windows) {
      w.initial_boundary.clear();
      w.final_boundary.clear();
      w.exported_violations.clear();
      w.initial_watch.reset();
    }
    if (isNormal()) {
      _model.get_curr_result().invalidateFullRouteViolations();
      model_vios = replayDRBoxViolations(
          initial_model_vios, colors,
          [&](const Violation& violation) {
            const int owner = index(_router.getViolationOwnerBoxId(_model, violation));
            return owner >= 0 ? _windows[owner].color : -1;
          },
          [&](const DRBoxId& id) -> const std::vector<Violation>& { return window(id).final_violations; });
      RTLOG.info(Loc::current(), "Routed ", _active_count, "/", _active_count, "(", RTUTIL.getPercentage(_active_count, _active_count), ") boxes via DAG with ",
                 model_vios.size(), " violations");
    } else if (_mode == Mode::kCleanWithViolations) {
      for (const auto& color : colors) {
        mergeViolations(color);
      }
    }
    // Keep borrowed inputs alive through commit so boundary reads, replay, and rollback remain valid.
    for (auto& w : _windows) {
      w.input = DRBoxResult{};
    }
    return true;
  }

 private:
  struct ReadyItem
  {
    int group;
    int neg_weight;
    int color;
    int neg_load;
    int id;
  };

  struct ReadyOrder
  {
    bool initial_routing;

    bool operator()(const ReadyItem& lhs, const ReadyItem& rhs) const
    {
      if (initial_routing) {
        return std::tie(lhs.color, lhs.neg_weight, lhs.neg_load, lhs.id) < std::tie(rhs.color, rhs.neg_weight, rhs.neg_load, rhs.id);
      }
      return std::tie(lhs.group, lhs.neg_weight, lhs.color, lhs.neg_load, lhs.id) < std::tie(rhs.group, rhs.neg_weight, rhs.color, rhs.neg_load, rhs.id);
    }
  };
  using ReadyQueue = std::set<ReadyItem, ReadyOrder>;

  struct Boundary
  {
    std::vector<std::pair<int, Segment<LayerCoord>*>> wires;
    std::vector<std::pair<int, EXTLayerRect*>> patches;
  };
  using Exports = std::map<int, Boundary>;

  struct Window
  {
    int color = -1;
    int pending = 0;
    bool was_dirty = false;
    bool escaped = false;
    bool had_geometry = false;
    bool completed = false;
    bool input_geometry_unchanged = false;
    bool input_geometry_reclaimed = false;
    size_t initial_readers = 0;
    std::vector<int> borrowed_initial_sources;
    DRBoxResult input;
    std::unique_ptr<DRMiddleWatch> initial_watch;
    std::vector<Violation> initial_violations;
    std::vector<Violation> final_violations;
    std::map<int, std::vector<Violation>> exported_violations;
    size_t exported_in_count = 0;
    Exports initial_boundary;
    Exports final_boundary;
    std::set<int> reach;
    std::vector<int> sources;
    std::vector<int> successors;
  };

  bool isNormal() const { return _mode == Mode::kNormal; }
  int size() const { return static_cast<int>(_windows.size()); }
  int index(const DRBoxId& id) const
  {
    if (id.get_x() < 0 || id.get_x() >= _grid.get_x_size() || id.get_y() < 0 || id.get_y() >= _grid.get_y_size()) {
      return -1;
    }
    return id.get_x() * _grid.get_y_size() + id.get_y();
  }
  DRBox& box(int id) { return _grid[id / _grid.get_y_size()][id % _grid.get_y_size()]; }
  Window& window(const DRBoxId& id) { return _windows[index(id)]; }

  ReadyItem readyItem(int id) const
  {
    const Window& w = _windows[id];
    const int neg_load = -static_cast<int>(w.input.get_net_own_result_map().size());
    if (!isNormal()) {
      return {0, neg_load, w.color, neg_load, id};
    }
    if (_model.get_initial_routing()) {
      return {0, -static_cast<int>(w.successors.size()), w.color, neg_load, id};
    }
    const size_t vio_est = w.initial_violations.size() + w.exported_in_count;
    return {vio_est == 0 ? 0 : 1, -static_cast<int>(vio_est), w.color, neg_load, id};
  }

  std::set<int> neighbors(int owner, const PlanarRect& rect)
  {
    std::set<int> result;
    const auto& interior = box(owner).get_box_rect().get_real_rect();
    if (rect.get_ll_x() > interior.get_ll_x() && rect.get_ll_y() > interior.get_ll_y() && rect.get_ur_x() < interior.get_ur_x()
        && rect.get_ur_y() < interior.get_ur_y()) {
      return result;
    }
    for (const DRBoxId& id : _router.getDRBoxIdSet(_model, rect)) {
      const int target = index(id);
      if (target >= 0 && _windows[target].color >= 0 && _windows[target].color != _windows[owner].color) {
        result.insert(target);
      }
    }
    return result;
  }

  Exports collectBoundary(int owner, DRBoxResult& result)
  {
    Exports exports;
    for (auto& [net, wires] : result.get_net_own_result_map()) {
      for (auto& wire : wires) {
        std::set<int> targets;
        for (const auto& shape : RTDM.getNetDetailedShapeList(net, wire)) {
          targets.merge(neighbors(owner, RTUTIL.getEnlargedRect(shape, _distance)));
        }
        for (int target : targets) {
          exports[target].wires.emplace_back(net, &wire);
        }
      }
    }
    for (auto& [net, patches] : result.get_net_own_patch_map()) {
      for (auto& patch : patches) {
        for (int target : neighbors(owner, RTUTIL.getEnlargedRect(patch.get_real_rect(), _distance))) {
          exports[target].patches.emplace_back(net, &patch);
        }
      }
    }
    return exports;
  }

  void collectInputs()
  {
    const int32_t reach_dist = isNormal() ? std::max(2 * _distance, RTDM.getOnlyPitch()) : 2 * _distance;
    // Collect shape bounds before wiring dependencies because patches and vias can extend beyond their owners.
    std::vector<uint8_t> needed_as_source(size(), 0);
    const size_t xs = _grid.get_x_size();
    const size_t ys = _grid.get_y_size();
    std::vector<int32_t> scheduled;
    if (_active_count < size()) {
      scheduled.resize((xs + 1) * (ys + 1), 0);
      for (size_t x = 0; x < xs; ++x) {
        for (size_t y = 0; y < ys; ++y) {
          const size_t idx = (x + 1) * (ys + 1) + y + 1;
          scheduled[idx] = (_windows[x * ys + y].color >= 0) + scheduled[idx - 1] + scheduled[idx - ys - 1] - scheduled[idx - ys - 2];
        }
      }
    }
    const auto reaches_scheduled = [&](const PlanarRect& shape) {
      const auto rect = _router.getDRBoxIndexRect(_model, RTUTIL.getEnlargedRect(shape, _distance));
      if (!rect) {
        return false;
      }
      const auto count = [&](size_t x, size_t y) { return scheduled[x * (ys + 1) + y]; };
      const size_t x0 = rect->get_ll_x();
      const size_t x1 = rect->get_ur_x() + 1;
      const size_t y0 = rect->get_ll_y();
      const size_t y1 = rect->get_ur_y() + 1;
      return count(x1, y1) - count(x0, y1) - count(x1, y0) + count(x0, y0) != 0;
    };
    const auto& routing_layers = RTDM.getDatabase().get_routing_layer_list();
    const int32_t via_reach = scheduled.empty() ? 0 : _router.getMaxViaShapeReach();
    const auto has_scheduled_export = [&](const DRBoxResult& result) {
      for (const auto& [net, wires] : result.get_net_own_result_map()) {
        for (const auto& wire : wires) {
          const auto& a = wire.get_first();
          const auto& b = wire.get_second();
          const auto shape = a.get_layer_idx() == b.get_layer_idx() ? RTUTIL.getEnlargedRect(a, b, routing_layers[a.get_layer_idx()].get_min_width() / 2)
                                                                    : RTUTIL.getEnlargedRect(a, a, via_reach);
          if (reaches_scheduled(shape)) {
            return true;
          }
        }
      }
      for (const auto& [net, patches] : result.get_net_own_patch_map()) {
        if (std::ranges::any_of(patches, [&](const auto& patch) { return reaches_scheduled(patch.get_real_rect()); })) {
          return true;
        }
      }
      return false;
    };
    std::exception_ptr error;
#pragma omp parallel for schedule(dynamic, 1)
    for (int id = 0; id < size(); ++id) {
      try {
        Window& w = _windows[id];
        DRBox& target = box(id);
        auto& result = target.get_curr_result();
        const bool has_geometry = !result.get_net_own_result_map().empty() || !result.get_net_own_patch_map().empty();
        if (w.color < 0) {
          needed_as_source[id] = has_geometry && has_scheduled_export(result);
          if (needed_as_source[id]) {
            w.initial_boundary = collectBoundary(id, result);
          }
          continue;
        }
        w.was_dirty = target.get_dirty();
        w.had_geometry = has_geometry;
        if (!isNormal() || !_model.get_initial_routing() || has_geometry || result.get_valid() || !result.get_route_violation_list().empty()) {
          w.input = result;
        }
        if (has_geometry) {
          w.initial_boundary = collectBoundary(id, w.input);
        }
        w.reach = neighbors(id, RTUTIL.getEnlargedRect(target.get_box_rect().get_real_rect(), reach_dist));
        for (const auto& entry : w.initial_boundary) {
          w.reach.insert(entry.first);
        }
      } catch (...) {
#pragma omp critical(irt_box_dag_input_error)
        {
          if (!error) {
            error = std::current_exception();
          }
        }
      }
    }
    if (error) {
      std::rethrow_exception(error);
    }
  }

  const Boundary* environmentBoundary(int id, int source) const
  {
    const Window& current = _windows[id];
    const Window& other = _windows[source];
    const auto& boundary = other.color >= 0 && other.color < current.color ? other.final_boundary : other.initial_boundary;
    auto found = boundary.find(id);
    return found == boundary.end() ? nullptr : &found->second;
  }

  std::vector<int32_t> visibleCleanNets(int id, const DRBoxResult& own) const
  {
    std::vector<int32_t> nets;
    nets.reserve(own.get_net_own_result_map().size() + own.get_net_own_patch_map().size());
    const auto append_keys = [&](const auto& entries) {
      for (const auto& [net, ignored] : entries) {
        nets.push_back(net);
      }
    };
    append_keys(own.get_net_own_result_map());
    append_keys(own.get_net_own_patch_map());
    for (int source : _windows[id].sources) {
      if (const auto* boundary = environmentBoundary(id, source)) {
        append_keys(boundary->wires);
        append_keys(boundary->patches);
      }
    }
    std::ranges::sort(nets);
    nets.erase(std::unique(nets.begin(), nets.end()), nets.end());
    return nets;
  }

  static uint64_t hashCleanNets(const std::vector<int32_t>& nets)
  {
    uint64_t hash = 14695981039346656037ULL;
    for (int32_t net : nets) {
      hash = (hash ^ static_cast<uint32_t>(net)) * 1099511628211ULL;
    }
    return hash;
  }

  bool reuseCleanWindow(int id, const DRBoxResult& own)
  {
    const auto& previous = _pass_state->boxes[_pass_state->pass_idx % 2][id];
    if (_pass_state->pass_idx < 2 || !previous.clean_prev) {
      return false;
    }
    const auto nets = visibleCleanNets(id, own);
    // Check exact input equality to detect removed nets and hash collisions.
    return previous.net_count == nets.size() && previous.net_hash == hashCleanNets(nets) && previous.nets == nets
           && std::ranges::none_of(nets, [&](int32_t net) { return _pass_state->isModified(net); });
  }

  void recordCleanWindow(int id, const DRBoxResult& result, bool dirty)
  {
    auto& current = _windows[id];
    auto& state = _pass_state->boxes[_pass_state->pass_idx % 2][id];
    state.clean_prev = current.had_geometry && !dirty && current.input_geometry_unchanged;
    if (!current.had_geometry) {
      return;
    }
    if (!state.clean_prev) {
      const auto mark_owned = [&](const DRBoxResult& geometry) {
        for (const auto& [net, ignored] : geometry.get_net_own_result_map()) {
          _pass_state->markNet(net);
        }
        for (const auto& [net, ignored] : geometry.get_net_own_patch_map()) {
          _pass_state->markNet(net);
        }
      };
      mark_owned(current.input);
      mark_owned(result);
      if (!current.input_geometry_unchanged && !_pass_state->connectivity_dirty.empty()) {
        const auto& before = current.input.get_net_own_result_map();
        const auto& after = result.get_net_own_result_map();
        const auto mark_connectivity = [&](int32_t net) { std::atomic_ref<uint8_t>(_pass_state->connectivity_dirty[net]).store(1, std::memory_order_relaxed); };
        auto old = before.begin();
        auto now = after.begin();
        while (old != before.end() || now != after.end()) {
          if (now == after.end() || (old != before.end() && old->first < now->first)) {
            if (!old->second.empty()) {
              mark_connectivity(old->first);
            }
            ++old;
          } else if (old == before.end() || now->first < old->first) {
            if (!now->second.empty()) {
              mark_connectivity(now->first);
            }
            ++now;
          } else {
            if (!std::ranges::equal(old->second, now->second, sameWire)) {
              mark_connectivity(old->first);
            }
            ++old;
            ++now;
          }
        }
      }
    } else if (_pass_state->pass_idx < 2) {
      const auto nets = visibleCleanNets(id, current.input);
      state.net_count = static_cast<uint32_t>(nets.size());
      state.net_hash = hashCleanNets(nets);
      state.nets.assign(nets.begin(), nets.end());
    }
  }

  void routeWindow(int id, std::atomic<int32_t>& in_flight)
  {
    Window& current = _windows[id];
    DRBox& target = box(id);
    const bool is_normal = isNormal();
    const bool merge_violations = _mode == Mode::kCleanWithViolations;
    if (!is_normal && !current.had_geometry) {
      return;
    }
    if (_pass_state && reuseCleanWindow(id, target.get_curr_result())) {
      // Export the current window boundary because the input copy can be reclaimed.
      current.final_boundary = collectBoundary(id, target.get_curr_result());
      return;
    }
    target.get_net_env_result_map().clear();
    target.get_net_env_patch_map().clear();
    target.invalidateDRCCache();
    if (is_normal) {
      auto& result = target.get_curr_result();
      auto& violations = result.get_route_violation_list();
      if (current.color == 0) {
        violations = current.initial_violations;
      } else {
        std::set<Violation, CmpViolation> merged(current.initial_violations.begin(), current.initial_violations.end());
        for (int source : current.sources) {
          const Window& other = _windows[source];
          if (other.color >= 0 && other.color < current.color) {
            if (auto found = other.exported_violations.find(id); found != other.exported_violations.end()) {
              merged.insert(found->second.begin(), found->second.end());
            }
          }
        }
        violations.assign(merged.begin(), merged.end());
      }
      if (!_model.get_initial_routing() && violations.empty()) {
        result.set_valid(true);
        current.final_boundary = isMegaDesign(_model) ? collectBoundary(id, result) : current.initial_boundary;
        return;
      }
    }
    struct ActiveBoxGuard
    {
      DRBox& target;
      std::atomic<int32_t>& in_flight;

      ActiveBoxGuard(DRBox& target, std::atomic<int32_t>& in_flight) : target(target), in_flight(in_flight)
      {
        in_flight.fetch_add(1, std::memory_order_relaxed);
        target.set_active_box_counter(&in_flight);
      }
      ~ActiveBoxGuard()
      {
        target.set_active_box_counter(nullptr);
        in_flight.fetch_sub(1, std::memory_order_relaxed);
      }
    } active_box(target, in_flight);
    if (is_normal) {
      if (const auto* refinement = target.get_refinement()) {
        current.initial_watch = std::make_unique<DRMiddleWatch>(refinement->watch);
      }
    }

    for (int source : current.sources) {
      if (const auto* boundary = environmentBoundary(id, source)) {
        for (const auto& [net, wire] : boundary->wires) {
          target.get_net_env_result_map()[net].push_back(wire);
        }
        for (const auto& [net, patch] : boundary->patches) {
          target.get_net_env_patch_map()[net].push_back(patch);
        }
      }
    }

    _router.buildAccessPoint(target);
    if (is_normal) {
      _router.initDRTaskList(_model, target);
    }
    _router.routeDRBox(_model, target, nullptr, is_normal || merge_violations);
    if (is_normal) {
      auto& violations = target.get_curr_result().get_route_violation_list();
      current.final_violations = std::move(violations);
      violations.clear();
      for (const Violation& violation : current.final_violations) {
        const int owner = index(_router.getViolationOwnerBoxId(_model, violation));
        if (owner >= 0 && _windows[owner].color > current.color) {
          if (current.reach.contains(owner)) {
            current.exported_violations[owner].push_back(violation);
          } else {
            current.escaped = true;
          }
        }
      }
    }
    current.final_boundary = collectBoundary(id, target.get_curr_result());
    for (const auto& entry : current.final_boundary) {
      const int recipient = entry.first;
      if (_windows[recipient].color > current.color && !current.reach.contains(recipient)) {
        current.escaped = true;
        break;
      }
    }
  }

  static bool hasSameGeometry(const DRBoxResult& before, const DRBoxResult& after)
  {
    const auto same_entries = [](const auto& lhs, const auto& rhs, auto same_item) {
      return std::ranges::equal(lhs, rhs,
                                [&](const auto& a, const auto& b) { return a.first == b.first && std::ranges::equal(a.second, b.second, same_item); });
    };
    const auto same_patch = [](const EXTLayerRect& lhs, const EXTLayerRect& rhs) { return samePatch(lhs, rhs) && lhs.get_grid_rect() == rhs.get_grid_rect(); };
    return same_entries(before.get_net_own_result_map(), after.get_net_own_result_map(), sameWire)
           && same_entries(before.get_net_own_patch_map(), after.get_net_own_patch_map(), same_patch);
  }

  static void reclaimInputGeometry(Window& w, std::vector<DRBoxResult>& released)
  {
    if (w.completed && w.initial_readers == 0 && w.input_geometry_unchanged && !w.input_geometry_reclaimed) {
      // Reclaim the input only when the current result can supply its rollback geometry.
      auto& storage = released.emplace_back();
      storage.get_net_own_result_map().swap(w.input.get_net_own_result_map());
      storage.get_net_own_patch_map().swap(w.input.get_net_own_patch_map());
      w.input_geometry_reclaimed = true;
    }
  }

  void routeReadyWindows(ReadyQueue& ready)
  {
    std::mutex mutex;
    std::condition_variable work;
    std::exception_ptr failure;
    int completed = 0;
    std::atomic<int32_t> in_flight{0};
    const int max_threads = omp_get_max_threads();
    const bool reclaim = isMegaDesign(_model);
    MaxActiveLevelsGuard active_levels(max_threads);
#pragma omp parallel num_threads(std::min(_active_count, max_threads))
    {
      while (true) {
        int id;
        {
          std::unique_lock lock(mutex);
          work.wait(lock, [&] { return !ready.empty() || completed == _active_count || failure; });
          if (completed == _active_count || failure) {
            break;
          }
          id = ready.begin()->id;
          ready.erase(ready.begin());
        }
        try {
          routeWindow(id, in_flight);
          auto& current = _windows[id];
          if ((reclaim || _pass_state) && current.had_geometry) {
            current.input_geometry_unchanged = hasSameGeometry(current.input, box(id).get_curr_result());
          }
          if (_pass_state) {
            auto& target = box(id);
            // Publish changes before releasing any successor to the ready queue.
            recordCleanWindow(id, target.get_curr_result(), target.get_dirty());
          }
          std::vector<DRBoxResult> released;
          size_t newly_ready = 0;
          bool finished;
          {
            std::lock_guard lock(mutex);
            finished = ++completed == _active_count;
            current.completed = true;
            if (reclaim) {
              reclaimInputGeometry(current, released);
            }
            for (int source : current.borrowed_initial_sources) {
              auto& input = _windows[source];
              --input.initial_readers;
              reclaimInputGeometry(input, released);
            }
            const auto& exports = current.exported_violations;
            for (int next : _windows[id].successors) {
              if (auto found = exports.find(next); found != exports.end()) {
                _windows[next].exported_in_count += found->second.size();
              }
              if (--_windows[next].pending == 0) {
                ready.insert(readyItem(next));
                ++newly_ready;
              }
            }
          }
          if (finished) {
            work.notify_all();
          } else {
            for (size_t i = 0; i < newly_ready; ++i) {
              work.notify_one();
            }
          }
        } catch (...) {
          {
            std::lock_guard lock(mutex);
            if (!failure) {
              failure = std::current_exception();
            }
          }
          work.notify_all();
        }
      }
    }
    if (failure) {
      std::rethrow_exception(failure);
    }
  }

  void restoreInputs()
  {
    for (int id = 0; id < size(); ++id) {
      Window& w = _windows[id];
      if (w.color < 0) {
        continue;
      }
      DRBox& target = box(id);
      _router.freeDRBox(target);
      auto& result = target.get_curr_result();
      if (w.input_geometry_reclaimed) {
        w.input.get_net_own_result_map().swap(result.get_net_own_result_map());
        w.input.get_net_own_patch_map().swap(result.get_net_own_patch_map());
      }
      result = std::move(w.input);
      target.invalidateDRCCache();
      target.set_dirty(w.was_dirty);
      if (w.initial_watch) {
        target.get_refinement()->watch = std::move(*w.initial_watch);
      }
    }
  }

  void mergeViolations(const std::vector<DRBoxId>& color)
  {
    std::vector<std::vector<Violation>> computed;
    computed.reserve(color.size());
    for (const DRBoxId& id : color) {
      auto& violations = box(index(id)).get_curr_result().get_route_violation_list();
      computed.emplace_back(std::move(violations));
      violations = window(id).input.get_route_violation_list();
    }
    _router.buildRouteViolation(_model, color);
    for (size_t i = 0; i < color.size(); ++i) {
      // Empty boxes use the violations assigned during the color replay.
      if (window(color[i]).had_geometry) {
        box(index(color[i])).get_curr_result().get_route_violation_list() = std::move(computed[i]);
      }
    }
    _router.updateRouteViolation(_model, color);
  }

  DetailedRouter& _router;
  DRModel& _model;
  GridMap<DRBox>& _grid;
  std::vector<Window> _windows;
  int _distance;
  Mode _mode;
  FinalCleanPassState* _pass_state;
  int _active_count = 0;
};

bool DRRefinementImpl::routeNormalBoxes(DRModel& model)
{
  return DRBoxDAGSchedule(_router, model, DRBoxDAGSchedule::Mode::kNormal).run();
}

bool DetailedRouter::routeNormalBoxes(DRModel& model)
{
  return DRRefinementImpl(*this).routeNormalBoxes(model);
}

void DRRefinementImpl::scopeMegaCleanPass(DRModel& model)
{
  if (!isMegaDesign(model)) {
    return;
  }
  auto& database = RTDM.getDatabase();
  auto& result = model.get_curr_result();
  auto& map = model.get_dr_box_map();
  GridMap<bool> keep(map.get_x_size(), map.get_y_size(), false);
  const int32_t distance = database.get_detection_distance();
  std::unordered_set<int32_t> congested;
  const auto mark = [&](const PlanarRect& rect) {
    for (const auto& id : _router.getDRBoxIdSet(model, RTUTIL.getEnlargedRect(rect, distance))) {
      keep[id.get_x()][id.get_y()] = true;
    }
  };
  for (const auto& violation : result.get_route_violation_list()) {
    mark(violation.get_violation_shape().get_real_rect());
    congested.insert(violation.get_violation_net_set().begin(), violation.get_violation_net_set().end());
  }

  const auto& steiner = database.get_net_steiner_length_map();
  const auto& routes = result.get_net_detailed_result_map();
  using Entry = std::remove_reference_t<decltype(routes)>::value_type;
  std::vector<const Entry*> jobs;
  jobs.reserve(routes.size());
  for (const auto& entry : routes) {
    if (!entry.second.empty()) {
      jobs.push_back(&entry);
    }
  }
  int32_t reach = _router.getMaxViaShapeReach();
  for (const auto& layer : database.get_routing_layer_list()) {
    reach = std::max(reach, layer.get_min_width() / 2);
  }
  const auto& congested_nets = congested;
  const auto& patches = result.get_net_detailed_patch_map();
  const size_t y_size = map.get_y_size();
  const size_t box_count = static_cast<size_t>(map.get_x_size()) * y_size;
  std::vector<std::vector<uint8_t>> masks(omp_get_max_threads());
#pragma omp parallel
  {
    auto& mask = masks[omp_get_thread_num()];
    mask.resize(box_count);
    const auto mark_local = [&](const PlanarRect& rect) {
      if (const auto indices = _router.getDRBoxIndexRect(model, RTUTIL.getEnlargedRect(rect, distance))) {
        for (int32_t x = indices->get_ll_x(); x <= indices->get_ur_x(); ++x) {
          for (int32_t y = indices->get_ll_y(); y <= indices->get_ur_y(); ++y) {
            mask[x * y_size + y] = 1;
          }
        }
      }
    };
#pragma omp for schedule(dynamic, 64)
    for (size_t i = 0; i < jobs.size(); ++i) {
      const auto& [net, segments] = *jobs[i];
      const auto baseline = steiner.find(net);
      const auto geometry = routeGeometry(segments, DRRouteGeometryMode::kWireOnlyOnSameLayer);
      if (!congested_nets.contains(net) && baseline != steiner.end() && baseline->second > 0
          && geometry.wire_dbu <= baseline->second * database.get_micron_dbu()) {
        continue;
      }
      for (const auto& segment : segments) {
        mark_local(RTUTIL.getEnlargedRect(getSegmentRect(segment), reach));
      }
      if (const auto found = patches.find(net); found != patches.end()) {
        for (const auto& patch : found->second) {
          mark_local(patch.get_real_rect());
        }
      }
    }
  }
  for (const auto& mask : masks) {
    for (size_t i = 0; i < mask.size(); ++i) {
      if (mask[i]) {
        keep[i / y_size][i % y_size] = true;
      }
    }
  }
  for (auto& color : model.get_dr_box_id_list_list()) {
    std::erase_if(color, [&](const DRBoxId& id) { return !keep[id.get_x()][id.get_y()]; });
  }
}

void DRRefinementImpl::routeCleanBoxes(DRModel& model, bool merge_violations, const char* label, FinalCleanPassState* pass_state)
{
  Monitor monitor;
  const auto mode = merge_violations ? DRBoxDAGSchedule::Mode::kCleanWithViolations : DRBoxDAGSchedule::Mode::kClean;
  if (!DRBoxDAGSchedule(_router, model, mode, pass_state).run()) {
    if (pass_state) {
      pass_state->connectivity_needs_full_check = true;
      // Clear cached records for both grids before replay so each window rebuilds its environment.
      for (auto& boxes : pass_state->boxes) {
        boxes.clear();
      }
    }
    RTLOG.warn(Loc::current(), label, " boundary exceeded its dependencies; replaying the original color schedule");
    _router.routeDRBoxMap(model);
  }
  size_t scheduled = 0;
  for (const auto& color : model.get_dr_box_id_list_list()) {
    scheduled += color.size();
  }
  RTLOG.info(Loc::current(), label, " window routing complete, boxes=", scheduled, monitor.getStatsInfo());
}

namespace {

DRMiddleProblem middleProblem(const Violation& violation)
{
  auto& axis = RTDM.getDatabase().get_gcell_axis();
  const auto& shape = violation.get_violation_shape();
  auto point = shape.get_real_rect().getMidPoint();
  return {static_cast<int>(violation.get_violation_type()),
          shape.get_layer_idx(),
          violation.get_is_routing(),
          RTUTIL.getGCellGridLB(point.get_x(), axis.get_x_grid_list()),
          RTUTIL.getGCellGridLB(point.get_y(), axis.get_y_grid_list()),
          std::vector<int32_t>(violation.get_violation_net_set().begin(), violation.get_violation_net_set().end())};
}

DRMiddleProblems middleProblems(const std::vector<Violation>& violations)
{
  DRMiddleProblems result;
  for (const auto& violation : violations) {
    result.insert(middleProblem(violation));
  }
  return result;
}

}

bool observeMiddleBatch(DRBox& box, int completed_work, bool more_work)
{
  auto& watch = box.get_refinement()->watch;
  const auto& current = box.get_curr_result().get_route_violation_list();
  const auto& best = box.get_best_result();
  const auto current_problems = middleProblems(current);
  bool yield = false;
  if (watch.kind == DRMiddlePassKind::kRepair) {
    ++watch.batches;
    watch.work += completed_work;
  } else {
    const bool requested_before = watch.requested;
    const bool worse = best.get_valid() && current.size() > best.get_route_violation_list().size();
    yield = watch.observe(current_problems, completed_work, more_work, worse);
    if (!requested_before && watch.requested) {
#pragma omp critical(irt_parallel_dr_log)
      {
        RTLOG.info(Loc::current(), "MiddleClean request box=", box.get_dr_box_id().get_x(), ",", box.get_dr_box_id().get_y(), " batches=", watch.batches,
                   " work=", watch.work, " stagnant_work=", watch.stagnant_work, " repeated_problems=", watch.repeated.size(),
                   " clean_neighbors=", watch.clean_neighbors, " yield=", yield);
      }
    }
  }
  if (best.get_valid()) {
    const auto best_nets = collectViolationNets(best.get_route_violation_list());
    std::optional<size_t> target_remaining;
    if (watch.kind == DRMiddlePassKind::kRepair) {
      if (best.get_route_violation_list().size() < watch.progress.best_count) {
        watch.repair_targets = middleProblems(best.get_route_violation_list());
      }
      target_remaining = 0;
      for (const auto& target : watch.repair_targets) {
        *target_remaining += current_problems.count(target);
      }
    }
    if (watch.progress.observe(current.size(), best.get_route_violation_list().size(), best_nets.size(), completed_work, more_work, target_remaining)
        && !yield) {
      watch.yielded = true;
      yield = true;
#pragma omp critical(irt_parallel_dr_log)
      {
        RTLOG.info(Loc::current(), "ProgressGuard yield phase=", watch.kind == DRMiddlePassKind::kRepair ? "repair" : "normal",
                   " box=", box.get_dr_box_id().get_x(), ",", box.get_dr_box_id().get_y(), " batches=", watch.batches,
                   " best_drc=", best.get_route_violation_list().size(), " current_drc=", current.size(), " work_since_best=", watch.progress.work_since_best,
                   " work_budget=", watch.progress.work_budget, " stagnant_batches=", watch.progress.batches_since_best,
                   " plateau_watch=", target_remaining.has_value(), " target_remaining=", target_remaining.value_or(0));
      }
    }
  }
  return yield;
}

void DRRefinementImpl::runDRIteration(DRModel& model, int iter, DRIterParam& param, DRMiddlePass* pass, const DRMiddleRepairScope* repair_scope)
{
  _router.setDRIterParam(model, iter, param);
  _router.initDRBoxMap(model);
  _router.buildBoxSchedule(model);
  if (repair_scope) {
    filterMiddleRepairSchedule(model, *repair_scope);
  }
  _router.pruneAbnormalPatch(model, repair_scope);
  if (pass && !model.get_initial_routing() && !param.get_reroute_clean_box()) {
    prepareMiddlePass(model, *pass);
  }
  if (param.get_reroute_clean_box() && !repair_scope) {
    scopeMegaCleanPass(model);
  }
  _router.splitNetResult(model);
  if (param.get_reroute_clean_box() && !param.is_final_clean() && !repair_scope) {
    routeCleanBoxes(model, /*merge_violations=*/true, "Middle clean");
  } else {
    _router.routeDRBoxMap(model);
  }
  if (pass) {
    collectMiddlePass(model, *pass);
  }
  _router.updateDRModel(model);
  _router.updateNetResult(model);
  _router.updateNetPatch(model);
  _router.updateViolation(model);
  _router.freeDRBoxMap(model);
  _router.patchFinalMinArea(model, repair_scope);
  _router.updateBestResult(model);
  _router.updateSummary(model);
  _router.printSummary(model);
  _router.outputNetCSV(model);
  _router.outputViolationCSV(model);
}

void DRRefinementImpl::ensureFullRouteViolations(DRModel& model)
{
  auto& result = model.get_curr_result();
  if (!result.get_full_violations_fresh()) {
    result.set_full_route_violation_list(_router.getFullRouteViolationList(model));
  }
}

void DRRefinementImpl::prepareMiddlePass(DRModel& model, DRMiddlePass& pass)
{
  auto& boxes = model.get_dr_box_map();
  pass.windows.init(boxes.get_x_size(), boxes.get_y_size());
  for (int x = 0; x < boxes.get_x_size(); ++x) {
    for (int y = 0; y < boxes.get_y_size(); ++y) {
      auto& state = pass.windows[x][y];
      boxes[x][y].set_refinement(&state);
      state.watch.kind = pass.kind;
      state.watch.require_worse_for_yield = pass.require_worse_for_yield;
    }
  }
  if (pass.kind == DRMiddlePassKind::kRepair) {
    return;
  }
  DRModel probe;
  probe.set_dr_iter_param(pass.clean_param);
  _router.initDRBoxMap(probe);
  auto& clean_boxes = probe.get_dr_box_map();
  GridMap<bool> dirty(clean_boxes.get_x_size(), clean_boxes.get_y_size(), false);
  GridMap<bool> occupied(clean_boxes.get_x_size(), clean_boxes.get_y_size(), false);
  for (const auto& violation : model.get_curr_result().get_route_violation_list()) {
    for (const auto& id : _router.getDRBoxIdSet(probe, RTUTIL.getEnlargedRect(violation.get_violation_shape().get_real_rect(), RTDM.getOnlyPitch()))) {
      dirty[id.get_x()][id.get_y()] = true;
    }
  }
  const auto& routes = model.get_curr_result().get_net_detailed_result_map();
  std::vector<const std::vector<Segment<LayerCoord>>*> net_segments;
  net_segments.reserve(routes.size());
  for (const auto& [net, segments] : routes) {
    net_segments.push_back(&segments);
  }
  const auto& die_rect = RTDM.getDatabase().get_die().get_real_rect();
  auto& gcell_axis = RTDM.getDatabase().get_gcell_axis();
  const auto& x_box_indices = probe.get_gcell_x_box_idx_list();
  const auto& y_box_indices = probe.get_gcell_y_box_idx_list();
  const size_t clean_y_size = clean_boxes.get_y_size();
  const size_t clean_box_count = clean_boxes.get_x_size() * clean_y_size;
  const int threads = static_cast<int>(std::clamp<size_t>((net_segments.size() + 255) / 256, 1, omp_get_max_threads()));
  std::vector<std::vector<uint8_t>> occupied_masks(threads);
#pragma omp parallel num_threads(threads)
  {
    auto& mask = occupied_masks[omp_get_thread_num()];
    mask.resize(clean_box_count);
#pragma omp for schedule(dynamic, 256)
    for (size_t i = 0; i < net_segments.size(); ++i) {
      for (const auto& segment : *net_segments[i]) {
        const auto rect = RTUTIL.getEnlargedRect(getSegmentRect(segment), 1);
        if (!RTUTIL.hasRegularRect(rect, die_rect)) {
          continue;
        }
        const auto grid = RTUTIL.getClosedGCellGridRect(RTUTIL.getRegularRect(rect, die_rect), gcell_axis);
        const int x_hi = x_box_indices[grid.get_ur_x()];
        const int y_lo = y_box_indices[grid.get_ll_y()];
        const int y_hi = y_box_indices[grid.get_ur_y()];
        for (int x = x_box_indices[grid.get_ll_x()]; x <= x_hi; ++x) {
          for (int y = y_lo; y <= y_hi; ++y) {
            mask[x * clean_y_size + y] = 1;
          }
        }
      }
    }
  }
  for (const auto& mask : occupied_masks) {
    for (size_t i = 0; i < mask.size(); ++i) {
      if (mask[i]) {
        occupied[i / clean_y_size][i % clean_y_size] = true;
      }
    }
  }
  for (int x = 0; x < boxes.get_x_size(); ++x) {
    for (int y = 0; y < boxes.get_y_size(); ++y) {
      auto& box = boxes[x][y];
      auto& watch = pass.windows[x][y].watch;
      watch.shared_excluded = pass.shared_excluded;
      std::set<std::pair<int, int>> neighbors;
      for (const auto& id : _router.getDRBoxIdSet(probe, box.get_box_rect().get_real_rect())) {
        for (int nx = std::max(0, id.get_x() - 1); nx <= std::min(clean_boxes.get_x_size() - 1, id.get_x() + 1); ++nx) {
          for (int ny = std::max(0, id.get_y() - 1); ny <= std::min(clean_boxes.get_y_size() - 1, id.get_y() + 1); ++ny) {
            if (!dirty[nx][ny] && occupied[nx][ny]) {
              neighbors.emplace(nx, ny);
            }
          }
        }
      }
      watch.clean_neighbors = static_cast<int>(neighbors.size());
    }
  }
}

void DRRefinementImpl::collectMiddlePass(DRModel& model, DRMiddlePass& pass)
{
  auto& boxes = model.get_dr_box_map();
  for (int x = 0; x < boxes.get_x_size(); ++x) {
    for (int y = 0; y < boxes.get_y_size(); ++y) {
      if (!boxes[x][y].get_refinement()) {
        continue;
      }
      const auto& watch = boxes[x][y].get_refinement()->watch;
      pass.work += watch.work;
      pass.repair_requests.insert(watch.repair_requests.begin(), watch.repair_requests.end());
      pass.yielded_boxes += watch.yielded;
      if (watch.yielded) {
        pass.yielded_ids.insert(boxes[x][y].get_dr_box_id());
      }
      if (!watch.requested) {
        continue;
      }
      ++pass.requested_boxes;
      pass.requests.insert(watch.repeated.begin(), watch.repeated.end());
    }
  }
}

DRMiddleOutcome DRRefinementImpl::runMiddleAwareIteration(DRModel& model, int iter, DRIterParam& param, DRIterParam& clean_param,
                                                          DRMiddleController& controller)
{
  if (model.get_initial_routing()) {
    runDRIteration(model, iter, param);
    return {};
  }
  const bool may_clean = controller.mayClean();
  const int entry_cooldown = controller.cooldown;
  DRMiddlePass pass;
  pass.clean_param = clean_param;
  pass.shared_excluded = std::make_shared<const DRMiddleProblems>(controller.handled);
  pass.require_worse_for_yield = !may_clean;
  runDRIteration(model, iter, param, &pass);
  DRMiddleOutcome outcome{pass.repair_requests, {}};
  controller.completedNormalPass();
  RTLOG.info(Loc::current(), "MiddleClean normal iter=", iter, " work=", pass.work, " requests=", pass.requested_boxes, " yielded=", pass.yielded_boxes,
             " may_clean=", may_clean);
  if (pass.requests.empty()) {
    if (pass.yielded_boxes) {
      RTLOG.info(Loc::current(), "MiddleYield advance iter=", iter, " yielded=", pass.yielded_boxes,
                 " remaining_drc=", model.get_curr_result().get_route_violation_list().size(), " reason=progress_guard");
    }
    return outcome;
  }
  if (!may_clean && !(pass.yielded_boxes)) {
    return outcome;
  }

  auto& result = model.get_curr_result();
  if (may_clean) {
    ensureFullRouteViolations(model);
  }
  auto remaining = middleProblems(result.get_route_violation_list());
  DRMiddleProblems active;
  std::set_intersection(pass.requests.begin(), pass.requests.end(), remaining.begin(), remaining.end(), std::inserter(active, active.end()));
  if (!may_clean) {
    RTLOG.info(Loc::current(), "MiddleYield advance iter=", iter, " yielded=", pass.yielded_boxes, " active_requests=", active.size(),
               " remaining_drc=", result.get_route_violation_list().size(), " reason=", entry_cooldown ? "clean_cooldown" : "clean_budget", "");
    return outcome;
  }
  if (active.empty()) {
    RTLOG.info(Loc::current(), "MiddleClean request resolved before barrier; no cleanup");
    if (pass.yielded_boxes) {
      RTLOG.info(Loc::current(), "MiddleYield advance iter=", iter, " yielded=", pass.yielded_boxes,
                 " active_requests=0 remaining_drc=", result.get_route_violation_list().size(), " reason=request_resolved");
    }
    return outcome;
  }
  if (isMegaDesign(model) && controller.cleans > 0) {
    const auto before_drc = result.get_route_violation_list().size();
    outcome.repaired_regions = runScopedMiddleRepair(model, iter, param, pass, {});
    const auto after_problems = middleProblems(result.get_route_violation_list());
    const bool useful = result.get_route_violation_list().size() < before_drc
                        || std::ranges::any_of(active, [&](const auto& problem) { return !after_problems.contains(problem); });
    controller.recordClean(active, useful);
    return outcome;
  }
  DRModelResult saved;
  DRModelResult saved_best;
  assignResultParallel(saved, result);
  assignResultParallel(saved_best, model.get_best_result());
  const auto before_geometry = routeGeometry(saved);
  const auto before_drc = saved.get_route_violation_list().size();
  RTLOG.info(Loc::current(), "MiddleClean begin iter=", iter, " active_problems=", active.size(), " drc=", before_drc);
  runDRIteration(model, iter, clean_param);
  ensureFullRouteViolations(model);
  auto disconnected = getDisconnectedNets(model);
  std::set<int32_t> restored_nets;
  const auto needs_restore = [&]() { return !disconnected.empty() || result.get_route_violation_list().size() > before_drc; };
  if (needs_restore()) {
    const std::set<Violation, CmpViolation> before_violations(saved.get_route_violation_list().begin(), saved.get_route_violation_list().end());
    const auto& region_route = RTDM.getDatabase().get_region_route();
    const auto net_changed = [&](int32_t net_idx) {
      return !sameRawGeometry(entriesForNet(saved.get_net_detailed_result_map(), net_idx), entriesForNet(result.get_net_detailed_result_map(), net_idx),
                              sameWire)
             || !sameRawGeometry(entriesForNet(saved.get_net_detailed_patch_map(), net_idx), entriesForNet(result.get_net_detailed_patch_map(), net_idx),
                                 samePatch);
    };
    constexpr int32_t kMaxMiddleCleanRestoreRounds = 3;
    constexpr size_t kMaxMiddleCleanRestoredNets = 256;
    for (int32_t round = 0; round < kMaxMiddleCleanRestoreRounds && needs_restore(); ++round) {
      std::set<int32_t> affected = disconnected;
      for (const auto& violation : result.get_route_violation_list()) {
        if (before_violations.contains(violation)) {
          continue;
        }
        for (int32_t net_idx : violation.get_violation_net_set()) {
          if (net_idx >= 0 && region_route.isActiveNet(net_idx) && !affected.contains(net_idx) && !restored_nets.contains(net_idx) && net_changed(net_idx)) {
            affected.insert(net_idx);
          }
        }
      }
      const size_t new_count = std::ranges::count_if(affected, [&](int32_t net_idx) { return !restored_nets.contains(net_idx); });
      if (new_count == 0 || restored_nets.size() + new_count > kMaxMiddleCleanRestoredNets) {
        break;
      }
      for (int32_t net_idx : affected) {
        if (restored_nets.insert(net_idx).second) {
          restoreCleanupNet(result, saved, net_idx);
        }
      }
      const std::vector<int32_t> restored_this_round(affected.begin(), affected.end());
      disconnected = getDisconnectedNets(model, &restored_this_round);
      ensureFullRouteViolations(model);
    }
  }
  const auto after_drc = result.get_route_violation_list().size();
  const auto after_geometry = routeGeometry(result);
  const bool accepted = after_drc <= before_drc && disconnected.empty();
  model.get_best_result() = std::move(saved_best);
  if (!accepted) {
    result = std::move(saved);
  } else {
    _router.updateBestResult(model);
  }
  RTLOG.info(Loc::current(), "MiddleClean end iter=", iter, " accepted=", accepted, " drc=", before_drc, "->", after_drc, " wire=", before_geometry.wire_dbu,
             "->", after_geometry.wire_dbu, " vias=", before_geometry.via_steps, "->", after_geometry.via_steps,
             restored_nets.empty() ? "" : " restored_nets=" + std::to_string(restored_nets.size()));
  DRMiddleGeometryDelta clean_delta;
  if (accepted) {
    clean_delta = middleGeometryDelta(saved, result);
  }
  outcome.repaired_regions = runScopedMiddleRepair(model, iter, param, pass, clean_delta);
  auto after_repair = middleProblems(result.get_route_violation_list());
  size_t persistent = 0;
  for (const auto& problem : active) {
    persistent += after_repair.count(problem);
  }
  bool useful = accepted && (result.get_route_violation_list().size() < before_drc || persistent < active.size());
  controller.recordClean(active, useful);
  RTLOG.info(Loc::current(), "MiddleClean scoped followup iter=", iter, " drc=", result.get_route_violation_list().size(), " persistent=", persistent, "/",
             active.size(), " useful=", useful, " cooldown=", controller.cooldown, " calls=", controller.cleans, "/", controller.budget);
  return outcome;
}

std::vector<Violation> DetailedRouter::getMiddleRepairAreaViolations(DRBox& dr_box, int32_t net_idx, const std::vector<LayerRect>& check_region_list,
                                                                     const std::set<int32_t>* layers_needing_check)
{
  auto& area_cache = dr_box.get_refinement()->area;
  auto& result = dr_box.get_curr_result();
  const auto& wires = result.get_net_own_result_map().at(net_idx);
  const bool cacheable = result.get_net_own_patch_map().at(net_idx).empty();
  // The area cache is valid while a box's fixed shapes and external segments stay unchanged.
  if (cacheable && area_cache.matchesAreaClearRoute(net_idx, wires)) {
    return {};
  }
  // Check minimum metal area per net and include every net's fixed shapes for exemptions.
  DETask de_task = buildPatchDETask(dr_box, {ViolationType::kMinimumArea}, check_region_list, true);
  ids::VerificationOptions options;
  options.minimum_area_net = net_idx;
  options.minimum_area_layers = layers_needing_check;
  options.max_threads = 1;
  de_task.set_verification_options(&options);
  auto violations = RTDE.getViolationList(de_task);
  if (cacheable) {
    area_cache.recordAreaCheck(net_idx, wires, violations.empty());
  }
  return violations;
}

bool DetailedRouter::touchesMiddleRepairScope(DRModel& model, const PlanarRect& rect, const DRMiddleRepairScope* scope)
{
  if (!scope) {
    return true;
  }
  for (const auto& id : getDRBoxIdSet(model, rect)) {
    if (scope->count(id)) {
      return true;
    }
  }
  return false;
}

void DRRefinementImpl::filterMiddleRepairSchedule(DRModel& model, const DRMiddleRepairScope& scope)
{
  auto& waves = model.get_dr_box_id_list_list();
  for (auto& wave : waves) {
    std::erase_if(wave, [&scope](const DRBoxId& id) { return !scope.count(id); });
  }
  std::erase_if(waves, [](const auto& wave) { return wave.empty(); });
}

std::vector<PlanarRect> DRRefinementImpl::runScopedMiddleRepair(DRModel& model, int iter, DRIterParam& param, const DRMiddlePass& interrupted,
                                                                const DRMiddleGeometryDelta& clean_delta)
{
  Monitor monitor;
  DRModel probe;
  probe.set_dr_iter_param(param);
  _router.initDRBoxMap(probe);
  const int distance = RTDM.getDatabase().get_detection_distance();
  const size_t total = probe.get_dr_box_map().get_x_size() * probe.get_dr_box_map().get_y_size();
  DRMiddleBoxSet changed_boxes;
  for (const auto& rect : clean_delta.rects) {
    auto ids = _router.getDRBoxIdSet(probe, RTUTIL.getEnlargedRect(rect, distance));
    changed_boxes.insert(ids.begin(), ids.end());
  }
  DRMiddleRepairScope scope = interrupted.yielded_ids;
  scope.insert(changed_boxes.begin(), changed_boxes.end());
  DRMiddleBoxSet visited;
  size_t rounds = 0;
  RTLOG.info(Loc::current(), "MiddleRepair begin iter=", iter, " yielded=", interrupted.yielded_ids.size(), " changed_nets=", clean_delta.nets.size(),
             " changed_rects=", clean_delta.rects.size(), " changed_neighborhood_boxes=", changed_boxes.size(), " selected=", scope.size(), "/", total,
             " detection_distance_dbu=", distance);

  // Expand repair scope across new boundary conflicts and visit each window at most once.
  while (!scope.empty()) {
    ++rounds;
    const auto& violations = model.get_curr_result().get_route_violation_list();
    const size_t previous_count = violations.size();
    const std::set<Violation, CmpViolation> old_violations(violations.begin(), violations.end());
    RTLOG.info(Loc::current(), "MiddleRepair wave iter=", iter, " wave=", rounds, " selected=", scope.size(), "/", total);
    DRMiddlePass repair;
    repair.kind = DRMiddlePassKind::kRepair;
    runDRIteration(model, iter, param, &repair, &scope);
    RTLOG.info(Loc::current(), "MiddleRepair progress iter=", iter, " wave=", rounds, " work=", repair.work, " yielded=", repair.yielded_boxes,
               " clean_requests=", repair.requested_boxes);
    visited.insert(scope.begin(), scope.end());
    auto& result = model.get_curr_result();
    ensureFullRouteViolations(model);
    _router.updateBestResult(model);

    scope.clear();
    for (const auto& violation : result.get_route_violation_list()) {
      if (old_violations.count(violation)) {
        continue;
      }
      auto ids = _router.getDRBoxIdSet(probe, RTUTIL.getEnlargedRect(violation.get_violation_shape().get_real_rect(), distance));
      for (const auto& id : ids) {
        if (!visited.count(id)) {
          scope.insert(id);
        }
      }
    }
    RTLOG.info(Loc::current(), "MiddleRepair wave end iter=", iter, " wave=", rounds, " drc=", previous_count, "->", result.get_route_violation_list().size(),
               " expand_boxes=", scope.size());
  }
  RTLOG.info(Loc::current(), "MiddleRepair end iter=", iter, " repaired_boxes=", visited.size(), "/", total, " waves=", rounds, monitor.getStatsInfo());
  std::vector<PlanarRect> repaired_regions;
  for (const auto& id : visited) {
    repaired_regions.push_back(probe.get_dr_box_map()[id.get_x()][id.get_y()].get_box_rect().get_real_rect());
  }
  return repaired_regions;
}

void DRRefinementImpl::routeDynamicRepairWindow(DRModel& model, DRBox& box)
{
  _router.buildAccessPoint(box);
  _router.buildRepairRouteViolation(model, box);
  _router.initDRTaskList(model, box);

  DRWindowRefinement state;
  state.watch.kind = DRMiddlePassKind::kRepair;
  box.set_refinement(&state);
  _router.routeDRBox(model, box);
  box.set_refinement(nullptr);
}

bool DRRefinementImpl::isAPConstrainedVia(DRModel& model, const ViaSite& site, const LayerCoord& first, const LayerCoord& second)
{
  const int32_t bottom_routing_layer_idx = RTDM.getConfig().bottom_routing_layer_idx;
  for (auto& pin : model.get_dr_net_list()[site.net_idx].get_dr_pin_list()) {
    auto& ap = pin.get_access_point();
    const auto& candidates = ap.get_candidate_via_list();
    const auto coord = ap.getRealLayerCoord();
    if ((coord != first && coord != second) || candidates.empty()) {
      continue;
    }
    bool has_site_layer = false;
    bool has_default_via = false;
    for (const ViaMasterIdx& candidate : candidates) {
      if (candidate.get_below_layer_idx() == site.below_layer_idx) {
        has_site_layer = true;
        has_default_via |= (candidate.get_via_idx() == 0);
      }
    }
    if (has_site_layer && (ap.get_layer_idx() < bottom_routing_layer_idx || !has_default_via)) {
      return true;
    }
  }
  return false;
}

std::vector<DRRefinementImpl::ViaLayerBoxes> DRRefinementImpl::getViaLayerBoxes()
{
  const auto includeRect = [](PlanarRect& box, const PlanarRect& rect) {
    box.set_ll(std::min(box.get_ll_x(), rect.get_ll_x()), std::min(box.get_ll_y(), rect.get_ll_y()));
    box.set_ur(std::max(box.get_ur_x(), rect.get_ur_x()), std::max(box.get_ur_y(), rect.get_ur_y()));
  };
  auto& layer_masters = RTDM.getDatabase().get_layer_via_master_list();
  std::vector<ViaLayerBoxes> layer_boxes(layer_masters.size());
  // A spacing marker can lie on one shape, away from the opposing via.
  const int32_t margin = RTDM.getOnlyPitch();
  for (size_t below = 0; below < layer_masters.size(); ++below) {
    auto& masters = layer_masters[below];
    if (masters.size() <= 1) {
      continue;
    }
    auto& boxes = layer_boxes[below];
    boxes.below = masters.front().get_below_enclosure().get_rect();
    boxes.above = masters.front().get_above_enclosure().get_rect();
    const size_t cut_count = masters.front().get_cut_shape_list().size();
    for (ViaMaster& master : masters) {
      const auto& cuts = master.get_cut_shape_list();
      if (cuts.size() != cut_count) {
        continue;
      }
      includeRect(boxes.below, master.get_below_enclosure().get_rect());
      includeRect(boxes.above, master.get_above_enclosure().get_rect());
      for (const PlanarRect& cut : cuts) {
        auto [it, inserted] = boxes.cuts.try_emplace(master.get_cut_layer_idx(), cut);
        if (!inserted) {
          includeRect(it->second, cut);
        }
      }
    }
    boxes.below = RTUTIL.getEnlargedRect(boxes.below, margin);
    boxes.above = RTUTIL.getEnlargedRect(boxes.above, margin);
    for (auto& [_, cut] : boxes.cuts) {
      cut = RTUTIL.getEnlargedRect(cut, margin);
    }
  }
  return layer_boxes;
}

bool DRRefinementImpl::touchesVia(const ViaSite& site, const Violation& violation, const ViaLayerBoxes& boxes)
{
  if (!violation.get_violation_net_set().contains(site.net_idx)) {
    return false;
  }
  const auto& shape = violation.get_violation_shape();
  const int32_t layer = shape.get_layer_idx();
  if (violation.get_is_routing()) {
    if (layer != site.below_layer_idx && layer != site.below_layer_idx + 1) {
      return false;
    }
    const PlanarRect& box = layer == site.below_layer_idx ? boxes.below : boxes.above;
    return RTUTIL.isClosedOverlap(shape.get_real_rect(), RTUTIL.getOffsetRect(box, site.coord()));
  }
  const auto overlaps_cut = [&](const PlanarRect& cut) { return RTUTIL.isClosedOverlap(shape.get_real_rect(), RTUTIL.getOffsetRect(cut, site.coord())); };
  if (layer == site.below_layer_idx || (violation.get_violation_type() == ViolationType::kDifferentLayerCutSpacing && layer + 1 == site.below_layer_idx)) {
    return std::ranges::any_of(boxes.cuts, [&](const auto& entry) { return overlaps_cut(entry.second); });
  }
  const auto cut = boxes.cuts.find(layer);
  return cut != boxes.cuts.end() && overlaps_cut(cut->second);
}

DRRefinementImpl::ViaCandidates DRRefinementImpl::collectViaCandidates(DRModel& model, const DRBox& box, const std::vector<Violation>& violations,
                                                                       const std::vector<ViaLayerBoxes>& layer_boxes, int32_t pitch, bool collect_pairs)
{
  ViaCandidates candidates;
  const auto& own = box.get_curr_result().get_net_own_result_map();
  const auto& layer_masters = RTDM.getDatabase().get_layer_via_master_list();
  std::map<int32_t, std::set<ViaSite>> eligible_by_net;
  const auto physical_violations = deduplicatePhysicalViolations(violations);
  for (const auto& violation : physical_violations) {
    std::vector<ViaSite> touched;
    for (int32_t net_idx : violation.get_violation_net_set()) {
      if (net_idx < 0) {
        continue;
      }
      const auto net = own.find(net_idx);
      if (net == own.end()) {
        continue;
      }
      auto [eligible, inserted] = eligible_by_net.try_emplace(net_idx);
      if (inserted) {
        for (const auto& segment : net->second) {
          const auto& first = segment.get_first();
          const auto& second = segment.get_second();
          const int32_t below = std::min(first.get_layer_idx(), second.get_layer_idx());
          if (first.get_planar_coord() != second.get_planar_coord() || std::abs(first.get_layer_idx() - second.get_layer_idx()) != 1 || below < 0
              || static_cast<size_t>(below) >= layer_masters.size() || layer_masters[below].size() <= 1) {
            continue;
          }
          const ViaSite site{net_idx, below, first.get_x(), first.get_y()};
          if (!isAPConstrainedVia(model, site, first, second)) {
            eligible->second.insert(site);
          }
        }
      }
      for (const auto& site : eligible->second) {
        if (touchesVia(site, violation, layer_boxes[site.below_layer_idx])) {
          candidates.sites[site].add(violation);
          if (collect_pairs) {
            touched.push_back(site);
          }
        }
      }
    }
    // Visit nets and via sites in ascending order to give each pair canonical endpoints.
    for (size_t i = 0; i < touched.size(); ++i) {
      for (size_t j = i + 1; j < touched.size(); ++j) {
        const auto& a = touched[i];
        const auto& b = touched[j];
        if (a.net_idx != b.net_idx || RTUTIL.getManhattanDistance(a.coord(), b.coord()) <= 2 * pitch) {
          candidates.pairs.emplace(a, b);
        }
      }
    }
  }
  return candidates;
}

std::vector<DRRefinementImpl::ViaSite> DRRefinementImpl::rankViaSites(const std::map<ViaSite, ViaTouches>& sites, size_t limit)
{
  std::vector<ViaSite> ranked;
  ranked.reserve(sites.size());
  for (const auto& [site, _] : sites) {
    ranked.push_back(site);
  }
  const size_t count = std::min(limit, ranked.size());
  std::ranges::partial_sort(ranked, ranked.begin() + count, [&](const ViaSite& a, const ViaSite& b) {
    const size_t a_count = sites.at(a).count;
    const size_t b_count = sites.at(b).count;
    return a_count != b_count ? a_count > b_count : a < b;
  });
  ranked.resize(count);
  return ranked;
}

std::vector<LayerRect> DRRefinementImpl::getViaCheckRegions(std::span<const ViaSite> sites, int32_t margin)
{
  std::vector<LayerRect> regions;
  regions.reserve(2 * sites.size());
  for (const auto& site : sites) {
    const PlanarRect rect = RTUTIL.getEnlargedRect(site.coord(), margin);
    regions.emplace_back(rect, site.below_layer_idx);
    regions.emplace_back(rect, site.below_layer_idx + 1);
  }
  return mergeOverlappingLayerRects(std::move(regions));
}

DRRefinementImpl::ViaMasterEdit DRRefinementImpl::saveViaMasterEdit(DRBox& box, const ViaSite& site, bool update_graph)
{
  ViaMasterEdit edit{site, {}, {}};
  const LayerCoord first(site.coord(), site.below_layer_idx);
  const LayerCoord second(site.coord(), site.below_layer_idx + 1);
  const auto save = [&](auto& saved, auto& segments) {
    for (auto& segment : segments) {
      const auto& a = segment.get_first();
      const auto& b = segment.get_second();
      if ((a == first && b == second) || (a == second && b == first)) {
        saved.emplace_back(&segment, segment.get_via_master_idx());
      }
    }
  };
  save(edit.own, box.get_curr_result().get_net_own_result_map().at(site.net_idx));
  if (update_graph) {
    auto& components = box.get_net_component_result_map();
    if (auto net = components.find(site.net_idx); net != components.end()) {
      for (auto& [_, segments] : net->second) {
        save(edit.components, segments);
      }
    }
  }
  return edit;
}

std::vector<int32_t> DRRefinementImpl::getViaAlternatives(const ViaMasterEdit& edit, int32_t routing_layer)
{
  const int32_t below = edit.site.below_layer_idx;
  const auto& original = edit.own.front().second;
  const int32_t current = original.get_below_layer_idx() == below ? original.get_via_idx() : -1;
  return selectAlternativeViaMasterIndices(RTDM.getDatabase().get_layer_via_master_list()[below], current, routing_layer, routing_layer >= 0);
}

void DRRefinementImpl::applyViaMasterOwnOnly(DRBox& box, const ViaMasterEdit& edit, std::optional<int32_t> via_idx)
{
  for (const auto& [segment, original] : edit.own) {
    const ViaMasterIdx index = via_idx ? ViaMasterIdx(edit.site.below_layer_idx, *via_idx) : original;
    segment->set_via_master_idx(index);
  }
  box.markDRCCacheNetDirty(edit.site.net_idx);
}

void DRRefinementImpl::commitViaMasterToGraph(DRBox& box, const ViaMasterEdit& edit, int32_t accepted_via_idx)
{
  const int32_t net_idx = edit.site.net_idx;
  for (const auto& [segment, original] : edit.own) {
    if (segment->get_via_master_idx() == original) {
      continue;
    }
    Segment<LayerCoord> old_seg = *segment;
    old_seg.set_via_master_idx(original);
    _router.updateRoutedRectToGraph(box, ChangeType::kDel, net_idx, old_seg);
    _router.updateRoutedRectToGraph(box, ChangeType::kAdd, net_idx, *segment);
  }
  const ViaMasterIdx index(edit.site.below_layer_idx, accepted_via_idx);
  for (const auto& [segment, _] : edit.components) {
    segment->set_via_master_idx(index);
  }
  _router.updateNetShapeIndex(box, net_idx);
}

std::vector<Violation> DRRefinementImpl::getLocalViaViolations(DRBox& box, const std::set<int32_t>& subset_nets, const std::vector<LayerRect>& check_regions)
{
  ids::VerificationOptions options;
  options.max_threads = box.getInnerThreadBudget();
  auto violations = _router.getCachedSubsetRouteViolationList(box, subset_nets, check_regions, &options);
  auto compare = [](const Violation& lhs, const Violation& rhs) {
    const auto lhs_origin = std::pair{lhs.get_origin_layer_idx(), lhs.get_origin_is_routing()};
    const auto rhs_origin = std::pair{rhs.get_origin_layer_idx(), rhs.get_origin_is_routing()};
    return lhs_origin != rhs_origin ? lhs_origin < rhs_origin : CmpViolation{}(lhs, rhs);
  };
  std::set<Violation, decltype(compare)> unique(compare);
  const int32_t pitch = RTDM.getOnlyPitch();
  for (auto& violation : violations) {
    const PlanarRect rect = RTUTIL.getEnlargedRect(violation.get_violation_shape().get_real_rect(), pitch);
    if (RTUTIL.isOpenOverlap(box.get_box_rect().get_real_rect(), rect)) {
      unique.insert(std::move(violation));
    }
  }
  return {unique.begin(), unique.end()};
}

std::vector<Violation> DRRefinementImpl::getSubsetViolationsFast(DRBox& box, const std::set<int32_t>& subset_nets)
{
  const auto& result = box.get_curr_result();
  const auto& own = result.get_net_own_result_map();
  const auto& patches = result.get_net_own_patch_map();
  const int32_t detect_margin = 2 * RTDM.getDatabase().get_detection_distance();
  const int32_t layer_count = static_cast<int32_t>(RTDM.getDatabase().get_routing_layer_list().size());
  std::vector<LayerRect> regions;
  const auto addRegion = [&](int32_t layer, const PlanarRect& rect) {
    if (layer >= 0 && layer < layer_count) {
      regions.emplace_back(RTUTIL.getEnlargedRect(rect, detect_margin), layer);
    }
  };
  for (int32_t net_idx : subset_nets) {
    if (auto it = own.find(net_idx); it != own.end()) {
      for (const auto& segment : it->second) {
        const PlanarRect rect = getSegmentRect(segment);
        const int32_t l1 = segment.get_first().get_layer_idx();
        const int32_t l2 = segment.get_second().get_layer_idx();
        const int32_t lo = std::max(0, std::min(l1, l2));
        const int32_t hi = std::min(layer_count - 1, std::max(l1, l2));
        for (int32_t layer = lo; layer <= hi; ++layer) {
          addRegion(layer, rect);
        }
      }
    }
    if (auto it = patches.find(net_idx); it != patches.end()) {
      for (const auto& patch : it->second) {
        addRegion(patch.get_layer_idx(), patch.get_real_rect());
      }
    }
  }
  if (regions.empty()) {
    return {};
  }
  return getLocalViaViolations(box, subset_nets, mergeOverlappingLayerRects(std::move(regions)));
}

std::optional<int32_t> DRRefinementImpl::trySingleViaMaster(DRBox& box, const ViaMasterEdit& edit, int32_t routing_layer, const std::set<int32_t>& subset_nets,
                                                            int32_t check_margin)
{
  const auto alternatives = getViaAlternatives(edit, routing_layer);
  if (alternatives.empty()) {
    return std::nullopt;
  }
  const auto regions = getViaCheckRegions(std::array{edit.site}, check_margin);
  auto best_score = violationScore(getLocalViaViolations(box, subset_nets, regions));
  if (best_score.first == 0) {
    return std::nullopt;
  }
  std::optional<int32_t> best;
  int32_t last = -1;
  for (int32_t via_idx : alternatives) {
    applyViaMasterOwnOnly(box, edit, via_idx);
    last = via_idx;
    const auto score = violationScore(getLocalViaViolations(box, subset_nets, regions));
    if (score < best_score) {
      best = via_idx;
      best_score = score;
      if (best_score.first == 0) {
        break;
      }
    }
  }
  if (best != last) {
    applyViaMasterOwnOnly(box, edit, best);
  }
  return best;
}

DRRefinementImpl::DRViaOptStats DRRefinementImpl::optimizeBoxViaMasters(DRModel& model, DRBox& box, std::vector<Violation>& cur_violations, bool update_graph,
                                                                        size_t max_passes, size_t max_single_vias, size_t max_pairs)
{
  DRViaOptStats stats;
  if (cur_violations.empty() || max_passes == 0) {
    return stats;
  }
  const int32_t pitch = RTDM.getOnlyPitch();
  const int32_t check_margin = 2 * std::max(pitch, RTDM.getDatabase().get_detection_distance());
  const auto layer_boxes = getViaLayerBoxes();
  auto cur_physical = deduplicatePhysicalViolations(cur_violations);
  const auto acceptImprovement = [&] {
    auto next = _router.getIncrementalBoxRouteViolationList(box);
    auto next_physical = deduplicatePhysicalViolations(next);
    if (std::pair{next_physical.size(), next.size()} >= std::pair{cur_physical.size(), cur_violations.size()}) {
      return false;
    }
    cur_violations = std::move(next);
    cur_physical = std::move(next_physical);
    return true;
  };

  for (size_t pass = 0; pass < max_passes && !cur_violations.empty(); ++pass) {
    const size_t previous_wins = stats.wins();
    const auto candidates = collectViaCandidates(model, box, cur_violations, layer_boxes, pitch, max_pairs > 0);
    for (const auto& site : rankViaSites(candidates.sites, max_single_vias)) {
      const auto& boxes = layer_boxes[site.below_layer_idx];
      ViaTouches touches;
      for (const auto& violation : cur_physical) {
        if (touchesVia(site, violation, boxes)) {
          touches.add(violation);
        }
      }
      if (touches.count == 0) {
        continue;
      }
      const auto edit = saveViaMasterEdit(box, site, update_graph);
      if (const auto best_via = trySingleViaMaster(box, edit, touches.routing_layer, {site.net_idx}, check_margin)) {
        if (acceptImprovement()) {
          if (update_graph) {
            commitViaMasterToGraph(box, edit, *best_via);
          }
          ++stats.single_wins;
        } else {
          applyViaMasterOwnOnly(box, edit, std::nullopt);
        }
      }
    }

    std::vector<ViaPair> pairs(candidates.pairs.begin(), candidates.pairs.end());
    const size_t pair_count = std::min(max_pairs, pairs.size());
    const auto pairRank = [&](const ViaPair& pair) {
      const auto& [a, b] = pair;
      const size_t touches = candidates.sites.at(a).count + candidates.sites.at(b).count;
      return std::tuple{touches, a.net_idx != b.net_idx};
    };
    std::ranges::partial_sort(pairs, pairs.begin() + pair_count, [&](const ViaPair& lhs, const ViaPair& rhs) {
      const auto lhs_rank = pairRank(lhs);
      const auto rhs_rank = pairRank(rhs);
      return lhs_rank != rhs_rank ? lhs_rank > rhs_rank : lhs < rhs;
    });
    pairs.resize(pair_count);
    for (const auto& [a, b] : pairs) {
      // Target a single routing layer only when all violations shared by the pair agree.
      ViaTouches shared;
      for (const auto& violation : cur_physical) {
        if (touchesVia(a, violation, layer_boxes[a.below_layer_idx]) && touchesVia(b, violation, layer_boxes[b.below_layer_idx])) {
          shared.add(violation);
        }
      }
      if (shared.count == 0) {
        continue;
      }
      const auto edit_a = saveViaMasterEdit(box, a, update_graph);
      const auto edit_b = saveViaMasterEdit(box, b, update_graph);
      const auto alternatives_a = getViaAlternatives(edit_a, shared.routing_layer);
      const auto alternatives_b = getViaAlternatives(edit_b, shared.routing_layer);
      if (alternatives_a.empty() || alternatives_b.empty()) {
        continue;
      }
      const std::set<int32_t> subset{a.net_idx, b.net_idx};
      const auto regions = getViaCheckRegions(std::array{a, b}, check_margin);
      auto best_score = violationScore(getLocalViaViolations(box, subset, regions));
      if (best_score.first == 0) {
        continue;
      }
      constexpr size_t kMaxPairAlternatives = 3;
      const size_t limit_a = std::min(kMaxPairAlternatives, alternatives_a.size());
      const size_t limit_b = std::min(kMaxPairAlternatives, alternatives_b.size());
      std::optional<std::pair<int32_t, int32_t>> best;
      std::pair<int32_t, int32_t> last{};
      for (size_t i = 0; i < limit_a && best_score.first > 0; ++i) {
        applyViaMasterOwnOnly(box, edit_a, alternatives_a[i]);
        for (size_t j = 0; j < limit_b; ++j) {
          applyViaMasterOwnOnly(box, edit_b, alternatives_b[j]);
          last = {alternatives_a[i], alternatives_b[j]};
          const auto score = violationScore(getLocalViaViolations(box, subset, regions));
          if (score < best_score) {
            best = last;
            best_score = score;
            if (best_score.first == 0) {
              break;
            }
          }
        }
      }
      if (best) {
        if (best->first != last.first) {
          applyViaMasterOwnOnly(box, edit_a, best->first);
        }
        if (best->second != last.second) {
          applyViaMasterOwnOnly(box, edit_b, best->second);
        }
        if (acceptImprovement()) {
          if (update_graph) {
            commitViaMasterToGraph(box, edit_a, best->first);
            commitViaMasterToGraph(box, edit_b, best->second);
          }
          ++stats.pair_wins;
          continue;
        }
      }
      applyViaMasterOwnOnly(box, edit_a, std::nullopt);
      applyViaMasterOwnOnly(box, edit_b, std::nullopt);
    }
    if (stats.wins() == previous_wins) {
      break;
    }
  }
  return stats;
}

DRBoxResult DRRefinementImpl::routeRepairWindowPrepared(DRModel& model, DRBox& prepared, bool has_next_range, int inner_seed_threads,
                                                        const std::atomic<int32_t>* active_box_counter)
{
  const int32_t box_idx = prepared.get_dr_box_id().get_y();
  const auto& box_rect = prepared.get_box_rect();
  const auto& box_id = prepared.get_dr_box_id();
  auto* const iter_param = prepared.get_dr_iter_param();
  const auto& env_results = prepared.get_net_env_result_map();
  const auto& env_patches = prepared.get_net_env_patch_map();
  const auto& access_points = prepared.get_net_access_point_map();
  const auto build = [&](DRBox& box, int32_t preferred, const DRBoxResult& base_result, const std::atomic<int32_t>* box_counter) {
    box.set_box_rect(box_rect);
    box.set_dr_box_id(box_id);
    box.set_dr_iter_param(iter_param);
    box.set_initial_routing(false);
    box.set_active_box_counter(box_counter);
    box.set_net_env_result_map(env_results);
    box.set_net_env_patch_map(env_patches);
    box.set_net_access_point_map(access_points);
    box.get_curr_result() = base_result;
    box.invalidateDRCCacheOwn();
    _router.initDRTaskList(model, box);
    if (preferred >= 0) {
      const auto& tasks = box.get_dr_task_list();
      auto& order = box.get_task_order_list();
      std::stable_partition(order.begin(), order.end(), [&](int32_t task) { return tasks[task].get_net_idx() == preferred; });
    }
  };
  const auto physicalDrc = [](const DRBoxResult& result) { return countPhysicalViolations(result.get_route_violation_list()); };
  const auto optimizeBestResultViaMasters = [&](DRBoxResult result) {
    const size_t before = result.get_route_violation_list().size();
    if (before == 0) {
      return result;
    }
    DRBox box;
    build(box, -1, result, active_box_counter);
    _router.buildFixedRect(box);
    auto& best_violations = box.get_curr_result().get_route_violation_list();
    // Check the same net set before and during each via-master trial.
    best_violations = _router.getIncrementalBoxRouteViolationList(box);
    const auto stats = optimizeBoxViaMasters(model, box, best_violations, /*update_graph=*/false);
    if (stats.wins() > 0 && violationScore(best_violations) < std::pair{physicalDrc(result), before}) {
      result = std::move(box.get_curr_result());
#pragma omp critical(irt_parallel_dr_log)
      {
        RTLOG.info(Loc::current(), "RepairViaPolish box=", box_idx, ", drc=", before, "->", result.get_route_violation_list().size(),
                   ", via_wins=", stats.wins());
      }
    }
    _router.freeDRBox(box);
    return result;
  };

  DRBox first;
  build(first, -1, prepared.get_curr_result(), active_box_counter);
  if (!_router.needRouting(first)) {
    return optimizeBestResultViaMasters(std::move(first.get_curr_result()));
  }
  _router.buildFixedRect(first);
  first.get_curr_result().get_route_violation_list() = _router.getIncrementalBoxRouteViolationList(first);
  const size_t physical_input_count = physicalDrc(first.get_curr_result());
  if (physical_input_count == 0) {
    return std::move(first.get_curr_result());
  }
  constexpr size_t kSmallClusterLimit = 8;
  DRBox best;
  best.set_active_box_counter(active_box_counter);
  DRBoxResult& best_result = best.get_curr_result();
  best_result = first.get_curr_result();
  if (physical_input_count > kSmallClusterLimit) {
    _router.freeDRBox(first);
  }
  size_t best_physical_drc = physical_input_count;
  const auto bestPhysicalDrc = [&] { return best_physical_drc; };
  const auto keepBestResult = [&](DRBoxResult& candidate, size_t candidate_physical_drc) {
    if (std::pair{candidate_physical_drc, candidate.get_route_violation_list().size()}
        < std::pair{bestPhysicalDrc(), best_result.get_route_violation_list().size()}) {
      best_physical_drc = candidate_physical_drc;
      best_result = std::move(candidate);
    }
  };

  struct AttemptResult
  {
    bool no_path = false;
    std::optional<DRBoxResult> result;
  };
  const auto keepBest = [&](AttemptResult candidate) {
    if (candidate.result) {
      keepBestResult(*candidate.result, physicalDrc(*candidate.result));
    }
    return candidate.no_path;
  };
  const auto run = [&](DRBox& box, int32_t preferred, DRProgressGuard& progress) -> AttemptResult {
    const size_t start_count = box.get_curr_result().get_route_violation_list().size();
    progress.rank_by_physical_drc = true;
    _router.updateBestResult(box);
    _router.buildDRBoxGraph(box);
    _router.exemptPinShape(model, box);
    bool no_path = false;
    try {
      _router.routeDRBox(box, &progress);
    } catch (const DRRepairNoPath& failure) {
      no_path = true;
#pragma omp critical(irt_parallel_dr_log)
      {
        RTLOG.info(Loc::current(), "RepairAlternative no collision-free path: seed=", preferred, ", net=", failure.net);
      }
    }
    _router.selectBestResult(box);
    _router.freeDRBox(box);
    const size_t result_count = box.get_curr_result().get_route_violation_list().size();
#pragma omp critical(irt_parallel_dr_log)
    {
      RTLOG.info(Loc::current(), "RepairAlternative box=", box_idx, ", seed=", preferred, ", input=", start_count, ", result=", result_count,
                 ", yielded=", progress.yielded);
    }
    return {no_path, std::move(box.get_curr_result())};
  };
  const auto attempt = [&](const DRBoxResult& base_result, int32_t preferred, bool strict, bool joint, DRProgressGuard& progress,
                           const std::set<int32_t>& blockers = {}, bool parallel_seed = false) -> AttemptResult {
    DRBox box;
    build(box, preferred, base_result, parallel_seed ? nullptr : active_box_counter);
    if (!_router.needRouting(box)) {
      return {};
    }
    _router.buildFixedRect(box);
    box.set_repair_strict_obstacles(strict);
    box.set_repair_joint_initial(joint);
    box.set_repair_extra_joint_nets(blockers);
    return run(box, preferred, progress);
  };
  const auto run_soft = [&](bool joint, int reroutes, int64_t budget, const std::set<int32_t>& blockers = {}, int64_t min_budget = 0,
                            bool stop_stagnant = false, int min_stagnant = 3) {
    DRProgressGuard progress;
    progress.reroutes_per_unresolved_net = reroutes;
    progress.min_work_budget = min_budget;
    progress.max_work_budget = budget;
    progress.stop_on_stagnant_budget = stop_stagnant;
    progress.min_stagnant_batches = min_stagnant;
    keepBest(attempt(best_result, -1, /*strict=*/false, joint, progress, blockers));
  };
  const auto shift_blockers = [&](size_t soft_limit, int64_t soft_budget) {
    const auto conflicts = collectViolationNets(best_result.get_route_violation_list());
    const size_t blocker_limit = std::clamp<size_t>(conflicts.size() + 2, 3, 6);
    const auto blockers = collectAdjacentBlockerNets(best, conflicts, blocker_limit);
    if (blockers.empty()) {
      return;
    }
    DRProgressGuard strict_progress;
    keepBest(attempt(best_result, -1, /*strict=*/true, /*joint=*/true, strict_progress, blockers));
    if (bestPhysicalDrc() > 0 && bestPhysicalDrc() <= soft_limit) {
      const int64_t min_budget = static_cast<int64_t>(4 * (conflicts.size() + blockers.size()));
      run_soft(/*joint=*/true, 8, soft_budget, blockers, min_budget);
    }
  };

  const auto peelDenseCluster = [&] {
    DRBox box;
    build(box, -1, best_result, active_box_counter);
    _router.buildFixedRect(box);
    _router.buildDRBoxGraph(box);
    DRIterParam* const base_param_ptr = box.get_dr_iter_param();
    const DRIterParam& base_param = *base_param_ptr;
    DRIterParam peel_param(base_param.get_prefer_wire_unit(), base_param.get_non_prefer_wire_unit(), base_param.get_off_track_wire_unit(),
                           base_param.get_bend_unit(), base_param.get_via_unit(), base_param.get_size(), base_param.get_offset(),
                           base_param.get_schedule_interval(), 3.0 * base_param.get_fixed_rect_unit(), 4.0 * base_param.get_routed_rect_unit(),
                           3.0 * base_param.get_violation_unit(), base_param.get_max_routed_times(), base_param.get_max_candidate_patch_num(),
                           base_param.get_all_violation_update(), base_param.get_reroute_clean_box());
    peel_param.set_final_clean(base_param.is_final_clean());
    peel_param.set_self_wire_unit(base_param.get_effective_self_wire_unit());
    box.set_dr_iter_param(&peel_param);
    _router.exemptPinShape(model, box);
    box.set_repair_strict_obstacles(false);
    box.set_repair_joint_initial(false);

    std::map<int32_t, std::vector<DRTask*>> tasks_by_net;
    for (int32_t task_idx : box.get_task_order_list()) {
      auto& task = box.get_dr_task_list()[task_idx];
      tasks_by_net[task.get_net_idx()].push_back(&task);
    }
    auto& result = box.get_curr_result();
    auto cur_violations = result.get_route_violation_list();
    auto cur_physical = deduplicatePhysicalViolations(cur_violations);
    const size_t start_drc = cur_violations.size();
    const size_t start_physical = cur_physical.size();
    for (int seed_round = 0; seed_round < 3; ++seed_round) {
      for (auto& violation : cur_violations) {
        _router.addRouteViolationToGraph(box, violation, /*allow_multi_net=*/true);
      }
    }

    struct SavedNetState
    {
      int32_t net_idx;
      std::vector<Segment<LayerCoord>> own;
      bool had_patch = false;
      std::vector<EXTLayerRect> patch;
      bool had_comp = false;
      std::map<int32_t, std::vector<Segment<LayerCoord>>> comp;
    };
    auto& own = result.get_net_own_result_map();
    auto& patches = result.get_net_own_patch_map();
    auto& components = box.get_net_component_result_map();
    const int32_t detect_margin = 2 * RTDM.getDatabase().get_detection_distance();
    const PlanarRect& box_real = box.get_box_rect().get_real_rect();
    const PlanarRect& box_grid = box.get_box_rect().get_grid_rect();
    const int32_t gcell_w = std::max<int32_t>(1, box_real.getXSpan() / std::max<int32_t>(1, box_grid.getXSpan() + 1));
    const int32_t gcell_h = std::max<int32_t>(1, box_real.getYSpan() / std::max<int32_t>(1, box_grid.getYSpan() + 1));
    const int32_t invalidation_margin = std::max(2 * detect_margin, 4 * std::max(gcell_w, gcell_h));
    const auto extendBounds = [](PlanarRect& bounds, bool& has_bounds, const PlanarRect& rect) {
      if (!has_bounds) {
        bounds = rect;
        has_bounds = true;
        return;
      }
      bounds.set_ll(std::min(bounds.get_ll_x(), rect.get_ll_x()), std::min(bounds.get_ll_y(), rect.get_ll_y()));
      bounds.set_ur(std::max(bounds.get_ur_x(), rect.get_ur_x()), std::max(bounds.get_ur_y(), rect.get_ur_y()));
    };
    const auto computeNetBounds = [&](const std::vector<Segment<LayerCoord>>& segs, const std::vector<EXTLayerRect>* net_patches) {
      PlanarRect bounds;
      bool has_bounds = false;
      for (const auto& seg : segs) {
        extendBounds(bounds, has_bounds, getSegmentRect(seg));
      }
      if (net_patches) {
        for (const auto& patch : *net_patches) {
          extendBounds(bounds, has_bounds, patch.get_real_rect());
        }
      }
      return std::pair{bounds, has_bounds};
    };
    const auto getNetBounds = [&](int32_t net_idx) {
      const auto patch_it = patches.find(net_idx);
      return computeNetBounds(own.at(net_idx), patch_it == patches.end() ? nullptr : &patch_it->second);
    };
    const auto snapshotNets = [&](std::span<const int32_t> nets) {
      std::vector<SavedNetState> saved;
      saved.reserve(nets.size());
      for (int32_t net_idx : nets) {
        SavedNetState state{};
        state.net_idx = net_idx;
        if (auto it = own.find(net_idx); it != own.end()) {
          state.own = it->second;
        }
        if (auto it = patches.find(net_idx); it != patches.end()) {
          state.had_patch = true;
          state.patch = it->second;
        }
        if (auto it = components.find(net_idx); it != components.end()) {
          state.had_comp = true;
          state.comp = it->second;
        }
        saved.push_back(std::move(state));
      }
      return saved;
    };
    const auto restoreNets = [&](const std::vector<SavedNetState>& saved) {
      std::vector<EXTLayerRect> no_patches;
      for (const auto& s : saved) {
        _router.resetDRNetResult(box, s.net_idx, tasks_by_net.at(s.net_idx));
        // Clear components without tasks from the graph before restoring the saved segments.
        if (auto cur_comp = components.find(s.net_idx); cur_comp != components.end()) {
          for (auto& [_, segments] : cur_comp->second) {
            _router.updateGraph(box, ChangeType::kDel, s.net_idx, segments, no_patches);
          }
        }
      }
      for (const auto& s : saved) {
        if (s.had_comp) {
          components[s.net_idx] = s.comp;
        } else {
          components.erase(s.net_idx);
        }
        box.markDRCCacheNetDirty(s.net_idx);
        own[s.net_idx] = s.own;
        if (s.had_patch) {
          patches[s.net_idx] = s.patch;
        }
        _router.updateGraph(box, ChangeType::kAdd, s.net_idx, own.at(s.net_idx), s.had_patch ? patches.at(s.net_idx) : no_patches);
        _router.updateNetShapeIndex(box, s.net_idx);
        // Reset materializes a patch entry even when the saved net had none.
        if (!s.had_patch) {
          patches.erase(s.net_idx);
        }
      }
    };

    const auto countViolationDegree = [&] {
      std::map<int32_t, size_t> degree;
      for (const auto& violation : cur_physical) {
        for (int32_t net_idx : violation.get_violation_net_set()) {
          if (tasks_by_net.contains(net_idx)) {
            ++degree[net_idx];
          }
        }
      }
      return degree;
    };
    // The exclusion remains valid because only nets with tasks can gain owned geometry.
    std::set<int32_t> unroutable_own_nets;
    for (const auto& [net_idx, _] : own) {
      if (!tasks_by_net.contains(net_idx)) {
        unroutable_own_nets.insert(net_idx);
      }
    }

    size_t via_wins = 0;
    if (!cur_violations.empty()) {
      via_wins += optimizeBoxViaMasters(model, box, cur_violations, /*update_graph=*/true, /*max_passes=*/1).wins();
      cur_physical = deduplicatePhysicalViolations(cur_violations);
    }
    DRPeelRouteBudget peel_budget = DRPeelRouteBudget::create(countViolationDegree().size(), has_next_range);
    const auto started = std::chrono::steady_clock::now();
    size_t single_wins = 0;
    size_t knot_wins = 0;
    size_t fast_rejects = 0;
    size_t full_checks = 0;
    const auto acceptImprovement = [&](const std::vector<Violation>& local_violations, size_t old_touched) {
      if (countPhysicalViolations(local_violations) >= old_touched) {
        ++fast_rejects;
        return false;
      }
      ++full_checks;
      auto next_violations = _router.getIncrementalBoxRouteViolationList(box);
      auto next_physical = deduplicatePhysicalViolations(next_violations);
      if (std::pair{next_physical.size(), next_violations.size()} >= std::pair{cur_physical.size(), cur_violations.size()}) {
        return false;
      }
      cur_violations = std::move(next_violations);
      cur_physical = std::move(next_physical);
      return true;
    };
    constexpr size_t kMaxSingleAttempts = 96;
    constexpr size_t kMaxKnotAttempts = 32;
    struct FailedSingleNetState
    {
      size_t touched = 0;
      PlanarRect bounds;
      bool has_bounds = false;
    };
    for (int cycle = 0; cycle < 3 && !cur_violations.empty() && !peel_budget.exhausted(); ++cycle) {
      size_t cycle_wins = 0;
      // Retry failed nets in the next cycle because routing penalties change.
      std::unordered_map<int32_t, FailedSingleNetState> failed_single_nets;
      for (int pass = 0; pass < 4 && !cur_violations.empty() && !peel_budget.exhausted(); ++pass) {
        const auto degree = countViolationDegree();
        std::vector<std::pair<int32_t, size_t>> ranked_nets(degree.begin(), degree.end());
        const size_t count = std::min(kMaxSingleAttempts, ranked_nets.size());
        std::ranges::partial_sort(ranked_nets, ranked_nets.begin() + count,
                                  [](const auto& lhs, const auto& rhs) { return lhs.second != rhs.second ? lhs.second > rhs.second : lhs.first < rhs.first; });
        ranked_nets.resize(count);

        size_t pass_wins = 0;
        for (const auto& [net_idx, _] : ranked_nets) {
          if (peel_budget.exhausted() || cur_violations.empty()) {
            break;
          }
          const size_t old_touched
              = std::ranges::count_if(cur_physical, [net_idx](const Violation& violation) { return violation.get_violation_net_set().contains(net_idx); });
          if (old_touched == 0) {
            continue;
          }
          if (auto it = failed_single_nets.find(net_idx); it != failed_single_nets.end() && it->second.touched == old_touched) {
            continue;
          }
          const std::vector<int32_t> single{net_idx};
          const std::set<int32_t> subset{net_idx};
          const auto saved = snapshotNets(single);
          peel_budget.recordRoutes(1);
          _router.routeDRNet(box, net_idx);
          const auto local_violations = getSubsetViolationsFast(box, subset);
          if (acceptImprovement(local_violations, old_touched)) {
            ++single_wins;
            peel_budget.recordWin();
            ++pass_wins;
            ++cycle_wins;
            failed_single_nets.erase(net_idx);
            // Invalidate nearby failed attempts using the bounds of removed and added geometry.
            auto [changed_bounds, changed_has_bounds] = getNetBounds(net_idx);
            const auto [old_bounds, old_has_bounds] = computeNetBounds(saved.front().own, &saved.front().patch);
            if (old_has_bounds) {
              extendBounds(changed_bounds, changed_has_bounds, old_bounds);
            }
            if (changed_has_bounds) {
              changed_bounds = RTUTIL.getEnlargedRect(changed_bounds, invalidation_margin);
            }
            std::erase_if(failed_single_nets, [&](const auto& entry) {
              return !entry.second.has_bounds || !changed_has_bounds || RTUTIL.isClosedOverlap(changed_bounds, entry.second.bounds);
            });
            continue;
          }
          restoreNets(saved);
          const auto [bounds, has_bounds] = getNetBounds(net_idx);
          failed_single_nets[net_idx] = {old_touched, bounds, has_bounds};
        }
        if (pass_wins == 0) {
          break;
        }
      }

      if (!cur_violations.empty() && !peel_budget.exhausted()) {
        for (auto& violation : cur_violations) {
          _router.addRouteViolationToGraph(box, violation, /*allow_multi_net=*/true);
        }

        struct ConflictGroup
        {
          std::vector<int32_t> base_nets;
          Violation representative;
          size_t score;
        };
        const auto degree = countViolationDegree();
        std::vector<ConflictGroup> groups;
        std::set<std::vector<int32_t>> seen_groups;
        for (const auto& violation : cur_physical) {
          std::vector<int32_t> base_nets;
          size_t score = 0;
          for (int32_t net_idx : violation.get_violation_net_set()) {
            if (auto it = degree.find(net_idx); it != degree.end()) {
              base_nets.push_back(net_idx);
              score += it->second;
              if (base_nets.size() == 2) {
                break;
              }
            }
          }
          if (!base_nets.empty() && seen_groups.insert(base_nets).second) {
            // Keep a copy because accepting a knot replaces the violation list.
            groups.push_back({std::move(base_nets), violation, score});
          }
        }
        const size_t count = std::min(kMaxKnotAttempts, groups.size());
        std::ranges::partial_sort(groups, groups.begin() + count, [](const ConflictGroup& lhs, const ConflictGroup& rhs) {
          return lhs.score != rhs.score ? lhs.score > rhs.score : lhs.base_nets < rhs.base_nets;
        });
        groups.resize(count);

        const auto tryKnotLNS = [&](const std::vector<int32_t>& knot, int max_mini_iters) -> bool {
          if (!peel_budget.canAfford(knot.size())) {
            return false;
          }
          const std::set<int32_t> knot_set(knot.begin(), knot.end());
          size_t old_touched = 0;
          for (const auto& violation : cur_physical) {
            if (std::ranges::any_of(violation.get_violation_net_set(), [&](int32_t net_idx) { return knot_set.contains(net_idx); })) {
              ++old_touched;
            }
          }
          if (old_touched == 0) {
            return false;
          }
          const auto saved = snapshotNets(knot);
          std::vector<int32_t> order = knot;
          // Reserve enough calls to reroute the full knot before resetting any net.
          for (int mini = 0; mini < max_mini_iters && peel_budget.canAfford(order.size()); ++mini) {
            for (int32_t net_idx : order) {
              _router.resetDRNetResult(box, net_idx, tasks_by_net.at(net_idx));
            }
            for (int32_t net_idx : order) {
              peel_budget.recordRoutes(1);
              _router.routeDRNet(box, net_idx);
            }
            const auto local_violations = getSubsetViolationsFast(box, knot_set);
            if (acceptImprovement(local_violations, old_touched)) {
              ++knot_wins;
              peel_budget.recordWin();
              ++cycle_wins;
              return true;
            }
            if (mini + 1 < max_mini_iters) {
              const auto still_bad = collectViolationNets(local_violations);
              const auto split = std::stable_partition(order.begin(), order.end(), [&](int32_t net_idx) { return still_bad.contains(net_idx); });
              if (split == order.begin() || split == order.end() || mini >= 1) {
                if (split > order.begin() + 1) {
                  std::reverse(order.begin(), split);
                } else {
                  std::reverse(order.begin(), order.end());
                }
              }
            }
          }
          restoreNets(saved);
          return false;
        };
        DRPeelStagnationGuard knot_guard{5};
        for (const auto& conflict_group : groups) {
          if (peel_budget.exhausted() || cur_violations.empty()) {
            break;
          }
          const auto& base_nets = conflict_group.base_nets;
          const auto all_conflicts = collectViolationNets(cur_physical);
          if (!std::ranges::any_of(base_nets, [&](int32_t net_idx) { return all_conflicts.contains(net_idx); })) {
            continue;
          }
          auto exclude = unroutable_own_nets;
          exclude.insert(base_nets.begin(), base_nets.end());
          const auto tight_neighbors = collectSpatialKnotNeighbors(box, conflict_group.representative, exclude, all_conflicts, 2, 4);
          auto tight_knot = base_nets;
          tight_knot.insert(tight_knot.end(), tight_neighbors.begin(), tight_neighbors.end());
          bool knot_attempted = tight_knot.size() >= 2;
          bool knot_won = knot_attempted && tryKnotLNS(tight_knot, /*max_mini_iters=*/2);
          if (!knot_won && !has_next_range && !peel_budget.exhausted()) {
            const auto wide_neighbors = collectSpatialKnotNeighbors(box, conflict_group.representative, exclude, all_conflicts, 4, 8);
            if (wide_neighbors.size() > tight_neighbors.size()) {
              auto wide_knot = base_nets;
              wide_knot.insert(wide_knot.end(), wide_neighbors.begin(), wide_neighbors.end());
              knot_attempted = true;
              knot_won = tryKnotLNS(wide_knot, /*max_mini_iters=*/3);
            }
          }
          if (knot_won) {
            knot_guard.recordWin();
          } else if (knot_attempted && knot_guard.recordReject()) {
            break;
          }
        }
      }
      if (cycle_wins == 0) {
        break;
      }
    }

    const double elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();
    if (!cur_violations.empty()) {
      via_wins += optimizeBoxViaMasters(model, box, cur_violations, /*update_graph=*/true, /*max_passes=*/1).wins();
      cur_physical = deduplicatePhysicalViolations(cur_violations);
    }
#pragma omp critical(irt_parallel_dr_log)
    {
      RTLOG.info(Loc::current(), "DenseClusterPeel box=", box_idx, ", drc=", start_drc, "->", cur_violations.size(), ", phys_drc=", start_physical, "->",
                 cur_physical.size(), ", single_wins=", single_wins, ", knot_wins=", knot_wins, ", via_wins=", via_wins, ", fast_rejects=", fast_rejects,
                 ", full_checks=", full_checks, ", route_calls=", peel_budget.total_routes, ", stagnant_routes=", peel_budget.stagnant_routes,
                 ", budget=", peel_budget.stagnant_limit, "/", peel_budget.total_limit, ", elapsed_sec=", elapsed);
    }
    result.get_route_violation_list() = std::move(cur_violations);
    keepBestResult(result, cur_physical.size());
    _router.freeDRBox(box);
    box.set_dr_iter_param(base_param_ptr);
  };

  DRProgressGuard first_progress;
  if (has_next_range) {
    if (physical_input_count > kSmallClusterLimit) {
      peelDenseCluster();
      if (bestPhysicalDrc() == 0) {
        return std::move(best_result);
      }
      if (bestPhysicalDrc() <= kSmallClusterLimit) {
        run_soft(/*joint=*/false, 6, 96);
      } else {
        run_soft(/*joint=*/false, 6, 160, {}, /*min_budget=*/0, /*stop_stagnant=*/true, /*min_stagnant=*/6);
      }
    } else {
      first_progress.reroutes_per_unresolved_net = 6;
      first_progress.max_work_budget = 96;
      keepBest(run(first, -1, first_progress));
    }
    if (bestPhysicalDrc() > 0 && bestPhysicalDrc() <= kSmallClusterLimit) {
      shift_blockers(kSmallClusterLimit, /*soft_budget=*/80);
    }
  } else if (physical_input_count <= kSmallClusterLimit) {
    constexpr size_t kMaxStrictSeedAttempts = 3;
    constexpr size_t kMaxConsecutiveNoPathSeeds = 2;
    const DRBoxResult input = best_result;
    const auto conflicts = collectViolationNets(input.get_route_violation_list());
    std::vector<int32_t> order;
    for (int32_t task : first.get_task_order_list()) {
      order.push_back(first.get_dr_task_list()[task].get_net_idx());
    }
    const auto tried = drRepairPrimarySeed(order, conflicts);
    auto alt_seeds = drRepairAlternativeSeeds(order, conflicts, tried);
    alt_seeds.resize(std::min(alt_seeds.size(), kMaxStrictSeedAttempts));
    const size_t total_seeds = 1 + alt_seeds.size();
    size_t consecutive_no_path = 0;
    const auto shouldStop = [&] { return bestPhysicalDrc() == 0 || consecutive_no_path >= kMaxConsecutiveNoPathSeeds; };
    const auto trySeed = [&](int32_t seed, bool parallel_seed = false) {
      DRProgressGuard progress;
      return attempt(input, seed, /*strict=*/true, /*joint=*/true, progress, {}, parallel_seed);
    };
    first.set_repair_strict_obstacles(true);
    first.set_repair_joint_initial(true);
    if (inner_seed_threads > 1 && total_seeds > 1) {
      // Keep graph construction and incremental DRC on each seed's thread.
      first.set_active_box_counter(nullptr);
      std::array<AttemptResult, 1 + kMaxStrictSeedAttempts> candidates{};
      std::array<std::exception_ptr, 1 + kMaxStrictSeedAttempts> failures{};
#pragma omp parallel for schedule(dynamic, 1) num_threads(std::min<int>(inner_seed_threads, static_cast<int>(total_seeds)))
      for (size_t i = 0; i < total_seeds; ++i) {
        try {
          candidates[i] = i == 0 ? run(first, -1, first_progress) : trySeed(alt_seeds[i - 1], /*parallel_seed=*/true);
        } catch (...) {
          failures[i] = std::current_exception();
        }
      }
      // Apply results in seed order, starting with the primary attempt and honoring the early-stop condition.
      for (size_t i = 0; i < total_seeds && !shouldStop(); ++i) {
        if (failures[i]) {
          std::rethrow_exception(failures[i]);
        }
        consecutive_no_path = keepBest(std::move(candidates[i])) ? consecutive_no_path + 1 : 0;
      }
    } else {
      consecutive_no_path = keepBest(run(first, -1, first_progress)) ? 1 : 0;
      for (int32_t seed : alt_seeds) {
        if (shouldStop()) {
          break;
        }
        consecutive_no_path = keepBest(trySeed(seed)) ? consecutive_no_path + 1 : 0;
      }
    }
    if (bestPhysicalDrc() > 0) {
      shift_blockers(kSmallClusterLimit, /*soft_budget=*/80);
    }
    if (bestPhysicalDrc() > 0) {
      run_soft(/*joint=*/true, 12, 120);
    }
    if (bestPhysicalDrc() > 0 && (bestPhysicalDrc() < physical_input_count || physical_input_count <= 6)) {
      run_soft(/*joint=*/false, 12, 120);
    }
  } else {
    peelDenseCluster();
    if (bestPhysicalDrc() == 0) {
      return std::move(best_result);
    }
    if (bestPhysicalDrc() <= kSmallClusterLimit) {
      shift_blockers(kSmallClusterLimit, /*soft_budget=*/80);
      if (bestPhysicalDrc() > 0) {
        run_soft(/*joint=*/true, 12, 120);
      }
      if (bestPhysicalDrc() > 0) {
        run_soft(/*joint=*/false, 12, 120);
      }
    } else {
      run_soft(/*joint=*/false, 6, 120, {}, /*min_budget=*/0, /*stop_stagnant=*/true, /*min_stagnant=*/4);
      if (bestPhysicalDrc() > 0 && bestPhysicalDrc() <= kSmallClusterLimit) {
        shift_blockers(kSmallClusterLimit, /*soft_budget=*/80);
        if (bestPhysicalDrc() > 0) {
          run_soft(/*joint=*/true, 12, 120);
        }
      }
    }
  }
  return optimizeBestResultViaMasters(std::move(best_result));
}

void DetailedRouter::prepareJointRepair(DRBox& box, const std::vector<int32_t>& order, std::vector<int32_t>& routing)
{
  const auto conflicts = collectViolationNets(box.get_curr_result().get_route_violation_list());
  routing.clear();
  for (int net : order) {
    if (conflicts.contains(net)) {
      routing.push_back(net);
    }
  }
  const auto& extra_nets = box.get_repair_extra_joint_nets();
  for (int net : order) {
    if (extra_nets.contains(net) && !conflicts.contains(net)) {
      routing.push_back(net);
    }
  }
  // Remove every participating component before routing and score the batch after all nets reconnect.
  for (int net : routing) {
    std::vector<DRTask*> tasks;
    for (int task : box.get_task_order_list()) {
      if (box.get_dr_task_list()[task].get_net_idx() == net) {
        tasks.push_back(&box.get_dr_task_list()[task]);
      }
    }
    resetDRNetResult(box, net, tasks);
  }
}

bool DRRefinementImpl::evacuateHotspotClusters(DRModel& dr_model, DRIterParam& base_param, int32_t stage_iter, bool allow_parallel)
{
  constexpr size_t kDirectTilePhysicalThreshold = 1000;
  constexpr size_t kMinDenseClusterViolations = 2;
  constexpr size_t kMaxDenseClusters = 6;
  constexpr size_t kMaxEvacuateNets = 32;
  constexpr size_t kMaxVerifyRounds = 6;
  auto& database = RTDM.getDatabase();
  const auto& gcell_map = database.get_gcell_map();
  auto& gcell_axis = database.get_gcell_axis();
  auto& model_result = dr_model.get_curr_result();
  const auto& violations = model_result.get_route_violation_list();
  const auto physical_violations = deduplicatePhysicalViolations(violations);
  const auto before_score = std::pair{physical_violations.size(), violations.size()};
  if (physical_violations.size() < kMinDenseClusterViolations || gcell_map.empty()) {
    return false;
  }

  const auto violation_grid_rects = getViolationGridRects(physical_violations, gcell_axis);
  const int32_t gcell_x = gcell_map.get_x_size();
  const int32_t gcell_y = gcell_map.get_y_size();
  std::vector<PlanarRect> cluster_cores;
  if (physical_violations.size() > kDirectTilePhysicalThreshold) {
    cluster_cores = buildResidualMicroWindows(violation_grid_rects, gcell_x, gcell_y, /*expand_size=*/3, /*max_box_size=*/14,
                                              /*max_windows=*/kMaxDenseClusters);
  } else {
    auto cluster_plan = buildRoutableRepairBoxes(violation_grid_rects, gcell_x, gcell_y, /*initial_expand_size=*/1,
                                                 /*min_expand_size=*/1, /*max_box_size=*/36);
    cluster_cores = std::move(cluster_plan.boxes);
    if (!cluster_plan.skipped_boxes.empty()) {
      const auto skipped_rects = getOverlappingViolationRects(violation_grid_rects, cluster_plan.skipped_boxes);
      const auto tiles = buildResidualMicroWindows(skipped_rects, gcell_x, gcell_y, /*expand_size=*/3, /*max_box_size=*/14, /*max_windows=*/4);
      for (const auto& tile : tiles) {
        if (std::ranges::find(cluster_cores, tile) == cluster_cores.end()) {
          cluster_cores.push_back(tile);
        }
      }
    }
  }
  const auto clusters = rankRepairBoxes(cluster_cores, violation_grid_rects, kMinDenseClusterViolations, kMaxDenseClusters);
  if (clusters.empty()) {
    return false;
  }

  const bool scoped = isMegaDesign(dr_model);
  RepairSnapshot saved_model_result(dr_model);
  const struct RestoreIterParam
  {
    DRModel& model;
    DRIterParam param;
    ~RestoreIterParam() { model.set_dr_iter_param(param); }
  } restore_iter_param{dr_model, dr_model.get_dr_iter_param()};
  DRIterParam evac_param(base_param.get_prefer_wire_unit(), base_param.get_non_prefer_wire_unit(), base_param.get_off_track_wire_unit(),
                         base_param.get_bend_unit(), base_param.get_via_unit(), base_param.get_size(), base_param.get_offset(),
                         base_param.get_schedule_interval(), 2.0 * base_param.get_fixed_rect_unit(), 5.0 * base_param.get_routed_rect_unit(),
                         base_param.get_violation_unit(), base_param.get_max_routed_times(), base_param.get_max_candidate_patch_num(),
                         base_param.get_all_violation_update(), base_param.get_reroute_clean_box());
  evac_param.set_final_clean(base_param.is_final_clean());
  evac_param.set_self_wire_unit(base_param.get_effective_self_wire_unit());
  _router.setDRIterParam(dr_model, dr_model.get_iter(), evac_param);
  if (!scoped) {
    _router.splitNetResultByGCell(dr_model);
  }
  const int32_t pitch = RTDM.getOnlyPitch();
  const PlanarRect grid_bounds(0, 0, gcell_x - 1, gcell_y - 1);
  const auto rectString
      = [](const PlanarRect& rect) { return RTUTIL.getString(rect.get_ll_x(), ",", rect.get_ll_y(), "-", rect.get_ur_x(), ",", rect.get_ur_y()); };
  struct ClusterWindow
  {
    size_t cluster_idx;
    PlanarRect core_grid_rect;
    PlanarRect core_real_rect;
    PlanarRect evac_grid_rect;
    uint64_t layer_mask;
  };
  std::vector<ClusterWindow> windows;
  std::vector<PlanarRect> wave_bounds;
  const auto layer_count = static_cast<int64_t>(std::min<size_t>(std::numeric_limits<uint64_t>::digits, database.get_routing_layer_list().size()));
  for (size_t cluster_idx = 0; cluster_idx < clusters.size(); ++cluster_idx) {
    const auto& core_grid_rect = clusters[cluster_idx].rect;
    const PlanarRect core_real_rect = RTUTIL.getRealRectByGCell(core_grid_rect, gcell_axis);
    uint64_t layer_mask = 0;
    for (size_t i = 0; i < physical_violations.size(); ++i) {
      if (!RTUTIL.isClosedOverlap(core_grid_rect, violation_grid_rects[i])) {
        continue;
      }
      const auto& violation = physical_violations[i];
      const int64_t layer = violation.get_violation_shape().get_layer_idx();
      if (layer < 0 || layer >= layer_count) {
        continue;
      }
      const bool different_layer_cut = violation.get_violation_type() == ViolationType::kDifferentLayerCutSpacing;
      const bool is_routing = violation.get_is_routing();
      const int32_t span = different_layer_cut ? 2 : 1;
      // Evacuate pass-through wires on adjacent routing layers to make room for via detours.
      const int64_t first_layer = is_routing ? std::max<int64_t>(0, layer - 1) : layer;
      const int64_t last_layer = std::min<int64_t>(layer_count - 1, layer + (is_routing ? 1 : span));
      for (int64_t affected_layer = first_layer; affected_layer <= last_layer; ++affected_layer) {
        layer_mask |= uint64_t{1} << affected_layer;
      }
    }
    if (layer_mask == 0) {
      continue;
    }

    PlanarRect evac_grid_rect;
    int32_t box_size = 0;
    for (int32_t margin = 8; margin >= 3; --margin) {
      evac_grid_rect = RTUTIL.getRegularRect(RTUTIL.getEnlargedRect(core_grid_rect, margin), grid_bounds);
      box_size = std::max(evac_grid_rect.getXSpan(), evac_grid_rect.getYSpan()) + 1;
      if (box_size <= 44) {
        break;
      }
    }
    if (box_size > 48) {
      continue;
    }

    windows.push_back({cluster_idx, core_grid_rect, core_real_rect, evac_grid_rect, layer_mask});
    wave_bounds.push_back(RTUTIL.getEnlargedRect(evac_grid_rect, 2));
  }

  const auto prepareWave = [&](std::span<DRBox> boxes) {
    const auto candidates = scoped ? _router.collectRepairWaveNets(dr_model, boxes) : std::vector<int32_t>{};
    saved_model_result.save(candidates);
    if (scoped) {
      _router.splitNetResultByGCell(dr_model, &candidates);
    }
    _router.splitRepairBoxResultBatch(dr_model, boxes, scoped ? &candidates : nullptr);
  };
  std::vector<PlanarRect> dirty_windows;
  struct EvacuationResult
  {
    size_t candidates = 0;
    size_t evacuated = 0;
    int64_t freed_dbu = 0;
    size_t original_drc = 0;
  };
  const auto routeWindow = [&](DRBox& box, const ClusterWindow& window) -> EvacuationResult {
    const auto& core_real_rect = window.core_real_rect;
    const uint64_t layer_mask = window.layer_mask;
    _router.buildAccessPoint(box);
    _router.buildRepairRouteViolation(dr_model, box);
    _router.initDRTaskList(dr_model, box);
    _router.buildFixedRect(box);
    box.get_curr_result().get_route_violation_list() = _router.getIncrementalBoxRouteViolationList(box);
    _router.buildDRBoxGraph(box);
    _router.exemptPinShape(dr_model, box);

    const DRBoxResult original = box.get_curr_result();
    const auto& orig_violations = original.get_route_violation_list();
    const auto orig_score = violationScore(orig_violations);
    const auto conflict_nets = collectViolationNets(orig_violations);
    std::map<int32_t, std::vector<DRTask*>> tasks_by_net;
    for (int32_t task_idx : box.get_task_order_list()) {
      auto& task = box.get_dr_task_list()[task_idx];
      tasks_by_net[task.get_net_idx()].push_back(&task);
    }
    std::vector<std::pair<int64_t, int32_t>> candidates;
    const auto& access_points = box.get_net_access_point_map();
    for (const auto& [net_idx, segments] : original.get_net_own_result_map()) {
      if (conflict_nets.contains(net_idx) || !tasks_by_net.contains(net_idx)) {
        continue;
      }
      const auto points = access_points.find(net_idx);
      if (points != access_points.end()
          && std::ranges::any_of(points->second, [&](const AccessPoint* ap) { return RTUTIL.isInside(core_real_rect, ap->get_real_coord()); })) {
        continue;
      }
      const int64_t old_core_len = coreWireLength(segments, core_real_rect, layer_mask);
      if (old_core_len > 0) {
        candidates.emplace_back(old_core_len, net_idx);
      }
    }
    const size_t candidate_count = std::min(kMaxEvacuateNets, candidates.size());
    std::ranges::partial_sort(candidates, candidates.begin() + candidate_count,
                              [](const auto& lhs, const auto& rhs) { return lhs.first != rhs.first ? lhs.first > rhs.first : lhs.second < rhs.second; });
    candidates.resize(candidate_count);

    box.set_repair_strict_obstacles(false);
    box.set_evacuation_core(core_real_rect, 1.5 * base_param.get_prefer_wire_unit() * pitch, layer_mask);
    auto& result = box.get_curr_result();
    auto& own = result.get_net_own_result_map();
    auto& patches = result.get_net_own_patch_map();
    auto& components = box.get_net_component_result_map();
    const auto restoreSingleNet
        = [&](int32_t net_idx, const std::vector<DRTask*>& net_task_list, const std::vector<Segment<LayerCoord>>& saved_own, bool had_patch,
              const std::vector<EXTLayerRect>& saved_patch, bool had_comp, const std::map<int32_t, std::vector<Segment<LayerCoord>>>& saved_comp) {
            _router.resetDRNetResult(box, net_idx, net_task_list);
            std::vector<EXTLayerRect> no_patches;
            auto cur_comp = components.find(net_idx);
            if (cur_comp != components.end()) {
              for (auto& [_, segments] : cur_comp->second) {
                _router.updateGraph(box, ChangeType::kDel, net_idx, segments, no_patches);
              }
            }
            if (had_comp) {
              components[net_idx] = saved_comp;
            } else {
              components.erase(net_idx);
            }
            box.markDRCCacheNetDirty(net_idx);
            own[net_idx] = saved_own;
            if (had_patch) {
              patches[net_idx] = saved_patch;
            } else {
              patches.erase(net_idx);
            }
            _router.updateGraph(box, ChangeType::kAdd, net_idx, own.at(net_idx), had_patch ? patches.at(net_idx) : no_patches);
            _router.updateNetShapeIndex(box, net_idx);
          };
    const auto cleanupFailedRouteState = [&] { box.get_route_state().resetFailedTask(box.get_box_graph()); };

    std::map<int32_t, int64_t> evacuated;
    for (const auto& [old_core_len, net_idx] : candidates) {
      const auto& net_task_list = tasks_by_net.at(net_idx);
      const auto saved_own = own.at(net_idx);
      const auto patch_it = patches.find(net_idx);
      const bool had_patch = patch_it != patches.end();
      const auto saved_patch = had_patch ? patch_it->second : std::vector<EXTLayerRect>{};
      const auto comp_it = components.find(net_idx);
      const bool had_comp = comp_it != components.end();
      const auto saved_comp = had_comp ? comp_it->second : std::map<int32_t, std::vector<Segment<LayerCoord>>>{};
      try {
        _router.routeDRNet(box, net_idx);
        const int64_t new_core_len = coreWireLength(own.at(net_idx), core_real_rect, layer_mask);
        if (new_core_len < old_core_len) {
          evacuated.emplace(net_idx, old_core_len - new_core_len);
          continue;
        }
      } catch (const DRRepairNoPath&) {
        cleanupFailedRouteState();
      }
      restoreSingleNet(net_idx, net_task_list, saved_own, had_patch, saved_patch, had_comp, saved_comp);
    }
    box.clear_evacuation_core();
    box.set_repair_strict_obstacles(false);

    // Restore wires and patches directly because subset DRC reads the result maps and routing has finished.
    size_t verify_rounds = 0;
    while (!evacuated.empty()) {
      const bool restore_all = ++verify_rounds >= kMaxVerifyRounds;
      auto cur_violations = _router.getIncrementalBoxRouteViolationList(box);
      const auto cur_physical = deduplicatePhysicalViolations(cur_violations);
      std::set<int32_t> restore;
      for (const auto& violation : cur_physical) {
        auto selected = evacuated.end();
        for (int32_t net_idx : violation.get_violation_net_set()) {
          const auto found = evacuated.find(net_idx);
          if (found == evacuated.end()) {
            continue;
          }
          if (restore_all) {
            restore.insert(net_idx);
          } else if (selected == evacuated.end() || found->second < selected->second) {
            selected = found;
          }
        }
        if (selected != evacuated.end()) {
          restore.insert(selected->first);
        }
      }
      if (restore.empty()) {
        if (std::pair{cur_physical.size(), cur_violations.size()} <= orig_score) {
          result.get_route_violation_list() = std::move(cur_violations);
        } else {
          evacuated.clear();
        }
        break;
      }
      if (verify_rounds > kMaxVerifyRounds) {
        evacuated.clear();
        break;
      }
      for (int32_t net_idx : restore) {
        restoreNet(box, original, net_idx);
        evacuated.erase(net_idx);
      }
    }
    if (evacuated.empty()) {
      result = original;
      box.invalidateDRCCacheOwn();
    }
    const int64_t freed_dbu
        = std::accumulate(evacuated.begin(), evacuated.end(), int64_t{0}, [](int64_t sum, const auto& entry) { return sum + entry.second; });
    return {candidates.size(), evacuated.size(), freed_dbu, orig_violations.size()};
  };
  bool any_evacuated = false;
  const auto commitWindow = [&](DRBox& box, const ClusterWindow& window, const EvacuationResult& evacuation) {
    auto& result = box.get_curr_result();
    any_evacuated |= evacuation.evacuated > 0;
    const double freed_um = static_cast<double>(evacuation.freed_dbu) / database.get_micron_dbu();
    RTLOG.info(Loc::current(), "HotspotEvacuation cluster=", window.cluster_idx, " core=", rectString(window.core_grid_rect),
               " evac_box=", rectString(window.evac_grid_rect), " candidates=", evacuation.candidates, " evacuated=", evacuation.evacuated,
               " core_wire_freed_um=", freed_um, " drc=", evacuation.original_drc, "->", result.get_route_violation_list().size());
    saved_model_result.save(result);
    dirty_windows.push_back(box.get_box_rect().get_real_rect());
    _router.updateRepairDRModel(dr_model, result);
    _router.freeDRBox(box);
  };
  const auto reachesPeerEnvironment = [&](std::vector<DRBox>& boxes) {
    const int32_t distance = database.get_detection_distance();
    const auto& die_rect = database.get_die().get_real_rect();
    std::vector<PlanarRect> queries;
    for (DRBox& box : boxes) {
      queries.push_back(RTUTIL.getRegularRect(RTUTIL.getEnlargedRect(box.get_box_rect().get_real_rect(), distance), die_rect));
    }
    for (size_t i = 0; i < boxes.size(); ++i) {
      const auto overlapsPeer = [&](const PlanarRect& rect) {
        for (size_t j = 0; j < queries.size(); ++j) {
          if (i != j && RTUTIL.isOpenOverlap(rect, queries[j])) {
            return true;
          }
        }
        return false;
      };
      auto& result = boxes[i].get_curr_result();
      for (auto& [net, segments] : result.get_net_own_result_map()) {
        for (auto& segment : segments) {
          for (const auto& shape : RTDM.getNetDetailedShapeList(net, segment)) {
            if (overlapsPeer(shape.get_rect())) {
              return true;
            }
          }
        }
      }
      for (const auto& entry : result.get_net_own_patch_map()) {
        for (const auto& patch : entry.second) {
          if (overlapsPeer(patch.get_real_rect())) {
            return true;
          }
        }
      }
    }
    return false;
  };
  bool escaped = false;
  try {
    const auto waves = allow_parallel ? packDisjointRepairWaves(wave_bounds) : groupDisjointRepairWaves(wave_bounds);
    for (size_t wave_idx = 0; wave_idx < waves.size(); ++wave_idx) {
      if (!scoped && wave_idx > 0 && any_evacuated) {
        _router.splitNetResultByGCell(dr_model);
      }
      const auto& wave = waves[wave_idx];
      if (!allow_parallel || wave.size() == 1) {
        for (size_t index : wave) {
          const auto& window = windows[index];
          DRBox box;
          _router.initRepairDRBox(dr_model, box, window.evac_grid_rect, stage_iter, static_cast<int32_t>(window.cluster_idx));
          const auto single = std::span(&box, 1);
          prepareWave(single);
          _router.buildRepairNetEnvironmentBatch(dr_model, single);
          const auto evacuation = routeWindow(box, window);
          commitWindow(box, window, evacuation);
        }
        continue;
      }
      std::vector<DRBox> boxes(wave.size());
      for (size_t i = 0; i < wave.size(); ++i) {
        const auto& window = windows[wave[i]];
        _router.initRepairDRBox(dr_model, boxes[i], window.evac_grid_rect, stage_iter, static_cast<int32_t>(window.cluster_idx));
      }
      prepareWave(boxes);
      // Long patches can extend beyond the GCells that own them.
      if (reachesPeerEnvironment(boxes)) {
        escaped = true;
        break;
      }
      _router.buildRepairNetEnvironmentBatch(dr_model, boxes);
      // All workers read the same model geometry after ownership is split.
      std::vector<EvacuationResult> results(wave.size());
      std::vector<std::exception_ptr> failures(wave.size());
#pragma omp parallel for schedule(dynamic, 1)
      for (size_t i = 0; i < wave.size(); ++i) {
        try {
          results[i] = routeWindow(boxes[i], windows[wave[i]]);
        } catch (...) {
          failures[i] = std::current_exception();
        }
      }
      for (const auto& failure : failures) {
        if (failure) {
          std::rethrow_exception(failure);
        }
      }
      if (reachesPeerEnvironment(boxes)) {
        escaped = true;
        break;
      }
      for (size_t i = 0; i < wave.size(); ++i) {
        commitWindow(boxes[i], windows[wave[i]], results[i]);
      }
    }
  } catch (...) {
    saved_model_result.restore();
    throw;
  }
  if (escaped) {
    saved_model_result.restore();
    dr_model.set_dr_iter_param(restore_iter_param.param);
    RTLOG.warn(Loc::current(), "Hotspot evacuation geometry reached another window in its wave; replaying clusters in order");
    return evacuateHotspotClusters(dr_model, base_param, stage_iter, /*allow_parallel=*/false);
  }

  if (any_evacuated) {
    const auto edited = saved_model_result.nets();
    const auto* candidates = scoped ? &edited : nullptr;
    // Check stitched routes while a disconnected candidate can still be rolled back.
    if (!getDisconnectedNets(dr_model, candidates).empty()) {
      RTLOG.info(Loc::current(), "HotspotEvacuation rolled back: disconnected routes before assembly");
      saved_model_result.restore();
      return false;
    }
    _router.updateNetResult(dr_model, candidates);
    _router.updateNetPatch(dr_model, candidates);
    if (scoped) {
      auto dirty = saved_model_result.dirtyRegions({});
      dirty.insert(dirty.end(), dirty_windows.begin(), dirty_windows.end());
      _router.updateViolationForRegions(dr_model, dirty);
    } else {
      _router.updateViolation(dr_model);
    }
    const auto after_score = violationScore(model_result.get_route_violation_list());
    const bool connected = getDisconnectedNets(dr_model, candidates).empty();
    if (connected && after_score <= before_score) {
      return true;
    }
    RTLOG.info(Loc::current(), "HotspotEvacuation rolled back: connected=", connected, " drc=", before_score.second, "->", after_score.second,
               " phys_drc=", before_score.first, "->", after_score.first);
  }
  saved_model_result.restore();
  return false;
}

void DRRefinementImpl::runDynamicRepair(DRModel& model, int iter, DRIterParam& param, const DRMiddleOutcome& outcome, DRDynamicRepairState& state)
{
  constexpr int32_t kMinDynamicRepairIter = 5;
  constexpr size_t kMaxDynamicRepairRegions = 16;
  const int32_t curr_violation_num = _router.getRouteViolationNum(model);
  if (outcome.stalled.empty() || curr_violation_num == 0 || iter < kMinDynamicRepairIter) {
    return;
  }
  const int32_t max_dynamic_repair_violations = getScaledRepairViolationLimit(getActiveDRNetNum(model), 1500);
  if (curr_violation_num > max_dynamic_repair_violations) {
    return;
  }
  Monitor monitor;
  auto& result = model.get_curr_result();
  std::vector<Violation> stalled;
  for (const auto& violation : result.get_route_violation_list()) {
    if (outcome.stalled.contains(middleProblem(violation))) {
      stalled.push_back(violation);
    }
  }
  if (stalled.empty()) {
    return;
  }

  auto& axis = RTDM.getDatabase().get_gcell_axis();
  const int detection_distance = RTDM.getDatabase().get_detection_distance();
  const auto rectangles = _router.getRepairBoxRectList(stalled, std::max(1, param.get_size() / 2));
  struct RepairCandidate
  {
    PlanarRect grid;
    PlanarRect neighborhood;
    size_t stalled_count;
  };
  std::vector<RepairCandidate> selected;
  size_t oversized = 0;
  size_t covered = 0;
  for (const auto& grid : rectangles) {
    if (grid.getXSpan() + 1 > 50 || grid.getYSpan() + 1 > 50) {
      ++oversized;
      continue;
    }
    auto real = RTUTIL.getRealRectByGCell(grid, axis);
    auto neighborhood = RTUTIL.getEnlargedRect(real, detection_distance);
    bool repaired_this_round
        = std::ranges::any_of(outcome.repaired_regions, [&](const PlanarRect& previous) { return RTUTIL.isClosedOverlap(neighborhood, previous); });
    if (repaired_this_round) {
      ++covered;
      continue;
    }
    const auto stalled_count = std::ranges::count_if(
        stalled, [&](const Violation& violation) { return RTUTIL.isClosedOverlap(real, violation.get_violation_shape().get_real_rect()); });
    selected.push_back({grid, neighborhood, static_cast<size_t>(stalled_count)});
  }
  std::ranges::sort(selected, [](const RepairCandidate& lhs, const RepairCandidate& rhs) {
    if (lhs.stalled_count != rhs.stalled_count) {
      return lhs.stalled_count > rhs.stalled_count;
    }
    return CmpPlanarRectByXASC()(lhs.grid, rhs.grid);
  });
  if (selected.size() > kMaxDynamicRepairRegions) {
    selected.resize(kMaxDynamicRepairRegions);
  }
  std::vector<DRBox> neighborhoods(selected.size());
  for (size_t i = 0; i < selected.size(); ++i) {
    neighborhoods[i].get_box_rect().set_real_rect(selected[i].neighborhood);
  }
  _router.buildRepairNetEnvironmentBatch(model, neighborhoods, 0, /*exact_query=*/true);
  std::vector<DRLocalGeometry> geometry(neighborhoods.size());
#pragma omp parallel for schedule(dynamic, 1)
  for (size_t i = 0; i < neighborhoods.size(); ++i) {
    geometry[i] = middleRegionGeometry(neighborhoods[i]);
  }
  size_t kept = 0;
  for (size_t i = 0; i < selected.size(); ++i) {
    const auto& grid = selected[i].grid;
    const DRRepairRegion key{grid.get_ll_x(), grid.get_ll_y(), grid.get_ur_x(), grid.get_ur_y()};
    if (state.claim(key, std::move(geometry[i]))) {
      selected[kept++] = selected[i];
    }
  }
  const size_t unchanged = selected.size() - kept;
  selected.resize(kept);
  neighborhoods.clear();
  RTLOG.info(Loc::current(), "DynamicRepair select iter=", iter, " stalled=", stalled.size(), " regions=", rectangles.size(), " selected=", selected.size(),
             " oversized=", oversized, " already_repaired=", covered, " unchanged_attempt=", unchanged);
  if (selected.empty()) {
    return;
  }

  ensureFullRouteViolations(model);
  RepairSnapshot saved(model);
  const bool scoped = isMegaDesign(model);
  const size_t before = result.get_route_violation_list().size();
  DRIterParam saved_param = model.get_dr_iter_param();
  int saved_iter = model.get_iter();
  RTLOG.info(Loc::current(), "DynamicRepair begin iter=", iter, " regions=", selected.size(), " drc=", before);
  _router.setDRIterParam(model, iter, param);
  std::vector<DRBox> boxes(selected.size());
  if (!scoped) {
    _router.splitNetResultByGCell(model);
  }
  auto& database = RTDM.getDatabase();
  const auto& layers = database.get_routing_layer_list();
  const int32_t via_reach = _router.getMaxViaShapeReach();
  int32_t max_shape_reach = via_reach;
  for (const auto& layer : layers) {
    max_shape_reach = std::max(max_shape_reach, layer.get_min_width() / 2);
  }
  for (size_t i = 0; i < selected.size(); ++i) {
    _router.initRepairDRBox(model, boxes[i], selected[i].grid, iter, static_cast<int32_t>(i));
  }
  std::vector<PlanarRect> wave_bounds;
  for (auto& box : boxes) {
    wave_bounds.push_back(RTUTIL.getEnlargedRect(box.get_box_rect().get_real_rect(), detection_distance + max_shape_reach));
  }
  const auto wire_bounds = [&](const Segment<LayerCoord>& wire) {
    const auto& a = wire.get_first();
    const auto& b = wire.get_second();
    const int32_t reach = a.get_layer_idx() == b.get_layer_idx() ? layers[a.get_layer_idx()].get_min_width() / 2 : via_reach;
    return Utility::getEnlargedRect(getSegmentRect(wire), reach);
  };
  const auto patch_bounds = [](const EXTLayerRect& patch) { return patch.get_real_rect(); };

  const auto prepare = [&](std::span<DRBox> wave, const std::vector<int32_t>& candidates) {
    if (scoped) {
      _router.splitNetResultByGCell(model, &candidates);
    }
    _router.splitRepairBoxResultBatch(model, wave, scoped ? &candidates : nullptr);
    _router.buildRepairNetEnvironmentBatch(model, wave);
  };
  try {
    for (size_t first = 0; first < boxes.size();) {
      // Process a contiguous prefix per wave to preserve model append order.
      size_t last = first + 1;
      while (last < boxes.size() && std::none_of(wave_bounds.begin() + first, wave_bounds.begin() + last, [&](const auto& earlier) {
               return RTUTIL.isClosedOverlap(earlier, wave_bounds[last]);
             })) {
        ++last;
      }
      if (last - first > 1) {
        // Screen actual geometry because it can exceed the halo, and shared nets can be split again.
        const auto& wires = result.get_net_detailed_result_map();
        const auto& patches = result.get_net_detailed_patch_map();
        using Job = std::pair<const decltype(wires.begin()->second)*, const decltype(patches.begin()->second)*>;
        std::vector<Job> jobs;
        jobs.reserve(wires.size() + patches.size());
        auto wire = wires.begin();
        auto patch = patches.begin();
        while (wire != wires.end() || patch != patches.end()) {
          if (patch == patches.end() || (wire != wires.end() && wire->first < patch->first)) {
            jobs.emplace_back(&wire++->second, nullptr);
          } else if (wire == wires.end() || patch->first < wire->first) {
            jobs.emplace_back(nullptr, &patch++->second);
          } else {
            jobs.emplace_back(&wire++->second, &patch++->second);
          }
        }
        const size_t limit = last;
#pragma omp parallel for schedule(static) if (jobs.size() >= 1024) reduction(min : last)
        for (size_t job = 0; job < jobs.size(); ++job) {
          uint32_t mask = 0;
          const auto screen = [&](const auto* shapes, auto bounds) {
            if (!shapes) {
              return;
            }
            for (const auto& shape : *shapes) {
              const auto rect = bounds(shape);
              for (size_t i = first; i < std::min(last, limit); ++i) {
                if (RTUTIL.isClosedOverlap(rect, wave_bounds[i])) {
                  mask |= uint32_t{1} << i;
                }
              }
              if ((mask & (mask - 1)) != 0) {
                last = std::min<size_t>(last, std::countr_zero(mask & (mask - 1)));
              }
            }
          };
          const auto [net_wires, net_patches] = jobs[job];
          screen(net_wires, wire_bounds);
          screen(net_patches, patch_bounds);
        }
      }

      auto wave = std::span(boxes).subspan(first, last - first);
      const auto candidates = scoped || wave.size() > 1 ? _router.collectRepairWaveNets(model, wave) : std::vector<int32_t>{};
      saved.save(candidates);
      std::optional<RepairSnapshot> before_wave;
      if (wave.size() > 1) {
        before_wave.emplace(model, nullptr, /*force_sparse=*/true);
        before_wave->save(candidates);
        if (!scoped) {
          const auto save_empty = [&](const auto& entries) {
            for (const auto& [net, shapes] : entries) {
              if (shapes.empty()) {
                before_wave->save(net);
              }
            }
          };
          save_empty(result.get_net_detailed_result_map());
          save_empty(result.get_net_detailed_patch_map());
        }
      }
      prepare(wave, candidates);

      std::vector<std::exception_ptr> failures(wave.size());
      const int workers = std::min<int>(wave.size(), omp_get_max_threads());
#pragma omp parallel for schedule(static) num_threads(workers) if (workers > 1)
      for (size_t j = 0; j < wave.size(); ++j) {
        try {
          routeDynamicRepairWindow(model, wave[j]);
        } catch (...) {
          failures[j] = std::current_exception();
        }
      }
      for (const auto& failure : failures) {
        if (failure) {
          std::rethrow_exception(failure);
        }
      }

      bool escaped = false;
      for (size_t i = first; i + 1 < last && !escaped; ++i) {
        const auto crosses_later_window = [&](const auto& entries, auto bounds) {
          return std::ranges::any_of(entries, [&](const auto& entry) {
            return std::ranges::any_of(entry.second, [&](const auto& shape) {
              const auto rect = bounds(shape);
              return std::any_of(wave_bounds.begin() + i + 1, wave_bounds.begin() + last,
                                 [&](const auto& later) { return RTUTIL.isClosedOverlap(rect, later); });
            });
          });
        };
        auto& output = boxes[i].get_curr_result();
        escaped = crosses_later_window(output.get_net_own_result_map(), wire_bounds) || crosses_later_window(output.get_net_own_patch_map(), patch_bounds);
      }
      if (escaped) {
        before_wave->restore();
        for (size_t i = first; i < last; ++i) {
          DRBox box;
          _router.initRepairDRBox(model, box, selected[i].grid, iter, static_cast<int32_t>(i));
          const auto window = std::span(&box, 1);
          const auto nets = scoped ? _router.collectRepairWaveNets(model, window) : std::vector<int32_t>{};
          saved.save(nets);
          prepare(window, nets);
          routeDynamicRepairWindow(model, box);
          saved.save(box.get_curr_result());
          _router.updateRepairDRModel(model, box.get_curr_result());
          _router.freeDRBox(box);
        }
      } else {
        for (size_t i = first; i < last; ++i) {
          auto& output = boxes[i].get_curr_result();
          saved.save(output);
          if (!scoped && i + 1 < last) {
            // A subsequent unscoped split would erase empty model entries.
            std::erase_if(output.get_net_own_result_map(), [](const auto& entry) { return entry.second.empty(); });
            std::erase_if(output.get_net_own_patch_map(), [](const auto& entry) { return entry.second.empty(); });
          }
          _router.updateRepairDRModel(model, output);
        }
      }
      first = last;
    }
    const auto edited = saved.nets();
    _router.updateNetResult(model, scoped ? &edited : nullptr);
    _router.updateNetPatch(model, scoped ? &edited : nullptr);
    if (scoped) {
      _router.updateViolationForRegions(model, saved.dirtyRegions(boxes));
    } else {
      _router.updateViolation(model);
    }
    _router.patchFinalMinArea(model, nullptr, [&](int32_t net) { saved.save(net); });
  } catch (...) {
    saved.restore();
    model.set_dr_iter_param(saved_param);
    model.set_iter(saved_iter);
    throw;
  }
  const size_t after = result.get_route_violation_list().size();
  const auto edited = saved.nets();
  const bool connected = getDisconnectedNets(model, scoped ? &edited : nullptr).empty();
  const bool accepted = connected && after < before;
  if (!accepted) {
    saved.restore();
  } else {
    _router.updateBestResult(model);
  }
  model.set_dr_iter_param(saved_param);
  model.set_iter(saved_iter);
  _router.updateSummary(model);
  _router.printSummary(model);
  RTLOG.info(Loc::current(), "DynamicRepair end iter=", iter, " accepted=", accepted, " connected=", connected, " drc=", before, "->", after,
             " retained_drc=", result.get_route_violation_list().size(), monitor.getStatsInfo());
}

namespace {

constexpr int32_t kMaxRepairBoxSize = 44;

DRIterParam scaleRepairParam(const DRIterParam& base, double fixed_mult, double routed_mult, double violation_mult, double via_mult = 1.0)
{
  DRIterParam scaled(base.get_prefer_wire_unit(), base.get_non_prefer_wire_unit(), base.get_off_track_wire_unit(), base.get_bend_unit(),
                     via_mult * base.get_via_unit(), base.get_size(), base.get_offset(), base.get_schedule_interval(), fixed_mult * base.get_fixed_rect_unit(),
                     routed_mult * base.get_routed_rect_unit(), violation_mult * base.get_violation_unit(), base.get_max_routed_times(),
                     base.get_max_candidate_patch_num(), base.get_all_violation_update(), base.get_reroute_clean_box());
  scaled.set_final_clean(base.is_final_clean());
  scaled.set_self_wire_unit(base.get_effective_self_wire_unit());
  scaled.set_allow_pin_short_jog(base.get_allow_pin_short_jog());
  return scaled;
}

struct FinalCleanupParameters
{
  DRIterParam clean;
  std::vector<DRIterParam> repair;
};

FinalCleanupParameters makeFinalCleanupParameters()
{
  const int32_t unit = RTDM.getOnlyPitch();
  const double prefer = DRWireViaCost::prefer_wire_unit;
  const double non_prefer = DRWireViaCost::non_prefer_wire_unit;
  const double off_track = prefer;
  const double bend = 2 * prefer * unit;
  const double via = drSearchViaUnit(unit);
  const double fixed = 8 * non_prefer * unit;
  const double routed = 2 * non_prefer * unit;
  const double violation = 2 * non_prefer * unit;
  FinalCleanupParameters result;
  result.clean = DRIterParam(prefer, non_prefer, off_track, bend, via, 12, 0, 2, 4 * fixed, 4 * routed, 8 * violation, 12, 10, false, true);
  result.repair.emplace_back(prefer, non_prefer, off_track, bend, via, 10, 0, 1, 4 * fixed, 4 * routed, 4 * violation, 12, 10, true);
  result.repair.emplace_back(prefer, non_prefer, off_track, bend, via, 20, 0, 1, 4 * fixed, 4 * routed, 4 * violation, 12, 10, true);
  return result;
}

bool isNetDisconnected(DRNet& net, const DRModelResult& result, bool clean_multi_ap_active)
{
  if (net.get_dr_pin_list().size() < 2) {
    return false;
  }
  std::map<LayerCoord, std::set<int32_t>, CmpLayerCoordByXASC> pins;
  std::set<int32_t> pin_ids;
  for (DRPin& pin : net.get_dr_pin_list()) {
    const int32_t pin_idx = pin.get_pin_idx();
    pin_ids.insert(pin_idx);
    pins[pin.get_access_point().getRealLayerCoord()].insert(pin_idx);
    const auto& all = pin.get_candidate_access_point_list();
    const size_t count = clean_multi_ap_active ? all.size() : std::min(all.size(), pin.get_early_candidate_access_point_count());
    if (count >= 2) {
      for (size_t i = 0; i < count; ++i) {
        pins[all[i].getRealLayerCoord()].insert(pin_idx);
      }
    }
  }
  if (std::ranges::any_of(pins, [&](const auto& entry) { return entry.second.size() == pin_ids.size(); })) {
    return false;
  }
  const auto& routes = result.get_net_detailed_result_map();
  const auto found = routes.find(net.get_net_idx());
  if (found == routes.end() || found->second.empty()) {
    return true;
  }
  auto segments = found->second;
  if (!RTUTIL.passCheckingOblique(segments)) {
    return true;
  }
  RTUTIL.erasePointSegment(segments);
  RTUTIL.mergeOverlapSegment(segments, pins);
  const auto root = std::ranges::find_if(
      pins, [&](const auto& entry) { return std::ranges::any_of(segments, [&](const auto& segment) { return RTUTIL.isInside(segment, entry.first); }); });
  if (root == pins.end()) {
    return true;
  }
  return !RTUTIL.hasConnectedPins(root->first, segments, pins);
}

}

std::set<int32_t> getDisconnectedNets(DRModel& model, const std::vector<int32_t>* candidate_nets)
{
  const auto started = std::chrono::steady_clock::now();
  auto& nets = model.get_dr_net_list();
  const auto& region = RTDM.getDatabase().get_region_route();
  const auto& result = model.get_curr_result();
  const size_t count = candidate_nets ? candidate_nets->size() : nets.size();
  const auto netAt = [&](size_t index) -> DRNet& { return nets[candidate_nets ? (*candidate_nets)[index] : index]; };
  std::vector<uint8_t> failed(count, 0);
#pragma omp parallel for schedule(dynamic, 64)
  for (size_t i = 0; i < count; ++i) {
    DRNet& net = netAt(i);
    failed[i] = region.isActiveNet(net.get_net_idx()) && isNetDisconnected(net, result, model.get_clean_multi_ap_active());
  }
  std::set<int32_t> disconnected;
  for (size_t i = 0; i < count; ++i) {
    if (failed[i]) {
      disconnected.insert(netAt(i).get_net_idx());
    }
  }
  RTLOG.info(Loc::current(), "DR connectivity check: nets=", count, ", disconnected=", disconnected.size(),
             ", elapsed_sec=", std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count());
  return disconnected;
}

DRRouteGeometry routeGeometry(const DRModelResult& result, DRRouteGeometryMode mode)
{
  const auto& routes = result.get_net_detailed_result_map();
  if (omp_in_parallel() || routes.size() < 1024) {
    return routeGeometry(routes, mode);
  }

  std::vector<const std::vector<Segment<LayerCoord>>*> lists;
  lists.reserve(routes.size());
  for (const auto& [net, segments] : routes) {
    lists.push_back(&segments);
  }
  int64_t wire_dbu = 0;
  int64_t vias = 0;
#pragma omp parallel for reduction(+ : wire_dbu, vias) schedule(static)
  for (size_t i = 0; i < lists.size(); ++i) {
    const auto geometry = routeGeometry(*lists[i], mode);
    wire_dbu += geometry.wire_dbu;
    vias += geometry.via_steps;
  }
  return {wire_dbu, vias};
}

bool DRRefinementImpl::runPreRepairClean(DRModel& dr_model)
{
  const int32_t curr_violation_num = _router.getRouteViolationNum(dr_model);
  if (curr_violation_num <= 0) {
    return false;
  }

  Monitor monitor;
  auto clean = makeFinalCleanupParameters().clean;
  clean.set_final_clean(true);
  auto& result = dr_model.get_curr_result();
  DRModelResult original;
  assignResultParallel(original, result);
  const auto before = routeGeometry(original, DRRouteGeometryMode::kWireOnlyOnSameLayer);
  const auto before_drc = original.get_route_violation_list().size();
  const std::set<Violation, CmpViolation> original_violations(original.get_route_violation_list().begin(), original.get_route_violation_list().end());
  const auto log_completion = [&](const DRRouteGeometry& after, const auto& after_drc, bool accepted) {
    RTLOG.info(Loc::current(), "Pre-repair clean complete: drc=", before_drc, "->", after_drc, ", wire_dbu=", before.wire_dbu, "->", after.wire_dbu,
               ", vias=", before.via_steps, "->", after.via_steps, accepted ? " (accepted)" : " (rolled back)", monitor.getStatsInfo());
  };

  const DRIterParam saved_param = dr_model.get_dr_iter_param();
  dr_model.set_initial_routing(false);
  _router.setDRIterParam(dr_model, dr_model.get_iter() + 1, clean);
  _router.initDRBoxMap(dr_model);
  _router.buildBoxSchedule(dr_model);
  scopeMegaCleanPass(dr_model);
  _router.splitNetResult(dr_model);
  routeCleanBoxes(dr_model, /*merge_violations=*/false, "Pre-repair clean");
  _router.updateDRModel(dr_model);
  _router.freeDRBoxMap(dr_model);
  dr_model.set_dr_iter_param(saved_param);

  auto disconnected = getDisconnectedNets(dr_model);
  if (!disconnected.empty()) {
    log_completion(routeGeometry(result, DRRouteGeometryMode::kWireOnlyOnSameLayer), "unchecked", false);
    result = std::move(original);
    return false;
  }
  _router.updateNetResult(dr_model);
  _router.updateNetPatch(dr_model);
  ensureFullRouteViolations(dr_model);

  std::set<int32_t> restored_nets;
  constexpr int32_t max_restore_rounds = 8;
  for (int32_t round = 1; round <= max_restore_rounds && (!disconnected.empty() || result.get_route_violation_list().size() > before_drc); ++round) {
    std::set<int32_t> affected = disconnected;
    for (const Violation& violation : result.get_route_violation_list()) {
      if (!original_violations.contains(violation)) {
        for (int32_t net_idx : violation.get_violation_net_set()) {
          if (net_idx >= 0 && RTDM.getDatabase().get_region_route().isActiveNet(net_idx)) {
            affected.insert(net_idx);
          }
        }
      }
    }
    const size_t previous_count = restored_nets.size();
    for (int32_t net_idx : affected) {
      if (restored_nets.insert(net_idx).second) {
        restoreCleanupNet(result, original, net_idx);
        RTLOG.info(Loc::current(), "Pre-repair clean restore net ", net_idx, ": ", RTDM.getDatabase().get_net_list()[net_idx].get_net_name());
      }
    }
    if (restored_nets.size() == previous_count) {
      break;
    }
    const std::vector<int32_t> restored_this_round(affected.begin(), affected.end());
    disconnected = getDisconnectedNets(dr_model, &restored_this_round);
    ensureFullRouteViolations(dr_model);
    RTLOG.info(Loc::current(), "Pre-repair clean restore round ", round, ": restored_nets=", restored_nets.size(), ", disconnected=", disconnected.size());
  }

  const auto after = routeGeometry(result, DRRouteGeometryMode::kWireOnlyOnSameLayer);
  const auto after_drc = result.get_route_violation_list().size();
  const bool accept = disconnected.empty() && after_drc <= before_drc && (after_drc < before_drc || cleanGeometrySaving(before, after, clean).has_value());
  log_completion(after, after_drc, accept);
  if (!accept) {
    result = std::move(original);
  }
  return accept;
}

void DRRefinementImpl::repairFinalCleanViolations(DRModel& model, const std::vector<Violation>& new_violations, const DRIterParam& base_param)
{
  auto& database = RTDM.getDatabase();
  const auto& gcell_map = database.get_gcell_map();
  const auto physical = deduplicatePhysicalViolations(new_violations);
  const auto rects = getViolationGridRects(physical, database.get_gcell_axis());
  auto param = scaleRepairParam(base_param, /*fixed=*/1.5, /*routed=*/1.5, /*violation=*/2.0);
  const auto plan = buildRoutableRepairBoxes(rects, gcell_map.get_x_size(), gcell_map.get_y_size(), std::max(1, param.get_size() / 2),
                                             /*min_expand_size=*/1, kMaxRepairBoxSize);
  if (plan.boxes.empty()) {
    return;
  }

  Monitor monitor;
  auto& result = model.get_curr_result();
  const auto before_score = violationScore(result.get_route_violation_list());
  const bool scoped = isMegaDesign(model);
  RepairSnapshot snapshot(model);
  const auto saved_param = model.get_dr_iter_param();
  const int32_t saved_iter = model.get_iter();
  const auto restore = [&] {
    snapshot.restore();
    model.set_iter(saved_iter);
  };
  RTLOG.info(Loc::current(), "Final clean targeted repair: new_drc=", new_violations.size(), ", boxes=", plan.boxes.size());
  bool connected = false;
  auto after_score = before_score;
  try {
    _router.setDRIterParam(model, saved_iter + 1, param);
    std::vector<DRBox> prepared(plan.boxes.size());
    for (size_t i = 0; i < prepared.size(); ++i) {
      _router.initRepairDRBox(model, prepared[i], plan.boxes[i], model.get_iter(), static_cast<int32_t>(i));
    }
    const auto candidates = scoped ? _router.collectRepairWaveNets(model, prepared) : std::vector<int32_t>{};
    snapshot.save(candidates);
    _router.splitNetResultByGCell(model, scoped ? &candidates : nullptr);
    _router.splitRepairBoxResultBatch(model, prepared, scoped ? &candidates : nullptr);
    _router.buildRepairNetEnvironmentBatch(model, prepared);

    std::vector<DRBoxResult> repaired(prepared.size());
    const int max_threads = std::max(1, omp_get_max_threads());
    const auto route_box = [&](size_t i, int seed_threads) {
      auto& box = prepared[i];
      _router.buildRepairRouteViolation(model, box);
      _router.buildAccessPoint(box);
      repaired[i] = routeRepairWindowPrepared(model, box, /*has_next_range=*/false, seed_threads);
      _router.freeDRBox(box);
    };
    if (scoped) {
      std::vector<PlanarRect> bounds;
      const int32_t detection = RTDM.getDatabase().get_detection_distance();
      bounds.reserve(prepared.size());
      for (auto& box : prepared) {
        bounds.push_back(RTUTIL.getEnlargedRect(box.get_box_rect().get_real_rect(), detection));
      }
      for (const auto& wave : packDisjointRepairWaves(bounds)) {
        const int worker_count = std::min<int>(wave.size(), max_threads);
        const int seed_threads = std::clamp(max_threads / worker_count, 1, 4);
        MaxActiveLevelsGuard active_levels(max_threads);
        std::vector<std::exception_ptr> failures(wave.size());
#pragma omp parallel for schedule(dynamic, 1) num_threads(worker_count)
        for (size_t i = 0; i < wave.size(); ++i) {
          try {
            route_box(wave[i], seed_threads);
          } catch (...) {
            failures[i] = std::current_exception();
          }
        }
        for (const auto& failure : failures) {
          if (failure) {
            std::rethrow_exception(failure);
          }
        }
      }
    } else {
      for (size_t i = 0; i < prepared.size(); ++i) {
        route_box(i, std::clamp(max_threads, 1, 4));
      }
    }
    // Commit boxes in index order after all borrowed environment references are released.
    for (auto& box_result : repaired) {
      snapshot.save(box_result);
      _router.updateRepairDRModel(model, box_result);
    }
    const auto edited = snapshot.nets();
    connected = getDisconnectedNets(model, scoped ? &edited : nullptr).empty();
    if (connected) {
      _router.updateNetResult(model, scoped ? &edited : nullptr);
      _router.updateNetPatch(model, scoped ? &edited : nullptr);
    }
    if (scoped && connected) {
      _router.updateViolationForRegions(model, snapshot.dirtyRegions(prepared));
    } else if (!scoped) {
      ensureFullRouteViolations(model);
    }
    after_score = violationScore(result.get_route_violation_list());
  } catch (...) {
    restore();
    model.set_dr_iter_param(saved_param);
    throw;
  }
  const bool accept = connected && after_score < before_score;
  if (!accept) {
    restore();
  }
  model.set_dr_iter_param(saved_param);
  RTLOG.info(Loc::current(), "Final clean targeted repair: connected=", connected, ", drc=", before_score.second, "->", after_score.second,
             ", phys_drc=", before_score.first, "->", after_score.first, accept ? " (accepted)" : " (rolled back)", monitor.getStatsInfo());
}

bool DRRefinementImpl::runFinalClean(DRModel& dr_model, bool pre_cleaned, bool single_pass_clean_only)
{
  Monitor monitor;
  const char* label = single_pass_clean_only ? "Post-repair clean" : "Final clean";
  auto parameters = makeFinalCleanupParameters();
  auto& clean = parameters.clean;
  auto& repair_params = parameters.repair;
  auto& result = dr_model.get_curr_result();
  ensureFullRouteViolations(dr_model);
  const size_t active_net_num = getActiveDRNetNum(dr_model);
  const int32_t final_clean_limit = getScaledRepairViolationLimit(active_net_num, DetailedRouter::kFinalRepairViolationLimit);
  const bool clean_only_mode = single_pass_clean_only || static_cast<int32_t>(result.get_route_violation_list().size()) > final_clean_limit;
  const bool prev_clean_multi_ap_active = dr_model.get_clean_multi_ap_active();
  dr_model.set_clean_multi_ap_active(true);
  clean.set_final_clean(true);
  clean.set_allow_pin_short_jog(true);

  DRModelResult original;
  assignResultParallel(original, result);
  const auto before = routeGeometry(original, DRRouteGeometryMode::kWireOnlyOnSameLayer);
  const auto before_drc = original.get_route_violation_list().size();
  std::set<Violation, CmpViolation> original_violations(original.get_route_violation_list().begin(), original.get_route_violation_list().end());
  std::vector<DRIterParam> pass_params{clean.with_offset(0)};
  const bool scoped_clean_only = isMegaDesign(dr_model) && clean_only_mode;
  if (!single_pass_clean_only && !scoped_clean_only) {
    pass_params.push_back(clean.with_offset(clean.get_size() / 2));
  }
  RTLOG.info(Loc::current(), label, " start: drc=", before_drc, ", wire_dbu=", before.wire_dbu, ", vias=", before.via_steps, ", passes=", pass_params.size(),
             clean_only_mode ? ", mode=clean_only" : ", mode=full");

  std::set<int32_t> disconnected;
  bool needs_finalize_after_disconnect = false;
  DRRouteGeometry prev_geom = before;
  FinalCleanPassState pass_state;
  const bool adaptive = pass_params.size() == 2;
  if (adaptive) {
    for (auto& modified : pass_state.net_modified_since_pass) {
      modified.resize(dr_model.get_dr_net_list().size());
    }
  }
  for (size_t pass_idx = 0; pass_idx < pass_params.size(); ++pass_idx) {
    Monitor pass_monitor;
    auto param = pass_params[pass_idx];
    dr_model.set_initial_routing(false);
    _router.setDRIterParam(dr_model, dr_model.get_iter() + 1, param);
    _router.initDRBoxMap(dr_model);
    _router.buildBoxSchedule(dr_model);
    if (scoped_clean_only) {
      scopeMegaCleanPass(dr_model);
    }
    _router.splitNetResult(dr_model);
    pass_state.pass_idx = pass_idx;
    if (pass_idx > 0) {
      pass_state.connectivity_dirty.assign(dr_model.get_dr_net_list().size(), 0);
    }
    pass_state.connectivity_needs_full_check = false;
    routeCleanBoxes(dr_model, /*merge_violations=*/false, label, adaptive ? &pass_state : nullptr);
    _router.updateDRModel(dr_model);
    _router.freeDRBoxMap(dr_model);

    std::vector<int32_t> dirty_nets;
    const bool check_subset = pass_idx > 0 && !pass_state.connectivity_needs_full_check;
    if (check_subset) {
      for (size_t net = 0; net < pass_state.connectivity_dirty.size(); ++net) {
        if (pass_state.connectivity_dirty[net]) {
          dirty_nets.push_back(static_cast<int32_t>(net));
        }
      }
    }
    disconnected = getDisconnectedNets(dr_model, check_subset ? &dirty_nets : nullptr);
    if (!disconnected.empty()) {
      needs_finalize_after_disconnect = true;
      RTLOG.warn(Loc::current(), label, " pass size=", param.get_size(), ", offset=", param.get_offset(), " left ", disconnected.size(),
                 " disconnected nets; stopping passes");
      break;
    }
    _router.updateNetResult(dr_model);
    _router.updateNetPatch(dr_model);
    const auto pass_geom = routeGeometry(result, DRRouteGeometryMode::kWireOnlyOnSameLayer);
    RTLOG.info(Loc::current(), label, " pass size=", param.get_size(), ", offset=", param.get_offset(), ": wire_dbu=", pass_geom.wire_dbu,
               ", vias=", pass_geom.via_steps, pass_monitor.getStatsInfo());
    if ((pass_idx == 1 || pass_idx == 2) && shouldRunExtraFinalCleanPass(prev_geom, pass_geom, pre_cleaned)) {
      // Alternate offsets while keeping the cleanup settings and active access-point policy fixed.
      const int32_t next_offset = pass_idx == 1 ? 0 : clean.get_size() / 2;
      pass_params.push_back(clean.with_offset(next_offset));
      RTLOG.info(Loc::current(), "Final clean appending adaptive pass ", pass_idx + 2, " (size=", clean.get_size(), ", offset=", next_offset,
                 ", pre_cleaned=", pre_cleaned, ")");
    }
    if (adaptive && pass_idx + 1 < pass_params.size()) {
      if (pass_idx == 0) {
        std::ranges::fill(pass_state.net_modified_since_pass[1], uint8_t{0});
      }
      // Compare normalized results, including access-point changes on nets outside the edited windows.
      pass_state.markChanges(original, result);
    }
    prev_geom = pass_geom;
  }

  ensureFullRouteViolations(dr_model);
  if (disconnected.empty()) {
    const size_t repair_limit = getScaledFinalCleanRepairLimit(active_net_num);
    const auto& violations = result.get_route_violation_list();
    if (!clean_only_mode && shouldRunFinalCleanRepair(true, before_drc, violations.size(), repair_limit)) {
      RTLOG.info(Loc::current(), label, " repair: up to ", repair_params.size(), " local iterations");
      repairViolation(dr_model, repair_params);
      disconnected = getDisconnectedNets(dr_model);
      ensureFullRouteViolations(dr_model);
    } else if (violations.size() > before_drc) {
      std::vector<Violation> new_violations;
      for (const Violation& violation : violations) {
        if (!original_violations.contains(violation)) {
          new_violations.push_back(violation);
          if (new_violations.size() > repair_limit) {
            break;
          }
        }
      }
      if (!new_violations.empty() && new_violations.size() <= repair_limit) {
        repairFinalCleanViolations(dr_model, new_violations, repair_params.front());
        if (isMegaDesign(dr_model)) {
          ensureFullRouteViolations(dr_model);
        }
        disconnected = getDisconnectedNets(dr_model);
      }
    }
  }

  // Restore whole nets so rollback never splices segments across box boundaries.
  // Restored nets are never rerouted again; each round strictly enlarges this set.
  const auto& region_route = RTDM.getDatabase().get_region_route();
  const auto net_changed = [&](int32_t net_idx) {
    return !sameRawGeometry(entriesForNet(original.get_net_detailed_result_map(), net_idx), entriesForNet(result.get_net_detailed_result_map(), net_idx),
                            sameWire)
           || !sameRawGeometry(entriesForNet(original.get_net_detailed_patch_map(), net_idx), entriesForNet(result.get_net_detailed_patch_map(), net_idx),
                               samePatch);
  };
  std::set<int32_t> restored_nets;
  constexpr int32_t max_restore_rounds = 8;
  for (int32_t round = 1; round <= max_restore_rounds && (!disconnected.empty() || result.get_route_violation_list().size() > before_drc); ++round) {
    std::set<int32_t> affected = disconnected;
    for (const Violation& violation : result.get_route_violation_list()) {
      if (!original_violations.contains(violation)) {
        for (int32_t net_idx : violation.get_violation_net_set()) {
          if (net_idx >= 0 && region_route.isActiveNet(net_idx) && !affected.contains(net_idx) && !restored_nets.contains(net_idx) && net_changed(net_idx)) {
            affected.insert(net_idx);
          }
        }
      }
    }
    size_t previous_count = restored_nets.size();
    for (int32_t net_idx : affected) {
      if (restored_nets.insert(net_idx).second) {
        restoreCleanupNet(result, original, net_idx);
        RTLOG.info(Loc::current(), label, " restore net ", net_idx, ": ", RTDM.getDatabase().get_net_list()[net_idx].get_net_name());
      }
    }
    if (restored_nets.size() == previous_count) {
      break;
    }
    const std::vector<int32_t> restored_this_round(affected.begin(), affected.end());
    disconnected = getDisconnectedNets(dr_model, &restored_this_round);
    if (needs_finalize_after_disconnect && disconnected.empty()) {
      _router.updateNetResult(dr_model);
      _router.updateNetPatch(dr_model);
      needs_finalize_after_disconnect = false;
    }
    ensureFullRouteViolations(dr_model);
    RTLOG.info(Loc::current(), label, " restore round ", round, ": restored_nets=", restored_nets.size(), ", disconnected=", disconnected.size());
  }
  const bool connected = disconnected.empty();
  const auto after = routeGeometry(result, DRRouteGeometryMode::kWireOnlyOnSameLayer);
  const auto after_drc = result.get_route_violation_list().size();
  const auto saving = cleanGeometrySaving(before, after, clean);
  const bool accept = connected && (after_drc < before_drc || (after_drc == before_drc && saving.has_value()));
  RTLOG.info(Loc::current(), label, " candidate: connected=", connected, ", drc=", after_drc, ", wire_dbu=", after.wire_dbu, ", vias=", after.via_steps,
             accept ? " (accepted)" : " (rolled back)");
  if (!accept) {
    // Restore wires, via masters, patches and the full-design violation list together.
    result = std::move(original);
    dr_model.set_clean_multi_ap_active(prev_clean_multi_ap_active);
  }
  _router.updateSummary(dr_model);
  _router.printSummary(dr_model);
  _router.outputNetCSV(dr_model);
  _router.outputViolationCSV(dr_model);
  RTLOG.info(Loc::current(), label, " complete", monitor.getStatsInfo());
  return accept;
}

bool DRRefinementImpl::runResidualMicroWindowRepair(DRModel& dr_model)
{
  auto& result = dr_model.get_curr_result();
  ensureFullRouteViolations(dr_model);
  const size_t entry_drc = result.get_route_violation_list().size();
  if (entry_drc == 0) {
    return false;
  }
  const auto entry_score = violationScore(result.get_route_violation_list());
  auto& database = RTDM.getDatabase();
  const auto& gcell_map = database.get_gcell_map();
  if (gcell_map.empty()) {
    return false;
  }

  Monitor monitor;
  const bool scoped = isMegaDesign(dr_model);
  RepairSnapshot entry_snapshot(dr_model);
  struct RestoreState
  {
    DRModel& model;
    RepairSnapshot& snapshot;
    DRIterParam param;
    int32_t iter;
    bool accepted = false;

    ~RestoreState()
    {
      model.set_dr_iter_param(param);
      if (!accepted) {
        snapshot.restore();
        model.set_iter(iter);
      }
    }
  } restore{dr_model, entry_snapshot, dr_model.get_dr_iter_param(), dr_model.get_iter()};

  const DRIterParam base_param = makeFinalCleanupParameters().repair.front();
  DRIterParam micro_param(base_param.get_prefer_wire_unit(), base_param.get_non_prefer_wire_unit(), base_param.get_off_track_wire_unit(),
                          base_param.get_bend_unit(), 0.50 * base_param.get_via_unit(), base_param.get_size(), base_param.get_offset(),
                          base_param.get_schedule_interval(), 3.0 * base_param.get_fixed_rect_unit(), 4.0 * base_param.get_routed_rect_unit(),
                          3.0 * base_param.get_violation_unit(), base_param.get_max_routed_times(), base_param.get_max_candidate_patch_num(),
                          base_param.get_all_violation_update(), base_param.get_reroute_clean_box());
  micro_param.set_self_wire_unit(base_param.get_effective_self_wire_unit());
  micro_param.set_allow_pin_short_jog(true);
  _router.setDRIterParam(dr_model, dr_model.get_iter() + 1, micro_param);
  const int32_t pitch = RTDM.getOnlyPitch();
  const int32_t bottom_layer = RTDM.getConfig().bottom_routing_layer_idx;
  const int32_t top_layer = RTDM.getConfig().top_routing_layer_idx;
  const size_t routing_layer_count = database.get_routing_layer_list().size();
  const PlanarRect grid_bounds(0, 0, gcell_map.get_x_size() - 1, gcell_map.get_y_size() - 1);
  RTLOG.info(Loc::current(), "Residual micro-window repair start: drc=", entry_drc);

  const auto solveMicroWindow = [&](DRBox& prepared_box) -> std::optional<DRBoxResult> {
    const auto window_started = std::chrono::steady_clock::now();
    struct BoxCleanup
    {
      DetailedRouter& router;
      DRBox& box;

      ~BoxCleanup() { router.freeDRBox(box); }
    };
    const auto build = [&](DRBox& box, const DRBoxResult& base_result) {
      box.set_box_rect(prepared_box.get_box_rect());
      box.set_dr_box_id(prepared_box.get_dr_box_id());
      box.set_dr_iter_param(prepared_box.get_dr_iter_param());
      box.set_initial_routing(false);
      box.set_active_box_counter(nullptr);
      box.set_net_env_result_map(prepared_box.get_net_env_result_map());
      box.set_net_env_patch_map(prepared_box.get_net_env_patch_map());
      box.set_net_access_point_map(prepared_box.get_net_access_point_map());
      box.get_curr_result() = base_result;
      box.invalidateDRCCacheOwn();
      _router.initDRTaskList(dr_model, box);
    };

    constexpr size_t kTinyKnotLimit = 4;
    DRBoxResult best_result;
    size_t input_drc = 0;
    size_t input_physical_drc = 0;
    std::set<int32_t> blockers;
    {
      DRBox base;
      const BoxCleanup cleanup{_router, base};
      build(base, prepared_box.get_curr_result());
      if (!_router.needRouting(base)) {
        return std::nullopt;
      }
      _router.buildFixedRect(base);
      auto& input_violations = base.get_curr_result().get_route_violation_list();
      input_violations = _router.getIncrementalBoxRouteViolationList(base);
      input_drc = input_violations.size();
      if (input_drc == 0) {
        return std::nullopt;
      }
      input_physical_drc = countPhysicalViolations(input_violations);
      if (input_physical_drc <= kTinyKnotLimit) {
        const auto conflicts = collectViolationNets(input_violations);
        blockers = collectAdjacentBlockerNets(base, conflicts, std::clamp<size_t>(conflicts.size() + 2, 4, 8));
      }
      best_result = std::move(base.get_curr_result());
    }

    struct LiftState
    {
      uint64_t mask = 0;
      PlanarRect core_rect;
    };
    const auto refreshLift = [&](DRBox& box, const std::vector<Violation>& physical_violations) -> LiftState {
      std::vector<size_t> layer_counts(routing_layer_count, 0);
      PlanarRect violation_bounds = physical_violations.front().get_violation_shape().get_real_rect();
      const auto countViolation = [&](int64_t layer) {
        if (layer >= 0 && static_cast<size_t>(layer) < layer_counts.size()) {
          ++layer_counts[layer];
        }
      };
      for (const auto& violation : physical_violations) {
        const auto& shape = violation.get_violation_shape();
        const int64_t layer = shape.get_layer_idx();
        countViolation(layer);
        if (!violation.get_is_routing()) {
          countViolation(layer + 1);
        }
        ids::extendRegionBounds(violation_bounds, shape.get_real_rect());
      }
      const uint64_t mask = selectCongestedLayerLiftMask(layer_counts, bottom_layer, top_layer);
      if (mask == 0) {
        box.clear_evacuation_core();
        return {};
      }
      const PlanarRect core_rect = RTUTIL.getRegularRect(RTUTIL.getEnlargedRect(violation_bounds, 2 * pitch), box.get_box_rect().get_real_rect());
      box.set_evacuation_core(core_rect, 4.0 * micro_param.get_prefer_wire_unit() * pitch, mask);
      return {mask, core_rect};
    };

    const auto input_score = std::pair{input_physical_drc, input_drc};
    auto best_score = input_score;
    const auto keepBest = [&](DRBoxResult& candidate, std::pair<size_t, size_t> score) {
      if (score < best_score) {
        best_score = score;
        best_result = std::move(candidate);
      }
    };
    size_t single_wins = 0;
    size_t blocker_lifts = 0;
    size_t knot_wins = 0;
    size_t via_wins = 0;
    uint64_t lift_mask = 0;
    const auto logWindow = [&](size_t window_routes) {
      const auto& grid_rect = prepared_box.get_box_rect().get_grid_rect();
      const double elapsed_sec = std::chrono::duration<double>(std::chrono::steady_clock::now() - window_started).count();
#pragma omp critical(irt_parallel_dr_log)
      {
        RTLOG.info(Loc::current(), "Residual micro-window box=", grid_rect.get_ll_x(), ",", grid_rect.get_ll_y(), " size=", grid_rect.getXSpan() + 1, "x",
                   grid_rect.getYSpan() + 1, " drc=", input_drc, "->", best_score.second, " phys_drc=", input_physical_drc, "->", best_score.first,
                   " lift=", lift_mask, " single_wins=", single_wins, " blocker_lifts=", blocker_lifts, " knot_wins=", knot_wins, " via_wins=", via_wins,
                   " routes=", window_routes, " elapsed_sec=", elapsed_sec);
      }
    };

    if (input_physical_drc <= kTinyKnotLimit) {
      DRBox box;
      const BoxCleanup cleanup{_router, box};
      build(box, best_result);
      _router.buildFixedRect(box);
      box.set_repair_strict_obstacles(true);
      box.set_repair_joint_initial(true);
      box.set_repair_extra_joint_nets(std::move(blockers));
      lift_mask = refreshLift(box, deduplicatePhysicalViolations(best_result.get_route_violation_list())).mask;
      _router.updateBestResult(box);
      _router.buildDRBoxGraph(box);
      _router.exemptPinShape(dr_model, box);
      DRProgressGuard progress;
      progress.rank_by_physical_drc = true;
      progress.reroutes_per_unresolved_net = 4;
      progress.max_work_budget = 48;
      progress.stop_on_stagnant_budget = true;
      progress.min_stagnant_batches = 3;
      try {
        _router.routeDRBox(box, &progress);
      } catch (const DRRepairNoPath&) {
        // Fall back to the saved result if joint routing fails mid-batch.
      }
      _router.selectBestResult(box);
      auto& candidate = box.get_curr_result();
      keepBest(candidate, violationScore(candidate.get_route_violation_list()));
    }
    if (best_score.first == 0) {
      logWindow(0);
      return std::optional<DRBoxResult>{std::move(best_result)};
    }

    const auto solveMicroKnotLNS = [&] {
      const size_t max_window_routes = drMicroWindowRouteBudget(input_physical_drc);
      const size_t pre_lift_limit = (max_window_routes * 65) / 100;
      const size_t post_lift_limit = (max_window_routes * 85) / 100;
      size_t window_routes = 0;
      const auto budgetLeft = [&] { return window_routes < max_window_routes; };

      DRBox box;
      const BoxCleanup cleanup{_router, box};
      build(box, best_result);
      _router.buildFixedRect(box);
      _router.buildDRBoxGraph(box);
      _router.exemptPinShape(dr_model, box);
      box.set_repair_strict_obstacles(false);
      box.set_repair_joint_initial(false);

      std::map<int32_t, std::vector<DRTask*>> tasks_by_net;
      for (int32_t task_idx : box.get_task_order_list()) {
        auto& task = box.get_dr_task_list()[task_idx];
        tasks_by_net[task.get_net_idx()].push_back(&task);
      }
      auto& box_result = box.get_curr_result();
      auto cur_violations = box_result.get_route_violation_list();
      auto cur_physical = deduplicatePhysicalViolations(cur_violations);
      auto& own = box_result.get_net_own_result_map();
      auto& patches = box_result.get_net_own_patch_map();
      auto& components = box.get_net_component_result_map();
      // Rerouting can add owned geometry only for nets with tasks.
      std::set<int32_t> unroutable_own_nets;
      for (const auto& [net_idx, _] : own) {
        if (!tasks_by_net.contains(net_idx)) {
          unroutable_own_nets.insert(net_idx);
        }
      }

      struct SavedNetState
      {
        int32_t net_idx;
        std::optional<std::vector<Segment<LayerCoord>>> own;
        std::optional<std::vector<EXTLayerRect>> patch;
        std::optional<std::map<int32_t, std::vector<Segment<LayerCoord>>>> comp;
      };
      const auto snapshotNets = [&](std::span<const int32_t> nets) {
        std::vector<SavedNetState> saved;
        saved.reserve(nets.size());
        for (int32_t net_idx : nets) {
          SavedNetState state{net_idx, {}, {}, {}};
          if (auto it = own.find(net_idx); it != own.end()) {
            state.own = it->second;
          }
          if (auto it = patches.find(net_idx); it != patches.end()) {
            state.patch = it->second;
          }
          if (auto it = components.find(net_idx); it != components.end()) {
            state.comp = it->second;
          }
          saved.push_back(std::move(state));
        }
        return saved;
      };
      const auto restoreNets = [&](std::vector<SavedNetState>& saved) {
        std::vector<EXTLayerRect> no_patches;
        for (const auto& state : saved) {
          _router.resetDRNetResult(box, state.net_idx, tasks_by_net.at(state.net_idx));
          if (auto it = components.find(state.net_idx); it != components.end()) {
            for (auto& [_, segments] : it->second) {
              _router.updateGraph(box, ChangeType::kDel, state.net_idx, segments, no_patches);
            }
          }
        }
        for (auto& state : saved) {
          const int32_t net_idx = state.net_idx;
          if (state.comp) {
            components[net_idx] = std::move(*state.comp);
          } else {
            components.erase(net_idx);
          }
          if (state.own) {
            own[net_idx] = std::move(*state.own);
          }
          if (state.patch) {
            patches[net_idx] = std::move(*state.patch);
          }
          box.markDRCCacheNetDirty(net_idx);
          _router.updateGraph(box, ChangeType::kAdd, net_idx, own.at(net_idx), state.patch ? patches.at(net_idx) : no_patches);
          _router.updateNetShapeIndex(box, net_idx);
          // Reset may create empty result entries.
          if (!state.own) {
            own.erase(net_idx);
          }
          if (!state.patch) {
            patches.erase(net_idx);
          }
        }
      };

      const auto countViolationDegree = [&] {
        std::map<int32_t, size_t> degree;
        for (const auto& violation : cur_physical) {
          for (int32_t net_idx : violation.get_violation_net_set()) {
            if (tasks_by_net.contains(net_idx)) {
              ++degree[net_idx];
            }
          }
        }
        return degree;
      };
      const auto bumpHistory = [&](std::vector<Violation>& violations) {
        for (auto& violation : violations) {
          _router.addRouteViolationToGraph(box, violation, /*allow_multi_net=*/true);
        }
      };
      const auto acceptImprovement = [&](const std::vector<Violation>& local_violations, size_t old_touched) {
        if (countPhysicalViolations(local_violations) >= old_touched) {
          return false;
        }
        auto next = _router.getIncrementalBoxRouteViolationList(box);
        auto next_physical = deduplicatePhysicalViolations(next);
        if (std::pair{next_physical.size(), next.size()} >= std::pair{cur_physical.size(), cur_violations.size()}) {
          return false;
        }
        cur_violations = std::move(next);
        cur_physical = std::move(next_physical);
        return true;
      };

      const LiftState lift_state = refreshLift(box, cur_physical);
      lift_mask = lift_state.mask;
      for (int round = 0; round < 3; ++round) {
        bumpHistory(cur_violations);
      }

      constexpr size_t kMaxSingleAttemptsPerPass = 128;
      constexpr int kMaxPeelPasses = 4;
      std::map<int32_t, size_t> failed_touched;
      const auto runSingleNetPeelPass = [&](size_t max_attempts, size_t route_limit, std::vector<SavedNetState>* peel_saved) -> size_t {
        const auto degree = countViolationDegree();
        std::vector<std::pair<int32_t, size_t>> ranked_nets(degree.begin(), degree.end());
        std::ranges::sort(ranked_nets,
                          [](const auto& lhs, const auto& rhs) { return lhs.second != rhs.second ? lhs.second > rhs.second : lhs.first < rhs.first; });
        size_t attempts = 0;
        size_t pass_wins = 0;
        for (const auto& [net_idx, _] : ranked_nets) {
          if (attempts >= max_attempts || cur_violations.empty() || window_routes >= route_limit) {
            break;
          }
          const size_t old_touched
              = std::ranges::count_if(cur_physical, [net_idx](const Violation& violation) { return violation.get_violation_net_set().contains(net_idx); });
          const auto failed = failed_touched.find(net_idx);
          if (old_touched == 0 || (failed != failed_touched.end() && failed->second == old_touched)) {
            continue;
          }
          auto saved = snapshotNets(std::array{net_idx});
          ++attempts;
          ++window_routes;
          _router.routeDRNet(box, net_idx);
          const std::set<int32_t> subset{net_idx};
          const auto local_violations = getSubsetViolationsFast(box, subset);
          if (acceptImprovement(local_violations, old_touched)) {
            // Keep the first snapshot of each net so rollback can undo every peel in the blocker phase.
            if (peel_saved && std::ranges::none_of(*peel_saved, [net_idx](const auto& state) { return state.net_idx == net_idx; })) {
              peel_saved->push_back(std::move(saved.front()));
            }
            failed_touched.clear();
            ++single_wins;
            ++pass_wins;
          } else {
            restoreNets(saved);
            failed_touched[net_idx] = old_touched;
          }
        }
        return pass_wins;
      };
      const auto runConflictPeel = [&](size_t route_limit, std::vector<SavedNetState>* peel_saved = nullptr) {
        for (int pass = 0; pass < kMaxPeelPasses && !cur_violations.empty() && window_routes < route_limit; ++pass) {
          if (runSingleNetPeelPass(kMaxSingleAttemptsPerPass, route_limit, peel_saved) == 0) {
            break;
          }
        }
      };
      runConflictPeel(pre_lift_limit);

      const auto tryMoveCleanBlocker = [&](int32_t net_idx, const PlanarRect& core, uint64_t mask) -> std::optional<SavedNetState> {
        const auto wireInCore = [&] {
          const auto it = own.find(net_idx);
          return it == own.end() ? 0 : coreWireLength(it->second, core, mask);
        };
        const int64_t old_wire = wireInCore();
        if (old_wire <= 0) {
          return std::nullopt;
        }
        auto saved = snapshotNets(std::array{net_idx});
        ++window_routes;
        _router.routeDRNet(box, net_idx);
        if (wireInCore() >= old_wire || !getSubsetViolationsFast(box, {net_idx}).empty()) {
          restoreNets(saved);
          return std::nullopt;
        }
        return std::move(saved.front());
      };

      const auto pre_lift_score = std::pair{cur_physical.size(), cur_violations.size()};
      std::vector<Violation> pre_lift_violations;
      std::vector<Violation> pre_lift_physical;
      std::vector<SavedNetState> lifted_saved;
      if (lift_state.mask != 0 && !cur_violations.empty() && window_routes < post_lift_limit) {
        box_result.get_route_violation_list() = cur_violations;
        const auto conflicts = collectViolationNets(cur_physical);
        const auto adjacent_blockers = collectAdjacentBlockerNets(box, conflicts, 24);
        for (int32_t net_idx : adjacent_blockers) {
          if (window_routes >= post_lift_limit) {
            break;
          }
          if (!tasks_by_net.contains(net_idx) || conflicts.contains(net_idx)) {
            continue;
          }
          auto saved = tryMoveCleanBlocker(net_idx, lift_state.core_rect, lift_state.mask);
          if (!saved) {
            continue;
          }
          if (lifted_saved.empty()) {
            pre_lift_violations = cur_violations;
            pre_lift_physical = cur_physical;
          }
          lifted_saved.push_back(std::move(*saved));
          ++blocker_lifts;
        }
        if (blocker_lifts > 0) {
          const size_t pre_lift_single_wins = single_wins;
          cur_violations = _router.getIncrementalBoxRouteViolationList(box);
          cur_physical = deduplicatePhysicalViolations(cur_violations);
          failed_touched.clear();
          runConflictPeel(post_lift_limit, &lifted_saved);
          if (std::pair{cur_physical.size(), cur_violations.size()} >= pre_lift_score) {
            restoreNets(lifted_saved);
            lifted_saved.clear();
            cur_violations = std::move(pre_lift_violations);
            cur_physical = std::move(pre_lift_physical);
            blocker_lifts = 0;
            single_wins = pre_lift_single_wins;
          }
        }
      }

      if (!cur_violations.empty() && window_routes < post_lift_limit) {
        uint64_t remaining_layer_mask = 0;
        PlanarRect tight_viol_bounds;
        const uint64_t covered_layers = blocker_lifts > 0 ? lift_state.mask : 0;
        for (const auto& violation : cur_physical) {
          const auto& shape = violation.get_violation_shape();
          const int64_t layer = shape.get_layer_idx();
          const int32_t layer_span = violation.get_is_routing() ? 0 : (violation.get_violation_type() == ViolationType::kDifferentLayerCutSpacing ? 2 : 1);
          uint64_t affected_layers = 0;
          for (int64_t z = std::max<int64_t>({layer, bottom_layer, 0}); z <= std::min<int64_t>({layer + layer_span, top_layer, 63}); ++z) {
            affected_layers |= uint64_t{1} << z;
          }
          affected_layers &= ~covered_layers;
          if (affected_layers == 0) {
            continue;
          }
          if (remaining_layer_mask == 0) {
            tight_viol_bounds = shape.get_real_rect();
          } else {
            ids::extendRegionBounds(tight_viol_bounds, shape.get_real_rect());
          }
          remaining_layer_mask |= affected_layers;
        }
        if (remaining_layer_mask != 0) {
          const PlanarRect tight_core = RTUTIL.getRegularRect(RTUTIL.getEnlargedRect(tight_viol_bounds, pitch), box.get_box_rect().get_real_rect());
          const double evacuation_weight = 4.0 * micro_param.get_prefer_wire_unit() * pitch;
          box.set_evacuation_core(tight_core, evacuation_weight, remaining_layer_mask);
          const auto push_pre_score = std::pair{cur_physical.size(), cur_violations.size()};
          std::vector<Violation> push_pre_violations;
          std::vector<Violation> push_pre_physical;
          std::vector<SavedNetState> pushed_saved;
          box_result.get_route_violation_list() = cur_violations;
          const auto conflicts = collectViolationNets(cur_physical);
          const auto adjacent_blockers = collectAdjacentBlockerNets(box, conflicts, 12);
          for (int32_t net_idx : adjacent_blockers) {
            if (window_routes >= post_lift_limit) {
              break;
            }
            if (conflicts.contains(net_idx) || !tasks_by_net.contains(net_idx)
                || std::ranges::any_of(lifted_saved, [net_idx](const auto& state) { return state.net_idx == net_idx; })) {
              continue;
            }
            auto saved = tryMoveCleanBlocker(net_idx, tight_core, remaining_layer_mask);
            if (!saved) {
              continue;
            }
            if (pushed_saved.empty()) {
              push_pre_violations = cur_violations;
              push_pre_physical = cur_physical;
            }
            pushed_saved.push_back(std::move(*saved));
          }
          if (!pushed_saved.empty()) {
            const size_t pushed_blockers = pushed_saved.size();
            const size_t pre_push_single_wins = single_wins;
            cur_violations = _router.getIncrementalBoxRouteViolationList(box);
            cur_physical = deduplicatePhysicalViolations(cur_violations);
            failed_touched.clear();
            runConflictPeel(post_lift_limit, &pushed_saved);
            if (std::pair{cur_physical.size(), cur_violations.size()} >= push_pre_score) {
              restoreNets(pushed_saved);
              cur_violations = std::move(push_pre_violations);
              cur_physical = std::move(push_pre_physical);
              single_wins = pre_push_single_wins;
            } else {
              blocker_lifts += pushed_blockers;
            }
          }
          if (lift_state.mask != 0) {
            box.set_evacuation_core(lift_state.core_rect, evacuation_weight, lift_state.mask);
          } else {
            box.clear_evacuation_core();
          }
        }
      }

      if (!cur_violations.empty() && budgetLeft()) {
        // Route each knot as a unit so neighboring nets can trade tracks or layers.
        bumpHistory(cur_violations);
        constexpr size_t kMaxKnotAttempts = 14;
        struct ConflictGroup
        {
          std::vector<int32_t> base_nets;
          Violation representative;
          size_t score;
        };
        const auto knot_degree = countViolationDegree();
        std::vector<ConflictGroup> groups;
        std::set<std::vector<int32_t>> seen_groups;
        for (const auto& violation : cur_physical) {
          std::vector<int32_t> base_nets;
          size_t score = 0;
          for (int32_t net_idx : violation.get_violation_net_set()) {
            if (auto it = knot_degree.find(net_idx); it != knot_degree.end()) {
              base_nets.push_back(net_idx);
              score += it->second;
              if (base_nets.size() == 2) {
                break;
              }
            }
          }
          if (!base_nets.empty() && seen_groups.insert(base_nets).second) {
            groups.push_back({std::move(base_nets), violation, score});
          }
        }
        const size_t knot_count = std::min(kMaxKnotAttempts, groups.size());
        std::ranges::partial_sort(groups, groups.begin() + knot_count, [](const ConflictGroup& lhs, const ConflictGroup& rhs) {
          return lhs.score != rhs.score ? lhs.score > rhs.score : lhs.base_nets < rhs.base_nets;
        });
        groups.resize(knot_count);

        size_t knot_attempts = 0;
        DRPeelStagnationGuard knot_guard{4};
        const auto canTryKnot = [&] { return knot_attempts < kMaxKnotAttempts && !knot_guard.exhausted() && budgetLeft(); };
        const auto tryMicroKnot = [&](const std::vector<int32_t>& knot, int max_mini_iters) {
          if (!canTryKnot() || window_routes + knot.size() > max_window_routes) {
            return false;
          }
          ++knot_attempts;
          const std::set<int32_t> knot_set(knot.begin(), knot.end());
          const size_t old_touched = std::ranges::count_if(cur_physical, [&](const Violation& violation) {
            return std::ranges::any_of(violation.get_violation_net_set(), [&](int32_t net_idx) { return knot_set.contains(net_idx); });
          });
          auto saved = snapshotNets(knot);
          auto order = knot;
          for (int mini = 0; mini < max_mini_iters && window_routes + order.size() <= max_window_routes; ++mini) {
            for (int32_t net_idx : order) {
              _router.resetDRNetResult(box, net_idx, tasks_by_net.at(net_idx));
            }
            for (int32_t net_idx : order) {
              ++window_routes;
              _router.routeDRNet(box, net_idx);
            }
            auto local_violations = getSubsetViolationsFast(box, knot_set);
            if (acceptImprovement(local_violations, old_touched)) {
              ++knot_wins;
              knot_guard.recordWin();
              return true;
            }
            if (mini + 1 < max_mini_iters && window_routes + order.size() <= max_window_routes) {
              // Keep these graph penalties even if the knot is later rolled back.
              bumpHistory(local_violations);
              if (order.size() == 2) {
                std::ranges::reverse(order);
              } else {
                const auto still_bad = collectViolationNets(local_violations);
                const auto split = std::stable_partition(order.begin(), order.end(), [&](int32_t net_idx) { return still_bad.contains(net_idx); });
                if (split == order.begin() || split == order.end()) {
                  std::ranges::reverse(order);
                }
              }
            }
          }
          restoreNets(saved);
          knot_guard.recordReject();
          return false;
        };
        for (const auto& group : groups) {
          if (cur_violations.empty() || !canTryKnot()) {
            break;
          }
          const auto all_conflicts = collectViolationNets(cur_physical);
          if (!std::ranges::any_of(group.base_nets, [&](int32_t net_idx) { return all_conflicts.contains(net_idx); })) {
            continue;
          }
          if (group.base_nets.size() == 2) {
            if (tryMicroKnot(group.base_nets, /*max_mini_iters=*/2)) {
              continue;
            }
            if (!canTryKnot()) {
              break;
            }
          }
          auto exclude = unroutable_own_nets;
          exclude.insert(group.base_nets.begin(), group.base_nets.end());
          const auto tight_neighbors
              = collectSpatialKnotNeighbors(box, group.representative, exclude, all_conflicts, /*margin_pitches=*/2, /*max_neighbors=*/3);
          auto tight_knot = group.base_nets;
          tight_knot.insert(tight_knot.end(), tight_neighbors.begin(), tight_neighbors.end());
          if (tight_knot.size() >= 2 && !tight_neighbors.empty() && tryMicroKnot(tight_knot, /*max_mini_iters=*/2)) {
            continue;
          }
          if (!canTryKnot()) {
            break;
          }
          if (cur_physical.size() > 24) {
            continue;
          }
          const auto wide_neighbors = collectSpatialKnotNeighbors(box, group.representative, exclude, all_conflicts, /*margin_pitches=*/3, /*max_neighbors=*/5);
          auto wide_knot = group.base_nets;
          wide_knot.insert(wide_knot.end(), wide_neighbors.begin(), wide_neighbors.end());
          if (wide_knot.size() >= 5 && wide_knot.size() > tight_knot.size()) {
            tryMicroKnot(wide_knot, /*max_mini_iters=*/2);
          }
        }
      }

      if (!cur_violations.empty()) {
        via_wins += optimizeBoxViaMasters(dr_model, box, cur_violations, /*update_graph=*/true, /*max_passes=*/1,
                                          /*max_single_vias=*/32, /*max_pairs=*/16)
                        .wins();
        cur_physical = deduplicatePhysicalViolations(cur_violations);
      }
      const auto candidate_score = std::pair{cur_physical.size(), cur_violations.size()};
      box_result.get_route_violation_list() = std::move(cur_violations);
      keepBest(box_result, candidate_score);
      return window_routes;
    };
    const size_t window_routes = solveMicroKnotLNS();
    logWindow(window_routes);
    if (best_score < input_score) {
      return std::optional<DRBoxResult>{std::move(best_result)};
    }
    return std::nullopt;
  };

  const auto passes = planResidualMicroWindowPasses(entry_score.first);
  std::set<PlanarRect, CmpPlanarRectByXASC> exhausted_windows;
  const int32_t stage_iter = dr_model.get_iter();
  size_t prev_pass_start_phys = entry_score.first;
  for (size_t pass_idx = 0; pass_idx < passes.size(); ++pass_idx) {
    const auto physical_violations = deduplicatePhysicalViolations(result.get_route_violation_list());
    const size_t pass_start_phys = physical_violations.size();
    if (pass_start_phys == 0) {
      break;
    }
    const auto& spec = passes[pass_idx];
    if (spec.conditional) {
      const size_t baseline = pass_idx == 2 ? entry_score.first : prev_pass_start_phys;
      const size_t min_reduction = std::max<size_t>(4, baseline / (pass_idx == 2 ? 50 : 100));
      if (pass_start_phys >= baseline || baseline - pass_start_phys < min_reduction) {
        break;
      }
    }
    prev_pass_start_phys = pass_start_phys;
    const size_t max_windows = planResidualMicroWindowPasses(pass_start_phys)[pass_idx].max_windows;
    const auto violation_grid_rects = getViolationGridRects(physical_violations, database.get_gcell_axis());
    auto windows
        = buildResidualMicroWindows(violation_grid_rects, gcell_map.get_x_size(), gcell_map.get_y_size(), spec.expand_size, spec.max_box_size, max_windows);
    std::erase_if(windows, [&](const PlanarRect& window) { return exhausted_windows.contains(window); });
    if (windows.empty()) {
      continue;
    }
    std::vector<PlanarRect> wave_bounds;
    wave_bounds.reserve(windows.size());
    for (const auto& window : windows) {
      wave_bounds.push_back(RTUTIL.getRegularRect(RTUTIL.getEnlargedRect(window, 2), grid_bounds));
    }
    DRPeelStagnationGuard pass_guard{pass_idx == 0 ? size_t{3} : size_t{2}};
    const auto waves = packDisjointRepairWaves(wave_bounds);
    for (size_t wave_idx = 0; wave_idx < std::min(spec.max_waves, waves.size()); ++wave_idx) {
      if (result.get_route_violation_list().empty() || pass_guard.exhausted()) {
        break;
      }
      const auto& wave = waves[wave_idx];
      const auto wave_before_score = violationScore(result.get_route_violation_list());
      RepairSnapshot wave_snapshot(dr_model, &entry_snapshot);
      std::vector<DRBox> prepared(wave.size());
      for (size_t k = 0; k < wave.size(); ++k) {
        _router.initRepairDRBox(dr_model, prepared[k], windows[wave[k]], stage_iter, static_cast<int32_t>(wave[k]));
      }
      const auto candidates = scoped ? _router.collectRepairWaveNets(dr_model, prepared) : std::vector<int32_t>{};
      wave_snapshot.save(candidates);
      _router.splitNetResultByGCell(dr_model, scoped ? &candidates : nullptr);
      _router.splitRepairBoxResultBatch(dr_model, prepared, scoped ? &candidates : nullptr);
      _router.buildRepairNetEnvironmentBatch(dr_model, prepared);
      for (auto& box : prepared) {
        _router.buildRepairRouteViolation(dr_model, box);
        _router.buildAccessPoint(box);
      }

      std::vector<std::optional<DRBoxResult>> improved(wave.size());
      std::vector<std::exception_ptr> failures(wave.size());
      const int threads = std::min(static_cast<int>(wave.size()), std::max(1, omp_get_max_threads()));
#pragma omp parallel for schedule(dynamic, 1) num_threads(threads)
      for (size_t k = 0; k < wave.size(); ++k) {
        try {
          improved[k] = solveMicroWindow(prepared[k]);
        } catch (...) {
          failures[k] = std::current_exception();
        }
      }
      for (auto& box : prepared) {
        _router.freeDRBox(box);
      }
      for (const auto& failure : failures) {
        if (failure) {
          std::rethrow_exception(failure);
        }
      }
      const auto wave_wins = std::ranges::count_if(improved, [](const auto& candidate) { return candidate.has_value(); });
      if (wave_wins == 0) {
        for (size_t index : wave) {
          exhausted_windows.insert(windows[index]);
        }
        wave_snapshot.restore();
        pass_guard.recordReject();
        continue;
      }

      std::set<int32_t> edited_nets;
      for (size_t k = 0; k < wave.size(); ++k) {
        auto& original = prepared[k].get_curr_result();
        if (improved[k]) {
          for (const auto& [net_idx, segments] : original.get_net_own_result_map()) {
            edited_nets.insert(net_idx);
          }
          for (const auto& [net_idx, segments] : improved[k]->get_net_own_result_map()) {
            edited_nets.insert(net_idx);
          }
        }
        auto& committed = improved[k] ? *improved[k] : original;
        wave_snapshot.save(committed);
        _router.updateRepairDRModel(dr_model, committed);
      }

      // Check for disconnected edits before the global tree rebuild, which requires connected inputs.
      const auto& region = database.get_region_route();
      const auto disconnected = std::ranges::find_if(edited_nets, [&](int32_t net_idx) {
        return region.isActiveNet(net_idx) && isNetDisconnected(dr_model.get_dr_net_list()[net_idx], result, dr_model.get_clean_multi_ap_active());
      });
      if (disconnected != edited_nets.end()) {
        RTLOG.warn(Loc::current(), "Residual micro-window wave rolled back due to disconnected net ", *disconnected);
        wave_snapshot.restore();
        pass_guard.recordReject();
        continue;
      }
      const auto edited = wave_snapshot.nets();
      _router.updateNetResult(dr_model, scoped ? &edited : nullptr);
      _router.updateNetPatch(dr_model, scoped ? &edited : nullptr);
      if (scoped) {
        _router.updateViolationForRegions(dr_model, wave_snapshot.dirtyRegions(prepared));
      } else {
        _router.updateViolation(dr_model);
      }
      _router.patchFinalMinArea(dr_model, nullptr, [&](int32_t net) { wave_snapshot.save(net); });
      const auto wave_after_score = violationScore(result.get_route_violation_list());
      if (wave_after_score >= wave_before_score) {
        wave_snapshot.restore();
        pass_guard.recordReject();
      } else {
        for (size_t k = 0; k < wave.size(); ++k) {
          if (!improved[k]) {
            exhausted_windows.insert(windows[wave[k]]);
          }
        }
        for (size_t k = 0; k < wave.size(); ++k) {
          if (improved[k]) {
            const auto& changed_bounds = wave_bounds[wave[k]];
            std::erase_if(exhausted_windows, [&](const PlanarRect& window) { return RTUTIL.isClosedOverlap(window, changed_bounds); });
          }
        }
        if (isMeaningfulMicroWaveProgress(pass_idx, wave_before_score.first, wave_after_score.first)) {
          pass_guard.recordWin();
        } else {
          pass_guard.recordReject();
        }
        RTLOG.info(Loc::current(), "Residual micro-window pass=", pass_idx + 1, " wave_wins=", wave_wins, " drc=", wave_before_score.second, "->",
                   wave_after_score.second, " phys_drc=", wave_before_score.first, "->", wave_after_score.first);
      }
    }
  }

  if (scoped) {
    ensureFullRouteViolations(dr_model);
  }
  const auto final_score = violationScore(result.get_route_violation_list());
  if (final_score < entry_score) {
    const auto disconnected = getDisconnectedNets(dr_model);
    if (!disconnected.empty()) {
      RTLOG.warn(Loc::current(), "Residual micro-window repair rolled back due to ", disconnected.size(), " disconnected nets", monitor.getStatsInfo());
      return false;
    }
    _router.updateSummary(dr_model);
    _router.printSummary(dr_model);
    _router.outputNetCSV(dr_model);
    _router.outputViolationCSV(dr_model);
    RTLOG.info(Loc::current(), "Residual micro-window repair accepted: drc=", entry_drc, "->", final_score.second, " phys_drc=", entry_score.first, "->",
               final_score.first, monitor.getStatsInfo());
    restore.accepted = true;
    return true;
  }
  RTLOG.info(Loc::current(), "Residual micro-window repair complete: drc=", entry_drc, " (unchanged)", monitor.getStatsInfo());
  return false;
}

// Interrupt stalled passes for scoped repair and preserve a connected result through final cleanup.
bool DRRefinementImpl::routeOptimizedDRModel(DRModel& dr_model, std::vector<DRIterParam>& normal_params, std::vector<DRIterParam>& repair_params)
{
  DRMiddleController middle_controller;
  DRDynamicRepairState dynamic_repair;
  const auto clean = std::ranges::find_if(normal_params, &DRIterParam::get_reroute_clean_box);
  if (clean == normal_params.end()) {
    throw std::logic_error("Missing detailed-routing clean window parameters");
  }
  DRIterParam middle_clean_param = *clean;
  DRIterParam dynamic_repair_param = scaleRepairParam(repair_params.front(), 1.5, 2.0, 2.0, 0.65);
  const size_t active_net_num = getActiveDRNetNum(dr_model);
  const int32_t early_handoff_repair_limit = getScaledRepairViolationLimit(active_net_num, 1500);
  DRLateStageTracker late_stage_tracker;
  const bool replay_on = ecc::replay::enabled();
  int32_t last_sampled_iter = 0;
  for (int32_t i = 0, iter = 1; i < static_cast<int32_t>(normal_params.size()); i++, iter++) {
    if (normal_params[i].get_reroute_clean_box()) {
      RTLOG.info(Loc::current(), "Middle clean schedule bypassed: skip scheduled iteration ", iter);
      continue;
    }
    Monitor monitor;
    int32_t iter_num = static_cast<int32_t>(normal_params.size());
    RTLOG.info(Loc::current(), "***** Begin iteration ", iter, "/", iter_num, "(", RTUTIL.getPercentage(iter, iter_num), ") *****");

    if (iter >= 5 && !dr_model.get_clean_multi_ap_active()) {
      dr_model.set_clean_multi_ap_active(true);
      RTLOG.info(Loc::current(), "Activated full on-track multi-AP candidates at DR iter=", iter);
    }
    auto outcome = runMiddleAwareIteration(dr_model, iter, normal_params[i], middle_clean_param, middle_controller);
    if (replay_on && (iter == 1 || iter == 2 || iter == 4 || iter == 8)) {
      _router.captureReplay(dr_model, "detailed_route_iteration");
      last_sampled_iter = dr_model.get_iter();
    }

    RTLOG.info(Loc::current(), "***** End Iteration ", iter, "/", iter_num, "(", RTUTIL.getPercentage(iter, iter_num), ")", monitor.getStatsInfo(), "*****");

    int32_t curr_violation_num = _router.getRouteViolationNum(dr_model);
    const DRModelResult& best_result = dr_model.get_best_result();
    if (!dr_model.get_initial_routing() && best_result.get_valid()) {
      const int32_t best_violation_num = static_cast<int32_t>(best_result.get_route_violation_list().size());
      if (curr_violation_num > best_violation_num) {
        RTLOG.info(Loc::current(), "Rolling back regressed DR iteration ", iter, ": drc=", curr_violation_num, " -> best=", best_violation_num);
        _router.selectBestResult(dr_model, /*retain_best=*/true);
      }
    }

    dr_model.set_initial_routing(false);
    runDynamicRepair(dr_model, iter, dynamic_repair_param, outcome, dynamic_repair);
    const int32_t violation_num = _router.getRouteViolationNum(dr_model);
    if (late_stage_tracker.observe(iter, normal_params[i].get_size(), violation_num, early_handoff_repair_limit)) {
      const bool endgame_repair = violation_num <= early_handoff_repair_limit;
      RTLOG.info(Loc::current(), "Early-exiting stagnant fixed-grid DR at iter=", iter, " drc=", violation_num,
                 " anchor=", endgame_repair ? late_stage_tracker.anchor_drc : late_stage_tracker.severe_anchor_drc,
                 endgame_repair ? " -> endgame repair" : " -> plateau cleanup");
      break;
    }
    if (_router.stopIteration(dr_model)) {
      break;
    }
  }
  if (replay_on && last_sampled_iter != dr_model.get_iter()) {
    _router.captureReplay(dr_model, "detailed_route_iteration");
  }
  _router.selectBestResult(dr_model);
  if (!dr_model.get_clean_multi_ap_active() && _router.getRouteViolationNum(dr_model) > 0) {
    dr_model.set_clean_multi_ap_active(true);
  }
  const bool pre_cleaned = runPreRepairClean(dr_model);
  repairViolation(dr_model, repair_params);
  _router.patchFinalMinArea(dr_model);
  const bool clean_verified_connectivity = runFinalClean(dr_model, pre_cleaned);
  const bool residual_verified_connectivity = runResidualMicroWindowRepair(dr_model);
  if (residual_verified_connectivity) {
    runFinalClean(dr_model, /*pre_cleaned=*/true, /*single_pass_clean_only=*/true);
  }
  bool connected = clean_verified_connectivity || residual_verified_connectivity;
  if (!connected) {
    const auto disconnected = getDisconnectedNets(dr_model);
    connected = disconnected.empty();
    if (!connected) {
      RTLOG.warn(Loc::current(), "Final route connectivity check failed for ", disconnected.size(), " nets");
    }
  }
  if (connected) {
    RTLOG.info(Loc::current(), "Final route connectivity check: all active nets connected");
  }
  _router.reportDetourStat(dr_model, "DR final");
  if (replay_on) {
    _router.captureReplay(dr_model, "detailed_route_final");
  }
  dr_model.get_drc_cache().clear();
  _router.uploadDRModel(dr_model);
  return connected;
}

bool DetailedRouter::routeOptimizedDRModel(DRModel& dr_model, std::vector<DRIterParam>& normal_params, std::vector<DRIterParam>& repair_params)
{
  return DRRefinementImpl(*this).routeOptimizedDRModel(dr_model, normal_params, repair_params);
}

void DRRefinementImpl::repairViolation(DRModel& dr_model, std::vector<DRIterParam>& repair_iter_param_list)
{
  constexpr size_t kMaxFinalRepairBoxes = 16;
  const bool scoped = isMegaDesign(dr_model);
  constexpr size_t kMaxTiledRepairWaves = 6;
  constexpr int32_t kFocusedExpandSize = 4;
  const int32_t final_repair_limit = getScaledRepairViolationLimit(getActiveDRNetNum(dr_model), 3000);
  const int32_t repair_iter_num = static_cast<int32_t>(repair_iter_param_list.size());
  bool any_iter_improved = false;
  bool last_iter_improved = false;
  int32_t last_expand_size = 0;

  const auto run_iteration = [&](DRIterParam& repair_iter_param, int32_t repair_iter, bool has_next_range) {
    last_iter_improved = false;
    Monitor monitor;
    const auto label = repair_iter <= repair_iter_num ? RTUTIL.getString("iteration ", repair_iter, "/", repair_iter_num)
                                                      : RTUTIL.getString("focused follow-up (expand=", kFocusedExpandSize, ")");
    RTLOG.info(Loc::current(), "***** Begin violation repair ", label, " *****");
    auto& model_result = dr_model.get_curr_result();
    _router.setDRIterParam(dr_model, dr_model.get_iter() + 1, repair_iter_param);

    const auto& violations = model_result.get_route_violation_list();
    const auto physical_violations = deduplicatePhysicalViolations(violations);
    const auto before_score = std::pair{physical_violations.size(), violations.size()};
    const auto& gcell_map = RTDM.getDatabase().get_gcell_map();
    if (gcell_map.empty()) {
      RTLOG.warn(Loc::current(), "Skipping violation repair iteration ", repair_iter, " because the GCell map is empty");
      return;
    }
    auto& gcell_axis = RTDM.getDatabase().get_gcell_axis();
    const auto violation_grid_rects = getViolationGridRects(physical_violations, gcell_axis);
    const int32_t expand_size = std::max(1, repair_iter_param.get_size() / 2);
    const int32_t min_expand = has_next_range ? 1 : 2;
    const size_t max_box_violations = has_next_range ? 16 : std::numeric_limits<size_t>::max();
    const bool use_direct_tiling = violations.size() > static_cast<size_t>(final_repair_limit) || physical_violations.size() > 1000;
    DRRoutableRepairBoxes box_plan;
    if (!use_direct_tiling) {
      box_plan = buildRoutableRepairBoxes(violation_grid_rects, gcell_map.get_x_size(), gcell_map.get_y_size(), expand_size, min_expand, kMaxRepairBoxSize,
                                          max_box_violations);
    }
    for (const PlanarRect& skipped_rect : box_plan.skipped_boxes) {
      const int32_t x_size = skipped_rect.getXSpan() + 1;
      const int32_t y_size = skipped_rect.getYSpan() + 1;
      RTLOG.warn(Loc::current(), "Tiling oversized violation repair box in iteration ", repair_iter, ": grid_rect=", skipped_rect.get_ll_x(), ",",
                 skipped_rect.get_ll_y(), "-", skipped_rect.get_ur_x(), ",", skipped_rect.get_ur_y(), ", size=", x_size, "x", y_size,
                 " GCells exceeds the limit ", kMaxRepairBoxSize);
    }
    last_expand_size = box_plan.max_expand_used;
    if (!use_direct_tiling && box_plan.boxes.empty() && box_plan.skipped_boxes.empty()) {
      return;
    }

    const auto routeWave
        = [&](const std::vector<PlanarRect>& windows, const std::vector<size_t>& wave, bool tiled, RepairSnapshot& snapshot) -> std::optional<int32_t> {
      const size_t box_count = wave.size();
      std::vector<DRBox> prepared(box_count);
      std::set<int32_t> edited_nets;
      for (size_t k = 0; k < box_count; ++k) {
        _router.initRepairDRBox(dr_model, prepared[k], windows[wave[k]], repair_iter, static_cast<int32_t>(wave[k]));
      }
      const auto candidates = scoped ? _router.collectRepairWaveNets(dr_model, prepared) : std::vector<int32_t>{};
      snapshot.save(candidates);
      _router.splitNetResultByGCell(dr_model, scoped ? &candidates : nullptr);
      _router.splitRepairBoxResultBatch(dr_model, prepared, scoped ? &candidates : nullptr);
      if (tiled) {
        for (auto& box : prepared) {
          for (const auto& [net_idx, _] : box.get_curr_result().get_net_own_result_map()) {
            edited_nets.insert(net_idx);
          }
        }
      }
      _router.buildRepairNetEnvironmentBatch(dr_model, prepared);

      for (auto& box : prepared) {
        _router.buildRepairRouteViolation(dr_model, box);
        _router.buildAccessPoint(box);
      }

      const int max_threads = std::max(1, omp_get_max_threads());
      std::vector<DRBoxResult> results(box_count);
      if (box_count == 1) {
        results.front() = routeRepairWindowPrepared(dr_model, prepared.front(), has_next_range, std::min(4, max_threads));
      } else {
        std::vector<std::exception_ptr> failures(box_count);
        std::atomic<int32_t> active_boxes{0};
        struct ActiveRepairBox
        {
          std::atomic<int32_t>& count;
          explicit ActiveRepairBox(std::atomic<int32_t>& active) : count(active) { count.fetch_add(1, std::memory_order_relaxed); }
          ~ActiveRepairBox() { count.fetch_sub(1, std::memory_order_relaxed); }
        };
        {
          const int per_box_seed_threads = std::clamp(max_threads / static_cast<int>(box_count), 1, 4);
          MaxActiveLevelsGuard active_levels(max_threads);
#pragma omp parallel for schedule(dynamic, 1) num_threads(std::min(box_count, static_cast<size_t>(max_threads)))
          for (size_t k = 0; k < box_count; ++k) {
            ActiveRepairBox active(active_boxes);
            try {
              results[k] = routeRepairWindowPrepared(dr_model, prepared[k], has_next_range, per_box_seed_threads, &active_boxes);
            } catch (...) {
              failures[k] = std::current_exception();
            }
          }
        }
        for (const auto& failure : failures) {
          if (failure) {
            std::rethrow_exception(failure);
          }
        }
      }

      for (size_t k = 0; k < box_count; ++k) {
        if (tiled || scoped) {
          for (const auto& [net_idx, _] : results[k].get_net_own_result_map()) {
            edited_nets.insert(net_idx);
          }
        }
        snapshot.save(results[k]);
        _router.updateRepairDRModel(dr_model, results[k]);
      }
      const auto edited = snapshot.nets();
      if (scoped) {
        edited_nets.insert(edited.begin(), edited.end());
      }
      const auto& region = RTDM.getDatabase().get_region_route();
      for (int32_t net_idx : edited_nets) {
        if (region.isActiveNet(net_idx) && isNetDisconnected(dr_model.get_dr_net_list()[net_idx], model_result, dr_model.get_clean_multi_ap_active())) {
          return net_idx;
        }
      }

      _router.updateNetResult(dr_model, scoped ? &edited : nullptr);
      _router.updateNetPatch(dr_model, scoped ? &edited : nullptr);
      if (scoped) {
        _router.updateViolationForRegions(dr_model, snapshot.dirtyRegions(prepared));
      } else {
        _router.updateViolation(dr_model);
      }
      _router.patchFinalMinArea(dr_model, nullptr, [&](int32_t net) { snapshot.save(net); });
      return std::nullopt;
    };

    if (!box_plan.boxes.empty()) {
      const auto ranked_boxes = rankRepairBoxes(box_plan.boxes, violation_grid_rects, /*min_violations=*/0, kMaxFinalRepairBoxes);
      std::vector<PlanarRect> windows;
      windows.reserve(ranked_boxes.size());
      for (const auto& ranked_box : ranked_boxes) {
        windows.push_back(ranked_box.rect);
      }
      RTLOG.info(Loc::current(), "Routing ", windows.size(), "/", box_plan.boxes.size(), " violation-centered boxes with ", box_plan.min_expand_used, "..",
                 box_plan.max_expand_used, " GCells expansion");
      std::vector<size_t> wave(windows.size());
      std::iota(wave.begin(), wave.end(), size_t{0});
      RepairSnapshot snapshot(dr_model);
      bool connected = true;
      try {
        if (const auto disconnected = routeWave(windows, wave, /*tiled=*/false, snapshot)) {
          connected = false;
          RTLOG.info(Loc::current(), "Violation-centered wave rolled back due to disconnected net ", *disconnected);
        }
      } catch (...) {
        snapshot.restore();
        throw;
      }
      const auto after_score = violationScore(model_result.get_route_violation_list());
      if (!connected || after_score >= before_score) {
        snapshot.restore();
        RTLOG.info(Loc::current(), "Restored the input result after violation repair: drc=", before_score.second, "->", after_score.second,
                   " phys_drc=", before_score.first, "->", after_score.first);
      } else {
        last_iter_improved = true;
        RTLOG.info(Loc::current(), "Accepted violation repair: drc=", before_score.second, "->", after_score.second, " phys_drc=", before_score.first, "->",
                   after_score.first);
      }
    }

    if ((use_direct_tiling || !box_plan.skipped_boxes.empty()) && !model_result.get_route_violation_list().empty()) {
      std::vector<PlanarRect> skipped_rects;
      if (!use_direct_tiling) {
        const auto current_physical = deduplicatePhysicalViolations(model_result.get_route_violation_list());
        const auto current_rects = getViolationGridRects(current_physical, gcell_axis);
        skipped_rects = getOverlappingViolationRects(current_rects, box_plan.skipped_boxes);
      }
      const auto& tile_rects = use_direct_tiling ? violation_grid_rects : skipped_rects;
      const int32_t tile_expand = has_next_range ? 4 : 6;
      const int32_t tile_max_box = has_next_range ? 18 : 24;
      const size_t max_tiled_boxes = std::clamp<size_t>(tile_rects.size() / 20, kMaxFinalRepairBoxes, 48);
      const auto tiles = buildResidualMicroWindows(tile_rects, gcell_map.get_x_size(), gcell_map.get_y_size(), tile_expand, tile_max_box, max_tiled_boxes);
      const PlanarRect grid_bounds(0, 0, gcell_map.get_x_size() - 1, gcell_map.get_y_size() - 1);
      std::vector<PlanarRect> wave_bounds;
      wave_bounds.reserve(tiles.size());
      for (const auto& tile : tiles) {
        wave_bounds.push_back(RTUTIL.getRegularRect(RTUTIL.getEnlargedRect(tile, 2), grid_bounds));
      }
      const auto waves = packDisjointRepairWaves(wave_bounds);
      DRPeelStagnationGuard tiled_guard{2};
      for (size_t wave_idx = 0; wave_idx < std::min(kMaxTiledRepairWaves, waves.size()) && !model_result.get_route_violation_list().empty(); ++wave_idx) {
        if (tiled_guard.exhausted()) {
          break;
        }
        const auto& wave = waves[wave_idx];
        const auto wave_before_score = violationScore(model_result.get_route_violation_list());
        RepairSnapshot wave_snapshot(dr_model);
        try {
          const auto disconnected = routeWave(tiles, wave, /*tiled=*/true, wave_snapshot);
          if (disconnected) {
            wave_snapshot.restore();
            tiled_guard.recordReject();
            RTLOG.info(Loc::current(), "Tiled violation repair wave ", wave_idx + 1, " rolled back due to disconnected net ", *disconnected);
            continue;
          }
        } catch (...) {
          wave_snapshot.restore();
          tiled_guard.recordReject();
          throw;
        }
        const auto wave_after_score = violationScore(model_result.get_route_violation_list());
        const bool accepted = wave_after_score < wave_before_score;
        if (accepted) {
          last_iter_improved = true;
          last_expand_size = std::max(last_expand_size, tile_expand);
          if (wave_before_score.first < 200 || wave_before_score.first - wave_after_score.first >= std::max<size_t>(2, wave_before_score.first / 400)) {
            tiled_guard.recordWin();
          } else {
            tiled_guard.recordReject();
          }
        } else {
          wave_snapshot.restore();
          tiled_guard.recordReject();
        }
        RTLOG.info(Loc::current(), "Tiled violation repair wave ", wave_idx + 1, " boxes=", wave.size(), " accepted=", accepted,
                   " drc=", wave_before_score.second, "->", wave_after_score.second, " phys_drc=", wave_before_score.first, "->", wave_after_score.first);
      }
    }
    any_iter_improved |= last_iter_improved;

    _router.updateSummary(dr_model);
    _router.printSummary(dr_model);
    _router.outputNetCSV(dr_model);
    _router.outputViolationCSV(dr_model);
    RTLOG.info(Loc::current(), "***** End violation repair ", label, monitor.getStatsInfo(), " *****");
  };

  for (int32_t i = 0; i < repair_iter_num; ++i) {
    if (i == 0 || (scoped && _router.getRouteViolationNum(dr_model) == 0)) {
      ensureFullRouteViolations(dr_model);
    }
    int32_t origin_violation_num = _router.getRouteViolationNum(dr_model);
    if (origin_violation_num == 0) {
      break;
    }
    if (i == 0 || (i == 1 && last_iter_improved)) {
      evacuateHotspotClusters(dr_model, repair_iter_param_list[i], i + 1);
      if (scoped && _router.getRouteViolationNum(dr_model) == 0) {
        ensureFullRouteViolations(dr_model);
      }
      origin_violation_num = _router.getRouteViolationNum(dr_model);
      if (origin_violation_num == 0) {
        break;
      }
    }
    auto wave_param
        = i == 0 ? scaleRepairParam(repair_iter_param_list[i], 1.5, 2.0, 2.0, 0.65) : scaleRepairParam(repair_iter_param_list[i], 2.0, 3.0, 3.0, 0.55);
    run_iteration(wave_param, i + 1, i + 1 < repair_iter_num);
  }

  if (scoped && _router.getRouteViolationNum(dr_model) == 0) {
    ensureFullRouteViolations(dr_model);
  }
  const size_t residual_physical_drc = countPhysicalViolations(dr_model.get_curr_result().get_route_violation_list());
  if (!shouldRunFocusedRepairFollowUp(any_iter_improved, last_expand_size, kFocusedExpandSize, residual_physical_drc)) {
    return;
  }

  const DRIterParam& last_param = repair_iter_param_list.back();
  DRIterParam focused_param(last_param.get_prefer_wire_unit(), last_param.get_non_prefer_wire_unit(), last_param.get_off_track_wire_unit(),
                            last_param.get_bend_unit(), last_param.get_via_unit(), 2 * kFocusedExpandSize, last_param.get_offset(),
                            last_param.get_schedule_interval(), last_param.get_fixed_rect_unit(), last_param.get_routed_rect_unit(),
                            last_param.get_violation_unit(), last_param.get_max_routed_times(), last_param.get_max_candidate_patch_num(),
                            last_param.get_all_violation_update(), last_param.get_reroute_clean_box());
  focused_param.set_final_clean(last_param.is_final_clean());
  focused_param.set_self_wire_unit(last_param.get_effective_self_wire_unit());
  focused_param.set_allow_pin_short_jog(last_param.get_allow_pin_short_jog());
  focused_param = scaleRepairParam(focused_param, 1.5, 2.5, 2.5, 0.55);
  run_iteration(focused_param, repair_iter_num + 1, /*has_next_range=*/false);
}

}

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
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <mutex>
#include <numeric>
#include <ranges>
#include <span>
#include <sstream>
#include <string_view>
#include <unordered_map>
#include <unordered_set>

#include "AccessPoint.hpp"
#include "CutSpacingGeometry.hpp"
#include "DRCEngine.hpp"
#include "DRConnectivity.hpp"
#include "DataManager.hpp"
#include "DetailedRouter.hpp"
#include "EXTLayerRect.hpp"
#include "GridMap.hpp"
#include "LayerRect.hpp"
#include "Logger.hpp"
#include "Monitor.hpp"
#include "RTInterface.hpp"
#include "ReplayCapture.h"
#include "Utility.hpp"
#include "ViaMaster.hpp"

namespace irt {

std::string formatPhysicalViolationBreakdown(const std::vector<Violation>& violations, Database& database)
{
  if (violations.empty()) {
    return "raw=0, physical=0";
  }
  using RuleLayer = std::tuple<bool, int32_t, ViolationType>;
  std::array<std::map<RuleLayer, size_t>, 2> groups;
  const auto physical = deduplicatePhysicalViolations(violations);
  for (const auto& violation : physical) {
    const auto group = violation.get_violation_net_set().size() >= 2 ? 1 : 0;
    ++groups[group][{violation.get_is_routing(), violation.get_violation_shape().get_layer_idx(), violation.get_violation_type()}];
  }

  const auto layer_name = [](auto& layers, int32_t index, std::string_view kind) {
    if (index >= 0 && static_cast<size_t>(index) < layers.size()) {
      return layers[index].get_layer_name();
    }
    return std::string(kind) + "[" + std::to_string(index) + "]";
  };
  const auto cut_layer_name = [&](int32_t below_routing_layer_idx) {
    auto& layer_via_master_list = database.get_layer_via_master_list();
    int32_t cut_idx = below_routing_layer_idx;
    if (below_routing_layer_idx >= 0 && static_cast<size_t>(below_routing_layer_idx) < layer_via_master_list.size()
        && !layer_via_master_list[below_routing_layer_idx].empty()) {
      cut_idx = layer_via_master_list[below_routing_layer_idx].front().get_cut_layer_idx();
    }
    return layer_name(database.get_cut_layer_list(), cut_idx, "cut");
  };
  std::ostringstream summary;
  summary << "raw=" << violations.size() << ", physical=" << physical.size();
  for (size_t i = 0; i < groups.size(); ++i) {
    summary << (i == 0 ? ", within_net=[" : ", among_net=[");
    std::vector<std::tuple<size_t, std::string, std::string>> counts;
    counts.reserve(groups[i].size());
    for (const auto& [key, count] : groups[i]) {
      const auto [routing, layer, type] = key;
      auto name = routing ? layer_name(database.get_routing_layer_list(), layer, "routing") : cut_layer_name(layer);
      counts.emplace_back(count, std::move(name), GetViolationTypeName{}(type));
    }
    std::ranges::sort(counts, [](const auto& lhs, const auto& rhs) {
      const auto& [a_count, a_layer, a_type] = lhs;
      const auto& [b_count, b_layer, b_type] = rhs;
      return a_count != b_count ? a_count > b_count : std::tie(a_layer, a_type) < std::tie(b_layer, b_type);
    });
    const char* separator = "";
    for (const auto& [count, layer, type] : counts) {
      summary << separator << layer << ' ' << type << '=' << count;
      separator = ", ";
    }
    summary << ']';
  }
  return std::move(summary).str();
}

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

constexpr int32_t getScaledRepairViolationLimit(size_t active_net_num, int32_t floor_limit)
{
  return std::max<int32_t>(floor_limit, static_cast<int32_t>(active_net_num / 20));
}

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

void visitOwnedGeometry(const DRBoxResult& result, const auto& skip_net, const auto& visit)
{
  for (const auto& [net_idx, segments] : result.get_net_own_result_map()) {
    if (!skip_net(net_idx)) {
      for (const auto& segment : segments) {
        visit(net_idx, segment.get_first().get_layer_idx(), segment.get_second().get_layer_idx(), getSegmentRect(segment));
      }
    }
  }
  for (const auto& [net_idx, patches] : result.get_net_own_patch_map()) {
    if (!skip_net(net_idx)) {
      for (const auto& patch : patches) {
        visit(net_idx, patch.get_layer_idx(), patch.get_layer_idx(), patch.get_real_rect());
      }
    }
  }
}

std::set<int32_t> collectUnroutableOwnNets(const DRBoxResult& result, const std::map<int32_t, std::vector<DRTask*>>& tasks_by_net)
{
  std::set<int32_t> excluded;
  const auto collect = [&](const auto& geometry) {
    for (const auto& [net_idx, _] : geometry) {
      if (!tasks_by_net.contains(net_idx)) {
        excluded.insert(net_idx);
      }
    }
  };
  collect(result.get_net_own_result_map());
  collect(result.get_net_own_patch_map());
  return excluded;
}

bool isObstacleOrCut(const Violation& violation)
{
  return !violation.get_is_routing() || violation.get_violation_net_set().contains(-1);
}

int32_t maxViolationPitch(const std::vector<Violation>& violations)
{
  int32_t pitch = 0;
  for (const auto& violation : violations)
    pitch = std::max(pitch, RTDM.getViolationPitch(violation));
  return pitch > 0 ? pitch : RTDM.getReferencePitch();
}

int32_t computeCorridorMargin(const Violation& violation)
{
  const int32_t pitch = RTDM.getViolationPitch(violation);
  const auto& layers = RTDM.getDatabase().get_routing_layer_list();
  const int64_t origin = violation.get_origin_layer_idx();
  const int32_t cut_span = violation.get_violation_type() == ViolationType::kDifferentLayerCutSpacing ? 2 : 1;
  const int64_t last = violation.get_origin_is_routing() ? origin : origin + cut_span;
  int32_t max_spacing = 0;
  for (int64_t idx = std::max<int64_t>(0, origin); idx <= last && idx < static_cast<int64_t>(layers.size()); ++idx) {
    const auto& layer = layers[idx];
    const auto& table = layer.get_prl_spacing_table();
    if (!table.get_width_list().empty() && !table.get_width_parallel_length_map().empty()) {
      max_spacing = std::max(max_spacing, layer.getPRLSpacing(std::numeric_limits<int32_t>::max()));
    }
    max_spacing = std::max(max_spacing, layer.get_eol_spacing());
  }
  const int32_t needed = max_spacing > 0 ? static_cast<int32_t>((int64_t{max_spacing} + pitch - 1) / pitch) + 2 : 4;
  const int32_t det_pitches = std::max<int32_t>(4, static_cast<int32_t>((int64_t{RTDM.getDatabase().get_detection_distance()} + pitch - 1) / pitch));
  return pitch * std::clamp<int32_t>(needed, 4, std::max<int32_t>(det_pitches + 1, 8));
}

inline int64_t rectManhattanDistance(const PlanarRect& a, const PlanarRect& b)
{
  const auto dx = std::max({int64_t{0}, int64_t{a.get_ll_x()} - b.get_ur_x(), int64_t{b.get_ll_x()} - a.get_ur_x()});
  const auto dy = std::max({int64_t{0}, int64_t{a.get_ll_y()} - b.get_ur_y(), int64_t{b.get_ll_y()} - a.get_ur_y()});
  return dx + dy;
}

std::set<int32_t> collectAdjacentBlockerNets(const DRBox& box, const std::set<int32_t>& conflict_nets, size_t max_blockers, int32_t* core_margin = nullptr)
{
  struct Blocker
  {
    int32_t net_idx;
    size_t hit_count = 0;
    int64_t min_dist = std::numeric_limits<int64_t>::max();
  };
  const auto& result = box.get_curr_result();
  const int32_t top_layer = RTDM.getConfig().top_routing_layer_idx;
  std::map<int32_t, Blocker> blockers;
  const auto physical_violations = deduplicatePhysicalViolations(result.get_route_violation_list());
  int32_t margin = 0;
  const auto search = [&](bool corridor) {
    for (const Violation& violation : physical_violations) {
      const auto pitch = RTDM.getViolationPitch(violation);
      const auto radius = corridor ? margin : 2 * pitch;
      const auto overhead_distance = corridor ? margin : pitch;
      margin = std::max(margin, radius);
      const auto& shape = violation.get_violation_shape();
      const auto& rect = shape.get_real_rect();
      const PlanarRect query_rect = RTUTIL.getEnlargedRect(rect, radius);
      const int64_t layer = shape.get_layer_idx();
      const int32_t cut_span = violation.get_violation_type() == ViolationType::kDifferentLayerCutSpacing ? 2 : 1;
      const auto record = [&](int32_t net_idx, int32_t l1, int32_t l2, const PlanarRect& geometry) {
        if (!RTUTIL.isClosedOverlap(query_rect, geometry)) {
          return;
        }
        const auto dist = rectManhattanDistance(geometry, rect);
        const bool overhead = layer < top_layer && l1 == layer + 1 && l2 == l1 && dist <= overhead_distance;
        // A cut violation spans one or two via levels and the routing layers on either side.
        const int32_t below = std::min(l1, l2);
        const int64_t last_layer = layer + cut_span - (l1 != l2);
        const bool matches_layer = violation.get_is_routing() ? (l1 == layer || l2 == layer || overhead) : (layer <= below && below <= last_layer);
        if (matches_layer) {
          auto& blocker = blockers.try_emplace(net_idx, Blocker{net_idx}).first->second;
          ++blocker.hit_count;
          blocker.min_dist = std::min(blocker.min_dist, dist);
        }
      };
      visitOwnedGeometry(result, [&](int32_t net_idx) { return conflict_nets.contains(net_idx); }, record);
    }
  };
  search(false);
  if (blockers.empty()) {
    bool corridor = false;
    for (const auto& violation : physical_violations) {
      if (isObstacleOrCut(violation)) {
        margin = std::max(margin, computeCorridorMargin(violation));
        corridor = true;
      }
    }
    if (corridor)
      search(true);
  }
  if (core_margin)
    *core_margin = margin;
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
                                                 const std::set<int32_t>& priority_conflict_nets, int32_t margin, size_t max_neighbors)
{
  struct Neighbor
  {
    int32_t net_idx;
    bool is_conflict;
    size_t hit_count = 0;
    int64_t min_dist = std::numeric_limits<int64_t>::max();
  };
  const auto& shape = violation.get_violation_shape();
  const auto& rect = shape.get_real_rect();
  const int32_t pitch = RTDM.getViolationPitch(violation);
  const PlanarRect query_rect = RTUTIL.getEnlargedRect(rect, margin);
  const int32_t layer = shape.get_layer_idx();
  const bool include_adjacent_layers = margin >= 3 * pitch;
  const bool include_adjacent_cuts = include_adjacent_layers || violation.get_violation_type() == ViolationType::kDifferentLayerCutSpacing;
  const bool scan_overhead = violation.get_is_routing() && layer < RTDM.getConfig().top_routing_layer_idx;
  std::map<int32_t, Neighbor> neighbors;
  std::map<int32_t, int64_t> overhead_dist;
  const auto record = [&](int32_t net_idx, int32_t l1, int32_t l2, const PlanarRect& geometry) {
    if (!RTUTIL.isClosedOverlap(query_rect, geometry)) {
      return;
    }
    const auto dist = rectManhattanDistance(geometry, rect);
    const bool overhead = scan_overhead && l1 == layer + 1 && l2 == l1 && dist <= pitch;
    if (overhead) {
      auto& nearest = overhead_dist.try_emplace(net_idx, dist).first->second;
      nearest = std::min(nearest, dist);
    }
    bool matches_layer;
    if (violation.get_is_routing()) {
      matches_layer = overhead || l1 == layer || l2 == layer || (l1 == l2 && include_adjacent_layers && std::abs(l1 - layer) <= 1);
    } else if (l1 == l2) {
      matches_layer = l1 == layer || l1 == layer + 1 || (include_adjacent_layers && layer - 1 <= l1 && l1 <= layer + 2);
    } else {
      matches_layer = std::min(l1, l2) == layer || (include_adjacent_cuts && layer <= std::min(l1, l2) && std::max(l1, l2) <= layer + 2);
    }
    if (matches_layer) {
      auto& neighbor = neighbors.try_emplace(net_idx, Neighbor{net_idx, priority_conflict_nets.contains(net_idx)}).first->second;
      ++neighbor.hit_count;
      neighbor.min_dist = std::min(neighbor.min_dist, dist);
    }
  };
  visitOwnedGeometry(box.get_curr_result(), [&](int32_t net_idx) { return exclude_nets.contains(net_idx); }, record);
  std::vector<Neighbor> ranked;
  ranked.reserve(neighbors.size());
  for (const auto& [_, neighbor] : neighbors) {
    ranked.push_back(neighbor);
  }
  std::vector<std::pair<int64_t, int32_t>> overhead_ranked;
  for (const auto& [net_idx, dist] : overhead_dist) {
    overhead_ranked.emplace_back(dist, net_idx);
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
  std::ranges::sort(overhead_ranked);
  const size_t overhead_slots = std::min({count, overhead_ranked.size(), max_neighbors <= 3 ? size_t{1} : size_t{2}});
  std::set<int32_t> reserved;
  for (size_t i = 0; i < overhead_slots; ++i) {
    reserved.insert(overhead_ranked[i].second);
  }
  std::vector<int32_t> selected;
  selected.reserve(count);
  size_t ordinary_slots = count - overhead_slots;
  for (size_t i = 0; i < count; ++i) {
    if (reserved.erase(ranked[i].net_idx) != 0) {
      selected.push_back(ranked[i].net_idx);
    } else if (ordinary_slots > 0) {
      selected.push_back(ranked[i].net_idx);
      --ordinary_slots;
    }
  }
  for (size_t i = 0; i < overhead_slots; ++i) {
    if (reserved.contains(overhead_ranked[i].second)) {
      selected.push_back(overhead_ranked[i].second);
    }
  }
  return selected;
}

struct DRTightKnot
{
  std::vector<int32_t> nets;
  bool used_corridor = false;
  int32_t wide_margin;
  int maxMiniIters() const { return used_corridor ? 3 : 2; }
};

DRTightKnot collectTightKnot(const DRBox& box, const Violation& violation, const std::vector<int32_t>& base_nets, const std::set<int32_t>& exclude_nets,
                             const std::set<int32_t>& priority_conflict_nets)
{
  const auto pitch = RTDM.getViolationPitch(violation);
  auto neighbors = collectSpatialKnotNeighbors(box, violation, exclude_nets, priority_conflict_nets, 2 * pitch, /*max_neighbors=*/3);
  DRTightKnot knot{base_nets, neighbors.empty() && isObstacleOrCut(violation), 3 * pitch};
  if (knot.used_corridor) {
    const auto margin = computeCorridorMargin(violation);
    knot.wide_margin = margin + 2 * pitch;
    neighbors = collectSpatialKnotNeighbors(box, violation, exclude_nets, priority_conflict_nets, margin, 3);
  }
  knot.nets.insert(knot.nets.end(), neighbors.begin(), neighbors.end());
  return knot;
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

constexpr size_t kMaxMiddleCleanRestoredNets = 256;

struct DRMiddleCleanGuard
{
  const DRModelResult& saved;
  std::set<int32_t> restored_nets;

  bool ensureConnectivity(DRModel& model);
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

// Canonical local geometry key for repair deduplication.
using DRLocalGeometry = std::vector<std::array<int32_t, 9>>;
using DRRepairRegion = std::array<int32_t, 4>;

struct DRDynamicRepairState
{
  std::map<DRRepairRegion, std::set<DRLocalGeometry>> attempted;

  bool claim(const DRRepairRegion& region, const DRLocalGeometry& geometry) { return attempted[region].insert(geometry).second; }
};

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
  size_t routed = 0;
  size_t reused = 0;

  void recordChanges(const DRBoxResult& before, const DRBoxResult& after);
  void finishFirstPass(const DRModelResult& original, const DRModelResult& normalized);
  bool canReuse(const Box& previous, const std::vector<int32_t>& nets);
  static uint64_t hashCleanNets(const std::vector<int32_t>& nets);

 private:
  void markNetForGrid(size_t grid_slot, int32_t net);
};

using DRMiddleCheckpointCallback = std::function<bool(DRCheckpointStage, DRMiddleCheckpoint*)>;

struct DRMiddleOutcome
{
  DRMiddleProblems stalled;
  std::vector<PlanarRect> repaired_regions;
  bool stopped = false;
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

}  // namespace

void restoreCleanupNet(DRModelResult& result, const DRModelResult& original, int32_t net_idx)
{
  result.bumpGeometryVersion();
  result.invalidateFullRouteViolations();
  restoreMapEntry(result.get_net_detailed_result_map(), original.get_net_detailed_result_map(), net_idx);
  restoreMapEntry(result.get_net_detailed_patch_map(), original.get_net_detailed_patch_map(), net_idx);
  restoreMapEntry(result.get_net_pin_access_override_map(), original.get_net_pin_access_override_map(), net_idx);
}

struct DRRefinementImpl
{
  explicit DRRefinementImpl(DetailedRouter& router) : _router(router) {}

  bool routeOptimizedDRModel(DRModel& dr_model, std::vector<DRIterParam>& normal_params, std::vector<DRIterParam>& repair_params,
                             const DRCheckpointOptions& checkpoints);
  bool routeNormalBoxes(DRModel& model);

 private:
  friend class DetailedRouter;
  using RepairSnapshot = DetailedRouter::RepairSnapshot;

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
    size_t slide_wins = 0;

    size_t wins() const { return single_wins + pair_wins + slide_wins; }
  };

  static std::optional<std::set<int32_t>> getAllowedAPViaIndices(DRModel& model, const ViaSite& site);
  static bool isNearMinimumArea(const ViaSite& site, const Violation& violation, int32_t pitch);
  static std::vector<ViaLayerBoxes> getViaLayerBoxes();
  static bool touchesVia(const ViaSite& site, const Violation& violation, const ViaLayerBoxes& boxes);
  static std::optional<ViaSite> unitViaSite(int32_t net_idx, const Segment<LayerCoord>& segment);
  static ViaCandidates collectViaCandidates(DRModel& model, const DRBox& box, const std::vector<Violation>& physical_violations,
                                            const std::vector<ViaLayerBoxes>& layer_boxes, bool collect_pairs);
  static std::vector<ViaSite> rankViaSites(const std::map<ViaSite, ViaTouches>& sites, size_t limit);
  static std::vector<LayerRect> getViaCheckRegions(std::span<const ViaSite> sites, int32_t margin);
  static ViaMasterEdit saveViaMasterEdit(DRBox& box, const ViaSite& site);
  static std::vector<int32_t> getViaAlternatives(DRModel& model, const ViaMasterEdit& edit, int32_t routing_layer);
  void applyViaMasterOwnOnly(DRBox& box, const ViaMasterEdit& edit, std::optional<int32_t> via_idx);
  void commitViaMasterToGraph(DRBox& box, const ViaMasterEdit& edit, int32_t accepted_via_idx, bool update_graph);
  std::vector<Violation> getLocalViaViolations(DRBox& box, const std::set<int32_t>& subset_nets, const std::vector<LayerRect>& check_regions);
  std::vector<Violation> getSubsetViolationsFast(DRBox& box, const std::set<int32_t>& subset_nets);
  bool tryViaMinAreaPatch(DRBox& box, const ViaMasterEdit& edit, const std::vector<Violation>& violations, const std::set<int32_t>& subset,
                          const std::vector<LayerRect>& regions, std::pair<size_t, size_t> baseline, bool update_graph,
                          const std::function<bool()>& accept_improvement);
  struct SlideTrial;
  static std::map<ViaSite, ViaTouches> collectSlideSites(const DRBox& box, const std::vector<Violation>& physical);
  bool slideVia(DRModel& model, DRBox& box, const ViaSite& site, const std::vector<Violation>& physical, bool update_graph,
                const std::function<bool()>& accept);
  DRViaOptStats optimizeBoxViaMasters(DRModel& model, DRBox& box, std::vector<Violation>& cur_violations, bool update_graph, size_t max_passes = 2,
                                      size_t max_single_vias = 48, size_t max_pairs = 24);

  class DRBoxDAGSchedule;
  bool runDRIteration(DRModel& model, int iter, DRIterParam& param, DRMiddlePass* pass = nullptr, const DRMiddleRepairScope* repair_scope = nullptr,
                      DRMiddleCleanGuard* clean = nullptr);
  void scopeMegaCleanPass(DRModel& model);
  void filterMiddleRepairSchedule(DRModel& model, const DRMiddleRepairScope& scope);
  std::vector<PlanarRect> runScopedMiddleRepair(DRModel& model, int iter, DRIterParam& param, const DRMiddleBoxSet& yielded_ids,
                                                const DRMiddleGeometryDelta& clean_delta);
  void prepareMiddlePass(DRModel& model, DRMiddlePass& pass);
  void collectMiddlePass(DRModel& model, DRMiddlePass& pass);
  DRMiddleOutcome runMiddleAwareIteration(DRModel& model, int iter, DRIterParam& param, DRIterParam& clean_param, DRMiddleController& controller,
                                          const DRMiddleCheckpointCallback& checkpoint);
  DRMiddleOutcome runMiddleCleanStep(DRModel& model, int iter, DRIterParam& param, DRIterParam& clean_param, DRMiddleController& controller,
                                     DRMiddleCheckpoint middle, const DRMiddleCheckpointCallback& checkpoint, bool resuming);
  void runDynamicRepair(DRModel& model, int iter, DRIterParam& param, const DRMiddleOutcome& outcome, DRDynamicRepairState& state);
  void routeCleanBoxes(DRModel& model, bool merge_violations, const char* label, FinalCleanPassState* pass_state = nullptr);
  void ensureFullRouteViolations(DRModel& model);
  void repairViolation(DRModel& dr_model, std::vector<DRIterParam>& repair_params);
  void routeDynamicRepairWindow(DRModel& model, DRBox& box);
  DRBoxResult routeRepairWindowPrepared(DRModel& model, DRBox& prepared, bool has_next_range, int inner_seed_threads = 1,
                                        const std::atomic<int32_t>* active_box_counter = nullptr);
  bool evacuateHotspotClusters(DRModel& dr_model, DRIterParam& base_param, int32_t stage_iter, bool allow_parallel = true);
  bool runPreRepairClean(DRModel& dr_model);
  bool runScopedClean(DRModel& model, DRIterParam clean, const std::vector<int32_t>* scope_nets);
  static int32_t cleanShapeReach();
  static size_t scopeRepairCleanPass(DRModel& model, const std::vector<int32_t>* scope_nets, int32_t box_halo = 1);
  static DRModelResult collectCleanInput(DRModel& model);
  void repairFinalCleanViolations(DRModel& model, const std::vector<Violation>& new_violations, const DRIterParam& base_param);
  bool runFinalClean(DRModel& dr_model, const std::vector<int32_t>* scope_nets = nullptr);
  static constexpr const char* kResidualMicroWindowLabel = "Residual micro-window repair";
  bool runResidualMicroWindowRepair(DRModel& dr_model, size_t max_cycles, const char* label, std::vector<int32_t>* modified_nets_out = nullptr);
};

namespace {

struct GroupBounds
{
  int64_t min_x, max_x, min_y, max_y, min_z, max_z;
  bool isolated = true;

  bool disjoint(const GroupBounds& b) const { return max_x < b.min_x || b.max_x < min_x || max_y < b.min_y || b.max_y < min_y; }
};

// Minimize the distance from each layer interval to a common planar layer.
// If the band misses the gap between intervals, use its nearest endpoint.
int64_t minIntervalPairVias(int64_t lo_a, int64_t hi_a, int64_t lo_b, int64_t hi_b, int64_t bottom, int64_t top)
{
  if (bottom <= top) {
    if (std::max(hi_a, hi_b) < bottom)
      return 2 * bottom - hi_a - hi_b;
    if (std::min(lo_a, lo_b) > top)
      return lo_a + lo_b - 2 * top;
  }
  return std::max({int64_t{0}, lo_a - hi_b, lo_b - hi_a});
}

}  // namespace

std::optional<DRCleanSpanBounds> taskLowerBound(const DRTask& task, int32_t bottom, int32_t top)
{
  const auto& groups = task.get_dr_group_list();
  if (groups.size() < 2)
    return std::nullopt;
  if (groups.size() == 2) {
    const auto& p0 = groups[0].get_coord_direction_map();
    const auto& p1 = groups[1].get_coord_direction_map();
    if (p0.empty() || p1.empty())
      return std::nullopt;
    if (p0.size() <= 64 / p1.size()) {
      DRCleanSpanBounds exact{INT64_MAX, INT64_MAX};
      for (const auto& [a, a_directions] : p0) {
        for (const auto& [b, b_directions] : p1) {
          exact.wire = std::min(exact.wire, std::abs(int64_t{a.get_x()} - b.get_x()) + std::abs(int64_t{a.get_y()} - b.get_y()));
          const int64_t za = a.get_layer_idx(), zb = b.get_layer_idx();
          const int64_t vias = (a.get_x() == b.get_x() && a.get_y() == b.get_y()) ? std::abs(za - zb) : minIntervalPairVias(za, za, zb, zb, bottom, top);
          exact.vias = std::min(exact.vias, vias);
        }
      }
      return exact;
    }
  }

  std::vector<GroupBounds> boxes;
  boxes.reserve(groups.size());
  GroupBounds span{INT64_MIN, INT64_MAX, INT64_MIN, INT64_MAX, INT64_MIN, INT64_MAX};
  int64_t pair_vias = 0;
  for (const auto& group : groups) {
    const auto& points = group.get_coord_direction_map();
    if (points.empty())
      return std::nullopt;
    GroupBounds g{INT64_MAX, INT64_MIN, INT64_MAX, INT64_MIN, INT64_MAX, INT64_MIN};
    for (const auto& [point, directions] : points) {
      g.min_x = std::min<int64_t>(g.min_x, point.get_x());
      g.max_x = std::max<int64_t>(g.max_x, point.get_x());
      g.min_y = std::min<int64_t>(g.min_y, point.get_y());
      g.max_y = std::max<int64_t>(g.max_y, point.get_y());
      g.min_z = std::min<int64_t>(g.min_z, point.get_layer_idx());
      g.max_z = std::max<int64_t>(g.max_z, point.get_layer_idx());
    }
    span.min_x = std::max(span.min_x, g.min_x);
    span.max_x = std::min(span.max_x, g.max_x);
    span.min_y = std::max(span.min_y, g.min_y);
    span.max_y = std::min(span.max_y, g.max_y);
    span.min_z = std::max(span.min_z, g.min_z);
    span.max_z = std::min(span.max_z, g.max_z);
    if (bottom <= top) {
      for (auto& other : boxes) {
        if (g.disjoint(other)) {
          pair_vias = std::max(pair_vias, minIntervalPairVias(g.min_z, g.max_z, other.min_z, other.max_z, bottom, top));
        } else {
          g.isolated = other.isolated = false;
        }
      }
    }
    boxes.push_back(g);
  }

  // Only isolated groups are guaranteed distinct vertical columns. The pair
  // and global spans can use those same vias, so combine them by maximum.
  int64_t escapes = 0;
  if (bottom <= top) {
    for (const auto& g : boxes) {
      if (g.isolated)
        escapes += std::max({int64_t{0}, bottom - g.max_z, g.min_z - top});
    }
  }
  const int64_t wire = std::max<int64_t>(0, span.min_x - span.max_x) + std::max<int64_t>(0, span.min_y - span.max_y);
  return DRCleanSpanBounds{wire, std::max({pair_vias, escapes, span.min_z - span.max_z})};
}

namespace {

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

}  // namespace

std::vector<int32_t> selectCleanCandidates(DRBox& box)
{
  struct CleanCandidate
  {
    bool needs_clean = false;
    double excess_cost = 0.0;
  };

  const auto& param = *box.get_dr_iter_param();
  std::vector<int32_t> order;
  const auto& config = RTDM.getConfig();
  const auto violations = collectViolationNets(box.get_curr_result().get_route_violation_list());
  std::map<int32_t, CleanCandidate> net_candidates;
  for (int32_t index : box.get_task_order_list()) {
    const auto& task = box.get_dr_task_list()[index];
    const int32_t net_idx = task.get_net_idx();
    auto [entry, inserted] = net_candidates.try_emplace(net_idx);
    if (inserted) {
      order.push_back(net_idx);
    }
    auto& candidate = entry->second;
    candidate.needs_clean |= violations.contains(net_idx);
    const auto bounds = taskLowerBound(task, config.bottom_routing_layer_idx, config.top_routing_layer_idx);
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

}  // namespace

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

}  // namespace

DetailedRouter::RepairSnapshot::RepairSnapshot(DRModel& model, RepairSnapshot* parent, bool force_sparse)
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

void DetailedRouter::RepairSnapshot::save(int32_t net)
{
  if (!_sparse || !_saved.insert(net).second) {
    return;
  }
  if (_parent) {
    _parent->save(net);
  }
  restoreMapEntry(_before.get_net_detailed_result_map(), _result.get_net_detailed_result_map(), net);
  restoreMapEntry(_before.get_net_detailed_patch_map(), _result.get_net_detailed_patch_map(), net);
  restoreMapEntry(_before.get_net_pin_access_override_map(), _result.get_net_pin_access_override_map(), net);
}

void DetailedRouter::RepairSnapshot::save(const std::vector<int32_t>& nets)
{
  for (int32_t net : nets) {
    save(net);
  }
}

void DetailedRouter::RepairSnapshot::save(const DRBoxResult& box)
{
  for (const auto& [net, segments] : box.get_net_own_result_map()) {
    save(net);
  }
  for (const auto& [net, patches] : box.get_net_own_patch_map()) {
    save(net);
  }
}

std::vector<int32_t> DetailedRouter::RepairSnapshot::nets() const
{
  std::vector<int32_t> result(_saved.begin(), _saved.end());
  std::ranges::sort(result);
  return result;
}

std::vector<PlanarRect> DetailedRouter::RepairSnapshot::dirtyRegions(std::span<DRBox> boxes) const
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

void DetailedRouter::RepairSnapshot::restore()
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
  restore_entries(_result.get_net_pin_access_override_map(), _before.get_net_pin_access_override_map());
  if (_before.get_full_violations_fresh()) {
    _result.set_full_route_violation_list(std::move(_before.get_route_violation_list()));
  } else {
    _result.invalidateFullRouteViolations();
    _result.get_route_violation_list() = std::move(_before.get_route_violation_list());
  }
}

void DetailedRouter::savePatchNet(RepairSnapshot& snapshot, int32_t net)
{
  snapshot.save(net);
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

bool sameCleanPatch(const EXTLayerRect& a, const EXTLayerRect& b)
{
  return samePatch(a, b) && a.get_grid_rect() == b.get_grid_rect();
}

template <typename Map, typename Same, typename Mark>
void forEachChangedNet(const Map& before, const Map& after, Same same, Mark mark)
{
  auto old = before.begin();
  auto now = after.begin();
  while (old != before.end() || now != after.end()) {
    if (now == after.end() || (old != before.end() && old->first < now->first)) {
      if (!old->second.empty()) {
        mark(old->first);
      }
      ++old;
    } else if (old == before.end() || now->first < old->first) {
      if (!now->second.empty()) {
        mark(now->first);
      }
      ++now;
    } else {
      if (!std::ranges::equal(old->second, now->second, same)) {
        mark(old->first);
      }
      ++old;
      ++now;
    }
  }
}

void FinalCleanPassState::markNetForGrid(size_t grid_slot, int32_t net)
{
  std::atomic_ref<uint8_t>(net_modified_since_pass[grid_slot][net]).store(1, std::memory_order_relaxed);
}

void FinalCleanPassState::recordChanges(const DRBoxResult& before, const DRBoxResult& after)
{
  const auto mark = [&](int32_t net) {
    markNetForGrid(0, net);
    markNetForGrid(1, net);
  };
  forEachChangedNet(before.get_net_own_result_map(), after.get_net_own_result_map(), sameWire, [&](int32_t net) {
    mark(net);
    if (!connectivity_dirty.empty()) {
      std::atomic_ref<uint8_t>(connectivity_dirty[net]).store(1, std::memory_order_relaxed);
    }
  });
  forEachChangedNet(before.get_net_own_patch_map(), after.get_net_own_patch_map(), sameCleanPatch, mark);
}

void FinalCleanPassState::finishFirstPass(const DRModelResult& original, const DRModelResult& normalized)
{
  const auto mark = [&](int32_t net) { markNetForGrid(0, net); };
  forEachChangedNet(original.get_net_detailed_result_map(), normalized.get_net_detailed_result_map(), sameWire, mark);
  forEachChangedNet(original.get_net_detailed_patch_map(), normalized.get_net_detailed_patch_map(), sameCleanPatch, mark);
  std::ranges::fill(net_modified_since_pass[1], uint8_t{0});
}

uint64_t FinalCleanPassState::hashCleanNets(const std::vector<int32_t>& nets)
{
  uint64_t hash = 14695981039346656037ULL;
  for (int32_t net : nets) {
    hash = (hash ^ static_cast<uint32_t>(net)) * 1099511628211ULL;
  }
  return hash;
}

bool FinalCleanPassState::canReuse(const Box& previous, const std::vector<int32_t>& nets)
{
  auto& modified = net_modified_since_pass[pass_idx % 2];
  return pass_idx >= 2 && previous.clean_prev && previous.net_count == nets.size() && previous.net_hash == hashCleanNets(nets) && previous.nets == nets
         && std::ranges::none_of(nets, [&](int32_t net) { return std::atomic_ref<uint8_t>(modified[net]).load(std::memory_order_relaxed) != 0; });
}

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

}  // namespace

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
      if (_pass_state && _pass_state->pass_idx >= 2 && w.had_geometry) {
        ++(w.reused ? _pass_state->reused : _pass_state->routed);
      }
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
    bool reused = false;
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
    int32_t reach_dist = 2 * _distance;
    if (isNormal()) {
      // New markers may reach adjacent boxes before their layer is known.
      const auto& config = RTDM.getConfig();
      for (int32_t z = config.bottom_routing_layer_idx; z <= config.top_routing_layer_idx; ++z)
        reach_dist = std::max(reach_dist, RTDM.getLayerPitch(z));
    }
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

  bool reuseCleanWindow(int id, const DRBoxResult& own)
  {
    const auto& previous = _pass_state->boxes[_pass_state->pass_idx % 2][id];
    if (_pass_state->pass_idx < 2 || !previous.clean_prev) {
      return false;
    }
    return _pass_state->canReuse(previous, visibleCleanNets(id, own));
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
      if (!current.input_geometry_unchanged) {
        _pass_state->recordChanges(current.input, result);
      }
    } else if (_pass_state->pass_idx < 2) {
      const auto nets = visibleCleanNets(id, current.input);
      state.net_count = static_cast<uint32_t>(nets.size());
      state.net_hash = FinalCleanPassState::hashCleanNets(nets);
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
      current.reused = true;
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
    return same_entries(before.get_net_own_result_map(), after.get_net_own_result_map(), sameWire)
           && same_entries(before.get_net_own_patch_map(), after.get_net_own_patch_map(), sameCleanPatch);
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

int32_t DRRefinementImpl::cleanShapeReach()
{
  int32_t reach = DetailedRouter::getMaxViaShapeReach();
  for (const auto& layer : RTDM.getDatabase().get_routing_layer_list()) {
    reach = std::max(reach, layer.get_min_width() / 2);
  }
  return reach;
}

size_t DRRefinementImpl::scopeRepairCleanPass(DRModel& model, const std::vector<int32_t>* scope_nets, int32_t box_halo)
{
  const auto& boxes = model.get_dr_box_map();
  const auto& result = model.get_curr_result();
  GridMap<bool> keep(boxes.get_x_size(), boxes.get_y_size(), false);
  const int32_t distance = RTDM.getDatabase().get_detection_distance() + (scope_nets ? cleanShapeReach() : 0);
  const auto mark = [&](const PlanarRect& rect) {
    const auto indices = DetailedRouter::getDRBoxIndexRect(model, RTUTIL.getEnlargedRect(rect, distance));
    if (!indices) {
      return;
    }
    const int32_t xmax = std::min(boxes.get_x_size() - 1, indices->get_ur_x() + box_halo);
    const int32_t ymax = std::min(boxes.get_y_size() - 1, indices->get_ur_y() + box_halo);
    for (int32_t x = std::max(0, indices->get_ll_x() - box_halo); x <= xmax; ++x) {
      for (int32_t y = std::max(0, indices->get_ll_y() - box_halo); y <= ymax; ++y) {
        keep[x][y] = true;
      }
    }
  };
  if (scope_nets) {
    const auto& routes = result.get_net_detailed_result_map();
    const auto& patches = result.get_net_detailed_patch_map();
    for (int32_t net : *scope_nets) {
      if (const auto it = routes.find(net); it != routes.end()) {
        for (const auto& segment : it->second) {
          mark(getSegmentRect(segment));
        }
      }
      if (const auto it = patches.find(net); it != patches.end()) {
        for (const auto& patch : it->second) {
          mark(patch.get_real_rect());
        }
      }
    }
  } else {
    for (const auto& violation : result.get_route_violation_list()) {
      mark(violation.get_violation_shape().get_real_rect());
    }
  }

  size_t kept = 0;
  for (auto& color : model.get_dr_box_id_list_list()) {
    std::erase_if(color, [&](const DRBoxId& id) { return !keep[id.get_x()][id.get_y()]; });
    kept += color.size();
  }
  return kept;
}

DRModelResult DRRefinementImpl::collectCleanInput(DRModel& model)
{
  const auto& boxes = model.get_dr_box_map();
  GridMap<bool> scheduled(boxes.get_x_size(), boxes.get_y_size(), false);
  for (const auto& color : model.get_dr_box_id_list_list()) {
    for (const auto& id : color) {
      scheduled[id.get_x()][id.get_y()] = true;
    }
  }
  const int32_t distance = RTDM.getDatabase().get_detection_distance() + cleanShapeReach();
  const auto reaches = [&](const PlanarRect& rect) {
    if (const auto indices = DetailedRouter::getDRBoxIndexRect(model, RTUTIL.getEnlargedRect(rect, distance))) {
      for (int32_t x = indices->get_ll_x(); x <= indices->get_ur_x(); ++x) {
        for (int32_t y = indices->get_ll_y(); y <= indices->get_ur_y(); ++y) {
          if (scheduled[x][y]) {
            return true;
          }
        }
      }
    }
    return false;
  };

  const auto& result = model.get_curr_result();
  std::unordered_set<int32_t> candidates;
  const auto collect = [&](const auto& entries, auto bounds) {
    using Entry = typename std::remove_reference_t<decltype(entries)>::value_type;
    std::vector<const Entry*> jobs;
    jobs.reserve(entries.size());
    for (const auto& entry : entries) {
      jobs.push_back(&entry);
    }
    std::vector<uint8_t> selected(jobs.size());
#pragma omp parallel for schedule(dynamic, 64)
    for (size_t i = 0; i < jobs.size(); ++i) {
      selected[i] = std::ranges::any_of(jobs[i]->second, [&](const auto& item) { return reaches(bounds(item)); });
    }
    for (size_t i = 0; i < jobs.size(); ++i) {
      if (selected[i]) {
        candidates.insert(jobs[i]->first);
      }
    }
  };
  collect(result.get_net_detailed_result_map(), getSegmentRect);
  collect(result.get_net_detailed_patch_map(), [](const EXTLayerRect& patch) { return patch.get_real_rect(); });

  DRModelResult input;
  for (int32_t net : candidates) {
    restoreMapEntry(input.get_net_detailed_result_map(), result.get_net_detailed_result_map(), net);
    restoreMapEntry(input.get_net_detailed_patch_map(), result.get_net_detailed_patch_map(), net);
    restoreMapEntry(input.get_net_pin_access_override_map(), result.get_net_pin_access_override_map(), net);
  }
  input.get_route_violation_list() = result.get_route_violation_list();
  return input;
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
  const bool log_reuse = pass_state && pass_state->pass_idx >= 2;
  if (log_reuse) {
    pass_state->reused = pass_state->routed = 0;
  }
  const bool replay = !DRBoxDAGSchedule(_router, model, mode, pass_state).run();
  if (replay) {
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
  if (log_reuse) {
    const size_t routed = replay ? scheduled : pass_state->routed;
    RTLOG.info(Loc::current(), label, " window routing complete, boxes=", scheduled, ", routed=", routed, ", reused=", pass_state->reused,
               ", empty=", scheduled - routed - pass_state->reused, monitor.getStatsInfo());
  } else {
    RTLOG.info(Loc::current(), label, " window routing complete, boxes=", scheduled, monitor.getStatsInfo());
  }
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

}  // namespace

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

namespace {

std::set<int32_t> getDisconnectedNets(DRModel& dr_model, const std::vector<int32_t>* candidate_nets = nullptr);

bool DRMiddleCleanGuard::ensureConnectivity(DRModel& model)
{
  auto disconnected = getDisconnectedNets(model);
  if (disconnected.empty()) {
    return true;
  }
  std::ostringstream sample;
  for (int32_t net_idx : disconnected | std::views::take(5)) {
    sample << ' ' << net_idx;
  }
  if (disconnected.size() > kMaxMiddleCleanRestoredNets) {
    RTLOG.warn(Loc::current(), "MiddleClean restore limit exceeded before updateNetResult, disconnected=", disconnected.size(), " first nets=", sample.str());
    return false;
  }

  RTLOG.warn(Loc::current(), "MiddleClean restoring disconnected nets before updateNetResult, count=", disconnected.size(), " first nets=", sample.str());
  const std::vector<int32_t> restored(disconnected.begin(), disconnected.end());
  for (int32_t net_idx : restored) {
    restoreCleanupNet(model.get_curr_result(), saved, net_idx);
  }
  restored_nets = std::move(disconnected);
  return getDisconnectedNets(model, &restored).empty();
}

}  // namespace

bool DRRefinementImpl::runDRIteration(DRModel& model, int iter, DRIterParam& param, DRMiddlePass* pass, const DRMiddleRepairScope* repair_scope,
                                      DRMiddleCleanGuard* clean)
{
  if (iter >= 2)
    model.unlockViolationPins();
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
  if (clean) {
    routeCleanBoxes(model, /*merge_violations=*/true, "Middle clean");
  } else {
    _router.routeDRBoxMap(model);
  }
  if (pass) {
    collectMiddlePass(model, *pass);
  }
  _router.updateDRModel(model);
  if (clean && !clean->ensureConnectivity(model)) {
    _router.freeDRBoxMap(model);
    return false;
  }
  _router.updateNetResult(model);
  _router.updateNetPatch(model);
  _router.updateViolation(model);
  _router.freeDRBoxMap(model);
  _router.patchFinalMinArea(model, repair_scope);
  _router.updateBestResult(model);
  if (iter >= 2)
    model.unlockViolationPins();
  _router.updateSummary(model);
  _router.printSummary(model, param.get_reroute_clean_box() ? "Middle clean" : "DR iteration");
  _router.outputNetCSV(model);
  _router.outputViolationCSV(model);
  return true;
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
    const auto rect = RTUTIL.getEnlargedRect(violation.get_violation_shape().get_real_rect(), RTDM.getViolationPitch(violation));
    for (const auto& id : _router.getDRBoxIdSet(probe, rect)) {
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
                                                          DRMiddleController& controller, const DRMiddleCheckpointCallback& checkpoint)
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
  DRMiddleOutcome outcome{std::move(pass.repair_requests), {}};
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
    outcome.repaired_regions = runScopedMiddleRepair(model, iter, param, pass.yielded_ids, {});
    const auto after_problems = middleProblems(result.get_route_violation_list());
    const bool useful = result.get_route_violation_list().size() < before_drc
                        || std::ranges::any_of(active, [&](const auto& problem) { return !after_problems.contains(problem); });
    controller.recordClean(active, useful);
    return outcome;
  }
  return runMiddleCleanStep(model, iter, param, clean_param, controller, {std::move(active), std::move(outcome.stalled), std::move(pass.yielded_ids)},
                            checkpoint, /*resuming=*/false);
}

DRMiddleOutcome DRRefinementImpl::runMiddleCleanStep(DRModel& model, int iter, DRIterParam& param, DRIterParam& clean_param, DRMiddleController& controller,
                                                     DRMiddleCheckpoint middle, const DRMiddleCheckpointCallback& checkpoint, bool resuming)
{
  auto& result = model.get_curr_result();
  const auto& active = middle.active;
  const bool main_pass = controller.cleans == 0;
  DRMiddleOutcome outcome;
  DRModelResult saved;
  DRModelResult saved_best;
  assignResultParallel(saved, result);
  assignResultParallel(saved_best, model.get_best_result());
  const auto before_geometry = routeGeometry(saved);
  const auto before_drc = saved.get_route_violation_list().size();
  RTLOG.info(Loc::current(), "MiddleClean begin iter=", iter, " active_problems=", active.size(), " drc=", before_drc);
  if (main_pass && !resuming && checkpoint(DRCheckpointStage::kMiddleCleanBefore, &middle)) {
    outcome.stopped = true;
    return outcome;
  }
  DRMiddleCleanGuard clean{saved, {}};
  if (!runDRIteration(model, iter, clean_param, nullptr, nullptr, &clean)) {
    result = std::move(saved);
    model.get_best_result() = std::move(saved_best);
    RTLOG.warn(Loc::current(), "MiddleClean end iter=", iter, " accepted=false reason=disconnected_before_updateNetResult");
    outcome.stalled = std::move(middle.stalled);
    controller.recordClean(active, /*useful=*/false);
    middle.cooldown = controller.cooldown;
    outcome.stopped = main_pass && checkpoint(DRCheckpointStage::kMiddleCleanAfter, &middle);
    return outcome;
  }
  ensureFullRouteViolations(model);
  auto disconnected = getDisconnectedNets(model);
  auto& restored_nets = clean.restored_nets;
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
  outcome.stalled = std::move(middle.stalled);
  outcome.repaired_regions = runScopedMiddleRepair(model, iter, param, middle.yielded_ids, clean_delta);
  auto after_repair = middleProblems(result.get_route_violation_list());
  size_t persistent = 0;
  for (const auto& problem : active) {
    persistent += after_repair.count(problem);
  }
  bool useful = accepted && (result.get_route_violation_list().size() < before_drc || persistent < active.size());
  controller.recordClean(active, useful);
  RTLOG.info(Loc::current(), "MiddleClean scoped followup iter=", iter, " drc=", result.get_route_violation_list().size(), " persistent=", persistent, "/",
             active.size(), " useful=", useful, " cooldown=", controller.cooldown, " calls=", controller.cleans, "/", controller.budget);
  middle.cooldown = controller.cooldown;
  outcome.stopped = main_pass && checkpoint(DRCheckpointStage::kMiddleCleanAfter, &middle);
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
  auto violations = checkPatchArea(dr_box, check_region_list, layers_needing_check, true);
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

std::vector<PlanarRect> DRRefinementImpl::runScopedMiddleRepair(DRModel& model, int iter, DRIterParam& param, const DRMiddleBoxSet& yielded_ids,
                                                                const DRMiddleGeometryDelta& clean_delta)
{
  Monitor monitor;
  DRModel probe;
  probe.set_dr_iter_param(param);
  _router.initDRBoxMap(probe);
  const int distance = RTDM.getDatabase().get_detection_distance();
  const auto& boxes = probe.get_dr_box_map();
  const size_t total = boxes.get_x_size() * boxes.get_y_size();
  for (const auto& id : yielded_ids) {
    if (id.get_x() < 0 || id.get_x() >= boxes.get_x_size() || id.get_y() < 0 || id.get_y() >= boxes.get_y_size()) {
      throw std::runtime_error("Invalid MiddleClean repair box for the saved iteration");
    }
  }
  DRMiddleBoxSet changed_boxes;
  for (const auto& rect : clean_delta.rects) {
    auto ids = _router.getDRBoxIdSet(probe, RTUTIL.getEnlargedRect(rect, distance));
    changed_boxes.insert(ids.begin(), ids.end());
  }
  DRMiddleRepairScope scope = yielded_ids;
  scope.insert(changed_boxes.begin(), changed_boxes.end());
  DRMiddleBoxSet visited;
  size_t rounds = 0;
  RTLOG.info(Loc::current(), "MiddleRepair begin iter=", iter, " yielded=", yielded_ids.size(), " changed_nets=", clean_delta.nets.size(),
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

std::optional<std::set<int32_t>> DRRefinementImpl::getAllowedAPViaIndices(DRModel& model, const ViaSite& site)
{
  const auto& masters = RTDM.getDatabase().get_layer_via_master_list()[site.below_layer_idx];
  const int32_t bottom_layer = RTDM.getConfig().bottom_routing_layer_idx;
  std::optional<std::set<int32_t>> allowed;
  const auto restrictToAP = [&](const AccessPoint& ap, bool strict) {
    const int32_t layer = ap.get_layer_idx();
    if ((layer != site.below_layer_idx && layer != site.below_layer_idx + 1) || ap.get_real_coord() != site.coord()) {
      return;
    }
    std::set<int32_t> pin_allowed;
    const ViaMaster* required = nullptr;
    for (const auto& index : ap.get_candidate_via_list()) {
      const int32_t via_idx = index.get_via_idx();
      if (index.get_below_layer_idx() != site.below_layer_idx || via_idx < 0 || static_cast<size_t>(via_idx) >= masters.size()) {
        continue;
      }
      if (!required) {
        required = &masters[via_idx];
      }
      pin_allowed.insert(via_idx);
    }
    strict |= ap.get_landing_tier() == PALandingTier::kCutInPin;
    if ((!required && (!strict || ap.get_candidate_via_list().empty())) || (!strict && layer >= bottom_layer && pin_allowed.contains(0))) {
      return;
    }
    for (size_t i = 0; !strict && i < masters.size(); ++i) {
      if (hasIdenticalPinLayerFootprint(*required, masters[i], layer)) {
        pin_allowed.insert(static_cast<int32_t>(i));
      }
    }
    if (allowed) {
      std::erase_if(*allowed, [&](int32_t idx) { return !pin_allowed.contains(idx); });
    } else {
      allowed = std::move(pin_allowed);
    }
  };
  for (const auto& pin : model.get_dr_net_list()[site.net_idx].get_dr_pin_list()) {
    const bool strict = model.isConflictPinUnlocked(site.net_idx, pin.get_pin_idx());
    std::vector<AccessPoint> storage;
    const auto* prior = model.get_curr_result().findPinOverride(site.net_idx, pin.get_pin_idx());
    for (const auto& candidate : getResultPinCandidates(model, model.get_curr_result(), site.net_idx, pin, storage)) {
      restrictToAP(candidate, strict || (prior && prior->coord == candidate.getRealLayerCoord() && prior->via_master_idx.isValid()));
    }
  }
  return allowed;
}

bool DRRefinementImpl::isNearMinimumArea(const ViaSite& site, const Violation& violation, int32_t pitch)
{
  const auto& shape = violation.get_violation_shape();
  const int32_t layer = shape.get_layer_idx();
  return violation.get_violation_type() == ViolationType::kMinimumArea && violation.get_is_routing()
         && (layer == site.below_layer_idx || layer == site.below_layer_idx + 1)
         && rectManhattanDistance(PlanarRect(site.coord(), site.coord()), shape.get_real_rect()) <= 2LL * pitch;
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
  for (size_t below = 0; below < layer_masters.size(); ++below) {
    auto& masters = layer_masters[below];
    if (masters.size() <= 1) {
      continue;
    }
    const int32_t margin = std::max(RTDM.getLayerPitch(below), RTDM.getLayerPitch(below + 1));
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

std::optional<DRRefinementImpl::ViaSite> DRRefinementImpl::unitViaSite(int32_t net_idx, const Segment<LayerCoord>& segment)
{
  const auto& a = segment.get_first();
  const auto& b = segment.get_second();
  if (a.get_planar_coord() != b.get_planar_coord() || std::abs(a.get_layer_idx() - b.get_layer_idx()) != 1) {
    return std::nullopt;
  }
  return ViaSite{net_idx, std::min(a.get_layer_idx(), b.get_layer_idx()), a.get_x(), a.get_y()};
}

DRRefinementImpl::ViaCandidates DRRefinementImpl::collectViaCandidates(DRModel& model, const DRBox& box, const std::vector<Violation>& physical_violations,
                                                                       const std::vector<ViaLayerBoxes>& layer_boxes, bool collect_pairs)
{
  ViaCandidates candidates;
  const auto& own = box.get_curr_result().get_net_own_result_map();
  const auto& layer_masters = RTDM.getDatabase().get_layer_via_master_list();
  std::map<int32_t, std::set<ViaSite>> eligible_by_net;
  const auto eligibleSites = [&](int32_t net_idx, const auto& segments) -> const auto& {
    auto [eligible, inserted] = eligible_by_net.try_emplace(net_idx);
    if (inserted) {
      for (const auto& segment : segments) {
        const auto site = unitViaSite(net_idx, segment);
        if (!site || site->below_layer_idx < 0 || static_cast<size_t>(site->below_layer_idx) >= layer_masters.size()
            || layer_masters[site->below_layer_idx].size() <= 1 || eligible->second.contains(*site)) {
          continue;
        }
        const auto allowed = getAllowedAPViaIndices(model, *site);
        if (!allowed || allowed->size() > 1) {
          eligible->second.insert(*site);
        }
      }
    }
    return eligible->second;
  };
  for (const auto& violation : physical_violations) {
    const auto pitch = RTDM.getViolationPitch(violation);
    std::vector<ViaSite> touched;
    const auto& violation_nets = violation.get_violation_net_set();
    for (int32_t net_idx : violation_nets) {
      const auto net = own.find(net_idx);
      if (net_idx < 0 || net == own.end()) {
        continue;
      }
      for (const auto& site : eligibleSites(net_idx, net->second)) {
        if (touchesVia(site, violation, layer_boxes[site.below_layer_idx]) || isNearMinimumArea(site, violation, pitch)) {
          candidates.sites[site].add(violation);
          if (collect_pairs) {
            touched.push_back(site);
          }
        }
      }
    }
    if (violation.get_is_routing() && violation.get_violation_type() == ViolationType::kMinimumArea) {
      for (const auto& [net_idx, segments] : own) {
        if (net_idx < 0 || violation_nets.contains(net_idx)) {
          continue;
        }
        for (const auto& site : eligibleSites(net_idx, segments)) {
          if (isNearMinimumArea(site, violation, pitch)) {
            candidates.sites[site].add(violation);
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

DRRefinementImpl::ViaMasterEdit DRRefinementImpl::saveViaMasterEdit(DRBox& box, const ViaSite& site)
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
  auto& components = box.get_net_component_result_map();
  if (auto net = components.find(site.net_idx); net != components.end()) {
    for (auto& [_, segments] : net->second) {
      save(edit.components, segments);
    }
  }
  return edit;
}

namespace {

inline std::vector<int32_t> selectAlternativeViaMasterIndices(const std::vector<ViaMaster>& masters, int32_t current_via_idx, int32_t target_layer_idx = -1,
                                                              bool target_is_routing = true, const std::set<int32_t>* allowed = nullptr)
{
  if (masters.size() <= 1) {
    return {};
  }
  const auto cuts = [](const ViaMaster& master) -> const auto& { return master.get_cut_shape_list(); };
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
  const size_t base_cut_count = cuts(cur).size();
  const bool target_routing_layer = target_is_routing && target_layer_idx >= 0;
  const bool target_below = target_routing_layer && target_layer_idx == cur.get_below_enclosure().get_layer_idx();
  const bool target_above = target_routing_layer && !target_below && target_layer_idx == cur.get_above_enclosure().get_layer_idx();
  std::vector<std::tuple<int, int, int32_t>> ranked;
  for (size_t i = 0; i < masters.size(); ++i) {
    const int32_t cand_idx = static_cast<int32_t>(i);
    const auto& cand = masters[i];
    if (cand_idx == cur_idx || (allowed && !allowed->contains(cand_idx)) || cuts(cand).size() != base_cut_count || sameGeometry(cand, cur)) {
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

}  // namespace

std::vector<int32_t> DRRefinementImpl::getViaAlternatives(DRModel& model, const ViaMasterEdit& edit, int32_t routing_layer)
{
  const int32_t below = edit.site.below_layer_idx;
  const auto& masters = RTDM.getDatabase().get_layer_via_master_list()[below];
  const auto& original = edit.own.front().second;
  const int32_t current = original.get_below_layer_idx() == below ? original.get_via_idx() : -1;
  const auto allowed = getAllowedAPViaIndices(model, edit.site);
  auto alternatives = selectAlternativeViaMasterIndices(masters, current, routing_layer, routing_layer >= 0, allowed ? &*allowed : nullptr);
  std::erase_if(alternatives, [&](int32_t idx) { return !masters[idx].fitsInDie(edit.site.coord()); });
  return alternatives;
}

void DRRefinementImpl::applyViaMasterOwnOnly(DRBox& box, const ViaMasterEdit& edit, std::optional<int32_t> via_idx)
{
  for (const auto& [segment, original] : edit.own) {
    const ViaMasterIdx index = via_idx ? ViaMasterIdx(edit.site.below_layer_idx, *via_idx) : original;
    segment->set_via_master_idx(index);
  }
  box.markDRCCacheNetDirty(edit.site.net_idx);
}

void DRRefinementImpl::commitViaMasterToGraph(DRBox& box, const ViaMasterEdit& edit, int32_t accepted_via_idx, bool update_graph)
{
  const int32_t net_idx = edit.site.net_idx;
  for (const auto& [segment, original] : edit.own) {
    if (!update_graph || segment->get_via_master_idx() == original) {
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
  for (auto& violation : violations) {
    const PlanarRect rect = RTUTIL.getEnlargedRect(violation.get_violation_shape().get_real_rect(), RTDM.getViolationPitch(violation));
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

bool DRRefinementImpl::tryViaMinAreaPatch(DRBox& box, const ViaMasterEdit& edit, const std::vector<Violation>& violations, const std::set<int32_t>& subset,
                                          const std::vector<LayerRect>& regions, std::pair<size_t, size_t> baseline, bool update_graph,
                                          const std::function<bool()>& accept_improvement)
{
  auto& own_patches = box.get_curr_result().get_net_own_patch_map();
  auto& own_segments = box.get_curr_result().get_net_own_result_map();
  std::map<int32_t, std::vector<LayerRect>> regions_by_net;
  for (const auto& violation : violations) {
    const auto& shape = violation.get_violation_shape();
    for (const int32_t net : violation.get_violation_net_set()) {
      if (net >= 0) {
        regions_by_net[net].emplace_back(RTUTIL.getEnlargedRect(shape.get_real_rect(), RTDM.getDatabase().get_detection_distance()), shape.get_layer_idx());
      }
    }
  }

  _router.updateNetShapeIndex(box, edit.site.net_idx);
  struct PatchState
  {
    std::optional<size_t> patch_count;
    bool had_segments;
  };
  std::map<int32_t, PatchState> saved;
  bool has_patch = false;
  bool patches_fit_box = true;
  for (auto& [net, check_regions] : regions_by_net) {
    const auto current = own_patches.find(net);
    const auto state = PatchState{current == own_patches.end() ? std::nullopt : std::optional{current->second.size()}, own_segments.contains(net)};
    saved.emplace(net, state);
    DRTask task;
    task.set_net_idx(net);
    _router.initSinglePatchTask(box, &task, mergeOverlappingLayerRects(std::move(check_regions)));
    _router.patchDRTask(box, /*update_graph=*/false);
    const auto& patches = own_patches.at(net);
    const size_t first_new = state.patch_count.value_or(0);
    has_patch |= patches.size() > first_new;
    for (size_t i = first_new; i < patches.size(); ++i) {
      patches_fit_box &= RTUTIL.isInside(box.get_box_rect().get_real_rect(), patches[i].get_real_rect());
    }
  }

  const bool accepted = has_patch && patches_fit_box && violationScore(getLocalViaViolations(box, subset, regions)) < baseline && accept_improvement();
  for (const auto& [net, state] : saved) {
    auto& patches = own_patches.at(net);
    if (accepted && update_graph) {
      for (size_t i = state.patch_count.value_or(0); i < patches.size(); ++i) {
        _router.updateRoutedRectToGraph(box, ChangeType::kAdd, net, patches[i], true);
      }
    }
    if (!accepted) {
      if (state.patch_count) {
        patches.resize(*state.patch_count);
      } else {
        own_patches.erase(net);
      }
      if (!state.had_segments) {
        own_segments.erase(net);
      }
      _router.updateNetShapeIndex(box, net);
      box.markDRCCacheNetDirty(net);
    }
  }
  return accepted;
}

namespace {
using SlideWire = Segment<LayerCoord>;
using SlideAPs = std::set<LayerCoord, CmpLayerCoordByXASC>;
constexpr size_t kSlideBudget = 12;

// Both inputs are sorted, deduplicated physical markers.
bool strictlyImprovesWithoutNewMarkers(const std::vector<Violation>& before, const std::vector<Violation>& after)
{
  return after.size() < before.size() && std::includes(before.begin(), before.end(), after.begin(), after.end(), CmpViolation{});
}

// All intervals are closed and in absolute database coordinates.
struct Corridor
{
  bool horizontal;
  int32_t origin;
  int64_t low, high;
  std::vector<std::pair<int64_t, int64_t>> blocked;
  int32_t along(const PlanarCoord& p) const { return horizontal ? p.get_x() : p.get_y(); }
  int32_t across(const PlanarCoord& p) const { return horizontal ? p.get_y() : p.get_x(); }

  void exclude(const PlanarRect& moving, const PlanarRect& obstacle, int32_t spacing)
  {
    const int64_t gap = std::max(int64_t{across(moving.get_ll())} - across(obstacle.get_ur()), int64_t{across(obstacle.get_ll())} - across(moving.get_ur()));
    if (gap >= spacing)
      return;
    const int64_t clearance = maxCutVerticalGap(std::max<int64_t>(0, gap), spacing) + 1;
    const int64_t first = int64_t{origin} + along(obstacle.get_ll()) - along(moving.get_ur()) - clearance + 1;
    const int64_t last = int64_t{origin} + along(obstacle.get_ur()) - along(moving.get_ll()) + clearance - 1;
    if (last >= low && first <= high)
      blocked.emplace_back(first, last);
  }

  std::vector<int32_t> candidates(int32_t grid, const std::vector<int32_t>& tracks) const
  {
    if (grid <= 0 || low > high)
      return {};
    const auto down = [grid](int64_t x) { return x - (x % grid + grid) % grid; };
    auto bands = blocked;
    std::ranges::sort(bands);
    std::vector<std::pair<int64_t, int64_t>> intervals;
    const auto append = [&](int64_t a, int64_t b) {
      a = -down(-a);
      b = down(b);
      if (a <= b)
        intervals.emplace_back(a, b);
    };
    int64_t start = low;
    for (auto [a, b] : bands) {
      append(start, std::min(high, a - 1));
      start = std::max(start, b + 1);
    }
    append(start, high);
    std::ranges::sort(intervals, {}, [&](auto interval) {
      const auto [a, b] = interval;
      return std::pair{std::abs(std::clamp<int64_t>(origin, a, b) - origin), a};
    });
    std::vector<int32_t> result;
    const auto emit = [&](int64_t x) {
      if (x != origin && result.size() < kSlideBudget && std::ranges::find(result, x) == result.end())
        result.push_back(x);
    };
    for (const auto& [a, b] : intervals) {
      const bool left = std::abs(a - origin) <= std::abs(b - origin);
      emit(left ? a : b);
      emit(a + ((b - a) / grid + 1) / 2 * grid);
      emit(left ? b : a);
      std::optional<int32_t> nearest;
      for (int32_t track : tracks) {
        if (track >= a && track <= b && track != origin && track % grid == 0
            && (!nearest || std::abs(int64_t{track} - origin) < std::abs(int64_t{*nearest} - origin)))
          nearest = track;
      }
      if (nearest)
        emit(*nearest);
      if (a <= origin && origin <= b) {
        if (down(int64_t{origin} - 1) >= a)
          emit(down(int64_t{origin} - 1));
        if (-down(-int64_t{origin} - 1) <= b)
          emit(-down(-int64_t{origin} - 1));
      }
      if (result.size() == kSlideBudget)
        break;
    }
    return result;
  }
};

SlideAPs protectedSlidePoints(DRModel& model, DRBox& box, int net)
{
  SlideAPs points;
  if (size_t(net) < model.get_dr_net_list().size()) {
    for (const auto& pin : model.get_dr_net_list()[net].get_dr_pin_list()) {
      points.insert(pin.get_access_point().getRealLayerCoord());
      const auto add = [&](const auto& list) {
        for (const auto& ap : list)
          points.insert(ap.getRealLayerCoord());
      };
      add(pin.get_candidate_access_point_list());
      add(pin.get_conflict_candidate_access_point_list());
      if (const auto* prior = model.get_curr_result().findPinOverride(net, pin.get_pin_idx()))
        points.insert(prior->coord);
    }
  }
  auto& access = box.get_net_access_point_map();
  if (auto it = access.find(net); it != access.end()) {
    for (const auto* ap : it->second)
      points.insert(ap->getRealLayerCoord());
  }
  return points;
}

bool fitsSlide(DRBox& box, const PlanarRect& shape)
{
  const auto inside
      = [&](const PlanarRect& bounds) { return RTUTIL.isInside(bounds, shape.get_ll(), false) && RTUTIL.isInside(bounds, shape.get_ur(), false); };
  return inside(box.get_box_rect().get_real_rect()) && inside(RTDM.getDatabase().get_die().get_real_rect());
}

struct SlidePlan
{
  int bottom, top;
  Corridor axis;
  std::vector<int> bridges;
  std::set<size_t> edits;
  bool incomplete = false;

  auto rank() const { return std::tuple{bridges.size(), incomplete, top - bottom, bottom, !axis.horizontal}; }
  PlanarCoord destination(PlanarCoord p, int x) const
  {
    if (axis.horizontal)
      p.set_x(x);
    else
      p.set_y(x);
    return p;
  }
};

// Bound a shortening wire at its far end and before every intervening branch.
void limitWire(Corridor& axis, const SlideWire& wire, const std::vector<SlideWire>& own, const std::vector<SlideWire*>& env, const SlideAPs& points)
{
  const int64_t far = axis.along(wire.get_first()) == axis.origin ? axis.along(wire.get_second()) : axis.along(wire.get_first());
  if (far < axis.origin)
    axis.low = std::max(axis.low, far);
  else
    axis.high = std::min(axis.high, far);
  const auto stop = [&](const LayerCoord& p) {
    if (!RTUTIL.isInside(wire, p))
      return;
    const int64_t x = axis.along(p);
    if (x == far)
      return;
    if (x < axis.origin)
      axis.low = std::max(axis.low, x + 1);
    if (x > axis.origin)
      axis.high = std::min(axis.high, x - 1);
  };
  const auto inspect = [&](const SlideWire& other) {
    stop(other.get_first());
    stop(other.get_second());
    LayerCoord crossing = wire.get_first();
    if (axis.horizontal)
      crossing.set_x(other.get_first().get_x());
    else
      crossing.set_y(other.get_first().get_y());
    if (RTUTIL.isInside(other, crossing))
      stop(crossing);
  };
  for (const auto& other : own)
    inspect(other);
  for (const auto* other : env)
    inspect(*other);
  for (const auto& p : points)
    stop(p);
}

bool planAttachments(SlidePlan& plan, DRBox& box, int net, PlanarCoord p, const SlideAPs& points)
{
  auto& own = box.get_curr_result().get_net_own_result_map().at(net);
  const auto& environment = box.get_net_env_result_map();
  const std::vector<SlideWire*> empty;
  const auto& env = environment.contains(net) ? environment.at(net) : empty;
  auto& axis = plan.axis;
  for (int z = plan.bottom; z <= plan.top; ++z) {
    const LayerCoord at(p, z);
    if (points.contains(at))
      return false;
    const auto attached = [&](const ids::Shape& s) {
      return s.net_idx == net && s.is_routing && s.layer_idx == z && RTUTIL.isInside(PlanarRect(s.ll_x, s.ll_y, s.ur_x, s.ur_y), p);
    };
    const auto& cache = box.get_drc_cache();
    bool anchor = std::ranges::any_of(cache.env_ids_shapes, attached) || std::ranges::any_of(cache.env_result_ids_shapes, attached);
    for (const auto* wire : env)
      anchor |= RTUTIL.isInside(*wire, at);
    std::vector<size_t> ends;
    for (size_t i = 0; i < own.size(); ++i) {
      const auto& w = own[i];
      if (!RTUTIL.isInside(w, at))
        continue;
      const auto& a = w.get_first();
      const auto& b = w.get_second();
      if (a.get_layer_idx() != b.get_layer_idx()) {
        if (std::min(a.get_layer_idx(), b.get_layer_idx()) >= plan.bottom && std::max(a.get_layer_idx(), b.get_layer_idx()) <= plan.top) {
          plan.edits.insert(i);
        } else
          anchor = true;
      } else if (axis.across(a) != axis.across(b) || (a != at && b != at)) {
        anchor = true;
      } else {
        ends.push_back(i);
      }
    }
    if (z > plan.bottom && z < plan.top) {
      if (anchor || !ends.empty())
        return false;
    } else if (anchor) {
      if (RTDM.getDatabase().get_routing_layer_list()[z].get_prefer_direction() != (axis.horizontal ? Direction::kHorizontal : Direction::kVertical))
        return false;
      plan.bridges.push_back(z);
    } else {
      for (auto i : ends) {
        limitWire(axis, own[i], own, env, points);
        plan.edits.insert(i);
      }
    }
  }
  return axis.low <= axis.high;
}

struct SlideObstacles
{
  struct RoutingObs
  {
    PlanarRect rect;
    int32_t ndr_spacing;
  };
  std::vector<std::vector<RoutingObs>> routing;
  std::vector<std::vector<PlanarRect>> cuts;
};

SlideObstacles buildSlideObstacles(DRBox& box, int net, int min_routing, int max_routing, const std::vector<uint8_t>& needed_cuts)
{
  auto& db = RTDM.getDatabase();
  const size_t routing_count = db.get_routing_layer_list().size();
  const size_t cut_count = db.get_cut_layer_list().size();
  SlideObstacles obstacles;
  obstacles.routing.resize(routing_count);
  obstacles.cuts.resize(cut_count);
  const auto collect = [&](const std::vector<ids::Shape>& shapes) {
    for (const ids::Shape& s : shapes) {
      if (s.is_routing) {
        if (s.net_idx == net || s.layer_idx < min_routing || s.layer_idx > max_routing || size_t(s.layer_idx) >= routing_count)
          continue;
        obstacles.routing[s.layer_idx].push_back({PlanarRect(s.ll_x, s.ll_y, s.ur_x, s.ur_y), s.ndr_spacing});
      } else if (s.layer_idx >= 0 && size_t(s.layer_idx) < needed_cuts.size() && needed_cuts[s.layer_idx]) {
        obstacles.cuts[s.layer_idx].emplace_back(s.ll_x, s.ll_y, s.ur_x, s.ur_y);
      }
    }
  };
  const auto& cache = box.get_drc_cache();
  collect(cache.env_ids_shapes);
  collect(cache.env_result_ids_shapes);
  for (const auto* table : {&cache.own_result_ids_by_net, &cache.own_patch_ids_by_net}) {
    for (const auto& [other, list] : *table)
      if (other != net)
        collect(list);
  }
  return obstacles;
}

std::vector<int32_t> slideCoordinates(DRBox& box, int net, SlidePlan& plan, const SlideObstacles& obstacles)
{
  auto& db = RTDM.getDatabase();
  auto& layers = db.get_routing_layer_list();
  const auto& cut_layers = db.get_cut_layer_list();
  auto& axis = plan.axis;
  auto& own = box.get_curr_result().get_net_own_result_map().at(net);
  const auto exclude_cut = [&](const PlanarRect& cut, const PlanarRect& obs, const CutSpacingRules& rules) {
    emitCutSpacingIntervals({axis.across(obs.get_ll()), axis.across(obs.get_ur()), axis.along(obs.get_ll()), axis.along(obs.get_ur()),
                             axis.across(cut.get_ll()), axis.across(cut.get_ur()), axis.along(cut.get_ll()), axis.along(cut.get_ur())},
                            rules, [&](int64_t lo, int64_t hi) {
                              const int64_t first = int64_t{axis.origin} + lo;
                              const int64_t last = int64_t{axis.origin} + hi;
                              if (last >= axis.low && first <= axis.high)
                                axis.blocked.emplace_back(first, last);
                            });
  };
  std::vector<ids::Shape> stationary_vias;
  for (size_t j = 0; j < own.size(); ++j) {
    if (!plan.edits.contains(j) && own[j].get_first().get_layer_idx() != own[j].get_second().get_layer_idx()) {
      RTI.appendIDSShapes(net, own[j], stationary_vias);
    }
  }
  for (size_t i : plan.edits) {
    if (own[i].get_first().get_layer_idx() == own[i].get_second().get_layer_idx())
      continue;
    for (const auto& shape : RTDM.getNetDetailedShapeList(net, own[i])) {
      for (const auto* bounds : {&box.get_box_rect().get_real_rect(), &db.get_die().get_real_rect()}) {
        axis.low = std::max(axis.low, int64_t{axis.origin} + axis.along(bounds->get_ll()) - axis.along(shape.get_ll()) + 1);
        axis.high = std::min(axis.high, int64_t{axis.origin} + axis.along(bounds->get_ur()) - axis.along(shape.get_ur()) - 1);
      }
      if (axis.low > axis.high)
        return {};
      const int z = shape.get_layer_idx();
      if (shape.get_is_routing()) {
        if (size_t(z) >= layers.size())
          continue;
        const auto& table = layers[z].get_prl_spacing_table();
        const bool has_table = !table.get_width_list().empty() && !table.get_width_parallel_length_map().empty();
        const int shape_prl = has_table ? layers[z].getPRLSpacing(shape) : 0;
        for (const auto& obs : obstacles.routing[z]) {
          const int spacing = has_table ? std::max(shape_prl, layers[z].getPRLSpacing(obs.rect)) : 0;
          axis.exclude(shape, obs.rect, std::max(spacing, obs.ndr_spacing));
        }
      } else if (size_t(z) < cut_layers.size()) {
        for (int delta : {-1, 0, 1}) {
          const int other = z + delta;
          if (other < 0 || size_t(other) >= cut_layers.size())
            continue;
          const auto rules = getCutSpacingRules(cut_layers[z], delta);
          for (const auto& obs : obstacles.cuts[other])
            exclude_cut(shape, obs, rules);
        }
        for (const ids::Shape& s : stationary_vias) {
          if (!s.is_routing && std::abs(s.layer_idx - z) <= 1) {
            exclude_cut(shape, PlanarRect(s.ll_x, s.ll_y, s.ur_x, s.ur_y), getCutSpacingRules(cut_layers[z], s.layer_idx - z));
          }
        }
      }
    }
  }
  std::vector<int32_t> tracks;
  for (int z = plan.bottom; z <= plan.top; ++z) {
    auto lines = RTUTIL.getScaleList(axis.low, axis.high, axis.horizontal ? layers[z].getXTrackGridList() : layers[z].getYTrackGridList());
    tracks.insert(tracks.end(), lines.begin(), lines.end());
  }
  return axis.candidates(db.get_manufacture_grid(), tracks);
}

struct SlideGeometry
{
  bool built = false;
  std::vector<std::vector<LayerRect>> original_metal;
  std::vector<std::vector<LayerRect>> stationary_metal;

  void ensure(DRBox& box, int net)
  {
    if (built)
      return;
    built = true;
    std::vector<NetShape> scratch;
    const auto wire_metal = [&](const SlideWire& wire) {
      RTDM.getNetDetailedShapeList(net, wire, scratch);
      std::vector<LayerRect> metal;
      for (const auto& shape : scratch)
        if (shape.get_is_routing())
          metal.push_back(shape);
      return metal;
    };
    const auto& own = box.get_curr_result().get_net_own_result_map().at(net);
    original_metal.reserve(own.size());
    for (const auto& wire : own)
      original_metal.push_back(wire_metal(wire));
    auto& env = box.get_net_env_result_map();
    if (env.contains(net))
      for (auto* w : env.at(net))
        stationary_metal.push_back(wire_metal(*w));
    auto& patches = box.get_net_env_patch_map();
    if (patches.contains(net))
      for (auto* r : patches.at(net))
        stationary_metal.push_back({r->getRealLayerRect()});
    for (const auto& shape : box.get_drc_cache().env_ids_shapes) {
      if (shape.net_idx == net && shape.is_routing)
        stationary_metal.push_back({LayerRect(shape.ll_x, shape.ll_y, shape.ur_x, shape.ur_y, shape.layer_idx)});
    }
  }
};

struct SlideEdit
{
  std::vector<SlideWire> wires;
  std::vector<std::vector<LayerRect>> wire_metal;
  std::vector<int> new_indices;
  std::vector<LayerRect> regions;
  std::vector<SlideWire>* component = nullptr;
  std::vector<SlideWire> replacement;
  std::vector<EXTLayerRect> patches;
  std::set<size_t> affected;
  bool translate = true;
};

void appendBridge(SlideEdit& edit, DRBox& box, int net, const SlidePlan& plan, int z, PlanarCoord p, int x)
{
  const auto& axis = plan.axis;
  const int lo = std::min(x, axis.origin), hi = std::max(x, axis.origin);
  std::vector<std::pair<int, int>> coverage;
  const auto cover = [&](const SlideWire& wire) {
    const auto& a = wire.get_first();
    const auto& b = wire.get_second();
    if (a.get_layer_idx() == z && b.get_layer_idx() == z && axis.across(a) == axis.across(p) && axis.across(b) == axis.across(p)) {
      coverage.emplace_back(std::min(axis.along(a), axis.along(b)), std::max(axis.along(a), axis.along(b)));
    }
  };
  for (const auto& wire : edit.wires)
    cover(wire);
  auto& env = box.get_net_env_result_map();
  if (env.contains(net))
    for (auto* wire : env.at(net))
      cover(*wire);
  std::ranges::sort(coverage);
  for (auto [a, b] : subtractMiddleIntervals({{lo, hi}}, coverage)) {
    edit.wires.emplace_back(LayerCoord(plan.destination(p, a), z), LayerCoord(plan.destination(p, b), z));
  }
}

bool prepareSlide(DRBox& box, int net, const SlidePlan& plan, PlanarCoord p, int x, const SlideGeometry& geom, SlideEdit& edit)
{
  const auto& own = box.get_curr_result().get_net_own_result_map().at(net);
  const auto dest = plan.destination(p, x);
  std::vector<NetShape> shapes;
  const auto record = [&](const SlideWire& wire, std::vector<LayerRect>& metal) {
    RTDM.getNetDetailedShapeList(net, wire, shapes);
    metal.clear();
    for (const auto& shape : shapes) {
      if (!fitsSlide(box, shape))
        return false;
      if (shape.get_is_routing()) {
        edit.regions.push_back(shape);
        metal.push_back(shape);
      }
    }
    return true;
  };
  auto& components = box.get_net_component_result_map();
  std::map<size_t, size_t> changed;
  edit.wires.reserve(own.size() + plan.bridges.size());
  edit.wire_metal.reserve(own.size() + plan.bridges.size());
  edit.new_indices.reserve(own.size());
  for (size_t i = 0; i < own.size(); ++i) {
    auto wire = own[i];
    if (plan.edits.contains(i)) {
      edit.regions.insert(edit.regions.end(), geom.original_metal[i].begin(), geom.original_metal[i].end());
      if (components.contains(net)) {
        bool found = false;
        for (auto& [_, group] : components.at(net)) {
          for (size_t j = 0; j < group.size(); ++j) {
            const auto& other = group[j];
            if (!((wire.get_first() == other.get_first() && wire.get_second() == other.get_second())
                  || (wire.get_first() == other.get_second() && wire.get_second() == other.get_first())))
              continue;
            if (found || (edit.component && edit.component != &group) || !changed.emplace(j, i).second)
              return false;
            found = true;
            edit.component = &group;
          }
        }
        if (!found)
          return false;
      }
      for (auto* end : {&wire.get_first(), &wire.get_second()}) {
        if (end->get_planar_coord() == p)
          end->set_coord(dest);
      }
      if (wire.get_first() == wire.get_second()) {
        edit.new_indices.push_back(-1);
        continue;
      }
      std::vector<LayerRect> metal;
      if (!record(wire, metal))
        return false;
      edit.new_indices.push_back(edit.wires.size());
      edit.wires.push_back(wire);
      edit.wire_metal.push_back(std::move(metal));
    } else {
      edit.new_indices.push_back(edit.wires.size());
      edit.wires.push_back(wire);
      edit.wire_metal.push_back(geom.original_metal[i]);
    }
  }
  const size_t first_bridge = edit.wires.size();
  for (int z : plan.bridges)
    appendBridge(edit, box, net, plan, z, p, x);
  for (size_t i = first_bridge; i < edit.wires.size(); ++i) {
    std::vector<LayerRect> metal;
    if (!record(edit.wires[i], metal))
      return false;
    edit.wire_metal.push_back(std::move(metal));
  }
  if (edit.component) {
    for (size_t j = 0; j < edit.component->size(); ++j) {
      if (!changed.contains(j))
        edit.replacement.push_back(edit.component->at(j));
      else if (int index = edit.new_indices[changed.at(j)]; index >= 0)
        edit.replacement.push_back(edit.wires[index]);
    }
    edit.replacement.insert(edit.replacement.end(), edit.wires.begin() + first_bridge, edit.wires.end());
  }
  return true;
}

void classifySlidePatches(DRBox& box, int net, const SlidePlan& plan, PlanarCoord offset, const SlideGeometry& geom, SlideEdit& edit)
{
  auto& patches = box.get_curr_result().get_net_own_patch_map();
  if (!patches.contains(net))
    return;
  edit.patches = patches.at(net);
  DRConnectivity groups;
  for (auto& patch : edit.patches)
    groups.addEntity({patch.getRealLayerRect()});
  groups.build();
  std::vector<LayerRect> removed, surviving;
  const auto& own = box.get_curr_result().get_net_own_result_map().at(net);
  for (auto i : plan.edits)
    removed.insert(removed.end(), geom.original_metal[i].begin(), geom.original_metal[i].end());
  for (const auto& entity : geom.stationary_metal)
    surviving.insert(surviving.end(), entity.begin(), entity.end());
  std::set<int> translated_vias;
  for (auto i : plan.edits) {
    if (own[i].get_first().get_layer_idx() != own[i].get_second().get_layer_idx())
      translated_vias.insert(edit.new_indices[i]);
  }
  for (size_t i = 0; i < edit.wire_metal.size(); ++i) {
    if (!translated_vias.contains(i))
      surviving.insert(surviving.end(), edit.wire_metal[i].begin(), edit.wire_metal[i].end());
  }
  std::set<int> affected, supported;
  for (size_t i = 0; i < edit.patches.size(); ++i) {
    const auto& patch = edit.patches[i];
    const auto touches = [&](const LayerRect& r) { return r.get_layer_idx() == patch.get_layer_idx() && RTUTIL.isClosedOverlap(r, patch.get_real_rect()); };
    if (std::ranges::any_of(removed, touches))
      affected.insert(groups.getRoot(i));
    if (std::ranges::any_of(surviving, touches))
      supported.insert(groups.getRoot(i));
  }
  for (size_t i = 0; i < edit.patches.size(); ++i) {
    if (!affected.contains(groups.getRoot(i)) || supported.contains(groups.getRoot(i)))
      continue;
    edit.affected.insert(i);
    auto& patch = edit.patches[i];
    edit.regions.push_back(patch.getRealLayerRect());
    patch.set_real_rect(RTUTIL.getOffsetRect(patch.get_real_rect(), offset));
    edit.regions.push_back(patch.getRealLayerRect());
    if (!fitsSlide(box, patch.get_real_rect()))
      edit.translate = false;
    else
      patch.set_grid_rect(RTUTIL.getClosedGCellGridRect(patch.get_real_rect(), RTDM.getDatabase().get_gcell_axis()));
  }
}

// Compare partitions by entity identity, including moved vias. Stable endpoint
// probes also catch a collapsed wire that no longer lands on metal.
bool preservesSlideConnectivity(DRBox& box, int net, const SlideAPs& points, const SlidePlan& plan, PlanarCoord p, const SlideGeometry& geom,
                                const SlideEdit& edit, bool regenerated)
{
  const auto& original = edit.wires;
  const auto& patches = edit.patches;
  auto& result = box.get_curr_result();
  DRConnectivity before, after;
  std::vector<std::pair<int, int>> pairs;
  SlideAPs probes = points;
  for (size_t i = 0; i < original.size(); ++i) {
    const auto& w = original[i];
    const int index = edit.new_indices[i];
    before.addEntity(geom.original_metal[i]);
    if (index >= 0)
      pairs.emplace_back(i, index);
    if (plan.edits.contains(i)) {
      for (const auto& end : {w.get_first(), w.get_second()})
        if (end.get_planar_coord() != p)
          probes.insert(end);
    }
  }
  for (const auto& metal : edit.wire_metal)
    after.addEntity(metal);
  for (const auto& entity : geom.stationary_metal)
    pairs.emplace_back(before.addEntity(entity), after.addEntity(entity));
  const int metal_count = after.get_shape_list_list().size();
  int next = metal_count;
  for (size_t i = 0; i < patches.size(); ++i) {
    const auto& patch = patches[i];
    const int old = before.addEntity({LayerRect(patch.get_real_rect(), patch.get_layer_idx())});
    if (!regenerated || !edit.affected.contains(i))
      pairs.emplace_back(old, next++);
  }
  auto& current = result.get_net_own_patch_map();
  if (current.contains(net))
    for (auto& r : current.at(net))
      after.addEntity({r.getRealLayerRect()});
  before.build();
  after.build();
  std::set<int> roots;
  for (int i = 0; i < metal_count; ++i)
    roots.insert(after.getRoot(i));
  for (size_t i = metal_count; i < after.get_shape_list_list().size(); ++i) {
    if (!roots.contains(after.getRoot(i)))
      return false;
  }
  std::map<int, int> forward, reverse;
  const auto match = [&](int a, int b) { return forward.emplace(a, b).first->second == b && reverse.emplace(b, a).first->second == a; };
  for (auto [a, b] : pairs)
    if (!match(before.getRoot(a), after.getRoot(b)))
      return false;
  for (const auto& probe : probes) {
    auto old = before.getRootSet(probe);
    auto now = after.getRootSet(probe);
    if (!old.empty() && (now.empty() || !match(*old.begin(), *now.begin())))
      return false;
  }
  return true;
}

bool touchesSlide(const std::vector<NetShape>& shapes, const Violation& marker)
{
  const auto& region = marker.get_violation_shape();
  return std::ranges::any_of(shapes, [&](const NetShape& shape) {
    const int delta = shape.get_layer_idx() - region.get_layer_idx();
    return shape.get_is_routing() == marker.get_is_routing()
           && (delta == 0 || (std::abs(delta) == 1 && marker.get_violation_type() == ViolationType::kDifferentLayerCutSpacing))
           && RTUTIL.isClosedOverlap(shape, region.get_real_rect());
  });
}
}  // namespace

std::map<DRRefinementImpl::ViaSite, DRRefinementImpl::ViaTouches> DRRefinementImpl::collectSlideSites(const DRBox& box, const std::vector<Violation>& physical)
{
  std::map<ViaSite, ViaTouches> sites;
  std::map<int, std::vector<const Violation*>> by_net;
  for (const auto& marker : physical) {
    for (int net : marker.get_violation_net_set())
      if (net >= 0)
        by_net[net].push_back(&marker);
  }
  const auto& own = box.get_curr_result().get_net_own_result_map();
  auto& masters = RTDM.getDatabase().get_layer_via_master_list();
  std::vector<NetShape> shapes;
  for (const auto& [net, markers] : by_net) {
    if (!own.contains(net))
      continue;
    for (const auto& wire : own.at(net)) {
      const auto site = unitViaSite(net, wire);
      if (!site || site->below_layer_idx < 0 || size_t(site->below_layer_idx) >= masters.size() || masters[site->below_layer_idx].empty())
        continue;
      RTDM.getNetDetailedShapeList(net, wire, shapes);
      for (const auto* marker : markers) {
        if (touchesSlide(shapes, *marker))
          sites[*site].add(*marker);
      }
    }
  }
  return sites;
}

// Swapping the vectors keeps the original storage alive for borrowed shape
// pointers. Only this net is reindexed. The graph and components are commit-only.
struct DRRefinementImpl::SlideTrial
{
  DetailedRouter& router;
  DRBox& box;
  int net;
  SlideEdit& edit;
  bool had_patch;
  bool warm;
  bool committed = false;
  bool checked_full = false;
  ids::RVClusterCache clusters;
  std::vector<ids::Shape> buffer;

  SlideTrial(DetailedRouter& router, DRBox& box, int net, SlideEdit& edit)
      : router(router),
        box(box),
        net(net),
        edit(edit),
        had_patch(box.get_curr_result().get_net_own_patch_map().contains(net)),
        warm(box.get_routed_shape_index().isBuilt())
  {
    auto& result = box.get_curr_result();
    result.get_net_own_result_map().at(net).swap(edit.wires);
    if (had_patch)
      result.get_net_own_patch_map().at(net).swap(edit.patches);
  }
  SlideTrial(const SlideTrial&) = delete;
  SlideTrial& operator=(const SlideTrial&) = delete;

  bool regenerate(const std::vector<LayerRect>& regions)
  {
    auto& current = box.get_curr_result().get_net_own_patch_map().at(net);
    current.clear();
    for (size_t i = 0; i < edit.patches.size(); ++i) {
      if (!edit.affected.contains(i))
        current.push_back(edit.patches[i]);
    }
    const auto kept = current.size();
    router.updateNetShapeIndex(box, net);
    DRTask task;
    task.set_net_idx(net);
    router.initSinglePatchTask(box, &task, regions);
    router.patchDRTask(box, /*update_graph=*/false);
    return std::all_of(current.begin() + kept, current.end(), [&](const EXTLayerRect& patch) {
      return fitsSlide(box, patch.get_real_rect()) && std::ranges::any_of(regions, [&](const LayerRect& region) {
               return region.get_layer_idx() == patch.get_layer_idx() && RTUTIL.isInside(region, patch.get_real_rect());
             });
    });
  }

  void saveVerificationCache()
  {
    if (checked_full)
      return;
    checked_full = true;
    clusters = std::move(box.get_drc_cluster_cache());
    buffer.swap(box.get_drc_cache().result_ids_buffer);
  }

  void commit(bool update_graph)
  {
    if (edit.component)
      edit.component->swap(edit.replacement);
    if (update_graph) {
      auto& result = box.get_curr_result();
      std::vector<EXTLayerRect> empty;
      router.updateGraph(box, ChangeType::kDel, net, edit.wires, edit.patches);
      router.updateGraph(box, ChangeType::kAdd, net, result.get_net_own_result_map().at(net), had_patch ? result.get_net_own_patch_map().at(net) : empty);
    }
    committed = true;
  }

  ~SlideTrial()
  {
    if (committed)
      return;
    auto& result = box.get_curr_result();
    result.get_net_own_result_map().at(net).swap(edit.wires);
    if (had_patch)
      result.get_net_own_patch_map().at(net).swap(edit.patches);
    else
      result.get_net_own_patch_map().erase(net);
    if (!warm)
      box.get_routed_shape_index().clear();
    router.updateNetShapeIndex(box, net);
    router.refreshDRCCacheOwn(box);
    if (checked_full) {
      box.get_drc_cluster_cache() = std::move(clusters);
      box.get_drc_cache().result_ids_buffer.swap(buffer);
    }
  }
};

bool DRRefinementImpl::slideVia(DRModel& model, DRBox& box, const ViaSite& site, const std::vector<Violation>& physical, bool update_graph,
                                const std::function<bool()>& accept)
{
  const int net = site.net_idx, v = site.below_layer_idx;
  const auto p = site.coord();
  auto& config = RTDM.getConfig();
  if (v < config.bottom_routing_layer_idx || v >= config.top_routing_layer_idx)
    return false;
  auto& db = RTDM.getDatabase();
  auto& own = box.get_curr_result().get_net_own_result_map().at(net);
  std::map<int, const SlideWire*> steps;
  for (const auto& wire : own) {
    const auto& a = wire.get_first();
    const auto& b = wire.get_second();
    if (a.get_layer_idx() == b.get_layer_idx() || (a.get_planar_coord() != p && b.get_planar_coord() != p))
      continue;
    const auto via = unitViaSite(net, wire);
    if (!via || !steps.emplace(via->below_layer_idx, &wire).second)
      return false;
  }
  if (!steps.contains(v))
    return false;
  int bot = v, top = v + 1;
  while (steps.contains(bot - 1))
    --bot;
  while (steps.contains(top))
    ++top;
  std::set<int> implicated;
  int pitch = db.get_detection_distance();
  std::vector<uint8_t> needed_cuts(db.get_cut_layer_list().size(), 0);
  std::vector<NetShape> step_shapes;
  for (int z = bot; z < top; ++z) {
    if (size_t(z) >= db.get_layer_via_master_list().size() || db.get_layer_via_master_list()[z].empty())
      return false;
    pitch = std::max({pitch, RTDM.getLayerPitch(z), RTDM.getLayerPitch(z + 1)});
    RTDM.getNetDetailedShapeList(net, *steps.at(z), step_shapes);
    for (const auto& shape : step_shapes) {
      if (!shape.get_is_routing()) {
        for (int delta : {-1, 0, 1}) {
          const int c = shape.get_layer_idx() + delta;
          if (c >= 0 && size_t(c) < needed_cuts.size())
            needed_cuts[c] = 1;
        }
      }
    }
    for (const auto& marker : physical) {
      if (marker.get_violation_net_set().contains(net) && touchesSlide(step_shapes, marker))
        implicated.insert(z);
    }
  }
  if (!implicated.contains(v))
    return false;
  const auto points = protectedSlidePoints(model, box, net);
  if (points.contains({p, v}) || points.contains({p, v + 1}))
    return false;
  if (!box.get_drc_cache().initialized)
    _router.initDRCCache(box);
  _router.refreshDRCCacheOwn(box);
  std::vector<SlidePlan> plans;
  top = std::min(top, config.top_routing_layer_idx);
  if (update_graph && box.get_box_graph().nz() > 0)
    top = std::min(top, int(box.get_box_graph().nz()) - 1);
  for (int a = std::max(bot, config.bottom_routing_layer_idx); a <= v; ++a) {
    for (int b = v + 1; b <= top; ++b) {
      for (bool horizontal : {true, false}) {
        const int origin = horizontal ? site.x : site.y;
        const int64_t reach = 2LL * pitch;
        SlidePlan plan{a, b, {horizontal, origin, origin - reach, origin + reach, {}}, {}, {}};
        plan.incomplete = *implicated.begin() < a || *implicated.rbegin() >= b;
        if (planAttachments(plan, box, net, p, points))
          plans.push_back(std::move(plan));
      }
    }
  }
  if (plans.empty())
    return false;
  std::ranges::sort(plans, {}, &SlidePlan::rank);
  int min_routing = plans.front().bottom, max_routing = plans.front().top;
  for (const auto& plan : plans) {
    min_routing = std::min(min_routing, plan.bottom);
    max_routing = std::max(max_routing, plan.top);
  }
  const auto obstacles = buildSlideObstacles(box, net, min_routing, max_routing, needed_cuts);
  SlideGeometry geom;
  // Charge both sides of a local comparison, including regeneration retries.
  size_t budget = kSlideBudget;
  for (auto& plan : plans) {
    if (budget < 2)
      break;
    for (int x : slideCoordinates(box, net, plan, obstacles)) {
      const auto dest = plan.destination(p, x);
      if (std::ranges::any_of(points, [&](const LayerCoord& ap) {
            return ap.get_layer_idx() >= plan.bottom && ap.get_layer_idx() <= plan.top && ap.get_planar_coord() == dest;
          }))
        continue;
      geom.ensure(box, net);
      SlideEdit edit;
      if (!prepareSlide(box, net, plan, p, x, geom, edit))
        continue;
      classifySlidePatches(box, net, plan, {dest.get_x() - site.x, dest.get_y() - site.y}, geom, edit);
      const int32_t local_margin = std::max(2 * pitch, RTDM.getDatabase().get_detection_distance());
      for (auto& r : edit.regions)
        r.set_rect(RTUTIL.getEnlargedRect(r, local_margin));
      auto regions = mergeOverlappingLayerRects(std::move(edit.regions));
      if (budget < 2)
        return false;
      --budget;
      const auto before = deduplicatePhysicalViolations(getLocalViaViolations(box, {net}, regions));
      if (before.empty())
        continue;

      SlideTrial trial(_router, box, net, edit);
      _router.updateNetShapeIndex(box, net);
      for (bool regenerate : {false, true}) {
        if (!budget || (!regenerate && !edit.translate))
          continue;
        if (regenerate && (edit.affected.empty() || !trial.regenerate(regions)))
          continue;
        if (!preservesSlideConnectivity(box, net, points, plan, p, geom, edit, regenerate))
          continue;
        --budget;
        const auto after = deduplicatePhysicalViolations(getLocalViaViolations(box, {net}, regions));
        if (!strictlyImprovesWithoutNewMarkers(before, after))
          continue;
        trial.saveVerificationCache();
        if (!accept())
          continue;
        trial.commit(update_graph);
        return true;
      }
    }
  }
  return false;
}

DRRefinementImpl::DRViaOptStats DRRefinementImpl::optimizeBoxViaMasters(DRModel& model, DRBox& box, std::vector<Violation>& cur_violations, bool update_graph,
                                                                        size_t max_passes, size_t max_single_vias, size_t max_pairs)
{
  DRViaOptStats stats;
  if (cur_violations.empty() || max_passes == 0) {
    return stats;
  }
  const auto layer_boxes = getViaLayerBoxes();
  auto cur_physical = deduplicatePhysicalViolations(cur_violations);
  const auto acceptImprovement = [&](bool strict = false) {
    auto next = _router.getIncrementalBoxRouteViolationList(box);
    auto next_physical = deduplicatePhysicalViolations(next);
    if (strict ? !strictlyImprovesWithoutNewMarkers(cur_physical, next_physical)
               : std::pair{next_physical.size(), next.size()} >= std::pair{cur_physical.size(), cur_violations.size()}) {
      return false;
    }
    cur_violations = std::move(next);
    cur_physical = std::move(next_physical);
    return true;
  };

  std::set<ViaSite> attempted_slides;
  for (size_t pass = 0; pass < max_passes && !cur_violations.empty(); ++pass) {
    const size_t previous_wins = stats.wins();
    const int32_t check_margin = 2 * std::max(maxViolationPitch(cur_violations), RTDM.getDatabase().get_detection_distance());
    const auto candidates = collectViaCandidates(model, box, cur_physical, layer_boxes, max_pairs > 0);
    for (const auto& site : rankViaSites(candidates.sites, max_single_vias)) {
      const auto& boxes = layer_boxes[site.below_layer_idx];
      ViaTouches touches;
      std::vector<Violation> nearby_min_area;
      std::set<int32_t> subset{site.net_idx};
      for (const auto& violation : cur_physical) {
        const bool is_min_area = violation.get_is_routing() && violation.get_violation_type() == ViolationType::kMinimumArea;
        const bool near_min_area = is_min_area && isNearMinimumArea(site, violation, RTDM.getViolationPitch(violation));
        const bool touches_via = touchesVia(site, violation, boxes);
        if (near_min_area || touches_via) {
          touches.add(violation);
          if (is_min_area) {
            nearby_min_area.push_back(violation);
            for (int32_t net : violation.get_violation_net_set()) {
              if (net >= 0) {
                subset.insert(net);
              }
            }
          }
        }
      }
      if (touches.count == 0) {
        continue;
      }
      const auto edit = saveViaMasterEdit(box, site);
      const auto alternatives = getViaAlternatives(model, edit, touches.routing_layer);
      if (alternatives.empty()) {
        continue;
      }
      auto regions = getViaCheckRegions(std::array{site}, check_margin);
      for (const auto& violation : nearby_min_area) {
        const auto& shape = violation.get_violation_shape();
        regions.emplace_back(RTUTIL.getEnlargedRect(shape.get_real_rect(), check_margin), shape.get_layer_idx());
      }
      regions = mergeOverlappingLayerRects(std::move(regions));
      const auto baseline = violationScore(getLocalViaViolations(box, subset, regions));
      auto best_score = baseline;
      std::optional<int32_t> best;
      std::vector<int32_t> neutral;
      for (const auto via_idx : alternatives) {
        applyViaMasterOwnOnly(box, edit, via_idx);
        const auto score = violationScore(getLocalViaViolations(box, subset, regions));
        if (score < best_score) {
          best = via_idx;
          best_score = score;
          if (score.first == 0) {
            break;
          }
        } else if (score == baseline && !nearby_min_area.empty()) {
          neutral.push_back(via_idx);
        }
      }
      if (best) {
        applyViaMasterOwnOnly(box, edit, best);
        if (!acceptImprovement()) {
          best.reset();
        }
      }
      const bool tried_repatch = !best && !neutral.empty();
      if (tried_repatch) {
        for (const auto via_idx : neutral) {
          applyViaMasterOwnOnly(box, edit, via_idx);
          if (tryViaMinAreaPatch(box, edit, nearby_min_area, subset, regions, baseline, update_graph, acceptImprovement)) {
            best = via_idx;
            break;
          }
        }
      }
      if (best) {
        commitViaMasterToGraph(box, edit, *best, update_graph);
        ++stats.single_wins;
      } else {
        applyViaMasterOwnOnly(box, edit, std::nullopt);
        if (tried_repatch) {
          _router.updateNetShapeIndex(box, site.net_idx);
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
      const auto edit_a = saveViaMasterEdit(box, a);
      const auto edit_b = saveViaMasterEdit(box, b);
      const auto alternatives_a = getViaAlternatives(model, edit_a, shared.routing_layer);
      const auto alternatives_b = getViaAlternatives(model, edit_b, shared.routing_layer);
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
          commitViaMasterToGraph(box, edit_a, best->first, update_graph);
          commitViaMasterToGraph(box, edit_b, best->second, update_graph);
          ++stats.pair_wins;
          continue;
        }
      }
      applyViaMasterOwnOnly(box, edit_a, std::nullopt);
      applyViaMasterOwnOnly(box, edit_b, std::nullopt);
    }
    if (!cur_physical.empty()) {
      const auto slides = collectSlideSites(box, cur_physical);
      for (const auto& site : rankViaSites(slides, max_single_vias)) {
        if (cur_physical.empty()) {
          break;
        }
        if (attempted_slides.insert(site).second && slideVia(model, box, site, cur_physical, update_graph, [&] { return acceptImprovement(true); })) {
          ++stats.slide_wins;
        }
      }
    }
    if (stats.wins() == previous_wins) {
      break;
    }
  }
  return stats;
}

namespace {

DRIterParam scaleRepairParam(const DRIterParam& base, double fixed_mult, double routed_mult, double violation_mult, double via_mult = 1.0)
{
  DRIterParam scaled(base.get_prefer_wire_unit(), base.get_non_prefer_wire_unit(), base.get_off_track_wire_unit(), base.get_bend_unit(),
                     via_mult * base.get_via_unit(), base.get_size(), base.get_offset(), base.get_schedule_interval(), fixed_mult * base.get_fixed_rect_unit(),
                     routed_mult * base.get_routed_rect_unit(), violation_mult * base.get_violation_unit(), base.get_max_routed_times(),
                     base.get_max_candidate_patch_num(), base.get_all_violation_update(), base.get_reroute_clean_box());
  scaled.set_final_clean(base.is_final_clean());
  scaled.set_filter_minimal_clean_nets(base.get_filter_minimal_clean_nets());
  scaled.set_self_wire_unit(routed_mult * base.get_effective_self_wire_unit());
  scaled.set_allow_pin_short_jog(base.get_allow_pin_short_jog());
  return scaled.with_window(base.get_size(), base.get_offset_x(), base.get_offset_y());
}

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

}  // namespace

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
    _router.buildDRBoxGraph(model, box);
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
    _router.buildDRBoxGraph(model, box);
    DRIterParam* const base_param_ptr = box.get_dr_iter_param();
    const DRIterParam& base_param = *base_param_ptr;
    auto peel_param = scaleRepairParam(base_param, /*fixed_mult=*/3.0, /*routed_mult=*/4.0, /*violation_mult=*/3.0);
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
    const auto unroutable_own_nets = collectUnroutableOwnNets(result, tasks_by_net);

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
            DRPendingAccessGuard pending_access(_router, box, order);
            for (int32_t net_idx : order) {
              _router.resetDRNetResult(box, net_idx, tasks_by_net.at(net_idx));
            }
            for (int32_t net_idx : order) {
              peel_budget.recordRoutes(1);
              _router.routeDRNet(box, net_idx);
              pending_access.retire(net_idx);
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
          const auto pitch = RTDM.getViolationPitch(conflict_group.representative);
          const auto tight_neighbors = collectSpatialKnotNeighbors(box, conflict_group.representative, exclude, all_conflicts, 2 * pitch, 4);
          auto tight_knot = base_nets;
          tight_knot.insert(tight_knot.end(), tight_neighbors.begin(), tight_neighbors.end());
          bool knot_attempted = tight_knot.size() >= 2;
          bool knot_won = knot_attempted && tryKnotLNS(tight_knot, /*max_mini_iters=*/2);
          if (!knot_won && !has_next_range && !peel_budget.exhausted()) {
            const auto wide_neighbors = collectSpatialKnotNeighbors(box, conflict_group.representative, exclude, all_conflicts, 4 * pitch, 8);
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

void DetailedRouter::scheduleJointRepair(DRBox& box, const std::vector<int32_t>& order, std::vector<int32_t>& routing)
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
}

namespace {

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

inline std::vector<std::vector<size_t>> chunkDisjointRepairWaves(const std::vector<std::vector<size_t>>& waves, size_t max_wave_size, size_t max_waves)
{
  std::vector<std::vector<size_t>> chunks;
  if (max_wave_size == 0 || max_waves == 0) {
    return chunks;
  }
  for (const auto& wave : waves) {
    for (size_t first = 0; first < wave.size();) {
      const size_t end = first + std::min(max_wave_size, wave.size() - first);
      chunks.emplace_back(wave.begin() + first, wave.begin() + end);
      if (chunks.size() == max_waves) {
        return chunks;
      }
      first = end;
    }
  }
  return chunks;
}

struct DRRoutableRepairBoxes
{
  std::vector<PlanarRect> boxes;
  std::vector<PlanarRect> skipped_boxes;
  int32_t min_expand_used = 0;
  int32_t max_expand_used = 0;
};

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

inline std::vector<PlanarRect> buildResidualMicroWindows(const std::vector<PlanarRect>& violation_grid_rects, int32_t gcell_x_size, int32_t gcell_y_size,
                                                         int32_t expand_size, int32_t max_box_size, size_t max_windows,
                                                         const std::set<PlanarRect, CmpPlanarRectByXASC>* excluded_windows = nullptr)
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
    if (!excluded_windows || !excluded_windows->contains(rect)) {
      const auto [entry, inserted] = candidate_indices.try_emplace(rect, candidates.size());
      if (inserted) {
        candidates.push_back({rect, {}, {}});
      }
      candidates[entry->second].members.push_back(idx);
    }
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

}  // namespace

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
  auto evac_param = scaleRepairParam(base_param, 2.0, 5.0, 1.0);
  evac_param.set_self_wire_unit(base_param.get_effective_self_wire_unit());
  _router.setDRIterParam(dr_model, dr_model.get_iter(), evac_param);
  if (!scoped) {
    _router.splitNetResultByGCell(dr_model);
  }
  const int32_t pitch = RTDM.getReferencePitch();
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
    _router.buildDRBoxGraph(dr_model, box);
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
  constexpr int32_t kMinDynamicRepairIter = 3;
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
  if (iter >= 2)
    model.unlockViolationPins();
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
  _router.printSummary(model, "DynamicRepair");
  RTLOG.info(Loc::current(), "DynamicRepair end iter=", iter, " accepted=", accepted, " connected=", connected, " drc=", before, "->", after,
             " retained_drc=", result.get_route_violation_list().size(), monitor.getStatsInfo());
}

namespace {

constexpr std::array<int32_t, 3> kDRFinalRepairSizes{8, 14, 20};

constexpr bool shouldRunExtraFinalCleanPass(const DRRouteGeometry& before, const DRRouteGeometry& after, size_t completed_pass_idx)
{
  if ((completed_pass_idx != 1 && completed_pass_idx != 2) || after.wire_dbu > before.wire_dbu) {
    return false;
  }
  const int64_t wire_basis_points = completed_pass_idx == 1 ? 25 : 30;
  const int64_t via_per_mille = completed_pass_idx == 1 ? 20 : 25;
  const auto meets = [](int64_t initial, int64_t final, int64_t scale, int64_t threshold) {
    return initial > 0 && static_cast<__int128>(initial - final) * scale >= static_cast<__int128>(initial) * threshold;
  };
  return meets(before.wire_dbu, after.wire_dbu, 10000, wire_basis_points) || meets(before.via_steps, after.via_steps, 1000, via_per_mille);
}

constexpr int32_t kMaxRepairBoxSize = 44;

struct FinalCleanupParameters
{
  DRIterParam clean;
  std::vector<DRIterParam> repair;
};

FinalCleanupParameters makeFinalCleanupParameters()
{
  const int32_t unit = RTDM.getReferencePitch();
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
  for (int32_t size : kDRFinalRepairSizes) {
    result.repair.emplace_back(prefer, non_prefer, off_track, bend, via, size, 0, 1, 4 * fixed, 4 * routed, 4 * violation, 12, 10, true);
  }
  return result;
}

}  // namespace

bool DRModel::isNetDisconnected(DRNet& net, const DRModelResult& result) const
{
  if (net.get_dr_pin_list().size() < 2) {
    return false;
  }
  std::map<LayerCoord, std::set<int32_t>, CmpLayerCoordByXASC> pins;
  std::set<int32_t> pin_ids;
  for (DRPin& pin : net.get_dr_pin_list()) {
    const int32_t pin_idx = pin.get_pin_idx();
    pin_ids.insert(pin_idx);
    std::vector<AccessPoint> storage;
    for (const auto& ap : getResultPinCandidates(*this, result, net.get_net_idx(), pin, storage)) {
      pins[ap.getRealLayerCoord()].insert(pin_idx);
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

namespace {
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
    failed[i] = region.isActiveNet(net.get_net_idx()) && model.isNetDisconnected(net, result);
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

}  // namespace

bool DetailedRouter::routeDRModel(DRModel& dr_model, const DRCheckpointOptions& checkpoints)
{
  int32_t cost_unit = RTDM.getReferencePitch();
  const double prefer_wire_unit = DRWireViaCost::prefer_wire_unit;
  const double non_prefer_wire_unit = DRWireViaCost::non_prefer_wire_unit;
  double off_track_wire_unit = 1 * prefer_wire_unit;
  double bend_unit = 2 * prefer_wire_unit * cost_unit;
  const double via_unit = drSearchViaUnit(cost_unit);
  double fixed_rect_unit = 8 * non_prefer_wire_unit * cost_unit;
  double routed_rect_unit = 2 * non_prefer_wire_unit * cost_unit;
  double violation_unit = 2 * non_prefer_wire_unit * cost_unit;
  /**
   * prefer_wire_unit, non_prefer_wire_unit, off_track_wire_unit, bend_unit, via_unit, size, offset, schedule_interval, fixed_rect_unit, routed_rect_unit,
   * violation_unit, max_routed_times, max_candidate_patch_num, all_violation_update, reroute_clean_box
   */
  std::vector<DRIterParam> normal_param_list;
  // clang-format off
  normal_param_list.emplace_back(prefer_wire_unit, non_prefer_wire_unit, off_track_wire_unit, bend_unit, via_unit, 12, 6, 2, fixed_rect_unit, routed_rect_unit, violation_unit, 9, 10);
  normal_param_list.emplace_back(prefer_wire_unit, non_prefer_wire_unit, off_track_wire_unit, bend_unit, via_unit, 12, 0, 2, fixed_rect_unit, routed_rect_unit, violation_unit, 9, 10);

  normal_param_list.emplace_back(prefer_wire_unit, non_prefer_wire_unit, off_track_wire_unit, bend_unit, via_unit, 12, 0, 2, 2 * fixed_rect_unit, 2 * routed_rect_unit, 2 * violation_unit, 12, 10);
  normal_param_list.emplace_back(prefer_wire_unit, non_prefer_wire_unit, off_track_wire_unit, bend_unit, via_unit, 12, 6, 2, 2 * fixed_rect_unit, 2 * routed_rect_unit, 2 * violation_unit, 12, 10);

  normal_param_list.emplace_back(prefer_wire_unit, non_prefer_wire_unit, off_track_wire_unit, bend_unit, via_unit, 12, 0, 2, 4 * fixed_rect_unit, 4 * routed_rect_unit, 2 * violation_unit, 12, 10, true);
  normal_param_list.emplace_back(prefer_wire_unit, non_prefer_wire_unit, off_track_wire_unit, bend_unit, via_unit, 12, 6, 2, 4 * fixed_rect_unit, 4 * routed_rect_unit, 2 * violation_unit, 12, 10, true);
  normal_param_list.emplace_back(prefer_wire_unit, non_prefer_wire_unit, off_track_wire_unit, bend_unit, via_unit, 6, 3, 2, 4 * fixed_rect_unit, 4 * routed_rect_unit, 2 * violation_unit, 12, 10, false, true);

  normal_param_list.emplace_back(prefer_wire_unit, non_prefer_wire_unit, off_track_wire_unit, bend_unit, via_unit, 20, 0, 2, 4 * fixed_rect_unit, 4 * routed_rect_unit, 8 * violation_unit, 12, 10);
  normal_param_list.emplace_back(prefer_wire_unit, non_prefer_wire_unit, off_track_wire_unit, bend_unit, via_unit, 20, 10, 2, 4 * fixed_rect_unit, 4 * routed_rect_unit, 8 * violation_unit, 12, 10);
  normal_param_list.emplace_back(prefer_wire_unit, non_prefer_wire_unit, off_track_wire_unit, bend_unit, via_unit, 10, 5, 2, 4 * fixed_rect_unit, 4 * routed_rect_unit, 8 * violation_unit, 12, 10, false, true);

  normal_param_list.emplace_back(prefer_wire_unit, non_prefer_wire_unit, off_track_wire_unit, bend_unit, via_unit, 20, 0, 2, 4 * fixed_rect_unit, 4 * routed_rect_unit, 4 * violation_unit, 12, 10, true);
  normal_param_list.emplace_back(prefer_wire_unit, non_prefer_wire_unit, off_track_wire_unit, bend_unit, via_unit, 20, 10, 2, 4 * fixed_rect_unit, 4 * routed_rect_unit, 4 * violation_unit, 12, 10, true);
  normal_param_list.emplace_back(prefer_wire_unit, non_prefer_wire_unit, off_track_wire_unit, bend_unit, via_unit, 10, 5, 2, 4 * fixed_rect_unit, 4 * routed_rect_unit, 4 * violation_unit, 12, 10, false, true);

  normal_param_list.emplace_back(prefer_wire_unit, non_prefer_wire_unit, off_track_wire_unit, bend_unit, via_unit, 20, 0, 2, 4 * fixed_rect_unit, 4 * routed_rect_unit, 8 * violation_unit, 12, 10);
  normal_param_list.emplace_back(prefer_wire_unit, non_prefer_wire_unit, off_track_wire_unit, bend_unit, via_unit, 20, 10, 2, 4 * fixed_rect_unit, 4 * routed_rect_unit, 8 * violation_unit, 12, 10);
  normal_param_list.emplace_back(prefer_wire_unit, non_prefer_wire_unit, off_track_wire_unit, bend_unit, via_unit, 10, 5, 2, 4 * fixed_rect_unit, 4 * routed_rect_unit, 8 * violation_unit, 12, 10, false, true);
  // clang-format on

  std::vector<DRIterParam> final_repair_param_list;
  for (int32_t size : kDRFinalRepairSizes) {
    final_repair_param_list.emplace_back(prefer_wire_unit, non_prefer_wire_unit, off_track_wire_unit, bend_unit, via_unit, size, 0, 1, 4 * fixed_rect_unit,
                                         4 * routed_rect_unit, 4 * violation_unit, 12, 10, true);
  }

  return DRRefinementImpl(*this).routeOptimizedDRModel(dr_model, normal_param_list, final_repair_param_list, checkpoints);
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
  if (_router.getRouteViolationNum(dr_model) <= 0) {
    return false;
  }
  ensureFullRouteViolations(dr_model);
  auto clean = makeFinalCleanupParameters().clean;
  clean.set_final_clean(true);
  return runScopedClean(dr_model, clean, nullptr);
}

bool DRRefinementImpl::runScopedClean(DRModel& model, DRIterParam clean, const std::vector<int32_t>* scope_nets)
{
  Monitor monitor;
  const char* label = scope_nets ? "Post-repair clean" : "Pre-repair clean";
  auto& result = model.get_curr_result();
  const DRIterParam saved_param = model.get_dr_iter_param();
  model.set_initial_routing(false);
  _router.setDRIterParam(model, model.get_iter() + 1, clean);
  _router.initDRBoxMap(model);
  _router.buildBoxSchedule(model);
  const auto release_boxes = [&] {
    _router.freeDRBoxMap(model);
    model.set_dr_iter_param(saved_param);
  };
  const size_t box_count = scopeRepairCleanPass(model, scope_nets);
  if (box_count == 0) {
    release_boxes();
    RTLOG.info(Loc::current(), label, " skipped, boxes=0, scoped_nets=0");
    return false;
  }

  auto staged = collectCleanInput(model);
  const auto with_staged_result = [&](auto operation) {
    std::swap(result, staged);
    try {
      operation();
    } catch (...) {
      std::swap(result, staged);
      release_boxes();
      throw;
    }
    std::swap(result, staged);
  };
  with_staged_result([&] { _router.splitNetResult(model); });

  RepairSnapshot snapshot(model, nullptr, /*force_sparse=*/true);
  for (const auto& color : model.get_dr_box_id_list_list()) {
    for (const auto& id : color) {
      snapshot.save(model.get_dr_box_map()[id.get_x()][id.get_y()].get_curr_result());
    }
  }
  const auto scoped_nets = snapshot.nets();
  if (scoped_nets.empty()) {
    release_boxes();
    RTLOG.info(Loc::current(), label, " skipped, boxes=", box_count, ", scoped_nets=0");
    return false;
  }
  const auto& original = snapshot.before();
  const auto before = routeGeometry(original, DRRouteGeometryMode::kWireOnlyOnSameLayer);
  const auto before_drc = original.get_route_violation_list().size();
  const std::set<Violation, CmpViolation> original_violations(original.get_route_violation_list().begin(), original.get_route_violation_list().end());
  RTLOG.info(Loc::current(), label, " start, boxes=", box_count, ", scoped_nets=", scoped_nets.size(), ", drc=", before_drc);

  with_staged_result([&] {
    routeCleanBoxes(model, /*merge_violations=*/false, label);
    _router.updateDRModel(model);
  });
  release_boxes();

  result.bumpGeometryVersion();
  result.invalidateFullRouteViolations();
  const auto commit = [&](auto& target, auto& candidate) {
    for (int32_t net : scoped_nets) {
      target.erase(net);
      if (auto entry = candidate.extract(net); !entry.empty()) {
        target.insert(std::move(entry));
      }
    }
  };
  commit(result.get_net_detailed_result_map(), staged.get_net_detailed_result_map());
  commit(result.get_net_detailed_patch_map(), staged.get_net_detailed_patch_map());
  staged = DRModelResult{};

  auto disconnected = getDisconnectedNets(model, &scoped_nets);
  if (disconnected.empty()) {
    _router.updateNetResult(model, &scoped_nets);
    _router.updateNetPatch(model, &scoped_nets);
  }
  ensureFullRouteViolations(model);

  std::set<int32_t> restored_nets;
  constexpr int32_t max_restore_rounds = 8;
  for (int32_t round = 1; round <= max_restore_rounds && disconnected.empty() && result.get_route_violation_list().size() > before_drc; ++round) {
    std::vector<int32_t> restored_this_round;
    for (const Violation& violation : result.get_route_violation_list()) {
      if (original_violations.contains(violation)) {
        continue;
      }
      for (int32_t net : violation.get_violation_net_set()) {
        if (std::ranges::binary_search(scoped_nets, net) && restored_nets.insert(net).second) {
          restoreCleanupNet(result, original, net);
          restored_this_round.push_back(net);
        }
      }
    }
    if (restored_this_round.empty()) {
      break;
    }
    disconnected = getDisconnectedNets(model, &restored_this_round);
    ensureFullRouteViolations(model);
    RTLOG.info(Loc::current(), label, " restore round ", round, ": restored_nets=", restored_nets.size(), ", disconnected=", disconnected.size());
  }

  DRRouteGeometry after;
  const auto& routes = result.get_net_detailed_result_map();
  for (int32_t net : scoped_nets) {
    if (const auto it = routes.find(net); it != routes.end()) {
      const auto geometry = routeGeometry(it->second, DRRouteGeometryMode::kWireOnlyOnSameLayer);
      after.wire_dbu += geometry.wire_dbu;
      after.via_steps += geometry.via_steps;
    }
  }
  const auto after_drc = result.get_route_violation_list().size();
  const bool accept = disconnected.empty() && after_drc <= before_drc && (after_drc < before_drc || cleanGeometrySaving(before, after, clean).has_value());
  if (!accept) {
    snapshot.restore();
  }
  RTLOG.info(Loc::current(), label, " complete: boxes=", box_count, ", scoped_nets=", scoped_nets.size(), ", disconnected=", disconnected.size(),
             ", drc=", before_drc, "->", after_drc, ", wire_dbu=", before.wire_dbu, "->", after.wire_dbu, ", vias=", before.via_steps, "->", after.via_steps,
             accept ? " (accepted)" : " (rolled back)", monitor.getStatsInfo());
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
    model.unlockViolationPins();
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

bool DRRefinementImpl::runFinalClean(DRModel& dr_model, const std::vector<int32_t>* scope_nets)
{
  if (scope_nets && scope_nets->empty()) {
    return true;
  }
  Monitor monitor;
  const char* label = scope_nets ? "Post-repair clean" : "Final clean";
  auto parameters = makeFinalCleanupParameters();
  auto& clean = parameters.clean;
  auto& repair_params = parameters.repair;
  auto& result = dr_model.get_curr_result();
  ensureFullRouteViolations(dr_model);
  const bool prev_clean_multi_ap_active = dr_model.get_clean_multi_ap_active();
  dr_model.set_clean_multi_ap_active(true);
  clean.set_final_clean(true);
  clean.set_allow_pin_short_jog(true);
  if (scope_nets) {
    const bool accepted = runScopedClean(dr_model, clean, scope_nets);
    if (!accepted) {
      dr_model.set_clean_multi_ap_active(prev_clean_multi_ap_active);
    }
    _router.updateSummary(dr_model);
    _router.printSummary(dr_model, label);
    _router.outputNetCSV(dr_model);
    _router.outputViolationCSV(dr_model);
    return accepted;
  }

  const size_t active_net_num = getActiveDRNetNum(dr_model);
  const int32_t final_clean_limit = getScaledRepairViolationLimit(active_net_num, DetailedRouter::kFinalRepairViolationLimit);
  const bool clean_only_mode = static_cast<int32_t>(result.get_route_violation_list().size()) > final_clean_limit;
  DRModelResult original;
  assignResultParallel(original, result);
  const auto before = routeGeometry(original, DRRouteGeometryMode::kWireOnlyOnSameLayer);
  const auto before_drc = original.get_route_violation_list().size();
  std::set<Violation, CmpViolation> original_violations(original.get_route_violation_list().begin(), original.get_route_violation_list().end());
  std::vector<DRIterParam> pass_params{clean.with_offset(0), clean.with_offset(clean.get_size() / 2)};
  RTLOG.info(Loc::current(), label, " start: drc=", before_drc, ", wire_dbu=", before.wire_dbu, ", vias=", before.via_steps, ", passes=", pass_params.size(),
             clean_only_mode ? ", mode=clean_only" : ", mode=full");

  std::set<int32_t> disconnected;
  bool needs_finalize_after_disconnect = false;
  DRRouteGeometry prev_geom = before;
  FinalCleanPassState pass_state;
  for (auto& modified : pass_state.net_modified_since_pass) {
    modified.resize(dr_model.get_dr_net_list().size());
  }
  for (size_t pass_idx = 0; pass_idx < pass_params.size(); ++pass_idx) {
    Monitor pass_monitor;
    auto param = pass_params[pass_idx];
    dr_model.set_initial_routing(false);
    _router.setDRIterParam(dr_model, dr_model.get_iter() + 1, param);
    _router.initDRBoxMap(dr_model);
    _router.buildBoxSchedule(dr_model);
    _router.splitNetResult(dr_model);
    pass_state.pass_idx = pass_idx;
    if (pass_idx > 0) {
      pass_state.connectivity_dirty.assign(dr_model.get_dr_net_list().size(), 0);
    }
    pass_state.connectivity_needs_full_check = false;
    routeCleanBoxes(dr_model, /*merge_violations=*/false, label, &pass_state);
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
    if (shouldRunExtraFinalCleanPass(prev_geom, pass_geom, pass_idx)) {
      // Alternate offsets while keeping the cleanup settings and active access-point policy fixed.
      const int32_t next_offset = pass_idx == 1 ? 0 : clean.get_size() / 2;
      pass_params.push_back(clean.with_offset(next_offset));
      RTLOG.info(Loc::current(), "Final clean appending adaptive pass ", pass_idx + 2, " (size=", clean.get_size(), ", offset=", next_offset, ")");
    }
    if (pass_idx == 0) {
      pass_state.finishFirstPass(original, result);
    }
    prev_geom = pass_geom;
  }

  ensureFullRouteViolations(dr_model);
  if (disconnected.empty()) {
    const size_t repair_limit = std::max<size_t>(64, active_net_num / 400);
    const auto& violations = result.get_route_violation_list();
    if (!clean_only_mode && !violations.empty() && (before_drc == 0 || violations.size() <= repair_limit)) {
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
  _router.printSummary(dr_model, label);
  _router.outputNetCSV(dr_model);
  _router.outputViolationCSV(dr_model);
  RTLOG.info(Loc::current(), label, " complete", monitor.getStatsInfo());
  return accept;
}

namespace {

struct DRResidualMicroPassSpec
{
  int32_t expand_size = 3;
  int32_t max_box_size = 7;
  size_t max_windows = 8;
  size_t max_waves = 6;
};

inline std::vector<DRResidualMicroPassSpec> planResidualMicroWindowPasses(size_t physical_drc)
{
  if (physical_drc == 0) {
    return {};
  }
  constexpr size_t broad_max_windows = 384;
  constexpr size_t medium_max_windows = 256;
  constexpr size_t wide_max_windows = 160;
  return {{3, 7, std::min(physical_drc, broad_max_windows), 18},
          {4, 9, std::min(physical_drc, medium_max_windows), 8},
          {5, 11, std::min(physical_drc, wide_max_windows), 6},
          {7, 15, std::min(physical_drc, size_t{64}), 4}};
}

struct DRCoreOccupancy
{
  int64_t wire_dbu = 0;
  int64_t patch_area_dbu2 = 0;
  bool empty() const { return wire_dbu <= 0 && patch_area_dbu2 <= 0; }
  auto operator<=>(const DRCoreOccupancy&) const = default;
};

inline int64_t corePatchOverlapArea(const std::vector<EXTLayerRect>& patches, const PlanarRect& core, uint64_t layer_mask)
{
  int64_t area = 0;
  for (const auto& patch : patches) {
    const int32_t layer = patch.get_layer_idx();
    if (layer < 0 || layer >= 64 || (layer_mask & (uint64_t{1} << layer)) == 0) {
      continue;
    }
    const PlanarRect overlap = RTUTIL.getOverlap(core, patch.get_real_rect());
    if (overlap.getXSpan() > 0 && overlap.getYSpan() > 0) {
      area += static_cast<int64_t>(overlap.getXSpan()) * overlap.getYSpan();
    }
  }
  return area;
}

struct DRMicroWindowPhaseBudgets
{
  size_t pre_lift_limit = 0;
  size_t same_layer_lift_limit = 0;
  size_t post_lift_limit = 0;
};

constexpr DRMicroWindowPhaseBudgets computeMicroWindowPhaseBudgets(size_t max_window_routes)
{
  const size_t post_lift_limit = (max_window_routes * 85) / 100;
  const size_t overhead_reserve = std::max<size_t>(12, (max_window_routes * 10) / 100);
  const size_t same_layer_lift_limit = post_lift_limit > overhead_reserve ? post_lift_limit - overhead_reserve : 0;
  const size_t pre_lift_limit = std::min((max_window_routes * 65) / 100, same_layer_lift_limit);
  return {pre_lift_limit, same_layer_lift_limit, post_lift_limit};
}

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

}  // namespace

bool DRRefinementImpl::runResidualMicroWindowRepair(DRModel& dr_model, size_t max_cycles, const char* label, std::vector<int32_t>* modified_nets_out)
{
  if (modified_nets_out) {
    modified_nets_out->clear();
  }
  if (max_cycles == 0) {
    return false;
  }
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
  const bool regional_drc = isMegaDesign(dr_model);
  const bool scoped = regional_drc || modified_nets_out != nullptr;
  RepairSnapshot entry_snapshot(dr_model, nullptr, scoped);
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

  auto micro_param = scaleRepairParam(makeFinalCleanupParameters().repair.front(), /*fixed_mult=*/3.0, /*routed_mult=*/4.0,
                                      /*violation_mult=*/3.0, /*via_mult=*/0.50);
  micro_param.set_allow_pin_short_jog(true);
  _router.setDRIterParam(dr_model, dr_model.get_iter() + 1, micro_param);
  const int32_t cost_unit = RTDM.getReferencePitch();
  const int32_t bottom_layer = RTDM.getConfig().bottom_routing_layer_idx;
  const int32_t top_layer = RTDM.getConfig().top_routing_layer_idx;
  const size_t routing_layer_count = database.get_routing_layer_list().size();
  const PlanarRect grid_bounds(0, 0, gcell_map.get_x_size() - 1, gcell_map.get_y_size() - 1);
  if (label == nullptr) {
    label = kResidualMicroWindowLabel;
  }
  const char* detail_label = std::string_view(label) == kResidualMicroWindowLabel ? "Residual micro-window" : label;
  RTLOG.info(Loc::current(), label, " start: drc=", entry_drc);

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
    int32_t joint_margin = 0;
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
        blockers = collectAdjacentBlockerNets(base, conflicts, std::clamp<size_t>(conflicts.size() + 2, 4, 8), &joint_margin);
      }
      best_result = std::move(base.get_curr_result());
    }

    struct LiftState
    {
      uint64_t mask = 0;
      PlanarRect core_rect;
    };
    const auto refreshLift = [&](DRBox& box, const std::vector<Violation>& physical_violations, int32_t margin) -> LiftState {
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
      margin = std::max(margin, 2 * maxViolationPitch(physical_violations));
      const PlanarRect core_rect = RTUTIL.getRegularRect(RTUTIL.getEnlargedRect(violation_bounds, margin), box.get_box_rect().get_real_rect());
      box.set_evacuation_core(core_rect, 4.0 * micro_param.get_prefer_wire_unit() * cost_unit, mask);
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
        RTLOG.info(Loc::current(), detail_label, " box=", grid_rect.get_ll_x(), ",", grid_rect.get_ll_y(), " size=", grid_rect.getXSpan() + 1, "x",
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
      lift_mask = refreshLift(box, deduplicatePhysicalViolations(best_result.get_route_violation_list()), joint_margin).mask;
      _router.updateBestResult(box);
      _router.buildDRBoxGraph(dr_model, box);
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
      const size_t bounded_drc = std::min<size_t>(input_physical_drc, (480 - 180) / 2);
      const size_t max_window_routes = std::clamp<size_t>(180 + 2 * bounded_drc, 200, 480);
      const auto budgets = computeMicroWindowPhaseBudgets(max_window_routes);
      size_t window_routes = 0;
      const auto budgetLeft = [&] { return window_routes < max_window_routes; };

      DRBox box;
      const BoxCleanup cleanup{_router, box};
      build(box, best_result);
      _router.buildFixedRect(box);
      _router.buildDRBoxGraph(dr_model, box);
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
      const auto unroutable_own_nets = collectUnroutableOwnNets(box_result, tasks_by_net);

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

      auto lift_state = refreshLift(box, cur_physical, joint_margin);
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
      runConflictPeel(budgets.pre_lift_limit);
      const size_t retries = window_routes < budgets.pre_lift_limit && collectViolationNets(cur_physical).size() == 1
                                 ? std::min<size_t>(3, budgets.pre_lift_limit - window_routes)
                                 : 0;
      for (size_t round = 0; round < retries && !cur_violations.empty(); ++round) {
        bumpHistory(cur_violations);
        bumpHistory(cur_violations);
        failed_touched.clear();
        if (runSingleNetPeelPass(1, budgets.pre_lift_limit, nullptr) != 0) {
          break;
        }
      }

      const auto occupancyInCore = [&](int32_t net_idx, const PlanarRect& core, uint64_t mask) {
        const auto wires = own.find(net_idx);
        const auto net_patches = patches.find(net_idx);
        return DRCoreOccupancy{wires == own.end() ? 0 : coreWireLength(wires->second, core, mask),
                               net_patches == patches.end() ? 0 : corePatchOverlapArea(net_patches->second, core, mask)};
      };
      const auto tryMoveCleanBlocker = [&](int32_t net_idx, const PlanarRect& core, uint64_t mask) -> std::optional<SavedNetState> {
        const auto old_occ = occupancyInCore(net_idx, core, mask);
        if (old_occ.empty()) {
          return std::nullopt;
        }
        auto saved = snapshotNets(std::array{net_idx});
        ++window_routes;
        _router.routeDRNet(box, net_idx);
        if (!(occupancyInCore(net_idx, core, mask) < old_occ) || !getSubsetViolationsFast(box, {net_idx}).empty()) {
          restoreNets(saved);
          return std::nullopt;
        }
        return std::move(saved.front());
      };

      const auto pre_lift_score = std::pair{cur_physical.size(), cur_violations.size()};
      std::vector<Violation> pre_lift_violations;
      std::vector<Violation> pre_lift_physical;
      std::vector<SavedNetState> lifted_saved;
      if (lift_state.mask != 0 && !cur_violations.empty() && window_routes < budgets.same_layer_lift_limit) {
        box_result.get_route_violation_list() = cur_violations;
        const auto conflicts = collectViolationNets(cur_physical);
        int32_t lift_margin = 0;
        const auto adjacent_blockers = collectAdjacentBlockerNets(box, conflicts, 24, &lift_margin);
        if (lift_margin != joint_margin) {
          lift_state = refreshLift(box, cur_physical, lift_margin);
          lift_mask = lift_state.mask;
        }
        for (int32_t net_idx : adjacent_blockers) {
          if (window_routes >= budgets.same_layer_lift_limit) {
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
          runConflictPeel(budgets.same_layer_lift_limit, &lifted_saved);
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

      const auto affectedLayerMask = [&](const Violation& violation) {
        const int64_t layer = violation.get_violation_shape().get_layer_idx();
        const int32_t span = violation.get_is_routing() ? 0 : (violation.get_violation_type() == ViolationType::kDifferentLayerCutSpacing ? 2 : 1);
        uint64_t mask = 0;
        for (int64_t z = std::max<int64_t>({layer, bottom_layer, 0}); z <= std::min<int64_t>({layer + span, top_layer, 63}); ++z) {
          mask |= uint64_t{1} << z;
        }
        return mask;
      };
      const double evacuation_weight = 4.0 * micro_param.get_prefer_wire_unit() * cost_unit;
      std::vector<SavedNetState> pushed_saved;
      if (!cur_violations.empty() && window_routes < budgets.same_layer_lift_limit) {
        uint64_t remaining_layer_mask = 0;
        PlanarRect tight_viol_bounds;
        int32_t tight_margin = 0;
        const uint64_t covered_layers = blocker_lifts > 0 ? lift_state.mask : 0;
        for (const auto& violation : cur_physical) {
          const auto& shape = violation.get_violation_shape();
          const uint64_t affected_layers = affectedLayerMask(violation) & ~covered_layers;
          if (affected_layers == 0) {
            continue;
          }
          tight_margin = std::max(tight_margin, RTDM.getViolationPitch(violation));
          if (remaining_layer_mask == 0) {
            tight_viol_bounds = shape.get_real_rect();
          } else {
            ids::extendRegionBounds(tight_viol_bounds, shape.get_real_rect());
          }
          remaining_layer_mask |= affected_layers;
        }
        if (remaining_layer_mask != 0) {
          const PlanarRect tight_core = RTUTIL.getRegularRect(RTUTIL.getEnlargedRect(tight_viol_bounds, tight_margin), box.get_box_rect().get_real_rect());
          box.set_evacuation_core(tight_core, evacuation_weight, remaining_layer_mask);
          const auto push_pre_score = std::pair{cur_physical.size(), cur_violations.size()};
          std::vector<Violation> push_pre_violations;
          std::vector<Violation> push_pre_physical;
          box_result.get_route_violation_list() = cur_violations;
          const auto conflicts = collectViolationNets(cur_physical);
          const auto adjacent_blockers = collectAdjacentBlockerNets(box, conflicts, 12);
          for (int32_t net_idx : adjacent_blockers) {
            if (window_routes >= budgets.same_layer_lift_limit) {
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
            runConflictPeel(budgets.same_layer_lift_limit, &pushed_saved);
            if (std::pair{cur_physical.size(), cur_violations.size()} >= push_pre_score) {
              restoreNets(pushed_saved);
              pushed_saved.clear();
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

      std::vector<SavedNetState> overhead_saved;
      const auto evacuateOverhead = [&](bool joint, std::vector<SavedNetState>& saved) {
        if (cur_violations.empty() || window_routes >= budgets.post_lift_limit) {
          return;
        }
        uint64_t same_mask = 0;
        uint64_t overhead_mask = 0;
        std::optional<PlanarRect> viol_bounds;
        int32_t core_margin = 0;
        std::map<int32_t, std::vector<std::pair<PlanarRect, int32_t>>> violations_by_overhead_layer;
        for (const auto& violation : cur_physical) {
          const auto& shape = violation.get_violation_shape();
          const auto& rect = shape.get_real_rect();
          const int64_t overhead_layer = int64_t{shape.get_layer_idx()} + 1;
          const bool has_overhead = violation.get_is_routing() && overhead_layer >= 0 && overhead_layer <= top_layer && overhead_layer < 64;
          if (joint) {
            same_mask |= affectedLayerMask(violation);
          } else if (!has_overhead) {
            continue;
          }
          const auto pitch = RTDM.getViolationPitch(violation);
          core_margin = std::max(core_margin, pitch);
          if (!viol_bounds) {
            viol_bounds = rect;
          } else {
            ids::extendRegionBounds(*viol_bounds, rect);
          }
          if (has_overhead) {
            overhead_mask |= uint64_t{1} << overhead_layer;
            violations_by_overhead_layer[overhead_layer].emplace_back(rect, pitch);
          }
        }
        if (overhead_mask == 0 || (joint && same_mask == 0)) {
          return;
        }

        const auto conflicts = collectViolationNets(cur_physical);
        auto excluded = conflicts;
        for (const auto* kept : {&lifted_saved, &pushed_saved, &overhead_saved}) {
          for (const auto& state : *kept) {
            excluded.insert(state.net_idx);
          }
        }
        const auto skip_net = [&](int32_t net_idx) { return excluded.contains(net_idx) || !tasks_by_net.contains(net_idx); };
        std::map<int32_t, int64_t> overhead_dist;
        const auto recordOverhead = [&](int32_t net_idx, int32_t l1, int32_t l2, const PlanarRect& geometry) {
          const auto hits = violations_by_overhead_layer.find(l1);
          if (l1 != l2 || hits == violations_by_overhead_layer.end()) {
            return;
          }
          for (const auto& [rect, pitch] : hits->second) {
            const auto dist = rectManhattanDistance(geometry, rect);
            if (dist <= pitch) {
              auto& nearest = overhead_dist.try_emplace(net_idx, dist).first->second;
              nearest = std::min(nearest, dist);
            }
          }
        };
        visitOwnedGeometry(box_result, skip_net, recordOverhead);
        if (overhead_dist.empty()) {
          return;
        }
        std::vector<std::pair<int64_t, int32_t>> ranked;
        for (const auto& [net_idx, dist] : overhead_dist) {
          ranked.emplace_back(dist, net_idx);
        }
        const size_t blocker_limit = std::min<size_t>(joint ? 4 : 6, ranked.size());
        std::ranges::partial_sort(ranked, ranked.begin() + blocker_limit);
        const auto core = RTUTIL.getRegularRect(RTUTIL.getEnlargedRect(*viol_bounds, core_margin), box.get_box_rect().get_real_rect());
        std::vector<int32_t> same_blockers;
        if (joint) {
          box_result.get_route_violation_list() = cur_violations;
          for (int32_t net_idx : collectAdjacentBlockerNets(box, conflicts, 12)) {
            if (skip_net(net_idx) || occupancyInCore(net_idx, core, same_mask).empty()) {
              continue;
            }
            same_blockers.push_back(net_idx);
            if (same_blockers.size() == 8) {
              break;
            }
          }
          if (same_blockers.empty()) {
            return;
          }
        }

        const auto previous_core = box.get_evacuation_core_rect();
        const auto previous_penalty = box.get_evacuation_core_penalty();
        const auto previous_mask = box.get_evacuation_layer_mask();
        const auto pre_score = std::pair{cur_physical.size(), cur_violations.size()};
        const size_t pre_single_wins = single_wins;
        box.set_evacuation_core(core, evacuation_weight, overhead_mask);
        std::set<int32_t> moved_nets;
        for (size_t i = 0; i < blocker_limit && window_routes < budgets.post_lift_limit; ++i) {
          const int32_t net_idx = ranked[i].second;
          if (auto state = tryMoveCleanBlocker(net_idx, core, overhead_mask)) {
            saved.push_back(std::move(*state));
            moved_nets.insert(net_idx);
          }
        }
        const size_t moved_overhead = saved.size();
        if (joint && moved_overhead > 0) {
          box.set_evacuation_core(core, evacuation_weight, same_mask | overhead_mask);
          for (int32_t net_idx : same_blockers) {
            if (window_routes >= budgets.post_lift_limit) {
              break;
            }
            if (moved_nets.contains(net_idx)) {
              continue;
            }
            if (auto state = tryMoveCleanBlocker(net_idx, core, same_mask)) {
              saved.push_back(std::move(*state));
            }
          }
        }
        box.set_evacuation_core(previous_core, previous_penalty, previous_mask);
        if (saved.empty()) {
          return;
        }
        const size_t moved_same_layer = saved.size() - moved_overhead;
        if (joint && moved_same_layer == 0) {
          restoreNets(saved);
          saved.clear();
          return;
        }

        auto pre_violations = std::move(cur_violations);
        auto pre_physical = std::move(cur_physical);
        cur_violations = _router.getIncrementalBoxRouteViolationList(box);
        cur_physical = deduplicatePhysicalViolations(cur_violations);
        failed_touched.clear();
        runConflictPeel(budgets.post_lift_limit, &saved);
        if (std::pair{cur_physical.size(), cur_violations.size()} < pre_score) {
          blocker_lifts += moved_overhead + moved_same_layer;
        } else {
          restoreNets(saved);
          saved.clear();
          cur_violations = std::move(pre_violations);
          cur_physical = std::move(pre_physical);
          single_wins = pre_single_wins;
        }
      };
      evacuateOverhead(/*joint=*/false, overhead_saved);
      std::vector<SavedNetState> joint_saved;
      evacuateOverhead(/*joint=*/true, joint_saved);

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
            DRPendingAccessGuard pending_access(_router, box, order);
            for (int32_t net_idx : order) {
              _router.resetDRNetResult(box, net_idx, tasks_by_net.at(net_idx));
            }
            for (int32_t net_idx : order) {
              ++window_routes;
              _router.routeDRNet(box, net_idx);
              pending_access.retire(net_idx);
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
          const auto tight_knot = collectTightKnot(box, group.representative, group.base_nets, exclude, all_conflicts);
          if (tight_knot.nets.size() > group.base_nets.size() && tryMicroKnot(tight_knot.nets, tight_knot.maxMiniIters())) {
            continue;
          }
          if (!canTryKnot()) {
            break;
          }
          if (cur_physical.size() > 24) {
            continue;
          }
          const int32_t wide_margin = tight_knot.wide_margin;
          const size_t min_wide_size = tight_knot.used_corridor && tight_knot.nets.size() < 2 ? 2 : 5;
          const auto wide_neighbors = collectSpatialKnotNeighbors(box, group.representative, exclude, all_conflicts, wide_margin, /*max_neighbors=*/5);
          auto wide_knot = group.base_nets;
          wide_knot.insert(wide_knot.end(), wide_neighbors.begin(), wide_neighbors.end());
          if (wide_knot.size() >= min_wide_size && wide_knot.size() > tight_knot.nets.size()) {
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

  std::set<PlanarRect, CmpPlanarRectByXASC> exhausted_windows;
  const int32_t stage_iter = dr_model.get_iter();
  const size_t passes_per_cycle = planResidualMicroWindowPasses(1).size();
  size_t cycle_start_phys = entry_score.first;
  bool cycle_has_windows = false;
  for (size_t pass_idx = 0; pass_idx < max_cycles * passes_per_cycle; ++pass_idx) {
    const auto physical_violations = deduplicatePhysicalViolations(result.get_route_violation_list());
    const size_t pass_start_phys = physical_violations.size();
    if (pass_start_phys == 0) {
      break;
    }
    const size_t pass_in_cycle = pass_idx % passes_per_cycle;
    if (pass_in_cycle == 0) {
      const size_t min_reduction = cycle_start_phys <= 256 ? 1 : std::max<size_t>(4, cycle_start_phys / 100);
      if (pass_idx != 0 && (!cycle_has_windows || pass_start_phys >= cycle_start_phys || cycle_start_phys - pass_start_phys < min_reduction)) {
        break;
      }
      cycle_start_phys = pass_start_phys;
      cycle_has_windows = false;
    }
    const auto spec = planResidualMicroWindowPasses(pass_start_phys)[pass_in_cycle];
    const auto violation_grid_rects = getViolationGridRects(physical_violations, database.get_gcell_axis());
    const auto windows = buildResidualMicroWindows(violation_grid_rects, gcell_map.get_x_size(), gcell_map.get_y_size(), spec.expand_size, spec.max_box_size,
                                                   spec.max_windows, &exhausted_windows);
    if (windows.empty()) {
      continue;
    }
    cycle_has_windows = true;
    std::vector<PlanarRect> wave_bounds;
    wave_bounds.reserve(windows.size());
    for (const auto& window : windows) {
      wave_bounds.push_back(RTUTIL.getRegularRect(RTUTIL.getEnlargedRect(window, 2), grid_bounds));
    }
    const auto waves = packDisjointRepairWaves(wave_bounds);
    const bool large_residual = pass_start_phys > 384;
    DRPeelStagnationGuard pass_guard{pass_idx == 0 ? size_t{3} : size_t{2}};
    const bool limit_waves = large_residual || pass_in_cycle + 1 == passes_per_cycle;
    const size_t wave_limit = limit_waves ? std::min(spec.max_waves, waves.size()) : waves.size();
    for (size_t wave_idx = 0; wave_idx < wave_limit; ++wave_idx) {
      if (result.get_route_violation_list().empty() || (large_residual && pass_guard.exhausted())) {
        break;
      }
      const auto& wave = waves[wave_idx];
      dr_model.unlockViolationPins();
      const auto wave_before_score = violationScore(result.get_route_violation_list());
      RepairSnapshot wave_snapshot(dr_model, &entry_snapshot, scoped);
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
        if (large_residual) {
          pass_guard.recordReject();
        }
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
      const auto disconnected = std::ranges::find_if(
          edited_nets, [&](int32_t net_idx) { return region.isActiveNet(net_idx) && dr_model.isNetDisconnected(dr_model.get_dr_net_list()[net_idx], result); });
      if (disconnected != edited_nets.end()) {
        RTLOG.warn(Loc::current(), detail_label, " wave rolled back due to disconnected net ", *disconnected);
        wave_snapshot.restore();
        for (size_t index : wave) {
          exhausted_windows.insert(windows[index]);
        }
        if (large_residual) {
          pass_guard.recordReject();
        }
        continue;
      }
      const auto edited = wave_snapshot.nets();
      _router.updateNetResult(dr_model, scoped ? &edited : nullptr);
      _router.updateNetPatch(dr_model, scoped ? &edited : nullptr);
      if (regional_drc) {
        _router.updateViolationForRegions(dr_model, wave_snapshot.dirtyRegions(prepared));
      } else {
        _router.updateViolation(dr_model);
      }
      _router.patchFinalMinArea(dr_model, nullptr, [&](int32_t net) { wave_snapshot.save(net); });
      _router.patchFinalSameNetSpacing(dr_model, nullptr, &wave_snapshot);
      const auto wave_after_score = violationScore(result.get_route_violation_list());
      if (wave_after_score >= wave_before_score) {
        wave_snapshot.restore();
        for (size_t index : wave) {
          exhausted_windows.insert(windows[index]);
        }
        if (large_residual) {
          pass_guard.recordReject();
        }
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
        if (large_residual) {
          if (pass_idx == 0 || wave_before_score.first - wave_after_score.first >= std::max<size_t>(2, wave_before_score.first / 500)) {
            pass_guard.recordWin();
          } else {
            pass_guard.recordReject();
          }
        }
        RTLOG.info(Loc::current(), detail_label, " pass=", pass_idx + 1, " wave_wins=", wave_wins, " drc=", wave_before_score.second, "->",
                   wave_after_score.second, " phys_drc=", wave_before_score.first, "->", wave_after_score.first);
      }
    }
  }

  if (!result.get_route_violation_list().empty()) {
    _router.patchFinalMinArea(dr_model, nullptr, [&](int32_t net) { entry_snapshot.save(net); });
    _router.patchFinalSameNetSpacing(dr_model, nullptr, &entry_snapshot);
  }
  if (regional_drc) {
    ensureFullRouteViolations(dr_model);
  }
  const auto final_score = violationScore(result.get_route_violation_list());
  if (final_score < entry_score) {
    const auto disconnected = getDisconnectedNets(dr_model);
    if (!disconnected.empty()) {
      RTLOG.warn(Loc::current(), label, " rolled back due to ", disconnected.size(), " disconnected nets", monitor.getStatsInfo());
      return false;
    }
    _router.updateSummary(dr_model);
    _router.printSummary(dr_model, label);
    _router.outputNetCSV(dr_model);
    _router.outputViolationCSV(dr_model);
    RTLOG.info(Loc::current(), label, " accepted: drc=", entry_drc, "->", final_score.second, " phys_drc=", entry_score.first, "->", final_score.first,
               monitor.getStatsInfo());
    if (modified_nets_out) {
      *modified_nets_out = entry_snapshot.nets();
      const auto& before = entry_snapshot.before();
      std::erase_if(*modified_nets_out, [&](int32_t net) {
        return sameRawGeometry(entriesForNet(before.get_net_detailed_result_map(), net), entriesForNet(result.get_net_detailed_result_map(), net), sameWire)
               && sameRawGeometry(entriesForNet(before.get_net_detailed_patch_map(), net), entriesForNet(result.get_net_detailed_patch_map(), net),
                                  sameCleanPatch);
      });
    }
    restore.accepted = true;
    return true;
  }
  RTLOG.info(Loc::current(), label, " complete: drc=", entry_drc, " (unchanged)", monitor.getStatsInfo());
  return false;
}

namespace {

constexpr size_t kPreFinalCleanMicroWindowMaxCycles = 2;
constexpr size_t kFinalResidualMicroWindowMaxCycles = 4;

class DRAdaptiveWindowSchedule
{
 public:
  enum class Stage : int32_t
  {
    kSmall = 12,
    kLarge = 20,
    kAntiResonance = 16
  };

  int32_t size() const { return static_cast<int32_t>(_stage); }
  const char* transitionReason() const { return _reason; }

  DRIterParam buildIterParam(int32_t iter, const std::vector<DRIterParam>& normal_templates) const
  {
    if (iter == 1) {
      return normal_templates.at(0);
    }

    const auto first_large = std::ranges::find(normal_templates, static_cast<int32_t>(Stage::kLarge), &DRIterParam::get_size);
    const auto small_count = static_cast<size_t>(first_large - normal_templates.begin());
    const bool small = _stage == Stage::kSmall;
    if (small_count == 0 || (!small && first_large == normal_templates.end())) {
      throw std::logic_error("Missing detailed-routing window template");
    }
    const size_t small_index = std::min<size_t>(_small_post_init_passes + (small ? 1 : 0), small_count - 1);
    const size_t index = small ? small_index : std::min<size_t>(small_count + _large_passes_done + _anti_passes, normal_templates.size() - 1);
    DRIterParam param = normal_templates[index];
    for (size_t i = 0; i < index; ++i) {
      if (i <= small_index || i >= small_count) {
        param.retain_routing_effort(normal_templates[i]);
      }
    }

    const int32_t h = size() / 2;
    const std::array<std::pair<int32_t, int32_t>, 4> offsets{{{0, 0}, {h, h}, {h, 0}, {0, h}}};
    const int32_t phase = small ? _small_post_init_passes : (_stage == Stage::kLarge ? _large_passes_done % 4 : 2 + _anti_passes);
    const auto [ox, oy] = offsets.at(phase);
    return param.with_window(size(), ox, oy);
  }

  void syncForResumedIter(int32_t resumed_iter, int32_t resumed_drc)
  {
    *this = DRAdaptiveWindowSchedule{};
    _prev_drc = resumed_drc;
    _small_post_init_passes = std::clamp(resumed_iter - 2, 0, 4);
    if (_small_post_init_passes == 4) {
      enterLarge(resumed_drc);
      _large_passes_done = resumed_iter - 6;
    }
  }

  // Advance the adaptive window schedule; returning true hands off to final cleanup and repair.
  bool observe(int32_t iter, int32_t box_size, int32_t curr_drc, int32_t repair_limit)
  {
    if (box_size != size()) {
      throw std::logic_error("Unexpected detailed-routing window size");
    }
    _reason = "";
    const int32_t prev_drc = std::exchange(_prev_drc, curr_drc);
    if (iter == 1 || curr_drc == 0) {
      return false;
    }
    if (_stage == Stage::kSmall) {
      ++_small_post_init_passes;
      const bool stagnant = prev_drc - curr_drc < std::max<int32_t>(8, prev_drc / 4);
      if (_small_post_init_passes >= 2 && (stagnant || _small_post_init_passes >= 4)) {
        _reason = stagnant ? "small_stagnation" : "small_pass_limit";
        enterLarge(curr_drc);
      }
      return false;
    }
    if (_stage == Stage::kAntiResonance) {
      ++_anti_passes;
      if (_anti_entry_drc - curr_drc >= std::max<int32_t>(4, _anti_entry_drc / 12)) {
        _reason = "anti_resonance_progress";
        enterLarge(curr_drc);
        return false;
      }
      return _anti_passes >= 2;
    }

    ++_large_passes_done;
    _progress.observe(curr_drc, 12);
    if (curr_drc <= repair_limit) {
      _severe = {curr_drc, 0};
      return _large_passes_done >= 2 && (_progress.stagnant_iters >= 2 || (_large_passes_done >= 3 && _progress.stagnant_iters >= 1));
    }
    _severe.observe(curr_drc, 25);
    if (_large_passes_done < 2 || _severe.stagnant_iters < 2) {
      return false;
    }
    if (_anti_passes != 0) {
      return true;
    }
    _stage = Stage::kAntiResonance;
    _anti_entry_drc = curr_drc;
    _reason = "severe_stagnation";
    return false;
  }

 private:
  struct Progress
  {
    int32_t anchor_drc = 0;
    int32_t stagnant_iters = 0;

    void observe(int32_t drc, int32_t divisor)
    {
      if (anchor_drc - drc >= std::max<int32_t>(4, anchor_drc / divisor)) {
        anchor_drc = drc;
        stagnant_iters = 0;
      } else {
        ++stagnant_iters;
      }
    }
  };

  void enterLarge(int32_t drc)
  {
    _stage = Stage::kLarge;
    _progress = _severe = {drc, 0};
  }

  Stage _stage = Stage::kSmall;
  const char* _reason = "";
  int32_t _prev_drc = 0;
  int32_t _small_post_init_passes = 0;
  int32_t _large_passes_done = 0;
  Progress _progress;
  Progress _severe;
  int32_t _anti_entry_drc = 0;
  int32_t _anti_passes = 0;
};

// Store the optional modified net list in a sidecar file alongside dr_residual.ckpt.
void saveResidualCleanScope(const std::filesystem::path& directory, const std::vector<int32_t>& nets)
{
  const auto checkpoint = directory / "dr_residual.ckpt";
  const auto temp = directory / "dr_residual.nets.tmp";
  try {
    std::ofstream out(temp);
    out.exceptions(std::ios::failbit | std::ios::badbit);
    out << std::filesystem::file_size(checkpoint) << ' ' << std::filesystem::last_write_time(checkpoint).time_since_epoch().count() << ' ' << nets.size()
        << '\n';
    for (int32_t net : nets) {
      out << net << '\n';
    }
    out.close();
    std::filesystem::rename(temp, directory / "dr_residual.nets");
  } catch (const std::exception& error) {
    std::error_code ignored;
    std::filesystem::remove(temp, ignored);
    RTLOG.warn(Loc::current(), "Could not save post-repair clean scope: ", error.what());
  }
}

std::vector<int32_t> loadResidualCleanScope(const std::filesystem::path& directory, size_t net_count)
{
  const auto checkpoint = directory / "dr_residual.ckpt";
  std::ifstream in(directory / "dr_residual.nets");
  std::uintmax_t size = 0;
  std::filesystem::file_time_type::duration::rep stamp = 0;
  size_t count = 0;
  if (!(in >> size >> stamp >> count) || count > net_count || size != std::filesystem::file_size(checkpoint)
      || stamp != std::filesystem::last_write_time(checkpoint).time_since_epoch().count()) {
    RTLOG.warn(Loc::current(), "No matching net list for this residual checkpoint, skipping post-repair clean");
    return {};
  }
  std::vector<int32_t> nets(count);
  for (int32_t& net : nets) {
    if (!(in >> net) || net < 0 || static_cast<size_t>(net) >= net_count) {
      RTLOG.warn(Loc::current(), "Invalid residual net list, skipping post-repair clean");
      return {};
    }
  }
  return nets;
}

}  // namespace

bool DRRefinementImpl::routeOptimizedDRModel(DRModel& dr_model, std::vector<DRIterParam>& normal_params, std::vector<DRIterParam>& repair_params,
                                             const DRCheckpointOptions& checkpoints)
{
  DRCheckpointMetadata metadata;
  DRMiddleCheckpoint middle;
  if (checkpoints.resume_after != DRCheckpointStage::kNone) {
    metadata = RTInterface::loadDRCheckpoint(checkpoints.directory, checkpoints.resume_after, dr_model.get_curr_result(), &middle);
    dr_model.set_iter(metadata.iter);
    dr_model.set_initial_routing(metadata.initial_routing);
    dr_model.set_clean_multi_ap_active(metadata.clean_multi_ap_active);
    for (auto [net, pin] : metadata.unlocked_conflict_pins)
      dr_model.unlockConflictPin(net, pin);
  }
  std::vector<int32_t> residual_modified_nets;
  const bool replay_on = ecc::replay::enabled();
  const auto checkpoint = [&](DRCheckpointStage stage, DRMiddleCheckpoint* pass = nullptr) {
    const bool stop = checkpoints.stop_after == stage;
    if (checkpoints.directory.empty() || (!checkpoints.save_all && !stop)) {
      return false;
    }
    auto& result = dr_model.get_curr_result();
    metadata.iter = dr_model.get_iter();
    metadata.initial_routing = dr_model.get_initial_routing();
    metadata.clean_multi_ap_active = dr_model.get_clean_multi_ap_active();
    metadata.unlocked_conflict_pins = dr_model.get_unlocked_conflict_pins();
    metadata.full_route_violations_valid = result.get_full_violations_fresh();
    RTInterface::saveDRCheckpoint(checkpoints.directory, stage, result, metadata, pass);
    if (stage == DRCheckpointStage::kResidual && metadata.residual_verified_connectivity) {
      saveResidualCleanScope(checkpoints.directory, residual_modified_nets);
    }
    if (stop) {
      _router.uploadDRModel(dr_model);
    }
    return stop;
  };

  if (drCheckpointOrder(checkpoints.resume_after) < drCheckpointOrder(DRCheckpointStage::kIter)) {
    DRMiddleController middle_controller;
    DRDynamicRepairState dynamic_repair;
    std::vector<DRIterParam> normal_templates;
    std::ranges::remove_copy_if(normal_params, std::back_inserter(normal_templates), &DRIterParam::get_reroute_clean_box);
    if (normal_templates.empty()) {
      throw std::logic_error("Missing detailed-routing normal window parameters");
    }
    const auto clean = std::ranges::find_if(normal_params, &DRIterParam::get_reroute_clean_box);
    DRIterParam middle_clean_param = clean == normal_params.end() ? normal_params.front().with_window(6, 3, 3) : *clean;
    middle_clean_param.set_reroute_clean_box(true);
    middle_clean_param.set_filter_minimal_clean_nets();
    DRIterParam dynamic_repair_param = scaleRepairParam(repair_params.front().with_window(10, 0, 0), 1.5, 2.0, 2.0, 0.65);
    const size_t active_net_num = getActiveDRNetNum(dr_model);
    const int32_t early_handoff_repair_limit = getScaledRepairViolationLimit(active_net_num, 1500);
    DRAdaptiveWindowSchedule window_schedule;
    const int32_t log_count = static_cast<int32_t>(normal_params.size());
    const int32_t max_active_iters = static_cast<int32_t>(normal_templates.size());
    const int32_t resumed_iter = metadata.iter;
    const bool resume_before_clean = checkpoints.resume_after == DRCheckpointStage::kMiddleCleanBefore;
    const bool resume_after_clean = checkpoints.resume_after == DRCheckpointStage::kMiddleCleanAfter;
    int32_t first_iter = 1;
    if (checkpoints.resume_after != DRCheckpointStage::kNone) {
      dr_model.set_initial_routing(false);
      if (!dr_model.get_best_result().get_valid()) {
        _router.updateBestResult(dr_model);
      }
      const int32_t resumed_drc = _router.getRouteViolationNum(dr_model);
      if (checkpoints.resume_after == DRCheckpointStage::kIter1) {
        window_schedule.syncForResumedIter(1, resumed_drc);
        first_iter = _router.stopIteration(dr_model) ? max_active_iters + 1 : 2;
      } else {
        if (resumed_iter < 2 || resumed_iter > max_active_iters) {
          throw std::invalid_argument("Invalid MiddleClean checkpoint iteration");
        }
        first_iter = resumed_iter;
        const auto& summaries = RTDM.getDatabase().get_summary().iter_dr_summary_map;
        int32_t retained = std::numeric_limits<int32_t>::max();
        for (int32_t prior = 1; prior < resumed_iter; ++prior) {
          const auto summary = summaries.find(prior);
          if (summary == summaries.end()) {
            window_schedule.syncForResumedIter(resumed_iter, resumed_drc);
            break;
          }
          retained = std::min(retained, summary->second.total_violation_num);
          if (window_schedule.observe(prior, window_schedule.size(), retained, early_handoff_repair_limit)) {
            window_schedule.syncForResumedIter(resumed_iter, resumed_drc);
            break;
          }
        }
        if (resume_after_clean) {
          middle_controller.cleans = 1;
          middle_controller.cooldown = middle.cooldown;
          middle_controller.handled = std::move(middle.active);
        }
      }
    }
    int32_t last_sampled_iter = checkpoints.resume_after == DRCheckpointStage::kIter1 ? 1 : 0;
    for (int32_t iter = first_iter; iter <= max_active_iters; ++iter) {
      Monitor monitor;
      DRMiddleOutcome outcome;
      auto curr_param = window_schedule.buildIterParam(iter, normal_templates);
      if (resume_before_clean && iter == resumed_iter) {
        ensureFullRouteViolations(dr_model);
        outcome = runMiddleCleanStep(dr_model, iter, curr_param, middle_clean_param, middle_controller, std::move(middle), checkpoint,
                                     /*resuming=*/true);
      } else if (!resume_after_clean || iter != resumed_iter) {
        RTLOG.info(Loc::current(), "***** Begin iteration ", iter, "/", log_count, "(", RTUTIL.getPercentage(iter, log_count), ") *****");
        if (iter == 2) {
          RTLOG.info(Loc::current(), "Adaptive DR window: active iteration limit=", max_active_iters, " (clean templates excluded)");
        }
        if ((iter >= 5 || curr_param.get_size() >= 20) && !dr_model.get_clean_multi_ap_active()) {
          dr_model.set_clean_multi_ap_active(true);
          RTLOG.info(Loc::current(), "Activated full on-track multi-AP candidates at DR iter=", iter);
        }
        outcome = runMiddleAwareIteration(dr_model, iter, curr_param, middle_clean_param, middle_controller, checkpoint);
      }
      if (outcome.stopped) {
        return true;
      }
      if (replay_on && (iter == 1 || iter == 2 || iter == 4 || iter == 8)) {
        _router.captureReplay(dr_model, "detailed_route_iteration");
        last_sampled_iter = dr_model.get_iter();
      }

      RTLOG.info(Loc::current(), "***** End Iteration ", iter, "/", log_count, "(", RTUTIL.getPercentage(iter, log_count), ")", monitor.getStatsInfo(),
                 "*****");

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
      if (iter == 1 && checkpoint(DRCheckpointStage::kIter1)) {
        return true;
      }
      const int32_t violation_num = _router.getRouteViolationNum(dr_model);
      const bool should_exit = window_schedule.observe(iter, curr_param.get_size(), violation_num, early_handoff_repair_limit);
      if (window_schedule.size() != curr_param.get_size()) {
        RTLOG.info(Loc::current(), "Adaptive DR window: iter=", iter, " size=", curr_param.get_size(), "->", window_schedule.size(),
                   " reason=", window_schedule.transitionReason(), " drc=", violation_num);
      }
      if (should_exit) {
        RTLOG.info(Loc::current(), "Early-exiting stagnant fixed-grid DR at iter=", iter, " drc=", violation_num,
                   violation_num <= early_handoff_repair_limit ? " -> endgame repair" : " -> plateau cleanup");
        break;
      }
      if (_router.stopIteration(dr_model)) {
        break;
      }
    }
    if (checkpoints.stop_after == DRCheckpointStage::kMiddleCleanBefore || checkpoints.stop_after == DRCheckpointStage::kMiddleCleanAfter) {
      throw std::runtime_error("ECC_RT_STOP_AFTER requested a MiddleClean checkpoint, but no full MiddleClean ran");
    }
    if (replay_on && last_sampled_iter != dr_model.get_iter()) {
      _router.captureReplay(dr_model, "detailed_route_iteration");
    }
    _router.selectBestResult(dr_model);
    if (!dr_model.get_clean_multi_ap_active() && _router.getRouteViolationNum(dr_model) > 0) {
      dr_model.set_clean_multi_ap_active(true);
    }
    _router.printViolationBreakdown(dr_model, "Fixed-grid DR complete");
    if (checkpoint(DRCheckpointStage::kIter)) {
      return true;
    }
  }
  if (drCheckpointOrder(checkpoints.resume_after) < drCheckpointOrder(DRCheckpointStage::kPreRepair)) {
    runPreRepairClean(dr_model);
    metadata.pre_cleaned = false;
    _router.printViolationBreakdown(dr_model, "Pre-repair clean");
    repairViolation(dr_model, repair_params);
    _router.patchFinalMinArea(dr_model);
    _router.patchFinalSameNetSpacing(dr_model);
    const size_t pre_clean_raw_drc = dr_model.get_curr_result().get_route_violation_list().size();
    const int32_t pre_clean_micro_limit = getScaledRepairViolationLimit(getActiveDRNetNum(dr_model), DetailedRouter::kFinalRepairViolationLimit);
    if (pre_clean_raw_drc > 0 && pre_clean_micro_limit > 0 && pre_clean_raw_drc <= static_cast<size_t>(pre_clean_micro_limit)) {
      runResidualMicroWindowRepair(dr_model, kPreFinalCleanMicroWindowMaxCycles, "Pre-repair micro-window repair");
    }
    _router.printViolationBreakdown(dr_model, "Pre-repair complete");
    if (checkpoint(DRCheckpointStage::kPreRepair)) {
      return true;
    }
  }
  if (drCheckpointOrder(checkpoints.resume_after) < drCheckpointOrder(DRCheckpointStage::kFinalClean)) {
    metadata.clean_verified_connectivity = runFinalClean(dr_model);
    if (checkpoint(DRCheckpointStage::kFinalClean)) {
      return true;
    }
  }
  if (drCheckpointOrder(checkpoints.resume_after) < drCheckpointOrder(DRCheckpointStage::kResidual)) {
    metadata.residual_verified_connectivity
        = runResidualMicroWindowRepair(dr_model, kFinalResidualMicroWindowMaxCycles, kResidualMicroWindowLabel, &residual_modified_nets);
    if (!metadata.residual_verified_connectivity) {
      _router.printViolationBreakdown(dr_model, "Residual micro-window repair");
    }
    if (checkpoint(DRCheckpointStage::kResidual)) {
      return true;
    }
  } else if (metadata.residual_verified_connectivity) {
    residual_modified_nets = loadResidualCleanScope(checkpoints.directory, dr_model.get_dr_net_list().size());
  }
  if (metadata.residual_verified_connectivity) {
    runFinalClean(dr_model, &residual_modified_nets);
  }
  bool connected = metadata.clean_verified_connectivity || metadata.residual_verified_connectivity;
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
  // Best-result selection and final repairs may change the last sampled iteration.
  auto& summary = RTDM.getDatabase().get_summary();
  summary.dr_connectivity_checked = true;
  summary.committed_dr_iter = -1;
  if (connected) {
    _router.updateSummary(dr_model);
    summary.committed_dr_iter = dr_model.get_iter();
  }
  _router.reportDetourStat(dr_model, "DR final");
  if (replay_on) {
    _router.captureReplay(dr_model, "detailed_route_final");
  }
  dr_model.get_drc_cache().clear();
  _router.uploadDRModel(dr_model);
  return connected;
}

void DRRefinementImpl::repairViolation(DRModel& dr_model, std::vector<DRIterParam>& repair_iter_param_list)
{
  constexpr size_t kMaxBoxesPerRepairWave = 16;
  constexpr size_t kMaxViolationRepairWaves = 8;
  constexpr size_t kMaxViolationRepairBoxes = kMaxBoxesPerRepairWave * kMaxViolationRepairWaves;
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
    dr_model.unlockViolationPins();

    const auto& violations = model_result.get_route_violation_list();
    const auto physical_violations = deduplicatePhysicalViolations(violations);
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
      if (tiled || !scoped) {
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
        for (const auto& [net_idx, _] : results[k].get_net_own_result_map()) {
          edited_nets.insert(net_idx);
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
        if (region.isActiveNet(net_idx) && dr_model.isNetDisconnected(dr_model.get_dr_net_list()[net_idx], model_result)) {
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
      _router.patchFinalSameNetSpacing(dr_model, nullptr, &snapshot);
      return std::nullopt;
    };

    const auto packWindows = [&](const std::vector<PlanarRect>& windows) {
      const PlanarRect grid_bounds(0, 0, gcell_map.get_x_size() - 1, gcell_map.get_y_size() - 1);
      std::vector<PlanarRect> wave_bounds;
      wave_bounds.reserve(windows.size());
      for (const auto& window : windows) {
        wave_bounds.push_back(RTUTIL.getRegularRect(RTUTIL.getEnlargedRect(window, 2), grid_bounds));
      }
      return packDisjointRepairWaves(wave_bounds);
    };

    if (!box_plan.boxes.empty()) {
      const auto ranked_boxes = rankRepairBoxes(box_plan.boxes, violation_grid_rects, /*min_violations=*/0, kMaxViolationRepairBoxes);
      std::vector<PlanarRect> windows;
      windows.reserve(ranked_boxes.size());
      for (const auto& ranked_box : ranked_boxes) {
        windows.push_back(ranked_box.rect);
      }
      const auto waves = chunkDisjointRepairWaves(packWindows(windows), kMaxBoxesPerRepairWave, kMaxViolationRepairWaves);
      RTLOG.info(Loc::current(), "Ranked ", windows.size(), "/", box_plan.boxes.size(), " violation-centered boxes with ", box_plan.min_expand_used, "..",
                 box_plan.max_expand_used, " GCells expansion");
      DRPeelStagnationGuard wave_guard{2};
      for (size_t wave_idx = 0; wave_idx < waves.size(); ++wave_idx) {
        if (model_result.get_route_violation_list().empty() || wave_guard.exhausted()) {
          break;
        }
        const auto& sub_wave = waves[wave_idx];
        dr_model.unlockViolationPins();
        const auto wave_before_score = violationScore(model_result.get_route_violation_list());
        RepairSnapshot wave_snapshot(dr_model);
        auto wave_after_score = wave_before_score;
        bool connected = true;
        try {
          if (const auto disconnected = routeWave(windows, sub_wave, /*tiled=*/false, wave_snapshot)) {
            connected = false;
            RTLOG.info(Loc::current(), "Violation-centered wave ", wave_idx + 1, " disconnected net ", *disconnected);
          } else {
            wave_after_score = violationScore(model_result.get_route_violation_list());
          }
        } catch (...) {
          wave_snapshot.restore();
          throw;
        }
        const bool accepted = connected && wave_after_score < wave_before_score;
        if (accepted) {
          last_iter_improved = true;
          wave_guard.recordWin();
        } else {
          wave_snapshot.restore();
          wave_guard.recordReject();
        }
        RTLOG.info(Loc::current(), "Violation-centered wave ", wave_idx + 1, "/", waves.size(), " boxes=", sub_wave.size(), " accepted=", accepted,
                   " drc=", wave_before_score.second, "->", wave_after_score.second, " phys_drc=", wave_before_score.first, "->", wave_after_score.first);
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
      const size_t max_tiled_boxes = std::clamp<size_t>(tile_rects.size() / 20, kMaxBoxesPerRepairWave, 48);
      const auto tiles = buildResidualMicroWindows(tile_rects, gcell_map.get_x_size(), gcell_map.get_y_size(), tile_expand, tile_max_box, max_tiled_boxes);
      const auto waves = packWindows(tiles);
      DRPeelStagnationGuard tiled_guard{2};
      for (size_t wave_idx = 0; wave_idx < std::min(kMaxTiledRepairWaves, waves.size()) && !model_result.get_route_violation_list().empty(); ++wave_idx) {
        if (tiled_guard.exhausted()) {
          break;
        }
        const auto& wave = waves[wave_idx];
        dr_model.unlockViolationPins();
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
    _router.printSummary(dr_model, "Violation repair");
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
    if (i == 0 || (i == repair_iter_num - 1 && last_iter_improved)) {
      evacuateHotspotClusters(dr_model, repair_iter_param_list[i], i + 1);
      if (scoped && _router.getRouteViolationNum(dr_model) == 0) {
        ensureFullRouteViolations(dr_model);
      }
      origin_violation_num = _router.getRouteViolationNum(dr_model);
      if (origin_violation_num == 0) {
        break;
      }
    }
    DRIterParam wave_param;
    if (i == 0) {
      wave_param = scaleRepairParam(repair_iter_param_list[i], 1.5, 2.0, 2.0, 0.65);
    } else if (i == 1 && i + 1 < repair_iter_num) {
      wave_param = scaleRepairParam(repair_iter_param_list[i], 1.75, 2.5, 2.5, 0.60);
    } else {
      wave_param = scaleRepairParam(repair_iter_param_list[i], 2.0, 3.0, 3.0, 0.55);
    }
    run_iteration(wave_param, i + 1, i + 1 < repair_iter_num);
  }

  if (scoped && _router.getRouteViolationNum(dr_model) == 0) {
    ensureFullRouteViolations(dr_model);
  }
  const size_t residual_physical_drc = countPhysicalViolations(dr_model.get_curr_result().get_route_violation_list());
  if (last_expand_size <= kFocusedExpandSize || residual_physical_drc == 0 || residual_physical_drc > 64
      || (!any_iter_improved && last_expand_size < 2 * int64_t{kFocusedExpandSize})) {
    return;
  }

  const DRIterParam& last_param = repair_iter_param_list.back();
  auto focused_param = last_param.with_window(2 * kFocusedExpandSize, last_param.get_offset_x(), last_param.get_offset_y());
  focused_param = scaleRepairParam(focused_param, 1.5, 2.5, 2.5, 0.55);
  run_iteration(focused_param, repair_iter_num + 1, /*has_next_range=*/false);
}

}  // namespace irt

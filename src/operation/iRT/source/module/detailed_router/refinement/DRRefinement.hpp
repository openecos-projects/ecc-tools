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
#include <string>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <vector>

#include "DRBoxId.hpp"
#include "DRIterParam.hpp"
#include "LayerCoord.hpp"
#include "PlanarRect.hpp"
#include "Segment.hpp"
#include "Violation.hpp"
#include "refinement/RefinementToolkit.hpp"

namespace irt {

class DRBox;
class DRTask;
class Database;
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

std::string formatPhysicalViolationBreakdown(const std::vector<Violation>& violations, Database& database);

void restoreCleanupNet(DRModelResult& result, const DRModelResult& original, int32_t net_idx);

void mergeAdjacentRepairBoxes(std::vector<PlanarRect>& rects);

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

struct DRCleanSpanBounds
{
  int64_t wire, vias;
  int64_t minWireDbu() const { return wire; }
  int64_t minViaSteps() const { return vias; }
  bool isMinimal(int64_t wire_dbu, int64_t via_steps) const { return wire_dbu <= wire && via_steps <= vias; }
};

std::optional<DRCleanSpanBounds> taskLowerBound(const DRTask& task, int32_t bottom_layer, int32_t top_layer);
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

using DRMiddleBoxSet = std::set<DRBoxId, CmpDRBoxId>;
using DRMiddleRepairScope = DRMiddleBoxSet;

// Pass-local checkpoint state for MiddleClean resume.
struct DRMiddleCheckpoint
{
  DRMiddleProblems active;
  DRMiddleProblems stalled;
  DRMiddleBoxSet yielded_ids;
  int32_t cooldown = 0;
};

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

bool observeRepairProgress(DRProgressGuard& guard, DRBox& box, int completed_work, bool more_work);

}

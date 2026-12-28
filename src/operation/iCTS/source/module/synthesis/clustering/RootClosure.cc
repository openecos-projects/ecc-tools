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
 * @file RootClosure.cc
 * @brief Close the source net and propagate actual slew over cached FLUTE parasitics.
 */

#include <omp.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <boost/geometry.hpp>
#include <boost/geometry/index/rtree.hpp>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <exception>
#include <iterator>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <numbers>
#include <numeric>
#include <queue>
#include <set>
#include <sstream>
#include <tuple>
#include <unordered_map>
#include <utility>

#include "ClusterLevel.hh"
#include "ClusterTree.hh"
#include "FastSTAClockNetParasitic.hh"
#include "Logger.hh"
#include "io/Wrapper.hh"
#include "wire/ClockRouteSegmentRC.hh"

namespace icts::clustering {
namespace {

constexpr std::size_t kMinBranchFanout = 2U;

class ClosureTimingCache;

auto doubleBits(double value) -> std::uint64_t
{
  return std::bit_cast<std::uint64_t>(value);
}

// A trial owns only the nodes it appends or replaces. The frontier and all
// previously constructed levels remain immutable while trials run.
class ClosureNodes
{
 public:
  ClosureNodes(std::span<const ClusterNode> prefix, std::vector<ClusterNode> suffix, ClosureTimingCache* timing_cache)
      : _prefix(prefix), _suffix(std::move(suffix)), _timing_cache(timing_cache)
  {
  }

  auto operator[](std::size_t id) const -> const ClusterNode& { return id < _prefix.size() ? _prefix[id] : _suffix[id - _prefix.size()]; }

  auto fork(ClosureTimingCache* timing_cache) const -> ClosureNodes { return ClosureNodes(_prefix, _suffix, timing_cache); }

  auto containsPrefix(std::size_t id) const -> bool { return id < _prefix.size(); }
  auto timingCache() const -> ClosureTimingCache* { return _timing_cache; }
  auto edit(std::size_t id) -> ClusterNode& { return _suffix.at(id - _prefix.size()); }
  auto size() const -> std::size_t { return _prefix.size() + _suffix.size(); }
  auto resize(std::size_t size) -> void { _suffix.resize(size - _prefix.size()); }
  auto push_back(ClusterNode node) -> void { _suffix.push_back(std::move(node)); }
  auto takeSuffix(std::size_t begin) -> std::vector<ClusterNode>
  {
    auto first = _suffix.begin() + static_cast<std::ptrdiff_t>(begin - _prefix.size());
    std::vector<ClusterNode> result(std::make_move_iterator(first), std::make_move_iterator(_suffix.end()));
    resize(begin);
    return result;
  }

  auto appendSuffix(std::vector<ClusterNode> suffix) -> void
  {
    _suffix.insert(_suffix.end(), std::make_move_iterator(suffix.begin()), std::make_move_iterator(suffix.end()));
  }

 private:
  std::span<const ClusterNode> _prefix;
  std::vector<ClusterNode> _suffix;
  ClosureTimingCache* _timing_cache;
};

auto editNode(ClosureNodes& nodes, std::size_t id) -> ClusterNode&
{
  return nodes.edit(id);
}
auto editNode(std::vector<ClusterNode>& nodes, std::size_t id) -> ClusterNode&
{
  return nodes[id];
}

auto loadsOf(const auto& nodes, std::span<const std::size_t> children) -> std::vector<ClockLoad>
{
  std::vector<ClockLoad> loads;
  loads.reserve(children.size());
  for (const auto child : children) {
    loads.push_back(nodes[child].load);
  }
  return loads;
}

auto parentHeight(const auto& nodes, const LoadGroup& children) -> std::size_t
{
  return children.empty() ? 0U : 1U + nodes[std::ranges::max(children, {}, [&](auto child) { return nodes[child].height; })].height;
}

auto appendCluster(auto& nodes, PlacedCluster& cluster, std::span<const std::size_t> local_to_global) -> std::size_t
{
  for (auto& child : cluster.members) {
    const auto pulled = std::ranges::find(cluster.pulled_children, child, &PulledChild::member);
    child = local_to_global[child];
    if (pulled != cluster.pulled_children.end()) {
      ClusterNode copy{pulled->driver.load, nodes[child].children, std::move(pulled->driver), nodes[child].height, nodes[child].origin};
      child = nodes.size();
      nodes.push_back(std::move(copy));
    }
  }
  if (!cluster.driver) {
    return cluster.members.front();
  }
  const auto index = nodes.size();
  const auto load = cluster.driver->load;
  const auto height = parentHeight(nodes, cluster.members);
  nodes.push_back({load, std::move(cluster.members), std::move(cluster.driver), height});
  return index;
}

auto midpoint(const Point<int>& origin, const Point<int>& anchor) -> Point<int>
{
  return {std::midpoint(origin.get_x(), anchor.get_x()), std::midpoint(origin.get_y(), anchor.get_y())};
}

auto isLeafDriver(const auto& nodes, const ClusterNode& driver) -> bool
{
  return std::ranges::all_of(driver.children, [&](auto id) -> bool {
    const auto kind = nodes[id].load.kind;
    return kind == LoadKind::kSinkFF || kind == LoadKind::kSinkMacro;
  });
}

auto skew(const auto& window) -> double
{
  return window.arrival_max_ns - window.arrival_min_ns;
}

auto withinSkewBudget(const auto& current, const auto& candidate, double target_skew_ns) -> bool
{
  const auto delay_gain = std::max(0.0, current.arrival_max_ns - candidate.arrival_max_ns);
  return skew(candidate) <= std::max(skew(current), target_skew_ns) + delay_gain;
}

auto improvesAreaAndWire(double new_area, double new_wire, double old_area, double old_wire) -> bool
{
  return new_area <= old_area && new_wire <= old_wire && (new_area < old_area || new_wire < old_wire);
}

struct Visit
{
  std::size_t node;
  std::size_t depth;
  EdgeValues arrival;
  EdgeValues slew;
  EdgeValues worst_slew = slew;
  bool inverted = false;
};

auto accumulateLateArrival(const ClusterNode& node, const Visit& visit, ClusterSynthMetrics& metrics) -> void
{
  const auto late = node.load.lateWindow();
  metrics.weighted_arrival_sum_ns
      += (std::midpoint(visit.arrival.front(), visit.arrival.back()) + node.load.arrival_max_ns) * static_cast<double>(node.load.sink_weight);
  for (std::size_t edge = 0U; edge < visit.arrival.size(); ++edge) {
    const auto local = edge ^ static_cast<std::size_t>(visit.inverted);
    metrics.edge_arrival_min_ns[edge] = std::min(metrics.edge_arrival_min_ns[edge], visit.arrival[local] + late.min_ns[local]);
    metrics.edge_arrival_max_ns[edge] = std::max(metrics.edge_arrival_max_ns[edge], visit.arrival[local] + late.max_ns[local]);
    metrics.arrival_max_ns = std::max(metrics.arrival_max_ns, metrics.edge_arrival_max_ns[edge]);
  }
}

auto leaf(const ClusterNode& node, const Visit& visit, ClusterSynthMetrics& metrics) -> void
{
  metrics.arrival_min_ns = std::min(metrics.arrival_min_ns, std::ranges::min(visit.arrival) + node.load.arrival_min_ns);
  accumulateLateArrival(node, visit, metrics);
  metrics.depths[visit.node] = visit.depth;
  metrics.max_path_depth = std::max(metrics.max_path_depth, visit.depth + node.load.downstream_depth);
  metrics.max_generated_depth = std::max(metrics.max_generated_depth, visit.depth + node.load.downstream_generated_depth.value_or(node.load.downstream_depth));
  metrics.terminal_count += node.load.sink_weight;
}

auto driverLegal(const FastStaLibertyCell* cell, const DriverTiming& driver, double slew_limit, const ElectricalEdgeLimits& electrical = {}) -> bool
{
  const auto liberty = cell == nullptr ? std::nullopt : UsableElectricalLimit(cell->output_slew_limit_ns);
  return driver.acceptsSlew(electrical, std::min(slew_limit, liberty.value_or(slew_limit)));
}

auto needsSeparateEarlyTiming(const SourceTiming& source) -> bool
{
  return (source.early_slew_ns.has_value() && *source.early_slew_ns != source.slew_ns)
         || (source.liberty.has_value() && source.liberty->timing_arcs.size() > 1U);
}

auto sourceHopLegal(const ClusterSynthInput& input, const ClockLoad& load, double physical_cap_pf, double timing_cap_pf, double elmore_ns, std::size_t legs,
                    std::optional<double> full_track_cap_pf = std::nullopt) -> bool
{
  const auto& source = input.source;
  const auto branch_count = static_cast<double>(legs);
  const double planning_limit = LoadConstrainedCap(source.cap_limit_pf, source.electrical.cap_forced, std::span(&load, 1U));
  const double full_track_limit
      = LoadConstrainedCap(source.full_track_cap_limit_pf.value_or(source.cap_limit_pf), source.electrical.cap_forced, std::span(&load, 1U));
  if (std::max(physical_cap_pf, timing_cap_pf) * branch_count > planning_limit || (full_track_cap_pf && *full_track_cap_pf * branch_count > full_track_limit)) {
    return false;
  }
  const auto* cell = source.liberty ? &*source.liberty : nullptr;
  const auto check = [&](const EdgeValues& slew, FastStaAnalysisKind analysis) {
    const auto driver = cell != nullptr ? StageTimingModel::evaluateDriver(*cell, slew, timing_cap_pf * branch_count, analysis)
                                        : std::optional<DriverTiming>{{.slew_ns = slew}};
    return driver && driverLegal(cell, *driver, input.max_slew_ns, source.electrical.slew_ns)
           && load.acceptsSlew(StageTimingModel::evaluateChild(*driver, elmore_ns, load.receiver_cell).worst_slew_ns);
  };
  return check(source.slew_ns, FastStaAnalysisKind::kLate)
         && (!needsSeparateEarlyTiming(source) || check(source.early_slew_ns.value_or(source.slew_ns), FastStaAnalysisKind::kEarly));
}

auto priceStage(const DriverChoice& stage, const Visit& visit, FastStaAnalysisKind analysis) -> std::optional<DriverTiming>
{
  const auto& cell = stage.master->driver.liberty;
  auto timing = StageTimingModel::evaluateDriver(cell, visit.slew, stage.route.timing_load_pf, analysis);
  if (timing && visit.worst_slew != visit.slew) {
    const auto worst = StageTimingModel::evaluateDriver(cell, visit.worst_slew, stage.route.timing_load_pf, analysis);
    if (!worst) {
      return std::nullopt;
    }
    for (std::size_t edge = 0; edge < timing->worst_slew_ns.size(); ++edge) {
      timing->worst_slew_ns[edge] = std::max(timing->worst_slew_ns[edge], worst->worst_slew_ns[edge]);
    }
  }
  return timing;
}

auto enqueueLoads(const auto& nodes, std::span<const std::size_t> children, const NetParasitics& route, const Visit& driver_visit, const DriverTiming& timing,
                  const FastStaLibertyCell* cell, std::vector<Visit>& order) -> bool
{
  for (std::size_t index = 0U; index < children.size(); ++index) {
    const auto id = children[index];
    const auto& child = nodes[id];
    const auto* receiver = child.load.receiver_cell;
    const auto point = StageTimingModel::evaluateChild(timing, route.elmore_ns[index], receiver);
    if (!child.load.acceptsSlew(point.worst_slew_ns)) {
      return false;
    }
    EdgeValues arrival{};
    const bool invert = cell != nullptr && cell->timing_arc.negative_unate;
    for (std::size_t edge = 0U; edge < arrival.size(); ++edge) {
      arrival[edge] = driver_visit.arrival[invert ? 1U - edge : edge] + point.delay_ns[edge];
    }
    order.push_back({id, driver_visit.depth, arrival, point.slew_ns, point.worst_slew_ns, driver_visit.inverted != invert});
  }
  return true;
}

enum class StageRejection : std::uint8_t
{
  kNone,
  kModel,
  kDriverSlew,
  kChildSlew,
};

using SlewBits = std::array<std::uint64_t, 4U>;

struct StageEvaluation
{
  SlewBits slew{};
  StageRejection rejection = StageRejection::kModel;
  ChildTiming first_child;
  std::vector<ChildTiming> remaining_children;
  bool valid = false;
};

// Across trials, an immutable node with the same incoming slew has the
// same driver and receiver checks. Keep early and late results separate.
// Replay arrivals and reductions in their original breadth-first order:
// adding a pre-summed subtree would change floating-point rounding.
class ClosureTimingCache
{
 public:
  explicit ClosureTimingCache(std::size_t immutable_count, const LoadGroup* geometry = nullptr) : _immutable_count(immutable_count), _geometry(geometry) {}

  auto slot(std::size_t id, FastStaAnalysisKind analysis, const SlewBits& slew) -> StageEvaluation*
  {
    if (_geometry != nullptr) {
      if (id >= _geometry->size()) {
        return nullptr;
      }
      id = (*_geometry)[id];
    }
    if (id >= _immutable_count) {
      return nullptr;
    }
    auto& stages = _stages[analysis == FastStaAnalysisKind::kEarly ? 1U : 0U];
    const auto page = id / kStagesPerPage;
    if (page >= stages.size()) {
      stages.resize(page + 1U);
    }
    if (!stages[page]) {
      stages[page] = std::make_unique<StagePage>();
    }
    auto& stage = (*stages[page])[id % kStagesPerPage];
    if (_geometry != nullptr && stage.current.valid && stage.current.slew != slew) {
      // A compaction trial can perturb a waveform and then return to its
      // retained value. Keep both evaluations for unchanged route geometry.
      if (!stage.previous) {
        stage.previous = std::make_unique<StageEvaluation>();
      }
      std::swap(stage.current, *stage.previous);
    }
    return &stage.current;
  }

  auto driverTiming(const DriverChoice& driver, const Visit& visit, FastStaAnalysisKind analysis) -> std::optional<DriverTiming>
  {
    if (_geometry == nullptr) {
      return priceStage(driver, visit, analysis);
    }
    // Distinct placements and trial node IDs can share an electrical
    // response. Keep the key exact and bound the scratch retained per tree.
    const DriverKey key{driver.master,
                        doubleBits(driver.route.timing_load_pf),
                        {doubleBits(visit.slew[0]), doubleBits(visit.slew[1]), doubleBits(visit.worst_slew[0]), doubleBits(visit.worst_slew[1])},
                        analysis};
    if (_driver_responses.empty()) {
      _driver_responses.resize(4096U);
    }
    std::size_t hash = std::hash<const MasterTiming*>{}(key.master);
    const auto combine = [&](std::uint64_t value) { hash ^= std::hash<std::uint64_t>{}(value) + (hash << 6U) + (hash >> 2U); };
    combine(key.load);
    for (const auto slew : key.slew) {
      combine(slew);
    }
    combine(static_cast<std::uint64_t>(analysis));
    auto& entry = _driver_responses[hash % _driver_responses.size()];
    if (entry.first != key) {
      entry = {key, priceStage(driver, visit, analysis)};
    }
    return entry.second;
  }

  void commit(std::size_t count) { _immutable_count = count; }

  std::vector<Visit> order;

 private:
  struct DriverKey
  {
    const MasterTiming* master = nullptr;
    std::uint64_t load = 0U;
    SlewBits slew{};
    FastStaAnalysisKind analysis = FastStaAnalysisKind::kLate;

    auto operator==(const DriverKey&) const -> bool = default;
  };

  std::vector<std::pair<DriverKey, std::optional<DriverTiming>>> _driver_responses;
  static constexpr std::size_t kStagesPerPage = 64U;
  struct StageSlot
  {
    StageEvaluation current;
    std::unique_ptr<StageEvaluation> previous;
  };
  using StagePage = std::array<StageSlot, kStagesPerPage>;
  std::size_t _immutable_count;
  const LoadGroup* _geometry;
  std::array<std::vector<std::unique_ptr<StagePage>>, 2U> _stages;
};

auto enqueueStage(const ClusterSynthInput& input, const auto& nodes, const ClusterNode& node, const Visit& visit, FastStaAnalysisKind analysis,
                  std::vector<Visit>& order, ClosureTimingCache* cache) -> StageRejection
{
  const SlewBits slew{doubleBits(visit.slew[0]), doubleBits(visit.slew[1]), doubleBits(visit.worst_slew[0]), doubleBits(visit.worst_slew[1])};
  auto* entry = cache != nullptr ? cache->slot(visit.node, analysis, slew) : nullptr;
  const auto& cell = node.driver->master->driver.liberty;
  if (entry == nullptr) {
    const auto driver = cache != nullptr ? cache->driverTiming(*node.driver, visit, analysis) : priceStage(*node.driver, visit, analysis);
    if (!driver) {
      return StageRejection::kModel;
    }
    if (!driverLegal(&cell, *driver, input.max_slew_ns, node.driver->master->driver.output_limits.slew_ns)) {
      return StageRejection::kDriverSlew;
    }
    return enqueueLoads(nodes, node.children, node.driver->route, visit, *driver, &cell, order) ? StageRejection::kNone : StageRejection::kChildSlew;
  }
  const auto& prior = entry->slew;
  const auto waveform_change = (prior[0] ^ slew[0]) | (prior[1] ^ slew[1]) | (prior[2] ^ slew[2]) | (prior[3] ^ slew[3]);
  if (!entry->valid || waveform_change != 0U) {
    entry->valid = true;
    entry->slew = slew;
    entry->remaining_children.clear();
    const auto driver = cache->driverTiming(*node.driver, visit, analysis);
    if (!driver) {
      return entry->rejection = StageRejection::kModel;
    }
    if (!driverLegal(&cell, *driver, input.max_slew_ns, node.driver->master->driver.output_limits.slew_ns)) {
      return entry->rejection = StageRejection::kDriverSlew;
    }
    for (std::size_t index = 0U; index < node.children.size(); ++index) {
      const auto& load = nodes[node.children[index]].load;
      const auto point = StageTimingModel::evaluateChild(*driver, node.driver->route.elmore_ns[index], load.receiver_cell);
      if (!load.acceptsSlew(point.worst_slew_ns)) {
        return entry->rejection = StageRejection::kChildSlew;
      }
      if (index == 0U) {
        entry->first_child = point;
      } else {
        entry->remaining_children.push_back(point);
      }
    }
    entry->rejection = StageRejection::kNone;
  }
  if (entry->rejection != StageRejection::kNone) {
    return entry->rejection;
  }
  const auto invert = static_cast<std::size_t>(cell.timing_arc.negative_unate);
  const auto children = std::span(node.children);
  for (std::size_t index = 0U; index < children.size(); ++index) {
    const auto& point = index == 0U ? entry->first_child : entry->remaining_children[index - 1U];
    const EdgeValues arrival{visit.arrival[invert] + point.delay_ns[0], visit.arrival[1U - invert] + point.delay_ns[1]};
    order.push_back({children[index], visit.depth, arrival, point.slew_ns, point.worst_slew_ns, visit.inverted != (invert != 0U)});
  }
  return StageRejection::kNone;
}

struct ClosureVisits
{
  std::vector<Visit> late;
  std::vector<Visit> early;
  double source_wire = 0.0;
};

struct ClosureReplay
{
  const ClosureVisits& baseline;
  const LoadGroup& late_index;
  const LoadGroup& early_index;
  std::size_t trial_start;

  auto enqueue(const ClusterNode& node, const Visit& visit, FastStaAnalysisKind analysis, std::vector<Visit>& order) const -> bool
  {
    if (visit.node >= trial_start || node.children.empty()) {
      return false;
    }
    const auto& prior = analysis == FastStaAnalysisKind::kEarly ? baseline.early : baseline.late;
    const auto& indices = analysis == FastStaAnalysisKind::kEarly ? early_index : late_index;
    const auto parent = indices[visit.node];
    if (parent >= prior.size()) {
      return false;
    }
    const auto& before = prior[parent];
    if (before.node != visit.node || before.arrival != visit.arrival || before.slew != visit.slew || before.worst_slew != visit.worst_slew) {
      return false;
    }
    // The stage and its immutable descendants received the same input
    // waveform. Keep the original state and the new traversal depth.
    for (const auto child_id : node.children) {
      auto child = prior[indices[child_id]];
      child.depth = visit.depth;
      order.push_back(child);
    }
    return true;
  }
};

auto close(const ClusterSynthInput& input, const RouteEstimator& routing, const auto& nodes, const LoadGroup& roots,
           DirectClosureRejections* rejections = nullptr, std::optional<std::size_t>* failed_stage = nullptr, ClosureTimingCache* timing_cache = nullptr,
           ClosureVisits* visits = nullptr, const NetParasitics* source_route = nullptr, const ClosureReplay* replay = nullptr)
    -> std::optional<ClusterSynthMetrics>
{
  if constexpr (requires { nodes.timingCache(); }) {
    timing_cache = nodes.timingCache();
  }
  const auto reject = [&](std::size_t DirectClosureRejections::* reason) -> std::optional<ClusterSynthMetrics> {
    if (rejections != nullptr) {
      ++(rejections->*reason);
    }
    return std::nullopt;
  };
  const auto reject_stage = [&](StageRejection reason, std::size_t id) -> std::optional<ClusterSynthMetrics> {
    if (reason == StageRejection::kModel) {
      return reject(&DirectClosureRejections::driver_model);
    }
    if (failed_stage != nullptr) {
      *failed_stage = id;
    }
    return reason == StageRejection::kDriverSlew ? reject(&DirectClosureRejections::driver_slew) : reject(&DirectClosureRejections::child_slew);
  };
  if (roots.size() > EffectiveRootMaxFanout(input)) {
    return reject(&DirectClosureRejections::fanout);
  }
  std::vector<ClockLoad> root_loads;
  root_loads.reserve(roots.size());
  for (const auto id : roots) {
    if (nodes[id].load.polarity != input.source.polarity) {
      return reject(&DirectClosureRejections::polarity);
    }
    root_loads.push_back(nodes[id].load);
  }
  const auto measured = source_route == nullptr ? routing.measure(input.source.point, root_loads, input.source.pin_layers) : std::nullopt;
  const auto* route = source_route != nullptr ? source_route : measured ? &*measured : nullptr;
  if (route == nullptr) {
    return reject(&DirectClosureRejections::route);
  }
  const auto planning_cap = LoadConstrainedCap(input.source.cap_limit_pf, input.source.electrical.cap_forced, root_loads);
  const auto full_track_cap
      = LoadConstrainedCap(input.source.full_track_cap_limit_pf.value_or(input.source.cap_limit_pf), input.source.electrical.cap_forced, root_loads);
  if (std::max(route->physical_load_pf, route->timing_load_pf) > planning_cap || route->fullTrackLoadPf() > full_track_cap) {
    return reject(&DirectClosureRejections::cap);
  }
  if ((routing.hasPinAccessObstructions() || routing.hasTrackPromotion()) && routing.hasSpatialCoupling()
      && std::ranges::any_of(root_loads, [](const auto& load) { return load.kind == LoadKind::kBuiltBuffer; })
      && RouteEstimator::projectedDriverLoadPf(*route, full_track_cap, true, false, input.source.default_port_cap_budget) > full_track_cap) {
    if (rejections != nullptr) {
      ++rejections->projected_cap;
    }
    return reject(&DirectClosureRejections::cap);
  }
  const Visit source{0U, 0U, {}, input.source.slew_ns};
  const auto* cell = input.source.liberty ? &*input.source.liberty : nullptr;
  bool run_early = needsSeparateEarlyTiming(input.source);
  const auto root_driver = cell != nullptr ? StageTimingModel::evaluateDriver(*cell, source.slew, route->timing_load_pf, FastStaAnalysisKind::kLate)
                                           : std::optional<DriverTiming>{{.slew_ns = source.slew}};
  if (!root_driver) {
    return reject(&DirectClosureRejections::driver_model);
  }
  if (!driverLegal(cell, *root_driver, input.max_slew_ns, input.source.electrical.slew_ns)) {
    return reject(&DirectClosureRejections::driver_slew);
  }

  ClusterSynthMetrics metrics;
  metrics.arrival_min_ns = std::numeric_limits<double>::infinity();
  metrics.arrival_max_ns = -metrics.arrival_min_ns;
  if (cell != nullptr) {
    metrics.source_cell_delay_min_ns = std::ranges::min(root_driver->delay_ns);
    metrics.source_cell_delay_max_ns = std::ranges::max(root_driver->delay_ns);
    metrics.source_cell_late_delay_ns = root_driver->delay_ns;
    metrics.source_inverts = cell->timing_arc.negative_unate;
    if (const auto unloaded = StageTimingModel::evaluateDriver(*cell, source.slew, 0.0, FastStaAnalysisKind::kLate)) {
      metrics.intrinsic_source_delay_ns = std::max(0.0, std::ranges::max(unloaded->delay_ns));
    }
  }
  metrics.routed_wirelength_um = route->wirelength_um;
  metrics.source_wirelength_um = route->wirelength_um;
  metrics.source_full_track_load_pf = route->fullTrackLoadPf();
  if (visits != nullptr) {
    visits->source_wire = route->wirelength_um;
  }
  metrics.checked_net_count = 1U;
  std::vector<Visit> local_order;
  auto& order = visits != nullptr ? visits->late : timing_cache != nullptr ? timing_cache->order : local_order;
  order.clear();
  if (!enqueueLoads(nodes, roots, *route, source, *root_driver, cell, order)) {
    return reject(&DirectClosureRejections::child_slew);
  }
  for (std::size_t index = 0U; index < order.size(); ++index) {
    auto visit = order[index];
    const auto& node = nodes[visit.node];
    if (!node.driver) {
      if (metrics.depths.empty()) {
        metrics.depths.resize(input.loads.size());
      }
      leaf(node, visit, metrics);
      continue;
    }
    const auto& driver_cell = node.driver->master->driver.liberty;
    run_early |= driver_cell.timing_arcs.size() > 1U;
    const auto& branch = node.driver->route;
    ++visit.depth;
    if (replay == nullptr || !replay->enqueue(node, visit, FastStaAnalysisKind::kLate, order)) {
      if (const auto reason = enqueueStage(input, nodes, node, visit, FastStaAnalysisKind::kLate, order, timing_cache); reason != StageRejection::kNone) {
        return reject_stage(reason, visit.node);
      }
    }
    const bool is_leaf = std::ranges::none_of(node.children, [&](auto id) -> bool { return nodes[id].driver.has_value(); });
    (is_leaf ? metrics.leaf_fanouts : metrics.internal_fanouts).push_back(node.children.size());
    metrics.routed_wirelength_um += branch.wirelength_um;
    metrics.buffer_area_um2 += driver_cell.area_um2;
    // There is one charge event per cycle on each toggling clock net.
    metrics.switching_energy_pj += branch.physical_load_pf * driver_cell.voltage_v * driver_cell.voltage_v;
    ++metrics.checked_net_count;
  }
  metrics.depths.resize(input.loads.size());
  if (visits != nullptr) {
    visits->early.clear();
  }
  if (run_early) {
    const Visit early_source{0U, 0U, {}, input.source.early_slew_ns.value_or(source.slew)};
    const auto early_root = cell != nullptr ? StageTimingModel::evaluateDriver(*cell, early_source.slew, route->timing_load_pf, FastStaAnalysisKind::kEarly)
                                            : std::optional<DriverTiming>{{.slew_ns = early_source.slew}};
    if (!early_root) {
      return reject(&DirectClosureRejections::driver_model);
    }
    if (!driverLegal(cell, *early_root, input.max_slew_ns, input.source.electrical.slew_ns)) {
      return reject(&DirectClosureRejections::driver_slew);
    }
    if (cell != nullptr) {
      metrics.source_cell_delay_min_ns = std::ranges::min(early_root->delay_ns);
    }
    metrics.arrival_min_ns = std::numeric_limits<double>::infinity();
    auto& early_order = visits != nullptr ? visits->early : order;
    early_order.clear();
    if (!enqueueLoads(nodes, roots, *route, early_source, *early_root, cell, early_order)) {
      return reject(&DirectClosureRejections::child_slew);
    }
    for (std::size_t index = 0U; index < early_order.size(); ++index) {
      const auto visit = early_order[index];
      const auto& node = nodes[visit.node];
      if (!node.driver) {
        metrics.arrival_min_ns = std::min(metrics.arrival_min_ns, std::ranges::min(visit.arrival) + node.load.arrival_min_ns);
        continue;
      }
      if (replay == nullptr || !replay->enqueue(node, visit, FastStaAnalysisKind::kEarly, early_order)) {
        if (const auto reason = enqueueStage(input, nodes, node, visit, FastStaAnalysisKind::kEarly, early_order, timing_cache);
            reason != StageRejection::kNone) {
          return reject_stage(reason, visit.node);
        }
      }
    }
  }
  return metrics;
}

using RootOrigins = std::unordered_map<std::size_t, std::size_t>;

auto originOf(const RootOrigins& origins, std::size_t id) -> std::size_t
{
  const auto entry = origins.find(id);
  return entry == origins.end() ? id : entry->second;
}

// Trial nodes are append-only. Rebuild the path to the source with fresh
// routes and receiver capacitances, and publish only a fully closed trial.
auto repairClosure(const ClusterSynthInput& input, const RouteEstimator& routing, const DriverPlacement& placement, const StageTimingModel& timing,
                   ClosureNodes& nodes, LoadGroup& roots, std::size_t failed_stage, RootOrigins* origins, std::size_t remaining_stages,
                   std::size_t* remaining_trials) -> std::optional<ClusterSynthMetrics>
{
  if (remaining_stages == 0U) {
    return std::nullopt;
  }
  LoadGroup path;
  const auto find_path = [&](const auto& self, std::size_t id) -> bool {
    path.push_back(id);
    if (id == failed_stage || std::ranges::any_of(nodes[id].children, [&](auto child) { return self(self, child); })) {
      return true;
    }
    path.pop_back();
    return false;
  };
  const auto root = std::ranges::find_if(roots, [&](auto id) { return find_path(find_path, id); });
  if (root == roots.end()) {
    return std::nullopt;
  }
  const auto old_driver = *nodes[failed_stage].driver;
  std::vector<const MasterTiming*> larger;
  for (const auto& master : timing.masters()) {
    if (master.driver.liberty.area_um2 > old_driver.master->driver.liberty.area_um2
        && master.driver.liberty.timing_arc.negative_unate == old_driver.master->driver.liberty.timing_arc.negative_unate) {
      larger.push_back(&master);
    }
  }
  std::ranges::stable_sort(larger, {}, [](const auto* master) { return master->driver.liberty.area_um2; });
  const auto before = nodes.size();
  for (const auto* master : larger) {
    if (remaining_trials != nullptr && *remaining_trials == 0U) {
      break;
    }
    auto replacement = nodes[failed_stage];
    auto driver = placement.recertifyAt(*replacement.driver, *master, loadsOf(nodes, replacement.children));
    if (!driver) {
      continue;
    }
    replacement.load = driver->load;
    replacement.driver = std::move(driver);
    auto new_id = nodes.size();
    nodes.push_back(std::move(replacement));
    bool legal = true;
    for (std::size_t i = path.size() - 1U; i > 0U; --i) {
      auto parent = nodes[path[i - 1U]];
      *std::ranges::find(parent.children, path[i]) = new_id;
      auto parent_driver = placement.recertifyAt(*parent.driver, *parent.driver->master, loadsOf(nodes, parent.children));
      if (!parent_driver) {
        legal = false;
        break;
      }
      parent.load = parent_driver->load;
      parent.driver = std::move(parent_driver);
      new_id = nodes.size();
      nodes.push_back(std::move(parent));
    }
    if (legal) {
      auto repaired_roots = roots;
      repaired_roots[static_cast<std::size_t>(root - roots.begin())] = new_id;
      std::optional<std::size_t> next_failure;
      if (remaining_trials != nullptr) {
        --*remaining_trials;
      }
      auto metrics = close(input, routing, nodes, repaired_roots, nullptr, &next_failure);
      // Prefer finishing the repair at the same stage. A different failing
      // stage can require a second upsize on the repaired, copy-on-write tree.
      if (!metrics && remaining_stages > 1U && next_failure && *next_failure != before) {
        metrics = repairClosure(input, routing, placement, timing, nodes, repaired_roots, *next_failure, nullptr, remaining_stages - 1U, remaining_trials);
      }
      if (metrics) {
        if (origins != nullptr) {
          origins->emplace(repaired_roots[static_cast<std::size_t>(root - roots.begin())], originOf(*origins, *root));
        }
        roots = std::move(repaired_roots);
        return metrics;
      }
    }
    nodes.resize(before);
  }
  return std::nullopt;
}

struct EntranceCloseAttempt
{
  DirectClosureRejections rejections;
  std::optional<std::size_t> failed_stage;
};

auto closeWithRepair(const ClusterSynthInput& input, const RouteEstimator& routing, const DriverPlacement& placement, const StageTimingModel& timing,
                     ClosureNodes& nodes, LoadGroup& roots, DirectClosureRejections* rejections = nullptr, RootOrigins* origins = nullptr,
                     EntranceCloseAttempt* attempt = nullptr) -> std::optional<ClusterSynthMetrics>
{
  std::optional<std::size_t> failed_stage;
  if (attempt != nullptr) {
    *attempt = {};
    rejections = &attempt->rejections;
  }
  auto metrics = close(input, routing, nodes, roots, rejections, &failed_stage);
  if (attempt != nullptr) {
    attempt->failed_stage = failed_stage;
  }
  if (metrics || !failed_stage) {
    return metrics;
  }
  std::size_t remaining_trials = 16U;
  return repairClosure(input, routing, placement, timing, nodes, roots, *failed_stage, origins, attempt != nullptr ? 4U : 1U,
                       attempt != nullptr ? &remaining_trials : nullptr);
}

auto rootsWithPolarity(std::span<const ClusterNode> nodes, const LoadGroup& frontier, Polarity polarity) -> LoadGroup
{
  LoadGroup ids;
  ids.reserve(frontier.size());
  std::ranges::copy_if(frontier, std::back_inserter(ids), [&](auto id) -> bool { return nodes[id].load.polarity == polarity; });
  return ids;
}

auto splitRoots(const ClusterSynthInput& input, const RouteEstimator& routing, const DriverPlacement& placement, const StageTimingModel& timing,
                std::vector<ClusterNode>& nodes, const LoadGroup& frontier, bool direct_legal, bool phase_correction_only, AssignmentWork& work) -> LoadGroup
{
  LoadGroup roots;
  const bool same_phase = std::ranges::all_of(frontier, [&](auto id) -> bool { return nodes[id].load.polarity == nodes[frontier.front()].load.polarity; });
  for (const auto polarity : {Polarity::kNonInverted, Polarity::kInverted}) {
    const auto ids = rootsWithPolarity(nodes, frontier, polarity);
    if (ids.empty()) {
      continue;
    }
    if (phase_correction_only && polarity == input.source.polarity) {
      roots.insert(roots.end(), ids.begin(), ids.end());
      continue;
    }
    const std::size_t minimum = direct_legal && same_phase && ids.size() >= 4U ? 2U : 1U;
    const ClusterLevelOptions options{input.max_fanout, input.source.polarity, minimum};
    const ClusterHuddler huddler(nodes, ids, timing, routing, input.minimum_route_pitch_dbu);
    auto groups = BuildClusterLevel(loadsOf(nodes, ids), timing, routing, placement, options, work, &huddler);
    if (!groups) {
      return {};
    }
    for (auto& cluster : *groups) {
      roots.push_back(AppendCluster(nodes, cluster, ids));
    }
  }
  return roots;
}

auto countHubs(std::span<const PlacedCluster> groups) -> std::size_t
{
  return static_cast<std::size_t>(std::ranges::count_if(groups, [](const PlacedCluster& cluster) -> bool { return cluster.driver.has_value(); }));
}

auto hasBranchDriver(const PlacedCluster& group) -> bool
{
  return group.driver.has_value() && group.members.size() >= kMinBranchFanout;
}

auto tryLevelClosures(const ClusterSynthInput& input, const RouteEstimator& routing, const DriverPlacement& placement, const StageTimingModel& timing,
                      std::vector<ClusterNode>& nodes, const LoadGroup& frontier, const TreeLevel& level, std::size_t group_count, std::size_t base_hubs,
                      AssignmentWork& work, const auto& price) -> void
{
  const std::size_t fanout = EffectiveRootMaxFanout(input);
  const auto phase = input.source.polarity == Polarity::kInverted ? 1U : 0U;
  const auto& same = level.cohorts[phase];
  const auto& inverted = level.cohorts[1U - phase];
  const auto& inverted_groups = level.clusters[1U - phase];
  if (same.size() < kMinBranchFanout) {
    return;
  }
  const auto deferred_count = frontier.size() - same.size() - inverted.size();
  const auto other_roots = inverted_groups.size() + deferred_count;
  const bool wide = !CanCloseFrontier(frontier.size(), fanout);
  const auto l1_count = fanout > other_roots ? fanout - other_roots : 0U;
  const auto l2_count = kMinBranchFanout * l1_count;
  if (wide && (l1_count == 0U || group_count >= l2_count || l2_count > same.size() / kMinBranchFanout)) {
    return;
  }
  LoadGroup deferred;
  if (deferred_count != 0U) {
    deferred.reserve(deferred_count);
    std::vector<bool> grouped(nodes.size(), false);
    for (const auto& cohort : level.cohorts) {
      for (const auto id : cohort) {
        grouped[id] = true;
      }
    }
    for (const auto id : frontier) {
      if (!grouped[id]) {
        deferred.push_back(id);
      }
    }
  }

  const auto append_other_roots = [&](LoadGroup& roots) -> void {
    for (auto cluster : inverted_groups) {
      roots.push_back(AppendCluster(nodes, cluster, inverted));
    }
    roots.insert(roots.end(), deferred.begin(), deferred.end());
  };
  if (wide) {
    const auto before = nodes.size();
    DriverAnchorPullStats pulls;
    const auto build_stage = [&](const LoadGroup& children, std::size_t count) -> LoadGroup {
      const ClusterHuddler huddler(nodes, children, timing, routing, input.minimum_route_pitch_dbu);
      auto groups = BuildClusterLevel(loadsOf(nodes, children), timing, routing, placement, {input.max_fanout, input.source.polarity, count}, work, &huddler);
      if (!groups || groups->size() != count || !std::ranges::all_of(*groups, hasBranchDriver)) {
        return {};
      }
      LoadGroup parents;
      parents.reserve(count);
      for (auto& cluster : *groups) {
        const auto id = AppendCluster(nodes, cluster, children);
        PullDriverAnchors(routing, placement, nodes, id, pulls, true, input.target_skew_ns);
        parents.push_back(id);
      }
      return parents;
    };
    const auto hubs = build_stage(same, l2_count);
    auto roots = hubs.empty() ? LoadGroup{} : build_stage(hubs, l1_count);
    if (roots.empty()) {
      CTSLOG.info(Loc::current(), "UnifiedCluster wide closure trial: root=", input.root_net->get_name(), ", frontier=", frontier.size(), ", l2=", l2_count,
                  ", roots=", fanout, ", result=", hubs.empty() ? "l2_partition" : "l1_partition");
      nodes.resize(before);
      return;
    }
    const auto first_other = nodes.size();
    append_other_roots(roots);
    for (const auto id : roots) {
      if (id >= first_other) {
        PullDriverAnchors(routing, placement, nodes, id, pulls, true, input.target_skew_ns);
      }
    }
    price(std::move(roots), "direct_wide", 0U, pulls, l2_count);
    return;
  }
  const auto try_dissolutions = [&](std::span<const PlacedCluster> same_groups) -> void {
    const auto roots_before = same_groups.size() + inverted_groups.size() + deferred.size();
    const auto hubs_before = countHubs(same_groups) + countHubs(inverted_groups);
    const auto dissolve = [&](std::span<const std::size_t> groups) -> void {
      const auto hubs_after = hubs_before - groups.size();
      if (hubs_after >= base_hubs) {
        return;
      }
      LoadGroup roots;
      roots.reserve(fanout);
      for (std::size_t i = 0U; i < same_groups.size(); ++i) {
        auto cluster = same_groups[i];
        if (std::ranges::find(groups, i) != groups.end()) {
          for (const auto member : cluster.members) {
            roots.push_back(same[member]);
          }
        } else {
          roots.push_back(AppendCluster(nodes, cluster, same));
        }
      }
      append_other_roots(roots);
      price(std::move(roots), "mixed_dissolve", hubs_after);
    };

    std::vector<std::pair<double, std::size_t>> order;
    order.reserve(same_groups.size());
    for (std::size_t i = 0U; i < same_groups.size(); ++i) {
      const auto& cluster = same_groups[i];
      if (cluster.driver && cluster.members.size() >= kMinBranchFanout && roots_before - 1U + cluster.members.size() <= fanout) {
        dissolve(std::span(&i, 1U));
        order.emplace_back(-cluster.driver->load.arrival_max_ns, i);
      }
    }
    std::ranges::sort(order);
    LoadGroup dissolved;
    dissolved.reserve(order.size());
    auto current_roots = roots_before;
    for (const auto& [arrival, id] : order) {
      const auto expanded = current_roots + same_groups[id].members.size() - 1U;
      if (expanded > fanout) {
        continue;
      }
      current_roots = expanded;
      dissolved.push_back(id);
      if (dissolved.size() > 1U) {
        dissolve(dissolved);
      }
    }
  };

  bool try_mixed = base_hubs >= kMinBranchFanout;
  if (try_mixed) {
    try_dissolutions(level.clusters[phase]);
  }
  const auto wide_limit = other_roots < fanout ? std::min(fanout - other_roots, same.size() / kMinBranchFanout) : std::size_t{0U};
  bool try_wide = other_roots < fanout;
  const auto same_loads = loadsOf(nodes, same);
  for (auto minimum = group_count + 1U; (try_mixed && minimum < fanout) || (try_wide && minimum <= wide_limit); ++minimum) {
    const ClusterHuddler huddler(nodes, same, timing, routing, input.minimum_route_pitch_dbu);
    const auto same_groups = BuildClusterLevel(same_loads, timing, routing, placement, {input.max_fanout, input.source.polarity, minimum}, work, &huddler);
    if (!same_groups) {
      continue;
    }
    const auto root_count = same_groups->size() + other_roots;
    try_mixed = try_mixed && root_count < fanout;
    if (try_mixed) {
      try_dissolutions(*same_groups);
    }
    if (try_wide && minimum <= wide_limit && root_count <= fanout && std::ranges::all_of(*same_groups, hasBranchDriver)) {
      LoadGroup roots;
      roots.reserve(root_count);
      for (auto cluster : *same_groups) {
        roots.push_back(AppendCluster(nodes, cluster, same));
      }
      append_other_roots(roots);
      // A cap rejection after source pull ends the wider equal-depth search.
      try_wide = !price(std::move(roots), "direct_wide", 0U);
    }
  }
}

// A repeater leg follows the same obstruction router used to price the
// source connection. Sampling by routed length keeps the hops comparable
// across detours and avoids chaining clock branches.
auto pathPoint(std::span<const Point<int>> path, std::span<const double> distances, double position) -> Point<int>
{
  const auto next = static_cast<std::size_t>(std::ranges::upper_bound(distances, position) - distances.begin());
  if (next == path.size()) {
    return path.back();
  }
  const auto& a = path[next - 1U];
  const auto& b = path[next];
  const double ratio = (position - distances[next - 1U]) / (distances[next] - distances[next - 1U]);
  return {static_cast<int>(std::round(std::lerp(a.get_x(), b.get_x(), ratio))), static_cast<int>(std::round(std::lerp(a.get_y(), b.get_y(), ratio)))};
}

auto siteSnapDbu(const ClusterSynthInput& input) -> double
{
  double site_snap_dbu = 0.0;
  for (const auto& row : input.placementEnvironment().rows) {
    const double pitch_x = std::max(row.pitch_x_dbu, row.site_width_dbu);
    const double pitch_y = std::max(row.pitch_y_dbu, row.site_height_dbu);
    site_snap_dbu = std::max(site_snap_dbu, std::ceil(std::midpoint(0.0, pitch_x)) + std::ceil(std::midpoint(0.0, pitch_y)));
  }
  return site_snap_dbu;
}

auto repeaterReach(const StageTimingModel& timing, const RouteEstimator& routing, double design_slew, double distance_um, bool include_endpoint = false,
                   const ClockLoad* load = nullptr, bool optimize_spacing = false, double snap_dbu = 0.0) -> double
{
  const auto& rc = routing.rc();
  double reach = 0.0;
  double best_cost = std::numeric_limits<double>::infinity();
  for (const auto& master : timing.masters()) {
    const auto& cell = master.driver.liberty;
    if (!cell.timing_arc.positive_unate) {
      continue;
    }
    const double input_slew = master.safe_slew_ns;
    const double output_slew_limit = std::min(master.safe_slew_ns, design_slew);
    const double trunk_wire_slew_limit = RobustTrunkWireSlewLimit(master.safe_slew_ns);
    const double pin_cap = load ? load->pin_cap_pf : cell.input_cap_pf;
    const auto* receiver = load ? load->receiver_cell : &cell;
    const auto constrained = [&](double cap) -> double {
      if (load != nullptr) {
        return LoadConstrainedCap(cap, master.driver.output_limits.cap_forced, std::span(load, 1U));
      }
      const auto receiver_cap = master.driver.output_limits.cap_forced ? std::nullopt : master.driver.input_limits.cap_pf;
      return std::min(cap, receiver_cap.value_or(cap));
    };
    const double safe_cap = constrained(master.safe_cap_pf) - master.access_pf;
    const double span_dbu = CellSpanDbu(master.driver.geometry);
    const double reserve_pf
        = load == nullptr ? routing.fullTrackExtensionCapPf(span_dbu + span_dbu) : TrunkCapReservePf(routing, master.driver.geometry, std::span(load, 1U));
    const double hard_cap = constrained(master.hard_cap_pf) - reserve_pf;
    // The access reserve belongs to the routed net after legalization.
    // A trial targets an unsnapped output. Invert the same electrical
    // envelope for the rounded length, then convert back to anchor travel.
    const double snap_um = load && load->kind == LoadKind::kBuiltBuffer && master.reservesAccess() ? snap_dbu / rc.dbu_per_um : 0.0;
    double hi = std::min(distance_um + snap_um, master.safe_wirelength_um);
    if (!std::isfinite(hi)) {
      reach = std::max(reach, distance_um);
      continue;
    }
    // Align repeater reach with DriverPlacement::certify trunk screening.
    const auto legal = [&](double len) -> bool {
      const double physical_cap = rc.capacitance_per_um_pf * len + rc.capacitance_end_pf;
      const double timing_cap = rc.timing_capacitance_per_um_pf * len + rc.timing_capacitance_end_pf;
      double full_track_cap = std::max(physical_cap, timing_cap);
      if (!(pin_cap + full_track_cap <= safe_cap)) {
        return false;
      }
      if (rc.coupling_layer && rc.metal_width_um > 0.0) {
        const auto& layer = *rc.coupling_layer;
        const double area = rc.metal_width_um * (len + rc.metal_width_um);
        const double perimeter = 2.0 * (len + 2.0 * rc.metal_width_um);
        const auto full = icts::MeasureClockWireCoupling(layer, {1.0, 1.0}, area, perimeter);
        full_track_cap = area * layer.area_capacitance_pf_per_um2 + perimeter * layer.edge_capacitance_pf_per_um + full.physicalPf();
      }
      if (!(pin_cap + full_track_cap <= hard_cap)) {
        return false;
      }
      const auto driver = StageTimingModel::evaluateDriver(cell, {input_slew, input_slew}, pin_cap + timing_cap, FastStaAnalysisKind::kLate);
      const double elmore = rc.resistance_per_um_ohm * len * (pin_cap + std::midpoint(0.0, timing_cap)) * icts::kOhmPfToNs;
      const auto child = driver ? std::optional{StageTimingModel::evaluateChild(*driver, elmore, receiver)} : std::nullopt;
      const auto& receiver_limits = master.driver.input_limits.slew_ns;
      const auto receiver_ok = [&](const EdgeValues& slew) -> bool {
        if (load != nullptr) {
          return load->acceptsSlew(slew);
        }
        return slew[0] <= receiver_limits[0].value_or(master.safe_input_slew_ns) && slew[1] <= receiver_limits[1].value_or(master.safe_input_slew_ns);
      };
      const bool wire_slew_ok = driver && child && receiver_ok(child->worst_slew_ns)
                                && (child->worst_slew_ns[0] - std::max(driver->slew_ns[0], driver->worst_slew_ns[0])) <= trunk_wire_slew_limit
                                && (child->worst_slew_ns[1] - std::max(driver->slew_ns[1], driver->worst_slew_ns[1])) <= trunk_wire_slew_limit;
      return driver && std::ranges::max(driver->worst_slew_ns) <= output_slew_limit && wire_slew_ok;
    };
    if (include_endpoint && legal(hi)) {
      reach = std::max(reach, hi);
      continue;
    }
    double lo = 0.0;
    while (hi - lo > 1.0 / rc.dbu_per_um) {
      const double mid = std::midpoint(lo, hi);
      if (legal(mid)) {
        lo = mid;
      } else {
        hi = mid;
      }
    }
    // A short leg that cannot absorb a whole rounding interval still
    // gets a concrete site check rather than being ruled unreachable.
    lo = lo > snap_um ? lo - snap_um : std::min(lo, distance_um);
    if (!optimize_spacing) {
      reach = std::max(reach, lo);
      continue;
    }
    const double resistance = rc.resistance_per_um_ohm * icts::kOhmPfToNs;
    const double base_delay = master.delay(pin_cap + rc.timing_capacitance_end_pf);
    const double quadratic = resistance * rc.timing_capacitance_per_um_pf / 2.0;
    const double spacing = quadratic > 0.0 && base_delay > 0.0 ? std::min(lo, std::sqrt(base_delay / quadratic)) : lo;
    if (spacing > 0.0) {
      const double linear = master.slope_ns_per_pf * rc.timing_capacitance_per_um_pf + resistance * pin_cap;
      const double cost = base_delay / spacing + linear + quadratic * spacing;
      if (std::pair{cost, -spacing} < std::pair{best_cost, -reach}) {
        reach = spacing;
        best_cost = cost;
      }
    }
  }
  return reach;
}

auto pathDistances(std::span<const Point<int>> path) -> std::vector<double>
{
  std::vector<double> distances(path.size(), 0.0);
  for (std::size_t i = 1U; i < path.size(); ++i) {
    distances[i] = distances[i - 1U] + ManhattanDbu(path[i - 1U], path[i]);
  }
  return distances;
}

auto localSnapBudgetUm(const ClockCellGeometry& geometry, double dbu, double min_progress_um) -> double
{
  return std::max(min_progress_um, 2.0 * static_cast<double>(geometry.width_dbu + geometry.height_dbu) / dbu);
}

auto placementRegionBounds(const CellPlacementEnvironment& env) -> std::optional<Rect<int>>
{
  std::optional<Rect<int>> bounds;
  if (env.core.get_max_x() > env.core.get_min_x() && env.core.get_max_y() > env.core.get_min_y()) {
    bounds = env.core;
  }
  if (!env.rows.empty()) {
    int min_x = std::numeric_limits<int>::max();
    int min_y = std::numeric_limits<int>::max();
    int max_x = std::numeric_limits<int>::min();
    int max_y = std::numeric_limits<int>::min();
    for (const auto& row : env.rows) {
      const int x0 = row.origin.get_x();
      const int y0 = row.origin.get_y();
      const int x1 = x0 + std::max(0, row.count_x - 1) * row.pitch_x_dbu + row.site_width_dbu;
      const int y1 = y0 + std::max(0, row.count_y - 1) * row.pitch_y_dbu + row.site_height_dbu;
      min_x = std::min(min_x, x0);
      min_y = std::min(min_y, y0);
      max_x = std::max(max_x, x1);
      max_y = std::max(max_y, y1);
    }
    const Rect<int> row_bounds{min_x, min_y, max_x, max_y};
    bounds = bounds ? bounds->intersect(row_bounds) : std::optional{row_bounds};
  }
  return bounds;
}

auto macroEscapeObstacles(const CellPlacementEnvironment& placement, const StageTimingModel& timing) -> std::vector<Rect<int>>;

template <typename Key, typename Value>
class ClosureMemo
{
 public:
  auto find(std::size_t hash, const Key& key) -> std::optional<Value>
  {
    auto& bucket = _buckets[hash % _buckets.size()];
    std::lock_guard lock(bucket.mutex);
    const auto found = bucket.entries.find(key);
    return found == bucket.entries.end() ? std::nullopt : std::optional<Value>{found->second};
  }

  auto get(std::size_t hash, const Key& key, const auto& evaluate, std::size_t capacity = std::numeric_limits<std::size_t>::max()) -> Value
  {
    auto& bucket = _buckets[hash % _buckets.size()];
    std::lock_guard lock(bucket.mutex);
    const auto found = bucket.entries.find(key);
    if (found != bucket.entries.end()) {
      return found->second;
    }
    auto value = evaluate();
    // Once the bucket is full the caller owns the trial result. Never
    // evict a value used by a concurrently evaluated prefix.
    if (bucket.entries.size() < capacity) {
      bucket.entries.emplace(key, value);
    }
    return value;
  }

  void clear()
  {
    for (auto& bucket : _buckets) {
      std::lock_guard lock(bucket.mutex);
      bucket.entries.clear();
    }
  }

 private:
  struct Bucket
  {
    std::mutex mutex;
    std::map<Key, Value> entries;
  };
  std::array<Bucket, 64U> _buckets;
};

auto optionalBits(std::optional<double> value) -> std::optional<std::uint64_t>
{
  return value ? std::optional{doubleBits(*value)} : std::nullopt;
}

auto pointKey(const Point<int>& point) -> std::pair<int, int>
{
  return {point.get_x(), point.get_y()};
}

auto rectKey(const std::optional<Rect<int>>& bounds) -> std::optional<std::array<int, 4>>
{
  return bounds ? std::optional{std::array{bounds->get_min_x(), bounds->get_min_y(), bounds->get_max_x(), bounds->get_max_y()}} : std::nullopt;
}

auto repeaterElectricalKey(const ClockLoad& load)
{
  return std::tuple{load.kind,
                    reinterpret_cast<std::uintptr_t>(load.receiver_cell),
                    doubleBits(load.pin_cap_pf),
                    doubleBits(load.slew_limit_ns),
                    doubleBits(load.access_geom.movable_cell_span_dbu),
                    load.access_geom.cell_footprint.has_value(),
                    optionalBits(load.electrical.cap_pf),
                    optionalBits(load.electrical.slew_ns[0]),
                    optionalBits(load.electrical.slew_ns[1])};
}

auto repeaterLoadKey(const ClockLoad& load)
{
  const auto& geometry = load.access_geom;
  return std::tuple{pointKey(geometry.point),
                    repeaterElectricalKey(load),
                    load.polarity,
                    load.sink_weight,
                    reinterpret_cast<std::uintptr_t>(load.pin),
                    rectKey(geometry.macro_box),
                    geometry.pin_layers,
                    rectKey(geometry.cell_footprint),
                    load.electrical.cap_forced,
                    doubleBits(load.arrival_min_ns),
                    doubleBits(load.arrival_max_ns),
                    doubleBits(load.late_arrivals.min_ns[0]),
                    doubleBits(load.late_arrivals.min_ns[1]),
                    doubleBits(load.late_arrivals.max_ns[0]),
                    doubleBits(load.late_arrivals.max_ns[1])};
}

auto pointHash(const Point<int>& point) -> std::size_t
{
  const auto x = static_cast<std::uint64_t>(point.get_x());
  const auto y = static_cast<std::uint64_t>(point.get_y());
  const auto mixed = (x * 0x9e3779b185ebca87ULL) ^ std::rotl(y * 0xc2b2ae3d27d4eb4fULL, 32);
  return mixed ^ (mixed >> 32U) ^ (mixed >> 17U);
}

using CorridorKey = std::tuple<std::size_t, std::size_t, std::pair<int, int>>;

using LegPaths = std::vector<std::vector<Point<int>>>;

struct BufferedLeg
{
  std::vector<DriverChoice> stages;
  LegPaths paths;
  std::size_t occupied_id;
  bool clean_default;
};

struct BufferedLegPrefix
{
  std::vector<std::shared_ptr<const DriverChoice>> stages;
  LegPaths paths;
  double wire_um = 0.0;
  double max_snap_um = 0.0;
  double max_local_snap_um = 0.0;
  bool all_in_region = true;
  bool blocked = false;
};

struct JoinedCorridor
{
  std::vector<std::pair<std::size_t, DriverChoice>> hops;
  DriverChoice junction;
};

}  // namespace

class RootClosureCache
{
 public:
  RootClosureCache(const ClusterSynthInput& input, const StageTimingModel& timing, const RouteEstimator& routing)
      : min_cell_span_dbu(input.minimum_route_pitch_dbu), snap_budget_dbu(input.minimum_route_pitch_dbu), _timing(timing), _routing(routing), _input(input)
  {
    for (const auto& master : timing.masters()) {
      const auto& geometry = master.driver.geometry;
      max_driver_wire_um = std::max(max_driver_wire_um, master.safe_wirelength_um);
      max_driver_cap_pf = std::max(max_driver_cap_pf, master.hard_cap_pf);
      max_pin_span_dbu = std::max(max_pin_span_dbu, ManhattanDbu(geometry.input_offset_dbu, geometry.output_offset_dbu));
      min_cell_span_dbu = std::max(min_cell_span_dbu, CellSpanDbu(geometry));
      const auto pitch = std::min(geometry.width_dbu, geometry.height_dbu);
      if (master.driver.liberty.timing_arc.positive_unate && pitch > 0) {
        station_pitch_dbu = std::min(station_pitch_dbu, static_cast<double>(pitch));
      }
      snap_budget_dbu = std::max(snap_budget_dbu, localSnapBudgetUm(geometry, 1.0, input.minimum_route_pitch_dbu));
      if (!master.driver.liberty.timing_arc.negative_unate) {
        max_pair_span_um = std::max(max_pair_span_um, master.safe_wirelength_um);
        max_pair_safe_cap_pf = std::max(max_pair_safe_cap_pf, master.safe_cap_pf);
        max_pair_hard_cap_pf = std::max(max_pair_hard_cap_pf, master.hard_cap_pf);
      }
    }
  }

  void resetFrontier()
  {
    // Ascent budgets assign different nodes to suffix IDs. Geometry and
    // repeater recipes use physical keys and remain valid for both trials.
    direct.clear();
    corridors.clear();
  }

  auto reach(double length_um, const ClockLoad* load = nullptr, bool include_endpoint = false) -> double
  {
    const auto length = doubleBits(length_um);
    return _reaches.get((length >> 12U) ^ (length >> 30U) ^ (length >> 48U) ^ static_cast<std::size_t>(include_endpoint),
                        {length, include_endpoint, load ? std::optional{repeaterElectricalKey(*load)} : std::nullopt}, [&] {
                          return repeaterReach(_timing, _routing, _input.max_slew_ns, length_um, include_endpoint, load, geometric_trunk,
                                               corridor_snap_dbu.value_or(0.0));
                        });
  }

  auto measureSourceLeg(const ClockLoad& load) -> std::shared_ptr<const NetParasitics>
  {
    const auto& access = load.access_geom;
    return _source_routes.get(pointHash(access.point), {pointKey(access.point), load.kind, doubleBits(load.pin_cap_pf), access.pin_layers},
                              [&]() -> std::shared_ptr<const NetParasitics> {
                                auto route = _routing.measure(_input.source.point, std::span(&load, 1U), _input.source.pin_layers);
                                if (!route) {
                                  return {};
                                }
                                return std::make_shared<const NetParasitics>(std::move(*route));
                              });
  }

  auto placementRegion() -> const std::optional<Rect<int>>&
  {
    std::call_once(_placement_once, [&] { _placement_region = placementRegionBounds(_input.placementEnvironment()); });
    return _placement_region;
  }

  auto obstacles() -> std::span<const Rect<int>>
  {
    if (_input.macro_escape_obstacles) {
      return *_input.macro_escape_obstacles;
    }
    std::call_once(_obstacles_once, [&] { _obstacles = macroEscapeObstacles(_input.placementEnvironment(), _timing); });
    return _obstacles;
  }

  auto priceRepeater(const DriverPlacement& placement, const ClockLoad& load, const Point<int>& target, double cap, SingleLoadFallback fallback) const
      -> std::optional<DriverChoice>
  {
    const double edge_um = ManhattanDbu(load.access_geom.point, target) / _routing.rc().dbu_per_um;
    const bool long_edge = geometric_trunk && edge_um >= _timing.masters().front().safe_wirelength_um / 2.0;
    return placement.selectRepeaterAt(load, target, cap, fallback, nullptr, long_edge);
  }

  auto repeater(const DriverPlacement& placement, const ClockLoad& load, const Point<int>& target, double cap, SingleLoadFallback fallback)
      -> std::optional<DriverChoice>
  {
    const auto choice = repeaterChoice(placement, load, target, cap, fallback);
    return choice ? std::optional{*choice} : std::nullopt;
  }

  auto repeaterChoice(const DriverPlacement& placement, const ClockLoad& load, const Point<int>& target, double cap, SingleLoadFallback fallback)
      -> std::shared_ptr<const DriverChoice>
  {
    const auto key = std::tuple{repeaterLoadKey(load), pointKey(target), doubleBits(cap), fallback};
    return _repeaters.get(
        pointHash(load.access_geom.point) ^ pointHash(target), key,
        [&] {
          auto choice = priceRepeater(placement, load, target, cap, fallback);
          if (!choice) {
            return std::shared_ptr<const DriverChoice>{};
          }
          return std::make_shared<const DriverChoice>(std::move(*choice));
        },
        _input.max_fanout);
  }

  auto advance(const ClockLoad& load, const Point<int>& toward, bool lateral, const auto& evaluate) -> std::optional<DriverChoice>
  {
    return _advances.get(pointHash(load.access_geom.point) ^ pointHash(toward), {repeaterLoadKey(load), pointKey(toward), lateral}, evaluate);
  }

  auto bufferedLegPrefix(const ClockLoad& load, std::span<const Point<int>> path, double first, double step, std::size_t count, SingleLoadFallback fallback,
                         const auto& evaluate) -> std::shared_ptr<const BufferedLegPrefix>
  {
    const LegPrefixKey key{repeaterLoadKey(load), {path.begin(), path.end()}, doubleBits(first), doubleBits(step), count, fallback};
    return _leg_prefixes.get(pointHash(load.access_geom.point), key, evaluate, _input.max_fanout);
  }

  auto bufferedLeg(const ClockLoad& load, double reach, double cap, std::size_t occupied, const auto& overlaps, const auto& evaluate)
      -> std::shared_ptr<const BufferedLeg>
  {
    const auto hash = pointHash(load.access_geom.point);
    auto key = LegKey{repeaterLoadKey(load), doubleBits(reach), doubleBits(cap), 0U};
    // The first clean, overlap-free path ends the original search. If that
    // path also clears the current occupied wires, the same early exit applies.
    auto unoccupied = occupied != 0U ? _legs.find(hash, key).value_or(nullptr) : nullptr;
    std::get<3>(key) = occupied;
    if (unoccupied && (!unoccupied->clean_default || overlaps(unoccupied->paths))) {
      unoccupied.reset();
    }
    return _legs.get(hash, key, [&]() -> std::shared_ptr<const BufferedLeg> {
      // Give the updated occupied history its own identity, even when it
      // shares this leg's placement with the empty-occupancy candidate.
      auto leg = unoccupied ? std::make_shared<BufferedLeg>(*unoccupied) : evaluate();
      if (leg) {
        leg->occupied_id = _next_occupied.fetch_add(1U, std::memory_order_relaxed);
      }
      return leg;
    });
  }

  bool geometric_trunk = false;
  double station_pitch_dbu = std::numeric_limits<double>::infinity();
  double min_cell_span_dbu;
  double snap_budget_dbu;
  std::optional<double> corridor_snap_dbu;
  double max_driver_wire_um = 0.0;
  double max_driver_cap_pf = 0.0;
  double max_pin_span_dbu = 0.0;
  double max_pair_span_um = 0.0;
  double max_pair_safe_cap_pf = 0.0;
  double max_pair_hard_cap_pf = 0.0;
  ClosureMemo<std::size_t, std::optional<double>> direct;
  ClosureMemo<CorridorKey, std::shared_ptr<const JoinedCorridor>> corridors;

 private:
  using LoadKey = decltype(repeaterLoadKey(std::declval<const ClockLoad&>()));
  using LegKey = std::tuple<LoadKey, std::uint64_t, std::uint64_t, std::size_t>;

  using SourceRouteKey = std::tuple<std::pair<int, int>, LoadKind, std::uint64_t, std::optional<std::vector<int32_t>>>;

  ClosureMemo<LegKey, std::shared_ptr<const BufferedLeg>> _legs;
  ClosureMemo<SourceRouteKey, std::shared_ptr<const NetParasitics>> _source_routes;
  std::atomic<std::size_t> _next_occupied{1U};
  const StageTimingModel& _timing;
  const RouteEstimator& _routing;
  const ClusterSynthInput& _input;
  std::once_flag _placement_once;
  std::once_flag _obstacles_once;
  std::optional<Rect<int>> _placement_region;
  std::vector<Rect<int>> _obstacles;
  using LegPrefixKey = std::tuple<LoadKey, std::vector<Point<int>>, std::uint64_t, std::uint64_t, std::size_t, SingleLoadFallback>;
  ClosureMemo<LegPrefixKey, std::shared_ptr<const BufferedLegPrefix>> _leg_prefixes;
  ClosureMemo<std::tuple<std::uint64_t, bool, std::optional<decltype(repeaterElectricalKey(std::declval<const ClockLoad&>()))>>, double> _reaches;
  ClosureMemo<std::tuple<LoadKey, std::pair<int, int>, std::uint64_t, SingleLoadFallback>, std::shared_ptr<const DriverChoice>> _repeaters;
  ClosureMemo<std::tuple<LoadKey, std::pair<int, int>, bool>, std::optional<DriverChoice>> _advances;
};

void ResetRootClosureFrontier(RootClosureCache& cache)
{
  cache.resetFrontier();
}

auto MakeRootClosureCache(const ClusterSynthInput& input, const StageTimingModel& timing, const RouteEstimator& routing) -> std::shared_ptr<RootClosureCache>
{
  return std::make_shared<RootClosureCache>(input, timing, routing);
}

namespace {

auto targetInPlacementRegion(const std::optional<Rect<int>>& region, const Point<int>& target) -> bool
{
  return !region.has_value() || region->contains(target);
}

auto segmentIntersectsBox(const Point<int>& a, const Point<int>& b, const Rect<int>& box) -> bool
{
  const int min_x = std::min(a.get_x(), b.get_x());
  const int max_x = std::max(a.get_x(), b.get_x());
  const int min_y = std::min(a.get_y(), b.get_y());
  const int max_y = std::max(a.get_y(), b.get_y());
  return max_x >= box.get_min_x() && min_x <= box.get_max_x() && max_y >= box.get_min_y() && min_y <= box.get_max_y();
}

auto pathIntersectsBox(std::span<const Point<int>> path, const Rect<int>& box) -> bool
{
  for (std::size_t i = 1U; i < path.size(); ++i) {
    if (segmentIntersectsBox(path[i - 1U], path[i], box)) {
      return true;
    }
  }
  return false;
}

auto macroEscapeObstacles(const CellPlacementEnvironment& placement, const StageTimingModel& timing) -> std::vector<Rect<int>>
{
  int stdcell_height = 0;
  int min_cell_span = std::numeric_limits<int>::max();
  for (const auto& row : placement.rows) {
    stdcell_height = std::max(stdcell_height, row.site_height_dbu);
  }
  for (const auto& master : timing.masters()) {
    stdcell_height = std::max(stdcell_height, master.driver.geometry.height_dbu);
    min_cell_span = std::min(min_cell_span, std::min(master.driver.geometry.width_dbu, master.driver.geometry.height_dbu));
  }
  const int gap_pad = min_cell_span == std::numeric_limits<int>::max() ? 0 : min_cell_span;
  std::vector<Rect<int>> obstacles;
  const auto collect_box = [&](const Rect<int>& box) {
    if (box.get_max_x() <= box.get_min_x() || box.get_max_y() <= box.get_min_y()) {
      return;
    }
    if (stdcell_height > 0 && box.get_max_y() - box.get_min_y() <= stdcell_height) {
      return;
    }
    obstacles.push_back(box);
  };
  placement.visitFootprints([&](const auto& bounds, bool hard_obstacle) {
    if (hard_obstacle) {
      collect_box(bounds);
    }
  });
  for (const auto& blockage : placement.blockages) {
    if (!blockage.soft) {
      collect_box(blockage.bounds);
    }
  }
  // Merge abutting/unplaceable-gap multi-row obstacles into composite banks so
  // escape corners clear stacked macro arrays in one step.
  bool merged = true;
  while (merged) {
    merged = false;
    for (std::size_t i = 0U; i < obstacles.size(); ++i) {
      for (std::size_t j = i + 1U; j < obstacles.size();) {
        const auto& a = obstacles[i];
        const auto& b = obstacles[j];
        if (a.get_max_x() + gap_pad >= b.get_min_x() && b.get_max_x() + gap_pad >= a.get_min_x() && a.get_max_y() + gap_pad >= b.get_min_y()
            && b.get_max_y() + gap_pad >= a.get_min_y()) {
          obstacles[i] = Rect<int>{std::min(a.get_min_x(), b.get_min_x()), std::min(a.get_min_y(), b.get_min_y()), std::max(a.get_max_x(), b.get_max_x()),
                                   std::max(a.get_max_y(), b.get_max_y())};
          obstacles.erase(obstacles.begin() + static_cast<std::ptrdiff_t>(j));
          merged = true;
        } else {
          ++j;
        }
      }
    }
  }
  return obstacles;
}

auto macroEscapeCorners(const ClusterSynthInput& input, const RouteEstimator& routing, std::span<const Rect<int>> obstacles, const Point<int>& origin,
                        const Point<int>& toward, const std::optional<Rect<int>>& placement_region, std::span<const Point<int>> blocked_path = {},
                        double clearance_dbu = 0.0) -> std::vector<Point<int>>
{
  const Rect<int> span{std::min(origin.get_x(), toward.get_x()), std::min(origin.get_y(), toward.get_y()), std::max(origin.get_x(), toward.get_x()),
                       std::max(origin.get_y(), toward.get_y())};
  std::vector<Point<int>> corners;
  const int margin = static_cast<int>(std::ceil(input.minimum_route_pitch_dbu));
  const auto add_corner = [&](int x, int y) {
    const Point<int> pt{x, y};
    if (targetInPlacementRegion(placement_region, pt)) {
      corners.push_back(pt);
    }
  };
  for (const auto& box : obstacles) {
    if (box.get_max_x() < span.get_min_x() - clearance_dbu || box.get_min_x() > span.get_max_x() + clearance_dbu
        || box.get_max_y() < span.get_min_y() - clearance_dbu || box.get_min_y() > span.get_max_y() + clearance_dbu) {
      continue;
    }
    if (blocked_path.size() >= 2U) {
      const auto padding = static_cast<int>(std::ceil(clearance_dbu));
      const Rect<int> corridor_box{box.get_min_x() - padding, box.get_min_y() - padding, box.get_max_x() + padding, box.get_max_y() + padding};
      if (!pathIntersectsBox(blocked_path, corridor_box)) {
        continue;
      }
    }
    add_corner(box.get_min_x() - margin, box.get_min_y() - margin);
    add_corner(box.get_min_x() - margin, box.get_max_y() + margin);
    add_corner(box.get_max_x() + margin, box.get_min_y() - margin);
    add_corner(box.get_max_x() + margin, box.get_max_y() + margin);
  }
  std::ranges::sort(corners, {}, pointKey);
  corners.erase(std::unique(corners.begin(), corners.end()), corners.end());
  std::vector<std::tuple<double, double, int, int>> ranked;
  ranked.reserve(corners.size());
  for (const auto& corner : corners) {
    const double from = routing.distance(origin, corner);
    ranked.emplace_back(from + routing.distance(corner, toward), from, corner.get_x(), corner.get_y());
  }
  std::ranges::sort(ranked);
  for (std::size_t index = 0U; index < corners.size(); ++index) {
    corners[index] = {std::get<2>(ranked[index]), std::get<3>(ranked[index])};
  }
  return corners;
}

class OccupiedLegs
{
 public:
  auto id() const -> std::size_t { return _id; }
  auto addLeg(const BufferedLeg& leg) -> void
  {
    append(leg.paths);
    _id = leg.occupied_id;
  }

  auto append(std::span<const std::vector<Point<int>>> paths) -> void
  {
    for (const auto& path : paths) {
      visitSegments(path, [&](std::size_t axis, int line, int low, int high) { _segments[axis][line].emplace_back(low, high); });
    }
  }

  auto overlap(std::span<const Point<int>> path, double clearance_dbu) const -> double
  {
    double overlap = 0.0;
    visitSegments(path, [&](std::size_t axis, int line, int low, int high) {
      const auto& segments = _segments[axis];
      for (auto iter = segments.lower_bound(std::floor(static_cast<double>(line) - clearance_dbu));
           iter != segments.end() && iter->first <= std::ceil(static_cast<double>(line) + clearance_dbu); ++iter) {
        if (std::abs(static_cast<double>(line) - iter->first) >= clearance_dbu) {
          continue;
        }
        for (const auto& [first, last] : iter->second) {
          overlap += std::max(0.0, static_cast<double>(std::min(high, last)) - std::max(low, first));
        }
      }
    });
    return overlap;
  }

 private:
  static auto visitSegments(std::span<const Point<int>> path, const auto& visit) -> void
  {
    for (std::size_t i = 1U; i < path.size(); ++i) {
      const auto& a = path[i - 1U];
      const auto& b = path[i];
      if (a.get_x() == b.get_x() && a.get_y() != b.get_y()) {
        visit(0U, a.get_x(), std::min(a.get_y(), b.get_y()), std::max(a.get_y(), b.get_y()));
      } else if (a.get_y() == b.get_y() && a.get_x() != b.get_x()) {
        visit(1U, a.get_y(), std::min(a.get_x(), b.get_x()), std::max(a.get_x(), b.get_x()));
      }
    }
  }

  std::size_t _id = 0U;
  std::array<std::map<int, std::vector<std::pair<int, int>>, std::less<>>, 2U> _segments;
};

struct ElectricalFirstHop
{
  const MasterTiming* master;
  std::size_t legs;
  double reach_dbu;
};

auto evaluateBufferedLeg(const ClusterSynthInput& input, const RouteEstimator& routing, const DriverPlacement& placement, ClosureNodes& nodes, std::size_t root,
                         double source_reach_dbu, double source_cap_share, const OccupiedLegs& occupied, RootClosureCache& repeater_reach,
                         const ElectricalFirstHop* first_hop = nullptr) -> std::shared_ptr<BufferedLeg>
{
  if (source_reach_dbu <= 0.0 && first_hop == nullptr) {
    return nullptr;
  }
  const auto dbu = routing.rc().dbu_per_um;
  const double min_progress_um = input.minimum_route_pitch_dbu / dbu;
  const auto direct = repeater_reach.measureSourceLeg(nodes[root].load);
  const auto& placement_region = repeater_reach.placementRegion();

  struct LegAttempt
  {
    std::vector<ClusterNode> suffix;
    bool all_clean = false;
    double total_wire_um = std::numeric_limits<double>::infinity();
    double max_snap_um = std::numeric_limits<double>::infinity();
    double overlap_um = 0.0;
    LegPaths paths;
    double crossing_um = 0.0;
  };

  const auto better_leg = [](const LegAttempt& a, const LegAttempt& b) -> bool {
    return std::tuple{!a.all_clean, a.suffix.size(), a.crossing_um, a.total_wire_um + a.overlap_um, a.max_snap_um}
           < std::tuple{!b.all_clean, b.suffix.size(), b.crossing_um, b.total_wire_um + b.overlap_um, b.max_snap_um};
  };

  const auto before = nodes.size();
  const double min_cell_span_dbu = repeater_reach.min_cell_span_dbu;
  const auto evaluate_path
      = [&](std::span<const Point<int>> leg_path, SingleLoadFallback fallback, double min_spacing_dbu = 0.0,
            std::optional<std::size_t> start_override = std::nullopt, std::optional<std::size_t> max_stages = std::nullopt) -> std::optional<LegAttempt> {
    if (leg_path.empty()) {
      return std::nullopt;
    }
    const std::size_t start_node = start_override.value_or(root);
    const std::size_t local_before = nodes.size();
    const auto distances = pathDistances(leg_path);
    const double length = distances.back();
    const double reach_um = repeater_reach.reach(length / dbu, nullptr, true);
    const double reach = reach_um > 0.0 && reach_um >= length / dbu ? length : reach_um * dbu;
    if (reach <= 0.0) {
      return std::nullopt;
    }
    // A blocked corridor needs a different path. For spacing failures also
    // allow for both endpoints snapping and for splitting a section in two.
    const double spacing = std::max(input.minimum_route_pitch_dbu, min_spacing_dbu);
    const double minimum = std::max(1.0, std::ceil((length - std::min(source_reach_dbu, reach)) / reach));
    const double maximum
        = BufferedLegStageLimit(length, spacing, repeater_reach.station_pitch_dbu, reach, source_reach_dbu, repeater_reach.snap_budget_dbu, minimum);
    if (minimum > maximum) {
      return std::nullopt;
    }
    const double baseline_um = std::max(length / dbu, direct ? direct->wirelength_um : 0.0);
    const auto last = static_cast<std::size_t>(maximum);
    if (max_stages && minimum > static_cast<double>(*max_stages)) {
      return std::nullopt;
    }
    std::size_t increment = 1U;
    for (auto count = static_cast<std::size_t>(minimum);;) {
      const auto sections = static_cast<double>(count);
      const double first = std::min(source_reach_dbu, length / (sections + 1.0));
      const double step = (length - first) / sections;
      const auto record = [&](BufferedLegPrefix& prefix, const Point<int>& point, const ClockLoad& load, std::shared_ptr<const DriverChoice> driver) {
        prefix.max_snap_um = std::max(prefix.max_snap_um, ManhattanDbu(point, driver->output) / dbu);
        prefix.max_local_snap_um = std::max(prefix.max_local_snap_um, localSnapBudgetUm(driver->placement.geometry, dbu, min_progress_um));
        prefix.wire_um += driver->route.wirelength_um;
        prefix.paths.push_back(routing.path(driver->output, load));
        prefix.stages.push_back(std::move(driver));
      };
      const auto load = nodes[start_node].load;
      // The final station is the only one priced against source cap or a
      // required source master. The others are reusable for the same
      // station plan, including across different occupied-leg histories.
      const auto evaluate_prefix = [&] {
        auto result = std::make_shared<BufferedLegPrefix>();
        result->max_local_snap_um = min_progress_um;
        for (auto section = count; section > 1U; --section) {
          const double station = first + static_cast<double>(section - 1U) * step;
          const auto point = pathPoint(leg_path, distances, station);
          const auto& child = result->stages.empty() ? load : result->stages.back()->load;
          result->all_in_region = result->all_in_region && targetInPlacementRegion(placement_region, point);
          auto driver = repeater_reach.repeaterChoice(placement, child, point, std::numeric_limits<double>::infinity(), fallback);
          if (!driver) {
            result->blocked = std::ranges::any_of(repeater_reach.obstacles(), [&](const auto& box) { return box.contains(point); });
            break;
          }
          if (driver->load.access_geom.point == child.access_geom.point || (section != count && driver->route.wirelength_um < min_progress_um)) {
            break;
          }
          record(*result, point, child, std::move(driver));
        }
        return result;
      };
      const auto prefix = nodes.timingCache() != nullptr ? repeater_reach.bufferedLegPrefix(load, leg_path, first, step, count, fallback, evaluate_prefix)
                                                         : evaluate_prefix();
      bool blocked = prefix->blocked;
      bool source_rejected = false;
      std::shared_ptr<const DriverChoice> driver;
      const auto point = pathPoint(leg_path, distances, first + 0.0 * step);
      const auto& child = prefix->stages.empty() ? load : prefix->stages.back()->load;
      if (prefix->stages.size() == count - 1U) {
        if (first_hop != nullptr) {
          if (auto required = placement.selectRepeaterAt(child, point, source_cap_share, fallback, first_hop->master)) {
            driver = std::make_shared<const DriverChoice>(std::move(*required));
          }
        } else {
          driver = repeater_reach.repeaterChoice(placement, child, point, source_cap_share, fallback);
        }
        if (!driver) {
          blocked = std::ranges::any_of(repeater_reach.obstacles(), [&](const auto& box) { return box.contains(point); });
        } else if (driver->load.access_geom.point == child.access_geom.point || (count != 1U && driver->route.wirelength_um < min_progress_um)) {
          driver.reset();
        } else if (first_hop != nullptr) {
          const auto route = routing.measure(input.source.point, std::span(&driver->load, 1U), input.source.pin_layers);
          if (!route
              || !sourceHopLegal(input, driver->load, route->physical_load_pf, route->timing_load_pf, route->elmore_ns.front(), first_hop->legs,
                                 route->fullTrackLoadPf())) {
            driver.reset();
            source_rejected = true;
          }
        }
      }
      if (driver) {
        auto result = *prefix;
        result.all_in_region = result.all_in_region && targetInPlacementRegion(placement_region, point);
        record(result, point, child, std::move(driver));
        auto root_id = start_node;
        for (const auto& stage : result.stages) {
          PlacedCluster cluster{{0U}, *stage};
          root_id = appendCluster(nodes, cluster, std::span(&root_id, 1U));
        }
        const auto upstream = routing.measure(input.source.point, std::span(&nodes[root_id].load, 1U), input.source.pin_layers);
        const double up_wire_um = upstream ? upstream->wirelength_um : ManhattanDbu(input.source.point, nodes[root_id].load.access_geom.point) / dbu;
        const double total_wire_um = up_wire_um + result.wire_um;
        const double max_local_snap_um = result.max_local_snap_um;
        const bool all_clean = upstream.has_value() && result.all_in_region && total_wire_um <= baseline_um + static_cast<double>(count) * max_local_snap_um;
        auto& paths = result.paths;
        double overlap_um = 0.0;
        double retraced_um = 0.0;
        OccupiedLegs local;
        for (const auto& path : paths) {
          overlap_um += occupied.overlap(path, min_cell_span_dbu) / dbu;
          retraced_um += local.overlap(path, input.minimum_route_pitch_dbu) / dbu;
          local.append(std::span(&path, 1U));
        }
        auto suffix = nodes.takeSuffix(local_before);
        double crossing_um = 0.0;
        if (input.source.liberty && routing.hasPinAccessObstructions()) {
          auto child_input = load.access_geom.point;
          for (const auto& stage : result.stages) {
            crossing_um += routing.pinAccessCrossingUm(stage->output, child_input);
            child_input = stage->load.access_geom.point;
          }
          crossing_um += routing.pinAccessCrossingUm(input.source.point, child_input);
        }
        return LegAttempt{
            std::move(suffix), all_clean && retraced_um <= max_local_snap_um, total_wire_um, result.max_snap_um, overlap_um + retraced_um, std::move(paths),
            crossing_um};
      }
      nodes.resize(local_before);
      if (blocked || source_rejected || count == last) {
        break;
      }
      count += std::min(increment, last - count);
      if (max_stages && count > *max_stages) {
        break;
      }
      increment += std::min(increment, last - count);
    }
    return std::nullopt;
  };

  bool clean_default = false;
  const auto search_paths = [&](SingleLoadFallback fallback) -> std::optional<LegAttempt> {
    std::optional<LegAttempt> best;
    const auto default_path = routing.path(input.source.point, nodes[root].load);
    best = evaluate_path(default_path, fallback);
    const auto needs_alternative = [&] { return !best || !best->all_clean || best->overlap_um > 0.0 || best->crossing_um > 0.0; };
    clean_default = !needs_alternative();
    if (needs_alternative()) {
      const auto diag_path = routing.repeaterPath(input.source.point, nodes[root].load);
      if (!diag_path.empty() && diag_path != default_path) {
        if (auto attempt = evaluate_path(diag_path, fallback); attempt && (!best || better_leg(*attempt, *best))) {
          best = std::move(attempt);
        }
      }
      if (needs_alternative()) {
        const auto alt_path = routing.alternatePath(input.source.point, nodes[root].load);
        if (!alt_path.empty() && alt_path != default_path && alt_path != diag_path) {
          if (auto attempt = evaluate_path(alt_path, fallback); attempt && (!best || better_leg(*attempt, *best))) {
            best = std::move(attempt);
          }
        }
      }
    }
    if (!best && default_path.size() == 2U) {
      const auto from = default_path.front();
      const auto to = default_path.back();
      const bool horizontal = from.get_y() == to.get_y();
      if (horizontal || from.get_x() == to.get_x()) {
        const auto origin = horizontal ? from.get_y() : from.get_x();
        int lower = origin;
        int upper = origin;
        const int clearance = static_cast<int>(std::ceil(min_cell_span_dbu));
        for (const auto& box : repeater_reach.obstacles()) {
          if (segmentIntersectsBox(from, to, box)) {
            lower = std::min(lower, (horizontal ? box.get_min_y() : box.get_min_x()) - clearance);
            upper = std::max(upper, (horizontal ? box.get_max_y() : box.get_max_x()) + clearance);
          }
        }
        for (const auto across : {lower, upper}) {
          if (across == origin) {
            continue;
          }
          const auto jog = [&](const Point<int>& point) { return horizontal ? Point<int>{point.get_x(), across} : Point<int>{across, point.get_y()}; };
          const std::array path{from, jog(from), jog(to), to};
          if (targetInPlacementRegion(placement_region, path[1]) && targetInPlacementRegion(placement_region, path[2])) {
            if (auto attempt = evaluate_path(path, fallback, min_cell_span_dbu); attempt && (!best || better_leg(*attempt, *best))) {
              best = std::move(attempt);
            }
          }
        }
      }
    }
    if (best && (best->overlap_um > 0.0 || best->crossing_um > 0.0)) {
      const auto& load = nodes[root].load;
      const double clearance_dbu = min_cell_span_dbu + load.access_geom.movable_cell_span_dbu;
      // Unbuffered input ports can shift the bend of a shared feeder. A
      // modeled source uses escape anchors along the existing wire corridor.
      const bool shared_port_feeder = input.source.default_port_cap_budget && !input.source.liberty;
      const auto obstacles = repeater_reach.obstacles();
      const bool search_feeder_box = shared_port_feeder && obstacles.size() <= EffectiveRootMaxFanout(input);
      const auto corridor = search_feeder_box ? std::span<const Point<int>>{} : std::span<const Point<int>>(default_path);
      std::set<std::vector<Point<int>>> tried_paths{default_path};
      for (const auto& corner :
           macroEscapeCorners(input, routing, obstacles, load.access_geom.point, input.source.point, placement_region, corridor, clearance_dbu)) {
        const double wire_bound_um = (ManhattanDbu(input.source.point, corner) + ManhattanDbu(corner, nodes[root].load.access_geom.point)) / dbu;
        if (best->all_clean && best->crossing_um == 0.0 && wire_bound_um >= best->total_wire_um + best->overlap_um) {
          continue;
        }
        auto via = routing.path(input.source.point, ClockLoad{.access_geom = {.point = corner}});
        const auto tail = routing.path(corner, nodes[root].load);
        if (via.empty() || tail.empty() || via.back() != tail.front()) {
          continue;
        }
        via.insert(via.end(), std::next(tail.begin()), tail.end());
        if (tried_paths.insert(via).second) {
          if (auto attempt = evaluate_path(via, fallback, 0.0, std::nullopt, best->all_clean ? std::optional{best->suffix.size()} : std::nullopt);
              attempt && better_leg(*attempt, *best)) {
            best = std::move(attempt);
          }
        }
      }
    }
    return best;
  };
  auto best = search_paths(SingleLoadFallback::kDisallow);
  if (!best && nodes[root].load.kind == LoadKind::kBuiltBuffer) {
    best = search_paths(SingleLoadFallback::kAllowTrunkWireSlew);
  }
  if (!best && nodes[root].load.kind == LoadKind::kBuiltBuffer) {
    const auto& origin = nodes[root].load.access_geom.point;
    const auto blocked_path = routing.path(input.source.point, nodes[root].load);
    for (const auto& corner : macroEscapeCorners(input, routing, repeater_reach.obstacles(), origin, input.source.point, placement_region, blocked_path)) {
      const double corner_lb_um = (routing.distance(origin, corner) + routing.distance(corner, input.source.point)) / dbu;
      if (best && corner_lb_um >= best->total_wire_um) {
        break;
      }
      const auto& load = nodes[root].load;
      constexpr auto fallback = SingleLoadFallback::kAllowTrunkWireSlew;
      const auto cap = std::numeric_limits<double>::infinity();
      if (auto corner_driver = repeater_reach.repeater(placement, load, corner, cap, fallback)) {
        const double corner_wire_um = corner_driver->route.wirelength_um;
        const double corner_snap_um = ManhattanDbu(corner, corner_driver->output) / dbu;
        PlacedCluster corner_cluster{{0U}, std::move(corner_driver)};
        const auto corner_id = appendCluster(nodes, corner_cluster, std::span(&root, 1U));
        std::optional<LegAttempt> upper;
        for (const auto& leg_path : {routing.path(input.source.point, nodes[corner_id].load), routing.repeaterPath(input.source.point, nodes[corner_id].load),
                                     routing.alternatePath(input.source.point, nodes[corner_id].load)}) {
          if (leg_path.empty()) {
            continue;
          }
          if (auto attempt = evaluate_path(leg_path, SingleLoadFallback::kAllowTrunkWireSlew, min_cell_span_dbu, corner_id);
              attempt && (!upper || better_leg(*attempt, *upper))) {
            upper = std::move(attempt);
          }
        }
        if (upper) {
          std::vector<ClusterNode> combined;
          combined.reserve(1U + upper->suffix.size());
          combined.push_back(std::move(nodes.edit(corner_id)));
          combined.insert(combined.end(), std::make_move_iterator(upper->suffix.begin()), std::make_move_iterator(upper->suffix.end()));
          LegAttempt full{std::move(combined),    false, corner_wire_um + upper->total_wire_um, std::max(corner_snap_um, upper->max_snap_um), upper->overlap_um,
                          std::move(upper->paths)};
          if (!best || std::tuple{full.suffix.size(), full.total_wire_um} < std::tuple{best->suffix.size(), best->total_wire_um}) {
            best = std::move(full);
          }
        }
        nodes.resize(before);
        if (best) {
          continue;
        }
      }
      const ClockLoad corner_load{.access_geom = {.point = corner}};
      auto first_half = routing.path(input.source.point, corner_load);
      auto second_half = routing.path(corner, nodes[root].load);
      if (first_half.empty() || second_half.empty()) {
        continue;
      }
      if (first_half.back() == second_half.front()) {
        first_half.insert(first_half.end(), std::next(second_half.begin()), second_half.end());
      } else {
        first_half.insert(first_half.end(), second_half.begin(), second_half.end());
      }
      if (auto attempt = evaluate_path(first_half, SingleLoadFallback::kAllowTrunkWireSlew, min_cell_span_dbu);
          attempt && (!best || std::tuple{attempt->suffix.size(), attempt->total_wire_um} < std::tuple{best->suffix.size(), best->total_wire_um})) {
        best = std::move(attempt);
      }
    }
  }
  if (!best) {
    return nullptr;
  }
  auto leg = std::make_shared<BufferedLeg>(BufferedLeg{.stages = {}, .paths = std::move(best->paths), .occupied_id = 0U, .clean_default = clean_default});
  leg->stages.reserve(best->suffix.size());
  for (auto& node : best->suffix) {
    leg->stages.push_back(std::move(*node.driver));
  }
  return leg;
}

auto bufferLeg(const ClusterSynthInput& input, const RouteEstimator& routing, const DriverPlacement& placement, ClosureNodes& nodes, std::size_t root,
               double source_reach_dbu, double source_cap_share, OccupiedLegs& occupied, RootClosureCache& cache, const ElectricalFirstHop* first_hop = nullptr)
    -> std::optional<std::size_t>
{
  const auto load = nodes[root].load;
  const auto overlaps = [&](const LegPaths& paths) {
    return std::ranges::any_of(paths, [&](const auto& path) { return occupied.overlap(path, cache.min_cell_span_dbu) > 0.0; });
  };
  const auto evaluate
      = [&] { return evaluateBufferedLeg(input, routing, placement, nodes, root, source_reach_dbu, source_cap_share, occupied, cache, first_hop); };
  const auto leg = first_hop ? evaluate() : cache.bufferedLeg(load, source_reach_dbu, source_cap_share, occupied.id(), overlaps, evaluate);
  if (!leg) {
    return std::nullopt;
  }
  occupied.addLeg(*leg);
  for (const auto& driver : leg->stages) {
    PlacedCluster cluster{{0U}, driver};
    root = appendCluster(nodes, cluster, std::span(&root, 1U));
  }
  return root;
}

auto corridorFork(std::span<const Point<int>> a, std::span<const Point<int>> b) -> std::pair<Point<int>, double>
{
  auto fork = a.front();
  double prefix = 0.0;
  std::size_t i = 1U;
  std::size_t j = 1U;
  while (i < a.size() && j < b.size()) {
    const auto direction = [&](const Point<int>& end) -> std::pair<int, int> {
      return {(end.get_x() > fork.get_x()) - (end.get_x() < fork.get_x()), (end.get_y() > fork.get_y()) - (end.get_y() < fork.get_y())};
    };
    if (direction(a[i]) != direction(b[j])) {
      break;
    }
    const double da = ManhattanDbu(fork, a[i]);
    const double db = ManhattanDbu(fork, b[j]);
    fork = da <= db ? a[i] : b[j];
    prefix += std::min(da, db);
    i += static_cast<std::size_t>(da <= db);
    j += static_cast<std::size_t>(db <= da);
  }
  return {fork, prefix};
}

auto joinCorridor(const ClusterSynthInput& input, const RouteEstimator& routing, const DriverPlacement& placement, const StageTimingModel& timing,
                  std::array<ClockLoad, 2U> loads, const Point<int>& fork, const std::array<const std::vector<Point<int>>*, 2U>& paths,
                  RootClosureCache& repeater_reach) -> std::shared_ptr<const JoinedCorridor>
{
  std::vector<std::pair<std::size_t, DriverChoice>> hops;
  const double separate_dbu = pathDistances(*paths[0]).back() + pathDistances(*paths[1]).back();
  const auto dbu = routing.rc().dbu_per_um;
  std::array<double, 2U> tail_wire{};
  std::array<bool, 2U> stalled{};
  const double min_track_cap = routing.minFullTrackCapPerUm();
  std::array<double, 2U> direct_lengths{};
  std::vector<Point<int>> anchors{fork};
  if (input.source.default_port_cap_budget && !input.source.liberty) {
    // Try the shared entrance inside the port budget before placing
    // repeaters on the individual tails of the fork.
    const auto path = routing.repeaterPath(input.source.point, ClockLoad{.access_geom = {.point = fork}});
    if (path.size() >= 2U) {
      const auto distances = pathDistances(path);
      const auto& rc = routing.rc();
      const double cap_rate = routing.fullTrackExtensionCapPf(rc.dbu_per_um);
      const double end_cap = std::max(rc.capacitance_end_pf, rc.timing_capacitance_end_pf);
      for (const auto& master : timing.masters()) {
        const auto& cell = master.driver.liberty;
        if (!cell.timing_arc.positive_unate || cap_rate <= 0.0) {
          continue;
        }
        const double available = input.source.cap_limit_pf - cell.input_cap_pf - end_cap;
        if (available > 0.0) {
          const auto point = pathPoint(path, distances, std::min(distances.back(), available / cap_rate * dbu));
          if (std::ranges::find(anchors, point) == anchors.end()) {
            anchors.push_back(point);
          }
        }
      }
    }
  }
  for (std::size_t i = 0U; i < paths.size(); ++i) {
    const auto& path = *paths[i];
    const auto distances = pathDistances(path);
    direct_lengths[i] = distances.back() / dbu;
    const double reach = repeater_reach.reach(direct_lengths[i], &loads[i]);
    anchors.push_back(pathPoint(path, distances, distances.back() - reach * dbu));
  }
  while (true) {
    const double pair_span_um = ManhattanDbu(loads[0].access_geom.point, loads[1].access_geom.point) / dbu;
    const double pin_cap = loads[0].pin_cap_pf + loads[1].pin_cap_pf;
    const bool built = loads[0].kind == LoadKind::kBuiltBuffer || loads[1].kind == LoadKind::kBuiltBuffer;
    // Every legalized output has an HPWL at least as large as the load
    // separation. Use the same cap floor as certify(), without its reserve.
    const bool feasible = pair_span_um <= repeater_reach.max_pair_span_um && pin_cap <= repeater_reach.max_pair_safe_cap_pf
                          && (!built || min_track_cap <= 0.0 || pin_cap + pair_span_um * min_track_cap <= repeater_reach.max_pair_hard_cap_pf);
    std::optional<DriverChoice> best;
    for (const auto& anchor : std::span(anchors).first(feasible ? anchors.size() : 0U)) {
      auto choice = placement.selectAt(loads, input.source.polarity, anchor);
      if (!choice) {
        continue;
      }
      // The trunk has nonnegative wirelength. Reject a certified pair whose
      // tails and branch route already exhaust the separate-leg wire budget.
      if ((tail_wire[0] + tail_wire[1] + choice->route.wirelength_um) * dbu >= separate_dbu) {
        continue;
      }
      const auto trunk = routing.measure(input.source.point, std::span(&choice->load, 1U), input.source.pin_layers);
      // The common prefix can itself be repeated. Its direct cap only decides
      // whether bufferedRoots needs to build that prefix after joining the tails.
      if (!trunk || (tail_wire[0] + tail_wire[1] + trunk->wirelength_um + choice->route.wirelength_um) * dbu >= separate_dbu) {
        continue;
      }
      const double snap_um = localSnapBudgetUm(choice->placement.geometry, dbu, input.minimum_route_pitch_dbu / dbu);
      const bool progresses = std::ranges::all_of(std::views::iota(std::size_t{0}, loads.size()), [&](std::size_t leg) {
        const auto branch = routing.measure(choice->output, std::span(&loads[leg], 1U), choice->master->driver.output_layers);
        return branch && trunk->wirelength_um + branch->wirelength_um + tail_wire[leg] <= direct_lengths[leg] + snap_um;
      });
      if (progresses && (!best || choice->score_ns < best->score_ns)) {
        best = std::move(choice);
      }
    }
    if (best) {
      return std::make_shared<JoinedCorridor>(JoinedCorridor{std::move(hops), std::move(*best)});
    }
    if (fork == input.source.point) {
      break;
    }
    bool advanced = false;
    for (std::size_t i = 0U; i < loads.size(); ++i) {
      if (stalled[i]) {
        continue;
      }
      const auto& load = loads[i];
      const auto previous = routing.measure(fork, std::span(&load, 1U));
      auto hop = AdvanceIsolatedLoad(input, routing, placement, timing, load, fork, false, {}, &repeater_reach);
      const auto next = hop ? routing.measure(fork, std::span(&hop->load, 1U)) : std::nullopt;
      if (previous && next && std::round((previous->wirelength_um - next->wirelength_um) * dbu) >= input.minimum_route_pitch_dbu) {
        tail_wire[i] += hop->route.wirelength_um;
        loads[i] = hop->load;
        hops.emplace_back(i, std::move(*hop));
        advanced = true;
      } else {
        stalled[i] = true;
      }
    }
    if (!advanced || (tail_wire[0] + tail_wire[1]) * dbu >= separate_dbu) {
      break;
    }
    anchors.resize(1U);
  }
  return nullptr;
}

auto shareCorridors(const ClusterSynthInput& input, const RouteEstimator& routing, const DriverPlacement& placement, const StageTimingModel& timing,
                    ClosureNodes& nodes, LoadGroup& roots, std::vector<bool>& direct, bool multiway, RootClosureCache& repeater_reach,
                    std::map<CorridorKey, std::shared_ptr<const JoinedCorridor>>& trial_corridors, double minimum_shared_dbu = 0.0) -> void
{
  std::vector<std::vector<Point<int>>> paths;
  paths.reserve(roots.size());
  for (const auto root : roots) {
    paths.push_back(routing.path(input.source.point, nodes[root].load));
  }
  // Join disjoint pairs at this level so a shared corridor adds at most one branch stage.
  std::vector<std::tuple<double, std::size_t, std::size_t, Point<int>>> pairs;
  for (std::size_t i = 0; i < roots.size(); ++i) {
    if (direct[i] || paths[i].empty()) {
      continue;
    }
    for (std::size_t j = i + 1U; j < roots.size(); ++j) {
      if (direct[j] || paths[j].empty() || nodes[roots[i]].load.polarity != nodes[roots[j]].load.polarity) {
        continue;
      }
      const auto [fork, prefix] = corridorFork(paths[i], paths[j]);
      const auto junction = RectilinearJunction(input.source.point, paths[i].back(), paths[j].back());
      const double shared_dbu = ManhattanDbu(input.source.point, junction);
      if (junction != fork && shared_dbu > prefix && shared_dbu >= minimum_shared_dbu) {
        pairs.emplace_back(-shared_dbu, i, j, junction);
      }
      if (prefix >= std::max(input.minimum_route_pitch_dbu, minimum_shared_dbu)) {
        pairs.emplace_back(-prefix, i, j, fork);
      }
    }
  }
  std::ranges::stable_sort(pairs, {}, [](const auto& pair) { return std::tuple{std::get<0>(pair), std::get<1>(pair), std::get<2>(pair)}; });
  std::vector<bool> used(roots.size());
  std::vector<std::size_t> removed;
  for (const auto& [prefix, i, j, fork] : pairs) {
    if (used[i] || used[j]) {
      continue;
    }
    std::array legs{roots[i], roots[j]};
    const CorridorKey key{legs[0], legs[1], pointKey(fork)};
    const auto evaluate = [&] {
      return joinCorridor(input, routing, placement, timing, {nodes[legs[0]].load, nodes[legs[1]].load}, fork, {&paths[i], &paths[j]}, repeater_reach);
    };
    std::shared_ptr<const JoinedCorridor> joined;
    if (nodes.containsPrefix(legs[0]) && nodes.containsPrefix(legs[1])) {
      joined = repeater_reach.corridors.get(legs[0] ^ std::rotl(legs[1], 3) ^ pointHash(fork), key, evaluate);
    } else {
      auto [entry, added] = trial_corridors.try_emplace(key);
      if (added) {
        entry->second = evaluate();
      }
      joined = entry->second;
    }
    if (joined) {
      for (const auto& [leg, hop] : joined->hops) {
        PlacedCluster cluster{{0U}, hop};
        legs[leg] = appendCluster(nodes, cluster, std::span(&legs[leg], 1U));
      }
      PlacedCluster cluster{{0U, 1U}, joined->junction};
      roots[i] = appendCluster(nodes, cluster, legs);
      used[i] = used[j] = true;
      removed.push_back(j);
      while (multiway && nodes[roots[i]].children.size() < input.max_fanout) {
        const auto& hub = nodes[roots[i]];
        const double source_wire = placement.sourceDistanceUm(hub.load);
        std::optional<DriverChoice> best;
        std::size_t admitted = 0U;
        double best_wire = 0.0;
        auto loads = loadsOf(nodes, hub.children);
        for (std::size_t k = 0U; k < roots.size(); ++k) {
          if (direct[k] || used[k]) {
            continue;
          }
          const auto& child = nodes[roots[k]];
          loads.push_back(child.load);
          auto driver = placement.repositionRobustAt(*hub.driver, loads, hub.driver->output);
          loads.pop_back();
          if (!driver || !withinSkewBudget(hub.load, driver->load, input.target_skew_ns)) {
            continue;
          }
          const double wire = driver->route.wirelength_um + placement.sourceDistanceUm(driver->load);
          const double separate = hub.driver->route.wirelength_um + source_wire + placement.sourceDistanceUm(child.load);
          if (wire < separate && (!best || std::pair{driver->load.arrival_max_ns, wire} < std::pair{best->load.arrival_max_ns, best_wire})) {
            best = std::move(driver);
            best_wire = wire;
            admitted = k;
          }
        }
        if (!best) {
          break;
        }
        auto children = hub.children;
        children.push_back(roots[admitted]);
        const auto height = parentHeight(nodes, children);
        roots[i] = nodes.size();
        nodes.push_back({best->load, std::move(children), std::move(best), height});
        used[admitted] = true;
        removed.push_back(admitted);
      }
    }
  }
  std::ranges::sort(removed, std::greater{});
  for (const auto j : removed) {
    roots.erase(roots.begin() + static_cast<std::ptrdiff_t>(j));
    direct.erase(direct.begin() + static_cast<std::ptrdiff_t>(j));
  }
}

enum class CorridorSharing : std::uint8_t
{
  kSeparate,
  kPartial,
  kPairs,
  kMultiway
};

struct BufferedClosureTrial
{
  std::map<CorridorKey, std::shared_ptr<const JoinedCorridor>> corridors;
  std::map<std::size_t, std::optional<double>> direct;
  std::vector<ClockLoad> rejected_source_loads;
};

auto bufferedRoots(const ClusterSynthInput& input, const RouteEstimator& routing, const DriverPlacement& placement, const StageTimingModel& timing,
                   ClosureNodes& nodes, const LoadGroup& frontier, CorridorSharing sharing, RootClosureCache& repeater_reach, BufferedClosureTrial& trial,
                   double source_snap_dbu = 0.0, std::span<const std::size_t> preferred_direct = {}) -> LoadGroup
{
  const auto& rc = routing.rc();
  const auto* source = input.source.liberty ? &*input.source.liberty : nullptr;
  const bool check_early = needsSeparateEarlyTiming(input.source);
  std::vector<std::pair<double, std::size_t>> legal_direct;
  for (std::size_t index = 0U; index < frontier.size(); ++index) {
    const auto id = frontier[index];
    const auto& load = nodes[id].load;
    if (load.polarity != input.source.polarity) {
      if (sharing == CorridorSharing::kPartial) {
        continue;
      }
      return {};
    }
    const auto evaluate = [&]() -> std::optional<double> {
      const auto* receiver = load.receiver_cell;
      const auto route = repeater_reach.measureSourceLeg(load);
      if (!route) {
        return std::nullopt;
      }
      const double cap = std::max(input.source.full_track_cap_limit_pf ? route->physical_load_pf : route->fullTrackLoadPf(), route->timing_load_pf);
      const auto driver = source != nullptr ? StageTimingModel::evaluateDriver(*source, input.source.slew_ns, route->timing_load_pf, FastStaAnalysisKind::kLate)
                                            : std::optional<DriverTiming>{{.slew_ns = input.source.slew_ns}};
      bool early_legal = true;
      if (check_early) {
        const auto early_slew = input.source.early_slew_ns.value_or(input.source.slew_ns);
        const auto early_driver = source != nullptr ? StageTimingModel::evaluateDriver(*source, early_slew, route->timing_load_pf, FastStaAnalysisKind::kEarly)
                                                    : std::optional<DriverTiming>{{.slew_ns = early_slew}};
        early_legal = early_driver && driverLegal(source, *early_driver, input.max_slew_ns, input.source.electrical.slew_ns)
                      && load.acceptsSlew(StageTimingModel::evaluateChild(*early_driver, route->elmore_ns.front(), receiver).worst_slew_ns);
      }
      if (cap <= LoadConstrainedCap(input.source.cap_limit_pf, input.source.electrical.cap_forced, std::span(&load, 1U)) && driver
          && driverLegal(source, *driver, input.max_slew_ns, input.source.electrical.slew_ns) && early_legal
          && load.acceptsSlew(StageTimingModel::evaluateChild(*driver, route->elmore_ns.front(), receiver).worst_slew_ns)) {
        return cap;
      }
      return std::nullopt;
    };
    std::optional<double> cap;
    if (nodes.containsPrefix(id)) {
      cap = repeater_reach.direct.get(id, id, evaluate);
    } else {
      auto [entry, added] = trial.direct.try_emplace(id);
      if (added) {
        entry->second = evaluate();
      }
      cap = entry->second;
    }
    if (cap) {
      legal_direct.emplace_back(*cap, index);
    }
  }
  std::ranges::sort(legal_direct);
  std::vector<bool> direct(frontier.size());
  auto remaining = frontier.size();
  double remaining_cap = input.source.cap_limit_pf;
  if (!preferred_direct.empty()) {
    std::vector<ClockLoad> direct_loads;
    direct_loads.reserve(preferred_direct.size());
    for (const auto index : preferred_direct) {
      const auto candidate = std::ranges::find(legal_direct, index, &std::pair<double, std::size_t>::second);
      if (candidate == legal_direct.end()) {
        return {};
      }
      direct[index] = true;
      direct_loads.push_back(nodes[frontier[index]].load);
      legal_direct.erase(candidate);
    }
    const auto joined = routing.measure(input.source.point, direct_loads, input.source.pin_layers);
    if (!joined) {
      return {};
    }
    const double hard_limit
        = LoadConstrainedCap(input.source.full_track_cap_limit_pf.value_or(input.source.cap_limit_pf), input.source.electrical.cap_forced, direct_loads);
    const auto projected = RouteEstimator::projectedDriverLoadPf(*joined, hard_limit, true, false, true);
    if (projected > hard_limit) {
      return {};
    }
    remaining_cap -= std::max(joined->timing_load_pf, input.source.full_track_cap_limit_pf ? joined->physical_load_pf : projected);
    if (remaining_cap < 0.0) {
      return {};
    }
    remaining -= preferred_direct.size();
  }
  // Preserve cheap direct legs and give their unused budget to the long legs.
  for (const auto& [cap, index] : legal_direct) {
    if (cap > remaining_cap / static_cast<double>(remaining)) {
      break;
    }
    direct[index] = true;
    remaining_cap -= cap;
    --remaining;
  }
  if (remaining == 0U) {
    return frontier;
  }
  LoadGroup roots = frontier;
  if (sharing == CorridorSharing::kPairs || sharing == CorridorSharing::kMultiway) {
    shareCorridors(input, routing, placement, timing, nodes, roots, direct, sharing == CorridorSharing::kMultiway, repeater_reach, trial.corridors);
    if (roots.size() < frontier.size()) {
      if (close(input, routing, nodes, roots)) {
        return roots;
      }
      remaining = static_cast<std::size_t>(std::ranges::count(direct, false));
    } else {
      return {};
    }
  }
  const double cap_share = remaining_cap / static_cast<double>(remaining);
  const double wire_cap_per_um = input.source.full_track_cap_limit_pf ? std::max(rc.capacitance_per_um_pf, rc.timing_capacitance_per_um_pf)
                                                                      : routing.fullTrackExtensionCapPf(rc.dbu_per_um);
  const double end_cap = std::max(rc.capacitance_end_pf, rc.timing_capacitance_end_pf);
  const double pitch = input.minimum_route_pitch_dbu;
  const double min_wire_cap = wire_cap_per_um > 0.0 ? wire_cap_per_um * (pitch / rc.dbu_per_um) : 0.0;
  double repeater_cap = 0.0;
  double min_repeater_cap = std::numeric_limits<double>::infinity();
  for (const auto& master : timing.masters()) {
    const auto& cell = master.driver.liberty;
    if (!cell.timing_arc.positive_unate) {
      continue;
    }
    min_repeater_cap = std::min(min_repeater_cap, cell.input_cap_pf);
    if (cell.input_cap_pf + 2.0 * end_cap + min_wire_cap <= cap_share) {
      repeater_cap = std::max(repeater_cap, cell.input_cap_pf);
    }
  }
  if (!preferred_direct.empty() && min_repeater_cap + 2.0 * end_cap + min_wire_cap <= cap_share) {
    // Use the released gate capacitance for the incoming wire. The
    // repeater planner must still certify the selected cell's output leg.
    repeater_cap = min_repeater_cap;
  }
  const double available_cap = std::max(0.0, cap_share - repeater_cap - 2.0 * end_cap);
  const double source_reach_dbu = wire_cap_per_um > 0.0 ? std::floor((available_cap / wire_cap_per_um * rc.dbu_per_um - source_snap_dbu) / pitch) * pitch
                                                        : std::numeric_limits<double>::infinity();
  const double root_input_cap_limit = repeater_cap > 0.0 ? repeater_cap : cap_share;
  if (source_reach_dbu <= 0.0 || root_input_cap_limit < min_repeater_cap) {
    return {};
  }
  OccupiedLegs occupied;
  for (std::size_t index = 0U; index < roots.size(); ++index) {
    if (direct[index] || nodes[roots[index]].load.polarity != input.source.polarity) {
      continue;
    }
    const auto root = bufferLeg(input, routing, placement, nodes, roots[index], source_reach_dbu, root_input_cap_limit, occupied, repeater_reach);
    if (!root) {
      if (sharing == CorridorSharing::kPartial) {
        continue;
      }
      return {};
    }
    roots[index] = *root;
  }
  return roots;
}

auto sourceSnapDbu(const ClusterSynthInput& input, const StageTimingModel& timing) -> double
{
  // Stations target cell outputs. Reserve the row/site rounding and the
  // displacement from the legalized output to the input being driven.
  const double site_snap_dbu = siteSnapDbu(input);
  double pin_span_dbu = 0.0;
  for (const auto& master : timing.masters()) {
    if (master.driver.liberty.timing_arc.positive_unate) {
      const auto& geometry = master.driver.geometry;
      pin_span_dbu = std::max(pin_span_dbu, ManhattanDbu(geometry.input_offset_dbu, geometry.output_offset_dbu));
    }
  }
  return std::max(input.minimum_route_pitch_dbu, site_snap_dbu + pin_span_dbu);
}

auto electricalFirstHops(const ClusterSynthInput& input, const RouteEstimator& routing, const StageTimingModel& timing, std::size_t legs, double distance_dbu)
    -> std::vector<ElectricalFirstHop>
{
  const auto& rc = routing.rc();
  const double pitch = input.minimum_route_pitch_dbu;
  std::vector<ElectricalFirstHop> hops;
  for (const auto& master : timing.masters()) {
    const auto& cell = master.driver.liberty;
    if (!cell.timing_arc.positive_unate) {
      continue;
    }
    const ClockLoad receiver{.kind = LoadKind::kBuiltBuffer,
                             .pin_cap_pf = cell.input_cap_pf,
                             .slew_limit_ns = master.safe_input_slew_ns,
                             .receiver_cell = &cell,
                             .electrical = master.driver.input_limits};
    const auto legal = [&](double dbu) {
      const double length = dbu / rc.dbu_per_um;
      const double full_track_wire = routing.fullTrackExtensionCapPf(dbu);
      const double physical_wire = length > 0.0 ? rc.capacitance_per_um_pf * length + 2.0 * rc.capacitance_end_pf : 0.0;
      const double timing_wire = length > 0.0 ? rc.timing_capacitance_per_um_pf * length + 2.0 * rc.timing_capacitance_end_pf : 0.0;
      const double elmore = rc.resistance_per_um_ohm * length * (receiver.pin_cap_pf + std::midpoint(0.0, timing_wire)) * kOhmPfToNs;
      return sourceHopLegal(input, receiver, receiver.pin_cap_pf + physical_wire, receiver.pin_cap_pf + timing_wire, elmore, legs,
                            receiver.pin_cap_pf + full_track_wire);
    };
    if (!legal(0.0)) {
      continue;
    }
    double lo = 0.0;
    double hi = distance_dbu;
    if (legal(hi)) {
      lo = hi;
    } else {
      // At a fixed input slew, increasing routed RC raises the source load
      // and the receiver's wire slew. Solve to the routing grid.
      while (hi - lo > pitch) {
        const double mid = std::midpoint(lo, hi);
        if (legal(mid)) {
          lo = mid;
        } else {
          hi = mid;
        }
      }
    }
    hops.push_back({&master, legs, std::floor(lo / pitch) * pitch});
  }
  std::ranges::stable_sort(hops, [](const auto& a, const auto& b) {
    return std::pair{-a.reach_dbu, a.master->driver.liberty.input_cap_pf} < std::pair{-b.reach_dbu, b.master->driver.liberty.input_cap_pf};
  });
  return hops;
}

auto closeElectricalBuffered(const ClusterSynthInput& input, const RouteEstimator& routing, const DriverPlacement& placement, const StageTimingModel& timing,
                             ClosureNodes& nodes, const LoadGroup& frontier, RootClosureCache& cache, EntranceCloseAttempt* attempt = nullptr)
    -> std::optional<ClosedTree>
{
  if (frontier.empty() || frontier.size() > EffectiveRootMaxFanout(input)) {
    return std::nullopt;
  }
  double distance_dbu = 0.0;
  for (const auto id : frontier) {
    const auto& load = nodes[id].load;
    if (load.polarity != input.source.polarity) {
      return std::nullopt;
    }
    const auto path = routing.path(input.source.point, load);
    if (!path.empty()) {
      distance_dbu = std::max(distance_dbu, pathDistances(path).back());
    }
  }
  const auto hops = electricalFirstHops(input, routing, timing, frontier.size(), distance_dbu);
  if (hops.empty()) {
    return std::nullopt;
  }
  const auto before = nodes.size();
  const double cap_share = input.source.cap_limit_pf / static_cast<double>(frontier.size());
  const double snap_dbu = sourceSnapDbu(input, timing);
  for (const auto& hop : hops) {
    double reach = hop.reach_dbu;
    for (;;) {
      OccupiedLegs occupied;
      LoadGroup roots;
      for (const auto id : frontier) {
        const auto root = bufferLeg(input, routing, placement, nodes, id, reach, cap_share, occupied, cache, &hop);
        if (!root) {
          break;
        }
        roots.push_back(*root);
      }
      if (roots.size() == frontier.size()) {
        if (auto metrics = closeWithRepair(input, routing, placement, timing, nodes, roots, nullptr, nullptr, attempt)) {
          metrics->used_final_buffer_level = true;
          return ClosedTree{std::move(roots), std::move(*metrics)};
        }
      }
      nodes.resize(before);
      if (reach == 0.0) {
        break;
      }
      // The affine reach is a station estimate. If the legalized pins or
      // routed metal exceed it, reserve snap distance and then shorten the hop.
      const double reserved = reach == hop.reach_dbu ? reach - snap_dbu : 0.0;
      reach = reserved > 0.0 ? reserved : std::floor(std::midpoint(0.0, reach) / input.minimum_route_pitch_dbu) * input.minimum_route_pitch_dbu;
    }
  }
  return std::nullopt;
}

auto logElectricalSource(const ClusterSynthInput& input, const RouteEstimator& routing, std::span<const ClockLoad> roots, std::string_view trial) -> void
{
  if (!input.source.liberty || roots.empty()) {
    return;
  }
  const auto route = routing.measure(input.source.point, roots, input.source.pin_layers);
  if (!route) {
    return;
  }
  const auto& source = input.source;
  const auto bounds = LoadBounds(input.loads);
  const auto late = StageTimingModel::evaluateDriver(*source.liberty, source.slew_ns, route->timing_load_pf, FastStaAnalysisKind::kLate);
  const auto early_input = source.early_slew_ns.value_or(source.slew_ns);
  const auto early = StageTimingModel::evaluateDriver(*source.liberty, early_input, route->timing_load_pf, FastStaAnalysisKind::kEarly);
  if (!late || !early) {
    return;
  }
  const double limit = std::min(input.max_slew_ns, UsableElectricalLimit(source.liberty->output_slew_limit_ns).value_or(input.max_slew_ns));
  for (std::size_t i = 0; i < roots.size(); ++i) {
    const auto& child = roots[i];
    const auto elmore = route->elmore_ns[i];
    const auto late_child = StageTimingModel::evaluateChild(*late, elmore, child.receiver_cell);
    const auto early_child = StageTimingModel::evaluateChild(*early, elmore, child.receiver_cell);
    CTSLOG.info(Loc::current(), "UnifiedCluster source electrical ", trial, ": root=", input.root_net->get_name(), ", master=", source.liberty->cell_master,
                ", loads=", input.loads.size(), ", roots=", roots.size(), ", load_bbox_dbu=[", bounds.get_min_x(), ",", bounds.get_min_y(), ",",
                bounds.get_max_x(), ",", bounds.get_max_y(), "], source_dbu=[", source.point.get_x(), ",", source.point.get_y(), "], receiver_dbu=[",
                child.access_geom.point.get_x(), ",", child.access_geom.point.get_y(),
                "], receiver_master=", child.receiver_cell ? child.receiver_cell->cell_master : "", ", receiver_cap_pf=", child.pin_cap_pf,
                ", wire_um=", route->wirelength_um, ", cap_pf=[", route->physical_load_pf, ",", route->timing_load_pf,
                "], cap_limit_pf=", LoadConstrainedCap(source.cap_limit_pf, source.electrical.cap_forced, roots), ", elmore_ns=", elmore,
                ", late_input_slew_ns=[", source.slew_ns[0], ",", source.slew_ns[1], "], early_input_slew_ns=[", early_input[0], ",", early_input[1],
                "], late_driver_slew_ns=[", late->worst_slew_ns[0], ",", late->worst_slew_ns[1], "], early_driver_slew_ns=[", early->worst_slew_ns[0], ",",
                early->worst_slew_ns[1], "], driver_limit_ns=[", source.electrical.slew_ns[0].value_or(limit), ",",
                source.electrical.slew_ns[1].value_or(limit), "], late_child_slew_ns=[", late_child.worst_slew_ns[0], ",", late_child.worst_slew_ns[1],
                "], early_child_slew_ns=[", early_child.worst_slew_ns[0], ",", early_child.worst_slew_ns[1], "], child_limit_ns=[",
                child.electrical.slew_ns[0].value_or(child.slew_limit_ns), ",", child.electrical.slew_ns[1].value_or(child.slew_limit_ns), "]");
  }
}

enum class SourcePull : std::uint8_t
{
  kWithinLoads,
  kTowardSource
};

auto pullSourceRoots(const ClusterSynthInput& input, const RouteEstimator& routing, const DriverPlacement& placement, ClosureNodes& nodes, LoadGroup& roots,
                     RootOrigins& origins, DriverAnchorPullStats& stats, SourcePull mode) -> void;

auto closeBufferedCandidate(const ClusterSynthInput& input, const RouteEstimator& routing, const DriverPlacement& placement, const StageTimingModel& timing,
                            ClosureNodes& nodes, const LoadGroup& frontier, CorridorSharing sharing, RootClosureCache& repeater_reach,
                            BufferedClosureTrial& trial, std::span<const std::size_t> preferred_direct = {}) -> std::optional<ClosedTree>
{
  auto roots = bufferedRoots(input, routing, placement, timing, nodes, frontier, sharing, repeater_reach, trial, 0.0, preferred_direct);
  if (roots.empty()) {
    return std::nullopt;
  }
  DirectClosureRejections rejection;
  if (auto metrics = closeWithRepair(input, routing, placement, timing, nodes, roots, &rejection)) {
    metrics->used_final_buffer_level = roots != frontier;
    return ClosedTree{std::move(roots), std::move(*metrics)};
  }
  if (placement.usesPromotedReach() && rejection.projected_cap > 0U) {
    // A source that can drive the provisional route can still run out of
    // track headroom. Reprice the same entry drivers with shorter feed legs.
    const auto before_pull = nodes.size();
    auto compact = roots;
    RootOrigins origins;
    DriverAnchorPullStats pulls;
    for (const auto mode : {SourcePull::kWithinLoads, SourcePull::kTowardSource}) {
      pullSourceRoots(input, routing, placement, nodes, compact, origins, pulls, mode);
      if (auto metrics = closeWithRepair(input, routing, placement, timing, nodes, compact)) {
        metrics->used_final_buffer_level = compact != frontier;
        return ClosedTree{.roots = std::move(compact), .metrics = std::move(*metrics), .pulls = pulls};
      }
    }
    nodes.resize(before_pull);
  }
  if (input.source.liberty && (trial.rejected_source_loads.empty() || roots.size() < trial.rejected_source_loads.size())) {
    trial.rejected_source_loads = loadsOf(nodes, roots);
  }
  if (rejection.cap > 0U) {
    const auto before_retry = nodes.size();
    auto snapped
        = bufferedRoots(input, routing, placement, timing, nodes, frontier, sharing, repeater_reach, trial, sourceSnapDbu(input, timing), preferred_direct);
    if (!snapped.empty()) {
      if (auto metrics = closeWithRepair(input, routing, placement, timing, nodes, snapped)) {
        metrics->used_final_buffer_level = snapped != frontier;
        return ClosedTree{std::move(snapped), std::move(*metrics)};
      }
    }
    nodes.resize(before_retry);
  }
  if (roots.size() == 1U || !preferred_direct.empty()) {
    return std::nullopt;
  }

  // A shared entrance can drive the repeater inputs when their combined
  // load exceeds the source budget.
  std::vector<ClockLoad> loads;
  LoadGroup members;
  for (const auto root : roots) {
    members.push_back(loads.size());
    loads.push_back(nodes[root].load);
  }
  if (auto entrance = placement.selectAt(loads, input.source.polarity, input.source.point)) {
    PlacedCluster cluster{std::move(members), std::move(entrance)};
    LoadGroup joined{appendCluster(nodes, cluster, roots)};
    if (auto metrics = closeWithRepair(input, routing, placement, timing, nodes, joined)) {
      metrics->used_final_buffer_level = true;
      return ClosedTree{std::move(joined), std::move(*metrics)};
    }
  }
  return std::nullopt;
}

auto closeWithPreDriver(const ClusterSynthInput& input, const RouteEstimator& routing, const DriverPlacement& placement, const StageTimingModel& timing,
                        ClosureNodes& nodes, std::size_t root, std::span<const ElectricalFirstHop> first_hops, EntranceCloseAttempt& attempt)
    -> std::optional<ClosedTree>
{
  const auto child = nodes[root].load;
  const auto before = nodes.size();
  const int step = static_cast<int>(std::ceil(sourceSnapDbu(input, timing)));
  const auto& source = input.source.point;
  // A short leg can have no room for a corridor station. Probe the source
  // and adjacent sites directly, then validate the actual two routed nets.
  constexpr std::array<std::pair<int, int>, 9U> offsets{{{0, 0}, {1, 0}, {-1, 0}, {0, 1}, {0, -1}, {2, 0}, {-2, 0}, {0, 2}, {0, -2}}};
  for (const auto& hop : first_hops) {
    for (const auto& [dx, dy] : offsets) {
      const Point<int> target{source.get_x() + step * dx, source.get_y() + step * dy};
      auto driver = placement.selectRepeaterAt(child, target, input.source.cap_limit_pf, SingleLoadFallback::kAllow, hop.master);
      if (!driver) {
        continue;
      }
      PlacedCluster cluster{{0U}, std::move(driver)};
      LoadGroup roots{appendCluster(nodes, cluster, std::span(&root, 1U))};
      if (auto metrics = closeWithRepair(input, routing, placement, timing, nodes, roots, nullptr, nullptr, &attempt)) {
        metrics->used_final_buffer_level = true;
        return ClosedTree{std::move(roots), std::move(*metrics)};
      }
      nodes.resize(before);
    }
  }
  return std::nullopt;
}

// Each accepted hop must shorten the route by a routing pitch. Count
// the distinct advances available on the actual route, including the
// final sub-pitch distance to a pin.
auto entranceHopBudget(double distance_um, double pitch_um) -> std::size_t
{
  if (!std::isfinite(distance_um) || !(distance_um > 0.0) || !(pitch_um > 0.0)) {
    return 0U;
  }
  return static_cast<std::size_t>(std::ceil(distance_um / pitch_um));
}

auto entrancePlacementObstacles(RootClosureCache& cache) -> std::vector<ClockWireRect>
{
  std::vector<ClockWireRect> blocked;
  const auto clearance = static_cast<std::int64_t>(std::ceil(cache.min_cell_span_dbu));
  for (const auto& box : cache.obstacles()) {
    blocked.push_back({box.get_min_x() - clearance, box.get_min_y() - clearance, box.get_max_x() + clearance, box.get_max_y() + clearance});
  }
  if (const auto& region = cache.placementRegion()) {
    // Repeater stations outside the available rows cannot realize a detour.
    const auto left = static_cast<std::int64_t>(region->get_min_x());
    const auto right = static_cast<std::int64_t>(region->get_max_x());
    const auto bottom = static_cast<std::int64_t>(region->get_min_y());
    const auto top = static_cast<std::int64_t>(region->get_max_y());
    blocked.push_back({left - clearance, bottom - clearance, left, top + clearance});
    blocked.push_back({right, bottom - clearance, right + clearance, top + clearance});
    blocked.push_back({left - clearance, bottom - clearance, right + clearance, bottom});
    blocked.push_back({left - clearance, top, right + clearance, top + clearance});
  }
  return blocked;
}

auto advanceEntranceAroundPlacement(const ClusterSynthInput& input, const RouteEstimator& routing, const DriverPlacement& placement, RootClosureCache& cache,
                                    const ClockRouteObstacles& guide, const ClockLoad& load, const Point<int>& toward, std::span<const Point<int>> visited)
    -> std::optional<DriverChoice>
{
  const auto path = guide.route(toward, load.access_geom.point, true, true);
  const auto distances = pathDistances(path);
  const double length = distances.back();
  const double min_step = input.minimum_route_pitch_dbu;
  const double dbu = routing.rc().dbu_per_um;
  const double reach = std::min(length, std::max(cache.reach(length / dbu, &load) * dbu, cache.min_cell_span_dbu));
  // Each bisection consumes one bit of physical reach. Stop at the
  // routing pitch, including the final exactly representable step.
  for (int exponent = 0;; ++exponent) {
    const double step = std::ldexp(reach, -exponent);
    if (!(step > 0.0 && step >= min_step && std::isfinite(step))) {
      break;
    }
    const auto station = pathPoint(path, distances, length - step);
    const auto hop = cache.repeater(placement, load, station, std::numeric_limits<double>::infinity(), SingleLoadFallback::kAllow);
    if (!hop || std::ranges::find(visited, hop->load.access_geom.point) != visited.end()) {
      continue;
    }
    // The guide prices placement detours. Each new net is still certified
    // with the original electrical router and the actual snapped pins.
    const auto remaining = guide.route(toward, hop->load.access_geom.point, true, true);
    if (pathDistances(remaining).back() < length) {
      return hop;
    }
  }
  return std::nullopt;
}

auto convergeEntrancePair(const ClusterSynthInput& input, const RouteEstimator& routing, const DriverPlacement& placement, const StageTimingModel& timing,
                          auto& nodes, RootClosureCache& cache, LoadGroup& roots, const auto& select, const auto& append) -> bool
{
  const auto point = [&](auto id) { return nodes[id].load.access_geom.point; };
  std::vector<std::tuple<double, std::size_t, std::size_t>> candidates;
  for (std::size_t i = 0U; i < roots.size(); ++i) {
    for (std::size_t j = i + 1U; j < roots.size(); ++j) {
      if (nodes[roots[i]].load.polarity == nodes[roots[j]].load.polarity) {
        candidates.emplace_back(routing.distance(point(roots[i]), point(roots[j])), i, j);
      }
    }
  }
  std::ranges::sort(candidates);
  const auto before = nodes.size();
  for (const auto& [distance, i, j] : candidates) {
    LoadGroup pair{roots[i], roots[j]};
    std::array<std::vector<Point<int>>, 2U> visited{{{point(pair[0])}, {point(pair[1])}}};
    const auto phase = nodes[pair.front()].load.polarity;
    const double distance_um = distance / routing.rc().dbu_per_um;
    const auto hop_budget = entranceHopBudget(distance_um, input.minimum_route_pitch_dbu / routing.rc().dbu_per_um);
    double separation = distance;
    for (std::size_t step = 0U; step < hop_budget; ++step) {
      std::optional<DriverChoice> best;
      std::size_t moved = 0U;
      double remaining = separation;
      for (std::size_t leg = 0U; leg < pair.size(); ++leg) {
        const auto load = nodes[pair[leg]].load;
        const auto peer = point(pair[1U - leg]);
        const auto junction = RectilinearJunction(input.source.point, load.access_geom.point, peer);
        for (const auto& target : {junction, peer}) {
          auto hop = AdvanceIsolatedLoad(input, routing, placement, timing, load, target, true, visited[leg], &cache);
          if (!hop || hop->load.polarity != phase || std::ranges::find(visited[leg], hop->load.access_geom.point) != visited[leg].end()) {
            continue;
          }
          const auto candidate = routing.distance(hop->load.access_geom.point, peer);
          if (candidate < remaining) {
            remaining = candidate;
            moved = leg;
            best = std::move(hop);
          }
        }
      }
      if (!best) {
        break;
      }
      separation = remaining;
      visited[moved].push_back(best->load.access_geom.point);
      pair[moved] = append({pair[moved]}, std::move(*best));
      auto driver = select(pair, phase);
      if (!driver && phase != input.source.polarity) {
        driver = select(pair, input.source.polarity);
      }
      if (driver) {
        roots[i] = append(std::move(pair), std::move(*driver));
        roots.erase(roots.begin() + static_cast<std::ptrdiff_t>(j));
        return true;
      }
    }
    nodes.resize(before);
  }
  return false;
}

// A weak source may drive a single repeater even when that repeater cannot
// drive all of the existing legs. Build legal fan-in stages before trying
// the slew-limited electrical entrance again.
auto closeMultiStageEntrance(const ClusterSynthInput& input, const RouteEstimator& routing, const DriverPlacement& placement, const StageTimingModel& timing,
                             ClosureNodes& nodes, const LoadGroup& frontier, RootClosureCache& cache, BufferedClosureTrial& trial, bool recover = false)
    -> std::optional<ClosedTree>
{
  const auto before = nodes.size();
  const auto sharing = recover ? CorridorSharing::kPartial : CorridorSharing::kSeparate;
  auto roots = bufferedRoots(input, routing, placement, timing, nodes, frontier, sharing, cache, trial);
  if (roots.empty()) {
    nodes.resize(before);
    roots = frontier;
  }
  const auto initial_buffered = std::ranges::count_if(roots, [&](auto id) { return id >= before; });
  const auto distance = [&](const ClockLoad& load) {
    return std::pair{recover ? placement.sourceDistanceUm(load) : 0.0, ManhattanDbu(input.source.point, load.access_geom.point)};
  };
  const auto source_phase = input.source.polarity;
  const auto select = [&](const LoadGroup& group, Polarity phase) {
    const auto loads = loadsOf(nodes, group);
    auto driver = placement.selectAt(loads, phase, input.source.point);
    return driver ? std::move(driver) : placement.selectMerge(loads, phase);
  };
  const auto append = [&](LoadGroup children, DriverChoice driver) {
    const auto id = nodes.size();
    const auto height = parentHeight(nodes, children);
    nodes.push_back({driver.load, std::move(children), std::move(driver), height});
    return id;
  };
  EntranceCloseAttempt last_attempt;
  auto* attempt = recover ? &last_attempt : nullptr;
  const auto first_hops = recover ? electricalFirstHops(input, routing, timing, 1U, 0.0) : std::vector<ElectricalFirstHop>{};
  std::optional<ClockRouteObstacles> placement_guide;
  struct SourceLegProgress
  {
    std::size_t budget;
    std::vector<Point<int>> visited;
    bool following_guide = false;
  };
  std::map<std::size_t, SourceLegProgress> source_progress;
  std::size_t source_hops = 0U;
  std::size_t guided_source_hops = 0U;
  std::size_t source_hop_limit_hits = 0U;
  // Each iteration merges roots, converts a root to the source phase, or
  // advances along a route toward the source.
  for (;;) {
    if (auto metrics = closeWithRepair(input, routing, placement, timing, nodes, roots, nullptr, nullptr, attempt)) {
      metrics->used_final_buffer_level = true;
      return ClosedTree{std::move(roots), std::move(*metrics)};
    }
    if (auto closed = closeElectricalBuffered(input, routing, placement, timing, nodes, roots, cache, attempt)) {
      return closed;
    }
    if (recover && roots.size() == 1U && nodes[roots.front()].load.polarity == source_phase) {
      if (auto closed = closeWithPreDriver(input, routing, placement, timing, nodes, roots.front(), first_hops, last_attempt)) {
        return closed;
      }
    }

    std::ranges::sort(roots, {}, [&](auto id) {
      const auto& load = nodes[id].load;
      const auto& point = load.access_geom.point;
      return std::tuple{load.polarity, point.get_x(), point.get_y(), id};
    });
    LoadGroup next;
    next.reserve(roots.size());
    std::vector<bool> used(roots.size());
    for (std::size_t i = 0U; i < roots.size(); ++i) {
      if (used[i]) {
        continue;
      }
      const auto id = roots[i];
      const auto phase = nodes[id].load.polarity;
      LoadGroup group{id};
      std::optional<DriverChoice> driver;
      for (std::size_t j = i + 1U; j < roots.size() && group.size() < input.max_fanout; ++j) {
        if (nodes[roots[j]].load.polarity != phase) {
          break;
        }
        if (used[j]) {
          continue;
        }
        group.push_back(roots[j]);
        auto choice = select(group, phase);
        if (!choice && phase != source_phase) {
          choice = select(group, source_phase);
        }
        if (choice) {
          driver = std::move(choice);
          used[j] = true;
        } else {
          group.pop_back();
        }
      }
      next.push_back(driver ? append(std::move(group), std::move(*driver)) : id);
    }
    if (next.size() < roots.size()) {
      roots = std::move(next);
      continue;
    }

    bool advanced = false;
    for (auto& id : roots) {
      const auto load = nodes[id].load;
      if (load.polarity != source_phase) {
        if (auto inverter = select({id}, source_phase)) {
          id = append({id}, std::move(*inverter));
          advanced = true;
          continue;
        }
      }
      // The ordinary attempt has already searched a direct singleton leg.
      // Recovery can still use a different placement corridor.
      if (!recover && roots.size() == 1U && load.polarity == source_phase) {
        break;
      }
      std::span<const Point<int>> history;
      SourceLegProgress* progress = nullptr;
      const auto old_distance = distance(load);
      if (recover) {
        auto entry = source_progress.find(id);
        if (entry == source_progress.end()) {
          entry = source_progress
                      .emplace(id, SourceLegProgress{entranceHopBudget(old_distance.first, input.minimum_route_pitch_dbu / routing.rc().dbu_per_um),
                                                     {load.access_geom.point}})
                      .first;
        }
        if (entry->second.visited.size() > entry->second.budget) {
          ++source_hop_limit_hits;
          continue;
        }
        history = entry->second.visited;
        progress = &entry->second;
      }
      auto hop = progress && progress->following_guide
                     ? std::optional<DriverChoice>{}
                     : AdvanceIsolatedLoad(input, routing, placement, timing, load, input.source.point, true, history, &cache);
      if (hop
          && (hop->load.polarity != load.polarity || distance(hop->load) >= old_distance
              || std::ranges::find(history, hop->load.access_geom.point) != history.end())) {
        hop.reset();
      }
      if (!hop && progress) {
        if (!placement_guide) {
          const auto blocked = entrancePlacementObstacles(cache);
          placement_guide.emplace(blocked, blocked, blocked);
        }
        hop = advanceEntranceAroundPlacement(input, routing, placement, cache, *placement_guide, load, input.source.point, history);
        if (hop) {
          progress->following_guide = true;
          ++guided_source_hops;
        }
      }
      if (hop) {
        const auto old = id;
        id = append({id}, std::move(*hop));
        if (recover) {
          auto entry = source_progress.extract(old);
          entry.key() = id;
          entry.mapped().visited.push_back(nodes[id].load.access_geom.point);
          source_progress.insert(std::move(entry));
          ++source_hops;
        }
        advanced = true;
      }
    }
    if (advanced) {
      continue;
    }

    const auto merge_via_junction = [&] {
      if (input.max_fanout < 2U) {
        return false;
      }
      for (std::size_t i = 0U; i < roots.size(); ++i) {
        const auto load = nodes[roots[i]].load;
        for (std::size_t j = 0U; j < roots.size(); ++j) {
          if (i == j || load.polarity != nodes[roots[j]].load.polarity) {
            continue;
          }
          const auto junction = RectilinearJunction(input.source.point, load.access_geom.point, nodes[roots[j]].load.access_geom.point);
          auto hop = AdvanceIsolatedLoad(input, routing, placement, timing, load, junction, false, {}, &cache);
          if (!hop) {
            continue;
          }
          const auto trial_start = nodes.size();
          const auto child = append({roots[i]}, std::move(*hop));
          LoadGroup pair{child, roots[j]};
          auto driver = select(pair, load.polarity);
          if (!driver && load.polarity != source_phase) {
            driver = select(pair, source_phase);
          }
          if (driver) {
            roots[i] = append(std::move(pair), std::move(*driver));
            roots.erase(roots.begin() + static_cast<std::ptrdiff_t>(j));
            return true;
          }
          nodes.resize(trial_start);
        }
      }
      return false;
    };
    if (merge_via_junction()
        || (recover && input.max_fanout >= 2U && convergeEntrancePair(input, routing, placement, timing, nodes, cache, roots, select, append))) {
      continue;
    }
    if (recover) {
      std::ostringstream distances;
      std::ostringstream points;
      for (const auto root : roots) {
        const auto& load = nodes[root].load;
        const auto separator = root == roots.front() ? "" : ",";
        distances << separator << placement.sourceDistanceUm(load);
        points << separator << '[' << load.access_geom.point.get_x() << ',' << load.access_geom.point.get_y() << ']';
      }
      const auto& rejection = last_attempt.rejections;
      CTSLOG.warn(Loc::current(), "UnifiedCluster multi-stage entrance failed: root=", input.root_net->get_name(),
                  ", initial_buffered_roots=", initial_buffered, ", final_roots_size=", roots.size(), ", final_root_distances_um=[", distances.str(),
                  "], last_close_rejections={fanout=", rejection.fanout, ", polarity=", rejection.polarity, ", route=", rejection.route,
                  ", cap=", rejection.cap, ", driver_model=", rejection.driver_model, ", driver_slew=", rejection.driver_slew,
                  ", child_slew=", rejection.child_slew,
                  "}, last_failed_stage=", last_attempt.failed_stage ? std::to_string(*last_attempt.failed_stage) : "none",
                  ", electrical_first_hops_count=", first_hops.size(), ", source_hops=", source_hops, ", guided_source_hops=", guided_source_hops,
                  ", source_hop_limit_hits=", source_hop_limit_hits, ", final_root_points=[", points.str(), ']');
    }
    nodes.resize(before);
    return std::nullopt;
  }
}

auto closeBuffered(const ClusterSynthInput& input, const RouteEstimator& routing, const DriverPlacement& placement, const StageTimingModel& timing,
                   ClosureNodes& nodes, const LoadGroup& frontier, RootClosureCache& repeater_reach, bool prefer_shallow) -> std::optional<ClosedTree>
{
  const auto before = nodes.size();
  std::optional<ClosedTree> best;
  std::vector<ClusterNode> suffix;
  double best_exterior = std::numeric_limits<double>::infinity();
  BufferedClosureTrial trial;
  const bool shares_port_corridor = input.source.default_port_cap_budget && !input.source.liberty;
  const bool compare_exterior = placement.usesPromotedReach() && frontier.size() <= input.max_fanout;
  const auto better = [&](const ClosedTree& trial, const ClosedTree& current) {
    if (prefer_shallow || placement.pricesPromotedPartitions() || placement.usesPromotedReach()) {
      const auto a = std::ranges::max(trial.metrics.depths);
      const auto b = std::ranges::max(current.metrics.depths);
      if (a != b) {
        return a < b;
      }
    }
    return BetterClosure(trial, current, input.target_skew_ns, true);
  };
  const auto retain = [&](std::optional<ClosedTree> candidate, ClosureNodes& candidate_nodes) {
    if (candidate && compare_exterior) {
      // Compare the completed source forests. A legal compaction can make a
      // buffered alternative shallower and reclaim a shared exterior run.
      std::vector<ClusterNode> compact;
      compact.reserve(candidate_nodes.size());
      for (std::size_t id = 0U; id < candidate_nodes.size(); ++id) {
        compact.push_back(candidate_nodes[id]);
      }
      CompactClosedTree(input, routing, placement, timing, compact, *candidate);
      const double exterior = TrunkExtensionDbu(compact, candidate->roots);
      const auto cost = [](const ClosedTree& closure, double extension) {
        return std::tuple{std::ranges::max(closure.metrics.depths), extension, closure.metrics.weighted_arrival_sum_ns};
      };
      if (!best || cost(*candidate, exterior) < cost(*best, best_exterior)) {
        best = std::move(candidate);
        best_exterior = exterior;
        suffix.assign(std::make_move_iterator(compact.begin() + static_cast<std::ptrdiff_t>(before)), std::make_move_iterator(compact.end()));
      }
    } else if (candidate && (!best || better(*candidate, *best))) {
      best = std::move(candidate);
      suffix = candidate_nodes.takeSuffix(before);
    }
    candidate_nodes.resize(before);
  };
  // Adjacent closure trials use the configured team size. Shrinking this
  // team can leave retiring workers live while the next trial grows it again.
  const auto workers = static_cast<int>(Wrapper::queryParallelWorkerCount());
  if (omp_get_level() == 0 && workers > 1 && frontier.size() >= static_cast<std::size_t>(workers)) {
    ClosureTimingCache timing_cache(before);
    auto separate_nodes = nodes.fork(nodes.timingCache() ? &timing_cache : nullptr);
    BufferedClosureTrial separate_trial;
    std::array<std::optional<ClosedTree>, 2U> results;
    std::array<std::exception_ptr, 2U> errors;
#pragma omp parallel for schedule(static) num_threads(workers)
    for (int variant = 0; variant < 2; ++variant) {
      try {
        const bool separate = variant == 1;
        results[variant]
            = closeBufferedCandidate(input, routing, placement, timing, separate ? separate_nodes : nodes, frontier,
                                     separate ? CorridorSharing::kSeparate : CorridorSharing::kPairs, repeater_reach, separate ? separate_trial : trial);
      } catch (...) {
        errors[variant] = std::current_exception();
      }
    }
    for (const auto& error : errors) {
      if (error) {
        std::rethrow_exception(error);
      }
    }
    retain(std::move(results[0]), nodes);
    retain(std::move(results[1]), separate_nodes);
    trial.direct.merge(separate_trial.direct);
    if (trial.rejected_source_loads.empty()
        || (!separate_trial.rejected_source_loads.empty() && separate_trial.rejected_source_loads.size() < trial.rejected_source_loads.size())) {
      trial.rejected_source_loads = std::move(separate_trial.rejected_source_loads);
    }
  } else {
    for (const auto sharing : {CorridorSharing::kPairs, CorridorSharing::kSeparate}) {
      retain(closeBufferedCandidate(input, routing, placement, timing, nodes, frontier, sharing, repeater_reach, trial), nodes);
    }
  }
  if (shares_port_corridor && frontier.size() > kMinBranchFanout) {
    retain(closeBufferedCandidate(input, routing, placement, timing, nodes, frontier, CorridorSharing::kMultiway, repeater_reach, trial), nodes);
  }
  if (shares_port_corridor && (placement.pricesPromotedPartitions() || placement.usesPromotedReach()) && frontier.size() > 1U) {
    const auto deepest = nodes[*std::ranges::max_element(frontier, {}, [&](std::size_t id) { return nodes[id].height; })].height;
    const auto regular_depth = best ? std::ranges::max(best->metrics.depths) : std::numeric_limits<std::size_t>::max();
    // A fixed equal cap share can add a stage to the deepest subtree even
    // when it can fit alongside the cheaper buffered legs. Give it first
    // claim on the port and certify the actual joint source route.
    if (regular_depth > deepest) {
      LoadGroup highest;
      for (std::size_t i = 0U; i < frontier.size(); ++i) {
        if (nodes[frontier[i]].height == deepest) {
          highest.push_back(i);
        }
      }
      const auto try_direct = [&](std::span<const std::size_t> direct) {
        for (const auto sharing : {CorridorSharing::kSeparate, CorridorSharing::kMultiway}) {
          auto candidate = closeBufferedCandidate(input, routing, placement, timing, nodes, frontier, sharing, repeater_reach, trial, direct);
          if (candidate && std::ranges::max(candidate->metrics.depths) >= regular_depth) {
            candidate.reset();
          }
          retain(std::move(candidate), nodes);
        }
      };
      if (highest.size() > 1U) {
        try_direct(highest);
      }
      for (const auto i : highest) {
        try_direct(std::span(&i, 1U));
      }
    }
  }
  // A single geometric trunk has a shared entrance. Price the source's
  // actual slew-qualified driver choices if the ordinary leg adds depth.
  if (best && repeater_reach.geometric_trunk && input.source.liberty && frontier.size() == 1U
      && best->metrics.max_path_depth > nodes[frontier.front()].height + 1U) {
    const auto root = frontier.front();
    const auto distance = ManhattanDbu(input.source.point, nodes[root].load.access_geom.point);
    const auto hops = electricalFirstHops(input, routing, timing, 1U, distance);
    EntranceCloseAttempt attempt;
    retain(closeWithPreDriver(input, routing, placement, timing, nodes, root, hops, attempt), nodes);
    if (best->metrics.max_path_depth > nodes[root].height + 1U) {
      retain(closeElectricalBuffered(input, routing, placement, timing, nodes, frontier, repeater_reach), nodes);
    }
  }
  if (!best) {
    best = closeElectricalBuffered(input, routing, placement, timing, nodes, frontier, repeater_reach);
    if (!best) {
      best = closeMultiStageEntrance(input, routing, placement, timing, nodes, frontier, repeater_reach, trial);
    }
    if (best) {
      logElectricalSource(input, routing, trial.rejected_source_loads, "rejected");
      logElectricalSource(input, routing, loadsOf(nodes, best->roots), "recovered");
    }
    return best;
  }
  nodes.appendSuffix(std::move(suffix));
  return best;
}

auto sourceClosureLoadPf(const ClusterSynthInput& input, const RouteEstimator& routing, std::span<const ClockLoad> loads) -> double
{
  const auto route = routing.measure(input.source.point, loads, input.source.pin_layers);
  if (!route) {
    return std::numeric_limits<double>::infinity();
  }
  const auto limit = LoadConstrainedCap(input.source.full_track_cap_limit_pf.value_or(input.source.cap_limit_pf), input.source.electrical.cap_forced, loads);
  return std::max(route->timing_load_pf, RouteEstimator::projectedDriverLoadPf(*route, limit, true, false, input.source.default_port_cap_budget));
}

auto pullSourceRoots(const ClusterSynthInput& input, const RouteEstimator& routing, const DriverPlacement& placement, ClosureNodes& nodes, LoadGroup& roots,
                     RootOrigins& origins, DriverAnchorPullStats& stats, SourcePull mode) -> void
{
  struct RootLeg
  {
    std::size_t index;
    Point<int> anchor;
    Point<int> origin;
    double wirelength_um;
    double area_um2;
  };
  const bool within_loads = mode == SourcePull::kWithinLoads;
  const bool priced_source = routing.hasPinAccessObstructions() && routing.hasSpatialCoupling() && !placement.usesPromotedReach();
  auto root_loads = priced_source ? loadsOf(nodes, roots) : std::vector<ClockLoad>{};
  double retained_cap = priced_source ? sourceClosureLoadPf(input, routing, root_loads) : 0.0;
  std::vector<RootLeg> legs;
  for (std::size_t index = 0U; index < roots.size(); ++index) {
    const auto& root = nodes[roots[index]];
    if (root.load.kind != LoadKind::kBuiltBuffer || !root.driver || root.children.empty()) {
      continue;
    }
    const auto anchor = within_loads ? LoadBounds(loadsOf(nodes, root.children)).clamp(input.source.point) : input.source.point;
    if (anchor == root.driver->output) {
      continue;
    }
    auto& counts = isLeafDriver(nodes, root) ? stats.leaf : stats.trunk;
    ++counts.offered;
    if (const auto leg = routing.measure(input.source.point, std::span(&root.load, 1U), input.source.pin_layers)) {
      legs.push_back({index, anchor, root.driver->output, leg->wirelength_um, root.driver->master->driver.liberty.area_um2});
    } else {
      ++stats.leg_not_shorter;
    }
  }
  std::ranges::sort(legs, {}, [](const RootLeg& leg) -> std::pair<double, std::size_t> { return {-leg.wirelength_um, leg.index}; });

  struct Trial
  {
    DriverChoice driver;
    std::tuple<double, double, double, double, double, double, double> rank;
    bool partial;
  };
  for (const auto& [index, anchor, origin, original_wire, area_limit] : legs) {
    const auto id = roots[index];
    const auto children = nodes[id].children;
    const auto child_loads = loadsOf(nodes, children);
    const auto polarity = nodes[id].load.polarity;
    const double source_limit = priced_source ? LoadConstrainedCap(input.source.full_track_cap_limit_pf.value_or(input.source.cap_limit_pf),
                                                                   input.source.electrical.cap_forced, root_loads)
                                              : 0.0;
    const auto crossings = [&](const DriverChoice& driver) {
      return input.source.liberty
                 ? routing.pinAccessCrossingUm(input.source.point, driver.load.access_geom.point) + routing.trunkPinAccessCrossingUm(driver.output, child_loads)
                 : 0.0;
    };
    const double original_crossings = crossings(*nodes[id].driver);
    auto& counts = isLeafDriver(nodes, nodes[id]) ? stats.leaf : stats.trunk;
    std::optional<Trial> winner;
    const auto evaluate = [&](const Point<int>& point) -> void {
      auto moved = placement.selectRobustAt(child_loads, polarity, point);
      if (!moved || moved->pin_access_detours > nodes[id].driver->pin_access_detours
          || (!placement.usesPromotedReach() && routing.blocksPinAccessMove(origin, moved->output))
          || (within_loads && moved->master->driver.liberty.area_um2 > area_limit)) {
        return;
      }
      const auto leg = routing.measure(input.source.point, std::span(&moved->load, 1U), input.source.pin_layers);
      if (!leg || leg->wirelength_um >= original_wire) {
        return;
      }
      const auto bounds = LoadBounds(child_loads);
      if (!isLeafDriver(nodes, nodes[id]) && bounds.clamp(moved->output) != moved->output) {
        const auto& master = *moved->master;
        const auto limit = LoadConstrainedCap(master.hard_cap_pf, master.driver.output_limits.cap_forced, child_loads);
        if (moved->route.fullTrackLoadPf() + moved->route.exterior_route_reserve_pf > limit) {
          return;
        }
      }
      double joint_cap = 0.0;
      if (priced_source) {
        const auto old = std::exchange(root_loads[index], moved->load);
        joint_cap = sourceClosureLoadPf(input, routing, root_loads);
        root_loads[index] = old;
        if (joint_cap > retained_cap) {
          return;
        }
      }
      const double crossing_um = crossings(*moved);
      if (crossing_um > original_crossings) {
        return;
      }
      const auto rank = std::tuple{std::max(0.0, joint_cap - source_limit),
                                   crossing_um,
                                   joint_cap,
                                   leg->wirelength_um,
                                   moved->route.wirelength_um + leg->wirelength_um,
                                   moved->load.arrival_max_ns,
                                   within_loads ? 0.0 : moved->master->driver.liberty.area_um2};
      if (!winner || rank < winner->rank) {
        winner = Trial{std::move(*moved), rank, point != anchor};
      }
    };

    auto target = anchor;
    if (priced_source && !within_loads) {
      const auto cap_per_dbu = routing.fullTrackExtensionCapPf(1.0);
      if (cap_per_dbu > 0.0 && std::isfinite(retained_cap)) {
        const auto deficit_dbu = std::max(0.0, retained_cap - source_limit) / cap_per_dbu;
        const auto placement_step = std::max(input.minimum_route_pitch_dbu, CellSpanDbu(nodes[id].driver->placement.geometry));
        target = PullToward(origin, anchor, deficit_dbu + placement_step);
      }
    }
    evaluate(target);
    const auto mid = midpoint(origin, target);
    if (!within_loads) {
      const auto near_source = midpoint(mid, target);
      if (near_source != origin && near_source != mid && near_source != target) {
        evaluate(near_source);
      }
    }
    if (mid != origin && mid != target) {
      evaluate(mid);
    }
    const auto quarter = midpoint(origin, mid);
    if (quarter != origin && quarter != mid && quarter != target) {
      evaluate(quarter);
    }
    if (winner) {
      if (priced_source) {
        root_loads[index] = winner->driver.load;
        retained_cap = std::get<2>(winner->rank);
      }
      const auto pulled_id = nodes.size();
      nodes.push_back({winner->driver.load, children, std::move(winner->driver), nodes[id].height});
      origins.emplace(pulled_id, originOf(origins, id));
      roots[index] = pulled_id;
      ++counts.accepted;
      if (winner->partial) {
        ++stats.partial_accepted;
      }
    }
  }
}

// Find legal root hubs along the source corridor. A two-hub candidate can
// share a long prefix on the port net, so only close() applies the joint budget.
auto entranceDrivers(const ClusterSynthInput& input, const RouteEstimator& routing, const DriverPlacement& placement, std::span<const ClockLoad> loads,
                     double source_cap, const RootClosureCache& cache) -> std::vector<DriverChoice>
{
  std::vector<DriverChoice> drivers;
  const auto dbu = routing.rc().dbu_per_um;
  const auto upstream_rate = routing.minWireCapPerUm();
  const auto downstream_rate = routing.minFullTrackCapPerUm();
  const bool has_built = std::ranges::any_of(loads, [](const auto& load) { return load.kind == LoadKind::kBuiltBuffer; });
  // Any legal hub must bridge the source-to-load distance using its input
  // wire, its pin span and its output wire. Multi-load choices always use
  // robust certification. Built loads also impose the full-track cap bound.
  auto drive_um = loads.size() > 1U ? cache.max_driver_wire_um : std::numeric_limits<double>::infinity();
  if (has_built && downstream_rate > 0.0) {
    drive_um = std::min(drive_um, cache.max_driver_cap_pf / downstream_rate);
  }
  if (upstream_rate > 0.0 && dbu > 0.0) {
    const double reach_um = source_cap / upstream_rate + cache.max_pin_span_dbu / dbu + drive_um;
    // Leave exact-boundary cases to the router, whose per-segment sums can
    // round differently from the Manhattan bound.
    if (std::ranges::any_of(loads, [&](const auto& load) {
          const auto distance_um = ManhattanDbu(input.source.point, load.access_geom.point) / dbu;
          return distance_um - reach_um > std::numeric_limits<double>::epsilon() * distance_um * (loads.size() + 1U);
        })) {
      return drivers;
    }
  }
  auto center = placement.selectMerge(loads, input.source.polarity);
  if (!center) {
    return drivers;
  }
  const auto evaluate = [&](DriverChoice candidate) -> bool {
    const auto& load = candidate.load;
    const auto upstream = routing.measure(input.source.point, std::span(&load, 1U), input.source.pin_layers);
    if (!upstream
        || std::max(input.source.full_track_cap_limit_pf ? upstream->physical_load_pf : upstream->fullTrackLoadPf(), upstream->timing_load_pf) > source_cap) {
      return false;
    }
    if (std::ranges::none_of(drivers, [&](const auto& existing) { return existing.output == candidate.output; })) {
      drivers.push_back(std::move(candidate));
    }
    return true;
  };
  if (evaluate(*center)) {
    return drivers;
  }
  const auto cap_rate = routing.fullTrackExtensionCapPf(routing.rc().dbu_per_um);
  if (!(cap_rate > 0.0)) {
    return drivers;
  }
  const double pin_cap = center->master->driver.liberty.input_cap_pf;
  const double min_step = std::max(input.minimum_route_pitch_dbu, CellSpanDbu(center->placement.geometry));
  const auto radial = routing.repeaterPath(input.source.point, center->load);
  const auto horizontal = routing.path(input.source.point, center->load);
  const auto vertical = routing.alternatePath(input.source.point, center->load);
  const auto search = [&](const std::vector<Point<int>>& path) {
    if (path.size() < 2U) {
      return;
    }
    const auto distances = RoutePathDistances(path);
    const double estimate = std::clamp((source_cap - pin_cap) / cap_rate * routing.rc().dbu_per_um, 0.0, distances.back());
    const auto try_site = [&](double position) -> std::optional<bool> {
      const auto anchor = RoutePathPoint(path, distances, position);
      auto candidate = placement.selectAt(loads, input.source.polarity, anchor);
      return candidate ? std::optional{evaluate(std::move(*candidate))} : std::nullopt;
    };
    try_site(estimate);
    double low = 0.0;
    double high = distances.back();
    while (high - low > min_step) {
      const double trial = std::midpoint(low, high);
      if (const auto legal = try_site(trial); legal && !*legal) {
        high = trial;
      } else {
        low = trial;
      }
    }
  };
  search(radial);
  if (horizontal != radial) {
    search(horizontal);
  }
  if (vertical != radial && vertical != horizontal) {
    search(vertical);
  }
  return drivers;
}

auto sourceFacingEntrance(const ClusterSynthInput& input, const RouteEstimator& routing, const DriverPlacement& placement, std::span<const ClockLoad> loads,
                          const DriverChoice& center) -> DriverChoice
{
  const double limit = input.source.full_track_cap_limit_pf.value_or(input.source.cap_limit_pf);
  const auto source_rank = [&](const DriverChoice& driver) {
    const auto route = routing.measure(input.source.point, std::span(&driver.load, 1U), input.source.pin_layers);
    const auto cap = route ? std::max(route->fullTrackLoadPf(), route->timing_load_pf) : std::numeric_limits<double>::infinity();
    const double crossing_um = input.source.liberty ? routing.pinAccessCrossingUm(input.source.point, driver.load.access_geom.point)
                                                          + routing.trunkPinAccessCrossingUm(driver.output, loads)
                                                    : 0.0;
    return std::tuple{std::max(0.0, cap - limit), crossing_um, cap, driver.load.arrival_max_ns, driver.master->driver.liberty.area_um2};
  };
  auto best = center;
  auto best_rank = source_rank(best);
  const auto consider = [&](const Point<int>& anchor) {
    auto candidate = placement.selectMergeAt(loads, center.load.polarity, anchor);
    if (!candidate || candidate->pin_access_detours > center.pin_access_detours) {
      return false;
    }
    const auto rank = source_rank(*candidate);
    if (rank < best_rank) {
      best_rank = rank;
      best = std::move(*candidate);
    }
    return true;
  };
  if (consider(input.source.point) && std::get<1>(best_rank) == 0.0) {
    return best;
  }
  const auto step = std::max(input.minimum_route_pitch_dbu, CellSpanDbu(center.placement.geometry));
  const auto radial = routing.repeaterPath(input.source.point, center.load);
  const auto orthogonal = routing.path(input.source.point, center.load);
  const auto alternate = routing.alternatePath(input.source.point, center.load);
  const auto search = [&](const auto& path) {
    if (path.size() < 2U) {
      return;
    }
    const auto distances = RoutePathDistances(path);
    double lo = 0.0;
    double hi = distances.back();
    while (hi - lo > step) {
      const auto probe = std::midpoint(lo, hi);
      if (consider(RoutePathPoint(path, distances, probe))) {
        hi = probe;
      } else {
        lo = probe;
      }
    }
  };
  search(radial);
  if (orthogonal != radial) {
    search(orthogonal);
  }
  if (alternate != radial && alternate != orthogonal) {
    search(alternate);
  }
  return best;
}

// A narrow partition can insert at most one hub above the frontier. Its
// child leaf drivers can move, but absorption cannot split their terminal
// groups. Even with free pin loads upstream, the source and hub wires and
// two pin spans bound how far a leaf output can move from the source.
auto unreachableNarrowLeaf(const ClusterSynthInput& input, const RouteEstimator& routing, const RootClosureCache& cache, std::span<const ClusterNode> nodes,
                           const LoadGroup& frontier) -> bool
{
  const double dbu = routing.rc().dbu_per_um;
  const double full = routing.minFullTrackCapPerUm();
  const double ground = routing.minWireCapPerUm();
  if (!(dbu > 0.0 && full > 0.0 && ground > 0.0 && cache.max_driver_cap_pf > 0.0))
    return false;
  const double source = input.source.full_track_cap_limit_pf.value_or(input.source.cap_limit_pf);
  const double reach = (source + cache.max_driver_cap_pf) * dbu / full + 2.0 * cache.max_pin_span_dbu;
  for (const auto id : frontier) {
    const auto& leaf = nodes[id];
    if (!leaf.driver || leaf.children.empty() || !isLeafDriver(nodes, leaf))
      continue;
    const auto terminals = loadsOf(nodes, leaf.children);
    const auto bounds = LoadBounds(terminals);
    const double outside = ManhattanDbu(input.source.point, bounds.clamp(input.source.point));
    const double span = ManhattanDbu(bounds.get_lower_left(), bounds.get_upper_right());
    double load = ground * (span + std::max(0.0, outside - reach)) / dbu;
    for (const auto& terminal : terminals)
      load += terminal.pin_cap_pf;
    if (load > cache.max_driver_cap_pf + kClosureTolerance)
      return true;
  }
  return false;
}

auto tryNarrowPartitions(const ClusterSynthInput& input, const RouteEstimator& routing, const DriverPlacement& placement, const StageTimingModel& timing,
                         std::vector<ClusterNode>& nodes, const LoadGroup& frontier, AssignmentWork& work, const RootClosureCache& cache, const auto& price)
    -> void
{
  const auto loads = loadsOf(nodes, frontier);
  const auto max_entries = std::min<std::size_t>(EffectiveRootMaxFanout(input), frontier.size() - 1U);
  if (max_entries < kMinBranchFanout || !std::ranges::all_of(loads, [](const auto& load) { return load.kind == LoadKind::kBuiltBuffer; })) {
    return;
  }
  if (unreachableNarrowLeaf(input, routing, cache, nodes, frontier))
    return;
  const auto before = nodes.size();
  const ClusterHuddler huddler(nodes, frontier, timing, routing, input.minimum_route_pitch_dbu);
  ClusterHuddler::MoveCache huddle_move_cache{.target = input.source.point, .extend_leaves = true};
  huddle_move_cache.furthest[0U].resize(frontier.size());
  huddle_move_cache.furthest[1U].resize(frontier.size());
  // Singleton entries from the immutable prefix recur across many sectors.
  // Keying by immutable prefix children and driver pose also reuses exact
  // entrance searches across pulled singleton copies and repeated groups.
  struct EntranceChildKey
  {
    std::size_t prefix_id = std::numeric_limits<std::size_t>::max();
    LoadGroup children{};
    int output_x = 0;
    int output_y = 0;
    const MasterTiming* master = nullptr;
    AnchorKind anchor{};
    Polarity polarity = Polarity::kNonInverted;
    std::size_t pin_access_detours = 0U;

    auto operator<=>(const EntranceChildKey&) const = default;
  };
  struct EntranceKey
  {
    std::vector<EntranceChildKey> children{};
    int output_x = 0;
    int output_y = 0;
    const MasterTiming* master = nullptr;
    AnchorKind anchor{};
    Polarity polarity = Polarity::kNonInverted;
    std::size_t pin_access_detours = 0U;

    auto operator<=>(const EntranceKey&) const = default;
  };
  std::map<EntranceKey, DriverChoice> entrances;
  const auto entrance = [&](std::size_t id) -> DriverChoice {
    const auto& root = nodes[id];
    if (root.driver.has_value()) {
      EntranceKey key{{},
                      root.driver->output.get_x(),
                      root.driver->output.get_y(),
                      root.driver->master,
                      root.driver->anchor,
                      root.driver->load.polarity,
                      root.driver->pin_access_detours};
      key.children.reserve(root.children.size());
      bool cacheable = true;
      for (const auto child : root.children) {
        if (child < before) {
          key.children.push_back(EntranceChildKey{.prefix_id = child});
        } else {
          const auto& cnode = nodes[child];
          if (!cnode.driver.has_value() || !std::ranges::all_of(cnode.children, [&](std::size_t grandchild) -> bool { return grandchild < before; })) {
            cacheable = false;
            break;
          }
          key.children.push_back(EntranceChildKey{.prefix_id = std::numeric_limits<std::size_t>::max(),
                                                  .children = cnode.children,
                                                  .output_x = cnode.driver->output.get_x(),
                                                  .output_y = cnode.driver->output.get_y(),
                                                  .master = cnode.driver->master,
                                                  .anchor = cnode.driver->anchor,
                                                  .polarity = cnode.driver->load.polarity,
                                                  .pin_access_detours = cnode.driver->pin_access_detours});
        }
      }
      if (cacheable) {
        if (const auto found = entrances.find(key); found != entrances.end()) {
          return found->second;
        }
        auto candidate = sourceFacingEntrance(input, routing, placement, loadsOf(nodes, root.children), *root.driver);
        entrances.emplace(std::move(key), candidate);
        return candidate;
      }
    }
    return sourceFacingEntrance(input, routing, placement, loadsOf(nodes, root.children), *root.driver);
  };
  const auto submit = [&](std::vector<PlacedCluster> groups) -> bool {
    LoadGroup roots;
    roots.reserve(groups.size());
    for (auto& group : groups) {
      roots.push_back(AppendCluster(nodes, group, frontier));
    }
    const auto compact_begin = nodes.begin() + static_cast<std::ptrdiff_t>(before);
    auto compact_nodes = std::vector<ClusterNode>(compact_begin, nodes.end());
    const bool cap_rejected = price(roots, "narrow_partition");

    // Keep the original partition available, and also price a version that
    // absorbs redundant intermediate trunks before placing the source hubs.
    bool moved = false;
    nodes.insert(nodes.end(), std::make_move_iterator(compact_nodes.begin()), std::make_move_iterator(compact_nodes.end()));
    for (auto& id : roots) {
      if (id >= before) {
        moved |= AbsorbBuiltChildren(placement, nodes, id, input.max_fanout, input.target_skew_ns);
      }
      const auto& root = nodes[id];
      if (!root.driver) {
        continue;
      }
      auto entry = entrance(id);
      if (entry.output == root.driver->output && entry.master == root.driver->master) {
        continue;
      }
      if (id < before) {
        const ClusterNode shifted{entry.load, root.children, std::move(entry), root.height};
        id = nodes.size();
        nodes.push_back(shifted);
      } else {
        nodes[id].load = entry.load;
        nodes[id].driver = std::move(entry);
      }
      moved = true;
    }
    const bool shifted_cap_rejected = moved && price(std::move(roots), "narrow_partition");
    nodes.resize(before);
    return cap_rejected || shifted_cap_rejected;
  };

  auto pulled_loads = loads;
  std::vector<std::optional<DriverChoice>> pulled_drivers(frontier.size());
  for (std::size_t member = 0U; member < frontier.size(); ++member) {
    const auto& node = nodes[frontier[member]];
    if (node.driver && !isLeafDriver(nodes, node)) {
      auto driver = entrance(frontier[member]);
      if (driver.output != node.driver->output || driver.master != node.driver->master) {
        pulled_loads[member] = driver.load;
        pulled_drivers[member] = std::move(driver);
      }
    }
  }
  const bool has_pulled_loads = std::ranges::any_of(pulled_drivers, [](const auto& driver) { return driver.has_value(); });
  std::array<LoadGroup, 5U> coordinate_orders;
  for (std::size_t axis = 0U; axis < coordinate_orders.size(); ++axis) {
    auto& order = coordinate_orders[axis];
    order.resize(loads.size());
    std::iota(order.begin(), order.end(), std::size_t{0U});
    std::ranges::stable_sort(order, {}, [&](auto id) {
      const auto& point = loads[id].access_geom.point;
      const auto x = static_cast<std::int64_t>(point.get_x());
      const auto y = static_cast<std::int64_t>(point.get_y());
      const std::array projections{x, y, x + y, x - y};
      const auto heading = std::atan2(static_cast<double>(y - input.source.point.get_y()), static_cast<double>(x - input.source.point.get_x()));
      return std::pair{loads[id].polarity, axis < projections.size() ? static_cast<double>(projections[axis]) : heading};
    });
  }
  std::map<std::pair<bool, LoadGroup>, std::optional<PlacedCluster>> placed_group_cache;
  const auto place_groups = [&](const std::vector<LoadGroup>& partition, bool pull_children) -> bool {
    std::vector<PlacedCluster> groups;
    groups.reserve(partition.size());
    for (const auto& members : partition) {
      if (members.size() == 1U && loads[members.front()].polarity == input.source.polarity) {
        auto& group = groups.emplace_back(PlacedCluster{members, std::nullopt});
        const auto member = members.front();
        if (pull_children && pulled_drivers[member]) {
          group.pulled_children.push_back({member, *pulled_drivers[member]});
        }
        continue;
      }
      const auto cache_key = std::pair{pull_children, members};
      if (const auto found = placed_group_cache.find(cache_key); found != placed_group_cache.end()) {
        if (!found->second) {
          return true;
        }
        groups.push_back(*found->second);
        continue;
      }
      std::vector<ClockLoad> child_loads;
      std::vector<PulledChild> pulls;
      child_loads.reserve(members.size());
      for (const auto member : members) {
        child_loads.push_back(pull_children ? pulled_loads[member] : loads[member]);
        if (pull_children && pulled_drivers[member]) {
          pulls.push_back({member, *pulled_drivers[member]});
        }
      }
      auto driver = placement.selectMerge(child_loads, input.source.polarity);
      std::optional<PlacedCluster> built;
      if (pull_children) {
        if (auto huddled = huddler.huddleCluster(members, placement, input.source.polarity, true, input.source.point, &huddle_move_cache)) {
          auto huddled_loads = child_loads;
          for (std::size_t index = 0U; index < members.size(); ++index) {
            const auto pull = std::ranges::find(huddled->pulled_children, members[index], &PulledChild::member);
            huddled_loads[index] = pull == huddled->pulled_children.end() ? loads[members[index]] : pull->driver.load;
          }
          auto huddled_entry = sourceFacingEntrance(input, routing, placement, huddled_loads, *huddled->driver);
          if (!driver || placement.sourceDistanceUm(huddled_entry.load) < placement.sourceDistanceUm(driver->load)) {
            built.emplace(PlacedCluster{members, std::move(huddled_entry), std::move(huddled->pulled_children)});
          }
        }
        if (!built && driver) {
          *driver = sourceFacingEntrance(input, routing, placement, child_loads, *driver);
        }
      }
      if (!built && driver) {
        built.emplace(PlacedCluster{members, std::move(driver), std::move(pulls)});
      }
      const auto [it, inserted] = placed_group_cache.emplace(cache_key, std::move(built));
      if (!it->second) {
        return true;
      }
      groups.push_back(*it->second);
    }
    return submit(std::move(groups));
  };
  std::set<std::vector<LoadGroup>> seen_partitions;
  const auto try_partition = [&](const std::vector<LoadGroup>& partition) -> void {
    if (!seen_partitions.insert(partition).second) {
      return;
    }
    if (place_groups(partition, false)) {
      place_groups(partition, true);
    }
  };
  // Price unequal sectors too. A seam across a large angular gap and
  // independently sized sectors avoid splitting a dense group just to make
  // every source hub serve the same number of children.
  auto sectors = coordinate_orders.back();
  const auto angle = [&](std::size_t member) {
    const auto& point = pulled_loads[member].access_geom.point;
    return std::atan2(static_cast<double>(point.get_y()) - input.source.point.get_y(), static_cast<double>(point.get_x()) - input.source.point.get_x());
  };
  std::ranges::sort(sectors, {}, angle);
  auto seam = sectors.begin();
  auto gap = angle(sectors.front()) + 2.0 * std::numbers::pi - angle(sectors.back());
  for (auto next = std::next(sectors.begin()); next != sectors.end(); ++next) {
    if (const auto next_gap = angle(*next) - angle(*std::prev(next)); next_gap > gap) {
      seam = next;
      gap = next_gap;
    }
  }
  std::ranges::rotate(sectors, seam);
  const auto size = sectors.size();
  struct Sector
  {
    PlacedCluster group;
    double source_cap_pf;
  };
  std::vector<std::vector<std::optional<Sector>>> intervals(size, std::vector<std::optional<Sector>>(size + 1U));
  std::vector<std::pair<std::size_t, std::size_t>> sector_ranges;
  sector_ranges.reserve(size * std::min<std::size_t>(size, input.max_fanout));
  for (std::size_t begin = 0U; begin < size; ++begin) {
    for (auto end = begin + 1U; end <= size && end - begin <= input.max_fanout; ++end) {
      sector_ranges.emplace_back(begin, end);
    }
  }
  const auto workers = omp_in_parallel() ? 1 : static_cast<int>(Wrapper::queryParallelWorkerCount());
  const auto parallel_placement = placement.withoutCertificationReuse();
  std::vector<std::exception_ptr> sector_errors(sector_ranges.size());
#pragma omp parallel for schedule(dynamic, 4) num_threads(workers) if (workers > 1 && sector_ranges.size() >= 16U)
  for (std::ptrdiff_t idx = 0; idx < std::ssize(sector_ranges); ++idx) {
    try {
      const auto [begin, end] = sector_ranges[static_cast<std::size_t>(idx)];
      LoadGroup members;
      std::vector<ClockLoad> children;
      std::vector<PulledChild> pulls;
      const auto span = end - begin;
      members.reserve(span);
      children.reserve(span);
      for (auto pos = begin; pos < end; ++pos) {
        const auto member = sectors[pos];
        members.push_back(member);
        children.push_back(pulled_loads[member]);
        if (pulled_drivers[member]) {
          pulls.push_back({member, *pulled_drivers[member]});
        }
      }
      std::optional<DriverChoice> driver;
      if (children.size() != 1U || children.front().polarity != input.source.polarity) {
        driver = parallel_placement.selectMerge(children, input.source.polarity);
        if (!driver) {
          continue;
        }
        *driver = sourceFacingEntrance(input, routing, parallel_placement, children, *driver);
      }
      const auto& load = driver ? driver->load : children.front();
      const auto route = routing.measure(input.source.point, std::span(&load, 1U), input.source.pin_layers);
      if (route) {
        intervals[begin][end] = Sector{{std::move(members), std::move(driver), std::move(pulls)}, std::max(route->fullTrackLoadPf(), route->timing_load_pf)};
      }
    } catch (...) {
      sector_errors[static_cast<std::size_t>(idx)] = std::current_exception();
    }
  }
  for (const auto& error : sector_errors) {
    if (error) {
      std::rethrow_exception(error);
    }
  }
  struct SectorPartition
  {
    double cost_pf = std::numeric_limits<double>::infinity();
    std::size_t begin = 0U;
  };
  std::vector<std::vector<SectorPartition>> partitions(max_entries + 1U, std::vector<SectorPartition>(size + 1U));
  partitions[0U][0U].cost_pf = 0.0;
  for (std::size_t count = 1U; count <= max_entries; ++count) {
    for (std::size_t end = count; end <= size; ++end) {
      for (std::size_t begin = count - 1U; begin < end; ++begin) {
        if (const auto& sector = intervals[begin][end]) {
          const auto cost = partitions[count - 1U][begin].cost_pf + sector->source_cap_pf;
          if (cost < partitions[count][end].cost_pf) {
            partitions[count][end] = {cost, begin};
          }
        }
      }
    }
    if (count >= kMinBranchFanout && std::isfinite(partitions[count][size].cost_pf)) {
      std::vector<PlacedCluster> groups;
      auto end = size;
      for (auto remaining = count; remaining > 0U; --remaining) {
        const auto begin = partitions[remaining][end].begin;
        groups.push_back(intervals[begin][end]->group);
        end = begin;
      }
      submit(std::move(groups));
    }
  }

  for (auto count = kMinBranchFanout; count <= max_entries; ++count) {
    if (auto groups = BuildClusterLevel(loads, timing, routing, placement, {input.max_fanout, input.source.polarity, count}, work, &huddler);
        groups && groups->size() == count) {
      std::vector<LoadGroup> partition;
      for (const auto& group : *groups) {
        partition.push_back(group.members);
      }
      if (submit(std::move(*groups))) {
        place_groups(partition, true);
      }
    }
    if (has_pulled_loads) {
      auto groups = BuildClusterLevel(pulled_loads, timing, routing, placement, {input.max_fanout, input.source.polarity, count}, work);
      if (groups && groups->size() == count && std::ranges::all_of(*groups, hasBranchDriver)) {
        for (auto& group : *groups) {
          for (const auto member : group.members) {
            if (pulled_drivers[member]) {
              group.pulled_children.push_back({member, *pulled_drivers[member]});
            }
          }
        }
        submit(std::move(*groups));
      }
    }
    for (const auto& order : coordinate_orders) {
      std::vector<LoadGroup> partition;
      for (std::size_t group = 0U; group < count; ++group) {
        const auto first = order.begin() + static_cast<std::ptrdiff_t>(group * order.size() / count);
        const auto last = order.begin() + static_cast<std::ptrdiff_t>((group + 1U) * order.size() / count);
        partition.emplace_back(first, last);
      }
      try_partition(partition);
    }
  }
}

auto addRejections(DirectClosureRejections& total, const DirectClosureRejections& local) -> void
{
  for (const auto reason : {&DirectClosureRejections::fanout, &DirectClosureRejections::polarity, &DirectClosureRejections::route,
                            &DirectClosureRejections::cap, &DirectClosureRejections::projected_cap, &DirectClosureRejections::driver_model,
                            &DirectClosureRejections::driver_slew, &DirectClosureRejections::child_slew}) {
    total.*reason += local.*reason;
  }
}

[[nodiscard]] auto closureTimeNs(const ClusterSynthMetrics& metrics) -> double
{
  const double tree_arrival_max = std::max(0.0, metrics.arrival_max_ns - metrics.intrinsic_source_delay_ns);
  return tree_arrival_max + metrics.skewNs();
}

auto dropRedundantRootRepeaters(const ClusterSynthInput& input, const RouteEstimator& routing, const auto& nodes, const LoadGroup& frontier,
                                const RootOrigins& origins, ClosedTree& tree) -> void
{
  for (auto& root : tree.roots) {
    while (nodes[root].driver && nodes[root].children.size() == 1U) {
      const auto child = nodes[root].children.front();
      if (nodes[child].load.kind != LoadKind::kBuiltBuffer || routing.pinAccessDetours(input.source.point, std::span(&nodes[child].load, 1U)) != 0U) {
        break;
      }
      const auto incumbent = std::exchange(root, child);
      auto metrics = close(input, routing, nodes, tree.roots);
      if (!metrics || !ShouldDropRootRepeater(*metrics, tree.metrics, input.target_skew_ns)) {
        root = incumbent;
        break;
      }
      const auto origin = [&](auto id) -> std::size_t { return originOf(origins, id); };
      metrics->used_final_buffer_level = tree.metrics.used_final_buffer_level && !std::ranges::equal(tree.roots, frontier, {}, origin);
      tree.metrics = std::move(*metrics);
    }
  }
}

// Re-drive two entry branches with one hub before retaining parallel port legs.
auto shareRootDrivers(const ClusterSynthInput& input, const RouteEstimator& routing, const DriverPlacement& placement, const RootClosureCache& cache,
                      ClosureNodes& nodes, ClosedTree& tree) -> void
{
  const auto can_reparent = [&](std::size_t id) {
    const auto& root = nodes[id];
    return root.driver && root.driver->master->driver.liberty.timing_arc.positive_unate && std::ranges::all_of(root.children, [&](auto child) {
             const auto kind = nodes[child].load.kind;
             return kind == LoadKind::kBuiltBuffer || kind == LoadKind::kExistingClockBranch;
           });
  };
  for (std::size_t i = 0U; i < tree.roots.size(); ++i) {
    if (!can_reparent(tree.roots[i])) {
      continue;
    }
    for (std::size_t j = i + 1U; j < tree.roots.size(); ++j) {
      if (!can_reparent(tree.roots[j])) {
        continue;
      }
      const auto& a = nodes[tree.roots[i]];
      const auto& b = nodes[tree.roots[j]];
      if (a.children.size() + b.children.size() > input.max_fanout) {
        continue;
      }
      auto children = a.children;
      children.insert(children.end(), b.children.begin(), b.children.end());
      const auto loads = loadsOf(nodes, children);
      const auto before = nodes.size();
      const auto try_driver = [&](std::optional<DriverChoice> driver, bool source_pulled = false) -> bool {
        if (!driver) {
          return false;
        }
        auto roots = tree.roots;
        roots.erase(roots.begin() + static_cast<std::ptrdiff_t>(j));
        nodes.push_back({driver->load, children, std::move(driver), parentHeight(nodes, children)});
        roots[i] = before;
        if (auto metrics = close(input, routing, nodes, roots);
            metrics && metrics->buffer_area_um2 <= tree.metrics.buffer_area_um2
            && (metrics->routed_wirelength_um < tree.metrics.routed_wirelength_um
                || (source_pulled && std::ranges::max(metrics->depths) < std::ranges::max(tree.metrics.depths)))
            && withinSkewBudget(tree.metrics, *metrics, input.target_skew_ns)) {
          metrics->used_final_buffer_level = tree.metrics.used_final_buffer_level;
          tree.roots = std::move(roots);
          tree.metrics = std::move(*metrics);
          return true;
        }
        nodes.resize(before);
        return false;
      };
      const auto a_output = a.driver->output;
      const auto b_output = b.driver->output;
      auto driver = placement.selectMerge(loads, input.source.polarity);
      auto pulled = driver ? placement.pullTrunkWithinLoads(*driver, loads, input.target_skew_ns) : std::nullopt;
      bool merged = try_driver(std::move(driver)) || try_driver(std::move(pulled), true)
                    || try_driver(placement.selectAt(loads, input.source.polarity, a_output))
                    || try_driver(placement.selectAt(loads, input.source.polarity, b_output));
      if (!merged && input.source.default_port_cap_budget) {
        for (auto& candidate : entranceDrivers(input, routing, placement, loads, input.source.cap_limit_pf, cache)) {
          if ((merged = try_driver(std::move(candidate)))) {
            break;
          }
        }
      }
      if (merged) {
        j = i;
      }
    }
  }
}

// Count each original driver once when a buffered mixed closure adds new hubs.
auto countBranchDrivers(std::span<const ClusterNode> nodes, const LoadGroup& roots) -> std::size_t
{
  auto pending = roots;
  std::size_t drivers = 0U;
  while (!pending.empty()) {
    const auto id = pending.back();
    pending.pop_back();
    if (nodes[id].driver) {
      ++drivers;
      pending.insert(pending.end(), nodes[id].children.begin(), nodes[id].children.end());
    }
  }
  return drivers;
}

}  // namespace

auto RepeaterReachUm(const StageTimingModel& timing, const RouteEstimator& routing, double design_slew, double distance_um) -> double
{
  // A fit query includes the endpoint. Repeater placement uses an interior
  // hop so that the requested downstream anchor remains between the pins.
  return repeaterReach(timing, routing, design_slew, distance_um, true);
}

auto RepeaterReachUm(const StageTimingModel& timing, const RouteEstimator& routing, double design_slew, double distance_um, const ClockLoad& child) -> double
{
  return repeaterReach(timing, routing, design_slew, distance_um, true, &child);
}

static auto absorbBuiltChildren(const DriverPlacement& placement, auto& nodes, std::size_t hub_id, unsigned max_fanout, double target_skew_ns) -> bool
{
  auto& hub = editNode(nodes, hub_id);
  if (!hub.driver || hub.children.size() < kMinBranchFanout) {
    return false;
  }
  LoadGroup eligible;
  for (const auto id : hub.children) {
    const auto& child = nodes[id];
    if (child.load.kind == LoadKind::kBuiltBuffer && child.driver && !child.children.empty() && child.driver->master->driver.liberty.timing_arc.positive_unate
        && std::ranges::none_of(child.children, [&](auto grandchild) {
             const auto kind = nodes[grandchild].load.kind;
             return kind == LoadKind::kSinkFF || kind == LoadKind::kSinkMacro;
           })) {
      eligible.push_back(id);
    }
  }
  if (eligible.empty()) {
    return false;
  }
  std::ranges::sort(eligible, [&](auto a, auto b) {
    return std::tuple{nodes[a].height, nodes[a].load.arrival_max_ns, b} > std::tuple{nodes[b].height, nodes[b].load.arrival_max_ns, a};
  });

  const auto dissolve = [&](const ClusterNode& current, std::span<const std::size_t> removed) -> std::optional<ClusterNode> {
    auto area_limit = current.driver->master->driver.liberty.area_um2;
    LoadGroup flattened;
    flattened.reserve(current.children.size());
    for (const auto id : current.children) {
      if (std::ranges::find(removed, id) == removed.end()) {
        flattened.push_back(id);
      } else {
        const auto& child = nodes[id];
        area_limit += child.driver->master->driver.liberty.area_um2;
        flattened.insert(flattened.end(), child.children.begin(), child.children.end());
      }
      if (flattened.size() > max_fanout) {
        return std::nullopt;
      }
    }
    const auto flat_loads = loadsOf(nodes, flattened);
    if (!std::ranges::all_of(flat_loads, [&](const auto& load) { return load.polarity == flat_loads.front().polarity; })) {
      return std::nullopt;
    }
    const auto preserves = [&](const std::optional<DriverChoice>& driver) -> bool {
      return driver && driver->master->driver.liberty.area_um2 <= area_limit && driver->load.arrival_max_ns <= current.load.arrival_max_ns
             && withinSkewBudget(current.load, driver->load, target_skew_ns);
    };
    auto driver = placement.select(flat_loads, current.load.polarity);
    if (!preserves(driver) && current.driver->anchor == AnchorKind::kSourceFacing) {
      driver = placement.selectRobustAt(flat_loads, current.load.polarity, current.driver->output);
    }
    if (!preserves(driver)) {
      driver = placement.selectMerge(flat_loads, current.load.polarity, area_limit);
    }
    if (preserves(driver)) {
      const auto height = parentHeight(nodes, flattened);
      return ClusterNode{driver->load, std::move(flattened), std::move(driver), height, current.origin};
    }
    return std::nullopt;
  };

  std::optional<ClusterNode> greedy;
  std::size_t accepted = 0U;
  for (const auto id : eligible) {
    if (auto candidate = dissolve(greedy ? *greedy : hub, std::span(&id, 1U))) {
      greedy = std::move(candidate);
      ++accepted;
    }
  }
  if (eligible.size() >= kMinBranchFanout && accepted < eligible.size()) {
    if (auto together = dissolve(hub, eligible)) {
      hub = std::move(*together);
      return true;
    }
  }
  if (greedy) {
    hub = std::move(*greedy);
    return true;
  }
  return false;
}

auto AbsorbBuiltChildren(const DriverPlacement& placement, std::vector<ClusterNode>& nodes, std::size_t hub_id, unsigned max_fanout, double target_skew_ns)
    -> bool
{
  return absorbBuiltChildren(placement, nodes, hub_id, max_fanout, target_skew_ns);
}

auto DiscardUnusedHubs(std::vector<ClusterNode>& nodes, std::size_t before, LoadGroup& roots) -> void
{
  // A copied child can follow its parent. Discover reachability before assigning
  // new indices, then rebase every edge with the completed index map.
  const auto unused = nodes.size();
  std::vector<std::size_t> remapped(nodes.size() - before, unused);
  LoadGroup pending;
  pending.reserve(remapped.size());
  const auto mark = [&](std::size_t id) -> void {
    if (id >= before && remapped[id - before] == unused) {
      remapped[id - before] = id;
      pending.push_back(id);
    }
  };
  std::ranges::for_each(roots, mark);
  while (!pending.empty()) {
    const auto id = pending.back();
    pending.pop_back();
    std::ranges::for_each(nodes[id].children, mark);
  }

  auto next = before;
  for (auto& id : remapped) {
    if (id != unused) {
      id = next++;
    }
  }
  const auto rebase = [&](std::size_t& id) -> void {
    if (id >= before) {
      id = remapped[id - before];
    }
  };
  for (auto id = before; id < nodes.size(); ++id) {
    const auto compacted = remapped[id - before];
    if (compacted != unused) {
      std::ranges::for_each(nodes[id].children, rebase);
      if (id != compacted) {
        nodes[compacted] = std::move(nodes[id]);
      }
    }
  }
  std::ranges::for_each(roots, rebase);
  nodes.resize(next);
}

namespace {

struct HubAnchorPull
{
  struct Child
  {
    std::size_t index;
    DriverChoice driver;
  };
  std::optional<DriverChoice> driver;
  std::vector<Child> children;
  DriverAnchorPullStats stats;
};

auto evaluateHubPull(const RouteEstimator& routing, const DriverPlacement& placement, const auto& nodes, std::size_t hub_id, double target_skew_ns)
    -> HubAnchorPull
{
  HubAnchorPull result;
  const auto& hub = nodes[hub_id];
  if (!hub.driver || isLeafDriver(nodes, hub)) {
    return result;
  }
  auto hub_driver = *hub.driver;
  auto hub_load = hub.load;
  auto& stats = result.stats;
  auto hub_loads = loadsOf(nodes, nodes[hub_id].children);
  const auto hub_polarity = hub_load.polarity;
  LoadGroup order(hub_loads.size());
  std::iota(order.begin(), order.end(), std::size_t{0U});
  std::ranges::sort(order, {}, [&](auto index) -> std::pair<double, std::size_t> { return {-hub_loads[index].arrival_max_ns, index}; });

  struct Candidate
  {
    DriverChoice child;
    DriverChoice hub;
    std::tuple<double, double, double, double> rank;
    bool partial;
  };
  using Rejection = std::size_t DriverAnchorPullStats::*;
  for (const auto index : order) {
    const auto child_id = nodes[hub_id].children[index];
    const auto& child = nodes[child_id];
    if (child.load.kind != LoadKind::kBuiltBuffer || !child.driver || child.children.empty()) {
      continue;
    }
    const auto child_loads = loadsOf(nodes, child.children);
    const auto origin = child.driver->output;
    const auto anchor = LoadBounds(child_loads).clamp(hub_driver.output);
    if (anchor == origin) {
      continue;
    }
    auto& counts = isLeafDriver(nodes, child) ? stats.leaf : stats.trunk;
    ++counts.offered;
    const auto original_leg = routing.measure(hub_driver.output, std::span(&child.load, 1U), hub_driver.master->driver.output_layers);
    if (!original_leg) {
      ++stats.leg_not_shorter;
      continue;
    }

    const auto& old_load = hub_load;
    const auto old_area = hub_driver.master->driver.liberty.area_um2;
    const auto old_wire = hub_driver.route.wirelength_um + child.driver->route.wirelength_um;
    std::optional<Candidate> winner;
    const auto evaluate = [&](const Point<int>& point) -> Rejection {
      auto moved = placement.selectRobustAt(child_loads, child.load.polarity, point);
      if (!moved || moved->pin_access_detours > child.driver->pin_access_detours
          || moved->master->driver.liberty.area_um2 > child.driver->master->driver.liberty.area_um2) {
        return &DriverAnchorPullStats::no_legal_pose_or_larger_master;
      }
      const auto moved_leg = routing.measure(hub_driver.output, std::span(&moved->load, 1U), hub_driver.master->driver.output_layers);
      if (!moved_leg || moved_leg->wirelength_um >= original_leg->wirelength_um) {
        return &DriverAnchorPullStats::leg_not_shorter;
      }

      hub_loads[index] = moved->load;
      auto repriced = placement.selectRobustAt(hub_loads, hub_polarity, hub_driver.output);
      hub_loads[index] = child.load;
      if (!repriced || repriced->pin_access_detours > hub_driver.pin_access_detours) {
        return &DriverAnchorPullStats::no_legal_pose_or_larger_master;
      }
      const auto new_max = repriced->load.arrival_max_ns;
      if (!(new_max <= old_load.arrival_max_ns)) {
        return &DriverAnchorPullStats::hub_arrival_later;
      }
      if (!withinSkewBudget(old_load, repriced->load, target_skew_ns)) {
        return &DriverAnchorPullStats::hub_skew_wider;
      }
      const auto new_area = repriced->master->driver.liberty.area_um2;
      const auto new_wire = repriced->route.wirelength_um + moved->route.wirelength_um;
      if (!improvesAreaAndWire(new_area, new_wire, old_area, old_wire)) {
        return &DriverAnchorPullStats::not_pareto;
      }
      if (hub_driver.anchor == AnchorKind::kSourceFacing) {
        if (placement.sourceDistanceUm(repriced->load) > placement.sourceDistanceUm(hub_driver.load)) {
          return &DriverAnchorPullStats::leg_not_shorter;
        }
        repriced->anchor = hub_driver.anchor;
      }
      const auto rank = std::tuple{new_area, new_wire, new_max + skew(repriced->load), new_max};
      if (!winner || rank < winner->rank) {
        winner = Candidate{std::move(*moved), std::move(*repriced), rank, point != anchor};
      }
      return nullptr;
    };

    const auto primary_rejection = evaluate(anchor);
    const auto mid = midpoint(origin, anchor);
    if (mid != origin && mid != anchor) {
      evaluate(mid);
    }
    if (!winner) {
      const auto quarter = midpoint(origin, mid);
      if (quarter != origin && quarter != mid && quarter != anchor) {
        evaluate(quarter);
      }
    }
    if (!winner) {
      if (primary_rejection != nullptr) {
        ++(stats.*primary_rejection);
      }
      continue;
    }

    hub_loads[index] = winner->child.load;
    result.children.push_back({index, std::move(winner->child)});
    hub_load = winner->hub.load;
    hub_driver = std::move(winner->hub);
    ++counts.accepted;
    if (winner->partial) {
      ++stats.partial_accepted;
    }
  }
  if (!result.children.empty()) {
    auto recentered = placement.select(hub_loads, hub_polarity);
    const auto& current = hub_load;
    if (recentered && recentered->output != hub_driver.output && recentered->load.arrival_max_ns <= current.arrival_max_ns
        && withinSkewBudget(current, recentered->load, target_skew_ns)
        && improvesAreaAndWire(recentered->master->driver.liberty.area_um2, recentered->route.wirelength_um, hub_driver.master->driver.liberty.area_um2,
                               hub_driver.route.wirelength_um)
        && (hub_driver.anchor != AnchorKind::kSourceFacing || placement.sourceDistanceUm(recentered->load) <= placement.sourceDistanceUm(current))) {
      hub_load = recentered->load;
      hub_driver = std::move(*recentered);
      ++stats.hub_recentered;
    }
  }
  stats.trunk_hub_wire_um += hub_driver.route.wirelength_um;
  result.driver = std::move(hub_driver);
  return result;
}

auto applyHubPull(auto& nodes, std::size_t hub_id, HubAnchorPull result, DriverAnchorPullStats& stats, bool copy_on_write) -> void
{
  if (!result.driver) {
    return;
  }
  for (auto& change : result.children) {
    const auto child_id = nodes[hub_id].children[change.index];
    const auto load = change.driver.load;
    if (copy_on_write) {
      const auto new_id = nodes.size();
      nodes.push_back({load, nodes[child_id].children, std::move(change.driver), nodes[child_id].height});
      editNode(nodes, hub_id).children[change.index] = new_id;
    } else {
      editNode(nodes, child_id).load = load;
      editNode(nodes, child_id).driver = std::move(change.driver);
    }
  }
  editNode(nodes, hub_id).load = result.driver->load;
  editNode(nodes, hub_id).driver = std::move(result.driver);
  stats += result.stats;
}

}  // namespace

auto PullDriverAnchors(const RouteEstimator& routing, const DriverPlacement& placement, std::vector<ClusterNode>& nodes, std::size_t hub_id,
                       DriverAnchorPullStats& stats, bool copy_on_write, double target_skew_ns) -> void
{
  applyHubPull(nodes, hub_id, evaluateHubPull(routing, placement, nodes, hub_id, target_skew_ns), stats, copy_on_write);
}

auto PullFrontierDriverAnchors(const RouteEstimator& routing, const DriverPlacement& placement, std::vector<ClusterNode>& nodes,
                               std::span<const std::size_t> hubs, DriverAnchorPullStats& stats, bool copy_on_write, double target_skew_ns) -> void
{
  // Hubs in one frontier are disjoint. Siblings within a hub still observe
  // earlier accepted sibling edits through the updated hub load and driver.
  const auto workers = static_cast<int>(Wrapper::queryParallelWorkerCount());
  std::vector<HubAnchorPull> pulls(hubs.size());
  std::vector<std::exception_ptr> errors(hubs.size());
#pragma omp parallel for schedule(static) num_threads(workers) if (!omp_in_parallel() && workers > 1 && hubs.size() > 1U)
  for (std::ptrdiff_t index = 0; index < std::ssize(hubs); ++index) {
    try {
      pulls[index] = evaluateHubPull(routing, placement, nodes, hubs[index], target_skew_ns);
    } catch (...) {
      errors[index] = std::current_exception();
    }
  }
  for (const auto& error : errors) {
    if (error) {
      std::rethrow_exception(error);
    }
  }
  for (std::size_t index = 0; index < hubs.size(); ++index) {
    applyHubPull(nodes, hubs[index], std::move(pulls[index]), stats, copy_on_write);
  }
}

auto ShouldDropRootRepeater(const ClusterSynthMetrics& dropped, const ClusterSynthMetrics& incumbent, double target_skew_ns) -> bool
{
  if (dropped.arrival_max_ns > incumbent.arrival_max_ns || dropped.routed_wirelength_um > incumbent.routed_wirelength_um) {
    return false;
  }
  if (!dropped.depths.empty() && !incumbent.depths.empty() && std::ranges::max(dropped.depths) < std::ranges::max(incumbent.depths)) {
    return true;
  }
  const double incumbent_excess = std::max(0.0, incumbent.skewNs() - target_skew_ns);
  const double dropped_excess = std::max(0.0, dropped.skewNs() - target_skew_ns);
  if (incumbent_excess <= 0.0 && dropped_excess > 0.0) {
    return false;
  }
  if (dropped_excess > incumbent_excess && closureTimeNs(dropped) > closureTimeNs(incumbent)) {
    return false;
  }
  return true;
}

auto CompactTierDepthAllowance(const ClusterSynthMetrics& tier, const ClusterSynthMetrics& direct, double stage_delay_ns) -> std::size_t
{
  // The measured improvement in latest arrival is the available time for
  // serial handoffs. A handoff must also save a driver elsewhere in the tree.
  const auto count = [](const ClusterSynthMetrics& m) { return m.internal_fanouts.size() + m.leaf_fanouts.size(); };
  const double gain = direct.arrival_max_ns - tier.arrival_max_ns;
  if (!(stage_delay_ns > 0.0) || !std::isfinite(stage_delay_ns) || !(gain > 0.0) || !std::isfinite(gain) || count(tier) >= count(direct)
      || tier.routed_wirelength_um >= direct.routed_wirelength_um) {
    return 0U;
  }
  const auto saved = count(direct) - count(tier);
  return static_cast<std::size_t>(std::min(static_cast<double>(saved), (gain + kClosureTolerance) / stage_delay_ns));
}

auto KeepLowerCostTier(const ClusterSynthMetrics& tier, const ClusterSynthMetrics& direct, double stage_delay_ns, double target_skew_ns) -> bool
{
  const auto count = [](const ClusterSynthMetrics& m) { return m.internal_fanouts.size() + m.leaf_fanouts.size(); };
  const auto extra = [](std::size_t proposed, std::size_t original) { return proposed - std::min(proposed, original); };
  // The path includes preserved arcs. Also check inserted depth independently,
  // since a different critical endpoint can hide extra generated stages.
  const auto growth = std::max(extra(tier.max_path_depth, direct.max_path_depth), extra(tier.max_generated_depth, direct.max_generated_depth));
  if (direct.skewNs() <= target_skew_ns && tier.skewNs() > target_skew_ns) {
    return false;
  }
  // A shallower or equally deep tree with fewer stages and no extra
  // wire can spend its skew reduction on moving the late edge.
  if (growth == 0U && count(tier) < count(direct) && tier.routed_wirelength_um <= direct.routed_wirelength_um && tier.arrival_max_ns > direct.arrival_max_ns) {
    const auto skew_gain = direct.skewNs() - tier.skewNs();
    if (tier.arrival_max_ns - direct.arrival_max_ns <= skew_gain + kClosureTolerance) {
      return true;
    }
    // Wire and stage count are structural. Drive strengths are still
    // provisional until electrical closure and coupling recovery.
    return skew_gain > kClosureTolerance && tier.routed_wirelength_um < direct.routed_wirelength_um
           && tier.routed_wirelength_um * tier.arrival_max_ns < direct.routed_wirelength_um * direct.arrival_max_ns;
  }
  if (growth > CompactTierDepthAllowance(tier, direct, stage_delay_ns) || count(tier) > count(direct)
      || tier.arrival_max_ns > direct.arrival_max_ns + kClosureTolerance) {
    return false;
  }
  // Do not spend the same delay gain twice. Any widening of the arrival
  // window and the cost of a deeper chain share the same time budget.
  const double widening = std::max(0.0, tier.skewNs() - direct.skewNs());
  const double stage_cost = growth == 0U ? 0.0 : growth * stage_delay_ns;
  const double latest_gain = direct.arrival_max_ns - tier.arrival_max_ns;
  if (widening + stage_cost > latest_gain + kClosureTolerance) {
    // On an unresolved window, allow at most one characterized stage of
    // residual skew cost, paid for by both fewer cells and less routed wire.
    const auto wire_window = [](const auto& m) { return m.routed_wirelength_um * (m.arrival_max_ns + m.skewNs()); };
    return growth == 0U && count(tier) < count(direct) && tier.routed_wirelength_um < direct.routed_wirelength_um && latest_gain > 0.0
           && direct.skewNs() > target_skew_ns && widening - latest_gain <= stage_delay_ns && wire_window(tier) < wire_window(direct);
  }
  const bool saves_wire = tier.routed_wirelength_um < direct.routed_wirelength_um;
  const bool saves_area = tier.buffer_area_um2 < direct.buffer_area_um2;
  // Extra wire must pay for itself in lower switched capacitance and
  // smaller cells, with no regression in either arrival metric.
  if (tier.routed_wirelength_um > direct.routed_wirelength_um) {
    return saves_area && tier.switching_energy_pj < direct.switching_energy_pj && tier.skewNs() <= direct.skewNs();
  }
  return saves_wire || saves_area || count(tier) < count(direct) || tier.max_path_depth < direct.max_path_depth
         || tier.skewNs() < direct.skewNs() - kClosureTolerance || tier.arrival_max_ns < direct.arrival_max_ns - kClosureTolerance;
}

namespace {

auto stableDriver(const DriverChoice& a, const DriverChoice& b) -> bool
{
  const auto same_bits = [](double x, double y) { return doubleBits(x) == doubleBits(y); };
  return a.master == b.master && a.output == b.output && a.placement.origin == b.placement.origin && a.placement.orientation == b.placement.orientation
         && a.pin_access_detours == b.pin_access_detours && physicallyCongruentLoad(a.load, b.load) && same_bits(a.route.wirelength_um, b.route.wirelength_um)
         && same_bits(a.route.physical_load_pf, b.route.physical_load_pf) && same_bits(a.route.timing_load_pf, b.route.timing_load_pf)
         && std::ranges::equal(a.route.elmore_ns, b.route.elmore_ns, same_bits)
         && same_bits(a.route.remaining_coupling.vertical_pf, b.route.remaining_coupling.vertical_pf)
         && same_bits(a.route.remaining_coupling.coplanar_pf, b.route.remaining_coupling.coplanar_pf);
}

struct StableRecertification
{
  bool stable = false;
  std::vector<ArrivalWindow> child_delays;
};

auto withRecertifiedArrival(const ClusterNode& node, const std::vector<ClusterNode>& nodes, const LoadGroup& children, const StableRecertification& proof)
    -> DriverChoice
{
  auto driver = *node.driver;
  driver.anchor = AnchorKind::kExplicit;
  driver.score_ns = 0.0;
  ArrivalWindow window{std::numeric_limits<double>::infinity(), -std::numeric_limits<double>::infinity()};
  for (std::size_t i = 0; i < children.size(); ++i) {
    const auto& load = nodes[children[i]].load;
    IncludeRoutedArrival(window, proof.child_delays[i], load, driver.master->driver.liberty.timing_arc.negative_unate);
  }
  driver.load.arrival_min_ns = window.min_ns;
  driver.load.arrival_max_ns = window.max_ns;
  driver.load.late_arrivals = window.late;
  return driver;
}

struct CompactionDelta
{
  long double area = 0.0L;
  long double wire = 0.0L;
  std::ptrdiff_t early_drivers = 0;
  std::ptrdiff_t unary_stages = 0;

  void add(const DriverChoice& driver, int sign)
  {
    area += sign * static_cast<long double>(driver.master->driver.liberty.area_um2);
    wire += sign * static_cast<long double>(driver.route.wirelength_um);
    early_drivers += sign * static_cast<int>(driver.master->driver.liberty.timing_arcs.size() > 1U);
  }
};

// close() adds nonnegative contributions in breadth-first order. An edit
// can reorder these terms, so even a zero exact area delta needs close()
// unless the sums are known to be exact. Bound both rounding errors using
// the initial accepted total and net count, which can only decrease.
auto provablyIncreases(long double delta, double initial_total, std::size_t initial_count) -> bool
{
  const long double error = (initial_count + 2.0L) * std::numeric_limits<double>::epsilon();
  return error < 0.25L && delta > 4.0L * error * (static_cast<long double>(initial_total) + std::abs(delta));
}

struct DeadCompaction
{
  struct FailedTiming
  {
    std::size_t depth;
    FastStaAnalysisKind analysis;
    EdgeValues slew;
    EdgeValues worst_slew;
  };

  // The local IDs also capture arrival windows used to rank placements,
  // and the grandchildren a join or bypass would reparent.
  LoadGroup children;
  LoadGroup path;
  std::optional<std::size_t> stable_suffix;
  std::optional<std::pair<std::size_t, std::size_t>> arrival_dependency;
  LoadGroup source_geometry;
  Point<int> upstream;
  std::optional<FailedTiming> failed_timing;
  // A failed timing objective remains impossible while the immutable
  // edit cone sees the same waveform and its extremal witnesses survive.
  struct WindowProof
  {
    Visit input;
    std::vector<Visit> witnesses;
    double skew;
    double latest;
    std::size_t depth;
  };
  std::optional<WindowProof> rejected_window;
  bool single_trial = false;
  bool memoizable = true;
};

}  // namespace

template <bool compress_depth>
auto compactClosedTree(const ClusterSynthInput& input, const RouteEstimator& routing, const DriverPlacement& initial_placement, const StageTimingModel& timing,
                       std::vector<ClusterNode>& nodes, ClosedTree& tree, ClosureMemoization reuse, bool limit_to_deepest = false, bool prefer_source = true,
                       ContractionRouteReserve reserve = {}, std::optional<double> skew_ceiling_ns = std::nullopt, std::size_t* source_steps_out = nullptr)
    -> void
{
  if (input.source.preserved_cell) {
    // Test a batch of disjoint, fixed-pose unary bypasses. One routed
    // closure check certifies their combined effect on the preserved root.
    ClosureVisits baseline;
    if (std::ranges::count(tree.metrics.internal_fanouts, 1U) == 0 || !close(input, routing, nodes, tree.roots, nullptr, nullptr, nullptr, &baseline)) {
      return;
    }
    std::vector<double> arrival(nodes.size());
    for (const auto& visit : baseline.early.empty() ? baseline.late : baseline.early) {
      arrival[visit.node] = std::ranges::min(visit.arrival);
    }
    std::vector<std::pair<std::size_t, ClusterNode>> edits;
    LoadGroup pending = tree.roots;
    const auto placement = initial_placement.withCertificationReuse();
    std::size_t offers = 0U;
    for (std::size_t i = 0; i < pending.size() && offers < input.max_fanout; ++i) {
      const auto id = pending[i];
      const auto& parent = nodes[id];
      if (!parent.driver) {
        continue;
      }
      if (parent.children.size() == 1U) {
        const auto child = parent.children.front();
        const auto& bypass = nodes[child];
        const double earliest = arrival[id] + parent.load.arrival_min_ns;
        const double reserve = earliest - tree.metrics.arrival_min_ns;
        if (bypass.driver && bypass.children.size() == 1U && bypass.driver->master->driver.liberty.timing_arc.positive_unate
            && reserve >= 2.0 * timing.stageDelay()) {
          ++offers;
          const auto loads = loadsOf(nodes, bypass.children);
          auto driver = placement.repositionRobustAt(*parent.driver, loads, parent.driver->output);
          if (driver && driver->placement.origin == parent.driver->placement.origin && driver->placement.orientation == parent.driver->placement.orientation
              && driver->output == parent.driver->output
              && driver->route.wirelength_um <= parent.driver->route.wirelength_um + bypass.driver->route.wirelength_um + kClosureTolerance
              && arrival[id] + driver->load.arrival_min_ns >= tree.metrics.arrival_min_ns) {
            ClusterNode replacement{driver->load, bypass.children, std::move(driver), parent.height - 1U};
            edits.emplace_back(id, std::exchange(nodes[id], std::move(replacement)));
            continue;
          }
        }
      }
      pending.insert(pending.end(), parent.children.begin(), parent.children.end());
    }
    if (!edits.empty()) {
      auto measured = close(input, routing, nodes, tree.roots);
      if (measured && measured->checked_net_count < tree.metrics.checked_net_count && measured->max_path_depth <= tree.metrics.max_path_depth
          && measured->arrival_max_ns <= tree.metrics.arrival_max_ns + kClosureTolerance && measured->skewNs() <= tree.metrics.skewNs() + kClosureTolerance
          && measured->routed_wirelength_um <= tree.metrics.routed_wirelength_um + kClosureTolerance) {
        measured->used_final_buffer_level = tree.metrics.used_final_buffer_level;
        tree.metrics = std::move(*measured);
      } else {
        for (auto& [id, original] : edits) {
          nodes[id] = std::move(original);
        }
      }
    }
    return;
  }
  const auto before = nodes.size();
  // Explore a sequence of contractions on a driven branch. Retain the
  // sequence only if it removes a level from that branch's deepest path.
  auto incumbent = input.source.default_port_cap_budget && !compress_depth ? std::nullopt : std::optional{tree};
  const double area_allowance
      = compress_depth ? std::ranges::min(timing.masters() | std::views::transform([](const MasterTiming& master) { return master.driver.liberty.area_um2; }))
                       : 0.0;
  const auto no_parent = std::numeric_limits<std::size_t>::max();
  const bool memoize = reuse == ClosureMemoization::kEnabled;
  const auto placement = memoize ? initial_placement.withCertificationReuse() : initial_placement;
  ClosureVisits baseline, trial_visits;
  const auto initial_area = tree.metrics.buffer_area_um2;
  const auto initial_wire = tree.metrics.routed_wirelength_um;
  const auto initial_count = tree.metrics.checked_net_count;
  const auto wire_cap = routing.minFullTrackCapPerUm();
  const auto dbu = routing.rc().dbu_per_um;
  const auto max_cap = std::ranges::max(timing.masters(), {}, &MasterTiming::hard_cap_pf).hard_cap_pf;
  const auto depth_limit = limit_to_deepest ? std::ranges::max(tree.metrics.depths) : 0U;
  const auto master_area = [](const MasterTiming& master) { return master.driver.liberty.area_um2; };
  const double driver_area = std::ranges::max(timing.masters() | std::views::transform(master_area));
  double trial_area_allowance = reserve.exterior_um ? (tree.roots.size() + 1U) * driver_area : reserve.wire_um > 0.0 ? driver_area : area_allowance;
  std::size_t source_trials = 0U;
  std::size_t source_legal = 0U;
  std::size_t source_steps = 0U;
  std::size_t branch_trials = 0U;
  std::size_t branch_legal = 0U;
  std::size_t branch_shorter = 0U;
  std::size_t branch_wire_rejected = 0U;
  std::size_t branch_delay_rejected = 0U;
  std::size_t branch_exterior_rejected = 0U;
  std::size_t branch_area_rejected = 0U;
  const std::size_t max_closure_trials = std::max<std::size_t>(512U, 2U * std::max<std::size_t>(1U, initial_count));
  const auto budget_exhausted = [&]() -> bool { return limit_to_deepest && (source_trials + branch_trials >= max_closure_trials); };
  std::set<std::tuple<std::size_t, std::size_t, int, int>> failed_in_sweep;
  std::set<std::size_t> failed_rebalance;
  double lowest_source_cap = std::numeric_limits<double>::infinity();
  const auto reduces_limiting_paths = [&](const ClusterSynthMetrics& candidate) {
    return std::ranges::count(candidate.depths, depth_limit) < std::ranges::count(tree.metrics.depths, depth_limit);
  };
  const auto fits_contraction_sequence = [&](const ClusterSynthMetrics& candidate) {
    // The partial tree still drives branches through stages scheduled for
    // removal. Check the complete waveform against the incumbent once
    // the last limiting path is removed.
    return std::ranges::max(candidate.depths) == depth_limit || PrefersDepthCompression(candidate, incumbent->metrics, area_allowance, input.target_skew_ns);
  };
  LoadGroup parents, order, geometry, stable_path, late_index, early_index;
  const auto trunk_extension = [&](const LoadGroup& roots) { return TrunkExtensionDbu(nodes, roots); };
  const double initial_extension = limit_to_deepest ? trunk_extension(tree.roots) : 0.0;
  double reclaimable_exterior_um = 0.0;
  const auto route_budget = [&](const ClusterSynthMetrics& candidate) {
    auto available = reserve;
    if (available.exterior_um && std::ranges::max(candidate.depths) == depth_limit) {
      // Partial contractions can keep wire on a tier that the complete
      // contraction will eliminate. Carry at most one measured trunk leg.
      *available.exterior_um += reclaimable_exterior_um;
    }
    return available;
  };
  const auto fits_route_budget = [&](const ClusterSynthMetrics& candidate, const LoadGroup& roots) {
    return route_budget(candidate).permits(candidate.routed_wirelength_um - initial_wire, (trunk_extension(roots) - initial_extension) / dbu);
  };
  const auto close_contraction = [&](LoadGroup& roots) -> std::optional<ClusterSynthMetrics> {
    ClosureNodes repair(nodes, {}, nullptr);
    auto revised = roots;
    DirectClosureRejections rejections;
    auto metrics = closeWithRepair(input, routing, placement, timing, repair, revised, &rejections);
    if (!metrics && rejections.cap > 0U) {
      RootOrigins origins;
      DriverAnchorPullStats pulls;
      pullSourceRoots(input, routing, placement, repair, revised, origins, pulls, SourcePull::kTowardSource);
      if (revised != roots) {
        metrics = closeWithRepair(input, routing, placement, timing, repair, revised);
      }
    }
    if (metrics) {
      auto suffix = repair.takeSuffix(nodes.size());
      std::ranges::move(suffix, std::back_inserter(nodes));
      roots = std::move(revised);
    }
    return metrics;
  };
  ClosureTimingCache timing_cache(before, memoize ? &geometry : nullptr);
  std::vector<Visit> local_order;
  std::vector<std::optional<StableRecertification>> recertifications;
  // Geometry IDs are dense across committed replacements. Index the
  // certificate tables directly in the repeated bottom-up scans.
  using DeadCompactions = std::vector<std::unique_ptr<DeadCompaction>>;
  const auto record_dead = [](DeadCompactions& failures, std::size_t key, DeadCompaction failure) {
    if (key >= failures.size()) {
      failures.resize(key + 1U);
    }
    failures[key] = std::make_unique<DeadCompaction>(std::move(failure));
  };
  enum class BypassPlacement : std::size_t
  {
    kOriginal,
    kFacing,
    kMiddle,
    kMerge,
    kDepth,
    kUpstreamMidpoint,
    kRemovedAnchor,
    kCount,
  };
  DeadCompactions dead_joins;
  std::array<DeadCompactions, static_cast<std::size_t>(BypassPlacement::kCount)> dead_bypasses;
  auto next_geometry = before;
  if (memoize) {
    geometry.resize(before);
    std::iota(geometry.begin(), geometry.end(), 0U);
    close(input, routing, nodes, tree.roots, nullptr, nullptr, &timing_cache, &baseline);
  }
  const auto recertify_geometry = [&](std::size_t id) -> const StableRecertification& {
    const auto key = geometry[id];
    if (key >= recertifications.size()) {
      recertifications.resize(key + 1U);
    }
    auto& cached = recertifications[key];
    if (!cached) {
      auto& proof = cached.emplace();
      const auto& node = nodes[id];
      const auto& driver = *node.driver;
      const auto certified = placement.repositionRobustAt(driver, loadsOf(nodes, node.children), driver.output, &proof.child_delays);
      proof.stable = certified && stableDriver(driver, *certified);
    }
    return *cached;
  };
  enum CandidateKind : unsigned char
  {
    kJoinCandidate = 1U,
    kBypassCandidate = 2U,
  };
  bool metrics_stale = false;
  bool geometry_stale = false;
  auto unary_stages = std::ranges::count(tree.metrics.internal_fanouts, 1U);
  LoadGroup geometry_order;
  const auto measure_geometry = [&](const LoadGroup& roots) {
    geometry_order = roots;
    double wire = baseline.source_wire;
    double area = 0.0;
    for (std::size_t i = 0U; i < geometry_order.size(); ++i) {
      const auto& node = nodes[geometry_order[i]];
      if (!node.driver) {
        continue;
      }
      wire += node.driver->route.wirelength_um;
      area += node.driver->master->driver.liberty.area_um2;
      geometry_order.insert(geometry_order.end(), node.children.begin(), node.children.end());
    }
    return std::pair{wire, area};
  };
  const auto refresh_geometry = [&] {
    if (geometry_stale) {
      const auto [wire, area] = measure_geometry(tree.roots);
      tree.metrics.routed_wirelength_um = wire;
      tree.metrics.buffer_area_um2 = area;
      geometry_stale = false;
    }
  };
  const auto unary = [&](const ClusterNode& node) -> bool { return node.children.size() == 1U && nodes[node.children.front()].driver.has_value(); };
  const auto index_visits = [](const std::vector<Visit>& visits, LoadGroup& indices, std::size_t count) {
    indices.resize(count);
    for (std::size_t index = 0; index < visits.size(); ++index) {
      indices[visits[index].node] = index;
    }
  };
  const auto index_baseline = [&] {
    index_visits(baseline.late, late_index, nodes.size());
    index_visits(baseline.early, early_index, nodes.size());
  };
  const auto sync_memoized_tree = [&]() -> void {
    if (!memoize) {
      return;
    }
    geometry.resize(nodes.size(), no_parent);
    for (std::size_t id = 0U; id < geometry.size(); ++id) {
      if (geometry[id] == no_parent) {
        geometry[id] = next_geometry++;
      }
    }
    timing_cache.commit(next_geometry);
    close(input, routing, nodes, tree.roots, nullptr, nullptr, &timing_cache, &baseline);
    index_baseline();
  };
  if (memoize) {
    index_baseline();
  }
  const auto refresh_metrics = [&] {
    if (metrics_stale) {
      auto metrics = close(input, routing, nodes, tree.roots, nullptr, nullptr, &timing_cache, &baseline);
      if (!metrics) {
        throw std::logic_error("Clock compaction lost its timing certificate");
      }
      metrics->used_final_buffer_level = tree.metrics.used_final_buffer_level;
      tree.metrics = std::move(*metrics);
      index_baseline();
      metrics_stale = false;
    }
  };
  struct LocalScore
  {
    std::vector<Visit> late;
    std::vector<Visit> early;
    ClusterSynthMetrics metrics;
  };
  LocalScore local_score;
  std::size_t window_hits = 0U;
  std::size_t window_proofs = 0U;
  std::vector<std::pair<std::size_t, std::size_t>> copied_ancestors;
  const auto score_leaves = memoize && !compress_depth ? input.loads.size() : 0U;
  std::vector<const Visit*> changed_late(score_leaves);
  std::vector<const Visit*> changed_early(score_leaves);
  const auto score_local = [&](const ClosureReplay& replay, std::size_t replacement, std::size_t original_id, bool run_early) {
    const auto propagate = [&](std::vector<Visit>& visits, std::vector<const Visit*>& leaves, const std::vector<Visit>& published, const LoadGroup& indices,
                               FastStaAnalysisKind analysis) {
      std::ranges::fill(leaves, nullptr);
      visits.clear();
      if (published.empty()) {
        return false;
      }
      visits.push_back(published[indices[original_id]]);
      visits.front().node = replacement;
      for (std::size_t index = 0U; index < visits.size(); ++index) {
        // For a large edit the canonical breadth-first evaluation avoids
        // keeping another substantial set of waveforms on the trial stack.
        if (visits.size() > 256U) {
          return false;
        }
        auto visit = visits[index];
        const auto& node = nodes[visit.node];
        if (!node.driver) {
          continue;
        }
        visit.depth += analysis == FastStaAnalysisKind::kLate;
        if (!replay.enqueue(node, visit, analysis, visits)
            && enqueueStage(input, nodes, node, visit, analysis, visits, &timing_cache) != StageRejection::kNone) {
          return false;
        }
      }
      // push_back during propagation may have moved the visit storage.
      for (const auto& visit : visits) {
        if (!nodes[visit.node].driver) {
          leaves[visit.node] = &visit;
        }
      }
      return true;
    };
    if (run_early != !baseline.early.empty() || !propagate(local_score.late, changed_late, baseline.late, late_index, FastStaAnalysisKind::kLate)
        || (run_early && !propagate(local_score.early, changed_early, baseline.early, early_index, FastStaAnalysisKind::kEarly))) {
      return false;
    }
    auto& trial = local_score.metrics;
    trial.depths.resize(input.loads.size());
    trial.weighted_arrival_sum_ns = 0.0;
    trial.intrinsic_source_delay_ns = tree.metrics.intrinsic_source_delay_ns;
    trial.edge_arrival_min_ns.fill(std::numeric_limits<double>::infinity());
    trial.edge_arrival_max_ns.fill(-std::numeric_limits<double>::infinity());
    trial.arrival_min_ns = std::numeric_limits<double>::infinity();
    trial.arrival_max_ns = -trial.arrival_min_ns;
    for (std::size_t id = 0; id < input.loads.size(); ++id) {
      const auto before_index = late_index[id];
      if (before_index >= baseline.late.size() || baseline.late[before_index].node != id) {
        return false;
      }
      const auto& before = baseline.late[before_index];
      const auto& late = changed_late[id] != nullptr ? *changed_late[id] : before;
      if (late.depth > before.depth) {
        return false;
      }
      trial.depths[id] = late.depth;
      const Visit* early = &late;
      if (run_early) {
        const auto early_pos = early_index[id];
        if (early_pos >= baseline.early.size() || baseline.early[early_pos].node != id) {
          return false;
        }
        early = changed_early[id] != nullptr ? changed_early[id] : &baseline.early[early_pos];
      }
      const auto& load = nodes[id].load;
      trial.arrival_min_ns = std::min(trial.arrival_min_ns, std::ranges::min(early->arrival) + load.arrival_min_ns);
      // Use the same late edge, polarity and boundary delay as full closure.
      // Early waveforms contribute to the scalar early arrival only.
      accumulateLateArrival(nodes[id], late, trial);
    }
    return true;
  };
  const auto publish_local = [&](std::vector<Visit>& published, LoadGroup& indices, const std::vector<Visit>& local) {
    if (local.empty()) {
      return;
    }
    indices.resize(nodes.size(), no_parent);
    const auto publish = [&](const Visit& visit) {
      auto& index = indices[visit.node];
      if (index >= published.size() || published[index].node != visit.node) {
        index = published.size();
        published.push_back(visit);
      } else {
        published[index] = visit;
      }
    };
    for (const auto& [before, after] : copied_ancestors) {
      auto visit = published[indices[before]];
      visit.node = after;
      publish(visit);
    }
    for (const auto& visit : local) {
      publish(visit);
    }
  };
  std::vector<unsigned char> candidate_kinds;
  candidate_kinds.reserve(before);
  LoadGroup join_candidates;
  LoadGroup bypass_candidates;
  LoadGroup levels;
  const auto classify = [&](const ClusterNode& node) -> unsigned char {
    if (!node.driver) {
      return 0U;
    }
    unsigned char kinds = 0U;
    const auto has_polarity
        = [](const ClusterNode& candidate) { return candidate.driver && candidate.driver->master->driver.liberty.timing_arc.positive_unate; };
    if (node.children.size() >= kMinBranchFanout) {
      std::size_t eligible = 0U;
      bool unary = false;
      for (const auto child : node.children) {
        if (has_polarity(nodes[child]) && !isLeafDriver(nodes, nodes[child])) {
          ++eligible;
          unary |= nodes[child].children.size() == 1U;
        }
      }
      if (eligible >= 2U && unary) {
        kinds |= kJoinCandidate;
      }
    }
    if (!node.children.empty() && has_polarity(node) && (node.children.size() == 1U || !isLeafDriver(nodes, node))) {
      kinds |= kBypassCandidate;
    }
    return kinds;
  };
  bool changed = true;
  while (changed) {
    changed = false;
    // Published node IDs are immutable. Only the new replacement stages
    // and ancestors need their structural eligibility recomputed.
    for (std::size_t id = candidate_kinds.size(); id < nodes.size(); ++id) {
      candidate_kinds.push_back(classify(nodes[id]));
    }
    join_candidates.clear();
    bypass_candidates.clear();
    parents.resize(nodes.size(), no_parent);
    levels.resize(nodes.size());
    order = tree.roots;
    std::ptrdiff_t early_drivers = 0;
    if (memoize) {
      stable_path.resize(nodes.size());
    }
    for (const auto root : tree.roots) {
      parents[root] = no_parent;
      levels[root] = 0U;
      if (memoize) {
        stable_path[root] = true;
      }
    }
    for (std::size_t i = 0; i < order.size(); ++i) {
      const auto id = order[i];
      const auto& node = nodes[id];
      if ((candidate_kinds[id] & kJoinCandidate) != 0U) {
        join_candidates.push_back(id);
      }
      if (const auto parent = parents[id]; parent != no_parent && (candidate_kinds[id] & kBypassCandidate) != 0U
                                           && (!limit_to_deepest || levels[id] + node.height >= depth_limit)
                                           && (node.children.size() <= kMinBranchFanout || nodes[parent].children.size() <= 1U || compress_depth)) {
        bypass_candidates.push_back(id);
      }
      if (memoize) {
        early_drivers += node.driver && node.driver->master->driver.liberty.timing_arcs.size() > 1U;
      }
      bool certified = false;
      bool stable = false;
      for (const auto child : node.children) {
        if (nodes[child].driver) {
          parents[child] = id;
          levels[child] = levels[id] + 1U;
          order.push_back(child);
          if (memoize) {
            if (!certified) {
              stable = stable_path[id] && recertify_geometry(id).stable;
              certified = true;
            }
            stable_path[child] = stable;
          }
        }
      }
    }
    const auto promote_source = [&] {
      // The port must drive the complete revised source star. Shorter
      // siblings can remain on the original entry while the deepest leg
      // connects directly to the port.
      const auto trial_source = [&](std::size_t root, const LoadGroup& promoted, const LoadGroup& retained) {
        auto roots = tree.roots;
        std::erase(roots, root);
        const auto first_changed = roots.size();
        if (first_changed + promoted.size() + !retained.empty() > EffectiveRootMaxFanout(input)) {
          return false;
        }
        const auto trial_start = nodes.size();
        if (!retained.empty()) {
          const auto& entry = *nodes[root].driver;
          const auto loads = loadsOf(nodes, retained);
          auto driver = placement.selectRobustAt(loads, entry.load.polarity, entry.output);
          if (!driver || driver->pin_access_detours > entry.pin_access_detours) {
            return false;
          }
          roots.push_back(nodes.size());
          nodes.push_back({driver->load, retained, std::move(driver), parentHeight(nodes, retained)});
        }
        roots.insert(roots.end(), promoted.begin(), promoted.end());
        auto loads = loadsOf(nodes, roots);
        const double cap_limit = std::min(input.source.cap_limit_pf, input.source.full_track_cap_limit_pf.value_or(input.source.cap_limit_pf));
        double cap = sourceClosureLoadPf(input, routing, loads);
        // Reprice the changed receivers first, then the other legs of the
        // same source star. They can release capacity for the promotion
        // without changing their subtree depth.
        for (std::size_t offset = 0; cap > cap_limit && offset < roots.size(); ++offset) {
          const auto i = (first_changed + offset) % roots.size();
          const auto receiver = nodes[roots[i]];
          if (!receiver.driver) {
            continue;
          }
          const auto previous_cap = cap;
          const auto downstream = loadsOf(nodes, receiver.children);
          auto selected = receiver.driver;
          for (const auto& master : timing.masters()) {
            if (master.driver.liberty.input_cap_pf >= selected->load.pin_cap_pf) {
              continue;
            }
            if (auto low_cap = placement.recertifyAt(*receiver.driver, master, downstream);
                low_cap && low_cap->pin_access_detours <= receiver.driver->pin_access_detours) {
              selected = std::move(low_cap);
            }
          }
          loads[i] = selected->load;
          cap = sourceClosureLoadPf(input, routing, loads);
          const auto cap_per_dbu = routing.fullTrackExtensionCapPf(1.0);
          if (cap > cap_limit && std::isfinite(cap) && cap_per_dbu > 0.0) {
            const auto site = std::max(input.minimum_route_pitch_dbu, CellSpanDbu(selected->placement.geometry));
            const auto deficit = (cap - cap_limit) / cap_per_dbu;
            if (auto moved = placement.pullTrunkTowardSource(*selected, downstream, input.target_skew_ns, input.minimum_route_pitch_dbu,
                                                             DriverPlacement::TrunkPull::kRadialDeficit, deficit + site)) {
              loads[i] = moved->load;
              const auto pulled_cap = sourceClosureLoadPf(input, routing, loads);
              if (pulled_cap < cap) {
                cap = pulled_cap;
                selected = std::move(moved);
              } else {
                loads[i] = selected->load;
              }
            }
          }
          if (cap < previous_cap) {
            roots[i] = nodes.size();
            nodes.push_back({selected->load, receiver.children, std::move(selected), receiver.height});
          } else {
            loads[i] = receiver.load;
            cap = previous_cap;
          }
        }
        auto metrics = close_contraction(roots);
        ++source_trials;
        source_legal += metrics.has_value();
        lowest_source_cap = std::min(lowest_source_cap, cap);
        if (metrics && std::ranges::equal(metrics->depths, tree.metrics.depths, std::less_equal{}) && reduces_limiting_paths(*metrics)
            && fits_route_budget(*metrics, roots) && metrics->buffer_area_um2 <= initial_area + trial_area_allowance && fits_contraction_sequence(*metrics)) {
          CTSLOG.info(Loc::current(), "Depth contraction source step: promoted=", promoted.size(),
                      ", limiting_sinks=", std::ranges::count(metrics->depths, depth_limit), ", source_cap_pf=", metrics->source_full_track_load_pf,
                      ", latest_ns=", metrics->arrival_max_ns);
          metrics->used_final_buffer_level = tree.metrics.used_final_buffer_level;
          tree.roots = std::move(roots);
          tree.metrics = std::move(*metrics);
          return true;
        }
        nodes.resize(trial_start);
        return false;
      };
      for (const auto root : tree.roots) {
        const auto children = nodes[root].children;
        if (nodes[root].height < depth_limit || (candidate_kinds[root] & kBypassCandidate) == 0U) {
          continue;
        }
        if (trial_source(root, children, {})) {
          changed = true;
          break;
        }
        for (const auto child : children) {
          if (nodes[child].height + 1U < depth_limit || children.size() <= 1U) {
            continue;
          }
          auto retained = children;
          std::erase(retained, child);
          if (trial_source(root, {child}, retained)) {
            changed = true;
            break;
          }
        }
        if (changed) {
          break;
        }
      }
      if (changed) {
        ++source_steps;
        failed_in_sweep.clear();
        failed_rebalance.clear();
        // Source routing determines the initial waveform of every root.
        sync_memoized_tree();
        unary_stages = std::ranges::count(tree.metrics.internal_fanouts, 1U);
      }
      return changed;
    };
    if (limit_to_deepest && prefer_source && promote_source()) {
      continue;
    }
    const auto current_depth = memoize && !compress_depth ? std::ranges::max(tree.metrics.depths) : 0U;
    // These are lower bounds on the retried candidate. Other leaves can
    // only widen the witnessed interval, increase latest or increase depth.
    const auto ruled_out = [&](double skew, double latest, std::size_t depth) {
      if (skew_ceiling_ns && skew > *skew_ceiling_ns + kClosureTolerance) {
        return true;
      }
      if (skew - input.target_skew_ns <= std::max(0.0, tree.metrics.skewNs() - input.target_skew_ns)) {
        return false;
      }
      return latest > tree.metrics.arrival_max_ns
             || (depth >= current_depth && std::max(0.0, latest - tree.metrics.intrinsic_source_delay_ns) + skew > closureTimeNs(tree.metrics));
    };
    const auto known_dead = [&](const auto& failures, std::size_t key, std::size_t id, const Point<int>& upstream) {
      if (key >= failures.size() || !failures[key] || failures[key]->upstream != upstream || failures[key]->children != nodes[id].children) {
        return false;
      }
      const auto& failure = *failures[key];
      if (!failure.source_geometry.empty()
          && !std::ranges::equal(failure.source_geometry, tree.roots | std::views::transform([&](const auto root) { return geometry[root]; }))) {
        return false;
      }
      for (std::size_t i = 0; i < failure.path.size(); ++i) {
        if (id == no_parent || geometry[id] != failure.path[i] || (failure.stable_suffix == i && !stable_path[id])
            || (failure.arrival_dependency && failure.arrival_dependency->first == i && failure.arrival_dependency->second != id)) {
          return false;
        }
        if (failure.failed_timing && failure.failed_timing->depth == i) {
          const auto& proof = *failure.failed_timing;
          const bool early = proof.analysis == FastStaAnalysisKind::kEarly;
          const auto& visits = early ? baseline.early : baseline.late;
          const auto index = (early ? early_index : late_index)[id];
          if (index >= visits.size() || visits[index].node != id || visits[index].slew != proof.slew || visits[index].worst_slew != proof.worst_slew) {
            return false;
          }
        }
        id = parents[id];
      }
      if (failure.rejected_window) {
        const auto& proof = *failure.rejected_window;
        const auto unchanged = [&](const Visit& prior) {
          const auto& now = baseline.late[late_index[prior.node]];
          return now.node == prior.node && now.depth == prior.depth && now.inverted == prior.inverted && now.arrival == prior.arrival && now.slew == prior.slew
                 && now.worst_slew == prior.worst_slew;
        };
        if (!ruled_out(proof.skew, proof.latest, proof.depth) || !unchanged(proof.input) || !std::ranges::all_of(proof.witnesses, unchanged)) {
          return false;
        }
      }
      window_hits += failure.rejected_window.has_value();
      return true;
    };
    const auto legal_subtree = [&](std::size_t replacement, std::size_t trial_start, Visit incoming, FastStaAnalysisKind analysis) {
      incoming.node = replacement;
      local_order.assign(1, incoming);
      const auto& visits = analysis == FastStaAnalysisKind::kEarly ? baseline.early : baseline.late;
      const auto& indices = analysis == FastStaAnalysisKind::kEarly ? early_index : late_index;
      const auto same_bits = [](double a, double b) { return doubleBits(a) == doubleBits(b); };
      for (std::size_t i = 0; i < local_order.size(); ++i) {
        const auto visit = local_order[i];
        const auto& node = nodes[visit.node];
        if (visit.node < trial_start && visit.node < indices.size() && indices[visit.node] < visits.size()) {
          const auto& previous = visits[indices[visit.node]];
          // This check only needs electrical legality. The final closure
          // still visits all timing points in the original reduction order.
          if (previous.node == visit.node && std::ranges::equal(previous.slew, visit.slew, same_bits)
              && std::ranges::equal(previous.worst_slew, visit.worst_slew, same_bits)) {
            continue;
          }
        }
        if (node.driver && enqueueStage(input, nodes, node, visit, analysis, local_order, &timing_cache) != StageRejection::kNone) {
          return false;
        }
      }
      return true;
    };
    const auto try_replacement = [&](std::size_t original_id, LoadGroup trial_children, std::optional<DriverChoice> driver, std::size_t trial_start,
                                     CompactionDelta delta, DeadCompaction& failure, bool exact_delta = true) {
      if (!driver || budget_exhausted()) {
        return false;
      }
      refresh_geometry();
      const auto current_area = tree.metrics.buffer_area_um2;
      const auto current_wire = tree.metrics.routed_wirelength_um;
      const auto area_exceeds_budget = [&]() -> bool {
        if constexpr (!compress_depth) {
          return false;
        }
        if (!exact_delta) {
          return false;
        }
        const double area_limit = initial_area + trial_area_allowance;
        const long double excess = static_cast<long double>(current_area) + delta.area - static_cast<long double>(area_limit);
        return provablyIncreases(excess, area_limit, initial_count);
      };
      auto old_id = original_id;
      auto depth = std::size_t{0};
      bool replay_ancestors = false;
      bool reused_driver = false;
      bool locally_scored = false;
      std::optional<std::size_t> boundary;
      const auto remember_window = [&](const ClusterSynthMetrics& score) {
        if (!boundary || !failure.single_trial || compress_depth) {
          return false;
        }
        const auto skew = score.skewNs();
        const auto depth = std::ranges::max(score.depths);
        if (!ruled_out(skew, score.arrival_max_ns, depth)) {
          return false;
        }
        // The immutable boundary ID fixes every internal receiver. Record
        // baseline values for the pins defining the global lower bounds,
        // including any extremum in a different subtree.
        const auto anchor = failure.path.size() - 1U;
        DeadCompaction::WindowProof proof{baseline.late[late_index[*boundary]], {}, skew, score.arrival_max_ns, depth};
        const auto edge = score.edge_arrival_max_ns.front() - score.edge_arrival_min_ns.front() == skew ? 0U : 1U;
        bool minimum = false, maximum = false, latest = false, deepest = false;
        const auto inspect = [&](const Visit& visit) {
          if (nodes[visit.node].driver) {
            return;
          }
          const auto late = nodes[visit.node].load.lateWindow();
          const auto local = edge ^ static_cast<std::size_t>(visit.inverted);
          const auto low = !minimum && visit.arrival[local] + late.min_ns[local] == score.edge_arrival_min_ns[edge];
          const auto high = !maximum && visit.arrival[local] + late.max_ns[local] == score.edge_arrival_max_ns[edge];
          const auto last
              = !latest && (visit.arrival.front() + late.max_ns.front() == proof.latest || visit.arrival.back() + late.max_ns.back() == proof.latest);
          const auto deep = !deepest && visit.depth == depth;
          if (low || high || last || deep) {
            proof.witnesses.push_back(baseline.late[late_index[visit.node]]);
            minimum |= low;
            maximum |= high;
            latest |= last;
            deepest |= deep;
          }
        };
        const auto complete = [&] { return minimum && maximum && latest && deepest; };
        if (locally_scored) {
          for (std::size_t id = 0; id < changed_late.size() && !complete(); ++id) {
            inspect(changed_late[id] ? *changed_late[id] : baseline.late[late_index[id]]);
          }
        } else {
          for (const auto& visit : trial_visits.late) {
            inspect(visit);
            if (complete()) {
              break;
            }
          }
        }
        if (!complete()) {
          return false;
        }
        failure.stable_suffix = anchor;
        failure.arrival_dependency = {anchor, *boundary};
        failure.rejected_window = std::move(proof);
        ++window_proofs;
        return true;
      };
      copied_ancestors.clear();
      while (driver) {
        const auto replacement = nodes.size();
        const auto height = parentHeight(nodes, trial_children);
        nodes.push_back({driver->load, std::move(trial_children), std::move(driver), height});
        const auto ancestor = parents[old_id];
        const bool congruent = memoize && physicallyCongruentLoad(nodes[old_id].load, nodes[replacement].load);
        if (!replay_ancestors) {
          delta.add(*nodes[old_id].driver, -1);
          delta.add(*nodes[replacement].driver, 1);
        }
        if (memoize) {
          // Only the copied ancestors retain the geometry identity. Their
          // ordered child loads are congruent, even if a child now has a new ID.
          geometry.resize(replacement + 1U, no_parent);
          geometry[replacement] = reused_driver ? geometry[old_id] : no_parent;
          if (replay_ancestors && locally_scored) {
            copied_ancestors.emplace_back(old_id, replacement);
          }
          if (!replay_ancestors) {
            if (depth == failure.path.size()) {
              failure.path.push_back(geometry[old_id]);
            }
            delta.unary_stages += static_cast<int>(unary(nodes[replacement])) - static_cast<int>(unary(nodes[old_id]));
            if (stable_path[old_id] && physicallyCongruentLoad(nodes[old_id].load, nodes[replacement].load)) {
              if (area_exceeds_budget()) {
                if (limit_to_deepest) {
                  ++branch_area_rejected;
                }
                failure.memoizable = false;
                break;
              }
              if (!compress_depth
                  && (provablyIncreases(delta.area, initial_area, initial_count) || provablyIncreases(delta.wire, initial_wire, initial_count))) {
                failure.stable_suffix = std::min(failure.stable_suffix.value_or(depth), depth);
                break;
              }
              if (limit_to_deepest && exact_delta) {
                const double wire_limit = initial_wire + reserve.wire_um;
                const long double wire_excess = static_cast<long double>(current_wire) + delta.wire - static_cast<long double>(wire_limit);
                if (provablyIncreases(wire_excess, wire_limit, initial_count)) {
                  ++branch_wire_rejected;
                  failure.memoizable = false;
                  break;
                }
              }
              const auto certify = [&](const std::vector<Visit>& visits, const LoadGroup& indices, FastStaAnalysisKind analysis) {
                if (visits.empty()) {
                  return true;
                }
                const auto& incoming = visits[indices[old_id]];
                if (legal_subtree(replacement, trial_start, incoming, analysis)) {
                  return true;
                }
                // A bypass with the same immutable local inputs and the
                // same incoming slew will fail the identical electrical
                // check even if another subtree has since contracted.
                if (failure.single_trial && (analysis == FastStaAnalysisKind::kLate || needsSeparateEarlyTiming(input.source))) {
                  failure.failed_timing = {depth, analysis, incoming.slew, incoming.worst_slew};
                  failure.stable_suffix = depth;
                } else {
                  failure.memoizable = false;
                }
                return false;
              };
              const bool run_early = needsSeparateEarlyTiming(input.source) || early_drivers + delta.early_drivers > 0;
              if (!certify(baseline.late, late_index, FastStaAnalysisKind::kLate)
                  || (run_early && !certify(baseline.early, early_index, FastStaAnalysisKind::kEarly))) {
                break;
              }
              if (!compress_depth && provablyIncreases(-delta.area, initial_area, initial_count)) {
                const ClosureReplay replay{baseline, late_index, early_index, trial_start};
                locally_scored = score_local(replay, replacement, old_id, run_early);
              }
              boundary = old_id;
              replay_ancestors = true;
            }
          }
        }
        if (ancestor == no_parent) {
          auto roots = tree.roots;
          std::ranges::replace(roots, old_id, replacement);
          if (area_exceeds_budget()) {
            if (limit_to_deepest) {
              ++branch_area_rejected;
            }
            failure.memoizable = false;
            break;
          }
          std::optional<NetParasitics> source_route;
          if (memoize && !replay_ancestors) {
            if (!compress_depth && provablyIncreases(delta.area, initial_area, initial_count)) {
              break;
            }
            const auto root_loads = loadsOf(nodes, roots);
            source_route = routing.measure(input.source.point, root_loads, input.source.pin_layers);
            if (!source_route
                || (!compress_depth && provablyIncreases(delta.wire + source_route->wirelength_um - baseline.source_wire, initial_wire, initial_count))) {
              // Source routing depends on the unchanged root loads as
              // well as the candidate, but not on the tree's timing.
              failure.source_geometry.clear();
              for (const auto root : tree.roots) {
                failure.source_geometry.push_back(geometry[root]);
              }
              break;
            }
            if (limit_to_deepest && exact_delta) {
              const auto source_cap_limit = LoadConstrainedCap(input.source.full_track_cap_limit_pf.value_or(input.source.cap_limit_pf),
                                                               input.source.electrical.cap_forced, root_loads);
              if (source_route->fullTrackLoadPf() <= source_cap_limit) {
                const double wire_limit = initial_wire + reserve.wire_um;
                const long double wire_excess = static_cast<long double>(current_wire) + delta.wire
                                                + static_cast<long double>(source_route->wirelength_um - baseline.source_wire)
                                                - static_cast<long double>(wire_limit);
                if (provablyIncreases(wire_excess, wire_limit, initial_count)) {
                  ++branch_wire_rejected;
                  failure.memoizable = false;
                  break;
                }
              }
            }
          }
          if (locally_scored) {
            // Compare the exact breadth-first sum when the signed wire
            // delta cannot prove the comparison despite rounding.
            const bool less_wire = provablyIncreases(-delta.wire, initial_wire, initial_count);
            auto& score = local_score.metrics;
            score.routed_wirelength_um = tree.metrics.routed_wirelength_um;
            if (!less_wire) {
              refresh_geometry();
              score.routed_wirelength_um = measure_geometry(roots).first;
            }
            const bool useful = ShouldDropRootRepeater(score, tree.metrics, input.target_skew_ns)
                                || (delta.unary_stages < 0 && (less_wire || score.routed_wirelength_um < tree.metrics.routed_wirelength_um)
                                    && score.skewNs() <= std::max(tree.metrics.skewNs(), input.target_skew_ns));
            if (!useful || (skew_ceiling_ns && score.skewNs() > *skew_ceiling_ns + kClosureTolerance)) {
              failure.memoizable = remember_window(score);
              break;
            }
            tree.roots = std::move(roots);
            tree.metrics.arrival_min_ns = score.arrival_min_ns;
            tree.metrics.arrival_max_ns = score.arrival_max_ns;
            tree.metrics.edge_arrival_min_ns = score.edge_arrival_min_ns;
            tree.metrics.edge_arrival_max_ns = score.edge_arrival_max_ns;
            tree.metrics.depths.swap(score.depths);
            unary_stages += delta.unary_stages;
            publish_local(baseline.late, late_index, local_score.late);
            if (!baseline.early.empty()) {
              publish_local(baseline.early, early_index, local_score.early);
            }
            for (std::size_t id = trial_start; id < geometry.size(); ++id) {
              if (geometry[id] == no_parent) {
                geometry[id] = next_geometry++;
              }
            }
            timing_cache.commit(next_geometry);
            geometry_stale = true;
            metrics_stale = true;
            return true;
          }
          refresh_geometry();
          const ClosureReplay replay{baseline, late_index, early_index, trial_start};
          bool used_repair = false;
          std::optional<ClusterSynthMetrics> metrics;
          if (limit_to_deepest && !memoize) {
            metrics = close_contraction(roots);
          } else {
            DirectClosureRejections trial_rejections;
            std::optional<std::size_t> failed_stage;
            metrics = close(input, routing, nodes, roots, limit_to_deepest ? &trial_rejections : nullptr, limit_to_deepest ? &failed_stage : nullptr,
                            memoize ? &timing_cache : nullptr, memoize ? &trial_visits : nullptr, source_route ? &*source_route : nullptr,
                            memoize ? &replay : nullptr);
            if (!metrics && limit_to_deepest && (trial_rejections.cap > 0U || failed_stage.has_value())) {
              metrics = close_contraction(roots);
              used_repair = metrics.has_value();
            }
          }
          const bool within_route = limit_to_deepest && metrics && fits_route_budget(*metrics, roots);
          if (limit_to_deepest) {
            ++branch_trials;
            branch_legal += metrics.has_value();
            branch_shorter += metrics && reduces_limiting_paths(*metrics);
            branch_wire_rejected += metrics && (reserve.exterior_um ? metrics->routed_wirelength_um - initial_wire > reserve.wire_um : !within_route);
            branch_exterior_rejected += reserve.exterior_um && metrics && trunk_extension(roots) - initial_extension > *reserve.exterior_um * dbu;
            branch_area_rejected += metrics && metrics->buffer_area_um2 > initial_area + trial_area_allowance;
            branch_delay_rejected += metrics && std::ranges::max(metrics->depths) < depth_limit && !fits_contraction_sequence(*metrics);
          }
          const bool affordable
              = metrics
                && (compress_depth ? metrics->buffer_area_um2 <= initial_area + trial_area_allowance : metrics->buffer_area_um2 < tree.metrics.buffer_area_um2);
          const bool monotone_depth = affordable && (!skew_ceiling_ns || metrics->skewNs() <= *skew_ceiling_ns + kClosureTolerance)
                                      && std::ranges::equal(metrics->depths, tree.metrics.depths, std::less_equal{});
          const bool useful = monotone_depth && [&] {
            if (limit_to_deepest) {
              return reduces_limiting_paths(*metrics) && within_route && fits_contraction_sequence(*metrics);
            }
            if constexpr (compress_depth) {
              return metrics->depths != tree.metrics.depths && metrics->arrival_max_ns <= incumbent->metrics.arrival_max_ns
                     && metrics->weighted_arrival_sum_ns <= incumbent->metrics.weighted_arrival_sum_ns
                     && metrics->skewNs() <= std::max(incumbent->metrics.skewNs(), input.target_skew_ns);
            }
            return ShouldDropRootRepeater(*metrics, tree.metrics, input.target_skew_ns)
                   || (std::ranges::count(metrics->internal_fanouts, 1U) < unary_stages && metrics->routed_wirelength_um < tree.metrics.routed_wirelength_um
                       && metrics->skewNs() <= std::max(tree.metrics.skewNs(), input.target_skew_ns));
          }();
          if (limit_to_deepest && useful) {
            CTSLOG.info(Loc::current(), "Depth contraction branch step: level=", levels[original_id],
                        ", limiting_sinks=", std::ranges::count(metrics->depths, depth_limit), ", wire_delta_um=", metrics->routed_wirelength_um - initial_wire,
                        ", extension_delta_um=", (trunk_extension(roots) - initial_extension) / dbu,
                        ", area_delta_um2=", metrics->buffer_area_um2 - initial_area, ", latest_ns=", metrics->arrival_max_ns);
          }
          if (useful) {
            metrics->used_final_buffer_level = tree.metrics.used_final_buffer_level;
            tree.metrics = std::move(*metrics);
            unary_stages = std::ranges::count(tree.metrics.internal_fanouts, 1U);
            metrics_stale = false;
            geometry_stale = false;
            tree.roots = std::move(roots);
            if (memoize) {
              if (used_repair) {
                sync_memoized_tree();
              } else {
                // Congruent ancestors already share cached electrical timing.
                // Give freshly priced stages identities only when committed.
                geometry.resize(nodes.size(), no_parent);
                for (std::size_t id = trial_start; id < geometry.size(); ++id) {
                  if (geometry[id] == no_parent) {
                    geometry[id] = next_geometry++;
                  }
                }
                timing_cache.commit(next_geometry);
                std::swap(baseline, trial_visits);
                index_baseline();
              }
            }
            return true;
          }
          failure.memoizable = metrics && remember_window(*metrics);
          break;
        }
        trial_children = nodes[ancestor].children;
        std::ranges::replace(trial_children, old_id, replacement);
        const auto& original = *nodes[ancestor].driver;
        const auto* proof = congruent ? &recertify_geometry(ancestor) : nullptr;
        reused_driver = proof != nullptr && proof->stable;
        if (reused_driver) {
          driver = withRecertifiedArrival(nodes[ancestor], nodes, trial_children, *proof);
        } else {
          const auto revised = loadsOf(nodes, trial_children);
          driver = placement.repositionRobustAt(original, revised, original.output);
          if (!driver) {
            // The highest fallback's immutable subtree captures the
            // sibling arrival windows used in every lower merge ranking.
            if (memoize) {
              if (depth + 1U == failure.path.size()) {
                failure.path.push_back(geometry[ancestor]);
              }
              if (!failure.arrival_dependency || failure.arrival_dependency->first < depth + 1U) {
                failure.arrival_dependency = {depth + 1U, ancestor};
              }
            }
            driver = placement.selectMerge(revised, original.load.polarity);
            if (driver) {
              auto low = original.output;
              auto high = driver->output;
              const double step = std::max(input.minimum_route_pitch_dbu, CellSpanDbu(driver->placement.geometry));
              while (ManhattanDbu(low, high) > step) {
                const auto point = midpoint(low, high);
                if (auto closer = placement.repositionRobustAt(*driver, revised, point, nullptr, &original)) {
                  driver = std::move(closer);
                  high = point;
                } else {
                  low = point;
                }
              }
            }
          }
        }
        ++depth;
        old_id = ancestor;
      }
      nodes.resize(trial_start);
      if (memoize && geometry.size() > trial_start) {
        geometry.resize(trial_start);
      }
      return false;
    };
    const auto try_compact_receivers = [&](std::size_t parent, const LoadGroup& children) {
      LoadGroup members(children.size());
      std::iota(members.begin(), members.end(), 0U);
      const auto upstream = parents[parent] == no_parent ? input.source.point : nodes[parents[parent]].driver->output;
      for (const auto target : {std::optional<Point<int>>{}, std::optional{upstream}}) {
        if (budget_exhausted()) {
          return false;
        }
        const ClusterHuddler huddler(nodes, children, timing, routing, input.minimum_route_pitch_dbu);
        auto merged = huddler.huddleCluster(members, placement, nodes[parent].load.polarity, target.has_value(), target);
        if (!merged) {
          continue;
        }
        const auto trial_start = nodes.size();
        auto moved_children = children;
        CompactionDelta delta;
        for (auto& [member, driver] : merged->pulled_children) {
          const auto& child = nodes[children[member]];
          delta.add(*child.driver, -1);
          delta.add(driver, 1);
          ClusterNode moved{driver.load, child.children, std::move(driver), child.height};
          moved_children[member] = nodes.size();
          nodes.push_back(std::move(moved));
        }
        DeadCompaction failure;
        if (try_replacement(parent, std::move(moved_children), std::move(merged->driver), trial_start, delta, failure)) {
          return true;
        }
        nodes.resize(trial_start);
      }
      return false;
    };
    const auto try_promote_limiting_receiver = [&](std::size_t id, std::size_t parent) {
      const auto stage = *nodes[id].driver;
      const auto receivers = nodes[id].children;
      for (const auto child : receivers) {
        if (budget_exhausted()) {
          return false;
        }
        if (levels[id] + 1U + nodes[child].height < depth_limit) {
          continue;
        }
        auto remaining = receivers;
        std::erase(remaining, child);
        auto reduced = placement.repositionRobustAt(stage, loadsOf(nodes, remaining), stage.output);
        if (!reduced) {
          continue;
        }
        auto children = nodes[parent].children;
        const auto supply = *nodes[parent].driver;
        const auto trial_start = nodes.size();
        *std::ranges::find(children, id) = trial_start;
        children.push_back(child);
        CompactionDelta delta;
        delta.add(stage, -1);
        delta.add(*reduced, 1);
        // Keep the sibling loads on their original supply and let only the
        // limiting receiver share the routed wire of the preceding stage.
        nodes.push_back({reduced->load, remaining, std::move(reduced), parentHeight(nodes, remaining)});
        const auto loads = loadsOf(nodes, children);
        auto driver = placement.repositionRobustAt(supply, loads, supply.output);
        if (!driver) {
          driver = placement.selectDepthDriver(loads, supply.load.polarity);
        }
        DeadCompaction failure;
        if (try_replacement(parent, std::move(children), std::move(driver), trial_start, delta, failure)) {
          return true;
        }
        nodes.resize(trial_start);
      }
      return false;
    };
    struct RebalancePeer
    {
      std::size_t id = 0U;
      bool leaf = false;
      Rect<int> bounds;
      double span = 0.0;
    };
    std::vector<RebalancePeer> rebalance_peers;
    std::size_t leaf_peer_spare_slots = 0U;
    if (limit_to_deepest && reserve.exterior_um) {
      rebalance_peers.reserve(order.size());
      for (const auto peer : order) {
        const auto& candidate = nodes[peer];
        if (candidate.driver && candidate.children.size() < input.max_fanout && levels[peer] + 1U < depth_limit) {
          RebalancePeer entry{.id = peer, .leaf = isLeafDriver(nodes, candidate)};
          if (entry.leaf) {
            entry.bounds = LoadBounds(loadsOf(nodes, candidate.children));
            entry.span = ManhattanDbu(entry.bounds.get_lower_left(), entry.bounds.get_upper_right());
            leaf_peer_spare_slots += input.max_fanout - candidate.children.size();
          }
          rebalance_peers.push_back(entry);
        }
      }
    }
    const auto try_rebalance_receivers = [&](std::size_t id) {
      if (budget_exhausted() || rebalance_peers.empty()) {
        return false;
      }
      const auto donor_key = memoize && id < geometry.size() && geometry[id] != no_parent ? std::optional{geometry[id]} : std::nullopt;
      if (donor_key && failed_rebalance.contains(*donor_key)) {
        return false;
      }
      const auto donor = nodes[id];
      const bool terminal_transfer = isLeafDriver(nodes, donor);
      for (const auto child : donor.children) {
        if (budget_exhausted()) {
          return false;
        }
        if (levels[id] + 1U + nodes[child].height < depth_limit) {
          continue;
        }
        const auto point = nodes[child].load.access_geom.point;
        std::vector<std::pair<double, std::size_t>> peers;
        for (const auto& entry : rebalance_peers) {
          const auto peer = entry.id;
          const auto& candidate = nodes[peer];
          if (levels[peer] >= levels[id] || candidate.load.polarity != donor.load.polarity || (terminal_transfer && !entry.leaf)) {
            continue;
          }
          const double distance = ManhattanDbu(point, candidate.driver->output);
          if (terminal_transfer) {
            const auto extension = ManhattanDbu(point, entry.bounds.clamp(point));
            if (extension > std::max(entry.span, input.minimum_route_pitch_dbu)) {
              continue;
            }
          }
          const auto available = max_cap - nodes[child].load.pin_cap_pf;
          if (routing.fullTrackExtensionCapPf(distance) <= available) {
            peers.emplace_back(distance, peer);
          }
        }
        std::ranges::sort(peers);
        for (const auto& [distance, peer] : peers | std::views::take(input.max_fanout)) {
          if (budget_exhausted()) {
            return false;
          }
          auto revised = tree.roots;
          std::map<std::size_t, LoadGroup> rosters;
          std::set<std::pair<std::size_t, std::size_t>, std::greater<>> pending;
          const auto roster = [&](std::size_t node) -> LoadGroup& {
            pending.emplace(levels[node], node);
            return rosters.try_emplace(node, nodes[node].children).first->second;
          };
          std::erase(roster(id), child);
          roster(peer).push_back(child);
          const auto trial_start = nodes.size();
          bool feasible = true;
          long double area_delta = 0.0L;
          while (!pending.empty()) {
            const auto stage = pending.begin()->second;
            pending.erase(pending.begin());
            auto& children = rosters.at(stage);
            auto& siblings = parents[stage] == no_parent ? revised : roster(parents[stage]);
            auto slot = std::ranges::find(siblings, stage);
            const auto original = *nodes[stage].driver;
            if (children.empty()) {
              area_delta -= static_cast<long double>(original.master->driver.liberty.area_um2);
              siblings.erase(slot);
              continue;
            }
            const auto loads = loadsOf(nodes, children);
            auto driver = placement.repositionRobustAt(original, loads, original.output);
            if (!driver) {
              driver = placement.selectDepthDriver(loads, original.load.polarity);
            }
            if (!driver) {
              feasible = false;
              break;
            }
            area_delta
                += static_cast<long double>(driver->master->driver.liberty.area_um2) - static_cast<long double>(original.master->driver.liberty.area_um2);
            *slot = nodes.size();
            const auto height = parentHeight(nodes, children);
            nodes.push_back({driver->load, std::move(children), std::move(driver), height});
          }
          const double area_limit = initial_area + trial_area_allowance;
          if (feasible
              && provablyIncreases(static_cast<long double>(tree.metrics.buffer_area_um2) + area_delta - static_cast<long double>(area_limit), area_limit,
                                   initial_count)) {
            ++branch_area_rejected;
            feasible = false;
          }
          if (feasible) {
            auto metrics = close_contraction(revised);
            ++branch_trials;
            branch_legal += metrics.has_value();
            if (metrics && std::ranges::equal(metrics->depths, tree.metrics.depths, std::less_equal{}) && reduces_limiting_paths(*metrics)
                && fits_route_budget(*metrics, revised) && metrics->buffer_area_um2 <= initial_area + trial_area_allowance
                && fits_contraction_sequence(*metrics)) {
              CTSLOG.info(Loc::current(), "Depth contraction receiver transfer: distance_um=", distance / dbu, ", donor_level=", levels[id],
                          ", receiver_level=", levels[peer], ", limiting_sinks=", std::ranges::count(metrics->depths, depth_limit),
                          ", source_cap_pf=", metrics->source_full_track_load_pf);
              const bool freed_budget
                  = metrics->buffer_area_um2 < tree.metrics.buffer_area_um2 || metrics->routed_wirelength_um < tree.metrics.routed_wirelength_um;
              metrics->used_final_buffer_level = tree.metrics.used_final_buffer_level;
              tree.roots = std::move(revised);
              tree.metrics = std::move(*metrics);
              sync_memoized_tree();
              if (freed_budget) {
                failed_in_sweep.clear();
                failed_rebalance.clear();
              }
              return true;
            }
          }
          nodes.resize(trial_start);
        }
      }
      if (donor_key) {
        failed_rebalance.insert(*donor_key);
      }
      return false;
    };
    const auto try_rebuild_limiting_branch = [&](std::size_t id) {
      const auto root = nodes[id];
      const auto level = levels[id];
      // Unary links have already been tried as bypasses. Repartition
      // the receivers once at their fork, not at every ancestor on the
      // same repeater chain. The source and a retained leaf cost two levels.
      if (root.children.size() < 2U || root.height <= 2U || level + root.height != depth_limit) {
        return false;
      }
      // Keep the sink clusters. Regroup their trunk from this branch's
      // actual drive point so other source entries retain their routes.
      LoadGroup frontier;
      auto pending = root.children;
      while (!pending.empty()) {
        const auto branch = pending.back();
        pending.pop_back();
        const auto& node = nodes[branch];
        if (!node.driver || isLeafDriver(nodes, node)) {
          frontier.push_back(branch);
        } else {
          pending.insert(pending.end(), node.children.rbegin(), node.children.rend());
        }
      }
      if (frontier.size() < 2U) {
        return false;
      }
      auto local = input;
      const auto& drive = *root.driver;
      local.source = {.point = drive.output,
                      .polarity = nodes[root.children.front()].load.polarity,
                      .cap_limit_pf = drive.master->hard_cap_pf,
                      .slew_ns = timing.referenceSlew(),
                      .liberty = drive.master->driver.liberty,
                      .electrical = drive.master->driver.output_limits,
                      .full_track_cap_limit_pf = drive.master->hard_cap_pf};
      local.root_ignore_fanout = 0U;
      const DriverPlacement local_placement(timing, routing, input.placementEnvironment(), drive.output, input.max_slew_ns, {},
                                            DriverPlacement::TrunkAnchors::kSourceFacing, input.prepared_placement,
                                            DriverPlacement::ExteriorPull::kBoundedLeavesAndTrunks, routing.hasTrackPromotion(),
                                            DriverPlacement::TrunkAccess::kPromotedDirections);
      const auto depth = root.height - 2U;
      const double exterior_room
          = *reserve.exterior_um + reclaimable_exterior_um + (initial_extension - trunk_extension(tree.roots) + trunk_extension({id})) / dbu;
      auto reformed = PlanRadialTree(local, timing, routing, local_placement, nodes, frontier, depth, nullptr, 0U, exterior_room);
      if (!reformed) {
        return false;
      }
      const auto trial_start = nodes.size();
      auto suffix = reformed->nodes | std::views::drop(trial_start);
      std::ranges::move(suffix, std::back_inserter(nodes));
      auto roots = std::move(reformed->tree.roots);
      auto driver = placement.repositionRobustAt(drive, loadsOf(nodes, roots), drive.output);
      if (!driver) {
        nodes.resize(trial_start);
        return false;
      }
      DeadCompaction failure;
      return try_replacement(id, std::move(roots), std::move(driver), trial_start, {}, failure, false);
    };
    // Adjacent branches can share a driver even when a unary leg cannot
    // be bypassed on its own.
    const auto join_repeaters = [&](std::size_t parent) {
      if (nodes[parent].children.size() < kMinBranchFanout || (memoize && known_dead(dead_joins, geometry[parent], parent, input.source.point))) {
        return false;
      }
      const auto siblings = nodes[parent].children;
      DeadCompaction failure{.children = siblings, .upstream = input.source.point};
      const auto parent_driver = *nodes[parent].driver;
      const auto bounding_box = [](const Rect<int>& a, const Rect<int>& b) {
        return Rect<int>{std::min(a.get_min_x(), b.get_min_x()), std::min(a.get_min_y(), b.get_min_y()), std::max(a.get_max_x(), b.get_max_x()),
                         std::max(a.get_max_y(), b.get_max_y())};
      };
      struct ChildBounds
      {
        Rect<int> box;
        double pin_cap_pf = 0.0;
        double largest_pin_pf = 0.0;
        bool has_built = false;
        bool nonnegative_pins = true;
      };
      std::vector<std::optional<ChildBounds>> bounds(siblings.size());
      for (std::size_t i = 0U; i < siblings.size(); ++i) {
        const auto& node = nodes[siblings[i]];
        if (!node.driver || isLeafDriver(nodes, node) || !node.driver->master->driver.liberty.timing_arc.positive_unate) {
          continue;
        }
        const auto& first = nodes[node.children.front()].load.access_geom.point;
        ChildBounds summary{Rect<int>{first, first}};
        for (const auto child : node.children) {
          const auto& load = nodes[child].load;
          summary.box = bounding_box(summary.box, {load.access_geom.point, load.access_geom.point});
          summary.pin_cap_pf += load.pin_cap_pf;
          summary.largest_pin_pf = std::max(summary.largest_pin_pf, load.pin_cap_pf);
          summary.has_built |= load.kind == LoadKind::kBuiltBuffer;
          summary.nonnegative_pins &= load.pin_cap_pf >= 0.0;
        }
        bounds[i] = summary;
      }
      for (std::size_t i = 0U; i < siblings.size(); ++i) {
        const auto first = siblings[i];
        if (!bounds[i]) {
          continue;
        }
        for (std::size_t j = i + 1U; j < siblings.size(); ++j) {
          const auto second = siblings[j];
          const auto fanout = nodes[first].children.size() + nodes[second].children.size();
          if (!bounds[j] || fanout > input.max_fanout || (nodes[first].children.size() != 1U && nodes[second].children.size() != 1U)) {
            continue;
          }
          const auto box = bounding_box(bounds[i]->box, bounds[j]->box);
          const auto hpwl_um = dbu > 0.0 ? ManhattanDbu(box.get_lower_left(), box.get_upper_right()) / dbu : 0.0;
          // With nonnegative pins, adding only the largest second-branch
          // pin is exact when that branch is unary, and a lower bound
          // otherwise. The second branch's own sum is also a lower bound.
          const double pin_cap = std::max(bounds[i]->pin_cap_pf + bounds[j]->largest_pin_pf, bounds[j]->pin_cap_pf);
          if (memoize && bounds[i]->nonnegative_pins && bounds[j]->nonnegative_pins
              && (pin_cap > max_cap || (wire_cap > 0.0 && (bounds[i]->has_built || bounds[j]->has_built) && pin_cap + hpwl_um * wire_cap > max_cap))) {
            continue;
          }
          const auto first_point = nodes[first].driver->output;
          const auto second_point = nodes[second].driver->output;
          auto children = nodes[first].children;
          children.insert(children.end(), nodes[second].children.begin(), nodes[second].children.end());
          const auto loads = loadsOf(nodes, children);
          const auto facing = box.clamp(parent_driver.output);
          const std::array points{midpoint(first_point, second_point), first_point, second_point, facing};
          for (auto candidate = points.begin(); candidate != points.end(); ++candidate) {
            if (memoize && std::find(points.begin(), candidate, *candidate) != candidate) {
              continue;
            }
            auto driver = placement.selectAt(loads, nodes[first].load.polarity, *candidate);
            if (!driver) {
              continue;
            }
            const auto trial_start = nodes.size();
            const auto height = parentHeight(nodes, children);
            CompactionDelta delta;
            if (memoize) {
              delta.add(*nodes[first].driver, -1);
              delta.add(*nodes[second].driver, -1);
              delta.add(*driver, 1);
              delta.unary_stages -= static_cast<int>(unary(nodes[first])) + static_cast<int>(unary(nodes[second]));
              delta.unary_stages += children.size() == 1U && nodes[children.front()].driver.has_value();
            }
            nodes.push_back({driver->load, children, std::move(driver), height});
            auto revised = siblings;
            revised[i] = trial_start;
            revised.erase(revised.begin() + static_cast<std::ptrdiff_t>(j));
            auto parent_choice = placement.repositionRobustAt(parent_driver, loadsOf(nodes, revised), parent_driver.output);
            if (try_replacement(parent, std::move(revised), std::move(parent_choice), trial_start, delta, failure)) {
              return true;
            }
            nodes.resize(trial_start);
          }
        }
      }
      if (memoize && failure.memoizable) {
        record_dead(dead_joins, geometry[parent], std::move(failure));
      }
      return false;
    };
    if (!compress_depth && std::ranges::any_of(join_candidates | std::views::reverse, join_repeaters)) {
      changed = true;
      continue;
    }
    // Some branches have several equally deep paths. Price replacing the
    // entire layer under a shared parent before searching individual legs.
    if (compress_depth) {
      for (const auto parent : order | std::views::reverse) {
        const auto& node = nodes[parent];
        if (node.children.size() < kMinBranchFanout || node.height <= 2U || (limit_to_deepest && levels[parent] + node.height < depth_limit)) {
          continue;
        }
        LoadGroup children;
        std::size_t bypasses = 0U;
        CompactionDelta delta;
        for (const auto id : node.children) {
          const auto& child = nodes[id];
          if (child.height + 1U == node.height && (candidate_kinds[id] & kBypassCandidate) != 0U) {
            children.insert(children.end(), child.children.begin(), child.children.end());
            delta.add(*child.driver, -1);
            ++bypasses;
          } else {
            children.push_back(id);
          }
          if (children.size() > input.max_fanout) {
            break;
          }
        }
        if (bypasses < kMinBranchFanout || children.size() > input.max_fanout) {
          continue;
        }
        const auto loads = loadsOf(nodes, children);
        const auto& existing = *node.driver;
        auto driver = placement.selectDepthDriver(loads, existing.load.polarity);
        DeadCompaction failure;
        if (try_replacement(parent, children, std::move(driver), nodes.size(), delta, failure)
            || (limit_to_deepest && try_compact_receivers(parent, children))) {
          changed = true;
          break;
        }
      }
      if (changed) {
        continue;
      }
    }
    if (limit_to_deepest) {
      // Give routes serving more of the limiting frontier first access
      // to the contraction pass and bounded reserve before small leaf cuts.
      std::ranges::stable_sort(bypass_candidates, {}, [&](auto id) { return nodes[id].load.sink_weight; });
    }
    for (const auto id : bypass_candidates | std::views::reverse) {
      if (budget_exhausted()) {
        break;
      }
      const auto parent = parents[id];
      const auto& removed = nodes[id];
      const auto removed_anchor = removed.driver->output;
      const auto upstream = parents[parent] == no_parent ? input.source.point : nodes[parents[parent]].driver->output;
      const auto sweep_key
          = memoize && limit_to_deepest ? std::optional{std::tuple{geometry[id], geometry[parent], upstream.get_x(), upstream.get_y()}} : std::nullopt;
      if (sweep_key && failed_in_sweep.contains(*sweep_key)) {
        continue;
      }
      std::array<bool, static_cast<std::size_t>(BypassPlacement::kCount)> dead{};
      if (memoize) {
        const auto variants = std::span{dead}.first(
            limit_to_deepest ? dead.size() : static_cast<std::size_t>(compress_depth ? BypassPlacement::kRemovedAnchor : BypassPlacement::kDepth));
        for (std::size_t variant = 0U; variant < variants.size(); ++variant) {
          variants[variant] = known_dead(dead_bypasses[variant], geometry[id], parent, upstream);
        }
        if (std::ranges::all_of(variants, std::identity{})) {
          continue;
        }
      }
      auto children = nodes[parent].children;
      if (children.size() - 1U + removed.children.size() > input.max_fanout) {
        if (limit_to_deepest && children.size() < input.max_fanout && try_promote_limiting_receiver(id, parent)) {
          changed = true;
          break;
        }
        if (sweep_key) {
          failed_in_sweep.insert(*sweep_key);
        }
        continue;
      }
      std::erase(children, id);
      children.insert(children.end(), removed.children.begin(), removed.children.end());
      const auto loads = loadsOf(nodes, children);
      const auto parent_driver = *nodes[parent].driver;
      const auto bbox = LoadBounds(loads);
      const auto facing = bbox.clamp(upstream);
      const double area_before_step = tree.metrics.buffer_area_um2;
      const double wire_before_step = tree.metrics.routed_wirelength_um;
      CompactionDelta delta;
      delta.add(*removed.driver, -1);
      if (memoize) {
        delta.unary_stages -= unary(removed);
      }
      const auto trial_start = nodes.size();
      const auto try_bypass = [&](BypassPlacement variant, const auto& select) {
        const auto slot = static_cast<std::size_t>(variant);
        if (dead[slot]) {
          return false;
        }
        DeadCompaction failure{.upstream = upstream, .single_trial = true};
        if (memoize) {
          failure.children = nodes[parent].children;
          failure.path.push_back(geometry[parent]);
        }
        if (try_replacement(parent, children, select(), trial_start, delta, failure)) {
          return true;
        }
        if (memoize && failure.memoizable) {
          record_dead(dead_bypasses[slot], geometry[id], std::move(failure));
        }
        return false;
      };
      const auto middle = midpoint(parent_driver.output, facing);
      const auto try_middle = [&] {
        if (!memoize || middle != facing) {
          return try_bypass(BypassPlacement::kMiddle, [&] { return placement.selectAt(loads, parent_driver.load.polarity, middle); });
        }
        // The same child roster and upstream point reproduce the identical
        // midpoint. Reuse the facing failure certificate for both variants.
        const auto key = geometry[id];
        auto& facing_failures = dead_bypasses[static_cast<std::size_t>(BypassPlacement::kFacing)];
        if (known_dead(facing_failures, key, parent, upstream)) {
          record_dead(dead_bypasses[static_cast<std::size_t>(BypassPlacement::kMiddle)], key, *facing_failures[key]);
        }
        return false;
      };
      changed = try_bypass(BypassPlacement::kOriginal, [&] { return placement.repositionRobustAt(parent_driver, loads, parent_driver.output); })
                || try_bypass(BypassPlacement::kFacing, [&] { return placement.selectAt(loads, parent_driver.load.polarity, facing); }) || try_middle()
                || try_bypass(BypassPlacement::kMerge, [&] { return placement.selectMerge(loads, parent_driver.load.polarity); })
                || (compress_depth
                    && (try_bypass(BypassPlacement::kDepth, [&] { return placement.selectDepthDriver(loads, parent_driver.load.polarity); })
                        || try_bypass(BypassPlacement::kUpstreamMidpoint, [&] {
                             // Shorten the supply leg when removing the old
                             // stage extends the driving leg toward its loads.
                             const auto anchor = bbox.clamp(removed_anchor);
                             return placement.selectAt(loads, parent_driver.load.polarity, midpoint(upstream, anchor));
                           })));
      if (!changed && limit_to_deepest) {
        changed = try_bypass(BypassPlacement::kRemovedAnchor, [&] { return placement.selectAt(loads, parent_driver.load.polarity, removed_anchor); })
                  || try_compact_receivers(parent, children);
        if (!changed && nodes[id].children.size() >= kMinBranchFanout && nodes[parent].children.size() < input.max_fanout) {
          changed = try_promote_limiting_receiver(id, parent);
        }
        if (!changed) {
          // A joined branch can have a legal minimum-area cell and still
          // lose the stage-delay saving to its larger output load.
          for (const auto& anchor : {parent_driver.output, facing, removed_anchor}) {
            auto fast = placement.selectRadialAt(loads, parent_driver.load.polarity, anchor, 0.0, 0.0);
            DeadCompaction failure;
            if (try_replacement(parent, children, std::move(fast), trial_start, delta, failure)) {
              changed = true;
              break;
            }
          }
        }
        if (!changed) {
          // A legal driver at the load span can overextend its supply.
          // Keep the closest certified position toward the old parent
          // and try the two adjoining nets as one replacement.
          if (auto supported = placement.selectDepthDriver(loads, parent_driver.load.polarity)) {
            auto low = parent_driver.output;
            auto high = supported->output;
            const double step = std::max(input.minimum_route_pitch_dbu, CellSpanDbu(supported->placement.geometry));
            while (ManhattanDbu(low, high) > step) {
              const auto middle = midpoint(low, high);
              if (auto closer = placement.repositionRobustAt(*supported, loads, middle)) {
                high = middle;
                supported = std::move(closer);
              } else {
                low = middle;
              }
            }
            DeadCompaction failure;
            changed = try_replacement(parent, children, std::move(supported), trial_start, delta, failure);
          }
        }
      }
      if (changed) {
        if (tree.metrics.buffer_area_um2 < area_before_step || tree.metrics.routed_wirelength_um < wire_before_step) {
          failed_in_sweep.clear();
          failed_rebalance.clear();
        }
        break;
      }
      if (sweep_key) {
        failed_in_sweep.insert(*sweep_key);
      }
    }
    if (limit_to_deepest && !prefer_source && !changed && !budget_exhausted()) {
      promote_source();
    }
    if (limit_to_deepest && !changed && !budget_exhausted() && reserve.exterior_um) {
      // A parallel driver can take a limiting receiver when the donor's
      // supply cannot drive it. Certify both branches and their shared feed.
      changed = std::ranges::any_of(bypass_candidates | std::views::reverse, try_rebalance_receivers);
      // Single-sink leaf transfers consume at least one closure trial and one
      // lower-level leaf fanout slot per limiting sink; skip the scan when
      // neither capacity can possibly clear the limiting frontier.
      const auto limiting_sinks = static_cast<std::size_t>(std::ranges::count(tree.metrics.depths, depth_limit));
      const auto remaining_trials = source_trials + branch_trials < max_closure_trials ? max_closure_trials - (source_trials + branch_trials) : 0U;
      if (!changed && !budget_exhausted() && limiting_sinks <= leaf_peer_spare_slots && limiting_sinks <= remaining_trials) {
        changed = std::ranges::any_of(order | std::views::reverse, [&](std::size_t id) {
          return levels[id] + nodes[id].height == depth_limit && isLeafDriver(nodes, nodes[id]) && try_rebalance_receivers(id);
        });
      }
      if (!changed && !budget_exhausted()) {
        changed = std::ranges::any_of(order | std::views::reverse, try_rebuild_limiting_branch);
      }
    }
    if (limit_to_deepest && !changed && !budget_exhausted() && reserve.wire_um > 0.0 && !reserve.exterior_um
        && std::ranges::max(tree.metrics.depths) == depth_limit) {
      const auto entry_span = incumbent->metrics.source_wirelength_um;
      // Extend the stalled partial sequence from its current geometry.
      // Repartitioning the interior can spend wire across several tiers.
      // Exterior reach competes for tracks on both neighboring nets.
      reserve = {.wire_um = depth_limit * entry_span, .exterior_um = (2.0 / 3.0) * entry_span};
      for (const auto id : bypass_candidates) {
        const auto& node = nodes[id];
        const auto output = node.driver->output;
        const auto exterior = ManhattanDbu(output, LoadBounds(loadsOf(nodes, node.children)).clamp(output));
        reclaimable_exterior_um = std::max(reclaimable_exterior_um, exterior / dbu);
      }
      reclaimable_exterior_um = std::min(reclaimable_exterior_um, entry_span);
      trial_area_allowance = (incumbent->roots.size() + 1U) * driver_area;
      failed_in_sweep.clear();
      failed_rebalance.clear();
      for (auto& table : dead_bypasses) {
        table.clear();
      }
      dead_joins.clear();
      CTSLOG.info(Loc::current(), "Depth contraction continued: limiting_sinks=", std::ranges::count(tree.metrics.depths, depth_limit),
                  ", wire_delta_um=", tree.metrics.routed_wirelength_um - initial_wire,
                  ", extension_delta_um=", (trunk_extension(tree.roots) - initial_extension) / dbu);
      changed = true;
    }
  }
  refresh_metrics();
  if (limit_to_deepest && depth_limit > 2U && std::ranges::max(tree.metrics.depths) == depth_limit) {
    // Keep the certified lower forest and give the port one upper tier
    // in which to regroup the branches that could not contract in place.
    const auto boundary_height = depth_limit - 2U;
    auto pending = tree.roots;
    LoadGroup frontier;
    while (!pending.empty()) {
      const auto id = pending.back();
      pending.pop_back();
      const auto& node = nodes[id];
      if (node.height > boundary_height && node.driver && node.driver->master->driver.liberty.timing_arc.positive_unate) {
        pending.insert(pending.end(), node.children.rbegin(), node.children.rend());
      } else {
        frontier.push_back(id);
      }
    }
    if (CanCloseFrontier(frontier.size(), EffectiveRootMaxFanout(input))) {
      const auto trial_start = nodes.size();
      AssignmentWork work;
      if (auto closed = CloseTree(input, routing, placement, timing, nodes, frontier, work, nullptr, nullptr, nullptr, reuse, true);
          closed && fits_route_budget(closed->metrics, closed->roots)
          && PrefersDepthCompression(closed->metrics, incumbent->metrics, area_allowance, input.target_skew_ns)) {
        tree = std::move(*closed);
      } else {
        nodes.resize(trial_start);
      }
    }
  }
  if (limit_to_deepest) {
    const auto remaining = [&](auto&& count, std::size_t branch, std::size_t height) -> std::size_t {
      if (height == 0U) {
        return !nodes[branch].driver;
      }
      std::size_t sinks = 0U;
      for (const auto child : nodes[branch].children) {
        if (nodes[child].height >= height - 1U) {
          sinks += count(count, child, height - 1U);
        }
      }
      return sinks;
    };
    const auto trace = [&](auto&& visit, std::size_t id, std::size_t level) -> void {
      const auto& node = nodes[id];
      const auto sinks = node.driver && level <= depth_limit ? remaining(remaining, id, depth_limit - level) : 0U;
      if (sinks == 0U) {
        return;
      }
      CTSLOG.info(Loc::current(), "Depth contraction remaining branch: level=", level, ", x_dbu=", node.driver->output.get_x(),
                  ", y_dbu=", node.driver->output.get_y(), ", limiting_sinks=", sinks);
      if (reserve.exterior_um && level < 2U && nodes[id].children.size() < input.max_fanout) {
        for (const auto child : node.children) {
          visit(visit, child, level + 1U);
        }
      }
    };
    for (const auto id : tree.roots) {
      trace(trace, id, 0U);
    }
    CTSLOG.info(Loc::current(), "Depth-limiting contraction: root=", input.root_net->get_name(), ", depth=", depth_limit,
                ", trial_depth=", std::ranges::max(tree.metrics.depths), ", source_trials=", source_trials, ", source_legal=", source_legal,
                ", lowest_source_cap_pf=", lowest_source_cap, ", branch_trials=", branch_trials, ", branch_legal=", branch_legal,
                ", branch_shorter=", branch_shorter, ", branch_wire_rejected=", branch_wire_rejected, ", branch_delay_rejected=", branch_delay_rejected,
                ", wire_reserve_um=", reserve.wire_um, ", exterior_reserve_um=", reserve.exterior_um.value_or(reserve.wire_um),
                ", branch_exterior_rejected=", branch_exterior_rejected, ", provisional_area_um2=", trial_area_allowance,
                ", branch_area_rejected=", branch_area_rejected, ", limiting_sinks_before=", std::ranges::count(incumbent->metrics.depths, depth_limit),
                ", limiting_sinks_after=", std::ranges::count(tree.metrics.depths, depth_limit));
  }
  if (window_proofs != 0U) {
    CTSLOG.info(Loc::current(), "Compaction window proofs: stored=", window_proofs, ", reused=", window_hits);
  }
  if (source_steps_out != nullptr) {
    *source_steps_out = source_steps;
  }
  if (incumbent
      && (compress_depth ? !PrefersDepthCompression(tree.metrics, incumbent->metrics, area_allowance, input.target_skew_ns)
                         : std::ranges::max(tree.metrics.depths) >= std::ranges::max(incumbent->metrics.depths))) {
    tree = std::move(*incumbent);
    nodes.resize(before);
    return;
  }
  DiscardUnusedHubs(nodes, before, tree.roots);
}

auto CompactClosedTree(const ClusterSynthInput& input, const RouteEstimator& routing, const DriverPlacement& placement, const StageTimingModel& timing,
                       std::vector<ClusterNode>& nodes, ClosedTree& tree, ClosureMemoization reuse, bool compress_depth, std::optional<double> skew_ceiling_ns)
    -> void
{
  if (compress_depth) {
    compactClosedTree<true>(input, routing, placement, timing, nodes, tree, reuse, false, true, {}, skew_ceiling_ns);
  } else {
    compactClosedTree<false>(input, routing, placement, timing, nodes, tree, reuse, false, true, {}, skew_ceiling_ns);
  }
}

auto ContractTreeDepth(const ClusterSynthInput& input, const RouteEstimator& routing, const DriverPlacement& placement, const StageTimingModel& timing,
                       std::vector<ClusterNode>& nodes, ClosedTree& tree) -> void
{
  const auto depth = std::ranges::max(tree.metrics.depths);
  // A competing orientation can spend the span of one entry net to avoid
  // a repeater tier. Bound the sum of any added wire and exterior reach.
  for (const auto route_reserve_um : {0.0, tree.metrics.source_wirelength_um}) {
    for (const bool prefer_source : {true, false}) {
      std::size_t source_steps = 0U;
      compactClosedTree<true>(input, routing, placement, timing, nodes, tree, ClosureMemoization::kEnabled, true, prefer_source, {route_reserve_um},
                              std::nullopt, &source_steps);
      if (std::ranges::max(tree.metrics.depths) < depth) {
        return;
      }
      if (prefer_source && source_steps == 0U) {
        break;
      }
    }
  }
}

auto CompactPromotedTrunks(const ClusterSynthInput& input, const RouteEstimator& routing, const DriverPlacement& placement, std::vector<ClusterNode>& nodes,
                           ClosedTree& tree) -> void
{
  const auto no_parent = nodes.size();
  const auto source = input.source.point;
  const double exterior_before = TrunkExtensionDbu(nodes, tree.roots);
  double exterior = exterior_before;
  const auto access = [&](const Point<int>& output, const LoadGroup& children) { return routing.trunkPinAccessCrossingUm(output, loadsOf(nodes, children)); };
  const auto projected = [&](const DriverChoice& driver, const std::vector<ClockLoad>& loads) {
    const auto& master = *driver.master;
    const double limit = LoadConstrainedCap(master.hard_cap_pf, master.driver.output_limits.cap_forced, loads);
    return RouteEstimator::projectedDriverLoadPf(driver.route, limit, true, false, input.source.default_port_cap_budget) - limit;
  };
  const auto retain = [&](LoadGroup roots) {
    const double reach = TrunkExtensionDbu(nodes, roots);
    if (reach >= exterior) {
      return false;
    }
    const auto source_loads = loadsOf(nodes, roots);
    const auto source_route = routing.measure(source, source_loads, input.source.pin_layers);
    const auto source_limit
        = LoadConstrainedCap(input.source.full_track_cap_limit_pf.value_or(input.source.cap_limit_pf), input.source.electrical.cap_forced, source_loads);
    if (!source_route || RouteEstimator::projectedDriverLoadPf(*source_route, source_limit, true, false, input.source.default_port_cap_budget) > source_limit) {
      return false;
    }
    auto metrics = close(input, routing, nodes, roots, nullptr, nullptr, nullptr, nullptr, &*source_route);
    if (!metrics || metrics->depths != tree.metrics.depths || metrics->terminal_count != tree.metrics.terminal_count
        || metrics->buffer_area_um2 > tree.metrics.buffer_area_um2 || metrics->routed_wirelength_um > tree.metrics.routed_wirelength_um + kClosureTolerance
        || metrics->weighted_arrival_sum_ns > tree.metrics.weighted_arrival_sum_ns + kClosureTolerance
        || metrics->arrival_max_ns > tree.metrics.arrival_max_ns + kClosureTolerance || !withinSkewBudget(tree.metrics, *metrics, input.target_skew_ns)) {
      return false;
    }
    metrics->used_final_buffer_level = tree.metrics.used_final_buffer_level;
    tree.roots = std::move(roots);
    tree.metrics = std::move(*metrics);
    exterior = reach;
    return true;
  };

  const auto is_trunk = [&](std::size_t id) {
    return nodes[id].driver && std::ranges::all_of(nodes[id].children, [&](auto child) { return nodes[child].driver.has_value(); });
  };
  std::size_t shared = 0U;
  std::size_t shared_driver_fits = 0U;
  std::size_t shared_access_fits = 0U;
  for (std::size_t i = 0U; i < tree.roots.size(); ++i) {
    for (std::size_t j = i + 1U; j < tree.roots.size(); ++j) {
      const auto first = tree.roots[i];
      const auto second = tree.roots[j];
      const auto a_children = nodes[first].children;
      const auto b_children = nodes[second].children;
      if (!is_trunk(first) || !is_trunk(second) || (a_children.size() != 1U && b_children.size() != 1U)
          || a_children.size() + b_children.size() > input.max_fanout) {
        continue;
      }
      auto children = a_children;
      children.insert(children.end(), b_children.begin(), b_children.end());
      const auto a = LoadBounds(loadsOf(nodes, a_children)).clamp(source);
      const auto b = LoadBounds(loadsOf(nodes, b_children)).clamp(source);
      if (std::ranges::any_of(children, [&](auto id) { return nodes[id].load.polarity != nodes[children.front()].load.polarity; })
          || ManhattanDbu(source, a) + ManhattanDbu(source, b) <= ManhattanDbu(a, b)) {
        continue;
      }
      const double before_access = access(source, tree.roots) + access(nodes[first].driver->output, nodes[first].children)
                                   + access(nodes[second].driver->output, nodes[second].children);
      auto roots = tree.roots;
      roots.erase(roots.begin() + static_cast<std::ptrdiff_t>(j));
      const auto first_output = nodes[first].driver->output;
      const auto second_output = nodes[second].driver->output;
      const auto try_entry = [&](const LoadGroup& receivers, double child_crossing_gain) {
        const auto loads = loadsOf(nodes, receivers);
        const auto near = LoadBounds(loads).clamp(source);
        const auto center = midpoint(source, near);
        const auto try_anchor = [&](const Point<int>& anchor) {
          auto driver = placement.selectAt(loads, input.source.polarity, anchor, true);
          if (!driver || projected(*driver, loads) > 0.0) {
            return false;
          }
          ++shared_driver_fits;
          auto original
              = std::exchange(nodes[first], ClusterNode{driver->load, receivers, std::move(driver), parentHeight(nodes, receivers), nodes[first].origin});
          if (access(source, roots) + access(nodes[first].driver->output, receivers) <= before_access + child_crossing_gain + kClosureTolerance) {
            ++shared_access_fits;
            if (retain(roots)) {
              return true;
            }
          }
          nodes[first] = std::move(original);
          return false;
        };
        const auto last_source_fit = [&](Point<int> from, Point<int> to) {
          auto entries = loadsOf(nodes, roots);
          auto& entry = entries[i];
          const auto pin_offset = entry.access_geom.point - first_output;
          const double limit
              = LoadConstrainedCap(input.source.full_track_cap_limit_pf.value_or(input.source.cap_limit_pf), input.source.electrical.cap_forced, entries);
          const auto fits = [&](const Point<int>& position) {
            entry.access_geom.point = position + pin_offset;
            const auto route = routing.measure(source, entries, input.source.pin_layers);
            return route && RouteEstimator::projectedDriverLoadPf(*route, limit, true, false, input.source.default_port_cap_budget) <= limit;
          };
          if (fits(to)) {
            return to;
          }
          const auto& geometry = nodes[first].driver->placement.geometry;
          const double step = std::max({1.0, static_cast<double>(input.minimum_route_pitch_dbu), CellSpanDbu(geometry)});
          while (ManhattanDbu(from, to) > step) {
            const auto middle = midpoint(from, to);
            if (fits(middle)) {
              from = middle;
            } else {
              to = middle;
            }
          }
          return from;
        };
        const std::array stations{near, midpoint(center, near), center, midpoint(source, center)};
        return std::ranges::any_of(stations,
                                   [&](const auto& station) {
                                     return try_anchor(station) || try_anchor({first_output.get_x(), station.get_y()})
                                            || try_anchor({second_output.get_x(), station.get_y()}) || try_anchor({station.get_x(), first_output.get_y()})
                                            || try_anchor({station.get_x(), second_output.get_y()});
                                   })
               || try_anchor(last_source_fit(first_output, {first_output.get_x(), near.get_y()}))
               || try_anchor(last_source_fit(second_output, {second_output.get_x(), near.get_y()}))
               || try_anchor(last_source_fit(first_output, {near.get_x(), first_output.get_y()}))
               || try_anchor(last_source_fit(second_output, {near.get_x(), second_output.get_y()})) || try_anchor(first_output) || try_anchor(second_output);
      };
      if (try_entry(children, 0.0)) {
        ++shared;
        break;
      }
      // If the two hubs cannot fit as separate loads on the same entry,
      // continue the shared run through the next tier and fork there.
      const auto try_shared_hub = [&](std::size_t left, std::size_t right) {
        if (!is_trunk(left) || !is_trunk(right)) {
          return false;
        }
        const auto& left_hub = nodes[left];
        const auto& right_hub = nodes[right];
        LoadGroup fork = left_hub.children;
        fork.insert(fork.end(), right_hub.children.begin(), right_hub.children.end());
        if (fork.size() > input.max_fanout
            || std::ranges::any_of(fork, [&](auto id) { return nodes[id].load.polarity != nodes[fork.front()].load.polarity; })) {
          return false;
        }
        const auto loads = loadsOf(nodes, fork);
        const auto bounds = LoadBounds(loads);
        const auto toward_source = bounds.clamp(source);
        const auto left_output = left_hub.driver->output;
        const auto right_output = right_hub.driver->output;
        const auto old_crossing = access(left_output, left_hub.children) + access(right_output, right_hub.children);
        auto receivers = children;
        std::erase(receivers, right);
        for (const auto& anchor : {toward_source, midpoint(bounds.get_lower_left(), bounds.get_upper_right()), bounds.clamp(left_output),
                                   bounds.clamp(right_output), midpoint(left_output, right_output), left_output, right_output}) {
          auto hub = placement.selectAt(loads, left_hub.load.polarity, anchor, true);
          if (!hub || projected(*hub, loads) > 0.0) {
            continue;
          }
          const auto gain = old_crossing - access(hub->output, fork);
          auto original = std::exchange(nodes[left], ClusterNode{hub->load, fork, std::move(hub), parentHeight(nodes, fork), nodes[left].origin});
          if (try_entry(receivers, gain)) {
            return true;
          }
          nodes[left] = std::move(original);
        }
        return false;
      };
      if (std::ranges::any_of(a_children,
                              [&](auto left) { return std::ranges::any_of(b_children, [&](auto right) { return try_shared_hub(left, right); }); })) {
        ++shared;
        break;
      }
    }
  }

  // Reprice the path from the moved driver through the port. A move on a
  // straight shared run can spend less upstream capacitance than its length.
  LoadGroup parents(nodes.size(), no_parent);
  auto order = tree.roots;
  for (std::size_t i = 0U; i < order.size(); ++i) {
    const auto id = order[i];
    for (const auto child : nodes[id].children) {
      parents[child] = id;
      order.push_back(child);
    }
  }
  std::size_t moved = 0U;
  std::size_t coupled = 0U;
  const auto recenter = [&](std::size_t id) {
    const auto& node = nodes[id];
    if (!node.driver || isLeafDriver(nodes, node)) {
      return;
    }
    const auto loads = loadsOf(nodes, node.children);
    const auto output = node.driver->output;
    const auto bounds = LoadBounds(loads);
    const auto target = bounds.clamp(output);
    if (target == output) {
      return;
    }
    const auto reachable = routing.trunkAccessTarget(output, target);
    const auto center = midpoint(output, reachable);
    for (const auto& anchor : {reachable, midpoint(center, reachable), center, midpoint(output, center), Point<int>{output.get_x(), target.get_y()},
                               Point<int>{target.get_x(), output.get_y()}}) {
      if (routing.blocksTrunkAccessMove(output, anchor)) {
        continue;
      }
      auto driver = placement.repositionRobustAt(*node.driver, loads, anchor);
      if (!driver || projected(*driver, loads) > std::max(0.0, projected(*node.driver, loads))
          || ManhattanDbu(driver->output, bounds.clamp(driver->output)) >= ManhattanDbu(output, target)
          || access(driver->output, node.children) > access(output, node.children) + kClosureTolerance) {
        continue;
      }
      const auto parent = parents[id];
      const auto& incoming = parent == no_parent ? tree.roots : nodes[parent].children;
      const auto upstream = parent == no_parent ? source : nodes[parent].driver->output;
      const double before_access = access(upstream, incoming);
      std::vector<std::pair<std::size_t, ClusterNode>> saved;
      const auto replace = [&](std::size_t stage, DriverChoice replacement) {
        auto original = nodes[stage];
        nodes[stage].load = replacement.load;
        nodes[stage].driver = std::move(replacement);
        saved.emplace_back(stage, std::move(original));
      };
      const auto prior_incoming = loadsOf(nodes, incoming);
      replace(id, std::move(*driver));
      const auto rollback = [&](std::size_t keep) {
        while (saved.size() > keep) {
          auto& [stage, original] = saved.back();
          nodes[stage] = std::move(original);
          saved.pop_back();
        }
      };
      const auto repriceToSource = [&](std::size_t ancestor) {
        for (; ancestor != no_parent; ancestor = parents[ancestor]) {
          const auto& stage = nodes[ancestor];
          const auto receivers = loadsOf(nodes, stage.children);
          auto repriced = placement.recertifyAt(*stage.driver, *stage.driver->master, receivers);
          const auto& baseline = ancestor == parent ? prior_incoming : receivers;
          if (!repriced || repriced->output != stage.driver->output || repriced->load.access_geom.point != stage.load.access_geom.point
              || projected(*repriced, receivers) > std::max(0.0, projected(*stage.driver, baseline)) + kClosureTolerance) {
            return false;
          }
          replace(ancestor, std::move(*repriced));
        }
        return true;
      };
      if (access(upstream, incoming) <= before_access + kClosureTolerance && repriceToSource(parent) && retain(tree.roots)) {
        ++moved;
        return;
      }
      rollback(1U);
      if (parent != no_parent) {
        const auto receivers = loadsOf(nodes, incoming);
        const auto supply_target = LoadBounds(receivers).clamp(upstream);
        const auto shifted = upstream + (nodes[id].driver->output - output);
        const auto moved_pin = nodes[id].load.access_geom.point;
        const auto supply = parents[parent];
        const auto& supply_receivers = supply == no_parent ? tree.roots : nodes[supply].children;
        const auto supply_output = supply == no_parent ? source : nodes[supply].driver->output;
        const double supply_access = access(supply_output, supply_receivers);
        for (const auto& parent_anchor : {supply_target, midpoint(upstream, supply_target), midpoint(upstream, shifted), midpoint(upstream, moved_pin)}) {
          auto support = placement.repositionRobustAt(*nodes[parent].driver, receivers, parent_anchor);
          if (!support || support->output == upstream || projected(*support, receivers) > 0.0
              || access(support->output, incoming) > before_access + kClosureTolerance) {
            continue;
          }
          const auto& child_body = nodes[id].load.access_geom.cell_footprint;
          const auto& parent_body = support->load.access_geom.cell_footprint;
          if (child_body && parent_body
              && std::max(child_body->get_min_x(), parent_body->get_min_x()) < std::min(child_body->get_max_x(), parent_body->get_max_x())
              && std::max(child_body->get_min_y(), parent_body->get_min_y()) < std::min(child_body->get_max_y(), parent_body->get_max_y())) {
            continue;
          }
          replace(parent, std::move(*support));
          if (access(supply_output, supply_receivers) <= supply_access + kClosureTolerance && repriceToSource(supply) && retain(tree.roots)) {
            ++coupled;
            return;
          }
          rollback(1U);
        }
      }
      rollback(0U);
    }
  };
  const auto entries = tree.roots;
  for (const auto id : entries) {
    recenter(id);
  }
  for (const auto id : order | std::views::reverse) {
    if (parents[id] != no_parent) {
      recenter(id);
    }
  }
  CTSLOG.info(Loc::current(), "Promoted trunk compaction: shared_entries=", shared, ", shared_driver_fits=", shared_driver_fits,
              ", shared_access_fits=", shared_access_fits, ", moved_drivers=", moved, ", paired_moves=", coupled,
              ", exterior_before_um=", exterior_before / routing.rc().dbu_per_um, ", exterior_after_um=", exterior / routing.rc().dbu_per_um);
}

auto BalanceDrivenRootStages(const ClusterSynthInput& input, const RouteEstimator& routing, const DriverPlacement& placement, std::vector<ClusterNode>& nodes,
                             ClosedTree& tree) -> void
{
  if (!input.source.liberty || !routing.hasPinAccessObstructions() || tree.metrics.skewNs() <= input.target_skew_ns) {
    return;
  }
  ClosureVisits retained;
  if (!close(input, routing, nodes, tree.roots, nullptr, nullptr, nullptr, &retained)) {
    return;
  }
  const auto max_depth = std::ranges::max(tree.metrics.depths);
  const auto no_parent = std::numeric_limits<std::size_t>::max();
  const auto drivers = std::ranges::count_if(retained.late, [&](const auto& visit) { return nodes[visit.node].driver.has_value(); });
  // Each trial re-times the entire tree. Bound the search by the
  // available child slots at the source entries. Counting every driver
  // in the forest would make a root pass quadratic in tree size.
  const auto budget = std::min(static_cast<std::size_t>(drivers), tree.roots.size() * input.max_fanout);
  std::size_t trials = 0U;
  std::size_t accepted = 0U;
  const auto excess = [&](const ClosureVisits& visits, const EdgeValues& limits) {
    double deficit = 0.0;
    for (const auto& visit : visits.late) {
      const auto& node = nodes[visit.node];
      if (!node.driver) {
        for (std::size_t edge = 0U; edge < limits.size(); ++edge) {
          deficit += std::max(0.0, limits[edge] - visit.arrival[edge] - node.load.arrival_min_ns) * node.load.sink_weight;
        }
      }
    }
    return deficit;
  };
  while (trials < budget && tree.metrics.skewNs() > input.target_skew_ns) {
    struct Subtree
    {
      double earliest = std::numeric_limits<double>::infinity();
      double latest = -std::numeric_limits<double>::infinity();
      std::size_t parent = std::numeric_limits<std::size_t>::max();
      std::size_t weight = 0U;
    };
    std::vector<Subtree> subtrees(nodes.size());
    for (const auto& visit : retained.late) {
      for (const auto child : nodes[visit.node].children) {
        subtrees[child].parent = visit.node;
      }
    }
    for (const auto& visit : retained.late | std::views::reverse) {
      auto& subtree = subtrees[visit.node];
      if (!nodes[visit.node].driver) {
        const auto& load = nodes[visit.node].load;
        subtree.earliest = std::ranges::min(visit.arrival) + load.arrival_min_ns;
        subtree.latest = std::ranges::max(visit.arrival) + load.arrival_max_ns;
        subtree.weight = load.sink_weight;
      }
      if (subtree.parent != no_parent) {
        auto& parent = subtrees[subtree.parent];
        parent.earliest = std::min(parent.earliest, subtree.earliest);
        parent.latest = std::max(parent.latest, subtree.latest);
        parent.weight += subtree.weight;
      }
    }
    LoadGroup early;
    for (const auto& visit : retained.late) {
      const auto& node = nodes[visit.node];
      const auto& subtree = subtrees[visit.node];
      if (node.driver && visit.depth + node.height < max_depth && subtree.latest < tree.metrics.arrival_max_ns
          && subtree.earliest < tree.metrics.arrival_max_ns - input.target_skew_ns) {
        early.push_back(visit.node);
      }
    }
    std::ranges::stable_sort(early, {}, [&](const auto id) { return std::tuple{subtrees[id].earliest, -static_cast<double>(subtrees[id].weight)}; });
    EdgeValues limits = tree.metrics.edge_arrival_max_ns;
    for (auto& edge : limits) {
      edge -= input.target_skew_ns;
    }
    const double old_deficit = excess(retained, limits);
    const auto try_child = [&](std::size_t child) {
      const auto parent = subtrees[child].parent;
      const auto upstream = parent == no_parent ? input.source.point : nodes[parent].driver->output;
      const auto load = nodes[child].load;
      const auto route = routing.repeaterPath(upstream, load);
      const auto distance = RoutePathDistances(route);
      if (distance.size() < 2U) {
        return false;
      }
      const auto crossing = routing.pinAccessCrossingUm(upstream, load.access_geom.point);
      const auto center = distance.back() / 2.0;
      for (const double along : {center, std::midpoint(0.0, center), std::midpoint(center, distance.back())}) {
        const auto anchor = RoutePathPoint(route, distance, along);
        auto repeater = placement.selectRepeaterAt(load, anchor, std::numeric_limits<double>::infinity());
        if (!repeater
            || routing.pinAccessCrossingUm(upstream, repeater->load.access_geom.point) + routing.pinAccessCrossingUm(repeater->output, load.access_geom.point)
                   > crossing) {
          continue;
        }
        const auto before = nodes.size();
        const double snap_um = CellSpanDbu(repeater->placement.geometry) / routing.rc().dbu_per_um;
        const auto next_height = nodes[child].height + 1U;
        nodes.push_back({repeater->load, {child}, std::move(repeater), next_height});
        auto old_id = child;
        auto new_id = before;
        auto owner = parent;
        for (; owner != no_parent; owner = subtrees[owner].parent) {
          auto replacement = nodes[owner];
          std::ranges::replace(replacement.children, old_id, new_id);
          auto revised = placement.recertifyAt(*replacement.driver, *replacement.driver->master, loadsOf(nodes, replacement.children));
          if (!revised) {
            break;
          }
          replacement.load = revised->load;
          replacement.driver = std::move(revised);
          replacement.height = parentHeight(nodes, replacement.children);
          old_id = owner;
          new_id = nodes.size();
          nodes.push_back(std::move(replacement));
        }
        if (owner == no_parent) {
          auto roots = tree.roots;
          std::ranges::replace(roots, old_id, new_id);
          ClosureVisits visits;
          auto metrics = close(input, routing, nodes, roots, nullptr, nullptr, nullptr, &visits);
          if (metrics && metrics->arrival_max_ns <= tree.metrics.arrival_max_ns + kClosureTolerance
              && metrics->routed_wirelength_um <= tree.metrics.routed_wirelength_um + snap_um && std::ranges::max(metrics->depths) <= max_depth
              && metrics->skewNs() <= tree.metrics.skewNs() + kClosureTolerance
              && (metrics->skewNs() < tree.metrics.skewNs() - kClosureTolerance || excess(visits, limits) < old_deficit - kClosureTolerance)) {
            metrics->used_final_buffer_level = tree.metrics.used_final_buffer_level;
            tree.metrics = std::move(*metrics);
            tree.roots = std::move(roots);
            retained = std::move(visits);
            return true;
          }
        }
        nodes.resize(before);
      }
      return false;
    };
    bool advanced = false;
    for (const auto id : early) {
      if (trials == budget) {
        break;
      }
      ++trials;
      if (try_child(id)) {
        ++accepted;
        advanced = true;
        break;
      }
    }
    if (!advanced) {
      break;
    }
  }
  if (accepted > 0U) {
    CTSLOG.info(Loc::current(), "Clock driven branch balance: root=", input.root_net->get_name(), ", accepted=", accepted, ", trials=", trials,
                ", budget=", budget, ", depth=", max_depth, ", skew_ns=", tree.metrics.skewNs());
  }
}

auto BetterDrivenSourceClosure(const ClosedTree& candidate, const ClosedTree& incumbent, double target_skew_ns) -> bool
{
  const auto cost = [target_skew_ns](const ClosedTree& tree) {
    const auto& metrics = tree.metrics;
    // The routed total includes the complete source star. A low-plane
    // crossing also requires a landing corridor and an exposed bypass.
    const double access_wire = metrics.routed_wirelength_um + metrics.pin_access_crossing_um;
    return std::tuple{metrics.skewNs() > target_skew_ns,
                      metrics.pin_access_crossed_nets,
                      access_wire,
                      metrics.source_wirelength_um,
                      metrics.skewNs(),
                      metrics.arrival_max_ns,
                      metrics.buffer_area_um2};
  };
  return cost(candidate) < cost(incumbent);
}

auto TrunkExtensionDbu(std::span<const ClusterNode> nodes, const LoadGroup& roots) -> double
{
  auto order = roots;
  double total = 0.0;
  for (std::size_t i = 0; i < order.size(); ++i) {
    const auto& node = nodes[order[i]];
    if (!node.driver || isLeafDriver(nodes, node)) {
      continue;
    }
    const auto output = node.driver->output;
    total += ManhattanDbu(output, LoadBounds(loadsOf(nodes, node.children)).clamp(output));
    order.insert(order.end(), node.children.begin(), node.children.end());
  }
  return total;
}

auto PrefersDepthCompression(const ClusterSynthMetrics& candidate, const ClusterSynthMetrics& incumbent, double area_allowance, double target_skew_ns) -> bool
{
  return !candidate.depths.empty() && !incumbent.depths.empty() && candidate.terminal_count == incumbent.terminal_count
         && std::ranges::max(candidate.depths) < std::ranges::max(incumbent.depths) && candidate.weighted_arrival_sum_ns < incumbent.weighted_arrival_sum_ns
         && candidate.arrival_max_ns <= incumbent.arrival_max_ns && candidate.buffer_area_um2 <= incumbent.buffer_area_um2 + area_allowance
         && candidate.skewNs() <= std::max(incumbent.skewNs(), target_skew_ns);
}

auto BetterClosure(const ClusterSynthMetrics& candidate, const ClusterSynthMetrics& incumbent) -> bool
{
  const auto key = [](const ClusterSynthMetrics& metrics) -> std::tuple<double, double, double, double> {
    const double time = closureTimeNs(metrics);
    return {time * metrics.buffer_area_um2, time, metrics.buffer_area_um2, metrics.routed_wirelength_um};
  };
  return key(candidate) < key(incumbent);
}

auto BetterClosure(const ClosedTree& candidate, const ClosedTree& incumbent) -> bool
{
  const auto preserves_shallower_mixed = [](const ClosedTree& wide, const ClosedTree& mixed) -> bool {
    if (wide.candidate_kind != "direct_wide" || mixed.candidate_kind != "mixed_dissolve") {
      return false;
    }
    const auto& w = wide.metrics;
    const auto& m = mixed.metrics;
    return std::ranges::min(m.depths) < std::ranges::min(w.depths) && (w.arrival_max_ns >= m.arrival_max_ns || w.routed_wirelength_um > m.routed_wirelength_um);
  };
  if (preserves_shallower_mixed(candidate, incumbent)) {
    return false;
  }
  return preserves_shallower_mixed(incumbent, candidate) || BetterClosure(candidate.metrics, incumbent.metrics);
}

auto BetterClosure(const ClosedTree& candidate, const ClosedTree& incumbent, double target_skew_ns, bool prioritize_depth, double stage_delay_ns) -> bool
{
  // Compare compact and direct handoffs in units of Liberty stage delay.
  // Added serial stages and a wider arrival window consume the same gain.
  // The candidate must also release at least one cell per extra stage.
  if (prioritize_depth && stage_delay_ns > 0.0 && std::isfinite(stage_delay_ns) && !candidate.metrics.depths.empty() && !incumbent.metrics.depths.empty()) {
    const auto a = std::ranges::max(candidate.metrics.depths);
    const auto b = std::ranges::max(incumbent.metrics.depths);
    if (a != b && !candidate.metrics.internal_fanouts.empty() && !incumbent.metrics.internal_fanouts.empty()) {
      const auto& deep = a > b ? candidate.metrics : incumbent.metrics;
      const auto& shallow = a > b ? incumbent.metrics : candidate.metrics;
      const auto buffers = [](const ClusterSynthMetrics& m) { return m.internal_fanouts.size() + m.leaf_fanouts.size(); };
      const auto growth = std::max(a, b) - std::min(a, b);
      const double cost = growth * stage_delay_ns + std::max(0.0, deep.skewNs() - shallow.skewNs());
      if (buffers(deep) + growth <= buffers(shallow) && deep.routed_wirelength_um < shallow.routed_wirelength_um
          && shallow.arrival_max_ns - deep.arrival_max_ns + kClosureTolerance >= cost) {
        return a > b;
      }
      if (shallow.arrival_max_ns <= deep.arrival_max_ns + kClosureTolerance) {
        return a < b;
      }
    }
  }
  if (prioritize_depth && (candidate.candidate_kind == "narrow_partition" || incumbent.candidate_kind == "narrow_partition")) {
    const auto candidate_depth = std::ranges::max(candidate.metrics.depths);
    const auto incumbent_depth = std::ranges::max(incumbent.metrics.depths);
    if (candidate_depth != incumbent_depth) {
      return candidate_depth < incumbent_depth;
    }
    if (candidate.candidate_kind == incumbent.candidate_kind) {
      const auto key = [](const ClusterSynthMetrics& metrics) {
        const auto mean = metrics.weighted_arrival_sum_ns / static_cast<double>(std::max(std::size_t{1}, metrics.terminal_count));
        return std::tuple{mean, metrics.buffer_area_um2, metrics.arrival_max_ns, metrics.skewNs(), metrics.routed_wirelength_um};
      };
      return key(candidate.metrics) < key(incumbent.metrics);
    }
  }
  if (prioritize_depth && target_skew_ns > 0.0) {
    const auto meets_target = [&](const ClusterSynthMetrics& metrics) { return metrics.skewNs() <= target_skew_ns + kClosureTolerance; };
    if (meets_target(candidate.metrics) && meets_target(incumbent.metrics)
        && std::ranges::max(candidate.metrics.depths) == std::ranges::max(incumbent.metrics.depths)
        && ((candidate.candidate_kind == "direct_wide") != (incumbent.candidate_kind == "direct_wide"))) {
      // An optional wider partition at the same legal depth must earn its
      // extra hubs under the existing area-delay admission rule.
      return BetterClosure(candidate, incumbent);
    }
    const auto faster_and_shallower = [](const ClusterSynthMetrics& first, const ClusterSynthMetrics& second) {
      return std::ranges::max(first.depths) < std::ranges::max(second.depths) && first.arrival_max_ns <= second.arrival_max_ns + kClosureTolerance;
    };
    if (faster_and_shallower(candidate.metrics, incumbent.metrics)) {
      return true;
    }
    if (faster_and_shallower(incumbent.metrics, candidate.metrics)) {
      return false;
    }
    const bool mixed = candidate.candidate_kind.starts_with("mixed_") || incumbent.candidate_kind.starts_with("mixed_");
    const auto cost = [&](const ClusterSynthMetrics& metrics) {
      const bool over_target = !meets_target(metrics);
      const auto depth = std::ranges::max(metrics.depths);
      const auto mean = metrics.weighted_arrival_sum_ns / static_cast<double>(std::max(std::size_t{1}, metrics.terminal_count));
      return std::tuple{over_target,
                        over_target && mixed ? metrics.skewNs() : 0.0,
                        over_target ? 0U : depth,
                        metrics.arrival_max_ns,
                        depth,
                        mean,
                        metrics.buffer_area_um2,
                        metrics.skewNs(),
                        metrics.switching_energy_pj,
                        metrics.routed_wirelength_um};
    };
    return cost(candidate.metrics) < cost(incumbent.metrics);
  }
  const auto improves_height = [&](const ClusterSynthMetrics& shallower, const ClusterSynthMetrics& deeper) -> bool {
    const double shallow_skew = shallower.skewNs();
    const double deep_skew = deeper.skewNs();
    const bool both_over_target = target_skew_ns > 0.0 && shallow_skew > target_skew_ns && deep_skew > target_skew_ns;
    return std::ranges::max(shallower.depths) < std::ranges::max(deeper.depths) && shallower.arrival_max_ns <= deeper.arrival_max_ns
           && (both_over_target || shallow_skew <= std::max(target_skew_ns, deep_skew));
  };
  const auto reduces_repeaters = [&](const ClusterSynthMetrics& trial, const ClusterSynthMetrics& current) {
    return std::ranges::max(trial.depths) == std::ranges::max(current.depths)
           && std::ranges::count(trial.internal_fanouts, 1U) < std::ranges::count(current.internal_fanouts, 1U)
           && trial.buffer_area_um2 <= current.buffer_area_um2 && trial.routed_wirelength_um <= current.routed_wirelength_um
           && trial.skewNs() <= std::max(current.skewNs(), target_skew_ns);
  };
  return improves_height(candidate.metrics, incumbent.metrics) || reduces_repeaters(candidate.metrics, incumbent.metrics)
         || (!improves_height(incumbent.metrics, candidate.metrics) && !reduces_repeaters(incumbent.metrics, candidate.metrics)
             && BetterClosure(candidate, incumbent));
}

auto CanCloseFrontier(std::size_t count, std::size_t fanout) -> bool
{
  return count <= fanout || (fanout >= 2U && count <= fanout * (fanout - 1U) + 1U);
}

namespace {

struct RepeaterCandidate
{
  DriverChoice driver;
  bool clean = false;
  bool in_region = false;
  bool net_positive = false;
  double net_progress_um = -std::numeric_limits<double>::infinity();
  double detour_um = std::numeric_limits<double>::infinity();
  double excess_snap_um = std::numeric_limits<double>::infinity();
  double progress_um = -std::numeric_limits<double>::infinity();
  double delay_ns = std::numeric_limits<double>::infinity();
};

auto betterRepeater(const RepeaterCandidate& a, const RepeaterCandidate& b) -> bool
{
  return std::tuple{a.clean, a.in_region && a.net_positive, a.net_progress_um - a.excess_snap_um, a.progress_um, -a.delay_ns}
         > std::tuple{b.clean, b.in_region && b.net_positive, b.net_progress_um - b.excess_snap_um, b.progress_um, -b.delay_ns};
}

auto evaluateRepeaterPoint(const RouteEstimator& routing, const DriverPlacement& placement, const ClockLoad& load, const Point<int>& toward,
                           const Point<int>& target, const std::optional<Rect<int>>& placement_region, double baseline_um, double min_progress_um,
                           RootClosureCache* cache, SingleLoadFallback fallback = SingleLoadFallback::kDisallow, bool probe = false)
    -> std::optional<RepeaterCandidate>
{
  const auto dbu = routing.rc().dbu_per_um;
  const auto cap = std::numeric_limits<double>::infinity();
  auto driver = !cache  ? placement.selectRepeaterAt(load, target, cap, fallback)
                : probe ? cache->priceRepeater(placement, load, target, cap, fallback)
                        : cache->repeater(placement, load, target, cap, fallback);
  if (!driver || ManhattanDbu(driver->output, load.access_geom.point) < min_progress_um * dbu) {
    return std::nullopt;
  }
  const auto upstream = routing.measure(toward, std::span(&driver->load, 1U));
  if (!upstream || baseline_um - upstream->wirelength_um < min_progress_um) {
    return std::nullopt;
  }
  const bool in_region = targetInPlacementRegion(placement_region, target);
  const double progress_um = baseline_um - upstream->wirelength_um;
  const double detour_um = std::max(0.0, upstream->wirelength_um + driver->route.wirelength_um - baseline_um);
  const double snap_um = ManhattanDbu(target, driver->output) / dbu;
  const double local_snap_um = localSnapBudgetUm(driver->placement.geometry, dbu, min_progress_um);
  const bool clean = in_region && detour_um <= local_snap_um && snap_um <= local_snap_um;
  const double excess_snap_um = std::max(0.0, snap_um - local_snap_um);
  const double net_progress_um = progress_um - detour_um;
  const bool net_positive = net_progress_um > 0.0;
  const double delay_ns = driver->load.arrival_max_ns;
  return RepeaterCandidate{std::move(*driver), clean, in_region, net_positive, net_progress_um, detour_um, excess_snap_um, progress_um, delay_ns};
}

auto advanceIsolatedLoad(const ClusterSynthInput& input, const RouteEstimator& routing, const DriverPlacement& placement, const StageTimingModel& timing,
                         const ClockLoad& load, const Point<int>& toward, bool allow_lateral_escape, std::span<const Point<int>> forbidden,
                         RootClosureCache* cache) -> std::optional<DriverChoice>
{
  const auto path = routing.path(toward, load);
  if (path.empty()) {
    return std::nullopt;
  }
  const auto distances = pathDistances(path);
  const auto dbu = routing.rc().dbu_per_um;
  const double length = distances.back() / dbu;
  const auto direct = routing.measure(toward, std::span(&load, 1U));
  const double baseline_um = direct ? direct->wirelength_um : length;
  const double hop = cache ? cache->reach(length, &load) : repeaterReach(timing, routing, input.max_slew_ns, length, false, &load);
  const double min_progress_um = input.minimum_route_pitch_dbu / dbu;
  const auto placement_region = cache ? cache->placementRegion() : placementRegionBounds(input.placementEnvironment());
  std::optional<std::vector<Point<int>>> diag_path;
  std::vector<double> diag_distances;
  std::optional<std::vector<Point<int>>> alt_path;
  std::vector<double> alt_distances;
  std::optional<RepeaterCandidate> best;
  const auto consider = [&](std::optional<RepeaterCandidate>&& candidate) -> void {
    if (candidate && (!best || betterRepeater(*candidate, *best))) {
      best = std::move(candidate);
    }
  };
  // Bracket a rejected station by reducing travel. Refine the first
  // successful leg down to the physical snapping resolution, retaining
  // the actual certified driver even on a non-monotone placement grid.
  std::int64_t failed = 0;
  const auto refine = [&](const auto& leg, const auto& lengths, std::int64_t low, RepeaterCandidate& accepted) {
    if (!failed || !cache || !cache->corridor_snap_dbu)
      return;
    auto high = failed;
    const double resolution = std::max(input.minimum_route_pitch_dbu, *cache->corridor_snap_dbu);
    while (high - low > 1 && (high - low) * input.minimum_route_pitch_dbu > resolution) {
      const auto mid = std::midpoint(low, high);
      const auto point = pathPoint(leg, lengths, lengths.back() - mid * input.minimum_route_pitch_dbu);
      // Interior probes are single-use. Do not fill the recipe cache.
      auto trial = evaluateRepeaterPoint(routing, placement, load, toward, point, placement_region, baseline_um, min_progress_um, cache,
                                         SingleLoadFallback::kDisallow, true);
      if (trial && trial->in_region && trial->net_positive) {
        low = mid;
        if (betterRepeater(*trial, accepted))
          accepted = std::move(*trial);
      } else {
        high = mid;
      }
    }
  };
  // Preserve default in-core legs with positive progress; only check equal-L1 fallback paths
  // when a target falls outside placement coverage or fails net-positive progress.
  for (auto tracks = static_cast<std::int64_t>(std::floor(hop / min_progress_um)); tracks > 0; tracks /= 2) {
    const double step_dbu = static_cast<double>(tracks) * input.minimum_route_pitch_dbu;
    const auto default_pt = pathPoint(path, distances, distances.back() - step_dbu);
    auto default_cand = evaluateRepeaterPoint(routing, placement, load, toward, default_pt, placement_region, baseline_um, min_progress_um, cache);
    if (default_cand && default_cand->in_region && default_cand->net_positive) {
      refine(path, distances, tracks, *default_cand);
      if (!best)
        return std::move(default_cand->driver);
    }
    consider(std::move(default_cand));

    if (!diag_path) {
      diag_path = routing.repeaterPath(toward, load);
      if (!diag_path->empty()) {
        diag_distances = pathDistances(*diag_path);
      }
    }
    std::optional<Point<int>> diag_pt;
    if (!diag_path->empty()) {
      diag_pt = pathPoint(*diag_path, diag_distances, diag_distances.back() - step_dbu);
      if (*diag_pt != default_pt) {
        auto diagonal = evaluateRepeaterPoint(routing, placement, load, toward, *diag_pt, placement_region, baseline_um, min_progress_um, cache);
        if (diagonal && diagonal->clean && diagonal->net_positive)
          refine(*diag_path, diag_distances, tracks, *diagonal);
        consider(std::move(diagonal));
        if (best && best->clean) {
          return std::move(best->driver);
        }
      }
    }

    if (!alt_path) {
      alt_path = routing.alternatePath(toward, load);
      if (!alt_path->empty()) {
        alt_distances = pathDistances(*alt_path);
      }
    }
    if (!alt_path->empty()) {
      const auto alt_pt = pathPoint(*alt_path, alt_distances, alt_distances.back() - step_dbu);
      if (alt_pt != default_pt && (!diag_pt || alt_pt != *diag_pt)) {
        auto alternate = evaluateRepeaterPoint(routing, placement, load, toward, alt_pt, placement_region, baseline_um, min_progress_um, cache);
        if (alternate && alternate->clean && alternate->net_positive)
          refine(*alt_path, alt_distances, tracks, *alternate);
        consider(std::move(alternate));
        if (best && best->clean) {
          return std::move(best->driver);
        }
      }
    }

    if (best && best->net_positive) {
      return std::move(best->driver);
    }
    failed = tracks;
  }
  if (best) {
    return std::move(best->driver);
  }
  if (load.kind != LoadKind::kBuiltBuffer) {
    return std::nullopt;
  }

  double max_span_um = 0.0;
  for (const auto& master : timing.masters()) {
    if (master.driver.liberty.timing_arc.positive_unate) {
      max_span_um = std::max(max_span_um, master.safe_wirelength_um);
    }
  }
  max_span_um = std::min(length, max_span_um);
  const double start_um = std::min(length, hop);
  const auto better_bridge = [](const RepeaterCandidate& a, const RepeaterCandidate& b) -> bool {
    return std::tuple{a.in_region && a.net_positive, a.net_positive, -a.detour_um, -a.driver.route.wirelength_um, a.progress_um, -a.delay_ns}
           > std::tuple{b.in_region && b.net_positive, b.net_positive, -b.detour_um, -b.driver.route.wirelength_um, b.progress_um, -b.delay_ns};
  };
  std::optional<RepeaterCandidate> bridge;
  const auto consider_bridge = [&](std::optional<RepeaterCandidate>&& candidate) -> void {
    if (candidate && (!bridge || better_bridge(*candidate, *bridge))) {
      bridge = std::move(candidate);
    }
  };
  std::optional<double> previous_step_dbu;
  const double max_step_dbu = distances.back();
  // Bound the number of probes by the bisection depth of the routing
  // grid between the legal reach and the furthest bridge.
  const auto pitches = static_cast<std::size_t>(std::ceil(std::max(0.0, max_span_um - start_um) / min_progress_um));
  const auto probes = std::max<int>(1, std::bit_width(pitches));
  for (int probe = 0; probe <= probes; ++probe) {
    const double step_um = max_span_um > start_um ? std::lerp(start_um, max_span_um, static_cast<double>(probe) / probes) : start_um;
    const double raw_step_dbu = std::floor(step_um / min_progress_um) * input.minimum_route_pitch_dbu;
    const double step_dbu
        = max_step_dbu <= input.minimum_route_pitch_dbu ? max_step_dbu : std::clamp(raw_step_dbu, input.minimum_route_pitch_dbu, max_step_dbu);
    if (!previous_step_dbu || step_dbu != *previous_step_dbu) {
      previous_step_dbu = step_dbu;
      const auto default_pt = pathPoint(path, distances, std::max(0.0, distances.back() - step_dbu));
      consider_bridge(evaluateRepeaterPoint(routing, placement, load, toward, default_pt, placement_region, baseline_um, min_progress_um, cache,
                                            SingleLoadFallback::kAllowTrunkWireSlew));

      if (!diag_path) {
        diag_path = routing.repeaterPath(toward, load);
        if (!diag_path->empty()) {
          diag_distances = pathDistances(*diag_path);
        }
      }
      std::optional<Point<int>> diag_pt;
      if (!diag_path->empty()) {
        diag_pt = pathPoint(*diag_path, diag_distances, std::max(0.0, diag_distances.back() - step_dbu));
        if (*diag_pt != default_pt) {
          consider_bridge(evaluateRepeaterPoint(routing, placement, load, toward, *diag_pt, placement_region, baseline_um, min_progress_um, cache,
                                                SingleLoadFallback::kAllowTrunkWireSlew));
        }
      }

      if (!alt_path) {
        alt_path = routing.alternatePath(toward, load);
        if (!alt_path->empty()) {
          alt_distances = pathDistances(*alt_path);
        }
      }
      if (!alt_path->empty()) {
        const auto alt_pt = pathPoint(*alt_path, alt_distances, std::max(0.0, alt_distances.back() - step_dbu));
        if (alt_pt != default_pt && (!diag_pt || alt_pt != *diag_pt)) {
          consider_bridge(evaluateRepeaterPoint(routing, placement, load, toward, alt_pt, placement_region, baseline_um, min_progress_um, cache,
                                                SingleLoadFallback::kAllowTrunkWireSlew));
        }
      }

      if (bridge && bridge->in_region && bridge->net_positive) {
        return std::move(bridge->driver);
      }
    }
    if (max_span_um <= start_um) {
      break;
    }
  }
  if (bridge) {
    return std::move(bridge->driver);
  }
  if (!allow_lateral_escape) {
    return std::nullopt;
  }
  // Last-resort placement-obstruction escape: when metal can fly over a wide
  // macro whose placement span exceeds full-track cap, step laterally toward a
  // blocking macro corner to reach an open stdcell corridor.
  const auto& origin = load.access_geom.point;
  std::optional<DriverChoice> best_escape;
  std::tuple<bool, double, double> best_escape_key{};
  const auto fallback_obstacles = input.macro_escape_obstacles ? std::vector<Rect<int>>{} : macroEscapeObstacles(input.placementEnvironment(), timing);
  const auto& obstacles = input.macro_escape_obstacles ? *input.macro_escape_obstacles : fallback_obstacles;
  for (const auto& corner : macroEscapeCorners(input, routing, obstacles, origin, toward, placement_region, path)) {
    const double dist_um = ManhattanDbu(origin, corner) / dbu;
    if (dist_um < min_progress_um || dist_um > hop) {
      continue;
    }
    auto escaped = placement.selectRepeaterAt(load, corner, std::numeric_limits<double>::infinity(), SingleLoadFallback::kAllowTrunkWireSlew);
    if (!escaped || ManhattanDbu(escaped->output, origin) < min_progress_um * dbu
        || std::ranges::find(forbidden, escaped->load.access_geom.point) != forbidden.end()) {
      continue;
    }
    const auto escaped_upstream = routing.measure(toward, std::span(&escaped->load, 1U));
    const double rem_um = escaped_upstream ? escaped_upstream->wirelength_um : routing.distance(escaped->load.access_geom.point, toward) / dbu;
    const bool has_followup = rem_um <= hop || AdvanceIsolatedLoad(input, routing, placement, timing, escaped->load, toward, false).has_value();
    const auto key = std::tuple{has_followup, -rem_um, -escaped->route.wirelength_um};
    if (!best_escape || key > best_escape_key) {
      best_escape_key = key;
      best_escape = std::move(escaped);
    }
  }
  return best_escape;
}

}  // namespace

auto AdvanceIsolatedLoad(const ClusterSynthInput& input, const RouteEstimator& routing, const DriverPlacement& placement, const StageTimingModel& timing,
                         const ClockLoad& load, const Point<int>& toward, bool allow_lateral_escape, std::span<const Point<int>> forbidden,
                         RootClosureCache* cache) -> std::optional<DriverChoice>
{
  const auto evaluate = [&] { return advanceIsolatedLoad(input, routing, placement, timing, load, toward, allow_lateral_escape, forbidden, cache); };
  return cache != nullptr && forbidden.empty() ? cache->advance(load, toward, allow_lateral_escape, evaluate) : evaluate();
}

namespace {

auto withinBalancingLimits(const DriverChoice& repeater, const ClockLoad& child, double slew_limit_ns) -> bool
{
  const auto& master = *repeater.master;
  const auto& cell = master.driver.liberty;
  const auto& route = repeater.route;
  const double load_pf = master.reservesAccess() ? master.operatingLoadPf(route, route.fullTrackLoadPf(), 0U) : route.fullTrackLoadPf();
  if (route.wirelength_um > master.safe_wirelength_um || load_pf > std::min(master.safe_cap_pf, master.hard_cap_pf)) {
    return false;
  }
  const double budget = master.reservesAccess() ? master.operatingLimitNs(false) : master.safe_slew_ns;
  const double output_limit = std::min({budget, slew_limit_ns, UsableElectricalLimit(cell.output_slew_limit_ns).value_or(slew_limit_ns)});
  const double child_limit = std::min(slew_limit_ns, child.slew_limit_ns);
  const EdgeValues input{master.safe_slew_ns, master.safe_slew_ns};
  for (const auto corner : {FastStaAnalysisKind::kLate, FastStaAnalysisKind::kEarly}) {
    const auto driver = StageTimingModel::evaluateDriver(cell, input, std::max(route.timing_load_pf, load_pf), corner);
    if (!driver || !driver->acceptsSlew(master.driver.output_limits.slew_ns, output_limit)) {
      return false;
    }
    const auto receiver = StageTimingModel::evaluateChild(*driver, route.elmore_ns.front(), child.receiver_cell);
    if (std::ranges::max(receiver.worst_slew_ns) > child_limit) {
      return false;
    }
  }
  return true;
}

auto foldedBalancingAnchors(const Point<int>& hub, const Point<int>& child, std::size_t stages, double reach_dbu, int x, int y) -> std::vector<Point<int>>
{
  const double step = reach_dbu - ManhattanDbu(hub, child) / static_cast<double>(stages + 1U);
  const auto coordinate = [](double value) {
    return static_cast<int>(
        std::clamp(std::round(value), static_cast<double>(std::numeric_limits<int>::min()), static_cast<double>(std::numeric_limits<int>::max())));
  };
  std::vector<Point<int>> anchors;
  anchors.reserve(stages);
  // Use separate outgoing and returning lanes when the interval between
  // adjacent anchors on the direct segment is too short for their cells.
  for (std::size_t i = 0; i < stages; ++i) {
    const auto back = stages - 1U - i;
    const double fraction = static_cast<double>(i + 1U) / static_cast<double>(stages + 1U);
    const double along = (static_cast<double>(std::min(i, back)) + (i == back ? -0.25 : 0.25)) * step;
    // Allocate half a step to the distance between the two lanes and
    // the other half to their longitudinal offset at the turnaround.
    const double across = (i < back ? 0.25 : i > back ? -0.25 : 0.0) * step;
    anchors.emplace_back(coordinate(std::lerp(hub.get_x(), child.get_x(), fraction) + x * along - y * across),
                         coordinate(std::lerp(hub.get_y(), child.get_y(), fraction) + y * along + x * across));
  }
  return anchors;
}

namespace bg = boost::geometry;
namespace bgi = boost::geometry::index;
using TrunkPoint = bg::model::point<int, 2U, bg::cs::cartesian>;
using TrunkBox = bg::model::box<TrunkPoint>;
using TrunkSite = std::pair<TrunkBox, std::size_t>;
using TrunkSites = bgi::rtree<TrunkSite, bgi::quadratic<16U>>;

auto trunkBox(const Rect<int>& box) -> TrunkBox
{
  return {{box.get_min_x(), box.get_min_y()}, {box.get_max_x(), box.get_max_y()}};
}

auto cellOverlap(const Rect<int>& a, const Rect<int>& b) -> bool
{
  return std::max(a.get_min_x(), b.get_min_x()) < std::min(a.get_max_x(), b.get_max_x())
         && std::max(a.get_min_y(), b.get_min_y()) < std::min(a.get_max_y(), b.get_max_y());
}

}  // namespace

auto AlignBoundaryBranches(const ClusterSynthInput& input, const RouteEstimator& routing, const DriverPlacement& placement, const StageTimingModel& timing,
                           std::vector<ClusterNode>& nodes, ClosedTree& tree, LoadGroup& delay_nodes) -> std::size_t
{
  const double resolution = std::max(input.target_skew_ns, timing.stageDelay());
  const bool nested = input.source.preserved_cell && input.source.feeds_parent_region;
  const auto deepest = std::ranges::max_element(input.loads, {}, &ClockLoad::arrival_max_ns);
  if (input.loads.size() < 2U || tree.metrics.skewNs() <= resolution || (!nested && deepest->kind != LoadKind::kExistingClockBranch)) {
    return 0U;
  }
  // At the source, a dominant retained domain has its own delay-reduction
  // headroom. Distributed boundaries still need the common timing window.
  const bool lower_edge_target = !input.source.preserved_cell && deepest->sink_weight > tree.metrics.terminal_count / 2U;
  const auto fanout = static_cast<std::size_t>(input.max_fanout);
  const bool wide = input.loads.size() > fanout * fanout;
  const bool local_feeder = input.source.preserved_cell && !wide;
  const auto priority = [&](std::size_t edge) {
    const auto& metrics = tree.metrics;
    return std::pair{metrics.edge_arrival_max_ns[edge] - metrics.edge_arrival_min_ns[edge], metrics.edge_arrival_max_ns[edge]};
  };
  auto limiting_edge = priority(1U) > priority(0U) ? 1U : 0U;
  const bool scoped = lower_edge_target || local_feeder;
  const auto separation = [&](const EdgeArrivalWindow& deep, const EdgeArrivalWindow& shallow) {
    const double rise = deep.min_ns[0] - shallow.max_ns[0];
    const double fall = deep.min_ns[1] - shallow.max_ns[1];
    return scoped ? (limiting_edge == 0U ? rise : fall) : std::min(rise, fall);
  };
  const bool separated = std::ranges::any_of(input.loads, [&](const auto& load) { return separation(deepest->lateWindow(), load.lateWindow()) >= resolution; });
  const bool internal_alignment = local_feeder && nested && tree.metrics.skewNs() > 2.0 * resolution
                                  && (input.source.enclosing_generated_depth > tree.metrics.max_path_depth || deepest->kind != LoadKind::kExistingClockBranch);
  if ((!separated && !internal_alignment) || !input.timed_early_loads) {
    return 0U;
  }

  const auto original_size = nodes.size();
  auto first = original_size;
  const auto arrival_window = [&](const Visit& visit) {
    auto arrival = visit.arrival;
    if (visit.inverted) {
      std::ranges::reverse(arrival);
    }
    return EdgeArrivalWindow{arrival, arrival}.followedBy(nodes[visit.node].load.lateWindow(), visit.inverted);
  };
  ClosureVisits baseline;
  if (!close(input, routing, nodes, tree.roots, nullptr, nullptr, nullptr, &baseline)) {
    return 0U;
  }
  LoadGroup baseline_index;
  const auto index_waveforms = [&] {
    baseline_index.resize(nodes.size());
    for (std::size_t index = 0; index < baseline.late.size(); ++index) {
      baseline_index[baseline.late[index].node] = index;
    }
  };
  index_waveforms();
  auto late_id = static_cast<std::size_t>(deepest - input.loads.begin());
  const auto limiting_terminal = [&] {
    auto terminals = std::views::iota(std::size_t{0}, input.loads.size());
    return *std::ranges::max_element(terminals, {}, [&](auto id) { return arrival_window(baseline.late[baseline_index[id]]).max_ns[limiting_edge]; });
  };
  if (internal_alignment) {
    late_id = limiting_terminal();
  }
  auto deep = arrival_window(baseline.late[baseline_index[late_id]]);
  // Later gate sizing may lower the reference arrival. Keep the whole
  // inserted arm below the earliest edge, including after full replay.
  const double boundary_min = std::ranges::min(deep.min_ns);
  std::vector<bool> aligned(input.loads.size());
  std::size_t connected = 0U;
  const auto original_depth = tree.metrics.max_path_depth;
  const auto generated_depth = tree.metrics.max_generated_depth;
  const auto local_depth_limit = input.source.preserved_cell ? original_depth : generated_depth;
  // A published arm in the enclosing region already uses this generated
  // depth. Leave room for the region entrance and bound the local growth.
  const auto enclosing = input.source.enclosing_generated_depth;
  const auto expanded_depth_limit = nested && enclosing > original_depth + 1U ? enclosing - 1U : local_depth_limit;
  std::vector<TrunkSite> footprints;
  for (const auto& visit : baseline.late) {
    if (const auto& footprint = nodes[visit.node].load.access_geom.cell_footprint) {
      footprints.emplace_back(trunkBox(*footprint), visit.node);
    }
  }
  TrunkSites occupied(footprints.begin(), footprints.end());

  std::vector<const MasterTiming*> masters;
  for (const auto& master : timing.masters()) {
    if (master.driver.liberty.timing_arc.positive_unate) {
      masters.push_back(&master);
    }
  }
  std::ranges::stable_sort(masters, {}, [](const auto* master) { return master->driver.liberty.area_um2; });
  const auto& core = input.placementEnvironment().core;
  const double dbu = routing.rc().dbu_per_um;
  const auto workpoints = BalancingWorkpoints(timing, routing.rc(), routing.minFullTrackCapPerUm(), input.max_slew_ns, true);
  std::size_t stages = 0U;
  std::size_t legal_trials = 0U;
  std::size_t early_arms = 0U, limiting_arms = 0U, depth_feasible = 0U, delay_feasible = 0U, ceiling_rejected = 0U;
  double best_early_ns = 0.0;
  double minimum_gain = resolution;
  const auto needs_internal_delay = [&](const EdgeArrivalWindow& window) {
    const auto& metrics = tree.metrics;
    const double earliest = metrics.edge_arrival_min_ns[limiting_edge];
    const double latest = metrics.edge_arrival_max_ns[limiting_edge];
    const double desired = latest - std::max(resolution, deep.spread());
    return window.min_ns[limiting_edge] <= std::min(desired - minimum_gain, earliest + resolution) && window.max_ns[limiting_edge] + minimum_gain <= latest;
  };
  const auto skew_before = tree.metrics.skewNs();
  auto original_tree = tree;
  std::vector<std::pair<std::size_t, ClusterNode>> edited_entries;
  const auto acceptable_closure = [&](const ClusterSynthMetrics& metrics) {
    return metrics.skewNs() <= tree.metrics.skewNs() + kClosureTolerance
           && metrics.edge_arrival_max_ns[0] <= tree.metrics.edge_arrival_max_ns[0] + kClosureTolerance
           && metrics.edge_arrival_max_ns[1] <= tree.metrics.edge_arrival_max_ns[1] + kClosureTolerance
           && (input.source.preserved_cell ? metrics.max_path_depth : metrics.max_generated_depth) <= expanded_depth_limit;
  };
  // Rebuild the arrival frontier after lifting a band. Each round must
  // narrow the envelope or advance a tied early arm, and the enclosing
  // depth bounds how many rounds can spend room on one arm.
  const auto rounds = internal_alignment ? expanded_depth_limit + 1U : 1U;
  for (std::size_t round = 0; round < rounds && tree.metrics.skewNs() > resolution; ++round) {
    if (internal_alignment && round != 0U) {
      limiting_edge = priority(1U) > priority(0U) ? 1U : 0U;
      late_id = limiting_terminal();
      deep = arrival_window(baseline.late[baseline_index[late_id]]);
    }
    first = nodes.size();
    const auto stages_before = stages;
    auto timed = input.timed_early_loads(input.loads, late_id);
    connected = std::ranges::count(timed, true);
    if (connected == 0U) {
      break;
    }
    timed.resize(first, true);
    LoadGroup order;
    order.reserve(baseline.late.size());
    std::vector<std::size_t> parent(first, first);
    std::vector<std::size_t> generated_height(first);
    std::vector<EdgeArrivalWindow> subtree_windows(first);
    for (const auto& visit : baseline.late | std::views::reverse) {
      const auto id = visit.node;
      const auto& node = nodes[id];
      order.push_back(id);
      if (!node.driver) {
        subtree_windows[id] = arrival_window(visit);
        generated_height[id] = node.load.downstream_generated_depth.value_or(node.load.downstream_depth);
      }
      for (const auto child : node.children) {
        parent[child] = id;
        timed[id] = timed[id] && timed[child];
        generated_height[id] = std::max(generated_height[id], generated_height[child] + 1U);
        subtree_windows[id].include(subtree_windows[child]);
      }
    }
    std::ranges::reverse(order);
    const auto early = [&](std::size_t id) {
      return id < first && timed[id] && (internal_alignment ? needs_internal_delay(subtree_windows[id]) : separation(deep, subtree_windows[id]) >= resolution);
    };
    std::vector<bool> affected(first), visited_arms(first), reference_path(first), matched_arms(first);
    for (auto id = late_id; id != first; id = parent[id]) {
      reference_path[id] = true;
    }
    if (internal_alignment) {
      std::ranges::stable_sort(order, {}, [&](auto id) { return subtree_windows[id].min_ns[limiting_edge]; });
    }
    for (const auto hub : order) {
      const auto up = parent[hub];
      if (matched_arms[hub] || !early(hub) || (early(up) && (!internal_alignment || !visited_arms[up]))) {
        continue;
      }
      visited_arms[hub] = true;
      ++early_arms;
      auto early_window = subtree_windows[hub];
      if (wide) {
        const double worst = tree.metrics.skewNs();
        const double individual_spread
            = std::max(tree.metrics.edge_arrival_max_ns[0] - early_window.min_ns[0], tree.metrics.edge_arrival_max_ns[1] - early_window.min_ns[1]);
        if (individual_spread + 0.5 * timing.stageDelay() < worst) {
          continue;
        }
      }
      ++limiting_arms;
      LoadGroup arms{hub};
      for (const auto sibling : up == first ? tree.roots : nodes[up].children) {
        if (sibling == hub || !early(sibling) || matched_arms[sibling] || nodes[sibling].load.polarity != nodes[hub].load.polarity) {
          continue;
        }
        auto combined = early_window;
        combined.include(subtree_windows[sibling]);
        if (combined.spread() <= std::max(resolution, deep.spread())) {
          arms.push_back(sibling);
          early_window = combined;
        }
      }
      // Keep a sole early hub's input pose and pin capacitance. Its shared
      // prefix and the late arm keep the original electrical load.
      const bool keep_entry = arms.size() == 1U && nodes[hub].driver.has_value();
      const auto entry = keep_entry ? hub : up;
      const bool needs_tail = keep_entry || arms.size() > 1U;
      const auto original_children = keep_entry ? nodes[hub].children : arms;
      const auto upstream_depth = entry == first ? 0U : baseline.late[baseline_index[entry]].depth + 1U;
      const auto downstream_depth = std::ranges::max(
          original_children | std::views::transform([&](auto id) { return input.source.preserved_cell ? nodes[id].height : generated_height[id]; }));
      const auto used_depth = upstream_depth + downstream_depth + static_cast<unsigned>(needs_tail);
      if (used_depth > expanded_depth_limit || (used_depth == expanded_depth_limit && !needs_tail)) {
        continue;
      }
      ++depth_feasible;
      const auto connect_arm = [&](LoadGroup& children, std::size_t head) {
        std::ranges::replace(children, hub, head);
        std::erase_if(children, [&](auto id) { return id != hub && std::ranges::find(arms, id) != arms.end(); });
      };

      const auto source = entry != first ? nodes[entry].driver->output : input.source.point;
      double deficit = std::numeric_limits<double>::infinity();
      for (std::size_t edge = 0U; edge < deep.min_ns.size(); ++edge) {
        if (!scoped || edge == limiting_edge) {
          double target = std::min(boundary_min, std::ranges::min(deep.min_ns));
          if (internal_alignment) {
            const double residual = deep.max_ns[edge] - early_window.min_ns[edge] - std::max(resolution, deep.spread());
            target = std::min(target, early_window.max_ns[edge] + std::max(0.0, residual));
          }
          deficit = std::min(deficit, target - early_window.max_ns[edge]);
        }
      }
      if (deficit < minimum_gain) {
        continue;
      }
      ++delay_feasible;
      auto members = arms;
      for (std::size_t i = 0; i < members.size(); ++i) {
        const auto id = members[i];
        members.insert(members.end(), nodes[id].children.begin(), nodes[id].children.end());
        if (id < first) {
          affected[id] = true;
        }
      }
      const auto before = nodes.size();
      const auto colocated = [&](const DriverChoice& driver, std::span<const Rect<int>> trial) {
        const auto& box = *driver.load.access_geom.cell_footprint;
        const auto query = bgi::intersects(trunkBox(box));
        for (auto hit = occupied.qbegin(query); hit != occupied.qend(); ++hit) {
          if (cellOverlap(box, *nodes[hit->second].load.access_geom.cell_footprint)) {
            return true;
          }
        }
        return std::ranges::any_of(trial, [&](const auto& other) { return cellOverlap(box, other); });
      };
      struct Match
      {
        std::vector<ClusterNode> chain;
        std::optional<ClusterNode> entry;
        LoadGroup roots;
        bool inside;
        double error;
        double skew;
        double shortfall;
        double edge_mismatch;
      };
      std::optional<Match> best;
      const bool long_feeder = lower_edge_target && deficit > deep.spread() + resolution;
      const auto matched_target = [&] {
        return best && best->inside
               && (!lower_edge_target || (!long_feeder && best->error <= resolution / 2.0 && best->chain.size() * timing.stageDelay() <= deficit));
      };
      const auto better = [&](const Match& incumbent, double skew, bool inside, double error, std::size_t count, double edge_mismatch) {
        if (!lower_edge_target) {
          return std::tuple{skew, !inside, error} < std::tuple{incumbent.skew, !incumbent.inside, incumbent.error};
        }
        const auto skew_floor = deep.spread();
        const auto rank = [&](double spread, bool covers, double fit, std::size_t stages, double mismatch) {
          // A stage of quantization at either end of the modeled timing
          // window can mask a genuine fit. Prefer fewer stages among feeders
          // that land within that window, leaving room for delay reduction.
          const double unresolved = std::max(0.0, spread - skew_floor - 2.0 * resolution);
          return std::tuple{std::ceil(unresolved / resolution), !covers, stages, std::floor(fit / resolution), mismatch, spread};
        };
        return rank(skew, inside, error, count, edge_mismatch)
               < rank(incumbent.skew, incumbent.inside, incumbent.error, incumbent.chain.size(), incumbent.edge_mismatch);
      };
      const auto search = [&](std::size_t depth_room) {
        for (const auto* master : masters) {
          const auto& cell = master->driver.liberty;
          const auto shape = master->driver.geometry;
          const double pitch = std::max({1.0, input.minimum_route_pitch_dbu, static_cast<double>(std::max(shape.width_dbu, shape.height_dbu))});
          const auto estimate = StageTimingModel::evaluateDriver(cell, timing.referenceSlew(), cell.input_cap_pf, FastStaAnalysisKind::kLate);
          if (!estimate || !(std::ranges::max(estimate->delay_ns) > 0.0)) {
            continue;
          }
          const double unloaded = std::ranges::max(estimate->delay_ns);
          const auto workpoint = std::ranges::find(workpoints, master, &BalancingWorkpoint::master);
          const bool needs_loaded_hops
              = deficit > unloaded * depth_room || (!input.source.preserved_cell && deficit > unloaded * (depth_room - std::min(depth_room, std::size_t{2U})));
          struct Spacing
          {
            double reach_fraction;
            bool staggered = false;
          };
          constexpr Spacing unloaded_spacing{0.0}, loaded_spacing{0.75}, loaded_reach{1.0}, staggered_spacing{1.0, true}, shorter_spacing{0.5};
          const auto spacings = needs_loaded_hops ? std::array{loaded_spacing, loaded_reach, staggered_spacing, unloaded_spacing, shorter_spacing}
                                                  : std::array{unloaded_spacing, loaded_spacing, loaded_reach, staggered_spacing, shorter_spacing};
          for (const auto [fraction, alternate_lanes] : spacings) {
            const bool loaded = fraction > 0.0;
            if ((loaded && workpoint == workpoints.end()) || (alternate_lanes && !scoped)) {
              continue;
            }
            const double nominal = loaded ? workpoint->delay_ns : unloaded;
            // The available depth bounds the search. A measured delay correction
            // may visit a count only once, even when a path is non-monotone.
            const auto maximum = depth_room;
            for (const auto& [dx, dy] : {std::pair{1, 0}, std::pair{-1, 0}, std::pair{0, 1}, std::pair{0, -1}}) {
              std::set<std::size_t> counts;
              auto count = std::min(maximum, static_cast<std::size_t>(std::max(1L, std::lround(deficit / nominal))));
              while (count <= maximum && counts.insert(count).second) {
                std::vector<Rect<int>> trial;
                auto top = hub;
                const auto append = [&](DriverChoice driver, LoadGroup children) {
                  trial.push_back(*driver.load.access_geom.cell_footprint);
                  const auto height = parentHeight(nodes, children);
                  nodes.push_back({driver.load, std::move(children), std::move(driver), height});
                  top = nodes.size() - 1U;
                };
                if (needs_tail) {
                  // With room for only the terminal driver, vary its routed
                  // hop rather than requiring a separate delay repeater.
                  const double offset = count == 0U && loaded ? std::max(3.0 * pitch, fraction * workpoint->wirelength_um * dbu) : 3.0 * pitch;
                  const auto target = core.clamp({static_cast<int>(source.get_x() + offset * dx), static_cast<int>(source.get_y() + offset * dy)});
                  const auto loads = loadsOf(nodes, original_children);
                  auto tail = placement.selectRobustAt(loads, nodes[hub].load.polarity, target);
                  if (!tail || colocated(*tail, trial)) {
                    break;
                  }
                  append(std::move(*tail), original_children);
                }
                const auto receiver = nodes[top].load.access_geom.point;
                const double direct = ManhattanDbu(source, receiver) / (count + 1.0);
                // Fold a short, two-lane feeder around the early arm. Short hops
                // avoid loading the clock with wire just to generate delay.
                // A longer legal hop can recover delay within the depth of the
                // retained branch. Keep the outbound and return lanes separate.
                const bool use_loaded_lanes = loaded && !alternate_lanes && (input.source.preserved_cell || count <= 2U);
                const double reach = use_loaded_lanes ? std::max(direct + 3.0 * pitch, fraction * workpoint->wirelength_um * dbu) : direct + 3.0 * pitch;
                auto anchors = foldedBalancingAnchors(source, receiver, count, reach, dx, dy);
                if (alternate_lanes) {
                  const double direction = dx + dy;
                  anchors = BalancingAnchors(source, receiver, count, fraction * workpoint->wirelength_um * dbu, direction);
                } else if (loaded && !use_loaded_lanes) {
                  const double offset = std::max(0.0, fraction * workpoint->wirelength_um * dbu - direct - 4.0 * pitch);
                  for (std::size_t i = 1; i + 1U < anchors.size(); i += 2U) {
                    anchors[i] = {static_cast<int>(anchors[i].get_x() - dy * offset), static_cast<int>(anchors[i].get_y() + dx * offset)};
                  }
                }
                for (const auto& anchor : anchors | std::views::reverse) {
                  const auto point = core.clamp(anchor);
                  std::optional<DriverChoice> pad;
                  for (const int shift : {0, 1, -1, 2, -2, 3, -3}) {
                    const auto target
                        = core.clamp({static_cast<int>(point.get_x() - shift * dy * pitch), static_cast<int>(point.get_y() + shift * dx * pitch)});
                    auto candidate
                        = placement.selectRepeaterAt(nodes[top].load, target, std::numeric_limits<double>::infinity(), SingleLoadFallback::kDisallow, master);
                    if (candidate && !colocated(*candidate, trial)
                        && candidate->route.fullTrackLoadPf() <= std::min(master->safe_cap_pf, master->hard_cap_pf)) {
                      pad = std::move(candidate);
                      break;
                    }
                  }
                  if (!pad) {
                    break;
                  }
                  append(std::move(*pad), {top});
                }
                if (trial.size() != count + static_cast<unsigned>(needs_tail)) {
                  nodes.resize(before);
                  break;
                }

                auto roots = tree.roots;
                std::optional<ClusterNode> original;
                if (entry != first) {
                  auto children = nodes[entry].children;
                  if (keep_entry) {
                    children = {top};
                  } else {
                    connect_arm(children, top);
                  }
                  const auto& old = *nodes[entry].driver;
                  auto fixed = placement.repositionRobustAt(old, loadsOf(nodes, children), old.output);
                  if (!fixed || fixed->placement.origin != old.placement.origin || fixed->output != old.output
                      || fixed->placement.orientation != old.placement.orientation) {
                    nodes.resize(before);
                    break;
                  }
                  const auto height = parentHeight(nodes, children);
                  original = std::exchange(nodes[entry], {fixed->load, std::move(children), std::move(fixed), height});
                } else {
                  connect_arm(roots, top);
                }

                EdgeArrivalWindow window;
                auto target = arrival_window(baseline.late[baseline_index[late_id]]);
                const auto measure_leaf = [&](const Visit& visit) {
                  if (visit.node == late_id) {
                    target = arrival_window(visit);
                  }
                  if (visit.node < first && affected[visit.node]) {
                    window.include(arrival_window(visit));
                  }
                };
                bool safe = false;
                double routed_skew = tree.metrics.skewNs();
                if (entry == first || lower_edge_target || internal_alignment) {
                  ClosureVisits revised;
                  if (auto metrics = close(input, routing, nodes, roots, nullptr, nullptr, nullptr, &revised)) {
                    safe = acceptable_closure(*metrics);
                    if (lower_edge_target || internal_alignment) {
                      routed_skew = metrics->skewNs();
                    }
                    for (const auto& visit : revised.late) {
                      if (!nodes[visit.node].driver) {
                        measure_leaf(visit);
                      }
                    }
                  }
                } else {
                  // Retain the input geometry and capacitance. Price the
                  // changed edges from the existing waveform before replaying
                  // the complete late and early closure for the chosen feeder.
                  const auto entrance = baseline.late[baseline_index[entry]];
                  const auto& stage = nodes[entry];
                  safe = stage.load.acceptsSlew(entrance.worst_slew);
                  std::vector<Visit> visits{entrance};
                  for (std::size_t i = 0; safe && i < visits.size(); ++i) {
                    auto visit = visits[i];
                    if (visit.node != entry && visit.node < first && !affected[visit.node] && !reference_path[visit.node]) {
                      continue;
                    }
                    const auto& node = nodes[visit.node];
                    if (node.driver) {
                      ++visit.depth;
                      safe = enqueueStage(input, nodes, node, visit, FastStaAnalysisKind::kLate, visits, nullptr) == StageRejection::kNone;
                    } else {
                      measure_leaf(visit);
                    }
                  }
                }
                if (!std::isfinite(window.min_ns[0])) {
                  if (original) {
                    nodes[entry] = std::move(*original);
                  }
                  nodes.resize(before);
                  break;
                }
                double error = std::numeric_limits<double>::infinity();
                double overrun = -error;
                double shortfall = -error;
                double missed_window = -error;
                for (std::size_t edge = 0U; edge < target.min_ns.size(); ++edge) {
                  const double ceiling = std::min(boundary_min, std::ranges::min(target.min_ns));
                  overrun = std::max(overrun, window.max_ns[edge] - ceiling);
                  const double remaining = ceiling - window.max_ns[edge];
                  error = std::min(error, remaining);
                  shortfall = std::max(shortfall, remaining);
                  missed_window = std::max(missed_window, remaining - resolution);
                }
                ceiling_rejected += safe && overrun > 0.0;
                safe &= overrun <= 0.0;
                legal_trials += safe;
                if (safe) {
                  best_early_ns = std::max(best_early_ns, std::ranges::min(window.min_ns));
                }
                const double gain = scoped ? window.min_ns[limiting_edge] - early_window.min_ns[limiting_edge]
                                           : std::min(window.min_ns[0] - early_window.min_ns[0], window.min_ns[1] - early_window.min_ns[1]);
                const bool inside = missed_window <= kClosureTolerance;
                // A bounded feeder can still lift a limiting early arm by a
                // useful stage even if it cannot reach the boundary. The full
                // closure below checks that this reduces the aggregate skew.
                const bool fits = safe && gain >= minimum_gain;
                const double error_with_shortfall = std::abs(error) + std::max(0.0, shortfall);
                const double edge_mismatch = std::abs((window.min_ns[0] - target.min_ns[0]) - (window.min_ns[1] - target.min_ns[1]));
                if (fits && (!best || better(*best, routed_skew, inside, error_with_shortfall, nodes.size() - before, edge_mismatch))) {
                  best = Match{{nodes.begin() + before, nodes.end()},
                               original ? std::optional{nodes[entry]} : std::nullopt,
                               std::move(roots),
                               inside,
                               error_with_shortfall,
                               routed_skew,
                               shortfall,
                               edge_mismatch};
                }
                if (original) {
                  nodes[entry] = std::move(*original);
                }
                nodes.resize(before);
                if (count == 0U
                    || (fits && shortfall <= kClosureTolerance && std::abs(error) <= 0.5 * nominal
                        && (!lower_edge_target || routed_skew <= deep.spread() + kClosureTolerance))) {
                  break;
                }
                const double actual = (scoped ? window.max_ns[limiting_edge] - early_window.max_ns[limiting_edge]
                                              : std::ranges::max(window.max_ns) - std::ranges::max(early_window.max_ns))
                                      / count;
                const double correction = std::min(std::max(error, shortfall), -overrun);
                const auto step = std::max(1L, std::lround(std::abs(correction) / (actual > 0.0 ? actual : nominal)));
                count = static_cast<std::size_t>(std::max(1L, static_cast<long>(count) + (correction > 0.0 ? step : -step)));
                if (scoped) {
                  count = std::min(count, maximum);
                }
              }
              if (matched_target()) {
                break;
              }
            }
            if (matched_target()) {
              break;
            }
          }
          if (matched_target()) {
            break;
          }
        }
      };
      const auto depth_room = local_depth_limit - std::min(local_depth_limit, used_depth);
      if (depth_room > 0U || (needs_tail && used_depth <= local_depth_limit)) {
        search(depth_room);
      }
      if (expanded_depth_limit > std::max(local_depth_limit, used_depth) && (!best || best->shortfall > resolution)) {
        const double remaining = best ? best->shortfall : deficit;
        const auto required = static_cast<std::size_t>(std::ceil(remaining / timing.stageDelay()));
        search(std::min(expanded_depth_limit - used_depth, depth_room + required));
      }
      for (const auto id : members) {
        if (id < first) {
          affected[id] = false;
        }
      }
      if (best) {
        nodes.insert(nodes.end(), std::make_move_iterator(best->chain.begin()), std::make_move_iterator(best->chain.end()));
        if (best->entry) {
          *best->entry = std::exchange(nodes[entry], std::move(*best->entry));
        }
        ClosureVisits revised;
        auto metrics = close(input, routing, nodes, best->roots, nullptr, nullptr, nullptr, &revised);
        const auto coverage = std::accumulate(arms.begin(), arms.end(), std::size_t{0}, [&](auto sum, auto id) { return sum + nodes[id].load.sink_weight; });
        const double skew_gain = metrics ? tree.metrics.skewNs() - metrics->skewNs() : 0.0;
        const bool pays_for_feeder = !wide || (skew_gain > kClosureTolerance && skew_gain * coverage >= timing.stageDelay() * best->chain.size());
        // A shared upstream change can also move an arm accepted in an
        // earlier round. Recheck every aligned leaf against the revised
        // reference before publishing any of the edits.
        auto proposed_alignment = aligned;
        for (const auto id : members) {
          if (id < proposed_alignment.size()) {
            proposed_alignment[id] = true;
          }
        }
        const auto within_boundary = [&] {
          double limit = boundary_min;
          double latest = -std::numeric_limits<double>::infinity();
          for (const auto& visit : revised.late) {
            if (visit.node == late_id) {
              limit = std::min(limit, std::ranges::min(arrival_window(visit).min_ns));
            } else if (visit.node < proposed_alignment.size() && proposed_alignment[visit.node]) {
              latest = std::max(latest, std::ranges::max(arrival_window(visit).max_ns));
            }
          }
          return latest <= limit;
        };
        if (!metrics || !acceptable_closure(*metrics) || !pays_for_feeder || !within_boundary()) {
          if (best->entry) {
            nodes[entry] = std::move(*best->entry);
          }
          nodes.resize(before);
          continue;
        }
        aligned = std::move(proposed_alignment);
        for (const auto id : internal_alignment ? members : arms) {
          if (id < first) {
            matched_arms[id] = true;
          }
        }
        if (keep_entry) {
          delay_nodes.push_back(entry);
        }

        stages += best->chain.size();
        for (auto id = before; id < nodes.size(); ++id) {
          occupied.insert({trunkBox(*nodes[id].load.access_geom.cell_footprint), id});
          delay_nodes.push_back(id);
        }
        if (best->entry) {
          edited_entries.emplace_back(entry, std::move(*best->entry));
        }
        tree.roots = std::move(best->roots);
        tree.metrics = std::move(*metrics);
        baseline = std::move(revised);
        index_waveforms();
        if (internal_alignment) {
          break;
        }
      }
    }
    if (stages == stages_before) {
      // If a stage-sized lift cannot fit, price the remaining span at
      // the configured skew resolution using the same routed checks.
      if (!internal_alignment || input.target_skew_ns <= 0.0 || minimum_gain <= input.target_skew_ns) {
        break;
      }
      minimum_gain = input.target_skew_ns;
    }
  }
  if (tree.metrics.skewNs() >= skew_before - kClosureTolerance && stages > 0U) {
    for (auto& [entry, original] : edited_entries | std::views::reverse) {
      nodes[entry] = std::move(original);
    }
    nodes.resize(original_size);
    tree = std::move(original_tree);
    delay_nodes.clear();
    stages = 0U;
  }
  std::ranges::sort(delay_nodes);
  CTSLOG.info(Loc::current(), "Boundary latency alignment: root=", input.root_net->get_name(), ", loads=", input.loads.size(), ", delay_stages=", stages,
              ", timed_early_loads=", connected, ", boundary_min_ns=", boundary_min, ", boundary_max_ns=", std::ranges::max(deep.max_ns),
              ", early_arms=", early_arms, ", limiting_arms=", limiting_arms, ", depth_feasible=", depth_feasible, ", delay_feasible=", delay_feasible,
              ", ceiling_rejected=", ceiling_rejected, ", legal_trials=", legal_trials, ", highest_legal_early_ns=", best_early_ns,
              ", downstream_depth_cap=", local_depth_limit, ", enclosing_generated_depth=", enclosing, ", expanded_depth_cap=", expanded_depth_limit,
              ", final_skew_ns=", tree.metrics.skewNs());
  return stages;
}

// Trace only the common leg, without propagating the full clock.
static auto traceFeeder(const ClusterSynthInput& input, const RouteEstimator& routing, const auto& nodes, const LoadGroup& entries, std::size_t trunk)
    -> std::optional<std::pair<Visit, double>>
{
  if (entries.size() != 1U) {
    return std::nullopt;
  }
  const auto route = routing.measure(input.source.point, loadsOf(nodes, entries), input.source.pin_layers);
  if (!route)
    return std::nullopt;
  const Visit source{0U, 0U, {}, input.source.slew_ns};
  const auto* cell = input.source.liberty ? &*input.source.liberty : nullptr;
  const auto drive = cell ? StageTimingModel::evaluateDriver(*cell, source.slew, route->timing_load_pf, FastStaAnalysisKind::kLate)
                          : std::optional<DriverTiming>{{.slew_ns = source.slew}};
  std::vector<Visit> path;
  if (!drive || !enqueueLoads(nodes, entries, *route, source, *drive, cell, path))
    return std::nullopt;
  double length = route->wirelength_um;
  while (path.back().node != trunk) {
    auto visit = path.back();
    const auto& node = nodes[visit.node];
    if (!node.driver || node.children.size() != 1U)
      break;
    ++visit.depth;
    if (enqueueStage(input, nodes, node, visit, FastStaAnalysisKind::kLate, path, nullptr) != StageRejection::kNone)
      return std::nullopt;
    length += node.driver->route.wirelength_um;
  }
  return std::pair{path.back(), length};
}

// Reuse closure's source routing and repeater choices on a private suffix.
// The balancer never installs those provisional stages in the real tree.
static auto geometricFeed(const ClusterSynthInput& input, const RouteEstimator& routing, const DriverPlacement& placement, const StageTimingModel& timing,
                          const std::vector<ClusterNode>& nodes, const LoadGroup& roots, RootClosureCache& cache) -> std::optional<Visit>
{
  if (roots.size() != 1U)
    return std::nullopt;
  ClosureNodes trial(nodes, {}, nullptr);
  BufferedClosureTrial attempt;
  const auto entries = bufferedRoots(input, routing, placement, timing, trial, roots, CorridorSharing::kSeparate, cache, attempt);
  const auto feed = traceFeeder(input, routing, trial, entries, roots.front());
  if (feed && feed->first.node == roots.front()) {
    return feed->first;
  }
  // Discard the ordinary leg before retrying with a slew-qualified first hop.
  trial.resize(nodes.size());
  auto recovered = closeElectricalBuffered(input, routing, placement, timing, trial, roots, cache);
  if (!recovered) {
    recovered = closeMultiStageEntrance(input, routing, placement, timing, trial, roots, cache, attempt);
  }
  if (recovered) {
    const auto delivery = traceFeeder(input, routing, trial, recovered->roots, roots.front());
    if (delivery && delivery->first.node == roots.front()) {
      return delivery->first;
    }
  }
  return std::nullopt;
}

namespace {
// The waveform on each edge is priced in the same direction as CloseTree.
// A candidate may revisit a subtree with a different input slew. Only
// reuse a window with identical slew and unchanged descendants.
struct TrunkEdge
{
  EdgeArrivalWindow delay;
  EdgeValues slew;
  EdgeArrivalWindow downstream;
};

auto trunkDrive(const DriverChoice& driver, EdgeValues slew) -> std::optional<DriverTiming>
{
  return StageTimingModel::evaluateDriver(driver.master->driver.liberty, slew, driver.route.timing_load_pf, FastStaAnalysisKind::kLate);
}

auto trunkEdge(const DriverChoice& driver, const DriverTiming& drive, std::size_t slot, const ClockLoad& load) -> TrunkEdge
{
  auto point = StageTimingModel::evaluateChild(drive, driver.route.elmore_ns[slot], load.receiver_cell);
  if (driver.master->driver.liberty.timing_arc.negative_unate) {
    std::ranges::reverse(point.delay_ns);
  }
  return {{point.delay_ns, point.delay_ns}, point.slew_ns, {}};
}

class TrunkWindows
{
 public:
  explicit TrunkWindows(const std::vector<ClusterNode>& nodes, std::size_t first)
      : _nodes(nodes), _first(first), _samples(nodes.size()), _parents(nodes.size() - first, no_parent)
  {
    for (auto id = first; id < nodes.size(); ++id) {
      for (auto child : nodes[id].children) {
        if (child >= first)
          _parents[child - first] = id;
      }
    }
  }

  auto window(std::size_t id, EdgeValues slew) -> std::optional<EdgeArrivalWindow>
  {
    const auto& node = _nodes[id];
    if (!node.driver)
      return node.load.lateWindow();
    auto& sample = _samples[id];
    if (sample.valid && sample.slew == slew)
      return sample.arrival;
    const auto& stage = *node.driver;
    const auto drive = trunkDrive(stage, slew);
    if (!drive)
      return std::nullopt;
    EdgeArrivalWindow arrival;
    for (std::size_t i = 0; i < node.children.size(); ++i) {
      const auto child = node.children[i];
      const auto edge = trunkEdge(stage, *drive, i, _nodes[child].load);
      const auto tail = window(child, edge.slew);
      if (!tail)
        return std::nullopt;
      arrival.include(edge.delay.followedBy(*tail, stage.master->driver.liberty.timing_arc.negative_unate));
    }
    sample = {slew, arrival, true};
    return arrival;
  }

  // Only the newly built suffix is editable. A reloaded stage or new
  // chain invalidates the path up to its root, never the shared prefix.
  auto changed(std::size_t parent, std::size_t child, std::size_t top) -> void
  {
    _samples.resize(_nodes.size());
    _parents.resize(_nodes.size() - _first, no_parent);
    if (child >= _first)
      _samples[child].valid = false;
    auto up = parent;
    for (auto id = top; id >= _first;) {
      _parents[id - _first] = up;
      if (id == child)
        break;
      up = id;
      id = _nodes[id].children.front();
    }
    for (auto id = parent; id != no_parent; id = _parents[id - _first])
      _samples[id].valid = false;
  }

  void invalidate()
  {
    for (auto& sample : _samples)
      sample.valid = false;
  }

  auto arrival(std::size_t id) const -> EdgeArrivalWindow { return _nodes[id].driver ? _samples[id].arrival : _nodes[id].load.lateWindow(); }

 private:
  struct Sample
  {
    EdgeValues slew{};
    EdgeArrivalWindow arrival;
    bool valid = false;
  };
  static constexpr auto no_parent = std::numeric_limits<std::size_t>::max();
  const std::vector<ClusterNode>& _nodes;
  std::size_t _first;
  std::vector<Sample> _samples;
  LoadGroup _parents;
};

struct CorridorRejection
{
  std::string_view reason;
  bool leaf_cap = false;
  Point<int> site{};
  double load_pf = 0.0;
  double cap_pf = 0.0;
  double slew_ns = 0.0;
  double limit_ns = 0.0;
  std::optional<std::size_t> child;
};

// Preflight the fork on occupied rows before committing its topology.
// The same check runs when this fork becomes a receiver of the next
// junction. A speculative neighborhood owns no permanent reservations.
auto fitsCorridorSites(const RouteEstimator& routing, const std::shared_ptr<const LocalLegalization::PreparedCellEnvironment>& rows,
                       std::span<const ClusterNode> nodes, const ClusterNode& hub, bool independent, double max_slew_ns, CorridorRejection* rejection = nullptr,
                       std::optional<std::size_t> first_relay = std::nullopt) -> bool
{
  if (!rows)
    return true;
  LocalLegalization::CellProblem problem{.cells = {}, .prepared_environment = rows, .additional_reserved_rects = {}};
  const auto add = [&](const DriverChoice& choice) {
    problem.cells.push_back({.name = std::to_string(problem.cells.size()), .desired_output = choice.output, .geometry = choice.master->driver.geometry});
  };
  const auto drives_sink = [&](const ClusterNode& branch) {
    return std::ranges::any_of(branch.children,
                               [&](auto id) { return nodes[id].load.kind == LoadKind::kSinkFF || nodes[id].load.kind == LoadKind::kSinkMacro; });
  };
  // Reprice directly attached junctions and leaf nets in the same placement
  // as their parent. A sibling can displace a previously legal fork.
  struct Junction
  {
    const ClusterNode* branch;
    std::size_t start;
    std::size_t site;
    std::size_t slot;
  };
  std::vector<Junction> nets;
  for (std::size_t slot = 0; slot < hub.children.size(); ++slot) {
    const auto id = hub.children[slot];
    const auto& child = nodes[id];
    if (!child.driver)
      continue;
    if ((first_relay && id >= *first_relay) || child.origin == TrunkOrigin::kJunction || drives_sink(child)) {
      nets.push_back({&child, problem.cells.size(), 0U, slot});
      for (const auto pin : child.children) {
        if (nodes[pin].driver)
          add(*nodes[pin].driver);
      }
    }
  }
  const auto first_child = problem.cells.size();
  auto next = nets.begin();
  for (const auto id : hub.children) {
    if (next != nets.end() && next->branch == &nodes[id]) {
      next->site = problem.cells.size();
      ++next;
    }
    if (nodes[id].driver)
      add(*nodes[id].driver);
  }
  add(*hub.driver);
  const auto sites = LocalLegalization::planCellAnchors(problem);
  if (!sites.success) {
    if (rejection)
      rejection->reason = "placement";
    return false;
  }
  // Price the parent first. A moved child must see the transition
  // delivered to its new input pin, not its own nominal work point.
  std::vector<EdgeValues> delivered(hub.children.size());
  const auto fits = [&](const ClusterNode& driver, std::size_t start, const LocalLegalization::CellPlacement& site, EdgeValues input_slew) {
    const auto& master = *driver.driver->master;
    auto loads = loadsOf(nodes, driver.children);
    bool drives_leaf = false;
    for (std::size_t i = 0; i < loads.size(); ++i) {
      const auto& child = nodes[driver.children[i]];
      if (!child.driver)
        continue;
      const auto& pose = sites.placements[start++];
      auto& access = loads[i].access_geom;
      access.point = pose.origin + pose.geometry.input_offset_dbu;
      access.cell_footprint = Rect<int>{pose.origin, pose.origin + Point<int>{pose.geometry.width_dbu, pose.geometry.height_dbu}};
      drives_leaf |= drives_sink(child);
    }
    const auto output = site.origin + site.geometry.output_offset_dbu;
    FastStaPiModel pi;
    const auto route = routing.measure(output, loads, master.driver.output_layers, &pi);
    if (rejection) {
      rejection->site = output;
      rejection->child.reset();
      if (&driver != &hub)
        rejection->child = static_cast<std::size_t>(&driver - nodes.data());
    }
    if (!route) {
      if (rejection)
        rejection->reason = "route";
      return false;
    }
    const bool trunk
        = std::ranges::any_of(loads, [](const auto& load) { return load.kind == LoadKind::kBuiltBuffer || load.kind == LoadKind::kExistingClockBranch; });
    const auto cap = LoadConstrainedCap(master.hard_cap_pf, master.driver.output_limits.cap_forced, loads);
    const auto base_projection = RouteEstimator::projectedDriverLoadPf(*route, cap, trunk, !trunk, independent);
    const auto projected = master.reservesAccess() ? master.operatingLoadPf(*route, base_projection, trunk ? 0U : loads.size()) : base_projection;
    const auto reserve = drives_leaf ? TrunkCapReservePf(routing, site.geometry, loads, &site) : 0.0;
    const auto required = std::max({route->physical_load_pf, route->timing_load_pf, trunk ? route->fullTrackLoadPf() + reserve : 0.0, projected});
    const auto budget = master.reservesAccess() ? std::min(master.loadLimitPf(!trunk), cap) : cap;
    if (!(required <= budget)) {
      if (rejection) {
        rejection->leaf_cap = !trunk;
        rejection->reason = !trunk                                     ? "leaf_cap"
                            : route->fullTrackLoadPf() > cap           ? "full_track_cap"
                            : projected > cap                          ? "projected_cap"
                            : route->fullTrackLoadPf() + reserve > cap ? "footprint_reserve"
                                                                       : "load_cap";
        rejection->load_pf = required;
        rejection->cap_pf = budget;
      }
      return false;
    }
    const auto& cell = master.driver.liberty;
    const auto limit = std::min(max_slew_ns, UsableElectricalLimit(cell.output_slew_limit_ns).value_or(max_slew_ns));
    // Use the distributed nominal waveform for receiver propagation.
    // Extra track capacitance has no assigned location. Its Liberty
    // slew increment is checked only at the trunk output, as in FastSTA.
    const auto nominal = StageTimingModel::projectedDriverSlew(cell, input_slew, pi, route->timing_load_pf, route->timing_load_pf, FastStaAnalysisKind::kLate);
    const auto wave = (trunk || master.reservesAccess()) && projected > route->timing_load_pf
                          ? StageTimingModel::projectedDriverSlew(cell, input_slew, pi, route->timing_load_pf, projected, FastStaAnalysisKind::kLate)
                          : nominal;
    if (!nominal || !wave) {
      if (rejection)
        rejection->reason = "waveform";
      return false;
    }
    for (std::size_t edge = 0; edge < wave->size(); ++edge) {
      const auto ceiling
          = std::min(master.reservesAccess() ? master.operatingLimitNs(!trunk) : limit, master.driver.output_limits.slew_ns[edge].value_or(limit));
      if ((*wave)[edge] > ceiling) {
        if (rejection) {
          rejection->reason = (*nominal)[edge] > ceiling ? "output_slew" : "projected_slew";
          rejection->slew_ns = (*wave)[edge];
          rejection->limit_ns = ceiling;
        }
        return false;
      }
    }
    const DriverTiming drive{.slew_ns = master.reservesAccess() ? *wave : *nominal};
    for (std::size_t i = 0; i < loads.size(); ++i) {
      const auto slew = StageTimingModel::evaluateChild(drive, route->elmore_ns[i], loads[i].receiver_cell).worst_slew_ns;
      if (!loads[i].acceptsSlew(slew)) {
        if (rejection) {
          rejection->reason = "receiver_slew";
          if (&driver == &hub)
            rejection->child = driver.children[i];
          const auto edge = slew.front() > loads[i].electrical.slew_ns.front().value_or(loads[i].slew_limit_ns) ? 0U : 1U;
          rejection->slew_ns = slew[edge];
          rejection->limit_ns = loads[i].electrical.slew_ns[edge].value_or(loads[i].slew_limit_ns);
        }
        return false;
      }
      if (&driver == &hub)
        delivered[i] = slew;
    }
    return true;
  };
  const auto safe = hub.driver->master->safe_slew_ns;
  if (!fits(hub, first_child, sites.placements.back(), {safe, safe}))
    return false;
  return std::ranges::all_of(nets, [&](const Junction& net) { return fits(*net.branch, net.start, sites.placements[net.site], delivered[net.slot]); });
}

// A compact group is still one prospective hub. Its rectangular
// locus and its terminal bounds serve different purposes: the former
// prices a shared attachment, the latter bounds the single net load.
struct Corridor
{
  Rect<int> region;
  Rect<int> bounds;
  Point<int> anchor;
  std::array<std::size_t, 2> arms{};
  std::size_t terminals = 1;
  double pins_pf = 0;
  std::size_t height = 0;
  double early_ns = 0;
  double late_ns = 0;
  double radius_dbu = 0.0;
  bool local = true;
  bool active = true;
};

// For each axis the minimum internal wire locus is the overlap, or
// the closed gap if the child intervals are disjoint. Rect normalizes
// reversed endpoints. The feeder may change the price, never this box.
auto junctionRegion(const Rect<int>& a, const Rect<int>& b) -> Rect<int>
{
  return {std::max(a.get_min_x(), b.get_min_x()), std::max(a.get_min_y(), b.get_min_y()), std::min(a.get_max_x(), b.get_max_x()),
          std::min(a.get_max_y(), b.get_max_y())};
}

auto planCorridors(std::span<const ClusterNode> nodes, std::span<const std::size_t> frontier, const ClusterSynthInput& input, const RootClosureCache& cache,
                   double cap_per_dbu, double hop_dbu, double stage_ns) -> std::vector<Corridor>
{
  std::vector<Corridor> plan;
  plan.reserve(frontier.size() * 2U);
  TrunkSites live;
  const auto source = input.source.point;
  for (const auto id : frontier) {
    const auto& node = nodes[id];
    const auto& load = node.load;
    const auto pin = load.access_geom.point;
    live.insert({trunkBox({pin, pin}), plan.size()});
    plan.push_back(
        {{pin, pin}, {pin, pin}, pin, {}, 1U, load.pin_cap_pf, std::max(node.height, load.downstream_depth), load.arrival_min_ns, load.arrival_max_ns});
  }

  const auto combine = [&](std::size_t i, std::size_t j) {
    const auto& a = plan[i];
    const auto& b = plan[j];
    Corridor fork;
    fork.arms = {i, j};
    fork.terminals = a.terminals + b.terminals;
    fork.pins_pf = a.pins_pf + b.pins_pf;
    const auto& x = a.bounds;
    const auto& y = b.bounds;
    fork.bounds = {std::min(x.get_min_x(), y.get_min_x()), std::min(x.get_min_y(), y.get_min_y()), std::max(x.get_max_x(), y.get_max_x()),
                   std::max(x.get_max_y(), y.get_max_y())};
    const auto span = ManhattanDbu(fork.bounds.get_lower_left(), fork.bounds.get_upper_right());
    fork.local = a.local && b.local && fork.terminals <= input.max_fanout && fork.pins_pf + span * cap_per_dbu <= cache.max_pair_hard_cap_pf;
    fork.region = junctionRegion(a.region, b.region);
    fork.anchor = fork.region.clamp(source);
    // The radius is estimated at the source projection. Keep it
    // separate from the minimum-wire region used for neighbor search.
    fork.radius_dbu = std::max(ManhattanDbu(fork.anchor, a.anchor) + a.radius_dbu, ManhattanDbu(fork.anchor, b.anchor) + b.radius_dbu);
    if (fork.local) {
      // Preserve terminal windows. Charge the shared driver once, when
      // the group first becomes a load of a higher-level trunk.
      fork.height = std::max(a.height, b.height);
      fork.early_ns = std::min(a.early_ns, b.early_ns);
      fork.late_ns = std::max(a.late_ns, b.late_ns);
      return fork;
    }
    const auto levels = [&](const Corridor& arm) {
      const auto length = ManhattanDbu(arm.region.clamp(fork.anchor), fork.anchor);
      const auto feed = std::max<std::size_t>(1U, static_cast<std::size_t>(std::ceil(length / hop_dbu)));
      return feed + static_cast<std::size_t>(arm.local && arm.terminals > 1U);
    };
    const auto left = levels(a);
    const auto right = levels(b);
    fork.height = std::max(a.height + left, b.height + right);
    fork.early_ns = std::min(a.early_ns + static_cast<double>(left) * stage_ns, b.early_ns + static_cast<double>(right) * stage_ns);
    fork.late_ns = std::max(a.late_ns + static_cast<double>(left) * stage_ns, b.late_ns + static_cast<double>(right) * stage_ns);
    return fork;
  };

  using Pair = std::tuple<double, double, std::size_t, std::size_t, std::size_t>;
  std::priority_queue<Pair, std::vector<Pair>, std::greater<>> candidates;
  const auto offer = [&](std::size_t i) {
    const auto& a = plan[i];
    const auto box = trunkBox(a.region);
    std::optional<Pair> best;
    bool regional = false;
    for (auto it = live.qbegin(bgi::nearest(box, static_cast<unsigned>(live.size()))); it != live.qend(); ++it) {
      const auto j = it->second;
      if (i == j)
        continue;
      if (best && bg::distance(box, it->first) > std::get<0>(*best))
        break;
      const auto& b = plan[j];
      const auto fork = combine(i, j);
      const auto p = fork.anchor;
      const double legs = ManhattanDbu(a.region.clamp(p), p) + ManhattanDbu(b.region.clamp(p), p);
      // Price the total connection beyond the longer original leg,
      // and the retreat of the nearer one. Neither term can invalidate
      // the distance between the two indexed boxes as a lower bound.
      const auto [near, far] = std::minmax({ManhattanDbu(source, a.anchor), ManhattanDbu(source, b.anchor)});
      const auto feeder = ManhattanDbu(source, p);
      const double extension = std::max(0.0, legs + feeder - far);
      const double retreat = std::max(0.0, feeder - near);
      const double prior = std::max({input.target_skew_ns, a.late_ns - a.early_ns, b.late_ns - b.early_ns});
      const double growth = std::max(0.0, fork.late_ns - fork.early_ns - prior);
      const double balance = !fork.local && stage_ns > 0 ? hop_dbu * growth / stage_ns : 0.0;
      const Pair cost{legs + extension + retreat + std::min(legs, balance), legs, fork.height, i, j};
      if (!best || cost < *best) {
        best = cost;
        // Keep local fanouts intact. A larger junction must save
        // source wire and stay within one repeater reach of the
        // direct path bound. Otherwise leave the two regions indexed
        // for other offers and let the upper skeleton share their feed.
        const auto independent_path = std::max(ManhattanDbu(source, a.anchor) + a.radius_dbu, ManhattanDbu(source, b.anchor) + b.radius_dbu);
        // A straight radial pair can have zero stretch even across
        // an empty chip. Beyond both regional radii, a gap that needs
        // its own repeater chain belongs to the upper skeleton.
        const bool adjacent = legs <= a.radius_dbu + b.radius_dbu + hop_dbu;
        regional = fork.local || (adjacent && feeder + legs < near + far && feeder + fork.radius_dbu <= independent_path + hop_dbu);
      }
    }
    if (best && regional)
      candidates.push(*best);
  };
  for (std::size_t i = 0; i < frontier.size(); ++i)
    offer(i);
  while (!candidates.empty() && live.size() > 1U) {
    const auto [cost, legs, height, i, j] = candidates.top();
    candidates.pop();
    if (!plan[i].active)
      continue;
    if (!plan[j].active) {
      offer(i);
      continue;
    }
    for (const auto id : {i, j}) {
      live.remove({trunkBox(plan[id].region), id});
      plan[id].active = false;
    }
    plan.push_back(combine(i, j));
    live.insert({trunkBox(plan.back().region), plan.size() - 1U});
    offer(plan.size() - 1U);
  }
  for (auto i = plan.size(); i > frontier.size(); --i) {
    const auto& parent = plan[i - 1U];
    for (const auto id : parent.arms)
      plan[id].anchor = plan[id].region.clamp(parent.anchor);
  }
  return plan;
}

}  // namespace

auto AllocateSharedPads(std::span<const ArmDemand> arms, double stage_delay_ns, std::size_t budget) -> PadAllocation
{
  // At a common residual R each edge contributes at most its share of
  // headroom. A fractional last stage cannot be shared across siblings.
  const auto plan = [&](double residual) {
    PadAllocation result{.uncovered_ns = residual};
    for (const auto& arm : arms) {
      const double lift = std::clamp(arm.deficit_ns - residual, 0.0, arm.shared_ns);
      result.delay_ns += lift;
      result.slots += static_cast<std::size_t>(std::ceil(lift / stage_delay_ns));
    }
    return result;
  };
  if (arms.empty())
    return {};
  const auto requested = plan(0.0);
  if (requested.slots <= budget)
    return requested;
  double lower = 0.0;
  auto upper = plan(std::ranges::max(arms, {}, &ArmDemand::deficit_ns).deficit_ns);
  while (upper.uncovered_ns - lower > kClosureTolerance) {
    const auto mid = std::midpoint(lower, upper.uncovered_ns);
    if (mid == lower || mid == upper.uncovered_ns)
      break;
    const auto trial = plan(mid);
    if (trial.slots > budget)
      lower = mid;
    else
      upper = trial;
  }
  return upper;
}

static auto balanceGeometricTrunk(const ClusterSynthInput& input, const RouteEstimator& routing, const DriverPlacement& placement,
                                  const StageTimingModel& timing, std::vector<ClusterNode>& nodes, std::size_t first, const LoadGroup& roots,
                                  std::size_t frontier_size, RootClosureCache& cache, GeometricTrunkStats& stats, std::size_t max_depth_cap,
                                  bool recovered_pair) -> bool
{
  cache.geometric_trunk = true;
  const auto base_size = nodes.size();
  const auto feed = geometricFeed(input, routing, placement, timing, nodes, roots, cache);
  const auto entry_slew = feed ? feed->slew : timing.referenceSlew();
  stats.feeder_stages = feed ? feed->depth : 0U;
  stats.entry_slew_ns = entry_slew;
  if (max_depth_cap != 0U)
    max_depth_cap -= std::min(max_depth_cap, stats.feeder_stages);
  TrunkWindows pricing(nodes, first);
  const auto limit_window = [&]() -> std::optional<EdgeArrivalWindow> {
    EdgeArrivalWindow window;
    for (const auto id : roots) {
      const auto subtree = pricing.window(id, entry_slew);
      if (!subtree)
        return std::nullopt;
      window.include(*subtree);
    }
    return window;
  };
  const auto depth = [&] { return nodes[std::ranges::max(roots, {}, [&](auto id) { return nodes[id].height; })].height; };
  const auto priced = limit_window();
  if (!priced)
    return false;
  const auto& initial = *priced;
  const auto initial_depth = depth();
  stats.initial_skew_ns = stats.final_skew_ns = initial.spread();
  stats.target_arrival_ns = stats.final_latest_ns = std::ranges::max(initial.max_ns);
  auto latest_limit = initial.max_ns;
  stats.initial_depth = stats.depth_cap = stats.final_depth = initial_depth;
  const auto fanout = static_cast<std::size_t>(input.max_fanout);
  const auto regional_fanout = fanout * fanout;
  const bool large = frontier_size > regional_fanout;
  const auto endpoints
      = std::accumulate(roots.begin(), roots.end(), std::size_t{0}, [&](std::size_t count, std::size_t root) { return count + nodes[root].load.sink_weight; });
  // A compact frontier can still feed a large parent-visible timing window.
  const bool nested_region = input.source.preserved_cell && input.source.feeds_parent_region;
  const bool prioritize_coverage = input.source.preserved_cell && (large || nested_region);
  const auto shared_endpoint_floor = (large || nested_region) ? fanout : 2U;
  const double stage_delay = timing.stageDelay();
  const double goal = input.target_skew_ns;
  if (initial.spread() <= goal + kClosureTolerance) {
    stats.pad_budget = 0U;
    return true;
  }
  // The directed check covers one late reference. It can rule out
  // boundary alignment when no arm is connected to that reference,
  // but cannot classify the arms feeding other late endpoints.
  if (std::ranges::any_of(input.loads, [](const auto& load) { return load.kind == LoadKind::kExistingClockBranch && load.downstream_depth != 0U; })) {
    const auto late = std::ranges::max_element(input.loads, {}, &ClockLoad::arrival_max_ns) - input.loads.begin();
    const auto timed = input.align_boundary_latency && input.timed_early_loads ? input.timed_early_loads(input.loads, late) : std::vector<bool>{};
    if (timed.size() != input.loads.size() || std::ranges::none_of(timed, std::identity{})) {
      stats.pad_budget = 0U;
      return true;
    }
  }
  if (prioritize_coverage) {
    for (std::size_t edge = 0U; edge < latest_limit.size(); ++edge) {
      // Use a transition's spare latency only within the original domain
      // latest and worst same-transition spread.
      latest_limit[edge] = std::min(stats.target_arrival_ns, initial.min_ns[edge] + initial.spread());
    }
  }

  const auto cap_per_um = routing.minFullTrackCapPerUm();
  const auto workpoints = BalancingWorkpoints(timing, routing.rc(), cap_per_um, input.max_slew_ns, true);
  if (workpoints.empty() && cap_per_um != 0.0) {
    return true;
  }
  if (max_depth_cap > initial_depth && !workpoints.empty()) {
    const double extra_stages = std::ceil((initial.spread() - goal) / workpoints.front().delay_ns);
    stats.depth_cap += static_cast<std::size_t>(std::min(extra_stages, static_cast<double>(max_depth_cap - initial_depth)));
  }
  const auto depth_cap = stats.depth_cap;
  const auto headroom_endpoint_floor = std::max(shared_endpoint_floor, 1U + endpoints / (prioritize_coverage ? regional_fanout : fanout));

  std::vector<TrunkSite> footprints;
  EdgeValues retained_floor{};
  LoadGroup pending = roots;
  std::vector<bool> visited(base_size);
  for (std::size_t i = 0; i < pending.size(); ++i) {
    const auto id = pending[i];
    if (visited[id]) {
      continue;
    }
    visited[id] = true;
    const auto& node = nodes[id];
    stats.subtree_buffers += node.driver ? 1U : node.load.downstream_buffers;
    if (prioritize_coverage && id < first) {
      const auto window = pricing.arrival(id);
      for (std::size_t edge = 0U; edge < retained_floor.size(); ++edge) {
        retained_floor[edge] = std::max(retained_floor[edge], window.max_ns[edge] - window.min_ns[edge]);
      }
    }
    if (const auto& box = node.load.access_geom.cell_footprint) {
      footprints.emplace_back(trunkBox(*box), id);
    }
    pending.insert(pending.end(), node.children.begin(), node.children.end());
  }
  // Charge a shared pad to the drivers served by its downstream fork.
  // A partially populated last fork consumes a complete stage as well.
  const auto shared_stages
      = [&](std::size_t drivers) { return stats.subtree_buffers / drivers + static_cast<std::size_t>(stats.subtree_buffers % drivers != 0U); };
  if (prioritize_coverage) {
    // A shared balancing stage can serve one fanout of downstream
    // drivers. Price only the fraction needed beyond the skew goal,
    // relative to the cost of another characterized stage.
    const double residual = std::max(0.0, initial.spread() - goal);
    const double layer = static_cast<double>(stats.subtree_buffers) / static_cast<double>(fanout);
    const auto subtree_budget = static_cast<std::size_t>(std::ceil(layer * (residual / (residual + stage_delay))));
    stats.pad_budget = nested_region ? std::max(stats.pad_budget, subtree_budget) : subtree_budget;
  } else if (large) {
    // A shared stage serves at least a pair of arms. No stage can
    // recover more than the depth of its branch.
    const auto fork_budget = (frontier_size + 1U) / 2U;
    stats.pad_budget = std::min({stats.pad_budget, shared_stages(fanout), std::max(fork_budget, depth_cap)});
  }
  stats.base_pad_budget = stats.pad_budget;
  const auto maximum_pad_budget = stats.base_pad_budget * (nested_region ? 2U : 1U);
  stats.retained_window_floor_ns = std::ranges::max(retained_floor);
  // A retained branch limits only its own transition. Continue lifting
  // independent early arms on either transition up to that transition's floor.
  EdgeValues earliest_goal;
  for (std::size_t edge = 0U; edge < earliest_goal.size(); ++edge) {
    earliest_goal[edge] = initial.max_ns[edge] - std::max(goal, retained_floor[edge]);
  }
  TrunkSites occupied(footprints.begin(), footprints.end());
  const auto free_site = [&](const DriverChoice& choice, std::size_t replace, std::span<const DriverChoice> chain) {
    const auto& box = *choice.load.access_geom.cell_footprint;
    const auto query = bgi::intersects(trunkBox(box));
    for (auto hit = occupied.qbegin(query); hit != occupied.qend(); ++hit) {
      if (hit->second != replace && cellOverlap(box, *nodes[hit->second].load.access_geom.cell_footprint)) {
        return false;
      }
    }
    return std::ranges::none_of(chain, [&](const auto& stage) { return cellOverlap(box, *stage.load.access_geom.cell_footprint); });
  };

  struct Arm
  {
    std::size_t child;
    std::size_t pads = 0U;
    bool pending = true;
    bool descended = false;
  };
  struct Fork
  {
    EdgeArrivalWindow prefix;
    std::size_t prefix_depth;
    bool inverted;
    EdgeValues slew;
    std::vector<TrunkEdge> delays;
    std::vector<Arm> arms;
    bool mixed = false;
    std::size_t revision = 0U;
  };
  struct Edge
  {
    std::pair<double, double> priority;
    double minimum_gain;
    std::size_t weight;
    double deficit;
    std::size_t parent;
    std::size_t arm;
    std::size_t revision;
    auto operator<(const Edge& other) const -> bool
    {
      // Lift the earliest arrival band before a later, heavier arm can
      // freeze the shared fork. Prefer shared gain within the band.
      return std::tuple{priority, weight, deficit, other.parent, other.arm} < std::tuple{other.priority, other.weight, other.deficit, parent, arm};
    }
  };
  std::vector<std::optional<Fork>> forks(base_size - first);
  std::priority_queue<Edge> queue;
  // The no-load delay at the delivered slew is the cost floor for
  // this arm. The safety-envelope intercept can exceed a real loaded hop.
  const auto unloaded_delay = [&](const EdgeValues& slew) {
    double fastest = std::numeric_limits<double>::infinity();
    for (const auto& master : timing.masters()) {
      const auto& cell = master.driver.liberty;
      if (!cell.timing_arc.positive_unate)
        continue;
      if (const auto drive = StageTimingModel::evaluateDriver(cell, slew, 0.0, FastStaAnalysisKind::kLate)) {
        fastest = std::min(fastest, std::ranges::max(drive->delay_ns));
      }
    }
    return std::max(kClosureTolerance, fastest);
  };
  const double loaded_delay = workpoints.empty() ? stage_delay : workpoints.front().delay_ns;
  const double band_ns = prioritize_coverage ? std::max(input.target_skew_ns, 2.0 * loaded_delay) : std::max(goal, 2.0 * stage_delay);
  const auto needs_delay
      = [&](const EdgeArrivalWindow& current) { return std::max(earliest_goal[0] - current.min_ns[0], earliest_goal[1] - current.min_ns[1]); };
  const auto headroom = [&](const EdgeArrivalWindow& current) {
    const auto& limit = prioritize_coverage ? latest_limit : initial.max_ns;
    return std::min(limit[0] - current.max_ns[0], limit[1] - current.max_ns[1]);
  };
  const auto arm_window = [&](const Fork& fork, std::size_t parent, const TrunkEdge& edge) {
    const bool inverts = nodes[parent].driver->master->driver.liberty.timing_arc.negative_unate;
    return fork.prefix.followedBy(edge.delay, fork.inverted).followedBy(edge.downstream, fork.inverted != inverts);
  };
  const auto window = [&](std::size_t parent, std::size_t arm) {
    const auto& fork = *forks[parent - first];
    return arm_window(fork, parent, fork.delays[arm]);
  };
  // A shared delay on an incoming edge serves every terminal below
  // it. Spend common headroom first and charge only the uncovered
  // residual on each outgoing edge, stopping at the retained frontier.
  const bool price_route = prioritize_coverage && cache.corridor_snap_dbu.has_value();
  std::vector<ArmDemand> demands;
  const auto account = [&](auto&& self, std::size_t id, const EdgeArrivalWindow& prefix, bool inverted, EdgeValues slew, double covered) -> void {
    if (id < first)
      return;
    const auto& node = nodes[id];
    const auto drive = trunkDrive(*node.driver, slew);
    if (!drive)
      return;
    const bool reverse = inverted != node.driver->master->driver.liberty.timing_arc.negative_unate;
    for (std::size_t i = 0; i < node.children.size(); ++i) {
      const auto child = node.children[i];
      const auto edge = trunkEdge(*node.driver, *drive, i, nodes[child].load);
      const auto path = prefix.followedBy(edge.delay, inverted);
      const auto subtree = path.followedBy(pricing.arrival(child), reverse);
      const double deficit = needs_delay(subtree);
      if (deficit <= covered)
        continue;
      const double shared = std::max(covered, std::min(deficit, headroom(subtree)));
      if (shared > covered)
        demands.push_back({deficit - covered, shared - covered});
      if (shared < deficit)
        self(self, child, path, reverse, edge.slew, shared);
    }
  };
  if (price_route) {
    for (auto root : roots)
      account(account, root, {{}, {}}, false, entry_slew, 0.0);
  }
  const auto demand = std::accumulate(demands.begin(), demands.end(), 0.0, [](double total, const auto& arm) { return total + arm.shared_ns; });
  // If even continuous full-load service falls short, reserve the
  // intrinsic delay for unloading the previous hop. Count the larger
  // of the intrinsic and load-dependent components, not their sum.
  const bool overcommitted = demand > maximum_pad_budget * loaded_delay;
  const double intrinsic = overcommitted ? unloaded_delay(entry_slew) : 0.0;
  const double quantum = std::max(intrinsic, stage_delay - intrinsic);
  auto allocation = AllocateSharedPads(demands, quantum, maximum_pad_budget);
  if (price_route) {
    CTSLOG.info(Loc::current(), "Geometric pad allocation: root=", input.root_net->get_name(), ", demand_ns=", demand, ", full_stage_ns=", loaded_delay,
                ", service_ns=", quantum, ", maximum_slots=", maximum_pad_budget, ", planned_slots=", allocation.slots, ", covered_ns=", allocation.delay_ns,
                ", residual_ns=", allocation.uncovered_ns);
  }
  // Share an unavoidable residual across the frontier rather than
  // exhausting the slots on the first few edges. This is a scheduling
  // target only; the measured arrival limits stay unchanged.
  for (auto& arrival : earliest_goal)
    arrival -= allocation.uncovered_ns;
  const auto enqueue = [&](std::size_t parent) {
    const auto& fork = *forks[parent - first];
    for (std::size_t arm = 0; arm < fork.arms.size(); ++arm) {
      if (!fork.arms[arm].pending) {
        continue;
      }
      const auto current = window(parent, arm);
      const auto weight = nodes[fork.arms[arm].child].load.sink_weight;
      const double deficit = needs_delay(current);
      if (deficit > kClosureTolerance) {
        const double useful = std::min(deficit, headroom(current));
        // A mixed arm can expose shared slack below its fork. Price the
        // descent as an upper bound until its children enter the queue.
        const double minimum_gain = unloaded_delay(fork.delays[arm].slew);
        const double benefit = useful >= minimum_gain ? useful / std::max(1.0, std::ceil(useful / loaded_delay)) : loaded_delay;
        const double distance_from_earliest = std::min(current.min_ns[0] - initial.min_ns[0], current.min_ns[1] - initial.min_ns[1]);
        const double band = prioritize_coverage ? -std::floor(distance_from_earliest / band_ns) : std::floor(deficit / band_ns);
        const double gain = prioritize_coverage ? weight * benefit : 0.0;
        const auto priority = std::pair{band, gain};
        queue.push({priority, minimum_gain, weight, deficit, parent, arm, fork.revision});
      }
    }
  };
  const auto prepare = [&](std::size_t parent, EdgeArrivalWindow prefix, std::size_t prefix_depth, bool inverted, EdgeValues slew) {
    if (parent < first) {
      ++stats.retained_early_edges;
      return;
    }
    const auto& node = nodes[parent];
    const auto drive = trunkDrive(*node.driver, slew);
    if (!drive)
      return;
    Fork fork{prefix, prefix_depth, inverted, slew, {}, {}};
    EdgeArrivalWindow arrivals;
    fork.arms.reserve(node.children.size());
    fork.delays.reserve(node.children.size());
    for (std::size_t i = 0; i < node.children.size(); ++i) {
      const auto child = node.children[i];
      auto edge = trunkEdge(*node.driver, *drive, i, nodes[child].load);
      const auto downstream = pricing.window(child, edge.slew);
      if (!downstream)
        return;
      edge.downstream = *downstream;
      fork.arms.push_back({child});
      fork.delays.push_back(edge);
      arrivals.include(arm_window(fork, parent, edge));
    }
    if (needs_delay(arrivals) <= kClosureTolerance)
      return;
    fork.mixed = fork.arms.size() > 1U && arrivals.spread() > 2.0 * stage_delay;
    forks[parent - first] = std::move(fork);
    enqueue(parent);
  };
  for (const auto root : roots) {
    prepare(root, {{}, {}}, 0U, false, entry_slew);
  }

  const auto interpolate = [](const Point<int>& from, const Point<int>& to, double fraction) {
    return Point<int>{static_cast<int>(std::lround(std::lerp(from.get_x(), to.get_x(), fraction))),
                      static_cast<int>(std::lround(std::lerp(from.get_y(), to.get_y(), fraction)))};
  };
  while (!queue.empty()) {
    const auto [priority, minimum_gain, weight, deficit, parent, arm_index, revision] = queue.top();
    queue.pop();
    auto& fork = *forks[parent - first];
    auto& arm = fork.arms[arm_index];
    if (revision != fork.revision || !arm.pending) {
      continue;
    }
    arm.pending = false;
    const auto current = window(parent, arm_index);
    const auto child = nodes[parent].children[arm_index];
    const auto& driver = *nodes[parent].driver;
    const auto depth_used = fork.prefix_depth + 1U + nodes[child].height;
    const bool shared_arm = (prioritize_coverage || depth_cap > initial_depth) && weight >= headroom_endpoint_floor;
    // A tier may use spare depth on either side of a mixed fork while the
    // longest path remains within the independently certified depth cap.
    const auto arm_depth_cap = (prioritize_coverage || shared_arm) ? depth_cap : initial_depth;
    const double current_deficit = needs_delay(current);
    const bool can_extend = stats.inserted_pads >= stats.base_pad_budget && current_deficit > stage_delay;
    const auto budget = can_extend ? maximum_pad_budget : stats.base_pad_budget;
    const auto total_remaining = budget > stats.inserted_pads ? budget - stats.inserted_pads : 0U;
    const auto depth_room = depth_used < arm_depth_cap ? arm_depth_cap - depth_used : 0U;
    const auto room = std::min(depth_room, total_remaining);
    const double gap = headroom(current);
    if (total_remaining == 0U && !shared_arm) {
      continue;
    }
    if (gap >= minimum_gain && current_deficit > kClosureTolerance) {
      ++stats.edge_attempts;
      stats.depth_limited_edges += depth_used >= arm_depth_cap;
      auto loads = loadsOf(nodes, nodes[parent].children);
      const auto old_load = loads[arm_index];
      const auto hub = driver.output;
      const auto receiver = old_load.access_geom.point;
      const auto dbu = routing.rc().dbu_per_um;
      struct Edit
      {
        DriverChoice parent;
        std::vector<TrunkEdge> delays;
        std::vector<DriverChoice> chain;
        bool replaces_stage;
      };
      std::optional<Edit> best;
      double best_gain = minimum_gain;
      const auto available = maximum_pad_budget - stats.inserted_pads;
      std::tuple<double, double, double> best_price{};
      const auto retain = [&](std::vector<DriverChoice> chain, bool replaces_stage = false) {
        loads[arm_index] = chain.back().load;
        std::vector<TrunkEdge> delays;
        auto choice = placement.repositionRobustAt(driver, loads, hub);
        if (choice && choice->output == hub && choice->placement.origin == driver.placement.origin
            && choice->placement.orientation == driver.placement.orientation) {
          const auto& old = driver.load;
          // The already priced upstream edge keeps the same input pin and
          // its certified slew contract.
          const auto accepts_old_slew = [&](std::size_t edge) {
            return choice->load.electrical.slew_ns[edge].value_or(choice->load.slew_limit_ns) >= old.electrical.slew_ns[edge].value_or(old.slew_limit_ns);
          };
          bool safe = accepts_old_slew(0U) && accepts_old_slew(1U);
          const auto drive = trunkDrive(*choice, fork.slew);
          safe &= drive.has_value();
          delays.reserve(loads.size());
          for (std::size_t i = 0; safe && i < loads.size(); ++i) {
            auto signal = trunkEdge(*choice, *drive, i, loads[i]);
            auto tail = nodes[parent].children[i];
            auto slew = signal.slew;
            EdgeArrivalWindow added{{}, {}};
            // Pad choices are constructed from the load back toward the
            // fork. Price them in electrical order from the fork outward.
            if (i == arm_index) {
              if (replaces_stage)
                tail = nodes[child].children.front();
              for (auto j = chain.size(); j > 0; --j) {
                const auto& pad = chain[j - 1U];
                const auto pad_drive = trunkDrive(pad, slew);
                if (!pad_drive) {
                  safe = false;
                  break;
                }
                const auto& receiver_load = j == 1U ? nodes[tail].load : chain[j - 2U].load;
                const auto hop = trunkEdge(pad, *pad_drive, 0U, receiver_load);
                added = added.followedBy(hop.delay);
                slew = hop.slew;
              }
            }
            if (!safe)
              break;
            const auto downstream = pricing.window(tail, slew);
            if (!downstream) {
              safe = false;
              break;
            }
            signal.downstream = added.followedBy(*downstream);
            delays.push_back(signal);
            const auto revised = arm_window(fork, parent, signal);
            for (std::size_t edge = 0U; edge < revised.max_ns.size(); ++edge) {
              const double limit = (shared_arm || prioritize_coverage) ? latest_limit[edge] : initial.max_ns[edge];
              // A pad can unload a sibling of a recovered path. Reject
              // that local edit before it widens the retained tree's
              // arrival window and discards the entire spatial closure.
              if (recovered_pair)
                safe &= limit - revised.min_ns[edge] <= initial.spread() + kClosureTolerance;
              safe &= revised.max_ns[edge] <= limit + kClosureTolerance
                      && (!fork.arms[i].descended || delays[i].delay.max_ns[edge] <= fork.delays[i].delay.max_ns[edge] + kClosureTolerance);
            }
          }
          if (!safe) {
            loads[arm_index] = old_load;
            return;
          }
          const auto revised = arm_window(fork, parent, delays[arm_index]);
          const double useful_gain = current_deficit - std::max(0.0, needs_delay(revised));
          const auto cost = replaces_stage ? 0U : chain.size();
          const bool extension = cost > 0U && stats.inserted_pads + cost > stats.base_pad_budget;
          // A pad on the original leg can unload the parent. Its net
          // benefit can be smaller than one unloaded cell delay. Price
          // that measured gain and retain the shared extension guard.
          // The extra pad allowance pays for shared prefixes. Do not
          // exhaust it on separate terminal arms after the base budget.
          const bool pays_for_stages = !extension || (useful_gain * weight >= stage_delay * cost && (!price_route || shared_arm));
          const auto better = [&]() {
            if (price_route && replaces_stage)
              return useful_gain > best_gain + kClosureTolerance;
            if (!price_route)
              return (!prioritize_coverage || useful_gain >= minimum_gain * cost) && useful_gain > best_gain + kClosureTolerance;
            if (useful_gain <= kClosureTolerance || (overcommitted && useful_gain < minimum_gain * cost))
              return false;
            // Cover both the path and the shared stage budget.
            // Among adequate chains minimize actual extra route per ns,
            // then area per ns. Charge the changed fork exactly once.
            double extra = choice->route.wirelength_um - driver.route.wirelength_um;
            double area = 0.0;
            for (const auto& pad : chain) {
              extra += pad.route.wirelength_um;
              area += pad.master->driver.liberty.area_um2;
            }
            const double required = std::min(gap, current_deficit);
            const double rate = allocation.rate(available, required, depth_room);
            const double shortfall = std::max(0.0, std::min(required, rate * cost) - useful_gain) / cost;
            const auto price = std::tuple{shortfall, std::max(0.0, extra) / useful_gain, area / useful_gain};
            if (best && price >= best_price)
              return false;
            best_price = price;
            return true;
          };
          if (pays_for_stages && better()) {
            choice->load.slew_limit_ns = old.slew_limit_ns;
            choice->load.electrical.slew_ns = old.electrical.slew_ns;
            best_gain = useful_gain;
            best = Edit{std::move(*choice), std::move(delays), std::move(chain), replaces_stage};
          }
        }
        loads[arm_index] = old_load;
      };
      const auto place_pad
          = [&](const ClockLoad& load, const Point<int>& target, const MasterTiming* master, std::span<const DriverChoice> chain, std::size_t replace) {
              auto choice = placement.selectRepeaterAt(load, target, std::numeric_limits<double>::infinity(), SingleLoadFallback::kDisallow, master);
              if (choice && (!withinBalancingLimits(*choice, load, input.max_slew_ns) || !free_site(*choice, replace, chain))) {
                choice.reset();
              }
              return choice;
            };
      if (room > 0U) {
        for (const auto& workpoint : workpoints) {
          const double useful_gap = (large || nested_region) ? std::min(gap, current_deficit + 0.5 * workpoint.delay_ns) : gap;
          const bool depth_limited = depth_room <= total_remaining && room * workpoint.delay_ns < useful_gap;
          // The depth budget is shared by rise and fall. Even a small
          // frontier can need a loaded hop when its spare stages are exhausted.
          const bool seek_more_delay = depth_limited;
          const auto count = static_cast<std::size_t>(std::min(static_cast<double>(room), std::max(1.0, std::floor(useful_gap / workpoint.delay_ns))));
          const auto try_anchors = [&](std::span<const Point<int>> anchors) {
            std::vector<DriverChoice> chain;
            chain.reserve(anchors.size());
            for (const auto& target : anchors | std::views::reverse) {
              const auto& load = chain.empty() ? old_load : chain.back().load;
              auto pad = place_pad(load, target, workpoint.master, chain, base_size + stats.pad_budget);
              for (const double fraction : {0.75, 0.5}) {
                if (pad) {
                  break;
                }
                const auto shorter = interpolate(load.access_geom.point, target, fraction);
                if (shorter != target) {
                  pad = place_pad(load, shorter, workpoint.master, chain, base_size + stats.pad_budget);
                }
              }
              if (!pad) {
                return;
              }
              chain.push_back(std::move(*pad));
            }
            retain(std::move(chain));
          };
          // Check the straight path before pricing off-leg capacitance.
          const double rate = allocation.rate(available, useful_gap, depth_room);
          const double partial = workpoint.delay_ns > minimum_gain ? std::clamp((rate - minimum_gain) / (workpoint.delay_ns - minimum_gain), 0.0, 1.0) : 1.0;
          const double reach = workpoint.wirelength_um * dbu;
          for (auto stages = count; stages > 0U;) {
            for (const double direction : price_route ? std::array{0.0, partial, -partial, 1.0, -1.0} : std::array{1.0, -1.0, 0.5, -0.5, 0.0}) {
              auto anchors = BalancingAnchors(hub, receiver, stages, reach, direction);
              try_anchors(anchors);
              if (!best) {
                // Keep the first new load on the existing leg when a
                // lateral entry would add load to the late sibling.
                anchors.front() = interpolate(hub, receiver, 0.25);
                try_anchors(anchors);
              }
              if (best_gain >= current_deficit - kClosureTolerance || best_gain + minimum_gain >= gap) {
                break;
              }
            }
            const bool needs_loaded_chain = (shared_arm || seek_more_delay) && best_gain + minimum_gain < useful_gap;
            if ((!best || needs_loaded_chain) && stages >= (seek_more_delay ? 2U : 4U) && ManhattanDbu(hub, receiver) < 2.0 * reach) {
              for (const auto& [x, y] : {std::pair{1, 0}, std::pair{-1, 0}, std::pair{0, 1}, std::pair{0, -1}}) {
                try_anchors(foldedBalancingAnchors(hub, receiver, stages, reach, x, y));
                if (best && (!(shared_arm || seek_more_delay) || best_gain + minimum_gain >= useful_gap)) {
                  break;
                }
              }
            }
            if (best) {
              break;
            }
            stages = stages == count && count > 2U ? stages - 1U : stages / 2U;
          }
          if (best && (!seek_more_delay || best_gain + minimum_gain >= useful_gap)) {
            break;
          }
        }
        if (workpoints.empty()) {
          const int step = std::max(1, 2 * std::max(driver.placement.geometry.width_dbu, driver.placement.geometry.height_dbu));
          for (const auto& target : {interpolate(hub, receiver, 0.5), Point<int>{hub.get_x() - step, hub.get_y()}, Point<int>{hub.get_x() + step, hub.get_y()},
                                     Point<int>{hub.get_x(), hub.get_y() - step}, Point<int>{hub.get_x(), hub.get_y() + step}}) {
            if (auto pad = place_pad(old_load, target, nullptr, {}, base_size + stats.pad_budget)) {
              retain({std::move(*pad)});
            }
            if (best) {
              break;
            }
          }
        }
      }
      if (!best && child >= first && nodes[child].children.size() == 1U && nodes[child].driver->master->driver.liberty.timing_arc.positive_unate) {
        const auto& next = nodes[nodes[child].children.front()].load;
        const auto& original = *nodes[child].driver;
        for (const auto& workpoint : workpoints) {
          if (workpoint.master->driver.liberty.area_um2 > original.master->driver.liberty.area_um2) {
            continue;
          }
          const auto reach = workpoint.wirelength_um * dbu;
          if (auto stage = place_pad(next, original.output, workpoint.master, {}, child)) {
            retain({std::move(*stage)}, true);
          }
          for (const double direction : {1.0, -1.0}) {
            const auto anchors = BalancingAnchors(hub, next.access_geom.point, 1U, reach, direction);
            if (auto stage = place_pad(next, anchors.front(), workpoint.master, {}, child)) {
              retain({std::move(*stage)}, true);
            }
          }
          if (best) {
            break;
          }
        }
      }
      if (best) {
        if (best->replaces_stage) {
          auto& node = nodes[child];
          occupied.remove({trunkBox(*node.load.access_geom.cell_footprint), child});
          node.driver = std::move(best->chain.front());
          node.load = node.driver->load;
          occupied.insert({trunkBox(*node.load.access_geom.cell_footprint), child});
          ++stats.reloaded_stages;
        } else {
          auto top = child;
          for (auto& pad : best->chain) {
            PlacedCluster stage{{0U}, std::move(pad)};
            top = appendCluster(nodes, stage, std::span(&top, 1U));
            nodes[top].origin = TrunkOrigin::kPadding;
            occupied.insert({trunkBox(*nodes[top].load.access_geom.cell_footprint), top});
          }
          arm.pads += best->chain.size();
          nodes[parent].children[arm_index] = top;
          stats.inserted_pads += best->chain.size();
          stats.pad_budget = std::max(stats.base_pad_budget, stats.inserted_pads);
          stats.extended_pads = stats.pad_budget - stats.base_pad_budget;
          if (fork.mixed) {
            stats.mixed_fork_padded_endpoints = std::max(stats.mixed_fork_padded_endpoints, weight);
          }
          if (stats.first_padded_endpoints == 0U) {
            stats.first_padded_endpoints = weight;
          }
          stats.max_padded_endpoints = std::max(stats.max_padded_endpoints, weight);
        }
        allocation.delay_ns = std::max(0.0, allocation.delay_ns - best_gain);
        nodes[parent].driver = std::move(best->parent);
        nodes[parent].load = nodes[parent].driver->load;
        pricing.changed(parent, child, nodes[parent].children[arm_index]);
        fork.delays = std::move(best->delays);
        const auto revised = window(parent, arm_index);
        // A shortened chain can leave usable slack on a shared edge.
        // Give that remaining slack a new priority before entering its arms.
        const bool extension_available
            = stats.inserted_pads >= stats.base_pad_budget && stats.inserted_pads < maximum_pad_budget && needs_delay(revised) > stage_delay;
        const bool can_continue = best->replaces_stage ? shared_arm : best->chain.size() < room || (extension_available && best->chain.size() < depth_room);
        if (can_continue && needs_delay(revised) > minimum_gain && headroom(revised) >= minimum_gain) {
          arm.pending = true;
          ++stats.requeued_edges;
        }
        ++fork.revision;
        enqueue(parent);
      } else if (room > 0U) {
        ++stats.rejected_pad_edges;
      }
    }
    if (!arm.pending && needs_delay(window(parent, arm_index)) > kClosureTolerance) {
      arm.descended = true;
      if (gap < minimum_gain && arm.child >= first) {
        ++stats.mixed_forks;
        stats.mixed_descents_before_padding += static_cast<std::size_t>(stats.inserted_pads == 0U);
      }
      const bool inverted = fork.inverted != nodes[parent].driver->master->driver.liberty.timing_arc.negative_unate;
      const auto& edge = fork.delays[arm_index];
      auto prefix = fork.prefix.followedBy(edge.delay, fork.inverted);
      auto slew = edge.slew;
      for (auto top = nodes[parent].children[arm_index]; top != arm.child; top = nodes[top].children.front()) {
        const auto& pad = *nodes[top].driver;
        const auto drive = trunkDrive(pad, slew);
        if (!drive)
          return false;
        const auto hop = trunkEdge(pad, *drive, 0U, nodes[nodes[top].children.front()].load);
        prefix = prefix.followedBy(hop.delay, inverted);
        slew = hop.slew;
      }
      prepare(arm.child, prefix, fork.prefix_depth + 1U + arm.pads, inverted, slew);
    }
  }

  // Rejected trials may have populated descendant caches for a
  // different waveform. Publish one coherent pass on the retained tree.
  pricing.invalidate();
  const auto updated = limit_window();
  if (!updated)
    return false;
  const auto& final = *updated;
  // Publish only to the trial suffix. The prefix is shared by competing
  // frontiers and must retain its original loads and windows.
  const auto refresh = [&](auto&& self, std::size_t id) -> void {
    if (id < first)
      return;
    auto& node = nodes[id];
    for (const auto child : node.children)
      self(self, child);
    const auto arrival = pricing.arrival(id);
    node.load.arrival_min_ns = std::ranges::min(arrival.min_ns);
    node.load.arrival_max_ns = std::ranges::max(arrival.max_ns);
    node.load.late_arrivals = arrival;
    node.driver->load = node.load;
    node.height = parentHeight(nodes, node.children);
  };
  for (const auto root : roots)
    refresh(refresh, root);
  stats.final_skew_ns = final.spread();
  stats.final_latest_ns = std::ranges::max(final.max_ns);
  stats.final_depth = depth();
  return stats.final_depth <= depth_cap && final.max_ns[0] <= latest_limit[0] + kClosureTolerance && final.max_ns[1] <= latest_limit[1] + kClosureTolerance
         && final.spread() <= initial.spread() + kClosureTolerance;
}

auto BalanceGeometricTrunk(const ClusterSynthInput& input, const RouteEstimator& routing, const DriverPlacement& placement, const StageTimingModel& timing,
                           std::vector<ClusterNode>& nodes, std::size_t first, const LoadGroup& roots, std::size_t frontier_size, RootClosureCache& cache,
                           GeometricTrunkStats& stats, std::size_t max_depth_cap) -> bool
{
  return balanceGeometricTrunk(input, routing, placement, timing, nodes, first, roots, frontier_size, cache, stats, max_depth_cap, false);
}

auto BuildGeometricTrunk(const ClusterSynthInput& input, const RouteEstimator& routing, const DriverPlacement& placement, const StageTimingModel& timing,
                         std::vector<ClusterNode>& nodes, const LoadGroup& frontier, RootClosureCache& cache, GeometricTiming objective,
                         GeometricTrunkStats* output_stats, std::size_t max_depth_cap) -> std::optional<LoadGroup>
{
  if (frontier.size() <= 1U) {
    return frontier;
  }
  if (input.max_fanout < 2U) {
    return std::nullopt;
  }
  const auto before = nodes.size();
  const bool balance = objective != GeometricTiming::kShortestRoute;
  const bool depth_neutral = objective == GeometricTiming::kDepthNeutral;
  const bool projected_cohorts = objective == GeometricTiming::kProjectedCohorts;
  const bool shift_hubs
      = depth_neutral || projected_cohorts || objective == GeometricTiming::kArrivalBalanced || objective == GeometricTiming::kCompactShiftedHubs;
  const bool compact = objective == GeometricTiming::kCompactArrivalBalanced || objective == GeometricTiming::kCompactShiftedHubs;
  const auto arrival = [&](std::size_t id) { return nodes[id].load.arrival_max_ns; };
  const auto initial_arrivals = std::ranges::minmax_element(frontier, {}, arrival);
  cache.geometric_trunk = true;
  // Planned spatial arms have a fixed destination. When a junction is
  // still free to slide, a shorter step can leave more wire to share.
  const bool spatial = objective == GeometricTiming::kSpatialCorridor || objective == GeometricTiming::kSpatialUnsplit;
  if (spatial)
    cache.corridor_snap_dbu = siteSnapDbu(input);
  const auto dbu = routing.rc().dbu_per_um;
  const double hop_dbu = cache.reach(cache.max_driver_wire_um) * dbu;
  const double cap_per_um = routing.minFullTrackCapPerUm();
  const auto point = [&](auto id) { return nodes[id].load.access_geom.point; };
  const auto longest_feeder_dbu = std::ranges::max(frontier | std::views::transform([&](auto id) { return ManhattanDbu(input.source.point, point(id)); }));
  const auto hop_floor_dbu = std::max(hop_dbu, input.minimum_route_pitch_dbu);
  const auto through_stages = static_cast<std::size_t>(std::ceil(longest_feeder_dbu / hop_floor_dbu));
  const auto deepest = std::ranges::max(frontier | std::views::transform([&](auto id) { return nodes[id].height; }));
  // A binary rectilinear junction has two arms and one feeder. The
  // compact alternative shares one pad across a full fanout, while a
  // pairwise merge may need one per fork. Charge the path budget once
  // per incident leg at the junction.
  constexpr std::size_t junction_legs = kMinBranchFanout + 1U;
  const auto fork_load = compact ? input.max_fanout : kMinBranchFanout;
  const auto forks = 1U + (frontier.size() - 1U) / fork_load;
  const auto path_budget = junction_legs * std::max(through_stages, deepest);
  const auto pad_budget = std::max(forks, compact ? junction_legs * deepest : path_budget);
  GeometricTrunkStats stats;
  struct ShiftTrials
  {
    std::size_t depth_blocked = 0U;
    std::size_t wire_blocked = 0U;
    std::size_t insufficient_gain = 0U;
    double max_split_offset_um = 0.0;
  } shifts;
  const auto interpolate = [](const Point<int>& from, const Point<int>& to, double fraction) {
    return Point<int>{static_cast<int>(std::lround(std::lerp(from.get_x(), to.get_x(), fraction))),
                      static_cast<int>(std::lround(std::lerp(from.get_y(), to.get_y(), fraction)))};
  };
  const double resolution = std::max(input.target_skew_ns, 2.0 * timing.stageDelay());
  const double input_spread = arrival(*initial_arrivals.max) - arrival(*initial_arrivals.min);
  // Split distinct arrival bands. Finer divisions on a wide arrival
  // envelope cost merge stages and can leave less depth for the shared arms.
  const double minimum_band = 2.0 * resolution;
  const auto bands = std::max<std::size_t>(1U, std::bit_width(frontier.size()));
  // With no additional padding depth, permit an arrival split wherever
  // the separation exceeds the skew resolvable by the two legs of a
  // binary reduction. Each leg has ceil(log2(N)) merge opportunities.
  const auto merge_levels = std::bit_width(frontier.size() - 1U);
  const double leg_delay = static_cast<double>(merge_levels) * timing.stageDelay();
  const double cohort_threshold
      = std::max(minimum_band, depth_neutral ? std::max(input.target_skew_ns, leg_delay + leg_delay) : input_spread / static_cast<double>(bands));
  const bool coarse_bands = !depth_neutral && input_spread > static_cast<double>(bands) * minimum_band;
  const unsigned arrival_levels = coarse_bands ? static_cast<unsigned>(std::bit_width(bands - 1U)) : std::numeric_limits<unsigned>::max();
  // Equal local sink windows can still be many buffered stages apart.
  // Account for the common source leg only at the handoff to regional
  // clustering. Intrinsically distinct domains retain their own bands.
  const bool source_flight = objective == GeometricTiming::kSpatialCorridor && input.source.preserved_cell && input_spread <= cohort_threshold;
  const auto band_arrival = [&](auto id) {
    const double leg_um = source_flight ? ManhattanDbu(input.source.point, point(id)) / dbu : 0.0;
    return arrival(id) + leg_um * timing.bufferedDelayPerUm();
  };
  auto rows = input.occupied_placement ? input.occupied_placement : input.prepared_placement;
  if (spatial && !rows && !input.placementEnvironment().rows.empty())
    rows = LocalLegalization::prepareCellEnvironment(input.placementEnvironment());
  const bool independent = spatial && input.source.default_port_cap_budget && std::ranges::all_of(input.loads, [](const auto& load) {
                             return load.kind == LoadKind::kSinkFF || load.kind == LoadKind::kSinkMacro;
                           });
  std::size_t rejected_sites = 0U;
  bool reported_pair = false;
  std::size_t retreats = 0U;
  std::size_t short_relays = 0U;
  std::size_t ordinary_pairs = 0U;
  LoadGroup separate_arms;
  struct PairTrial
  {
    ClusterNode direct;
    CorridorRejection rejection;
  };
  std::size_t slew_rejections = 0U;
  std::size_t leaf_cap_rejections = 0U;
  std::size_t recertified_forks = 0U;
  const auto certify_fork = [&](std::size_t id, CorridorRejection& rejection) {
    auto& fork = nodes[id];
    if (fitsCorridorSites(routing, rows, nodes, fork, independent, input.max_slew_ns, &rejection))
      return true;
    if (!(rejection.slew_ns > rejection.limit_ns)) {
      if (rejection.leaf_cap)
        ++leaf_cap_rejections;
      return false;
    }
    ++slew_rejections;
    // Preserve a feasible multiway attachment if another same-phase
    // driver can meet the delivered transition at this anchor. Replan
    // its footprint and both incident levels before publishing its pin.
    const auto pins = loadsOf(nodes, fork.children);
    std::optional<DriverChoice> best;
    for (const auto& master : timing.masters()) {
      if (&master == fork.driver->master || (best && master.driver.liberty.area_um2 >= best->master->driver.liberty.area_um2))
        continue;
      auto driver = placement.recertifyAt(*fork.driver, master, pins);
      if (!driver)
        continue;
      ClusterNode trial{driver->load, fork.children, std::move(driver), fork.height, fork.origin};
      if (fitsCorridorSites(routing, rows, nodes, trial, independent, input.max_slew_ns))
        best = std::move(trial.driver);
    }
    if (!best)
      return false;
    fork.load = best->load;
    fork.driver = std::move(best);
    ++recertified_forks;
    return true;
  };
  const auto join = [&](std::span<const std::size_t> children, const Point<int>& anchor, Polarity phase, const Point<int>& upstream,
                        std::optional<PairTrial>* retry = nullptr, bool keep_cohorts = false) -> std::optional<std::size_t> {
    auto loads = loadsOf(nodes, children);
    auto driver = placement.selectRobustAt(loads, phase, anchor);
    if (!driver) {
      return std::nullopt;
    }

    LoadGroup arms(children.begin(), children.end());
    const auto indices = std::views::iota(std::size_t{0}, arms.size());
    const double latest_limit = driver->load.arrival_max_ns + std::max(input.target_skew_ns, skew(driver->load)) + kClosureTolerance;
    // A hub adjustment within a single routing hop must not spend more
    // latency than a single characterized repeater in the depth-neutral tree.
    const double hop_limit = driver->load.arrival_max_ns + timing.stageDelay() + kClosureTolerance;
    std::vector<ArrivalWindow> delays;
    const auto latest = [&](std::size_t arm) { return loads[arm].arrival_max_ns + delays[arm].max_ns; };
    if (shift_hubs && skew(driver->load) > resolution) {
      delays = placement.routedStageDelays(*driver, loads);
    }
    if (!delays.empty()) {
      const auto critical = point(arms[*std::ranges::max_element(indices, {}, latest)]);
      const auto feed_length = [&](const Point<int>& hub) { return ManhattanDbu(upstream, hub) + ManhattanDbu(hub, critical); };
      const double feed_limit = std::ceil(feed_length(driver->output) / hop_floor_dbu) * hop_floor_dbu;
      // Evaluate the routed merge after snapping along the critical arm.
      const auto original = driver->output;
      for (const double fraction : {0.25, 0.5, 0.75, 1.0}) {
        const auto target = interpolate(original, critical, fraction);
        if (target == original || feed_length(target) > feed_limit) {
          continue;
        }
        auto candidate = placement.repositionRobustAt(*driver, loads, target);
        if (candidate && (!depth_neutral || candidate->load.arrival_max_ns <= hop_limit)
            && candidate->load.arrival_max_ns + std::max(input.target_skew_ns, skew(candidate->load)) <= latest_limit
            && skew(candidate->load) < skew(driver->load) - kClosureTolerance && feed_length(candidate->output) <= feed_limit
            && candidate->route.wirelength_um <= driver->route.wirelength_um + hop_floor_dbu / dbu) {
          driver = std::move(candidate);
        }
      }
      stats.shifted_hubs += driver->output != original;
    }
    LoadGroup members(arms.size());
    std::iota(members.begin(), members.end(), 0U);
    PlacedCluster cluster{std::move(members), std::move(driver)};
    const auto hub = appendCluster(nodes, cluster, arms);
    if (spatial) {
      CorridorRejection rejection;
      if (!certify_fork(hub, rejection)) {
        if (arms.size() == kMinBranchFanout && !reported_pair) {
          reported_pair = true;
          CTSLOG.info(Loc::current(), "Spatial first pair rejection: root=", input.root_net->get_name(), ", left=", arms[0], ", right=", arms[1],
                      ", reason=", rejection.reason, ", child=", rejection.child ? std::to_string(*rejection.child) : "none", ", anchor_dbu=[", anchor.get_x(),
                      ",", anchor.get_y(), "], site_dbu=[", rejection.site.get_x(), ",", rejection.site.get_y(), "], required_pf=", rejection.load_pf,
                      ", limit_pf=", rejection.cap_pf, ", slew_ns=", rejection.slew_ns, ", limit_ns=", rejection.limit_ns);
        }
        ++rejected_sites;
        if (retry && !*retry) {
          nodes[hub].origin = TrunkOrigin::kJunction;
          retry->emplace(PairTrial{std::move(nodes[hub]), rejection});
        }
        nodes.pop_back();
        return std::nullopt;
      }
      // Keep the independent queue roots intact at a band boundary.
      // Flattening either one here would mix its terminals back in.
      if (!keep_cohorts) {
        auto original = nodes[hub];
        if (AbsorbBuiltChildren(placement, nodes, hub, input.max_fanout, input.target_skew_ns)
            && !fitsCorridorSites(routing, rows, nodes, nodes[hub], independent, input.max_slew_ns)) {
          ++rejected_sites;
          nodes[hub] = std::move(original);
        }
      }
    } else {
      AbsorbBuiltChildren(placement, nodes, hub, input.max_fanout, input.target_skew_ns);
    }
    nodes[hub].origin = TrunkOrigin::kJunction;
    return hub;
  };

  // A binary fork may need a different topology when the nearest free
  // row lies outside the two-receiver reach. Isolate the loaded arm,
  // then certify both nets in a single, temporary placement.
  const auto relieve_pair = [&](const std::array<std::size_t, 2>& arms, Polarity phase, const PairTrial& trial) -> std::optional<std::size_t> {
    const auto& failure = trial.rejection;
    const auto target = failure.child || failure.reason == "placement" ? trial.direct.driver->output : failure.site;
    const auto burden = [&](auto id) {
      const auto& load = nodes[id].load;
      return load.pin_cap_pf + routing.fullTrackExtensionCapPf(ManhattanDbu(point(id), target));
    };
    const auto first
        = failure.child ? static_cast<std::size_t>(arms.back() == *failure.child) : static_cast<std::size_t>(burden(arms.back()) > burden(arms.front()));
    const auto cap = trial.direct.driver->master->hard_cap_pf;
    const auto at_sites = [&](const auto& occupied) {
      return DriverPlacement(timing, routing, input.placementEnvironment(), input.source.point, input.max_slew_ns, input.source.pin_layers,
                             DriverPlacement::TrunkAnchors::kSourceFacing, occupied, placement.exteriorPull(), independent);
    };
    // Reserve actual row sites in a private overlay. The other arm and
    // the junction must be certified against those same output pins.
    const auto base = nodes.size();
    for (const bool split_both : {false, true}) {
      for (const auto leg : {first, 1U - first}) {
        const auto child = arms[leg];
        for (const auto& anchor : {target, midpoint(point(child), target)}) {
          auto occupied = rows;
          auto pair = arms;
          const auto isolate = [&](std::size_t index, const Point<int>& desired) {
            const auto terminal = arms[index];
            auto relay = at_sites(occupied).selectRepeaterAt(nodes[terminal].load, desired, cap);
            if (!relay)
              return false;
            occupied = LocalLegalization::reserveCellPlacements(occupied, std::span(&relay->placement, 1U));
            PlacedCluster segment{{0U}, std::move(relay)};
            pair[index] = appendCluster(nodes, segment, std::span(&terminal, 1U));
            nodes[pair[index]].origin = TrunkOrigin::kRepeater;
            return true;
          };
          if (!isolate(leg, anchor))
            continue;
          if (!split_both || isolate(1U - leg, target)) {
            auto driver = at_sites(occupied).selectAt(loadsOf(nodes, pair), phase, target, true);
            if (driver) {
              PlacedCluster fork{{0U, 1U}, std::move(driver)};
              const auto id = appendCluster(nodes, fork, pair);
              nodes[id].origin = TrunkOrigin::kJunction;
              if (fitsCorridorSites(routing, rows, nodes, nodes[id], independent, input.max_slew_ns, nullptr, base)) {
                short_relays += id - base;
                return id;
              }
            }
          }
          nodes.resize(base);
        }
      }
    }
    return std::nullopt;
  };

  // With no robust fork even at the unoccupied anchors, reuse the
  // ordinary two-arm closure on this pair alone. Its rollback boundary
  // is the end of the already completed spatial forest.
  const auto close_pair = [&](const std::array<std::size_t, 2>& arms, Polarity phase) -> std::optional<std::size_t> {
    LoadGroup pair{arms[0], arms[1]};
    const auto select = [&](const LoadGroup& pins, Polarity polarity) { return placement.selectMerge(loadsOf(nodes, pins), polarity); };
    const auto append = [&](LoadGroup pins, DriverChoice driver) {
      const auto id = nodes.size();
      const auto height = parentHeight(nodes, pins);
      const auto origin = pins.size() == 1U ? TrunkOrigin::kRepeater : TrunkOrigin::kJunction;
      nodes.push_back({driver.load, std::move(pins), std::move(driver), height, origin});
      return id;
    };
    if (auto driver = select(pair, phase))
      return append(pair, std::move(*driver));
    if (convergeEntrancePair(input, routing, placement, timing, nodes, cache, pair, select, append))
      return pair.front();
    return std::nullopt;
  };

  const auto route_arms = [&](std::array<std::size_t, 2> arms, Polarity phase, const Point<int>& upstream, const Point<int>& hub,
                              const Point<int>& alternate_hub, bool keep_cohorts = false) -> std::optional<std::size_t> {
    const auto span_dbu = ManhattanDbu(point(arms.front()), point(arms.back()));
    const double progress_floor = std::max(hop_dbu / 8.0, input.minimum_route_pitch_dbu);
    const auto max_hops = static_cast<std::size_t>(std::ceil(span_dbu / progress_floor)) + arms.size();
    for (std::size_t hop = 0; hop <= max_hops; ++hop) {
      const auto left = point(arms[0]);
      const auto right = point(arms[1]);
      const double remaining_um = ManhattanDbu(left, right) / dbu;
      if (remaining_um <= cache.max_pair_span_um && remaining_um * cap_per_um < cache.max_pair_hard_cap_pf) {
        std::optional<PairTrial> retry;
        if (auto merged = join(arms, hub, phase, upstream, &retry, keep_cohorts)) {
          return merged;
        }
        const auto local_center = interpolate(left, right, 0.5);
        for (const auto& anchor : {alternate_hub, local_center, left, right}) {
          if (anchor != hub) {
            if (auto merged = join(arms, anchor, phase, upstream, &retry, keep_cohorts)) {
              if (retry)
                ++retreats;
              return merged;
            }
          }
        }
        if (retry) {
          ++retreats;
          if (const auto relieved = relieve_pair(arms, phase, *retry)) {
            return relieved;
          }
          // Only the speculative neighborhood failed. Keep the certified
          // two-pin driver for the ordinary joint site allocator. Never
          // publish an unchecked multiway flattening through this path.
          ++ordinary_pairs;
          nodes.push_back(std::move(retry->direct));
          return nodes.size() - 1U;
        }
      }
      std::array targets{hub, alternate_hub};
      const auto longer = ManhattanDbu(left, hub) >= ManhattanDbu(right, hub) ? 0U : 1U;
      bool advanced = false;
      for (const auto& target : targets) {
        for (const auto arm : {longer, 1U - longer}) {
          auto& child = arms[arm];
          if (ManhattanDbu(point(child), target) < input.minimum_route_pitch_dbu) {
            continue;
          }
          auto driver = AdvanceIsolatedLoad(input, routing, placement, timing, nodes[child].load, target, true, {}, &cache);
          if (!driver) {
            continue;
          }
          PlacedCluster segment{{0U}, std::move(driver)};
          child = appendCluster(nodes, segment, std::span(&child, 1U));
          nodes[child].origin = TrunkOrigin::kRepeater;
          advanced = true;
          break;
        }
        if (advanced) {
          break;
        }
      }
      if (!advanced) {
        break;
      }
    }
    return std::nullopt;
  };

  // Queue roots need the same local rollback as an internal spatial
  // fork. Failure on one long connection cannot discard other queues.
  const auto spatial_fork = [&](const std::array<std::size_t, 2>& arms, Polarity phase, const Point<int>& upstream, const Point<int>& hub,
                                const Point<int>& alternate, bool keep_cohorts) {
    const auto a = point(arms.front());
    const auto b = point(arms.back());
    const auto base = nodes.size();
    auto fork = route_arms(arms, phase, upstream, hub, alternate, keep_cohorts);
    if (!fork) {
      nodes.resize(base);
      if (ordinary_pairs == 0U) {
        CTSLOG.info(Loc::current(), "Spatial pair fallback: root=", input.root_net->get_name(), ", left=", arms[0], ", right=", arms[1],
                    ", reason=advance_exhausted, span_um=", ManhattanDbu(a, b) / dbu);
      }
      ++ordinary_pairs;
      fork = close_pair(arms, phase);
    }
    if (fork) {
      return *fork;
    }
    // Both arms are valid trees. Continue the longer source leg
    // through the planned corridor and hand the other to root closure.
    const auto farther = ManhattanDbu(input.source.point, a) >= ManhattanDbu(input.source.point, b) ? 0U : 1U;
    separate_arms.push_back(arms[1U - farther]);
    return arms[farther];
  };

  std::ostringstream queue_sizes;
  const auto regional_roots = [&](std::span<const std::size_t> cohort, Polarity phase) {
    if (queue_sizes.tellp() > 0)
      queue_sizes << '+';
    queue_sizes << cohort.size();
    const auto plan = planCorridors(nodes, cohort, input, cache, cap_per_um / dbu, hop_floor_dbu, timing.stageDelay());
    LoadGroup regions;
    for (std::size_t i = 0; i < plan.size(); ++i)
      if (plan[i].active)
        regions.push_back(i);
    // Top-down try the entire local neighborhood whenever the physical
    // lower bound permits. Only split it if the actual routed hub fails.
    LoadGroup mapped(plan.size());
    std::ranges::copy(cohort, mapped.begin());
    LoadGroup pending = regions;
    LoadGroup forks_to_route;
    LoadGroup local;
    while (!pending.empty()) {
      const auto id = pending.back();
      pending.pop_back();
      if (id < cohort.size())
        continue;
      const auto& group = plan[id];
      if (group.local) {
        local.assign(group.arms.begin(), group.arms.end());
        for (std::size_t i = 0; i < local.size(); ++i) {
          while (local[i] >= cohort.size()) {
            const auto [left, right] = plan[local[i]].arms;
            local[i] = left;
            local.push_back(right);
          }
          local[i] = cohort[local[i]];
        }
        if (auto hub = join(local, group.anchor, phase, group.anchor)) {
          mapped[id] = *hub;
          continue;
        }
      }
      pending.insert(pending.end(), group.arms.begin(), group.arms.end());
      forks_to_route.push_back(id);
    }
    for (auto id : forks_to_route | std::views::reverse) {
      const auto& group = plan[id];
      std::array arms{mapped[group.arms[0]], mapped[group.arms[1]]};
      const auto a = point(arms.front());
      const auto b = point(arms.back());
      const auto hub = RectilinearJunction(group.anchor, a, b);
      mapped[id] = spatial_fork(arms, phase, group.anchor, hub, midpoint(a, b), false);
    }
    // Hand the actual placed nodes to build(), with their downstream
    // windows, receiver capacitance and polarity. No independent feeders.
    std::size_t largest = 0U, deepest_region = 0U;
    double widest = 0.0, longest = 0.0;
    for (auto& id : regions) {
      const auto& group = plan[id];
      largest = std::max(largest, group.terminals);
      widest = std::max(widest, ManhattanDbu(group.bounds.get_lower_left(), group.bounds.get_upper_right()) / dbu);
      id = mapped[id];
      deepest_region = std::max(deepest_region, nodes[id].height);
      longest = std::max(longest, ManhattanDbu(point(id), input.source.point) / dbu);
    }
    CTSLOG.info(Loc::current(), "Spatial queue: root=", input.root_net->get_name(), ", terminals=", cohort.size(), ", regions=", regions.size(),
                ", largest_region=", largest, ", max_span_um=", widest, ", max_source_um=", longest, ", depth=", deepest_region);
    return regions;
  };
  const auto build = [&](auto&& self, std::span<std::size_t> children, Polarity phase, const Point<int>& upstream, bool source_facing,
                         unsigned remaining_arrival_levels, bool partition) -> std::optional<std::size_t> {
    if (children.size() == 1U) {
      if (partition)
        return regional_roots(children, phase).front();
      return children.front();
    }
    const auto xs = std::ranges::minmax_element(children, {}, [&](auto id) { return point(id).get_x(); });
    const auto ys = std::ranges::minmax_element(children, {}, [&](auto id) { return point(id).get_y(); });
    const int min_x = point(*xs.min).get_x(), max_x = point(*xs.max).get_x();
    const int min_y = point(*ys.min).get_y(), max_y = point(*ys.max).get_y();
    const Rect<int> bounds{min_x, min_y, max_x, max_y};
    const Point<int> center{std::midpoint(min_x, max_x), std::midpoint(min_y, max_y)};
    const double span_x = static_cast<double>(max_x) - min_x;
    const double span_y = static_cast<double>(max_y) - min_y;
    const double span_um = (span_x + span_y) / dbu;
    const auto ends = std::ranges::minmax_element(children, {}, band_arrival);
    const double spread = band_arrival(*ends.max) - band_arrival(*ends.min);
    const bool split_by_arrival = (spatial || shift_hubs || compact) && remaining_arrival_levels > 0U && spread > cohort_threshold;
    // Regional sharing prices its own downstream windows. Do not
    // repartition its output into the same arrival bands.
    if (partition && !split_by_arrival) {
      auto regions = regional_roots(children, phase);
      return self(self, regions, phase, upstream, source_facing, 0U, false);
    }
    // Only upper junctions separating arrival cohorts share the feeder
    // corridor. Keep the spatial subtrees of this variant centered.
    const bool face_source = source_facing && (!projected_cohorts || split_by_arrival);
    const auto projected = bounds.clamp(upstream);
    const auto entrance = face_source ? projected : center;
    auto middle = children.begin() + children.size() / 2U;
    if (split_by_arrival) {
      shifts.max_split_offset_um = std::max(shifts.max_split_offset_um, ManhattanDbu(projected, center) / dbu);
      std::ranges::sort(children, {}, [&](auto id) { return std::pair{band_arrival(id), id}; });
      double largest_gap = 0.5 * cohort_threshold;
      if (coarse_bands) {
        largest_gap = std::max(largest_gap, 2.0 * spread / static_cast<double>(children.size() - 1U));
      }
      middle = std::ranges::upper_bound(children, std::midpoint(band_arrival(children.front()), band_arrival(children.back())), {}, band_arrival);
      // A continuous spread of source distances has no intrinsic gap.
      // Bisect its time range instead of isolating a sparse outlier.
      for (auto it = children.begin() + 1; !source_flight && it != children.end(); ++it) {
        const double gap = band_arrival(*it) - band_arrival(*(it - 1));
        if (gap > largest_gap) {
          largest_gap = gap;
          middle = it;
        }
      }
      stats.radial_split |= source_flight;
      ++stats.arrival_splits;
      stats.max_split_spread_ns = std::max(stats.max_split_spread_ns, spread);
    } else {
      if (children.size() <= input.max_fanout && span_um <= cache.max_pair_span_um && span_um * cap_per_um < cache.max_pair_hard_cap_pf) {
        if (auto hub = join(children, entrance, phase, upstream)) {
          return hub;
        }
        if (center != entrance) {
          if (auto hub = join(children, center, phase, upstream)) {
            return hub;
          }
        }
      }
      const bool horizontal = span_x == span_y ? face_source : span_x > span_y;
      std::ranges::nth_element(children, middle, {}, [&](auto id) {
        const auto p = point(id);
        return horizontal ? std::tuple{p.get_x(), p.get_y(), id} : std::tuple{p.get_y(), p.get_x(), id};
      });
    }
    const auto levels = remaining_arrival_levels - static_cast<unsigned>(split_by_arrival);
    const auto low = self(self, children.first(middle - children.begin()), phase, entrance, face_source, levels, partition);
    const auto high = self(self, children.subspan(middle - children.begin()), phase, entrance, face_source, levels, partition);
    if (!low || !high) {
      return std::nullopt;
    }
    std::array arms{*low, *high};
    const auto a = point(*low);
    const auto b = point(*high);
    const double span_dbu = ManhattanDbu(a, b);
    const double delta_ns = nodes[*high].load.arrival_max_ns - nodes[*low].load.arrival_max_ns;
    const double span_delay_ns = timing.bufferedDelayPerUm() * span_dbu / dbu;
    const double fraction = span_delay_ns > 0.0 ? std::clamp(0.5 + delta_ns / (2.0 * span_delay_ns), 0.0, 1.0) : 0.5;
    // The source junction shares the feed corridor. Slide along the merge
    // segment when unequal downstream arrivals warrant giving up part of it.
    const auto junction = face_source ? RectilinearJunction(upstream, a, b) : interpolate(a, b, 0.5);
    const auto desired_hub = interpolate(a, b, fraction);
    const auto imbalance = [&](const Point<int>& anchor) {
      const double leg_delta = (ManhattanDbu(anchor, a) - ManhattanDbu(anchor, b)) / dbu;
      return std::abs(delta_ns - timing.bufferedDelayPerUm() * leg_delta);
    };
    const auto feed_depth = [&](const Point<int>& anchor, std::size_t arm) {
      const auto distance = ManhattanDbu(upstream, anchor) + ManhattanDbu(anchor, point(arm));
      return nodes[arm].height + static_cast<std::size_t>(std::ceil(distance / hop_floor_dbu));
    };
    const auto shortest_depth = std::max(feed_depth(junction, *low), feed_depth(junction, *high));
    const auto critical = delta_ns > 0.0 ? *high : *low;
    const auto critical_depth = feed_depth(junction, critical);
    const auto shared_wire_dbu = [&](const Point<int>& anchor) { return ManhattanDbu(upstream, anchor) + ManhattanDbu(anchor, a) + ManhattanDbu(anchor, b); };
    const double cover = static_cast<double>(children.size()) / static_cast<double>(frontier.size());
    // Extend the shorter leg on the most shared branches while keeping the
    // late leg on its original corridor. Below the shared trunk the shift
    // is limited to one repeater reach.
    const double shift_budget = std::max(1.0, 0.5 * cover * cover * static_cast<double>(pad_budget)) * hop_floor_dbu;
    // Never spend more on a lateral shift than the shared feeder
    // saves. In particular, do not cross a source cut for balancing.
    const auto shared = ManhattanDbu(upstream, a) + ManhattanDbu(upstream, b) - shared_wire_dbu(junction);
    const double wire_budget = spatial ? std::min(shift_budget, shared) : shift_budget;
    auto hub = junction;
    double gap = imbalance(junction);
    // A radial cut already prices the common flight in both arms. Moving
    // its junction down the longer arm adds a return trip to the near arm.
    if (!(source_flight && split_by_arrival) && (shift_hubs || spatial) && gap > timing.stageDelay()) {
      for (const double step : {1.0, 0.75, 0.5, 0.25}) {
        const auto candidate = interpolate(junction, desired_hub, step);
        if (feed_depth(candidate, critical) > critical_depth || std::max(feed_depth(candidate, *low), feed_depth(candidate, *high)) > shortest_depth) {
          ++shifts.depth_blocked;
        } else if (shared_wire_dbu(candidate) > shared_wire_dbu(junction) + wire_budget) {
          ++shifts.wire_blocked;
        } else if (imbalance(candidate) >= gap - timing.stageDelay()) {
          ++shifts.insufficient_gain;
        } else {
          hub = candidate;
          gap = imbalance(candidate);
        }
      }
    }
    stats.shifted_hubs += hub != junction;
    const auto alternate_hub = hub == junction ? interpolate(a, b, 0.5) : junction;
    if (spatial)
      return spatial_fork(arms, phase, upstream, hub, alternate_hub, split_by_arrival && !source_flight);
    return route_arms(arms, phase, upstream, hub, alternate_hub);
  };

  for (const bool source_facing : {true, false}) {
    if ((projected_cohorts || spatial) && !source_facing) {
      continue;
    }
    shifts = {};
    stats = {.pad_budget = pad_budget, .source_facing = source_facing};
    std::array<LoadGroup, 2U> phases;
    for (const auto id : frontier) {
      phases[nodes[id].load.polarity == input.source.polarity ? 0U : 1U].push_back(id);
    }
    LoadGroup roots;
    for (auto& cohort : phases) {
      if (cohort.empty()) {
        continue;
      }
      const auto phase = nodes[cohort.front()].load.polarity;
      queue_sizes.str({});
      const auto root = build(build, cohort, phase, input.source.point, source_facing, source_flight ? 1U : arrival_levels, spatial);
      if (!root) {
        break;
      }
      if (spatial) {
        CTSLOG.info(Loc::current(), "Spatial corridor: root=", input.root_net->get_name(), ", terminals=", cohort.size(), ", queue_sizes=", queue_sizes.str(),
                    ", depth=", nodes[*root].height, ", built_feed_um=", ManhattanDbu(point(*root), input.source.point) / dbu,
                    ", rejected_sites=", rejected_sites, ", local_retreats=", retreats, ", short_relays=", short_relays, ", ordinary_pairs=", ordinary_pairs,
                    ", separate_arms=", separate_arms.size(), ", slew_rejections=", slew_rejections, ", leaf_cap_rejections=", leaf_cap_rejections,
                    ", recertified_forks=", recertified_forks);
      }
      roots.push_back(*root);
    }
    const bool complete = roots.size() == static_cast<std::size_t>(!phases[0].empty()) + static_cast<std::size_t>(!phases[1].empty());
    roots.insert(roots.end(), separate_arms.begin(), separate_arms.end());
    if (complete
        && (!balance
            || balanceGeometricTrunk(input, routing, placement, timing, nodes, before, roots, frontier.size(), cache, stats, depth_neutral ? 0U : max_depth_cap,
                                     retreats != 0U || ordinary_pairs != 0U))) {
      if (!balance) {
        stats.initial_depth = stats.depth_cap = stats.final_depth
            = std::ranges::max(roots | std::views::transform([&](auto root) { return nodes[root].height; }));
      }
      if (output_stats != nullptr) {
        *output_stats = stats;
      }
      CTSLOG.info(Loc::current(), "Geometric merge staging: root=", input.root_net->get_name(), ", inserted_pads=", stats.inserted_pads,
                  ", pad_budget=", stats.pad_budget, ", subtree_buffers=", stats.subtree_buffers, ", arrival_splits=", stats.arrival_splits,
                  ", max_split_spread_ns=", stats.max_split_spread_ns, ", balanced=", balance, ", edge_attempts=", stats.edge_attempts,
                  ", mixed_forks=", stats.mixed_forks, ", mixed_descents_before_padding=", stats.mixed_descents_before_padding,
                  ", mixed_fork_padded_endpoints=", stats.mixed_fork_padded_endpoints, ", first_padded_endpoints=", stats.first_padded_endpoints,
                  ", max_padded_endpoints=", stats.max_padded_endpoints, ", reloaded_stages=", stats.reloaded_stages, ", requeued_edges=", stats.requeued_edges,
                  ", initial_skew_ns=", stats.initial_skew_ns, ", retained_window_floor_ns=", stats.retained_window_floor_ns,
                  ", final_skew_ns=", stats.final_skew_ns, ", target_arrival_ns=", stats.target_arrival_ns, ", final_latest_ns=", stats.final_latest_ns,
                  ", initial_depth=", stats.initial_depth, ", depth_cap=", stats.depth_cap, ", final_depth=", stats.final_depth, ", frontier=", frontier.size(),
                  ", reserved_feeder_stages=", stats.feeder_stages, ", entry_rise_slew_ns=", stats.entry_slew_ns[0],
                  ", entry_fall_slew_ns=", stats.entry_slew_ns[1], ", source_facing=", stats.source_facing, ", projected_cohorts=", projected_cohorts,
                  ", shift_hubs=", shift_hubs, ", shifted_hubs=", stats.shifted_hubs, ", shift_depth_blocked=", shifts.depth_blocked,
                  ", shift_wire_blocked=", shifts.wire_blocked, ", shift_insufficient_gain=", shifts.insufficient_gain,
                  ", max_split_offset_um=", shifts.max_split_offset_um);
      return roots;
    }
    if (spatial && complete) {
      CTSLOG.info(Loc::current(), "Spatial balance rejected: root=", input.root_net->get_name(), ", pads=", stats.inserted_pads,
                  ", initial_skew_ns=", stats.initial_skew_ns, ", final_skew_ns=", stats.final_skew_ns, ", target_latest_ns=", stats.target_arrival_ns,
                  ", final_latest_ns=", stats.final_latest_ns, ", initial_depth=", stats.initial_depth, ", final_depth=", stats.final_depth);
    }
    nodes.resize(before);
  }
  return std::nullopt;
}

auto JoinSparseTrunkCorridors(const ClusterSynthInput& input, const RouteEstimator& routing, const DriverPlacement& placement, const StageTimingModel& timing,
                              std::vector<ClusterNode>& nodes, LoadGroup& frontier, RootClosureCache* cache) -> bool
{
  if (frontier.size() < 2U || frontier.size() > 2U * EffectiveRootMaxFanout(input)) {
    return false;
  }
  const double hop = std::ranges::max_element(timing.masters(), {}, &MasterTiming::safe_wirelength_um)->safe_wirelength_um;
  if (!(hop > 0.0) || !std::isfinite(hop)) {
    return false;
  }
  std::vector<bool> direct;
  direct.reserve(frontier.size());
  for (const auto id : frontier) {
    const auto& load = nodes[id].load;
    direct.push_back(load.polarity != input.source.polarity || placement.sourceDistanceUm(load) <= 2.0 * hop);
  }
  if (std::ranges::count(direct, false) < 2) {
    return false;
  }
  std::optional<RootClosureCache> local_cache;
  if (cache == nullptr) {
    cache = &local_cache.emplace(input, timing, routing);
  }
  const auto before = nodes.size();
  auto roots = frontier;
  ClosureNodes trial(nodes, {}, nullptr);
  std::map<CorridorKey, std::shared_ptr<const JoinedCorridor>> corridors;
  shareCorridors(input, routing, placement, timing, trial, roots, direct, true, *cache, corridors, hop * routing.rc().dbu_per_um);
  if (roots.size() == frontier.size()) {
    return false;
  }
  auto suffix = trial.takeSuffix(before);
  nodes.insert(nodes.end(), std::make_move_iterator(suffix.begin()), std::make_move_iterator(suffix.end()));
  frontier = std::move(roots);
  return true;
}

auto RecoverSourceClosure(const ClusterSynthInput& input, const RouteEstimator& routing, const DriverPlacement& placement, const StageTimingModel& timing,
                          std::vector<ClusterNode>& nodes, const LoadGroup& frontier) -> std::optional<ClosedTree>
{
  if (frontier.empty() || frontier.size() > input.max_fanout) {
    return std::nullopt;
  }
  RootClosureCache reach(input, timing, routing);
  const auto before = nodes.size();
  ClosureTimingCache timing_cache(before);
  ClosureNodes trial_nodes(nodes, {}, &timing_cache);
  BufferedClosureTrial trial;
  auto closed = closeMultiStageEntrance(input, routing, placement, timing, trial_nodes, frontier, reach, trial, true);
  if (closed) {
    closed->candidate_kind = "multi_stage_entrance";
    auto suffix = trial_nodes.takeSuffix(before);
    nodes.insert(nodes.end(), std::make_move_iterator(suffix.begin()), std::make_move_iterator(suffix.end()));
  }
  return closed;
}

auto CertifyRadialTree(const ClusterSynthInput& input, const RouteEstimator& routing, const DriverPlacement& placement, const StageTimingModel& timing,
                       std::vector<ClusterNode>& nodes, LoadGroup& roots) -> std::optional<ClusterSynthMetrics>
{
  DirectClosureRejections rejections;
  const auto before = nodes.size();
  ClosureNodes trial(nodes, {}, nullptr);
  const auto publish = [&] {
    auto suffix = trial.takeSuffix(before);
    std::ranges::move(suffix, std::back_inserter(nodes));
  };
  if (auto metrics = closeWithRepair(input, routing, placement, timing, trial, roots, &rejections)) {
    publish();
    return metrics;
  }
  if (rejections.cap == 0U) {
    return std::nullopt;
  }
  auto moved = roots;
  RootOrigins origins;
  DriverAnchorPullStats pulls;
  pullSourceRoots(input, routing, placement, trial, moved, origins, pulls, SourcePull::kTowardSource);
  if (moved != roots) {
    if (auto metrics = closeWithRepair(input, routing, placement, timing, trial, moved)) {
      publish();
      roots = std::move(moved);
      DiscardUnusedHubs(nodes, before, roots);
      return metrics;
    }
  }
  return std::nullopt;
}

auto AppendCluster(std::vector<ClusterNode>& nodes, PlacedCluster& cluster, std::span<const std::size_t> local_to_global) -> std::size_t
{
  return appendCluster(nodes, cluster, local_to_global);
}

auto ClosedDriverSlews(const ClusterSynthInput& input, const RouteEstimator& routing, std::span<const ClusterNode> nodes, const LoadGroup& roots)
    -> std::vector<DeliveredSlew>
{
  // Reuse the certified tree traversal, including unate arcs and wire
  // delay. A single-arc clock need not have a separate early traversal.
  ClosureVisits visits;
  if (!close(input, routing, nodes, roots, nullptr, nullptr, nullptr, &visits)) {
    return {};
  }
  std::vector<DeliveredSlew> result(nodes.size());
  for (const auto& visit : visits.late) {
    result[visit.node] = {visit.worst_slew, visit.worst_slew};
  }
  for (const auto& visit : visits.early) {
    result[visit.node].early = visit.worst_slew;
  }
  return result;
}

auto BuildTreeLevel(const ClusterSynthInput& input, const StageTimingModel& timing, const RouteEstimator& routing, const DriverPlacement& placement,
                    std::span<const ClusterNode> nodes, TreeLevel& level, AssignmentWork& work, bool price_trunk_depth, bool compress_trunks) -> bool
{
  for (std::size_t phase = 0U; phase < level.cohorts.size(); ++phase) {
    const auto& cohort = level.cohorts[phase];
    if (cohort.empty()) {
      continue;
    }
    const ClusterHuddler huddler(nodes, cohort, timing, routing, input.minimum_route_pitch_dbu);
    auto groups = BuildClusterLevel(loadsOf(nodes, cohort), timing, routing, placement,
                                    {.max_fanout = input.max_fanout,
                                     .upstream_polarity = input.source.polarity,
                                     .price_trunk_depth = price_trunk_depth,
                                     .compression_target = compress_trunks ? std::optional{input.source.point} : std::nullopt},
                                    work, &huddler);
    if (!groups) {
      return false;
    }
    level.clusters[phase] = std::move(*groups);
  }
  return true;
}

// Follow only the shared source leg. A common delay translates the
// downstream window. Its delivered slew changes the individual path delays.
static auto reportGeometricFeeder(const ClusterSynthInput& input, const RouteEstimator& routing, const std::vector<ClusterNode>& nodes, const ClosedTree& tree,
                                  std::size_t trunk) -> void
{
  if (tree.roots.size() != 1U)
    return;
  const auto leg = traceFeeder(input, routing, nodes, tree.roots, trunk);
  if (!leg) {
    return;
  }
  const auto& [visit, length] = *leg;
  const auto& branch = nodes[visit.node];
  CTSLOG.info(Loc::current(), "Geometric feeder timing: root=", input.root_net->get_name(), ", reached_trunk=", visit.node == trunk,
              ", feeder_stages=", visit.depth, ", feeder_wire_um=", length,
              ", source_distance_um=", ManhattanDbu(input.source.point, nodes[trunk].load.access_geom.point) / routing.rc().dbu_per_um,
              ", rise_ns=", visit.arrival[0], ", fall_ns=", visit.arrival[1], ", slew_rise_ns=", visit.slew[0], ", slew_fall_ns=", visit.slew[1],
              ", modeled_slew_ns=", branch.driver ? branch.driver->master->safe_slew_ns : 0.0, ", path_depth=", tree.metrics.max_path_depth,
              ", latest_ns=", tree.metrics.arrival_max_ns, ", skew_ns=", tree.metrics.skewNs());
}

auto BufferedLegStageLimit(double length, double spacing, double station_pitch, double reach, double source_reach_dbu, double snap_dbu, double minimum)
    -> double
{
  // A short arm may have no reach left after snapping both ends.
  // Counting one repeater per DBU would then enumerate overlapping
  // stations. Bound the extra stations by the smallest cell footprint.
  const double pitch = std::isfinite(station_pitch) ? std::max(spacing, station_pitch) : spacing;
  const double snapped_reach = std::max(pitch, std::midpoint(0.0, reach) - 2.0 * snap_dbu);
  const double first_reach = std::max(0.0, std::min(source_reach_dbu - snap_dbu, snapped_reach));
  const double site_limit = std::ceil(length / spacing) - 1.0;
  return std::min(site_limit, std::max(minimum, std::ceil((length - first_reach) / snapped_reach)));
}

auto CanRetainMixedRoots(const ClusterSynthInput& input, const RouteEstimator& routing, std::span<const ClusterNode> nodes, const LoadGroup& roots) -> bool
{
  // A mixed tree must still drive at least two original frontier pins.
  // Price an optimistic common wire to each pin, ignoring all other
  // branches, vias and detours. A rejected pair cannot be rescued by
  // adding more buffered legs to this source.
  const auto& source = input.source;
  if (routing.rc().dbu_per_um <= 0) {
    return true;
  }
  double lightest = std::numeric_limits<double>::infinity();
  for (const auto id : roots) {
    lightest = std::min(lightest, nodes[id].load.pin_cap_pf);
  }
  std::size_t reachable = 0U;
  for (const auto id : roots) {
    const auto& load = nodes[id].load;
    const double wire = ManhattanDbu(source.point, load.access_geom.point) / routing.rc().dbu_per_um;
    const double pins = lightest + load.pin_cap_pf;
    if (pins + wire * routing.minWireCapPerUm() > source.cap_limit_pf
        || pins + wire * routing.minFullTrackCapPerUm() > source.full_track_cap_limit_pf.value_or(source.cap_limit_pf)) {
      continue;
    }
    if (source.liberty) {
      const auto driver
          = StageTimingModel::evaluateDriver(*source.liberty, source.slew_ns, pins + wire * routing.minTimingCapPerUm(), FastStaAnalysisKind::kLate);
      if (driver && !driverLegal(&*source.liberty, *driver, input.max_slew_ns, source.electrical.slew_ns)) {
        continue;
      }
    }
    if (++reachable == kMinBranchFanout) {
      return true;
    }
  }
  return false;
}

auto CloseTree(const ClusterSynthInput& input, const RouteEstimator& routing, const DriverPlacement& placement, const StageTimingModel& timing,
               std::vector<ClusterNode>& nodes, const LoadGroup& frontier, AssignmentWork& work, const TreeLevel* level,
               DirectClosureRejections* direct_rejections, RootClosureCache* cache, ClosureMemoization reuse, bool prefer_shallow, bool price_driven_source)
    -> std::optional<ClosedTree>
{
  const auto count = frontier.size();
  const std::size_t fanout = EffectiveRootMaxFanout(input);
  if (frontier.empty()) {
    return std::nullopt;
  }
  const bool needs_level = count > fanout;
  const bool narrow = count <= input.max_fanout;
  std::size_t group_count = 0U;
  std::size_t base_hubs = 0U;
  if (needs_level) {
    if (level == nullptr && !narrow) {
      return std::nullopt;
    }
    if (level != nullptr) {
      const auto deferred = count - level->cohorts[0].size() - level->cohorts[1].size();
      group_count = level->clusters[0].size() + level->clusters[1].size() + deferred;
      const bool one_level = CanCloseFrontier(count, fanout);
      if (group_count >= (one_level ? fanout : kMinBranchFanout * fanout)) {
        return std::nullopt;
      }
      base_hubs = countHubs(level->clusters[0]) + countHubs(level->clusters[1]);
    }
  }

  const auto before = nodes.size();
  std::optional<ClosedTree> best;
  std::vector<ClusterNode> best_suffix;
  double best_exterior = std::numeric_limits<double>::infinity();
  std::optional<std::size_t> frontier_drivers;
  std::size_t priced = 0U;
  std::size_t narrow_cap_rejections = 0U;
  std::size_t narrow_routed = 0U;
  double narrow_min_cap_pf = std::numeric_limits<double>::infinity();
  std::chrono::steady_clock::duration timing_work{};
  std::chrono::steady_clock::duration buffer_work{};
  std::chrono::steady_clock::duration source_pull_work{};
  std::chrono::steady_clock::duration sharing{};
  const auto workers = omp_in_parallel() ? 1 : static_cast<int>(Wrapper::queryParallelWorkerCount());
  ClosureTimingCache serial_timing_cache(before);
  // Source pulls and narrow partitions revisit identical shifted prefix hubs
  // and pulled-child hubs across hundreds of trials. Cache exact absorption +
  // anchor-pull results whenever children lie in the immutable prefix or are
  // pulled copies of immutable prefix nodes.
  struct HubChildKey
  {
    std::size_t prefix_id = std::numeric_limits<std::size_t>::max();
    LoadGroup children{};
    int input_x = 0;
    int input_y = 0;
    int output_x = 0;
    int output_y = 0;
    const MasterTiming* master = nullptr;
    AnchorKind anchor{};
    Polarity polarity = Polarity::kNonInverted;
    std::size_t pin_access_detours = 0U;
    double arrival_min_ns = 0.0;
    double arrival_max_ns = 0.0;
    double wirelength_um = 0.0;

    auto operator<=>(const HubChildKey&) const = default;
  };
  struct HubPostprocessKey
  {
    std::vector<HubChildKey> children{};
    int output_x = 0;
    int output_y = 0;
    const MasterTiming* master = nullptr;
    AnchorKind anchor{};
    Polarity polarity = Polarity::kNonInverted;
    std::size_t pin_access_detours = 0U;
    double arrival_min_ns = 0.0;
    double arrival_max_ns = 0.0;
    double wirelength_um = 0.0;

    auto operator<=>(const HubPostprocessKey&) const = default;
  };
  struct CachedHubPostprocess
  {
    bool absorbed = false;
    ClusterNode after_absorb;
    std::vector<std::optional<std::size_t>> absorbed_child_slots{};
    HubAnchorPull pull;
  };
  std::map<HubPostprocessKey, CachedHubPostprocess> hub_postprocess_cache;
  // Source pulls revisit the same physical root across multiple partitions.
  // Narrow trials are priced synchronously. Keep their certificates local
  // to this frontier and out of the parallel mixed-dissolution workers.
  std::optional<DriverPlacement> narrow_placement;
  const auto prefix = [&] { return std::span<const ClusterNode>(nodes).first(before); };
  struct Trial
  {
    LoadGroup roots;
    std::string_view kind;
    std::size_t hubs;
    DriverAnchorPullStats pulls;
    std::size_t wide_l2;
    std::vector<ClusterNode> suffix;
    std::optional<ClosedTree> candidate;
    DirectClosureRejections rejection;
    std::optional<double> narrow_cap_pf;
    bool absorbed = false;
    bool buffered = false;
    std::chrono::steady_clock::duration timing{};
    std::chrono::steady_clock::duration buffer{};
    std::chrono::steady_clock::duration source_pull{};
    std::chrono::steady_clock::duration sharing{};
    bool priced = false;
    bool evaluated = false;
    std::exception_ptr error;
  };
  std::vector<Trial> pending;
  const auto count_direct_roots = [&](const LoadGroup& roots, const RootOrigins& origins) -> std::size_t {
    return static_cast<std::size_t>(
        std::ranges::count_if(roots, [&](auto id) -> bool { return std::ranges::find(frontier, originOf(origins, id)) != frontier.end(); }));
  };
  const auto evaluate = [&](Trial& trial, RootClosureCache& repeater_reach, ClosureTimingCache& timing_cache) -> void {
    auto& [roots, kind, hubs, pulls, wide_l2, suffix, candidate, rejection, narrow_cap_pf, absorbed, buffered, trial_timing, trial_buffer, trial_pull,
           trial_sharing, was_priced, evaluated, error] = trial;
    evaluated = true;
    ClosureNodes nodes(prefix(), std::move(suffix), reuse == ClosureMemoization::kEnabled ? &timing_cache : nullptr);
    RootOrigins origins;
    const bool mixed = kind.starts_with("mixed_");
    const auto root_count = roots.size();
    if (root_count == 0U || root_count > fanout || (mixed && (hubs >= base_hubs || count_direct_roots(roots, origins) < kMinBranchFanout))) {
      return;
    }
    // The wide two-stage trial has already priced its prescribed partition.
    if (wide_l2 == 0U && kind != "source_corridor" && nodes.size() > before) {
      const auto hub_end = nodes.size();
      const bool use_hub_cache = reuse == ClosureMemoization::kEnabled && &timing_cache == &serial_timing_cache;
      for (auto id = before; id < hub_end; ++id) {
        // Pulled child copies already contributed to the parent's timing.
        if (std::ranges::find(roots, id) != roots.end()) {
          const auto& hub = nodes[id];
          bool cacheable_hub = use_hub_cache && hub.driver.has_value() && hub.load.kind == LoadKind::kBuiltBuffer;
          HubPostprocessKey key{};
          if (cacheable_hub) {
            key = HubPostprocessKey{{},
                                    hub.driver->output.get_x(),
                                    hub.driver->output.get_y(),
                                    hub.driver->master,
                                    hub.driver->anchor,
                                    hub.load.polarity,
                                    hub.driver->pin_access_detours,
                                    hub.load.arrival_min_ns,
                                    hub.load.arrival_max_ns,
                                    hub.driver->route.wirelength_um};
            key.children.reserve(hub.children.size());
            std::optional<std::size_t> prev_suffix_child;
            for (const auto child : hub.children) {
              if (child < before) {
                key.children.push_back(HubChildKey{.prefix_id = child});
              } else {
                const auto& cnode = nodes[child];
                if ((prev_suffix_child && child <= *prev_suffix_child) || cnode.load.kind != LoadKind::kBuiltBuffer || !cnode.driver.has_value()
                    || !std::ranges::all_of(cnode.children, [&](std::size_t grandchild) -> bool { return grandchild < before; })) {
                  cacheable_hub = false;
                  break;
                }
                prev_suffix_child = child;
                key.children.push_back(HubChildKey{.prefix_id = std::numeric_limits<std::size_t>::max(),
                                                   .children = cnode.children,
                                                   .input_x = cnode.load.access_geom.point.get_x(),
                                                   .input_y = cnode.load.access_geom.point.get_y(),
                                                   .output_x = cnode.driver->output.get_x(),
                                                   .output_y = cnode.driver->output.get_y(),
                                                   .master = cnode.driver->master,
                                                   .anchor = cnode.driver->anchor,
                                                   .polarity = cnode.load.polarity,
                                                   .pin_access_detours = cnode.driver->pin_access_detours,
                                                   .arrival_min_ns = cnode.load.arrival_min_ns,
                                                   .arrival_max_ns = cnode.load.arrival_max_ns,
                                                   .wirelength_um = cnode.driver->route.wirelength_um});
              }
            }
          }
          if (cacheable_hub) {
            if (const auto found = hub_postprocess_cache.find(key); found != hub_postprocess_cache.end()) {
              absorbed |= found->second.absorbed;
              if (found->second.absorbed) {
                const auto origin = nodes[id].origin;
                const auto current_children = nodes[id].children;
                auto restored = found->second.after_absorb;
                restored.origin = origin;
                for (std::size_t k = 0U; k < found->second.absorbed_child_slots.size(); ++k) {
                  if (const auto slot = found->second.absorbed_child_slots[k]) {
                    restored.children[k] = current_children[*slot];
                  }
                }
                editNode(nodes, id) = std::move(restored);
              }
              applyHubPull(nodes, id, found->second.pull, pulls, true);
              continue;
            }
            const auto orig_children = nodes[id].children;
            const bool did_absorb = absorbBuiltChildren(placement, nodes, id, input.max_fanout, input.target_skew_ns);
            absorbed |= did_absorb;
            std::vector<std::optional<std::size_t>> absorbed_slots;
            if (did_absorb) {
              const auto& new_children = nodes[id].children;
              absorbed_slots.resize(new_children.size());
              for (std::size_t k = 0U; k < new_children.size(); ++k) {
                if (new_children[k] >= before) {
                  const auto it = std::ranges::find(orig_children, new_children[k]);
                  if (it != orig_children.end()) {
                    absorbed_slots[k] = static_cast<std::size_t>(std::distance(orig_children.begin(), it));
                  }
                }
              }
            }
            auto hub_pull = evaluateHubPull(routing, placement, nodes, id, input.target_skew_ns);
            hub_postprocess_cache.emplace(std::move(key),
                                          CachedHubPostprocess{did_absorb, did_absorb ? nodes[id] : ClusterNode{}, std::move(absorbed_slots), hub_pull});
            applyHubPull(nodes, id, std::move(hub_pull), pulls, true);
          } else {
            absorbed |= absorbBuiltChildren(placement, nodes, id, input.max_fanout, input.target_skew_ns);
            applyHubPull(nodes, id, evaluateHubPull(routing, placement, nodes, id, input.target_skew_ns), pulls, true);
          }
        }
      }
    }
    const auto record_narrow_load = [&](const LoadGroup& entries) {
      if (kind == "narrow_partition") {
        if (const auto route = routing.measure(input.source.point, loadsOf(nodes, entries), input.source.pin_layers)) {
          const double cap_pf = std::max(route->fullTrackLoadPf(), route->timing_load_pf);
          narrow_cap_pf = std::min(narrow_cap_pf.value_or(cap_pf), cap_pf);
        }
      }
    };
    record_narrow_load(roots);
    const auto timing_started = std::chrono::steady_clock::now();
    was_priced = true;
    const bool direct = kind == "direct";
    if (auto metrics = closeWithRepair(input, routing, placement, timing, nodes, roots, &rejection, &origins)) {
      candidate = ClosedTree{std::move(roots), std::move(*metrics)};
    } else {
      const auto trial_before = nodes.size();
      const auto try_pull = [&](SourcePull mode) -> void {
        auto pulled_roots = roots;
        DriverAnchorPullStats rescue_pulls;
        const auto* pull_placement = &placement;
        if (kind == "narrow_partition" && reuse == ClosureMemoization::kEnabled && &timing_cache == &serial_timing_cache) {
          if (!narrow_placement) {
            narrow_placement.emplace(placement.withCertificationReuse());
          }
          pull_placement = &*narrow_placement;
        }
        pullSourceRoots(input, routing, *pull_placement, nodes, pulled_roots, origins, rescue_pulls, mode);
        if (pulled_roots == roots) {
          pulls += rescue_pulls;
          return;
        }
        record_narrow_load(pulled_roots);
        rejection = {};
        if (auto pulled_metrics = closeWithRepair(input, routing, placement, timing, nodes, pulled_roots, &rejection, &origins)) {
          candidate = ClosedTree{std::move(pulled_roots), std::move(*pulled_metrics)};
          pulls += rescue_pulls;
        } else {
          nodes.resize(trial_before);
          origins.clear();
          pulls.leaf.offered += rescue_pulls.leaf.offered;
          pulls.trunk.offered += rescue_pulls.trunk.offered;
        }
      };
      if (rejection.polarity == 0U && rejection.fanout == 0U && (rejection.cap > 0U || rejection.driver_slew > 0U || rejection.child_slew > 0U)) {
        const auto pull_started = std::chrono::steady_clock::now();
        try_pull(SourcePull::kWithinLoads);
        if (!candidate) {
          try_pull(SourcePull::kTowardSource);
        }
        trial_pull += std::chrono::steady_clock::now() - pull_started;
      }
      if (!candidate) {
        // These candidates must close without adding another stage.
        if (kind != "direct_wide" && kind != "embedded_entrance" && kind != "source_corridor" && kind != "narrow_partition") {
          // Direct and pulled trials have already had their chance. Only
          // unmodified frontier IDs count as direct after buffered recovery.
          if (mixed) {
            LoadGroup direct_ids;
            for (const auto id : roots) {
              if (std::ranges::find(frontier, id) != frontier.end()) {
                direct_ids.push_back(id);
              }
            }
            if (!CanRetainMixedRoots(input, routing, prefix(), direct_ids)) {
              return;
            }
          }
          const auto buffer_started = std::chrono::steady_clock::now();
          candidate = closeBuffered(input, routing, placement, timing, nodes, roots, repeater_reach, prefer_shallow);
          trial_buffer += std::chrono::steady_clock::now() - buffer_started;
          buffered = true;
        }
      }
    }
    if (kind == "direct_wide") {
      if (candidate) {
        const auto& metrics = candidate->metrics;
        const auto [min_depth, max_depth] = std::ranges::minmax(metrics.depths);
        CTSLOG.info(Loc::current(), "UnifiedCluster wide closure trial: root=", input.root_net->get_name(), ", frontier=", count, ", l2=", wide_l2,
                    ", roots=", candidate->roots.size(), ", result=priced, min_depth=", min_depth, ", max_depth=", max_depth,
                    ", area_um2=", metrics.buffer_area_um2, ", arrival_min_ns=", metrics.arrival_min_ns, ", arrival_max_ns=", metrics.arrival_max_ns,
                    ", wirelength_um=", metrics.routed_wirelength_um);
      } else {
        CTSLOG.info(Loc::current(), "UnifiedCluster wide closure trial: root=", input.root_net->get_name(), ", frontier=", count, ", l2=", wide_l2,
                    ", roots=", root_count, ", result=source_rejected, polarity=", rejection.polarity, ", route=", rejection.route, ", cap=", rejection.cap,
                    ", driver_model=", rejection.driver_model, ", driver_slew=", rejection.driver_slew, ", child_slew=", rejection.child_slew);
      }
    }
    if (buffered && direct) {
      kind = "buffered";
    }
    trial_timing += std::chrono::steady_clock::now() - timing_started;
    if (candidate) {
      candidate->metrics.used_final_buffer_level |= kind != "direct" && kind != "buffered";
      dropRedundantRootRepeaters(input, routing, nodes, frontier, origins, *candidate);
      if (!mixed) {
        const auto sharing_started = std::chrono::steady_clock::now();
        shareRootDrivers(input, routing, placement, repeater_reach, nodes, *candidate);
        trial_sharing += std::chrono::steady_clock::now() - sharing_started;
      }
      candidate->direct_roots = count_direct_roots(candidate->roots, origins);
      candidate->candidate_kind = kind;
      candidate->pulls += pulls;
      if (price_driven_source) {
        const auto measure = [&](const Point<int>& output, const LoadGroup& children) {
          double crossed = 0.0;
          for (const auto id : children) {
            crossed += routing.pinAccessCrossingUm(output, nodes[id].load.access_geom.point);
          }
          candidate->metrics.pin_access_crossed_nets += crossed > 0.0;
          candidate->metrics.pin_access_crossing_um += crossed;
        };
        measure(input.source.point, candidate->roots);
        auto pending = candidate->roots;
        while (!pending.empty()) {
          const auto id = pending.back();
          pending.pop_back();
          const auto& node = nodes[id];
          if (node.driver) {
            measure(node.driver->output, node.children);
            pending.insert(pending.end(), node.children.begin(), node.children.end());
          }
        }
      }
      suffix = nodes.takeSuffix(before);
    }
  };
  const auto retain = [&](Trial& trial) {
    priced += trial.priced;
    timing_work += trial.timing;
    buffer_work += trial.buffer;
    source_pull_work += trial.source_pull;
    sharing += trial.sharing;
    if (trial.narrow_cap_pf) {
      ++narrow_routed;
      narrow_cap_rejections += trial.rejection.cap;
      narrow_min_cap_pf = std::min(narrow_min_cap_pf, *trial.narrow_cap_pf);
    }
    auto& candidate = trial.candidate;
    if (!candidate) {
      return;
    }
    const bool mixed = trial.kind.starts_with("mixed_");
    bool eligible = !mixed || candidate->direct_roots >= kMinBranchFanout;
    if (trial.absorbed && best && best->candidate_kind == "direct") {
      const auto& incumbent = best->metrics;
      const auto& trial = candidate->metrics;
      // Absorption is priced against the new hub locally. Compare at the
      // source before adding depth for skew the direct tree already meets.
      if (incumbent.skewNs() <= input.target_skew_ns && trial.arrival_max_ns >= incumbent.arrival_max_ns && trial.buffer_area_um2 >= incumbent.buffer_area_um2
          && !std::ranges::equal(trial.depths, incumbent.depths, std::less_equal{})) {
        eligible = false;
      }
    }
    if (mixed && trial.buffered && eligible) {
      if (!frontier_drivers) {
        frontier_drivers = countBranchDrivers(prefix(), frontier);
      }
      eligible = candidate->metrics.checked_net_count <= *frontier_drivers + base_hubs;
    }
    const bool compact_promoted = placement.usesPromotedReach() && narrow;
    double exterior = 0.0;
    if (compact_promoted && eligible) {
      const auto base = prefix();
      std::vector<ClusterNode> compact(base.begin(), base.end());
      compact.insert(compact.end(), std::make_move_iterator(trial.suffix.begin()), std::make_move_iterator(trial.suffix.end()));
      CompactClosedTree(input, routing, placement, timing, compact, *candidate);
      exterior = TrunkExtensionDbu(compact, candidate->roots);
      trial.suffix.assign(std::make_move_iterator(compact.begin() + static_cast<std::ptrdiff_t>(before)), std::make_move_iterator(compact.end()));
    }
    const auto shallow_cost = [](const ClosedTree& tree) {
      const auto& metrics = tree.metrics;
      return std::tuple{std::ranges::max(metrics.depths), metrics.weighted_arrival_sum_ns, metrics.buffer_area_um2, metrics.arrival_max_ns};
    };
    const auto promoted_cost = [](const ClosedTree& tree, double extension) {
      const auto& metrics = tree.metrics;
      return std::tuple{std::ranges::max(metrics.depths), extension, metrics.weighted_arrival_sum_ns, metrics.buffer_area_um2, metrics.arrival_max_ns};
    };
    if (eligible
        && (!best
            || (price_driven_source ? BetterDrivenSourceClosure(*candidate, *best, input.target_skew_ns)
                : compact_promoted  ? promoted_cost(*candidate, exterior) < promoted_cost(*best, best_exterior)
                : prefer_shallow    ? shallow_cost(*candidate) < shallow_cost(*best)
                                    : BetterClosure(*candidate, *best, input.target_skew_ns, true)))) {
      best = std::move(candidate);
      best_suffix = std::move(trial.suffix);
      best_exterior = exterior;
    }
  };
  std::optional<RootClosureCache> local_cache;
  if (cache == nullptr) {
    cache = &local_cache.emplace(input, timing, routing);
  }
  std::vector<ClosureTimingCache> worker_timing_caches;
  const auto flush_trials = [&] {
    if (pending.empty()) {
      return;
    }
    const bool parallel = !omp_in_parallel() && workers > 1 && pending.size() > 1U;
    if (parallel && worker_timing_caches.empty()) {
      worker_timing_caches.reserve(workers);
      for (int worker = 0; worker < workers; ++worker) {
        worker_timing_caches.emplace_back(before);
      }
    }
#pragma omp parallel num_threads(workers) if (parallel)
    {
      auto& timing_cache = parallel ? worker_timing_caches[omp_get_thread_num()] : serial_timing_cache;
#pragma omp for schedule(dynamic, 1)
      for (std::ptrdiff_t index = 0; index < std::ssize(pending); ++index) {
        auto& trial = pending[index];
        try {
          if (!trial.evaluated) {
            evaluate(trial, *cache, timing_cache);
          }
        } catch (...) {
          trial.error = std::current_exception();
        }
      }
    }
    for (auto& trial : pending) {
      if (trial.error) {
        std::rethrow_exception(trial.error);
      }
      retain(trial);
    }
    pending.clear();
  };
  const auto price = [&](LoadGroup roots, std::string_view kind, std::size_t hubs = 0U, DriverAnchorPullStats pulls = {}, std::size_t wide_l2 = 0U) -> bool {
    Trial trial{.roots = std::move(roots),
                .kind = kind,
                .hubs = hubs,
                .pulls = pulls,
                .wide_l2 = wide_l2,
                .suffix = {},
                .candidate = {},
                .rejection = {},
                .narrow_cap_pf = {},
                .error = {}};
    trial.suffix.assign(std::make_move_iterator(nodes.begin() + static_cast<std::ptrdiff_t>(before)), std::make_move_iterator(nodes.end()));
    nodes.resize(before);
    if (!needs_level || workers == 1) {
      evaluate(trial, *cache, serial_timing_cache);
      if (kind == "direct" && trial.buffered && direct_rejections != nullptr) {
        addRejections(*direct_rejections, trial.rejection);
      }
      retain(trial);
      return trial.rejection.cap > 0U;
    }

    // The wider search consumes its cap rejection immediately. Mixed
    // dissolutions only enter the final reduction, in generation order.
    if (kind != "mixed_dissolve") {
      evaluate(trial, *cache, serial_timing_cache);
    }
    const bool cap_rejected = trial.rejection.cap > 0U;
    pending.push_back(std::move(trial));
    if (pending.size() >= static_cast<std::size_t>(workers)) {
      flush_trials();
    }
    return cap_rejected;
  };

  if (!needs_level) {
    price(frontier, "direct");
    const bool direct_legal = best && best->candidate_kind == "direct";
    if (narrow && !input.source.liberty) {
      tryNarrowPartitions(input, routing, placement, timing, nodes, frontier, work, *cache, price);
    }
    const auto inverted
        = static_cast<std::size_t>(std::ranges::count_if(frontier, [&](auto id) -> bool { return nodes[id].load.polarity != input.source.polarity; }));
    if (!direct_legal && count >= kMinBranchFanout && (inverted == 0U || inverted == count)) {
      const auto loads = loadsOf(nodes, frontier);
      const auto price_entrance = [&](DriverChoice entrance, std::string_view kind) {
        LoadGroup members(frontier.size());
        std::iota(members.begin(), members.end(), std::size_t{0U});
        PlacedCluster cluster{std::move(members), std::move(entrance)};
        price({AppendCluster(nodes, cluster, frontier)}, kind);
      };
      if (input.source.default_port_cap_budget && !input.source.liberty) {
        const auto submit = [&](const LoadGroup& children, const DriverChoice& driver) -> std::size_t {
          const auto id = nodes.size();
          nodes.push_back({driver.load, children, driver, parentHeight(nodes, children)});
          return id;
        };
        const auto cap = input.source.cap_limit_pf;
        for (const auto& driver : entranceDrivers(input, routing, placement, loads, cap, *cache)) {
          price({submit(frontier, driver)}, "source_corridor");
        }
        const auto price_split = [&](const LoadGroup& first, const LoadGroup& second) {
          if (first.size() + second.size() <= kMinBranchFanout) {
            return;
          }
          const auto price_direct = [&](const LoadGroup& group, const LoadGroup& direct, const DriverChoice& driver) {
            auto roots = direct;
            roots.push_back(submit(group, driver));
            price(std::move(roots), "source_corridor");
          };
          for (const auto budget : {cap / kMinBranchFanout, cap}) {
            const auto left = entranceDrivers(input, routing, placement, loadsOf(nodes, first), budget, *cache);
            const auto right = entranceDrivers(input, routing, placement, loadsOf(nodes, second), budget, *cache);
            for (const auto& a : left) {
              if (first.size() >= kMinBranchFanout && budget == cap) {
                price_direct(first, second, a);
              }
              for (const auto& b : right) {
                price({submit(first, a), submit(second, b)}, "source_corridor");
              }
            }
            if (second.size() >= kMinBranchFanout && budget == cap) {
              for (const auto& b : right) {
                price_direct(second, first, b);
              }
            }
          }
        };
        // A singleton may be inside both coordinate orderings. Offer it
        // explicitly before the cuts that contain branches on both sides.
        for (const auto id : frontier) {
          auto others = frontier;
          std::erase(others, id);
          price_split({id}, others);
        }
        for (const bool horizontal : {true, false}) {
          auto sorted = frontier;
          std::ranges::stable_sort(sorted, {}, [&](auto id) {
            const auto& point = nodes[id].load.access_geom.point;
            return horizontal ? point.get_x() : point.get_y();
          });
          for (auto cut = kMinBranchFanout; cut + kMinBranchFanout <= sorted.size(); ++cut) {
            const auto boundary = sorted.begin() + static_cast<std::ptrdiff_t>(cut);
            price_split({sorted.begin(), boundary}, {boundary, sorted.end()});
          }
        }
      }
      if (auto entrance = placement.selectMerge(loads, input.source.polarity)) {
        price_entrance(std::move(*entrance), "embedded_entrance");
      }
      if (auto entrance = placement.selectAt(loads, input.source.polarity, input.source.point)) {
        price_entrance(std::move(*entrance), "source_entrance");
      }
    }
    for (const bool phase_only : {true, false}) {
      if ((phase_only && (inverted == 0U || inverted == count)) || (count == 1U && inverted == 0U)) {
        continue;
      }
      auto roots = splitRoots(input, routing, placement, timing, nodes, frontier, direct_legal, phase_only, work);
      if (nodes.size() > before) {
        price(std::move(roots), "split");
      }
    }
    // A characterized source can use the certified split or buffered
    // tree directly. Partitioning the same leaves into all possible hub
    // counts is a fallback if those routes cannot close electrically.
    if (!best && narrow && input.source.liberty) {
      tryNarrowPartitions(input, routing, placement, timing, nodes, frontier, work, *cache, price);
    }
  } else if (level != nullptr) {
    tryLevelClosures(input, routing, placement, timing, nodes, frontier, *level, group_count, base_hubs, work, price);
  } else if (narrow) {
    tryNarrowPartitions(input, routing, placement, timing, nodes, frontier, work, *cache, price);
  }
  flush_trials();
  if (best && placement.usesPromotedReach() && narrow) {
    CTSLOG.info(Loc::current(), "Promoted source closure: frontier=", count, ", entries=", best->roots.size(),
                ", depth=", std::ranges::max(best->metrics.depths), ", exterior_um=", best_exterior / routing.rc().dbu_per_um);
  }
  if (best) {
    nodes.insert(nodes.end(), std::make_move_iterator(best_suffix.begin()), std::make_move_iterator(best_suffix.end()));
    DiscardUnusedHubs(nodes, before, best->roots);
    if (cache->geometric_trunk && frontier.size() == 1U && best->candidate_kind == "buffered") {
      reportGeometricFeeder(input, routing, nodes, *best, frontier.front());
    }
  }
  if (narrow_routed > 0U && narrow_cap_rejections > 0U) {
    CTSLOG.info(Loc::current(), "UnifiedCluster narrow source loads: root=", input.root_net->get_name(), ", frontier=", count, ", routed=", narrow_routed,
                ", cap_rejected=", narrow_cap_rejections, ", minimum_load_pf=", narrow_min_cap_pf, ", port_limit_pf=", input.source.cap_limit_pf);
  }
  if (!input.concise && priced > 0U) {
    CTSLOG.info(Loc::current(), "Clock source closure trials: frontier=", count, ", trials=", priced,
                ", timing_s=", std::chrono::duration<double>(timing_work).count(), ", sharing_s=", std::chrono::duration<double>(sharing).count(),
                ", buffering_s=", std::chrono::duration<double>(buffer_work).count(),
                ", source_pull_s=", std::chrono::duration<double>(source_pull_work).count());
  }
  return best;
}

auto CollectMacroEscapeObstacles(const CellPlacementEnvironment& placement, const StageTimingModel& timing) -> std::vector<Rect<int>>
{
  return macroEscapeObstacles(placement, timing);
}

}  // namespace icts::clustering

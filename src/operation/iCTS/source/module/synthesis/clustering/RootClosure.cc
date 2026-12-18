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
#include <chrono>
#include <cmath>
#include <cstdint>
#include <exception>
#include <iterator>
#include <limits>
#include <map>
#include <mutex>
#include <numeric>
#include <set>
#include <sstream>
#include <tuple>
#include <unordered_map>
#include <utility>

#include "ClusterTree.hh"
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

auto loadsOf(const auto& nodes, const LoadGroup& children) -> std::vector<ClockLoad>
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
  if (!cluster.driver) {
    return local_to_global[cluster.members.front()];
  }
  for (auto& child : cluster.members) {
    const auto pulled = std::ranges::find(cluster.pulled_children, child, &PulledChild::member);
    child = local_to_global[child];
    if (pulled != cluster.pulled_children.end()) {
      ClusterNode copy{pulled->driver.load, nodes[child].children, std::move(pulled->driver), nodes[child].height};
      child = nodes.size();
      nodes.push_back(std::move(copy));
    }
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
};

auto leaf(const ClusterNode& node, const Visit& visit, ClusterSynthMetrics& metrics) -> void
{
  metrics.arrival_min_ns = std::min(metrics.arrival_min_ns, std::ranges::min(visit.arrival) + node.load.arrival_min_ns);
  metrics.arrival_max_ns = std::max(metrics.arrival_max_ns, std::ranges::max(visit.arrival) + node.load.arrival_max_ns);
  metrics.weighted_arrival_sum_ns
      += (std::midpoint(visit.arrival.front(), visit.arrival.back()) + node.load.arrival_max_ns) * static_cast<double>(node.load.sink_weight);
  for (std::size_t edge = 0U; edge < visit.arrival.size(); ++edge) {
    metrics.edge_arrival_min_ns[edge] = std::min(metrics.edge_arrival_min_ns[edge], visit.arrival[edge] + node.load.arrival_min_ns);
    metrics.edge_arrival_max_ns[edge] = std::max(metrics.edge_arrival_max_ns[edge], visit.arrival[edge] + node.load.arrival_max_ns);
  }
  metrics.depths[visit.node] = visit.depth;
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

auto sourceHopLegal(const ClusterSynthInput& input, const ClockLoad& load, double physical_cap_pf, double timing_cap_pf, double elmore_ns, std::size_t legs)
    -> bool
{
  const auto& source = input.source;
  const auto branch_count = static_cast<double>(legs);
  if (std::max(physical_cap_pf, timing_cap_pf) * branch_count > LoadConstrainedCap(source.cap_limit_pf, source.electrical.cap_forced, std::span(&load, 1U))) {
    return false;
  }
  const auto check = [&](const EdgeValues& slew, FastStaAnalysisKind analysis) {
    const auto driver = StageTimingModel::evaluateDriver(*source.liberty, slew, timing_cap_pf * branch_count, analysis);
    return driver && driverLegal(&*source.liberty, *driver, input.max_slew_ns, source.electrical.slew_ns)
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
    order.push_back({id, driver_visit.depth, arrival, point.slew_ns, point.worst_slew_ns});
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
  std::vector<ChildTiming> children;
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

  auto slot(std::size_t id, FastStaAnalysisKind analysis) -> StageEvaluation*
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
    return &(*stages[page])[id % kStagesPerPage];
  }

  void commit(std::size_t count) { _immutable_count = count; }

  std::vector<Visit> order;

 private:
  static constexpr std::size_t kStagesPerPage = 64U;
  using StagePage = std::array<StageEvaluation, kStagesPerPage>;
  std::size_t _immutable_count;
  const LoadGroup* _geometry;
  std::array<std::vector<std::unique_ptr<StagePage>>, 2U> _stages;
};

auto enqueueStage(const ClusterSynthInput& input, const auto& nodes, const ClusterNode& node, const Visit& visit, FastStaAnalysisKind analysis,
                  std::vector<Visit>& order, ClosureTimingCache* cache) -> StageRejection
{
  auto* entry = cache != nullptr ? cache->slot(visit.node, analysis) : nullptr;
  const SlewBits slew{doubleBits(visit.slew[0]), doubleBits(visit.slew[1]), doubleBits(visit.worst_slew[0]), doubleBits(visit.worst_slew[1])};
  const auto& cell = node.driver->master->driver.liberty;
  if (entry == nullptr) {
    const auto driver = priceStage(*node.driver, visit, analysis);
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
    entry->children.clear();
    const auto driver = priceStage(*node.driver, visit, analysis);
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
      entry->children.push_back(point);
    }
    entry->rejection = StageRejection::kNone;
  }
  if (entry->rejection != StageRejection::kNone) {
    return entry->rejection;
  }
  const auto invert = static_cast<std::size_t>(cell.timing_arc.negative_unate);
  const auto children = std::span(node.children);
  for (std::size_t index = 0U; index < children.size(); ++index) {
    const auto& point = entry->children[index];
    const EdgeValues arrival{visit.arrival[invert] + point.delay_ns[0], visit.arrival[1U - invert] + point.delay_ns[1]};
    order.push_back({children[index], visit.depth, arrival, point.slew_ns, point.worst_slew_ns});
  }
  return StageRejection::kNone;
}

struct ClosureVisits
{
  std::vector<Visit> late;
  std::vector<Visit> early;
  double source_wire = 0.0;
};

auto close(const ClusterSynthInput& input, const RouteEstimator& routing, const auto& nodes, const LoadGroup& roots,
           DirectClosureRejections* rejections = nullptr, std::optional<std::size_t>* failed_stage = nullptr, ClosureTimingCache* timing_cache = nullptr,
           ClosureVisits* visits = nullptr, const NetParasitics* source_route = nullptr) -> std::optional<ClusterSynthMetrics>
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
  if (std::max(route->physical_load_pf, route->timing_load_pf)
      > LoadConstrainedCap(input.source.cap_limit_pf, input.source.electrical.cap_forced, root_loads)) {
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
    if (const auto unloaded = StageTimingModel::evaluateDriver(*cell, source.slew, 0.0, FastStaAnalysisKind::kLate)) {
      metrics.intrinsic_source_delay_ns = std::max(0.0, std::ranges::max(unloaded->delay_ns));
    }
  }
  metrics.routed_wirelength_um = route->wirelength_um;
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
    if (const auto reason = enqueueStage(input, nodes, node, visit, FastStaAnalysisKind::kLate, order, timing_cache); reason != StageRejection::kNone) {
      return reject_stage(reason, visit.node);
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
    metrics.edge_arrival_min_ns.fill(std::numeric_limits<double>::infinity());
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
        for (std::size_t edge = 0U; edge < visit.arrival.size(); ++edge) {
          metrics.edge_arrival_min_ns[edge] = std::min(metrics.edge_arrival_min_ns[edge], visit.arrival[edge] + node.load.arrival_min_ns);
        }
        continue;
      }
      if (const auto reason = enqueueStage(input, nodes, node, visit, FastStaAnalysisKind::kEarly, early_order, timing_cache);
          reason != StageRejection::kNone) {
        return reject_stage(reason, visit.node);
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

auto repeaterReach(const StageTimingModel& timing, const RouteEstimator& routing, double design_slew, double distance_um, bool include_endpoint = false,
                   const ClockLoad* load = nullptr) -> double
{
  const auto& rc = routing.rc();
  double reach = 0.0;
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
    const double safe_cap = constrained(master.safe_cap_pf);
    const double span_dbu = CellSpanDbu(master.driver.geometry);
    const double reserve_pf
        = load == nullptr ? routing.fullTrackExtensionCapPf(span_dbu + span_dbu) : TrunkCapReservePf(routing, master.driver.geometry, std::span(load, 1U));
    const double hard_cap = constrained(master.hard_cap_pf) - reserve_pf;
    double hi = std::min(distance_um, master.safe_wirelength_um);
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
    reach = std::max(reach, lo);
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

  auto get(std::size_t hash, const Key& key, const auto& evaluate) -> Value
  {
    auto& bucket = _buckets[hash % _buckets.size()];
    std::lock_guard lock(bucket.mutex);
    const auto found = bucket.entries.find(key);
    if (found != bucket.entries.end()) {
      return found->second;
    }
    auto value = evaluate();
    bucket.entries.emplace(key, value);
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
                    doubleBits(load.arrival_max_ns)};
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
                        {length, include_endpoint, load ? std::optional{repeaterElectricalKey(*load)} : std::nullopt},
                        [&] { return repeaterReach(_timing, _routing, _input.max_slew_ns, length_um, include_endpoint, load); });
  }

  auto measureSourceLeg(const ClockLoad& load) -> std::shared_ptr<const NetParasitics>
  {
    const auto& access = load.access_geom;
    return _source_routes.get(pointHash(access.point), {pointKey(access.point), load.kind, doubleBits(load.pin_cap_pf), access.pin_layers},
                              [&]() -> std::shared_ptr<const NetParasitics> {
                                auto route = _routing.measure(_input.source.point, std::span(&load, 1U), _input.source.pin_layers);
                                return route ? std::make_shared<const NetParasitics>(std::move(*route)) : nullptr;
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
    return _repeaters.get(pointHash(load.access_geom.point) ^ pointHash(target), key, [&] {
      auto choice = placement.selectRepeaterAt(load, target, cap, fallback);
      return choice ? std::make_shared<const DriverChoice>(std::move(*choice)) : nullptr;
    });
  }

  auto advance(const ClockLoad& load, const Point<int>& toward, bool lateral, const auto& evaluate) -> std::optional<DriverChoice>
  {
    return _advances.get(pointHash(load.access_geom.point) ^ pointHash(toward), {repeaterLoadKey(load), pointKey(toward), lateral}, evaluate);
  }

  auto bufferedLegPrefix(const ClockLoad& load, std::span<const Point<int>> path, double first, double step, std::size_t count, SingleLoadFallback fallback,
                         const auto& evaluate) -> std::shared_ptr<const BufferedLegPrefix>
  {
    const LegPrefixKey key{repeaterLoadKey(load), {path.begin(), path.end()}, doubleBits(first), doubleBits(step), count, fallback};
    return _leg_prefixes.get(pointHash(load.access_geom.point), key, evaluate);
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

  double min_cell_span_dbu;
  double snap_budget_dbu;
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
  };

  const auto better_leg = [](const LegAttempt& a, const LegAttempt& b) -> bool {
    return std::tuple{!a.all_clean, a.suffix.size(), a.total_wire_um + a.overlap_um, a.max_snap_um}
           < std::tuple{!b.all_clean, b.suffix.size(), b.total_wire_um + b.overlap_um, b.max_snap_um};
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
    const double snap_dbu = repeater_reach.snap_budget_dbu;
    const double snapped_reach = std::max(spacing, std::midpoint(0.0, reach) - 2.0 * snap_dbu);
    const double first_reach = std::max(0.0, std::min(source_reach_dbu - snap_dbu, snapped_reach));
    const double site_limit = std::ceil(length / spacing) - 1.0;
    const double maximum = std::min(site_limit, std::max(minimum, std::ceil((length - first_reach) / snapped_reach)));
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
          if (!route || !sourceHopLegal(input, driver->load, route->physical_load_pf, route->timing_load_pf, route->elmore_ns.front(), first_hop->legs)) {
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
        return LegAttempt{std::move(suffix), all_clean && retraced_um <= max_local_snap_um, total_wire_um, result.max_snap_um, overlap_um + retraced_um,
                          std::move(paths)};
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
    clean_default = best && best->all_clean && best->overlap_um == 0.0;
    if (!best || !best->all_clean || best->overlap_um > 0.0) {
      const auto diag_path = routing.repeaterPath(input.source.point, nodes[root].load);
      if (!diag_path.empty() && diag_path != default_path) {
        if (auto attempt = evaluate_path(diag_path, fallback); attempt && (!best || better_leg(*attempt, *best))) {
          best = std::move(attempt);
        }
      }
      if (!best || !best->all_clean || best->overlap_um > 0.0) {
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
    if (best && best->overlap_um > 0.0) {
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
        if (best->all_clean && wire_bound_um >= best->total_wire_um + best->overlap_um) {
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
      const double cap_rate = std::max(rc.capacitance_per_um_pf, rc.timing_capacitance_per_um_pf);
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
                    std::map<CorridorKey, std::shared_ptr<const JoinedCorridor>>& trial_corridors) -> void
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
      if (direct[j] || paths[j].empty()) {
        continue;
      }
      const auto [fork, prefix] = corridorFork(paths[i], paths[j]);
      const auto junction = RectilinearJunction(input.source.point, paths[i].back(), paths[j].back());
      const double shared_dbu = ManhattanDbu(input.source.point, junction);
      if (junction != fork && shared_dbu > prefix) {
        pairs.emplace_back(-shared_dbu, i, j, junction);
      }
      if (prefix >= input.minimum_route_pitch_dbu) {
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
                   double source_snap_dbu = 0.0) -> LoadGroup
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
      const double cap = std::max(route->physical_load_pf, route->timing_load_pf);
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
  const double wire_cap_per_um = std::max(rc.capacitance_per_um_pf, rc.timing_capacitance_per_um_pf);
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
  double site_snap_dbu = 0.0;
  for (const auto& row : input.placementEnvironment().rows) {
    const double pitch_x = std::max(row.pitch_x_dbu, row.site_width_dbu);
    const double pitch_y = std::max(row.pitch_y_dbu, row.site_height_dbu);
    site_snap_dbu = std::max(site_snap_dbu, std::ceil(std::midpoint(0.0, pitch_x)) + std::ceil(std::midpoint(0.0, pitch_y)));
  }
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
      const double physical_wire = length > 0.0 ? rc.capacitance_per_um_pf * length + 2.0 * rc.capacitance_end_pf : 0.0;
      const double timing_wire = length > 0.0 ? rc.timing_capacitance_per_um_pf * length + 2.0 * rc.timing_capacitance_end_pf : 0.0;
      const double elmore = rc.resistance_per_um_ohm * length * (receiver.pin_cap_pf + std::midpoint(0.0, timing_wire)) * kOhmPfToNs;
      return sourceHopLegal(input, receiver, receiver.pin_cap_pf + physical_wire, receiver.pin_cap_pf + timing_wire, elmore, legs);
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
  if (!input.source.liberty || frontier.empty() || frontier.size() > EffectiveRootMaxFanout(input)) {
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
  if (roots.empty()) {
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

auto closeBufferedCandidate(const ClusterSynthInput& input, const RouteEstimator& routing, const DriverPlacement& placement, const StageTimingModel& timing,
                            ClosureNodes& nodes, const LoadGroup& frontier, CorridorSharing sharing, RootClosureCache& repeater_reach,
                            BufferedClosureTrial& trial) -> std::optional<ClosedTree>
{
  auto roots = bufferedRoots(input, routing, placement, timing, nodes, frontier, sharing, repeater_reach, trial);
  if (roots.empty()) {
    return std::nullopt;
  }
  DirectClosureRejections rejection;
  if (auto metrics = closeWithRepair(input, routing, placement, timing, nodes, roots, &rejection)) {
    metrics->used_final_buffer_level = roots != frontier;
    return ClosedTree{std::move(roots), std::move(*metrics)};
  }
  if (input.source.liberty && (trial.rejected_source_loads.empty() || roots.size() < trial.rejected_source_loads.size())) {
    trial.rejected_source_loads = loadsOf(nodes, roots);
  }
  if (rejection.cap > 0U) {
    const auto before_retry = nodes.size();
    auto snapped = bufferedRoots(input, routing, placement, timing, nodes, frontier, sharing, repeater_reach, trial, sourceSnapDbu(input, timing));
    if (!snapped.empty()) {
      if (auto metrics = closeWithRepair(input, routing, placement, timing, nodes, snapped)) {
        metrics->used_final_buffer_level = snapped != frontier;
        return ClosedTree{std::move(snapped), std::move(*metrics)};
      }
    }
    nodes.resize(before_retry);
  }
  if (roots.size() == 1U) {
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

auto entranceHopBudget(RootClosureCache& cache, const ClockLoad& load, double distance_um) -> std::size_t
{
  constexpr std::size_t min_hops = 128U;
  constexpr std::size_t max_hops = 4096U;
  if (!std::isfinite(distance_um)) {
    return max_hops;
  }
  const double reach_um = cache.reach(distance_um, &load);
  if (reach_um <= 0.0) {
    return min_hops;
  }
  // Grid snapping, endpoint capacitance, and obstructions can shorten a hop.
  // Use the route length and receiver-specific reach to budget a long leg.
  return static_cast<std::size_t>(std::clamp(std::ceil(4.0 * distance_um / reach_um), static_cast<double>(min_hops), static_cast<double>(max_hops)));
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
  for (double step = reach; step >= min_step; step /= 2.0) {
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
                          ClosureNodes& nodes, RootClosureCache& cache, LoadGroup& roots, const auto& select, const auto& append) -> bool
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
    const auto hop_budget = std::max(entranceHopBudget(cache, nodes[pair[0]].load, distance_um), entranceHopBudget(cache, nodes[pair[1]].load, distance_um));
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
          entry = source_progress.emplace(id, SourceLegProgress{entranceHopBudget(cache, load, old_distance.first), {load.access_geom.point}}).first;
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
                   ClosureNodes& nodes, const LoadGroup& frontier, RootClosureCache& repeater_reach) -> std::optional<ClosedTree>
{
  const auto before = nodes.size();
  std::optional<ClosedTree> best;
  std::vector<ClusterNode> suffix;
  BufferedClosureTrial trial;
  const bool shares_port_corridor = input.source.default_port_cap_budget && !input.source.liberty;
  const auto retain = [&](std::optional<ClosedTree> candidate, ClosureNodes& candidate_nodes) {
    if (candidate && (!best || BetterClosure(*candidate, *best, input.target_skew_ns, true))) {
      best = std::move(candidate);
      suffix = candidate_nodes.takeSuffix(before);
    }
    candidate_nodes.resize(before);
  };
  if (!omp_in_parallel() && Wrapper::queryParallelWorkerCount() > 1U && frontier.size() > 1U) {
    ClosureTimingCache timing_cache(before);
    auto separate_nodes = nodes.fork(nodes.timingCache() ? &timing_cache : nullptr);
    BufferedClosureTrial separate_trial;
    std::array<std::optional<ClosedTree>, 2U> results;
    std::array<std::exception_ptr, 2U> errors;
#pragma omp parallel for schedule(static) num_threads(2)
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
  if (!best) {
    best = closeElectricalBuffered(input, routing, placement, timing, nodes, frontier, repeater_reach);
    if (!best && input.source.liberty) {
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

enum class SourcePull : std::uint8_t
{
  kWithinLoads,
  kTowardSource
};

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
    std::tuple<double, double, double, double> rank;
    bool partial;
  };
  for (const auto& [index, anchor, origin, original_wire, area_limit] : legs) {
    const auto id = roots[index];
    const auto children = nodes[id].children;
    const auto child_loads = loadsOf(nodes, children);
    const auto polarity = nodes[id].load.polarity;
    auto& counts = isLeafDriver(nodes, nodes[id]) ? stats.leaf : stats.trunk;
    std::optional<Trial> winner;
    const auto evaluate = [&](const Point<int>& point) -> void {
      auto moved = placement.selectRobustAt(child_loads, polarity, point);
      if (!moved || moved->pin_access_detours > nodes[id].driver->pin_access_detours || (within_loads && moved->master->driver.liberty.area_um2 > area_limit)) {
        return;
      }
      const auto leg = routing.measure(input.source.point, std::span(&moved->load, 1U), input.source.pin_layers);
      if (!leg || leg->wirelength_um >= original_wire) {
        return;
      }
      const auto rank = std::tuple{leg->wirelength_um, moved->route.wirelength_um + leg->wirelength_um, moved->load.arrival_max_ns,
                                   within_loads ? 0.0 : moved->master->driver.liberty.area_um2};
      if (!winner || rank < winner->rank) {
        winner = Trial{std::move(*moved), rank, point != anchor};
      }
    };

    evaluate(anchor);
    const auto mid = midpoint(origin, anchor);
    if (!within_loads) {
      const auto near_source = midpoint(mid, anchor);
      if (near_source != origin && near_source != mid && near_source != anchor) {
        evaluate(near_source);
      }
    }
    if (mid != origin && mid != anchor) {
      evaluate(mid);
    }
    const auto quarter = midpoint(origin, mid);
    if (quarter != origin && quarter != mid && quarter != anchor) {
      evaluate(quarter);
    }
    if (winner) {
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
    if (!upstream || std::max(upstream->physical_load_pf, upstream->timing_load_pf) > source_cap) {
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

auto addRejections(DirectClosureRejections& total, const DirectClosureRejections& local) -> void
{
  for (const auto reason :
       {&DirectClosureRejections::fanout, &DirectClosureRejections::polarity, &DirectClosureRejections::route, &DirectClosureRejections::cap,
        &DirectClosureRejections::driver_model, &DirectClosureRejections::driver_slew, &DirectClosureRejections::child_slew}) {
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
    if (preserves(driver)) {
      const auto height = parentHeight(nodes, flattened);
      return ClusterNode{driver->load, std::move(flattened), std::move(driver), height};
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
  driver.load.arrival_min_ns = std::numeric_limits<double>::infinity();
  driver.load.arrival_max_ns = -driver.load.arrival_min_ns;
  for (std::size_t i = 0; i < children.size(); ++i) {
    const auto& load = nodes[children[i]].load;
    driver.load.arrival_min_ns = std::min(driver.load.arrival_min_ns, proof.child_delays[i].min_ns + load.arrival_min_ns);
    driver.load.arrival_max_ns = std::max(driver.load.arrival_max_ns, proof.child_delays[i].max_ns + load.arrival_max_ns);
  }
  return driver;
}

struct CompactionDelta
{
  long double area = 0.0L;
  long double wire = 0.0L;
  std::ptrdiff_t early_drivers = 0;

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
  // The local IDs also capture arrival windows used to rank placements,
  // and the grandchildren a join or bypass would reparent.
  LoadGroup children;
  LoadGroup path;
  std::optional<std::size_t> stable_suffix;
  std::optional<std::pair<std::size_t, std::size_t>> arrival_dependency;
  LoadGroup source_geometry;
  Point<int> upstream;
  bool memoizable = true;
};

}  // namespace

auto CompactClosedTree(const ClusterSynthInput& input, const RouteEstimator& routing, const DriverPlacement& initial_placement, const StageTimingModel& timing,
                       std::vector<ClusterNode>& nodes, ClosedTree& tree, ClosureMemoization reuse) -> void
{
  const auto before = nodes.size();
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
  LoadGroup parents, order, geometry, stable_path, late_index, early_index;
  ClosureTimingCache timing_cache(before, memoize ? &geometry : nullptr);
  std::vector<Visit> local_order;
  std::unordered_map<std::size_t, StableRecertification> recertifications;
  using DeadCompactions = std::unordered_map<std::size_t, DeadCompaction>;
  enum class BypassPlacement : std::size_t
  {
    kOriginal,
    kFacing,
    kMiddle,
    kMerge,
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
    auto [entry, fresh] = recertifications.try_emplace(geometry[id]);
    auto& proof = entry->second;
    if (fresh) {
      const auto& node = nodes[id];
      const auto& driver = *node.driver;
      const auto certified = placement.repositionRobustAt(driver, loadsOf(nodes, node.children), driver.output, &proof.child_delays);
      proof.stable = certified && stableDriver(driver, *certified);
    }
    return proof;
  };
  enum CandidateKind : unsigned char
  {
    kJoinCandidate = 1U,
    kBypassCandidate = 2U,
  };
  std::vector<unsigned char> candidate_kinds;
  candidate_kinds.reserve(before);
  LoadGroup join_candidates;
  LoadGroup bypass_candidates;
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
    order = tree.roots;
    std::ptrdiff_t early_drivers = 0;
    if (memoize) {
      stable_path.resize(nodes.size());
    }
    for (const auto root : tree.roots) {
      parents[root] = no_parent;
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
                                           && (node.children.size() <= kMinBranchFanout || nodes[parent].children.size() <= 1U)) {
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
    if (memoize) {
      const auto index_visits = [&](const std::vector<Visit>& visits, LoadGroup& indices) {
        indices.resize(nodes.size());
        for (std::size_t index = 0; index < visits.size(); ++index) {
          indices[visits[index].node] = index;
        }
      };
      index_visits(baseline.late, late_index);
      index_visits(baseline.early, early_index);
    }
    const auto known_dead = [&](const auto& failures, std::size_t key, std::size_t id, const Point<int>& upstream) {
      const auto found = failures.find(key);
      if (found == failures.end() || found->second.upstream != upstream || found->second.children != nodes[id].children) {
        return false;
      }
      const auto& failure = found->second;
      if (!failure.source_geometry.empty()
          && !std::ranges::equal(failure.source_geometry, tree.roots | std::views::transform([&](const auto root) { return geometry[root]; }))) {
        return false;
      }
      for (std::size_t i = 0; i < failure.path.size(); ++i) {
        if (id == no_parent || geometry[id] != failure.path[i] || (failure.stable_suffix == i && !stable_path[id])
            || (failure.arrival_dependency && failure.arrival_dependency->first == i && failure.arrival_dependency->second != id)) {
          return false;
        }
        id = parents[id];
      }
      return true;
    };
    const auto legal_subtree = [&](std::size_t replacement, Visit incoming, FastStaAnalysisKind analysis) {
      incoming.node = replacement;
      local_order.assign(1, incoming);
      for (std::size_t i = 0; i < local_order.size(); ++i) {
        const auto visit = local_order[i];
        const auto& node = nodes[visit.node];
        if (node.driver && enqueueStage(input, nodes, node, visit, analysis, local_order, &timing_cache) != StageRejection::kNone) {
          return false;
        }
      }
      return true;
    };
    const auto try_replacement = [&](std::size_t original_id, LoadGroup trial_children, std::optional<DriverChoice> driver, std::size_t trial_start,
                                     CompactionDelta delta, DeadCompaction& failure) {
      if (!driver) {
        return false;
      }
      auto old_id = original_id;
      auto depth = std::size_t{0};
      bool replay_ancestors = false;
      bool reused_driver = false;
      while (driver) {
        const auto replacement = nodes.size();
        const auto height = parentHeight(nodes, trial_children);
        nodes.push_back({driver->load, std::move(trial_children), std::move(driver), height});
        const auto ancestor = parents[old_id];
        if (memoize) {
          // Only the copied ancestors retain the geometry identity. Their
          // ordered child loads are congruent, even if a child now has a new ID.
          geometry.resize(replacement + 1U, no_parent);
          geometry[replacement] = reused_driver ? geometry[old_id] : no_parent;
          if (!replay_ancestors) {
            if (depth == failure.path.size()) {
              failure.path.push_back(geometry[old_id]);
            }
            delta.add(*nodes[old_id].driver, -1);
            delta.add(*nodes[replacement].driver, 1);
            if (stable_path[old_id] && physicallyCongruentLoad(nodes[old_id].load, nodes[replacement].load)) {
              if (provablyIncreases(delta.area, initial_area, initial_count) || provablyIncreases(delta.wire, initial_wire, initial_count)) {
                failure.stable_suffix = std::min(failure.stable_suffix.value_or(depth), depth);
                break;
              }
              const bool run_early = needsSeparateEarlyTiming(input.source) || early_drivers + delta.early_drivers > 0;
              if ((!baseline.late.empty() && !legal_subtree(replacement, baseline.late[late_index[old_id]], FastStaAnalysisKind::kLate))
                  || (run_early && !baseline.early.empty() && !legal_subtree(replacement, baseline.early[early_index[old_id]], FastStaAnalysisKind::kEarly))) {
                // Another edit may change the incoming slew or this subtree.
                failure.memoizable = false;
                break;
              }
              replay_ancestors = true;
            }
          }
        }
        if (ancestor == no_parent) {
          auto roots = tree.roots;
          std::ranges::replace(roots, old_id, replacement);
          std::optional<NetParasitics> source_route;
          if (memoize && !replay_ancestors) {
            if (provablyIncreases(delta.area, initial_area, initial_count)) {
              break;
            }
            source_route = routing.measure(input.source.point, loadsOf(nodes, roots), input.source.pin_layers);
            if (!source_route || provablyIncreases(delta.wire + source_route->wirelength_um - baseline.source_wire, initial_wire, initial_count)) {
              // Source routing depends on the unchanged root loads as
              // well as the candidate, but not on the tree's timing.
              failure.source_geometry.clear();
              for (const auto root : tree.roots) {
                failure.source_geometry.push_back(geometry[root]);
              }
              break;
            }
          }
          if (auto metrics = close(input, routing, nodes, roots, nullptr, nullptr, memoize ? &timing_cache : nullptr, memoize ? &trial_visits : nullptr,
                                   source_route ? &*source_route : nullptr);
              metrics && metrics->buffer_area_um2 < tree.metrics.buffer_area_um2 && std::ranges::equal(metrics->depths, tree.metrics.depths, std::less_equal{})
              && (ShouldDropRootRepeater(*metrics, tree.metrics, input.target_skew_ns)
                  || (std::ranges::count(metrics->internal_fanouts, 1U) < std::ranges::count(tree.metrics.internal_fanouts, 1U)
                      && metrics->routed_wirelength_um < tree.metrics.routed_wirelength_um
                      && metrics->skewNs() <= std::max(tree.metrics.skewNs(), input.target_skew_ns)))) {
            metrics->used_final_buffer_level = tree.metrics.used_final_buffer_level;
            tree.metrics = std::move(*metrics);
            tree.roots = std::move(roots);
            if (memoize) {
              // Congruent ancestors already share cached electrical timing.
              // Give freshly priced stages identities only when committed.
              for (std::size_t id = trial_start; id < geometry.size(); ++id) {
                if (geometry[id] == no_parent) {
                  geometry[id] = next_geometry++;
                }
              }
              timing_cache.commit(next_geometry);
              std::swap(baseline, trial_visits);
            }
            return true;
          }
          failure.memoizable = false;
          break;
        }
        trial_children = nodes[ancestor].children;
        std::ranges::replace(trial_children, old_id, replacement);
        const auto& original = *nodes[ancestor].driver;
        reused_driver = memoize && physicallyCongruentLoad(nodes[old_id].load, nodes[replacement].load) && recertify_geometry(ancestor).stable;
        if (reused_driver) {
          driver = withRecertifiedArrival(nodes[ancestor], nodes, trial_children, recertify_geometry(ancestor));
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
      if (memoize) {
        geometry.resize(trial_start);
      }
      return false;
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
        dead_joins.insert_or_assign(geometry[parent], std::move(failure));
      }
      return false;
    };
    if (std::ranges::any_of(join_candidates | std::views::reverse, join_repeaters)) {
      changed = true;
      continue;
    }
    for (const auto id : bypass_candidates | std::views::reverse) {
      const auto parent = parents[id];
      const auto& removed = nodes[id];
      const auto upstream = parents[parent] == no_parent ? input.source.point : nodes[parents[parent]].driver->output;
      std::array<bool, static_cast<std::size_t>(BypassPlacement::kCount)> dead{};
      if (memoize) {
        for (std::size_t variant = 0U; variant < dead.size(); ++variant) {
          dead[variant] = known_dead(dead_bypasses[variant], geometry[id], parent, upstream);
        }
        if (std::ranges::all_of(dead, std::identity{})) {
          continue;
        }
      }
      auto children = nodes[parent].children;
      if (children.size() - 1U + removed.children.size() > input.max_fanout) {
        continue;
      }
      std::erase(children, id);
      children.insert(children.end(), removed.children.begin(), removed.children.end());
      const auto loads = loadsOf(nodes, children);
      const auto parent_driver = *nodes[parent].driver;
      const auto bbox = LoadBounds(loads);
      const auto facing = bbox.clamp(upstream);
      CompactionDelta delta;
      if (memoize) {
        delta.add(*removed.driver, -1);
      }
      const auto trial_start = nodes.size();
      const auto try_bypass = [&](BypassPlacement variant, const auto& select) {
        const auto slot = static_cast<std::size_t>(variant);
        if (dead[slot]) {
          return false;
        }
        DeadCompaction failure{.upstream = upstream};
        if (memoize) {
          failure.children = nodes[parent].children;
          failure.path.push_back(geometry[parent]);
        }
        if (try_replacement(parent, children, select(), trial_start, delta, failure)) {
          return true;
        }
        if (memoize && failure.memoizable) {
          dead_bypasses[slot].insert_or_assign(geometry[id], std::move(failure));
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
        if (const auto found = facing_failures.find(key); found != facing_failures.end() && known_dead(facing_failures, key, parent, upstream)) {
          dead_bypasses[static_cast<std::size_t>(BypassPlacement::kMiddle)].insert_or_assign(key, found->second);
        }
        return false;
      };
      changed = try_bypass(BypassPlacement::kOriginal, [&] { return placement.repositionRobustAt(parent_driver, loads, parent_driver.output); })
                || try_bypass(BypassPlacement::kFacing, [&] { return placement.selectAt(loads, parent_driver.load.polarity, facing); }) || try_middle()
                || try_bypass(BypassPlacement::kMerge, [&] { return placement.selectMerge(loads, parent_driver.load.polarity); });
      if (changed) {
        break;
      }
    }
  }
  DiscardUnusedHubs(nodes, before, tree.roots);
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

auto BetterClosure(const ClosedTree& candidate, const ClosedTree& incumbent, double target_skew_ns, bool prioritize_depth) -> bool
{
  if (prioritize_depth && target_skew_ns > 0.0) {
    const auto meets_target = [&](const ClusterSynthMetrics& metrics) { return metrics.skewNs() <= target_skew_ns + kClosureTolerance; };
    if (meets_target(candidate.metrics) && meets_target(incumbent.metrics)
        && std::ranges::max(candidate.metrics.depths) == std::ranges::max(incumbent.metrics.depths)
        && ((candidate.candidate_kind == "direct_wide") != (incumbent.candidate_kind == "direct_wide"))) {
      // An optional wider partition at the same legal depth must earn its
      // extra hubs under the existing area-delay admission rule.
      return BetterClosure(candidate, incumbent);
    }
    const auto cost = [&](const ClusterSynthMetrics& metrics) {
      const double skew = metrics.skewNs();
      const bool over_target = !meets_target(metrics);
      const auto depth = over_target ? 0U : std::ranges::max(metrics.depths);
      const auto mean = metrics.weighted_arrival_sum_ns / static_cast<double>(std::max(std::size_t{1}, metrics.terminal_count));
      return std::tuple{over_target,
                        over_target ? skew : 0.0,
                        depth,
                        metrics.arrival_max_ns,
                        mean,
                        metrics.buffer_area_um2,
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
                           RootClosureCache* cache, SingleLoadFallback fallback = SingleLoadFallback::kDisallow) -> std::optional<RepeaterCandidate>
{
  const auto dbu = routing.rc().dbu_per_um;
  const auto cap = std::numeric_limits<double>::infinity();
  auto driver = cache ? cache->repeater(placement, load, target, cap, fallback) : placement.selectRepeaterAt(load, target, cap, fallback);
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
  // Preserve default in-core legs with positive progress; only check equal-L1 fallback paths
  // when a target falls outside placement coverage or fails net-positive progress.
  for (auto tracks = static_cast<std::int64_t>(std::floor(hop / min_progress_um)); tracks > 0; tracks /= 2) {
    const double step_dbu = static_cast<double>(tracks) * input.minimum_route_pitch_dbu;
    const auto default_pt = pathPoint(path, distances, distances.back() - step_dbu);
    auto default_cand = evaluateRepeaterPoint(routing, placement, load, toward, default_pt, placement_region, baseline_um, min_progress_um, cache);
    if (!best && default_cand && default_cand->in_region && default_cand->net_positive) {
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
        consider(evaluateRepeaterPoint(routing, placement, load, toward, *diag_pt, placement_region, baseline_um, min_progress_um, cache));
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
        consider(evaluateRepeaterPoint(routing, placement, load, toward, alt_pt, placement_region, baseline_um, min_progress_um, cache));
        if (best && best->clean) {
          return std::move(best->driver);
        }
      }
    }

    if (best && best->net_positive) {
      return std::move(best->driver);
    }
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
  for (std::size_t probe = 0U; probe <= 8U; ++probe) {
    const double step_um = max_span_um > start_um ? std::lerp(start_um, max_span_um, static_cast<double>(probe) / 8.0) : start_um;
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

auto RecoverSourceClosure(const ClusterSynthInput& input, const RouteEstimator& routing, const DriverPlacement& placement, const StageTimingModel& timing,
                          std::vector<ClusterNode>& nodes, const LoadGroup& frontier) -> std::optional<ClosedTree>
{
  if (!input.source.liberty || frontier.empty() || frontier.size() > input.max_fanout) {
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

auto AppendCluster(std::vector<ClusterNode>& nodes, PlacedCluster& cluster, std::span<const std::size_t> local_to_global) -> std::size_t
{
  return appendCluster(nodes, cluster, local_to_global);
}

auto BuildTreeLevel(const ClusterSynthInput& input, const StageTimingModel& timing, const RouteEstimator& routing, const DriverPlacement& placement,
                    std::span<const ClusterNode> nodes, TreeLevel& level, AssignmentWork& work) -> bool
{
  for (std::size_t phase = 0U; phase < level.cohorts.size(); ++phase) {
    const auto& cohort = level.cohorts[phase];
    if (cohort.empty()) {
      continue;
    }
    const ClusterHuddler huddler(nodes, cohort, timing, routing, input.minimum_route_pitch_dbu);
    auto groups = BuildClusterLevel(loadsOf(nodes, cohort), timing, routing, placement, {input.max_fanout, input.source.polarity}, work, &huddler);
    if (!groups) {
      return false;
    }
    level.clusters[phase] = std::move(*groups);
  }
  return true;
}

auto CloseTree(const ClusterSynthInput& input, const RouteEstimator& routing, const DriverPlacement& placement, const StageTimingModel& timing,
               std::vector<ClusterNode>& nodes, const LoadGroup& frontier, AssignmentWork& work, const TreeLevel* level,
               DirectClosureRejections* direct_rejections, RootClosureCache* cache, ClosureMemoization reuse) -> std::optional<ClosedTree>
{
  const auto count = frontier.size();
  const std::size_t fanout = EffectiveRootMaxFanout(input);
  if (frontier.empty()) {
    return std::nullopt;
  }
  const bool needs_level = count > fanout;
  std::size_t group_count = 0U;
  std::size_t base_hubs = 0U;
  if (needs_level) {
    if (level == nullptr) {
      return std::nullopt;
    }
    const auto deferred = count - level->cohorts[0].size() - level->cohorts[1].size();
    group_count = level->clusters[0].size() + level->clusters[1].size() + deferred;
    const bool one_level = CanCloseFrontier(count, fanout);
    if (group_count >= (one_level ? fanout : kMinBranchFanout * fanout)) {
      return std::nullopt;
    }
    base_hubs = countHubs(level->clusters[0]) + countHubs(level->clusters[1]);
  }

  const auto before = nodes.size();
  std::optional<ClosedTree> best;
  std::vector<ClusterNode> best_suffix;
  std::optional<std::size_t> frontier_drivers;
  std::size_t priced = 0U;
  std::chrono::steady_clock::duration timing_work{};
  std::chrono::steady_clock::duration buffer_work{};
  std::chrono::steady_clock::duration source_pull_work{};
  std::chrono::steady_clock::duration sharing{};
  const auto workers = static_cast<int>(Wrapper::queryParallelWorkerCount());
  ClosureTimingCache serial_timing_cache(before);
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
    auto& [roots, kind, hubs, pulls, wide_l2, suffix, candidate, rejection, absorbed, buffered, trial_timing, trial_buffer, trial_pull, trial_sharing,
           was_priced, evaluated, error] = trial;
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
      for (auto id = before; id < hub_end; ++id) {
        // Pulled child copies already contributed to the parent's timing.
        if (std::ranges::find(roots, id) != roots.end()) {
          absorbed |= absorbBuiltChildren(placement, nodes, id, input.max_fanout, input.target_skew_ns);
          applyHubPull(nodes, id, evaluateHubPull(routing, placement, nodes, id, input.target_skew_ns), pulls, true);
        }
      }
    }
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
        pullSourceRoots(input, routing, placement, nodes, pulled_roots, origins, rescue_pulls, mode);
        if (pulled_roots == roots) {
          pulls += rescue_pulls;
          return;
        }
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
        if (kind != "direct_wide" && kind != "embedded_entrance" && kind != "source_corridor") {
          const auto buffer_started = std::chrono::steady_clock::now();
          candidate = closeBuffered(input, routing, placement, timing, nodes, roots, repeater_reach);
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
      candidate->pulls = pulls;
      suffix = nodes.takeSuffix(before);
    }
  };
  const auto retain = [&](Trial& trial) {
    priced += trial.priced;
    timing_work += trial.timing;
    buffer_work += trial.buffer;
    source_pull_work += trial.source_pull;
    sharing += trial.sharing;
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
    if (eligible && (!best || BetterClosure(*candidate, *best, input.target_skew_ns, true))) {
      best = std::move(candidate);
      best_suffix = std::move(trial.suffix);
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
    Trial trial{
        .roots = std::move(roots), .kind = kind, .hubs = hubs, .pulls = pulls, .wide_l2 = wide_l2, .suffix = {}, .candidate = {}, .rejection = {}, .error = {}};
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
    if (pending.size() >= static_cast<std::size_t>(workers) * 4U) {
      flush_trials();
    }
    return cap_rejected;
  };

  if (!needs_level) {
    price(frontier, "direct");
    const bool direct_legal = best && best->candidate_kind == "direct";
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
  } else if (level != nullptr) {
    tryLevelClosures(input, routing, placement, timing, nodes, frontier, *level, group_count, base_hubs, work, price);
  }
  flush_trials();
  if (best) {
    nodes.insert(nodes.end(), std::make_move_iterator(best_suffix.begin()), std::make_move_iterator(best_suffix.end()));
    DiscardUnusedHubs(nodes, before, best->roots);
  }
  if (input.loads.size() >= 1024U && priced > 0U) {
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

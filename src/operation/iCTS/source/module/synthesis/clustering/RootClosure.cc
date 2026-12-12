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

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <iterator>
#include <limits>
#include <numeric>
#include <tuple>
#include <unordered_map>
#include <utility>

#include "ClusterTree.hh"
#include "Logger.hh"
#include "wire/ClockRouteSegmentRC.hh"

namespace icts::clustering {
namespace {

constexpr std::size_t kMinBranchFanout = 2U;

auto loadsOf(std::span<const ClusterNode> nodes, const LoadGroup& children) -> std::vector<ClockLoad>
{
  std::vector<ClockLoad> loads;
  loads.reserve(children.size());
  for (const auto child : children) {
    loads.push_back(nodes[child].load);
  }
  return loads;
}

auto boundsOf(std::span<const ClockLoad> loads) -> Rect<int>
{
  auto low = loads.front().access_geom.point;
  auto high = low;
  for (const auto& load : loads) {
    const auto& point = load.access_geom.point;
    low = {std::min(low.get_x(), point.get_x()), std::min(low.get_y(), point.get_y())};
    high = {std::max(high.get_x(), point.get_x()), std::max(high.get_y(), point.get_y())};
  }
  return {low.get_x(), low.get_y(), high.get_x(), high.get_y()};
}

auto midpoint(const Point<int>& origin, const Point<int>& anchor) -> Point<int>
{
  return {std::midpoint(origin.get_x(), anchor.get_x()), std::midpoint(origin.get_y(), anchor.get_y())};
}

auto isLeafDriver(std::span<const ClusterNode> nodes, const ClusterNode& driver) -> bool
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
};

auto leaf(const ClusterNode& node, const Visit& visit, ClusterSynthMetrics& metrics) -> void
{
  metrics.arrival_min_ns = std::min(metrics.arrival_min_ns, std::ranges::min(visit.arrival) + node.load.arrival_min_ns);
  metrics.arrival_max_ns = std::max(metrics.arrival_max_ns, std::ranges::max(visit.arrival) + node.load.arrival_max_ns);
  for (std::size_t edge = 0U; edge < visit.arrival.size(); ++edge) {
    metrics.edge_arrival_min_ns[edge] = std::min(metrics.edge_arrival_min_ns[edge], visit.arrival[edge] + node.load.arrival_min_ns);
    metrics.edge_arrival_max_ns[edge] = std::max(metrics.edge_arrival_max_ns[edge], visit.arrival[edge] + node.load.arrival_max_ns);
  }
  metrics.depths[visit.node] = visit.depth;
  metrics.load_slews_ns[visit.node] = visit.slew;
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

auto enqueueLoads(std::span<const ClusterNode> nodes, std::span<const std::size_t> children, const NetParasitics& route, const Visit& driver_visit,
                  const DriverTiming& timing, const FastStaLibertyCell* cell, std::vector<Visit>& order) -> bool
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
    order.push_back({id, driver_visit.depth, arrival, point.slew_ns});
  }
  return true;
}

auto close(const ClusterSynthInput& input, const RouteEstimator& routing, std::span<const ClusterNode> nodes, const LoadGroup& roots,
           DirectClosureRejections* rejections = nullptr) -> std::optional<ClusterSynthMetrics>
{
  const auto reject = [&](std::size_t DirectClosureRejections::* reason) -> std::optional<ClusterSynthMetrics> {
    if (rejections != nullptr) {
      ++(rejections->*reason);
    }
    return std::nullopt;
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
  const auto route = routing.measure(input.source.point, root_loads, input.source.pin_layers);
  if (!route) {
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
  metrics.depths.resize(input.loads.size());
  metrics.load_slews_ns.resize(input.loads.size());
  metrics.checked_net_count = 1U;
  std::vector<Visit> order;
  order.reserve(nodes.size());
  if (!enqueueLoads(nodes, roots, *route, source, *root_driver, cell, order)) {
    return reject(&DirectClosureRejections::child_slew);
  }
  for (std::size_t index = 0U; index < order.size(); ++index) {
    auto visit = order[index];
    const auto& node = nodes[visit.node];
    if (!node.driver) {
      leaf(node, visit, metrics);
      continue;
    }
    const auto& driver_cell = node.driver->master->driver.liberty;
    run_early |= driver_cell.timing_arcs.size() > 1U;
    const auto& branch = node.driver->route;
    const auto driver = StageTimingModel::evaluateDriver(driver_cell, visit.slew, branch.timing_load_pf, FastStaAnalysisKind::kLate);
    ++visit.depth;
    if (!driver) {
      return reject(&DirectClosureRejections::driver_model);
    }
    if (!driverLegal(&driver_cell, *driver, input.max_slew_ns, node.driver->master->driver.output_limits.slew_ns)) {
      return reject(&DirectClosureRejections::driver_slew);
    }
    if (!enqueueLoads(nodes, node.children, branch, visit, *driver, &driver_cell, order)) {
      return reject(&DirectClosureRejections::child_slew);
    }
    const bool is_leaf = std::ranges::none_of(node.children, [&](auto id) -> bool { return nodes[id].driver.has_value(); });
    (is_leaf ? metrics.leaf_fanouts : metrics.internal_fanouts).push_back(node.children.size());
    metrics.routed_wirelength_um += branch.wirelength_um;
    metrics.buffer_area_um2 += driver_cell.area_um2;
    ++metrics.checked_net_count;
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
    metrics.load_early_slews_ns.resize(input.loads.size());
    order.clear();
    if (!enqueueLoads(nodes, roots, *route, early_source, *early_root, cell, order)) {
      return reject(&DirectClosureRejections::child_slew);
    }
    for (std::size_t index = 0U; index < order.size(); ++index) {
      const auto& visit = order[index];
      const auto& node = nodes[visit.node];
      if (!node.driver) {
        metrics.arrival_min_ns = std::min(metrics.arrival_min_ns, std::ranges::min(visit.arrival) + node.load.arrival_min_ns);
        for (std::size_t edge = 0U; edge < visit.arrival.size(); ++edge) {
          metrics.edge_arrival_min_ns[edge] = std::min(metrics.edge_arrival_min_ns[edge], visit.arrival[edge] + node.load.arrival_min_ns);
        }
        metrics.load_early_slews_ns[visit.node] = visit.slew;
        continue;
      }
      const auto& driver_cell = node.driver->master->driver.liberty;
      const auto& branch = node.driver->route;
      const auto driver = StageTimingModel::evaluateDriver(driver_cell, visit.slew, branch.timing_load_pf, FastStaAnalysisKind::kEarly);
      if (!driver) {
        return reject(&DirectClosureRejections::driver_model);
      }
      if (!driverLegal(&driver_cell, *driver, input.max_slew_ns, node.driver->master->driver.output_limits.slew_ns)) {
        return reject(&DirectClosureRejections::driver_slew);
      }
      if (!enqueueLoads(nodes, node.children, branch, visit, *driver, &driver_cell, order)) {
        return reject(&DirectClosureRejections::child_slew);
      }
    }
  }
  return metrics;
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
    auto groups = BuildClusterLevel(loadsOf(nodes, ids), timing, routing, placement, options, work);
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
  LoadGroup deferred;
  deferred.reserve(frontier.size() - same.size() - inverted.size());
  for (const auto id : frontier) {
    const auto& cohort = nodes[id].load.polarity == input.source.polarity ? same : inverted;
    if (std::ranges::find(cohort, id) == cohort.end()) {
      deferred.push_back(id);
    }
  }

  const auto append_other_roots = [&](LoadGroup& roots) -> void {
    for (auto cluster : inverted_groups) {
      roots.push_back(AppendCluster(nodes, cluster, inverted));
    }
    roots.insert(roots.end(), deferred.begin(), deferred.end());
  };
  const auto other_roots = inverted_groups.size() + deferred.size();
  if (!CanCloseFrontier(frontier.size(), fanout)) {
    if (other_roots >= fanout) {
      return;
    }
    const auto l1_count = fanout - other_roots;
    const auto l2_count = kMinBranchFanout * l1_count;
    if (group_count >= l2_count || l2_count > same.size() / kMinBranchFanout) {
      return;
    }
    const auto before = nodes.size();
    DriverAnchorPullStats pulls;
    const auto build_stage = [&](const LoadGroup& children, std::size_t count) -> LoadGroup {
      auto groups = BuildClusterLevel(loadsOf(nodes, children), timing, routing, placement, {input.max_fanout, input.source.polarity, count}, work);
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
    for (auto id = first_other, end = nodes.size(); id < end; ++id) {
      PullDriverAnchors(routing, placement, nodes, id, pulls, true, input.target_skew_ns);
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
    const auto same_groups = BuildClusterLevel(same_loads, timing, routing, placement, {input.max_fanout, input.source.polarity, minimum}, work);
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

auto repeaterReach(const StageTimingModel& timing, const ClockRouteSegmentRc& rc, double design_slew, double distance_um) -> double
{
  const double robust_slew = std::min(timing.robustSlewLimit(), design_slew);
  double reach = 0.0;
  for (const auto& master : timing.masters()) {
    const auto& cell = master.driver.liberty;
    if (!cell.timing_arc.positive_unate) {
      continue;
    }
    const double slew = std::min(master.safe_input_slew_ns, robust_slew);
    double lo = 0.0;
    double hi = std::min(distance_um, master.safe_wirelength_um);
    // Find a hop with a self-consistent slew budget for successive repeaters.
    while (hi - lo > 1.0 / rc.dbu_per_um) {
      const double len = std::midpoint(lo, hi);
      const double wire_cap = rc.timing_capacitance_per_um_pf * len + rc.timing_capacitance_end_pf;
      const auto driver = StageTimingModel::evaluateDriver(cell, {slew, slew}, cell.input_cap_pf + wire_cap, FastStaAnalysisKind::kLate);
      const double elmore = rc.resistance_per_um_ohm * len * (cell.input_cap_pf + wire_cap * 0.5) * icts::kOhmPfToNs;
      if (driver && driverLegal(&cell, *driver, robust_slew)
          && std::ranges::max(StageTimingModel::evaluateChild(*driver, elmore, &cell).worst_slew_ns) <= slew) {
        lo = len;
      } else {
        hi = len;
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

auto targetInPlacementRegion(const std::optional<Rect<int>>& region, const Point<int>& target) -> bool
{
  return !region.has_value() || region->contains(target);
}

auto bufferLeg(const ClusterSynthInput& input, const RouteEstimator& routing, const DriverPlacement& placement, const StageTimingModel& timing,
               std::vector<ClusterNode>& nodes, std::size_t root, double source_reach_dbu, double source_cap_share) -> std::optional<std::size_t>
{
  const auto dbu = routing.rc().dbu_per_um;
  const double min_progress_um = input.minimum_route_pitch_dbu / dbu;
  const auto direct = routing.measure(input.source.point, std::span(&nodes[root].load, 1U), input.source.pin_layers);
  const auto placement_region = placementRegionBounds(input.placement);

  struct LegAttempt
  {
    std::vector<ClusterNode> suffix;
    std::size_t root_child = 0U;
    bool all_clean = false;
    double total_wire_um = std::numeric_limits<double>::infinity();
    double max_snap_um = std::numeric_limits<double>::infinity();
  };

  const auto better_leg = [](const LegAttempt& a, const LegAttempt& b) -> bool {
    return std::tuple{a.all_clean, -a.total_wire_um, -a.max_snap_um} > std::tuple{b.all_clean, -b.total_wire_um, -b.max_snap_um};
  };

  const auto before = nodes.size();
  const auto evaluate_path = [&](std::span<const Point<int>> leg_path, bool fast_return_clean, SingleLoadFallback fallback) -> std::optional<LegAttempt> {
    if (leg_path.empty()) {
      return std::nullopt;
    }
    const auto distances = pathDistances(leg_path);
    const double length = distances.back();
    const double reach = repeaterReach(timing, routing.rc(), input.max_slew_ns, length / dbu) * dbu;
    if (reach <= 0.0 || source_reach_dbu <= 0.0) {
      return std::nullopt;
    }
    // Subdivide only this leg if its calibrated spacing fails exact routing or placement.
    const double minimum = std::max(1.0, std::ceil((length - std::min(source_reach_dbu, reach)) / reach));
    const double maximum = std::ceil(length / input.minimum_route_pitch_dbu) - 1.0;
    if (minimum > maximum) {
      return std::nullopt;
    }
    const double baseline_um = direct ? direct->wirelength_um : (length / dbu);
    const auto last = static_cast<std::size_t>(maximum);
    std::size_t increment = 1U;
    for (auto count = static_cast<std::size_t>(minimum);;) {
      const auto sections = static_cast<double>(count);
      const double first = std::min(source_reach_dbu, length / (sections + 1.0));
      const double step = (length - first) / sections;
      auto child = root;
      bool all_in_region = true;
      double max_snap_um = 0.0;
      double max_local_snap_um = min_progress_um;
      double downstream_wire_um = 0.0;
      for (auto section = count; section > 0U; --section) {
        const auto point = pathPoint(leg_path, distances, first + static_cast<double>(section - 1U) * step);
        all_in_region = all_in_region && targetInPlacementRegion(placement_region, point);
        const double input_cap_limit = section == 1U ? source_cap_share : std::numeric_limits<double>::infinity();
        auto driver = placement.selectRepeaterAt(nodes[child].load, point, input_cap_limit, fallback);
        if (!driver) {
          break;
        }
        max_snap_um = std::max(max_snap_um, ManhattanDbu(point, driver->output) / dbu);
        max_local_snap_um = std::max(max_local_snap_um, localSnapBudgetUm(driver->placement.geometry, dbu, min_progress_um));
        downstream_wire_um += driver->route.wirelength_um;
        PlacedCluster cluster{{0U}, std::move(driver)};
        child = AppendCluster(nodes, cluster, std::span(&child, 1U));
      }
      if (nodes.size() - before == count) {
        const auto upstream = routing.measure(input.source.point, std::span(&nodes[child].load, 1U), input.source.pin_layers);
        const double up_wire_um = upstream ? upstream->wirelength_um : ManhattanDbu(input.source.point, nodes[child].load.access_geom.point) / dbu;
        const double total_wire_um = up_wire_um + downstream_wire_um;
        const bool all_clean = upstream.has_value() && all_in_region && total_wire_um <= baseline_um + static_cast<double>(count) * max_local_snap_um;
        if (fast_return_clean && all_clean) {
          return LegAttempt{{}, child, true, total_wire_um, max_snap_um};
        }
        std::vector<ClusterNode> suffix(std::make_move_iterator(nodes.begin() + static_cast<std::ptrdiff_t>(before)), std::make_move_iterator(nodes.end()));
        nodes.resize(before);
        return LegAttempt{std::move(suffix), child, all_clean, total_wire_um, max_snap_um};
      }
      nodes.resize(before);
      if (count == last) {
        break;
      }
      count += std::min(increment, last - count);
      increment += std::min(increment, last - count);
    }
    return std::nullopt;
  };

  const auto search_paths = [&](SingleLoadFallback fallback) -> std::optional<LegAttempt> {
    std::optional<LegAttempt> best;
    const auto default_path = routing.path(input.source.point, nodes[root].load);
    if (auto attempt = evaluate_path(default_path, true, fallback)) {
      if (attempt->all_clean && attempt->suffix.empty()) {
        return attempt;
      }
      best = std::move(attempt);
    }
    if (!best || !best->all_clean) {
      const auto diag_path = routing.repeaterPath(input.source.point, nodes[root].load);
      if (!diag_path.empty() && diag_path != default_path) {
        if (auto attempt = evaluate_path(diag_path, false, fallback); attempt && (!best || better_leg(*attempt, *best))) {
          best = std::move(attempt);
        }
      }
      if (!best || !best->all_clean) {
        const auto alt_path = routing.alternatePath(input.source.point, nodes[root].load);
        if (!alt_path.empty() && alt_path != default_path && alt_path != diag_path) {
          if (auto attempt = evaluate_path(alt_path, false, fallback); attempt && (!best || better_leg(*attempt, *best))) {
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
  if (!best) {
    return std::nullopt;
  }
  if (best->all_clean && best->suffix.empty()) {
    return best->root_child;
  }
  for (auto& node : best->suffix) {
    nodes.push_back(std::move(node));
  }
  return best->root_child;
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
                  std::vector<ClusterNode>& nodes, std::array<std::size_t, 2U> legs, const Point<int>& fork,
                  const std::array<std::vector<Point<int>>, 2U>& paths) -> std::optional<std::size_t>
{
  const auto before = nodes.size();
  const double separate_dbu = pathDistances(paths[0]).back() + pathDistances(paths[1]).back();
  const auto dbu = routing.rc().dbu_per_um;
  double tail_wire = 0.0;
  std::vector<Point<int>> anchors{fork};
  for (const auto& path : paths) {
    const auto distances = pathDistances(path);
    const double reach = repeaterReach(timing, routing.rc(), input.max_slew_ns, distances.back() / dbu);
    anchors.push_back(pathPoint(path, distances, distances.back() - reach * dbu));
  }
  while (true) {
    const std::array loads{nodes[legs[0]].load, nodes[legs[1]].load};
    std::optional<DriverChoice> best;
    for (const auto& anchor : anchors) {
      auto choice = placement.selectAt(loads, input.source.polarity, anchor);
      if (!choice) {
        continue;
      }
      const auto trunk = routing.measure(input.source.point, std::span(&choice->load, 1U), input.source.pin_layers);
      if (trunk && (tail_wire + trunk->wirelength_um + choice->route.wirelength_um) * dbu < separate_dbu && (!best || choice->score_ns < best->score_ns)) {
        best = std::move(choice);
      }
    }
    if (best) {
      PlacedCluster cluster{{0U, 1U}, std::move(best)};
      return AppendCluster(nodes, cluster, legs);
    }
    if (fork == input.source.point) {
      break;
    }
    bool advanced = false;
    for (auto& leg : legs) {
      if (auto hop = AdvanceIsolatedLoad(input, routing, placement, timing, nodes[leg].load, fork)) {
        tail_wire += hop->route.wirelength_um;
        PlacedCluster cluster{{0U}, std::move(hop)};
        leg = AppendCluster(nodes, cluster, std::span(&leg, 1U));
        advanced = true;
      }
    }
    if (!advanced || tail_wire * dbu >= separate_dbu) {
      break;
    }
    anchors.resize(1U);
  }
  nodes.resize(before);
  return std::nullopt;
}

auto shareCorridors(const ClusterSynthInput& input, const RouteEstimator& routing, const DriverPlacement& placement, const StageTimingModel& timing,
                    std::vector<ClusterNode>& nodes, LoadGroup& roots, std::vector<bool>& direct) -> void
{
  std::vector<std::vector<Point<int>>> paths;
  paths.reserve(roots.size());
  for (const auto root : roots) {
    paths.push_back(routing.path(input.source.point, nodes[root].load));
  }
  // Recompute paths after each contraction. Prefer the longest common prefix.
  while (true) {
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
        pairs.emplace_back(-prefix, i, j, fork);
      }
    }
    std::ranges::sort(
        pairs, {}, [](const auto& pair) -> std::tuple<double, std::size_t, std::size_t> { return {std::get<0>(pair), std::get<1>(pair), std::get<2>(pair)}; });
    bool joined = false;
    for (const auto& [prefix, i, j, fork] : pairs) {
      const std::array legs{paths[i], paths[j]};
      if (const auto root = joinCorridor(input, routing, placement, timing, nodes, {roots[i], roots[j]}, fork, legs)) {
        roots[i] = *root;
        paths[i] = routing.path(input.source.point, nodes[*root].load);
        roots.erase(roots.begin() + static_cast<std::ptrdiff_t>(j));
        paths.erase(paths.begin() + static_cast<std::ptrdiff_t>(j));
        direct.erase(direct.begin() + static_cast<std::ptrdiff_t>(j));
        joined = true;
        break;
      }
    }
    if (!joined) {
      return;
    }
  }
}

auto sourceEffectiveCapBudget(const ClusterSynthInput& input, const FastStaLibertyCell* source, bool check_early, double cap_share) -> double
{
  if (source == nullptr || cap_share <= 0.0) {
    return std::max(0.0, cap_share);
  }
  const auto early_slew = input.source.early_slew_ns.value_or(input.source.slew_ns);
  const auto slew_legal = [&](double load_pf) -> bool {
    const auto late = StageTimingModel::evaluateDriver(*source, input.source.slew_ns, load_pf, FastStaAnalysisKind::kLate);
    if (!late || !driverLegal(source, *late, input.max_slew_ns, input.source.electrical.slew_ns)) {
      return false;
    }
    if (check_early) {
      const auto early = StageTimingModel::evaluateDriver(*source, early_slew, load_pf, FastStaAnalysisKind::kEarly);
      if (!early || !driverLegal(source, *early, input.max_slew_ns, input.source.electrical.slew_ns)) {
        return false;
      }
    }
    return true;
  };
  if (slew_legal(cap_share)) {
    return cap_share;
  }
  if (!slew_legal(0.0)) {
    return 0.0;
  }
  double lo = 0.0;
  double hi = cap_share;
  for (int iter = 0; iter < 20; ++iter) {
    const double mid = 0.5 * (lo + hi);
    if (slew_legal(mid)) {
      lo = mid;
    } else {
      hi = mid;
    }
  }
  return lo;
}

auto bufferedRoots(const ClusterSynthInput& input, const RouteEstimator& routing, const DriverPlacement& placement, const StageTimingModel& timing,
                   std::vector<ClusterNode>& nodes, const LoadGroup& frontier, bool shared) -> LoadGroup
{
  const auto& rc = routing.rc();
  const auto* source = input.source.liberty ? &*input.source.liberty : nullptr;
  const bool check_early = needsSeparateEarlyTiming(input.source);
  std::vector<std::pair<double, std::size_t>> legal_direct;
  for (std::size_t index = 0U; index < frontier.size(); ++index) {
    const auto& node = nodes[frontier[index]];
    const auto& load = node.load;
    const auto* receiver = load.receiver_cell;
    if (load.polarity != input.source.polarity) {
      return {};
    }
    const auto route = routing.measure(input.source.point, std::span(&load, 1U), input.source.pin_layers);
    if (!route) {
      continue;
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
      legal_direct.emplace_back(cap, index);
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
  if (shared) {
    shareCorridors(input, routing, placement, timing, nodes, roots, direct);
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
  const double effective_cap_share = sourceEffectiveCapBudget(input, source, check_early, cap_share);
  double max_repeater_cap = 0.0;
  double min_repeater_cap = std::numeric_limits<double>::infinity();
  for (const auto& master : timing.masters()) {
    const auto& cell = master.driver.liberty;
    if (cell.timing_arc.positive_unate && cell.input_cap_pf < effective_cap_share) {
      max_repeater_cap = std::max(max_repeater_cap, cell.input_cap_pf);
      min_repeater_cap = std::min(min_repeater_cap, cell.input_cap_pf);
    }
  }
  const double wire_cap_per_um = std::max(rc.capacitance_per_um_pf, rc.timing_capacitance_per_um_pf);
  const double end_cap = std::max(rc.capacitance_end_pf, rc.timing_capacitance_end_pf);
  double available_cap = std::max(0.0, effective_cap_share - max_repeater_cap - 2.0 * end_cap);
  if (available_cap <= 0.0 && std::isfinite(min_repeater_cap)) {
    available_cap = std::max(0.0, effective_cap_share - min_repeater_cap - 2.0 * end_cap);
  }
  const double pitch = input.minimum_route_pitch_dbu;
  double source_reach_dbu
      = wire_cap_per_um > 0.0 ? std::floor(available_cap / wire_cap_per_um * rc.dbu_per_um / pitch) * pitch : std::numeric_limits<double>::infinity();
  if (source_reach_dbu <= 0.0 && std::isfinite(min_repeater_cap)) {
    // Weak source driver (e.g. small clock gate): still allow placing an adjacent
    // repeater one pitch from the source so the source drives minimal wire.
    source_reach_dbu = pitch;
  }
  for (std::size_t index = 0U; index < roots.size(); ++index) {
    if (direct[index]) {
      continue;
    }
    const auto root = bufferLeg(input, routing, placement, timing, nodes, roots[index], source_reach_dbu, effective_cap_share);
    if (!root) {
      return {};
    }
    roots[index] = *root;
  }
  return roots;
}

auto closeBufferedCandidate(const ClusterSynthInput& input, const RouteEstimator& routing, const DriverPlacement& placement, const StageTimingModel& timing,
                            std::vector<ClusterNode>& nodes, const LoadGroup& frontier, bool shared) -> std::optional<ClosedTree>
{
  const auto before_roots = nodes.size();
  auto roots = bufferedRoots(input, routing, placement, timing, nodes, frontier, shared);
  if (!roots.empty()) {
    if (auto metrics = close(input, routing, nodes, roots)) {
      metrics->used_final_buffer_level = roots != frontier;
      return ClosedTree{std::move(roots), std::move(*metrics)};
    }
  } else if (shared) {
    return std::nullopt;
  } else {
    nodes.resize(before_roots);
    roots = frontier;
  }

  // A source-adjacent entrance buffer can shield a weak source driver (such as a
  // small clock gate) when either a single leg or combined repeater loads exceed
  // the source cap or slew budget.
  std::vector<ClockLoad> loads;
  LoadGroup members;
  for (const auto root : roots) {
    members.push_back(loads.size());
    loads.push_back(nodes[root].load);
  }
  const auto before_entrance = nodes.size();
  if (auto entrance = placement.selectAt(loads, input.source.polarity, input.source.point)) {
    PlacedCluster cluster{members, std::move(entrance)};
    LoadGroup joined{AppendCluster(nodes, cluster, roots)};
    if (auto metrics = close(input, routing, nodes, joined)) {
      metrics->used_final_buffer_level = true;
      return ClosedTree{std::move(joined), std::move(*metrics)};
    }
    nodes.resize(before_entrance);
  }
  if (roots.size() == 1U) {
    const auto* source = input.source.liberty ? &*input.source.liberty : nullptr;
    const bool check_early = needsSeparateEarlyTiming(input.source);
    const double eff_cap = sourceEffectiveCapBudget(input, source, check_early, input.source.cap_limit_pf);
    if (auto entrance = placement.selectRepeaterAt(nodes[roots[0U]].load, input.source.point, eff_cap, SingleLoadFallback::kAllow)) {
      PlacedCluster cluster{{0U}, std::move(entrance)};
      LoadGroup joined{AppendCluster(nodes, cluster, roots)};
      if (auto metrics = close(input, routing, nodes, joined)) {
        metrics->used_final_buffer_level = true;
        return ClosedTree{std::move(joined), std::move(*metrics)};
      }
      nodes.resize(before_entrance);
    }
  }
  return std::nullopt;
}

auto closeBuffered(const ClusterSynthInput& input, const RouteEstimator& routing, const DriverPlacement& placement, const StageTimingModel& timing,
                   std::vector<ClusterNode>& nodes, const LoadGroup& frontier) -> std::optional<ClosedTree>
{
  const auto before = nodes.size();
  if (auto shared = closeBufferedCandidate(input, routing, placement, timing, nodes, frontier, true)) {
    return shared;
  }
  nodes.resize(before);
  return closeBufferedCandidate(input, routing, placement, timing, nodes, frontier, false);
}

using RootOrigins = std::unordered_map<std::size_t, std::size_t>;

auto originOf(const RootOrigins& origins, std::size_t id) -> std::size_t
{
  const auto entry = origins.find(id);
  return entry == origins.end() ? id : entry->second;
}

enum class SourcePull : std::uint8_t
{
  kWithinLoads,
  kTowardSource
};

auto pullSourceRoots(const ClusterSynthInput& input, const RouteEstimator& routing, const DriverPlacement& placement, std::vector<ClusterNode>& nodes,
                     LoadGroup& roots, RootOrigins& origins, DriverAnchorPullStats& stats, SourcePull mode) -> void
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
    const auto anchor = within_loads ? boundsOf(loadsOf(nodes, root.children)).clamp(input.source.point) : input.source.point;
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
      if (!moved || (within_loads && moved->master->driver.liberty.area_um2 > area_limit)) {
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
      nodes.push_back({winner->driver.load, children, std::move(winner->driver)});
      origins.emplace(pulled_id, originOf(origins, id));
      roots[index] = pulled_id;
      ++counts.accepted;
      if (winner->partial) {
        ++stats.partial_accepted;
      }
    }
  }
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

auto dropRedundantRootRepeaters(const ClusterSynthInput& input, const RouteEstimator& routing, std::span<const ClusterNode> nodes, const LoadGroup& frontier,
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

auto PullDriverAnchors(const RouteEstimator& routing, const DriverPlacement& placement, std::vector<ClusterNode>& nodes, std::size_t hub_id,
                       DriverAnchorPullStats& stats, bool copy_on_write, double target_skew_ns) -> void
{
  auto& stored_driver = nodes[hub_id].driver;
  if (!stored_driver || isLeafDriver(nodes, nodes[hub_id])) {
    return;
  }

  auto hub_driver = std::move(*stored_driver);
  auto hub_loads = loadsOf(nodes, nodes[hub_id].children);
  const auto hub_polarity = nodes[hub_id].load.polarity;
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
  bool pulled_child = false;
  for (const auto index : order) {
    const auto child_id = nodes[hub_id].children[index];
    const auto& child = nodes[child_id];
    if (child.load.kind != LoadKind::kBuiltBuffer || !child.driver || child.children.empty()) {
      continue;
    }
    const auto child_loads = loadsOf(nodes, child.children);
    const auto origin = child.driver->output;
    const auto anchor = boundsOf(child_loads).clamp(hub_driver.output);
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

    const auto& old_load = nodes[hub_id].load;
    const auto old_area = hub_driver.master->driver.liberty.area_um2;
    const auto old_wire = hub_driver.route.wirelength_um + child.driver->route.wirelength_um;
    std::optional<Candidate> winner;
    const auto evaluate = [&](const Point<int>& point) -> Rejection {
      auto moved = placement.selectRobustAt(child_loads, child.load.polarity, point);
      if (!moved || moved->master->driver.liberty.area_um2 > child.driver->master->driver.liberty.area_um2) {
        return &DriverAnchorPullStats::no_legal_pose_or_larger_master;
      }
      const auto moved_leg = routing.measure(hub_driver.output, std::span(&moved->load, 1U), hub_driver.master->driver.output_layers);
      if (!moved_leg || moved_leg->wirelength_um >= original_leg->wirelength_um) {
        return &DriverAnchorPullStats::leg_not_shorter;
      }

      hub_loads[index] = moved->load;
      auto repriced = placement.selectRobustAt(hub_loads, hub_polarity, hub_driver.output);
      hub_loads[index] = child.load;
      if (!repriced) {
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
    if (copy_on_write) {
      ClusterNode pulled{winner->child.load, child.children, std::move(winner->child)};
      const auto pulled_id = nodes.size();
      nodes.push_back(std::move(pulled));
      nodes[hub_id].children[index] = pulled_id;
    } else {
      nodes[child_id].load = winner->child.load;
      nodes[child_id].driver = std::move(winner->child);
    }
    nodes[hub_id].load = winner->hub.load;
    hub_driver = std::move(winner->hub);
    ++counts.accepted;
    if (winner->partial) {
      ++stats.partial_accepted;
    }
    pulled_child = true;
  }
  if (pulled_child) {
    auto recentered = placement.select(hub_loads, hub_polarity);
    const auto& current = nodes[hub_id].load;
    if (recentered && recentered->output != hub_driver.output && recentered->load.arrival_max_ns <= current.arrival_max_ns
        && withinSkewBudget(current, recentered->load, target_skew_ns)
        && improvesAreaAndWire(recentered->master->driver.liberty.area_um2, recentered->route.wirelength_um, hub_driver.master->driver.liberty.area_um2,
                               hub_driver.route.wirelength_um)) {
      nodes[hub_id].load = recentered->load;
      hub_driver = std::move(*recentered);
      ++stats.hub_recentered;
    }
  }
  stats.trunk_hub_wire_um += hub_driver.route.wirelength_um;
  nodes[hub_id].driver = std::move(hub_driver);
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
                           SingleLoadFallback fallback = SingleLoadFallback::kDisallow) -> std::optional<RepeaterCandidate>
{
  const auto dbu = routing.rc().dbu_per_um;
  auto driver = placement.selectRepeaterAt(load, target, std::numeric_limits<double>::infinity(), fallback);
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

}  // namespace

auto AdvanceIsolatedLoad(const ClusterSynthInput& input, const RouteEstimator& routing, const DriverPlacement& placement, const StageTimingModel& timing,
                         const ClockLoad& load, const Point<int>& toward) -> std::optional<DriverChoice>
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
  const double hop = repeaterReach(timing, routing.rc(), input.max_slew_ns, length);
  const double min_progress_um = input.minimum_route_pitch_dbu / dbu;
  const auto placement_region = placementRegionBounds(input.placement);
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
    auto default_cand = evaluateRepeaterPoint(routing, placement, load, toward, default_pt, placement_region, baseline_um, min_progress_um);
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
        consider(evaluateRepeaterPoint(routing, placement, load, toward, *diag_pt, placement_region, baseline_um, min_progress_um));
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
        consider(evaluateRepeaterPoint(routing, placement, load, toward, alt_pt, placement_region, baseline_um, min_progress_um));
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
      consider_bridge(evaluateRepeaterPoint(routing, placement, load, toward, default_pt, placement_region, baseline_um, min_progress_um,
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
          consider_bridge(evaluateRepeaterPoint(routing, placement, load, toward, *diag_pt, placement_region, baseline_um, min_progress_um,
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
          consider_bridge(evaluateRepeaterPoint(routing, placement, load, toward, alt_pt, placement_region, baseline_um, min_progress_um,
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
  return bridge ? std::optional<DriverChoice>{std::move(bridge->driver)} : std::nullopt;
}

auto AppendCluster(std::vector<ClusterNode>& nodes, PlacedCluster& cluster, std::span<const std::size_t> local_to_global) -> std::size_t
{
  if (!cluster.driver) {
    return local_to_global[cluster.members.front()];
  }
  for (auto& child : cluster.members) {
    child = local_to_global[child];
  }
  const auto index = nodes.size();
  const auto load = cluster.driver->load;
  nodes.push_back({load, std::move(cluster.members), std::move(cluster.driver)});
  return index;
}

auto BuildTreeLevel(const ClusterSynthInput& input, const StageTimingModel& timing, const RouteEstimator& routing, const DriverPlacement& placement,
                    std::span<const ClusterNode> nodes, TreeLevel& level, AssignmentWork& work) -> bool
{
  for (std::size_t phase = 0U; phase < level.cohorts.size(); ++phase) {
    const auto& cohort = level.cohorts[phase];
    if (cohort.empty()) {
      continue;
    }
    auto groups = BuildClusterLevel(loadsOf(nodes, cohort), timing, routing, placement, {input.max_fanout, input.source.polarity}, work);
    if (!groups) {
      return false;
    }
    level.clusters[phase] = std::move(*groups);
  }
  return true;
}

auto CloseTree(const ClusterSynthInput& input, const RouteEstimator& routing, const DriverPlacement& placement, const StageTimingModel& timing,
               std::vector<ClusterNode>& nodes, const LoadGroup& frontier, AssignmentWork& work, const TreeLevel* level,
               DirectClosureRejections* direct_rejections) -> std::optional<ClosedTree>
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
  const auto count_direct_roots = [&](const LoadGroup& roots, const RootOrigins& origins) -> std::size_t {
    return static_cast<std::size_t>(
        std::ranges::count_if(roots, [&](auto id) -> bool { return std::ranges::find(frontier, originOf(origins, id)) != frontier.end(); }));
  };
  const auto price = [&](LoadGroup roots, std::string_view kind, std::size_t hubs = 0U, DriverAnchorPullStats pulls = {}, std::size_t wide_l2 = 0U) -> bool {
    RootOrigins origins;
    const bool mixed = kind.starts_with("mixed_");
    const auto root_count = roots.size();
    if (root_count == 0U || root_count > fanout || (mixed && (hubs >= base_hubs || count_direct_roots(roots, origins) < kMinBranchFanout))) {
      nodes.resize(before);
      return false;
    }
    if (wide_l2 == 0U && nodes.size() > before) {
      const auto hub_end = nodes.size();
      for (auto id = before; id < hub_end; ++id) {
        PullDriverAnchors(routing, placement, nodes, id, pulls, true, input.target_skew_ns);
      }
    }
    std::optional<ClosedTree> candidate;
    bool buffered = false;
    const bool direct = kind == "direct";
    auto* rejections = direct ? direct_rejections : nullptr;
    DirectClosureRejections rejection;
    if (auto metrics = close(input, routing, nodes, roots, &rejection)) {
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
        if (auto pulled_metrics = close(input, routing, nodes, pulled_roots, &rejection)) {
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
        try_pull(SourcePull::kWithinLoads);
        if (!candidate) {
          try_pull(SourcePull::kTowardSource);
        }
      }
      if (!candidate) {
        if (rejections != nullptr) {
          addRejections(*rejections, rejection);
        }
        // A wider equal-depth level must close without adding another stage.
        if (kind != "direct_wide") {
          candidate = closeBuffered(input, routing, placement, timing, nodes, roots);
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
    if (candidate) {
      candidate->metrics.used_final_buffer_level |= kind != "direct" && kind != "buffered";
      dropRedundantRootRepeaters(input, routing, nodes, frontier, origins, *candidate);
      candidate->direct_roots = count_direct_roots(candidate->roots, origins);
      bool eligible = !mixed || candidate->direct_roots >= kMinBranchFanout;
      if (mixed && buffered && eligible) {
        if (!frontier_drivers) {
          frontier_drivers = countBranchDrivers(nodes, frontier);
        }
        eligible = candidate->metrics.checked_net_count <= *frontier_drivers + base_hubs;
      }
      candidate->candidate_kind = kind;
      if (eligible && (!best || BetterClosure(*candidate, *best))) {
        candidate->pulls = pulls;
        best = std::move(candidate);
        best_suffix.assign(std::make_move_iterator(nodes.begin() + static_cast<std::ptrdiff_t>(before)), std::make_move_iterator(nodes.end()));
      }
    }
    nodes.resize(before);
    return rejection.cap > 0U;
  };

  if (!needs_level) {
    price(frontier, "direct");
    const bool direct_legal = best && best->candidate_kind == "direct";
    const auto inverted
        = static_cast<std::size_t>(std::ranges::count_if(frontier, [&](auto id) -> bool { return nodes[id].load.polarity != input.source.polarity; }));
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
  if (best) {
    nodes.insert(nodes.end(), std::make_move_iterator(best_suffix.begin()), std::make_move_iterator(best_suffix.end()));
    DiscardUnusedHubs(nodes, before, best->roots);
  }
  return best;
}

}  // namespace icts::clustering

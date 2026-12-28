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
 * @file ClusterLevel.cc
 * @brief Exact placement certification and dynamic cluster refinement.
 */

#include "ClusterLevel.hh"

#include <omp.h>

#include <algorithm>
#include <array>
#include <boost/container/small_vector.hpp>
#include <boost/geometry.hpp>
#include <boost/geometry/index/rtree.hpp>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <exception>
#include <iterator>
#include <limits>
#include <memory>
#include <numeric>
#include <tuple>
#include <utility>

#include "ClusterTree.hh"
#include "Logger.hh"
#include "io/Wrapper.hh"

namespace icts::clustering {
namespace {

constexpr std::size_t kMinBranchFanout = 2U;
namespace bg = boost::geometry;
namespace bgi = boost::geometry::index;
using ClusterSite = bg::model::point<double, 2U, bg::cs::cartesian>;
using ClusterSiteEntry = std::pair<ClusterSite, std::size_t>;
using ClusterSites = bgi::rtree<ClusterSiteEntry, bgi::rstar<16U>>;

auto indexedPoint(const Point<int>& point) -> ClusterSite
{
  return {static_cast<double>(point.get_x()), static_cast<double>(point.get_y())};
}

struct LoadBoundsAndCap
{
  int min_x = std::numeric_limits<int>::max();
  int max_x = std::numeric_limits<int>::min();
  int min_y = std::numeric_limits<int>::max();
  int max_y = std::numeric_limits<int>::min();
  double cap = 0.0;
  bool built = false;
  bool nonnegative = true;

  auto include(const LoadBoundsAndCap& other) -> void
  {
    min_x = std::min(min_x, other.min_x);
    max_x = std::max(max_x, other.max_x);
    min_y = std::min(min_y, other.min_y);
    max_y = std::max(max_y, other.max_y);
    cap += other.cap;
    built |= other.built;
    nonnegative &= other.nonnegative;
  }

  auto include(const ClockLoad& load) -> void
  {
    const auto& point = load.access_geom.point;
    include({point.get_x(), point.get_x(), point.get_y(), point.get_y(), load.pin_cap_pf, load.kind == LoadKind::kBuiltBuffer, load.pin_cap_pf >= 0.0});
  }

  [[nodiscard]] auto hpwl() const -> double { return (static_cast<double>(max_x) - min_x) + (static_cast<double>(max_y) - min_y); }
};

auto summarizeBounds(std::span<const ClockLoad> loads, std::span<const std::size_t> members) -> LoadBoundsAndCap
{
  LoadBoundsAndCap bounds;
  for (const auto member : members) {
    bounds.include(loads[member]);
  }
  return bounds;
}

struct PlacementBounds
{
  double safe_wire = 0.0;
  double safe_cap = 0.0;
  double hard_cap = 0.0;
  double dbu;
  double min_track_cap;

  PlacementBounds(const StageTimingModel& timing, const RouteEstimator& routing) : dbu(routing.rc().dbu_per_um), min_track_cap(routing.minFullTrackCapPerUm())
  {
    for (const auto& master : timing.masters()) {
      safe_wire = std::max({safe_wire, master.safe_wirelength_um, master.wireLimitUm(true)});
      safe_cap = std::max({safe_cap, master.safe_cap_pf, master.loadLimitPf(true)});
      hard_cap = std::max(hard_cap, master.hard_cap_pf);
    }
  }

  [[nodiscard]] auto excludes(const LoadBoundsAndCap& bounds, std::size_t count) const -> bool
  {
    // Both level and merge selection require robust certification for
    // multiple loads. The certificate also includes the driver's output in
    // its HPWL and subtracts a nonnegative trunk reserve from the hard cap.
    if (count < 2U) {
      return false;
    }
    const double wire = dbu > 0.0 ? bounds.hpwl() / dbu : 0.0;
    // A cached group sum can have a different association from certification.
    // Bound both roundoff errors using one epsilon per addition, per sum.
    const double error = 2.0 * static_cast<double>(count) * std::numeric_limits<double>::epsilon();
    const double cap = bounds.nonnegative && std::isfinite(bounds.cap) && error < 1.0 ? std::max(0.0, std::nextafter(bounds.cap * (1.0 - error), 0.0))
                                                                                      : -std::numeric_limits<double>::infinity();
    return wire > safe_wire || cap > safe_cap || (bounds.built && min_track_cap > 0.0 && cap + wire * min_track_cap > hard_cap);
  }
};

auto select(std::span<const ClockLoad> loads, const LoadGroup& members, const DriverPlacement& placement, Polarity polarity, bool price_trunk_depth = false)
    -> std::optional<DriverChoice>
{
  boost::container::small_vector<ClockLoad, 16U> cluster;
  cluster.reserve(members.size());
  for (const auto index : members) {
    cluster.push_back(loads[index]);
  }
  if (price_trunk_depth && std::ranges::all_of(cluster, [](const auto& load) { return load.kind == LoadKind::kBuiltBuffer; })) {
    if (auto driver = placement.selectDepthDriver(cluster, polarity)) {
      return driver;
    }
  }
  if (auto driver = placement.select(cluster, polarity, true)) {
    return driver;
  }
  if (std::ranges::any_of(cluster, [](const auto& load) { return load.kind == LoadKind::kBuiltBuffer; })) {
    return placement.selectMerge(cluster, polarity);
  }
  return std::nullopt;
}

auto clusterCenter(std::span<const ClockLoad> loads, const PlacedCluster& cluster) -> Point<int>
{
  return cluster.driver ? cluster.driver->output : loads[cluster.members.front()].access_geom.point;
}

auto terminal(const ClockLoad& load) -> bool
{
  return load.kind == LoadKind::kSinkFF || load.kind == LoadKind::kSinkMacro;
}

auto pullBudgetDbu(const DriverChoice& driver, const MasterTiming& master, const RouteEstimator& routing, std::span<const ClockLoad> loads) -> double
{
  const auto& rc = routing.rc();
  const auto& route = driver.route;
  const auto length = [](double cap_margin, double cap_per_um) -> double {
    if (cap_margin < 0.0) {
      return 0.0;
    }
    return cap_per_um > 0.0 ? cap_margin / cap_per_um : std::numeric_limits<double>::infinity();
  };
  const bool forced = master.driver.output_limits.cap_forced;
  const bool leaf = std::ranges::all_of(loads, terminal);
  const double safe_cap = LoadConstrainedCap(master.loadLimitPf(leaf), forced, loads);
  const double hard_cap = LoadConstrainedCap(master.hard_cap_pf, forced, loads) - TrunkCapReservePf(routing, master.driver.geometry, loads);
  const double wire_margin = master.wireLimitUm(leaf) - route.wirelength_um;
  const auto budget = rc.dbu_per_um
                      * std::min({wire_margin, length(safe_cap - route.physical_load_pf, rc.capacitance_per_um_pf),
                                  length(safe_cap - route.timing_load_pf, rc.timing_capacitance_per_um_pf),
                                  length(hard_cap - route.fullTrackLoadPf(), routing.fullTrackExtensionCapPf(rc.dbu_per_um))});
  return std::isfinite(budget) ? std::max(0.0, budget) : 0.0;
}

auto drivesTerminal(std::span<const ClusterNode> nodes, const ClusterNode& node) -> bool
{
  return std::ranges::any_of(node.children, [&](auto id) -> bool { return terminal(nodes[id].load); });
}

auto outsideSpanDbu(const Rect<int>& bounds, const Point<int>& point) -> double
{
  return ManhattanDbu(point, bounds.clamp(point));
}

auto splitCap(std::span<const ClockLoad> loads, std::span<const std::size_t> members, const RouteEstimator& routing) -> double
{
  auto lower = loads[members.front()].access_geom.point;
  auto upper = lower;
  double cap = 0.0;
  std::vector<ClockLoad> children;
  children.reserve(members.size());
  for (const auto id : members) {
    const auto& load = loads[id];
    const auto point = load.access_geom.point;
    lower = {std::min(lower.get_x(), point.get_x()), std::min(lower.get_y(), point.get_y())};
    upper = {std::max(upper.get_x(), point.get_x()), std::max(upper.get_y(), point.get_y())};
    cap += load.pin_cap_pf;
    children.push_back(load);
  }
  const auto& rc = routing.rc();
  const double length_um = routing.distance(lower, upper) / rc.dbu_per_um;
  cap += length_um * std::max(rc.capacitance_per_um_pf, rc.timing_capacitance_per_um_pf);
  const Point<int> midpoint{std::midpoint(lower.get_x(), upper.get_x()), std::midpoint(lower.get_y(), upper.get_y())};
  const auto anchor = routing.escapeAnchor(midpoint, children).value_or(midpoint);
  if (const auto route = routing.measure(anchor, children)) {
    return std::max({cap, route->physical_load_pf, route->timing_load_pf});
  }
  return std::numeric_limits<double>::infinity();
}

auto visitCuts(std::span<const ClockLoad> loads, const LoadGroup& group, const auto& visit) -> void
{
  LoadGroup sorted = group;
  const auto median = group.size() / 2U;
  for (unsigned axis = 0U; axis < 2U; ++axis) {
    const auto key = [&](std::size_t index) -> std::tuple<int, int, std::size_t> {
      const auto point = loads[index].access_geom.point;
      return axis == 0U ? std::tuple{point.get_x(), point.get_y(), index} : std::tuple{point.get_y(), point.get_x(), index};
    };
    std::ranges::sort(sorted, {}, key);
    auto largest_gap = int64_t{0};
    auto gap_cut = median;
    for (std::size_t i = 1U; i < sorted.size(); ++i) {
      const auto gap = static_cast<int64_t>(std::get<0>(key(sorted[i]))) - std::get<0>(key(sorted[i - 1U]));
      if (gap > largest_gap) {
        largest_gap = gap;
        gap_cut = i;
      }
    }
    const std::span<const std::size_t> indices(sorted);
    visit(indices.first(median), indices.subspan(median));
    if (gap_cut != median) {
      visit(indices.first(gap_cut), indices.subspan(gap_cut));
    }
  }
}

auto split(std::span<const ClockLoad> loads, const LoadGroup& group, const RouteEstimator& routing) -> std::array<LoadGroup, 2U>
{
  std::array<LoadGroup, 2U> best;
  const auto infinity = std::numeric_limits<double>::infinity();
  auto best_cost = std::pair{infinity, infinity};
  // Electrical splits minimize the worst branch cap and then the sum.
  visitCuts(loads, group, [&](auto left, auto right) -> void {
    const auto lhs = splitCap(loads, left, routing);
    const auto rhs = splitCap(loads, right, routing);
    if (const auto cost = std::pair{std::max(lhs, rhs), lhs + rhs}; best.front().empty() || cost < best_cost) {
      best_cost = cost;
      best = {LoadGroup(left.begin(), left.end()), LoadGroup(right.begin(), right.end())};
    }
  });
  return best;
}

auto wirelength(const PlacedCluster& cluster) -> double
{
  return cluster.driver ? cluster.driver->route.wirelength_um : 0.0;
}

auto fitsWireBudget(const PlacedCluster& receiver, const PlacedCluster& donor, std::size_t added, const DriverChoice& candidate) -> bool
{
  if (!receiver.driver && !donor.driver) {
    return true;
  }
  const double local_wire_per_load
      = std::max(wirelength(receiver) / static_cast<double>(receiver.members.size()), wirelength(donor) / static_cast<double>(donor.members.size()));
  return candidate.route.wirelength_um <= wirelength(receiver) + static_cast<double>(added) * local_wire_per_load;
}

struct LeafCost
{
  double area = 0.0;
  double wire = 0.0;
  double arrival = -std::numeric_limits<double>::infinity();

  auto include(const DriverChoice& driver) -> void
  {
    area += driver.master->driver.liberty.area_um2;
    wire += driver.route.wirelength_um;
    arrival = std::max(arrival, driver.load.arrival_max_ns);
  }

  auto include(const std::optional<DriverChoice>& driver) -> void
  {
    if (driver) {
      include(*driver);
    }
  }
};

auto improvesAreaWire(const LeafCost& before, const LeafCost& after) -> bool
{
  return (after.area < before.area && after.wire <= before.wire) || (after.area <= before.area && after.wire < before.wire);
}

auto groupHpwl(std::span<const ClockLoad> loads, std::span<const std::size_t> members) -> double
{
  auto lower = loads[members.front()].access_geom.point;
  auto upper = lower;
  for (const auto id : members.subspan(1U)) {
    const auto& point = loads[id].access_geom.point;
    lower = {std::min(lower.get_x(), point.get_x()), std::min(lower.get_y(), point.get_y())};
    upper = {std::max(upper.get_x(), point.get_x()), std::max(upper.get_y(), point.get_y())};
  }
  return ManhattanDbu(lower, upper);
}

struct LeafSizing
{
  double minimum_area;
  bool compact;

  [[nodiscard]] auto upsized(const DriverChoice& driver) const -> bool { return driver.master->driver.liberty.area_um2 > minimum_area; }

  [[nodiscard]] static auto rejectMerge(const LeafCost& separate, const LeafCost& merged) -> bool
  {
    return separate.area <= merged.area && separate.wire < merged.wire;
  }

  [[nodiscard]] auto mayMerge(const PlacedCluster& first, const PlacedCluster& second, const DriverChoice& replacement) const -> bool
  {
    if (!upsized(replacement) || !first.driver || !second.driver) {
      return true;
    }
    LeafCost separate;
    separate.include(*first.driver);
    separate.include(*second.driver);
    LeafCost merged;
    merged.include(replacement);
    return !rejectMerge(separate, merged);
  }
};

auto splitLeaf(std::span<const ClockLoad> loads, const LoadGroup& members, const DriverChoice& driver, const DriverPlacement& placement, Polarity polarity)
    -> std::optional<std::array<LoadGroup, 2U>>
{
  LeafCost incumbent;
  incumbent.include(driver);
  std::optional<std::array<LoadGroup, 2U>> best;
  std::pair<double, double> best_cost;
  visitCuts(loads, members, [&](auto left, auto right) -> void {
    LoadGroup lhs(left.begin(), left.end());
    LoadGroup rhs(right.begin(), right.end());
    auto left_driver = select(loads, lhs, placement, polarity);
    auto right_driver = select(loads, rhs, placement, polarity);
    if (!left_driver || !right_driver) {
      return;
    }
    LeafCost separate;
    separate.include(*left_driver);
    separate.include(*right_driver);
    const auto cap = [](const DriverChoice& choice) -> double { return std::max(choice.route.physical_load_pf, choice.route.timing_load_pf); };
    const auto lhs_cap = cap(*left_driver);
    const auto rhs_cap = cap(*right_driver);
    const auto cost = std::pair{std::max(lhs_cap, rhs_cap), lhs_cap + rhs_cap};
    if (LeafSizing::rejectMerge(separate, incumbent) && (!best || cost < best_cost)) {
      best_cost = cost;
      best = std::array{std::move(lhs), std::move(rhs)};
    }
  });
  return best;
}

struct TrunkArrivalBudget
{
  double level_latest;
  double stage_delay;
  double saved_stage_area;

  [[nodiscard]] auto permits(const LeafCost& separate, const LeafCost& merged) const -> bool
  {
    return merged.arrival <= std::min(separate.arrival, level_latest) + stage_delay;
  }
};

auto consolidatesTrunk(const LeafCost& separate, const LeafCost& merged, const TrunkArrivalBudget& arrival) -> bool
{
  return merged.area < separate.area + arrival.saved_stage_area && merged.wire < separate.wire && arrival.permits(separate, merged);
}

auto clusterInput(std::span<const ClockLoad> loads, const PlacedCluster& cluster) -> const ClockLoad&
{
  return cluster.driver ? cluster.driver->load : loads[cluster.members.front()];
}

auto includeTrunk(LeafCost& cost, const PlacedCluster& cluster, std::span<const ClockLoad> loads) -> void
{
  cost.include(cluster.driver);
  cost.arrival = std::max(cost.arrival, clusterInput(loads, cluster).arrival_max_ns);
}

auto inputReach(const RouteEstimator& routing, const ClockLoad& from, const ClockLoad& to) -> std::optional<double>
{
  const auto route = routing.measure(from.access_geom.point, std::span(&to, 1U), from.access_geom.pin_layers);
  return route ? std::optional{route->wirelength_um} : std::nullopt;
}

auto nearestRemainingReach(std::span<const ClockLoad> loads, std::span<const PlacedCluster> clusters, std::size_t removed, const ClusterSites& sites,
                           const RouteEstimator& routing) -> std::optional<double>
{
  const auto& from = clusterInput(loads, clusters[removed]);
  const auto point = indexedPoint(from.access_geom.point);
  std::optional<double> nearest;
  for (auto limit = std::min<std::size_t>(kMinBranchFanout, sites.size()); limit != 0U;) {
    // Replay the prefix when expanding because ties can change query order.
    double last_distance = 0.0;
    for (auto peer = sites.qbegin(bgi::nearest(point, limit)); peer != sites.qend(); ++peer) {
      const auto distance = bg::distance(point, peer->first);
      if (nearest && distance / routing.rc().dbu_per_um > *nearest) {
        return nearest;
      }
      last_distance = distance;
      if (peer->second == removed) {
        continue;
      }
      const auto& to = clusterInput(loads, clusters[peer->second]);
      if (nearest && ManhattanDbu(from.access_geom.point, to.access_geom.point) / routing.rc().dbu_per_um >= *nearest) {
        continue;
      }
      if (const auto reach = inputReach(routing, from, to); reach && (!nearest || *reach < *nearest)) {
        nearest = reach;
      }
    }
    if (limit == sites.size() || (nearest && last_distance / routing.rc().dbu_per_um >= *nearest)) {
      break;
    }
    limit += std::min(limit, sites.size() - limit);
  }
  return nearest;
}

auto mayMerge(std::span<const ClockLoad> loads, const PlacedCluster& first, const PlacedCluster& second, const DriverChoice& replacement,
              const RouteEstimator& routing, bool all_terminal, const LeafSizing& sizing, const TrunkArrivalBudget& arrival) -> bool
{
  if (sizing.compact) {
    const auto saved_trunk = routing.distance(replacement.load.access_geom.point, clusterInput(loads, second).access_geom.point) / routing.rc().dbu_per_um;
    const double routed = wirelength(first) + wirelength(second) + saved_trunk;
    return replacement.route.wirelength_um <= routed;
  }
  if (all_terminal) {
    return fitsWireBudget(first, second, second.members.size(), replacement) && sizing.mayMerge(first, second, replacement);
  }
  LeafCost separate;
  includeTrunk(separate, first, loads);
  includeTrunk(separate, second, loads);
  // Only the separate pair asks its parent to reach a second input.
  const auto reach = inputReach(routing, clusterInput(loads, first), clusterInput(loads, second));
  if (!reach) {
    return false;
  }
  separate.wire += *reach;
  LeafCost merged;
  merged.include(replacement);
  if (first.driver && second.driver) {
    return consolidatesTrunk(separate, merged, arrival);
  }
  // A singleton has no local driver. Joining it to a routed branch must
  // reduce upstream wire without spending more than the next stage in delay.
  return merged.wire < separate.wire && arrival.permits(separate, merged);
}

struct Distribution
{
  std::vector<std::optional<PlacedCluster>> replacements;
  std::vector<LoadBoundsAndCap> bounds;
};

auto priceDistribution(std::span<const ClockLoad> loads, const std::vector<PlacedCluster>& clusters, std::size_t index, const LoadGroup& neighbors,
                       const DriverPlacement& placement, const RouteEstimator& routing, const ClusterLevelOptions& options, const LeafSizing& sizing,
                       bool all_terminal, const TrunkArrivalBudget& arrival, const ClusterSites& sites, const PlacementBounds& limits,
                       const std::vector<LoadBoundsAndCap>& bounds, bool retry) -> std::optional<Distribution>
{
  const auto& small = clusters[index];
  const auto slots = std::accumulate(neighbors.begin(), neighbors.end(), std::size_t{0U}, [&](auto available, auto peer) -> std::size_t {
    const auto count = clusters[peer].members.size();
    return count == 0U ? available : available + options.max_fanout - count;
  });
  if (slots < small.members.size()) {
    return std::nullopt;
  }
  std::vector<std::optional<PlacedCluster>> replacements(neighbors.size());
  std::vector<LoadBoundsAndCap> replacement_bounds(neighbors.size());
  const auto current = [&](std::size_t i) -> const PlacedCluster& {
    const auto& replacement = replacements[i];
    return replacement ? *replacement : clusters[neighbors[i]];
  };
  LoadGroup order;
  order.reserve(neighbors.size());
  // On the existing repair retry, make scarce fanout slots available to
  // the loads with the largest detour to their next receiver. The first
  // sweep and the electrical, placement and combined wire checks are unchanged.
  LoadGroup prioritized;
  if (retry && sizing.compact && std::ranges::any_of(neighbors, [&](auto peer) {
        const auto count = clusters[peer].members.size();
        return count < options.max_fanout && count + small.members.size() > options.max_fanout;
      })) {
    std::vector<std::pair<double, std::size_t>> detours;
    std::vector<std::size_t> demand(neighbors.size());
    bool contended = false;
    for (const auto member : small.members) {
      auto nearest = std::numeric_limits<double>::infinity();
      auto alternate = nearest;
      auto choice = neighbors.size();
      for (std::size_t i = 0; i < neighbors.size(); ++i) {
        const auto peer = neighbors[i];
        const auto& receiver = clusters[peer];
        if (receiver.members.empty() || receiver.members.size() >= options.max_fanout) {
          continue;
        }
        const auto distance = routing.distance(loads[member].access_geom.point, clusterCenter(loads, receiver));
        if (distance < nearest) {
          alternate = nearest;
          nearest = distance;
          choice = i;
        } else {
          alternate = std::min(alternate, distance);
        }
      }
      if (choice == neighbors.size()) {
        return std::nullopt;
      }
      ++demand[choice];
      contended |= demand[choice] + clusters[neighbors[choice]].members.size() > options.max_fanout;
      detours.emplace_back(alternate - nearest, member);
    }
    if (contended) {
      std::ranges::stable_sort(detours, std::greater{}, &decltype(detours)::value_type::first);
      for (const auto& entry : detours) {
        prioritized.push_back(entry.second);
      }
    }
  }
  for (const auto member : prioritized.empty() ? small.members : prioritized) {
    order.clear();
    for (std::size_t i = 0U; i < neighbors.size(); ++i) {
      const auto& receiver = current(i);
      if (!receiver.members.empty() && receiver.members.size() < options.max_fanout) {
        order.push_back(i);
      }
    }
    const auto key = [&](std::size_t i) -> std::pair<double, std::size_t> {
      const auto& receiver = current(i);
      return {routing.distance(loads[member].access_geom.point, clusterCenter(loads, receiver)), neighbors[i]};
    };
    std::ranges::sort(order, {}, key);
    bool added = false;
    for (const auto i : order) {
      auto& replacement = replacements[i];
      const auto& original = clusters[neighbors[i]];
      auto merged_bounds = replacement ? replacement_bounds[i] : bounds[neighbors[i]];
      merged_bounds.include(loads[member]);
      if (limits.excludes(merged_bounds, current(i).members.size() + 1U)) {
        continue;
      }
      auto members = current(i).members;
      members.push_back(member);
      if (auto driver = select(loads, members, placement, options.upstream_polarity);
          driver && (sizing.compact || !all_terminal || fitsWireBudget(original, small, members.size() - original.members.size(), *driver))) {
        replacement = PlacedCluster{std::move(members), std::move(driver)};
        replacement_bounds[i] = merged_bounds;
        added = true;
        break;
      }
    }
    if (!added) {
      return std::nullopt;
    }
  }
  if (sizing.compact) {
    double incremental_wire = 0.0;
    double saved_trunk = std::numeric_limits<double>::infinity();
    for (std::size_t i = 0U; i < neighbors.size(); ++i) {
      if (const auto& replacement = replacements[i]) {
        const auto& original = clusters[neighbors[i]];
        incremental_wire += wirelength(*replacement) - wirelength(original);
        saved_trunk = std::min(saved_trunk, routing.distance(clusterInput(loads, small).access_geom.point, clusterInput(loads, original).access_geom.point)
                                                / routing.rc().dbu_per_um);
      }
    }
    if (incremental_wire > wirelength(small) + saved_trunk) {
      return std::nullopt;
    }
  } else if (!all_terminal || std::ranges::any_of(replacements, [&](const auto& replacement) -> bool {
               return replacement && replacement->driver && sizing.upsized(*replacement->driver);
             })) {
    LeafCost separate;
    separate.include(small.driver);
    if (!all_terminal) {
      // Dissolving this cluster eliminates its input from the parent net.
      const auto reach = nearestRemainingReach(loads, clusters, index, sites, routing);
      if (!reach) {
        return std::nullopt;
      }
      separate.wire += *reach;
    }
    LeafCost merged;
    for (std::size_t i = 0U; i < neighbors.size(); ++i) {
      if (const auto& replacement = replacements[i]; replacement) {
        const auto& original = clusters[neighbors[i]];
        if (all_terminal) {
          separate.include(original.driver);
        } else {
          includeTrunk(separate, original, loads);
        }
        merged.include(replacement->driver);
      }
    }
    if (all_terminal ? LeafSizing::rejectMerge(separate, merged) : !consolidatesTrunk(separate, merged, arrival)) {
      return std::nullopt;
    }
  }
  return Distribution{std::move(replacements), std::move(replacement_bounds)};
}

auto commitDistribution(std::span<const ClockLoad> loads, std::vector<PlacedCluster>& clusters, std::size_t index, const LoadGroup& neighbors,
                        bool all_terminal, ClusterSites& sites, std::vector<LoadBoundsAndCap>& bounds, Distribution trial) -> void
{
  for (std::size_t i = 0U; i < neighbors.size(); ++i) {
    auto& replacement = trial.replacements[i];
    if (replacement) {
      if (!all_terminal) {
        sites.remove({indexedPoint(clusterInput(loads, clusters[neighbors[i]]).access_geom.point), neighbors[i]});
        sites.insert({indexedPoint(clusterInput(loads, *replacement).access_geom.point), neighbors[i]});
      }
      clusters[neighbors[i]] = std::move(*replacement);
      bounds[neighbors[i]] = trial.bounds[i];
    }
  }
  if (!all_terminal) {
    sites.remove({indexedPoint(clusterInput(loads, clusters[index]).access_geom.point), index});
  }
  clusters[index].members.clear();
}

auto repair(std::span<const ClockLoad> loads, std::vector<PlacedCluster>& clusters, const DriverPlacement& placement, const RouteEstimator& routing,
            const ClusterLevelOptions& options, bool all_terminal, const LeafSizing& sizing, double stage_delay, const PlacementBounds& limits) -> void
{
  // For a reach-limited trunk the second input costs at least one
  // repeater when it cannot share a leg. Price it at the smallest legal
  // driver area and still require both wire and arrival to pass.
  TrunkArrivalBudget arrival{-std::numeric_limits<double>::infinity(), stage_delay, !all_terminal && placement.needsLongTrunk() ? sizing.minimum_area : 0.0};
  for (const auto& cluster : clusters) {
    const auto& load = cluster.driver ? cluster.driver->load : loads[cluster.members.front()];
    arrival.level_latest = std::max(arrival.level_latest, load.arrival_max_ns);
  }
  const auto center = [&](const PlacedCluster& cluster) -> Point<int> { return clusterCenter(loads, cluster); };
  LoadGroup identities(clusters.size());
  std::iota(identities.begin(), identities.end(), 0U);
  std::vector<std::size_t> versions(clusters.size());
  // Each directed pair is priced at most once per invocation. Keep its
  // failed merge certificate across rounds using IDs stable under erasure.
  struct FailedMerge
  {
    std::size_t peer;
    std::size_t own_version;
    std::size_t peer_version;
  };
  std::vector<std::vector<FailedMerge>> failed_merges(clusters.size());
  for (unsigned round = 0U; round < 2U; ++round) {
    if (clusters.size() <= 1U) {
      return;
    }
    std::vector<LoadBoundsAndCap> bounds;
    bounds.reserve(clusters.size());
    for (const auto& cluster : clusters) {
      bounds.push_back(summarizeBounds(loads, cluster.members));
    }
    std::vector<Point<int>> centers;
    centers.reserve(clusters.size());
    for (const auto& cluster : clusters) {
      centers.push_back(center(cluster));
    }
    const auto neighbors = NearestGroups(centers);
    const auto site = [&](std::size_t index) -> ClusterSiteEntry { return {indexedPoint(clusterInput(loads, clusters[index]).access_geom.point), index}; };
    ClusterSites sites;
    if (!all_terminal) {
      std::vector<ClusterSiteEntry> entries;
      entries.reserve(clusters.size());
      for (std::size_t index = 0U; index < clusters.size(); ++index) {
        entries.push_back(site(index));
      }
      sites = ClusterSites(entries.begin(), entries.end());
    }
    std::size_t active = clusters.size();
    bool changed = false;
    const auto merge_threshold = options.max_fanout - 1U;
    LoadGroup order(clusters.size());
    std::iota(order.begin(), order.end(), 0U);
    std::ranges::sort(order, [&](auto a, auto b) -> bool { return std::pair{clusters[a].members.size(), a} < std::pair{clusters[b].members.size(), b}; });
    const auto nearby_groups = [&](std::size_t index) {
      LoadGroup nearby = neighbors[index];
      const auto origin = center(clusters[index]);
      const auto key = [&](std::size_t peer) -> std::pair<double, std::size_t> { return {routing.distance(origin, center(clusters[peer])), peer}; };
      std::erase_if(nearby, [&](std::size_t peer) -> bool { return clusters[peer].members.empty(); });
      std::ranges::sort(nearby, {}, key);
      return nearby;
    };
    struct RepairTrial
    {
      std::size_t peer;
      PlacedCluster other;
      std::optional<PlacedCluster> receiver;
    };
    const auto eligible = [&](std::size_t size) { return size != 0U && (size < kMinBranchFanout || size <= merge_threshold); };
    const auto price = [&](std::size_t index, const LoadGroup& nearby, bool can_merge) -> std::optional<RepairTrial> {
      const auto& small = clusters[index];
      for (const auto peer : nearby) {
        const auto& other = clusters[peer];
        const auto combined = other.members.size() + small.members.size();
        if (can_merge && combined <= options.max_fanout) {
          auto merged_bounds = bounds[peer];
          merged_bounds.include(bounds[index]);
          auto& failures = failed_merges[identities[index]];
          const auto peer_id = identities[peer];
          const auto own_version = versions[identities[index]];
          const auto peer_version = versions[peer_id];
          const bool failed = round != 0U && std::ranges::any_of(failures, [&](const FailedMerge& entry) {
                                return entry.peer == peer_id && entry.own_version == own_version && entry.peer_version == peer_version;
                              });
          if (!failed && !limits.excludes(merged_bounds, combined)) {
            auto merged = other.members;
            merged.insert(merged.end(), small.members.begin(), small.members.end());
            auto driver = select(loads, merged, placement, options.upstream_polarity, options.price_trunk_depth);
            const auto admissible = [&](const std::optional<DriverChoice>& choice) {
              return choice
                     && (options.price_trunk_depth && !all_terminal ? choice->load.arrival_max_ns <= arrival.level_latest + arrival.stage_delay
                                                                    : mayMerge(loads, other, small, *choice, routing, all_terminal, sizing, arrival));
            };
            // select() already tried the same merge anchors at hard
            // limits for built loads. A tighter area ceiling cannot rescue
            // an infeasible merge; it can reprice a feasible one.
            if (!admissible(driver) && !all_terminal && other.driver && small.driver
                && (driver || std::ranges::none_of(merged, [&](auto id) { return loads[id].kind == LoadKind::kBuiltBuffer; }))) {
              const auto area = other.driver->master->driver.liberty.area_um2 + small.driver->master->driver.liberty.area_um2;
              boost::container::small_vector<ClockLoad, 16U> children;
              children.reserve(merged.size());
              for (const auto id : merged) {
                children.push_back(loads[id]);
              }
              driver = placement.selectMerge(children, options.upstream_polarity, area);
            }
            if (admissible(driver)) {
              return RepairTrial{peer, {std::move(merged), std::move(driver)}, std::nullopt};
            }
            if (round == 0U) {
              failures.push_back({peer_id, own_version, peer_version});
            }
          }
        }
        if (all_terminal || small.members.size() >= kMinBranchFanout || combined < 2U * kMinBranchFanout || options.max_fanout < kMinBranchFanout) {
          continue;
        }
        const auto transfer_count = kMinBranchFanout - small.members.size();
        auto donor = other.members;
        const auto distance = [&](std::size_t member) { return routing.distance(center(small), loads[member].access_geom.point); };
        const auto boundary = donor.begin() + static_cast<std::ptrdiff_t>(transfer_count);
        std::partial_sort(donor.begin(), boundary, donor.end(), [&](auto a, auto b) { return std::pair{distance(a), a} < std::pair{distance(b), b}; });
        auto receiver = small.members;
        receiver.insert(receiver.end(), donor.begin(), boundary);
        donor.erase(donor.begin(), boundary);
        if (auto receiver_driver = select(loads, receiver, placement, options.upstream_polarity);
            receiver_driver && fitsWireBudget(small, other, transfer_count, *receiver_driver)) {
          if (auto donor_driver = select(loads, donor, placement, options.upstream_polarity);
              donor_driver && receiver_driver->route.wirelength_um + donor_driver->route.wirelength_um <= wirelength(small) + wirelength(other)) {
            return RepairTrial{peer, {std::move(donor), std::move(donor_driver)}, PlacedCluster{std::move(receiver), std::move(receiver_driver)}};
          }
        }
      }
      return std::nullopt;
    };
    const auto workers = static_cast<int>(Wrapper::queryParallelWorkerCount());
    const auto block_size = static_cast<std::size_t>(workers) * 32U;
    const bool parallel_pricing = !omp_in_parallel() && workers > 1 && (all_terminal || clusters.size() >= 64U);
    std::vector<std::size_t> written_at(clusters.size(), 0U);
    std::vector<std::optional<RepairTrial>> trials(parallel_pricing ? std::min(block_size, order.size()) : 0U);
    std::vector<std::exception_ptr> errors(trials.size());
    std::vector<std::optional<Distribution>> distributions(trials.size());
    std::vector<std::exception_ptr> distribution_errors(trials.size());
    std::size_t last_site_write = 0U;
    const auto can_distribute = [&](const PlacedCluster& cluster) {
      return (all_terminal || cluster.driver) && !cluster.members.empty() && cluster.members.size() <= merge_threshold;
    };
    const auto update_range = [&](std::size_t begin, std::size_t end) {
      const bool initial_can_merge = active > options.minimum_clusters;
      const bool speculate = parallel_pricing && end - begin >= static_cast<std::size_t>(workers) && (!all_terminal || initial_can_merge);
      if (speculate) {
#pragma omp parallel for schedule(dynamic, 4) num_threads(workers) if (!omp_in_parallel())
        for (std::ptrdiff_t pos = static_cast<std::ptrdiff_t>(begin); pos < static_cast<std::ptrdiff_t>(end); ++pos) {
          const auto index = order[pos];
          auto& trial = trials[pos - begin];
          trial.reset();
          errors[pos - begin] = {};
          distributions[pos - begin].reset();
          distribution_errors[pos - begin] = {};
          if (!eligible(clusters[index].members.size())) {
            continue;
          }
          try {
            const auto nearby = nearby_groups(index);
            trial = price(index, nearby, initial_can_merge);
            if (!trial && initial_can_merge && can_distribute(clusters[index])) {
              try {
                distributions[pos - begin] = priceDistribution(loads, clusters, index, nearby, placement, routing, options, sizing, all_terminal, arrival,
                                                               sites, limits, bounds, round != 0U);
              } catch (...) {
                distribution_errors[pos - begin] = std::current_exception();
              }
            }
          } catch (...) {
            errors[pos - begin] = std::current_exception();
          }
        }
      }
      for (std::size_t pos = begin; pos < end; ++pos) {
        const auto index = order[pos];
        auto& small = clusters[index];
        if (!eligible(small.members.size())) {
          continue;
        }
        const auto nearby = nearby_groups(index);
        const bool can_merge = active > options.minimum_clusters;
        const bool stale = !speculate || can_merge != initial_can_merge || written_at[index] > begin
                           || std::ranges::any_of(neighbors[index], [&](auto peer) { return written_at[peer] > begin; });
        bool pair_committed = false;
        if (!all_terminal || can_merge) {
          if (!stale && errors[pos - begin]) {
            std::rethrow_exception(errors[pos - begin]);
          }
          auto trial = stale ? price(index, nearby, can_merge) : std::move(trials[pos - begin]);
          if (trial) {
            if (!all_terminal) {
              sites.remove(site(index));
              sites.remove(site(trial->peer));
            }
            clusters[trial->peer] = std::move(trial->other);
            bounds[trial->peer] = summarizeBounds(loads, clusters[trial->peer].members);
            ++versions[identities[index]];
            ++versions[identities[trial->peer]];
            written_at[trial->peer] = written_at[index] = pos + 1U;
            changed = true;
            pair_committed = true;
            last_site_write = pos + 1U;
            if (trial->receiver) {
              small = std::move(*trial->receiver);
              bounds[index] = summarizeBounds(loads, small.members);
              sites.insert(site(index));
              sites.insert(site(trial->peer));
            } else {
              small.members.clear();
              if (!all_terminal) {
                sites.insert(site(trial->peer));
              }
              --active;
              continue;
            }
          }
        }
        if (active > options.minimum_clusters && can_distribute(small)) {
          const bool refresh = stale || pair_committed || (!all_terminal && last_site_write > begin);
          if (!refresh && distribution_errors[pos - begin]) {
            std::rethrow_exception(distribution_errors[pos - begin]);
          }
          auto distribution = refresh ? priceDistribution(loads, clusters, index, nearby, placement, routing, options, sizing, all_terminal, arrival, sites,
                                                          limits, bounds, round != 0U)
                                      : std::move(distributions[pos - begin]);
          if (!distribution) {
            continue;
          }
          commitDistribution(loads, clusters, index, nearby, all_terminal, sites, bounds, std::move(*distribution));
          last_site_write = pos + 1U;
          ++versions[identities[index]];
          written_at[index] = pos + 1U;
          for (const auto peer : nearby) {
            ++versions[identities[peer]];
            written_at[peer] = pos + 1U;
          }
          --active;
          changed = true;
        }
      }
    };
    for (std::size_t begin = 0U; begin < order.size(); begin += block_size) {
      update_range(begin, std::min(order.size(), begin + block_size));
    }
    std::size_t write = 0U;
    for (std::size_t read = 0U; read < clusters.size(); ++read) {
      if (!clusters[read].members.empty()) {
        if (write != read) {
          clusters[write] = std::move(clusters[read]);
          identities[write] = identities[read];
        }
        ++write;
      }
    }
    clusters.resize(write);
    identities.resize(write);
    if (!changed) {
      return;
    }
  }
}

struct ClusterPairTrial
{
  std::size_t receiver;
  PlacedCluster donor;
  PlacedCluster destination;
  std::pair<double, double> cost_change;
};

auto considerPair(std::optional<ClusterPairTrial>& best, std::size_t peer, const PlacedCluster& source, const PlacedCluster& destination,
                  const LoadGroup& remaining, const DriverChoice& donor, LoadGroup members, const DriverChoice& receiver, bool all_terminal) -> void
{
  LeafCost before;
  before.include(source.driver);
  before.include(destination.driver);
  LeafCost after;
  after.include(donor);
  after.include(receiver);
  const auto change = std::pair{after.area - before.area, after.wire - before.wire};
  const bool improves = all_terminal ? improvesAreaWire(before, after) : change.first < 0.0 && change.second <= 0.0 && after.arrival <= before.arrival;
  if (improves && (!best || std::pair{change, peer} < std::pair{best->cost_change, best->receiver})) {
    best = ClusterPairTrial{peer, {remaining, donor}, {std::move(members), receiver}, change};
  }
}

auto rebalance(std::span<const ClockLoad> loads, std::vector<PlacedCluster>& clusters, const DriverPlacement& placement, const RouteEstimator& routing,
               const ClusterLevelOptions& options, const LeafSizing& sizing, bool all_terminal, const PlacementBounds& limits) -> void
{
  if (clusters.size() < 2U || std::ranges::none_of(clusters, [&](const auto& cluster) -> bool {
        return cluster.members.size() > 1U && cluster.driver && (all_terminal || sizing.upsized(*cluster.driver));
      })) {
    return;
  }
  std::vector<Point<int>> centers;
  centers.reserve(clusters.size());
  for (const auto& cluster : clusters) {
    centers.push_back(clusterCenter(loads, cluster));
  }
  std::vector<Point<int>> points;
  points.reserve(loads.size());
  for (const auto& load : loads) {
    points.push_back(load.access_geom.point);
  }
  const auto neighbors = NearestGroups(centers, points);
  const auto nearby_groups = NearestGroups(centers);
  // Ordered members preserve the route builder's tie breaks. A bounded
  // private cache shares exact prices across overlapping donor trials.
  struct Price
  {
    LoadGroup members;
    std::shared_ptr<const DriverChoice> driver;
  };
  using Prices = std::array<Price, 1024U>;
  const auto evaluate = [&](std::size_t index, const auto& read, Prices& prices) -> std::optional<ClusterPairTrial> {
    const auto price = [&](const LoadGroup& members) -> std::shared_ptr<const DriverChoice> {
      auto key = members.size();
      for (const auto id : members) {
        key ^= id + 0x9e3779b9U + (key << 6U) + (key >> 2U);
      }
      auto& entry = prices[(key ^ (key >> 17U)) % prices.size()];
      if (entry.members != members) {
        auto driver = limits.excludes(summarizeBounds(loads, members), members.size())
                          ? std::nullopt
                          : select(loads, members, placement, options.upstream_polarity, options.price_trunk_depth);
        entry = {members, driver ? std::make_shared<const DriverChoice>(std::move(*driver)) : nullptr};
      }
      return entry.driver;
    };
    const auto& source = read(index);
    if (source.members.size() < 2U || !source.driver || (!all_terminal && !sizing.upsized(*source.driver))) {
      return std::nullopt;
    }
    std::optional<ClusterPairTrial> best;
    for (const auto member : source.members) {
      LoadGroup receivers;
      const auto point = points[member];
      const auto distance = routing.distance(point, source.driver->output);
      for (const auto peer : neighbors[member]) {
        const auto& destination = read(peer);
        if (peer != index && destination.driver && destination.members.size() < options.max_fanout
            && routing.distance(point, destination.driver->output) < distance) {
          receivers.push_back(peer);
        }
      }
      if (receivers.empty()) {
        continue;
      }
      auto remaining = source.members;
      std::erase(remaining, member);
      const auto donor = price(remaining);
      if (!donor) {
        continue;
      }
      for (const auto peer : receivers) {
        const auto& destination = read(peer);
        const double old_area = source.driver->master->driver.liberty.area_um2 + destination.driver->master->driver.liberty.area_um2;
        const double min_area = donor->master->driver.liberty.area_um2 + sizing.minimum_area;
        if ((all_terminal ? min_area > old_area : min_area >= old_area) || (best && min_area - old_area > best->cost_change.first)) {
          continue;
        }
        auto members = destination.members;
        members.push_back(member);
        if (all_terminal && min_area == old_area
            && donor->route.wirelength_um + groupHpwl(loads, members) / routing.rc().dbu_per_um >= wirelength(source) + wirelength(destination)) {
          continue;
        }
        if (const auto& receiver = price(members)) {
          considerPair(best, peer, source, destination, remaining, *donor, std::move(members), *receiver, all_terminal);
        }
      }
    }
    for (const auto peer : nearby_groups[index]) {
      const auto& destination = read(peer);
      if (!destination.driver) {
        continue;
      }
      auto members = source.members;
      members.insert(members.end(), destination.members.begin(), destination.members.end());
      const double original_area = source.driver->master->driver.liberty.area_um2 + destination.driver->master->driver.liberty.area_um2;
      const bool at_minimum_area = all_terminal && !sizing.upsized(*source.driver) && !sizing.upsized(*destination.driver);
      visitCuts(loads, members, [&](auto left, auto right) -> void {
        if (left.size() > options.max_fanout || right.size() > options.max_fanout) {
          return;
        }
        if (at_minimum_area
            && ((groupHpwl(loads, left) + groupHpwl(loads, right)) / routing.rc().dbu_per_um >= wirelength(source) + wirelength(destination)
                || (left.size() == source.members.size()
                    && std::ranges::all_of(left, [&](auto id) { return std::ranges::find(source.members, id) != source.members.end(); }))
                || (right.size() == source.members.size()
                    && std::ranges::all_of(right, [&](auto id) { return std::ranges::find(source.members, id) != source.members.end(); })))) {
          return;
        }
        if (best && sizing.minimum_area + sizing.minimum_area - original_area > best->cost_change.first) {
          return;
        }
        const LoadGroup lhs(left.begin(), left.end());
        const auto donor = price(lhs);
        if (!donor || (best && donor->master->driver.liberty.area_um2 + sizing.minimum_area - original_area > best->cost_change.first)) {
          return;
        }
        LoadGroup rhs(right.begin(), right.end());
        if (const auto& receiver = price(rhs)) {
          considerPair(best, peer, source, destination, lhs, *donor, std::move(rhs), *receiver, all_terminal);
        }
      });
    }
    return best;
  };

  struct Trial
  {
    std::optional<ClusterPairTrial> edit;
    boost::container::small_vector<std::pair<std::size_t, std::size_t>, 16U> reads;
    std::exception_ptr error;
    std::size_t write_version = 0U;
  };
  const auto count = clusters.size();
  const auto workers = Wrapper::queryParallelWorkerCount();
  const auto partitions = std::max<std::size_t>(1U, std::min(count, workers));
  std::vector<Trial> trials(count);
  std::vector<std::size_t> written_after(count);
  const auto price_start = std::chrono::steady_clock::now();
  // Replay greedy order within each partition without resizing the
  // OpenMP team between successive cluster levels.
#pragma omp parallel for schedule(static) num_threads(static_cast<int>(workers)) if (!omp_in_parallel() && partitions > 1U && count >= 2U * workers)
  for (std::size_t partition = 0U; partition < partitions; ++partition) {
    const auto begin = count * partition / partitions;
    const auto end = count * (partition + 1U) / partitions;
    std::unordered_map<std::size_t, std::pair<const PlacedCluster*, std::size_t>> local_edits;
    Prices prices;
    for (std::size_t index = begin; index < end; ++index) {
      auto& trial = trials[index];
      trial.write_version = index + 1U;
      try {
        trial.edit = evaluate(
            index,
            [&](std::size_t id) -> const PlacedCluster& {
              const auto found = local_edits.find(id);
              const auto version = found == local_edits.end() ? 0U : found->second.second;
              trial.reads.emplace_back(id, version);
              return version == 0U ? clusters[id] : *found->second.first;
            },
            prices);
        if (trial.edit) {
          local_edits.insert_or_assign(index, std::pair{&trial.edit->donor, trial.write_version});
          local_edits.insert_or_assign(trial.edit->receiver, std::pair{&trial.edit->destination, trial.write_version});
        }
      } catch (...) {
        trial.error = std::current_exception();
      }
    }
  }
  const auto pricing_s = std::chrono::duration<double>(std::chrono::steady_clock::now() - price_start).count();
  const auto commit_start = std::chrono::steady_clock::now();
  std::size_t repriced = 0U;
  std::size_t next_revision = count + 1U;
  Prices serial_prices;
  for (std::size_t index = 0U; index < count; ++index) {
    auto& trial = trials[index];
    const bool valid = std::ranges::all_of(trial.reads, [&](const auto& read) { return written_after[read.first] == read.second; });
    if (!valid) {
      ++repriced;
      auto edit = evaluate(index, [&](std::size_t id) -> const PlacedCluster& { return clusters[id]; }, serial_prices);
      // An identical edit keeps its promised version so other trials can
      // still consume that result in the original sequential commit order.
      if (edit
          && (!trial.edit || trial.edit->receiver != edit->receiver || trial.edit->donor.members != edit->donor.members
              || trial.edit->destination.members != edit->destination.members)) {
        trial.write_version = next_revision++;
      }
      trial.edit = std::move(edit);
    } else if (trial.error) {
      std::rethrow_exception(trial.error);
    }
    if (trial.edit) {
      const auto peer = trial.edit->receiver;
      clusters[index] = std::move(trial.edit->donor);
      clusters[peer] = std::move(trial.edit->destination);
      written_after[index] = trial.write_version;
      written_after[peer] = trial.write_version;
    }
  }
  CTSLOG.info(Loc::current(), "Clock rebalance pricing: clusters=", count, ", reruns=", repriced, ", pricing_s=", pricing_s,
              ", ordered_commit_s=", std::chrono::duration<double>(std::chrono::steady_clock::now() - commit_start).count());
}

auto splitStretchedLeaves(std::span<const ClockLoad> loads, std::vector<PlacedCluster>& clusters, const DriverPlacement& placement,
                          const RouteEstimator& routing, Polarity polarity, double minimum_input_cap) -> void
{
  const auto& rc = routing.rc();
  const double cap_per_um = rc.capacitance_per_um_pf > 0.0 ? rc.capacitance_per_um_pf : rc.timing_capacitance_per_um_pf;
  if (clusters.size() < 2U || cap_per_um <= 0.0) {
    return;
  }
  const auto site = [&](std::size_t index) -> ClusterSiteEntry { return {indexedPoint(clusterInput(loads, clusters[index]).access_geom.point), index}; };
  std::vector<ClusterSiteEntry> entries;
  entries.reserve(clusters.size());
  for (std::size_t index = 0U; index < clusters.size(); ++index) {
    entries.push_back(site(index));
  }
  ClusterSites sites(entries.begin(), entries.end());
  struct SplitTrial
  {
    std::array<PlacedCluster, 2U> parts;
    Point<int> added_site;
    double pair_distance_dbu;
    double saved_um;
    double input_cap_change_pf;
  };
  const auto price_splits = [&](std::size_t index) -> std::vector<SplitTrial> {
    const auto& cluster = clusters[index];
    std::vector<SplitTrial> trials;
    if (!cluster.driver || cluster.members.size() < 2U * kMinBranchFanout || wirelength(cluster) <= 0.0) {
      return trials;
    }
    const auto& original = cluster.driver->load;
    const double pin_cap_floor = 2.0 * minimum_input_cap - original.pin_cap_pf;
    visitCuts(loads, cluster.members, [&](auto left, auto right) -> void {
      if (left.size() < kMinBranchFanout || right.size() < kMinBranchFanout) {
        return;
      }
      const double wire_floor = (groupHpwl(loads, left) + groupHpwl(loads, right)) / rc.dbu_per_um;
      const double optimistic_saving = wirelength(cluster) - wire_floor;
      if (optimistic_saving <= 0.0 || optimistic_saving * cap_per_um - pin_cap_floor <= 0.0) {
        return;
      }
      LoadGroup lhs(left.begin(), left.end());
      LoadGroup rhs(right.begin(), right.end());
      auto first = select(loads, lhs, placement, polarity);
      auto second = select(loads, rhs, placement, polarity);
      if (!first || !second || std::max(first->load.arrival_max_ns, second->load.arrival_max_ns) > original.arrival_max_ns) {
        return;
      }
      const double saved_um = wirelength(cluster) - first->route.wirelength_um - second->route.wirelength_um;
      const double pin_cap = first->load.pin_cap_pf + second->load.pin_cap_pf - original.pin_cap_pf;
      if (saved_um <= 0.0 || saved_um * cap_per_um - pin_cap <= 0.0) {
        return;
      }
      const auto a = first->load.access_geom.point;
      const auto b = second->load.access_geom.point;
      const auto origin = original.access_geom.point;
      trials.push_back({{PlacedCluster{std::move(lhs), std::move(first)}, PlacedCluster{std::move(rhs), std::move(second)}},
                        ManhattanDbu(a, origin) <= ManhattanDbu(b, origin) ? b : a,
                        ManhattanDbu(a, b),
                        saved_um,
                        pin_cap});
    });
    return trials;
  };
  const auto initial_size = clusters.size();
  const auto workers = static_cast<int>(Wrapper::queryParallelWorkerCount());
  const auto block_size = static_cast<std::size_t>(workers) * 32U;
  std::vector<std::vector<SplitTrial>> priced(std::min(initial_size, block_size));
  std::vector<std::exception_ptr> errors(priced.size());
  for (std::size_t begin = 0U; begin < initial_size; begin += block_size) {
    const auto count = static_cast<std::ptrdiff_t>(std::min(block_size, initial_size - begin));
#pragma omp parallel for schedule(dynamic, 4) num_threads(workers) if (!omp_in_parallel() && workers > 1 && count >= workers)
    for (std::ptrdiff_t slot = 0; slot < count; ++slot) {
      errors[slot] = {};
      try {
        priced[slot] = price_splits(begin + slot);
      } catch (...) {
        errors[slot] = std::current_exception();
      }
    }
    // The wire cost to the existing tree observes all previously accepted
    // splits. Only independent driver placement and routing are speculative.
    for (std::ptrdiff_t slot = 0; slot < count; ++slot) {
      if (errors[slot]) {
        std::rethrow_exception(errors[slot]);
      }
      const auto index = begin + slot;
      SplitTrial* best = nullptr;
      double best_saving = 0.0;
      for (auto& trial : priced[slot]) {
        if (trial.saved_um * cap_per_um - trial.input_cap_change_pf <= best_saving) {
          continue;
        }
        const auto point = indexedPoint(trial.added_site);
        double extra_dbu = trial.pair_distance_dbu;
        for (auto peer = sites.qbegin(bgi::nearest(point, sites.size())); peer != sites.qend(); ++peer) {
          if (bg::distance(point, peer->first) >= extra_dbu) {
            break;
          }
          if (peer->second != index) {
            const auto& location = clusterInput(loads, clusters[peer->second]).access_geom.point;
            extra_dbu = std::min(extra_dbu, ManhattanDbu(trial.added_site, location));
          }
        }
        const double net_saving_um = trial.saved_um - extra_dbu / rc.dbu_per_um;
        const double saving_pf = net_saving_um * cap_per_um - trial.input_cap_change_pf;
        if (net_saving_um > 0.0 && saving_pf > best_saving) {
          best = &trial;
          best_saving = saving_pf;
        }
      }
      if (best != nullptr) {
        sites.remove(site(index));
        clusters[index] = std::move(best->parts.front());
        clusters.push_back(std::move(best->parts.back()));
        sites.insert(site(index));
        sites.insert(site(clusters.size() - 1U));
      }
    }
  }
}

}  // namespace

ClusterHuddler::ClusterHuddler(std::span<const ClusterNode> nodes, std::span<const std::size_t> ids, const StageTimingModel& timing,
                               const RouteEstimator& routing, double minimum_route_pitch_dbu)
    : _min_step_dbu(std::max(1.0, minimum_route_pitch_dbu)),
      _min_full_track_cap_per_um(routing.minFullTrackCapPerUm()),
      _max_hard_cap_pf(timing.masters().empty() ? 0.0 : std::ranges::max_element(timing.masters(), {}, &MasterTiming::hard_cap_pf)->hard_cap_pf),
      _dbu_per_um(routing.rc().dbu_per_um)
{
  for (std::size_t member = 0U; member < ids.size(); ++member) {
    const auto& child = nodes[ids[member]];
    if (child.load.kind != LoadKind::kBuiltBuffer || !child.driver || child.children.empty()) {
      continue;
    }
    if (_pull_budgets_dbu.empty()) {
      _members.resize(ids.size());
      for (std::size_t index = 0U; index < ids.size(); ++index) {
        _members[index].load = nodes[ids[index]].load;
      }
      _own_budgets_dbu.resize(ids.size());
      _electrical_budgets_dbu.resize(ids.size());
      _pull_budgets_dbu.resize(ids.size());
    }
    auto& snapshot = _members[member];
    snapshot.driver = child.driver;
    snapshot.child_loads.reserve(child.children.size());
    auto lower = nodes[child.children.front()].load.access_geom.point;
    auto upper = lower;
    for (const auto grandchild : child.children) {
      const auto& load = nodes[grandchild].load;
      snapshot.child_loads.push_back(load);
      const auto& p = load.access_geom.point;
      lower = {std::min(lower.get_x(), p.get_x()), std::min(lower.get_y(), p.get_y())};
      upper = {std::max(upper.get_x(), p.get_x()), std::max(upper.get_y(), p.get_y())};
    }
    snapshot.child_bounds = {lower, upper};
    const auto& current = *child.driver->master;
    _own_budgets_dbu[member] = pullBudgetDbu(*child.driver, current, routing, snapshot.child_loads);
    _electrical_budgets_dbu[member] = _own_budgets_dbu[member];
    snapshot.trunk = !drivesTerminal(nodes, child);
    _leaf_adjacent &= !snapshot.trunk;
    if (!snapshot.trunk) {
      const double span = ManhattanDbu(snapshot.child_bounds.get_lower_left(), snapshot.child_bounds.get_upper_right());
      const double outside = outsideSpanDbu(snapshot.child_bounds, child.driver->output);
      // The longest allowed move crosses the whole sink box and reaches the farthest allowed edge.
      _own_budgets_dbu[member] = std::min(_own_budgets_dbu[member], outside + span + std::max(outside, span));
    }
    _pull_budgets_dbu[member] = _own_budgets_dbu[member];
    if (snapshot.trunk) {
      const auto strongest = std::find_if(timing.masters().rbegin(), timing.masters().rend(), [&](const auto& master) -> bool {
        return master.driver.liberty.timing_arc.negative_unate == current.driver.liberty.timing_arc.negative_unate;
      });
      if (strongest != timing.masters().rend()) {
        _pull_budgets_dbu[member] = std::max(_pull_budgets_dbu[member], pullBudgetDbu(*child.driver, *strongest, routing, snapshot.child_loads));
      }
    }
  }
}

auto ClusterHuddler::huddleCluster(const LoadGroup& members, const DriverPlacement& placement, Polarity upstream_polarity, bool extend_leaves,
                                   std::optional<Point<int>> toward, MoveCache* move_cache) const -> std::optional<PlacedCluster>
{
  if (_pull_budgets_dbu.empty()) {
    return std::nullopt;
  }
  const auto point = [&](auto member) -> Point<int> { return _members[member].load.access_geom.point; };
  auto low = point(members.front());
  auto high = low;
  std::vector<ClockLoad> original_loads;
  original_loads.reserve(members.size());
  for (const auto member : members) {
    const auto p = point(member);
    low = {std::min(low.get_x(), p.get_x()), std::min(low.get_y(), p.get_y())};
    high = {std::max(high.get_x(), p.get_x()), std::max(high.get_y(), p.get_y())};
    original_loads.push_back(_members[member].load);
  }
  const Point<int> center{std::midpoint(low.get_x(), high.get_x()), std::midpoint(low.get_y(), high.get_y())};
  const auto target = toward.value_or(center);
  const auto select_parent
      = [&](std::span<const ClockLoad> loads) { return toward ? placement.selectMerge(loads, upstream_polarity) : placement.select(loads, upstream_polarity); };
  struct MovableChild
  {
    std::size_t index;
    const DriverChoice* original;
    std::span<const ClockLoad> loads;
    bool trunk;
    Rect<int> child_bounds;
  };
  std::vector<MovableChild> movable;
  for (std::size_t index = 0U; index < members.size(); ++index) {
    const auto member = members[index];
    if (std::max(_pull_budgets_dbu[member], extend_leaves ? _electrical_budgets_dbu[member] : 0.0) < 1.0 || point(member) == target) {
      continue;
    }
    const auto& snapshot = _members[member];
    movable.push_back(MovableChild{index, &*snapshot.driver, snapshot.child_loads, snapshot.trunk, snapshot.child_bounds});
  }
  if (movable.empty()) {
    return std::nullopt;
  }

  for (const bool allow_trunk_upsize : {false, true}) {
    const auto budget_for = [&](std::size_t member) {
      const auto budget = allow_trunk_upsize ? _pull_budgets_dbu[member] : _own_budgets_dbu[member];
      return extend_leaves ? std::max(budget, _electrical_budgets_dbu[member]) : budget;
    };
    if (allow_trunk_upsize && std::ranges::none_of(movable, [&](const auto& child) {
          const auto member = members[child.index];
          return child.trunk && _pull_budgets_dbu[member] > _own_budgets_dbu[member];
        })) {
      break;
    }
    if (_dbu_per_um > 0.0 && _max_hard_cap_pf > 0.0) {
      double pin_cap = 0.0;
      bool has_built = false;
      double opt_min_x = std::numeric_limits<double>::infinity();
      double opt_max_x = -opt_min_x;
      double opt_min_y = opt_min_x;
      double opt_max_y = opt_max_x;
      for (const auto member : members) {
        const auto& load = _members[member].load;
        pin_cap += load.pin_cap_pf;
        has_built = has_built || load.kind == LoadKind::kBuiltBuffer;
        const auto p = load.access_geom.point;
        const double budget = budget_for(member);
        const double move = std::min(budget, ManhattanDbu(p, target));
        const double ox = p.get_x() < target.get_x() ? std::min<double>(target.get_x(), p.get_x() + move) : std::max<double>(target.get_x(), p.get_x() - move);
        const double oy = p.get_y() < target.get_y() ? std::min<double>(target.get_y(), p.get_y() + move) : std::max<double>(target.get_y(), p.get_y() - move);
        opt_min_x = std::min(opt_min_x, ox);
        opt_max_x = std::max(opt_max_x, ox);
        opt_min_y = std::min(opt_min_y, oy);
        opt_max_y = std::max(opt_max_y, oy);
      }
      const double opt_hpwl_um = ((opt_max_x - opt_min_x) + (opt_max_y - opt_min_y)) / _dbu_per_um;
      if (pin_cap > _max_hard_cap_pf
          || (has_built && _min_full_track_cap_per_um > 0.0 && pin_cap + opt_hpwl_um * _min_full_track_cap_per_um > _max_hard_cap_pf)) {
        continue;
      }
    }
    const auto move = [&](const MovableChild& child, double step) -> std::optional<DriverChoice> {
      const auto& original = *child.original;
      const auto origin = original.load.access_geom.point;
      const auto desired = placement.trunkAccessTarget(origin, PullToward(origin, target, step));
      if (desired == origin) {
        return std::nullopt;
      }
      // Legalization anchors the output, while the parent reaches the input.
      const auto translate = [](int output, int input, int desired_input) -> int {
        const auto shifted = static_cast<int64_t>(output) + desired_input - input;
        return static_cast<int>(std::clamp<int64_t>(shifted, std::numeric_limits<int>::min(), std::numeric_limits<int>::max()));
      };
      const Point<int> anchor{translate(original.output.get_x(), origin.get_x(), desired.get_x()),
                              translate(original.output.get_y(), origin.get_y(), desired.get_y())};
      const auto& box = child.child_bounds;
      // Keep leaf pull on the scale of the cluster it serves.
      const double span = ManhattanDbu(box.get_lower_left(), box.get_upper_right());
      const double site = CellSpanDbu(original.placement.geometry);
      const auto pull_policy = placement.exteriorPull();
      const bool compact_leaves = pull_policy != DriverPlacement::ExteriorPull::kUnrestricted;
      const bool compact_trunks = pull_policy == DriverPlacement::ExteriorPull::kBoundedLeavesAndTrunks;
      const bool bounded_leaf = !child.trunk && (!extend_leaves || compact_leaves);
      const double extension = compact_trunks ? std::max(site, span) : compact_leaves && extend_leaves ? 2.0 * span + site : span;
      const double leaf_extension_dbu = std::max(outsideSpanDbu(box, original.output), extension);
      if (bounded_leaf && outsideSpanDbu(box, anchor) > leaf_extension_dbu) {
        return std::nullopt;
      }
      auto driver = placement.repositionRobustAt(original, child.loads, anchor);
      if (allow_trunk_upsize && child.trunk) {
        driver = toward ? placement.selectMergeAt(child.loads, original.load.polarity, anchor)
                        : placement.selectRobustAt(child.loads, original.load.polarity, anchor);
      }
      if (driver && driver->pin_access_detours <= original.pin_access_detours && !placement.blocksTrunkAccessMove(original.output, driver->output)) {
        const auto moved = driver->load.access_geom.point;
        const auto& master = *driver->master;
        const auto hard_cap = LoadConstrainedCap(master.hard_cap_pf, master.driver.output_limits.cap_forced, child.loads);
        const auto routed_load = !(child.trunk ? compact_trunks : compact_leaves) ? driver->route.fullTrackLoadPf()
                                 : child.trunk ? RouteEstimator::projectedDetailedLoadPf(driver->route, hard_cap, true)
                                               : std::max(driver->route.fullTrackLoadPf(), RouteEstimator::projectedLeafLoadPf(driver->route, hard_cap, true));
        if (routed_load <= hard_cap && ManhattanDbu(origin, moved) <= step && ManhattanDbu(moved, target) < ManhattanDbu(origin, target)
            && (!bounded_leaf || outsideSpanDbu(box, driver->output) <= leaf_extension_dbu)) {
          return driver;
        }
      }
      return std::nullopt;
    };

    std::vector<double> max_steps;
    max_steps.reserve(movable.size());
    auto max_loads = original_loads;
    std::vector<PulledChild> max_pulls;
    double max_child_area = 0.0;
    double max_cell_step_dbu = _min_step_dbu;
    for (const auto& child : movable) {
      const auto member = members[child.index];
      const double budget = budget_for(member);
      const auto& geom = child.original->placement.geometry;
      const double child_step_floor = std::max(_min_step_dbu, static_cast<double>(std::min(geom.width_dbu, geom.height_dbu)));
      max_cell_step_dbu = std::max(max_cell_step_dbu, static_cast<double>(geom.width_dbu + geom.height_dbu));
      double lo = 0.0;
      std::optional<DriverChoice> furthest;
      const std::size_t cache_slot = allow_trunk_upsize ? 1U : 0U;
      const bool use_cache = toward.has_value() && move_cache != nullptr && move_cache->target == *toward && move_cache->extend_leaves == extend_leaves
                             && member < move_cache->furthest[cache_slot].size();
      if (use_cache && move_cache->furthest[cache_slot][member].has_value()) {
        lo = move_cache->furthest[cache_slot][member]->first;
        furthest = move_cache->furthest[cache_slot][member]->second;
      } else {
        double hi = std::min(budget, ManhattanDbu(point(member), target));
        furthest = move(child, hi);
        if (furthest) {
          lo = hi;
        } else {
          while (hi - lo > child_step_floor) {
            const auto mid = std::midpoint(lo, hi);
            if (auto trial = move(child, mid)) {
              lo = mid;
              furthest = std::move(trial);
            } else {
              hi = mid;
            }
          }
        }
        if (use_cache) {
          move_cache->furthest[cache_slot][member] = std::pair{lo, furthest};
        }
      }
      max_steps.push_back(lo);
      if (furthest) {
        max_child_area += furthest->master->driver.liberty.area_um2;
        max_loads[child.index] = furthest->load;
        max_pulls.push_back({member, std::move(*furthest)});
      } else {
        max_child_area += child.original->master->driver.liberty.area_um2;
      }
    }
    if (max_pulls.empty()) {
      continue;
    }
    auto parent = select_parent(max_loads);
    if (!parent) {
      continue;
    }
    const auto best_area = max_child_area + parent->master->driver.liberty.area_um2;
    const auto best_arrival = parent->load.arrival_max_ns;
    PlacedCluster best{members, std::move(parent), std::move(max_pulls)};
    if (toward) {
      return best;
    }
    const auto max_budget_dbu = std::ranges::max(max_steps);
    double lo = 0.0;
    double hi = 1.0;
    while ((hi - lo) * max_budget_dbu > max_cell_step_dbu) {
      const auto mid = std::midpoint(lo, hi);
      auto trial_loads = original_loads;
      std::vector<PulledChild> pulls;
      double area = 0.0;
      for (std::size_t i = 0U; i < movable.size(); ++i) {
        const auto& child = movable[i];
        // A failed smaller move leaves this child at its original pose.
        if (auto moved = move(child, mid * max_steps[i])) {
          area += moved->master->driver.liberty.area_um2;
          trial_loads[child.index] = moved->load;
          pulls.push_back({members[child.index], std::move(*moved)});
        } else {
          area += child.original->master->driver.liberty.area_um2;
        }
      }
      auto trial = select_parent(trial_loads);
      if (trial && area + trial->master->driver.liberty.area_um2 <= best_area && trial->load.arrival_max_ns <= best_arrival) {
        hi = mid;
        best.driver = std::move(trial);
        best.pulled_children = std::move(pulls);
      } else {
        lo = mid;
      }
    }
    return best;
  }
  return std::nullopt;
}

auto BuildClusterLevel(std::span<const ClockLoad> loads, const StageTimingModel& timing, const RouteEstimator& routing, const DriverPlacement& placement,
                       const ClusterLevelOptions& options, AssignmentWork& work, const ClusterHuddler* huddler) -> std::optional<std::vector<PlacedCluster>>
{
  if (loads.empty()) {
    return std::vector<PlacedCluster>{};
  }
  // OpenMP certification, repair, rebalance, and leaf-splitting workers must
  // not share a non-thread-safe CertificationCache.
  const auto parallel_placement = placement.withoutCertificationReuse();
  const bool invert = loads.front().polarity != options.upstream_polarity;
  const bool all_terminal = std::ranges::all_of(loads, terminal);
  const double full_track_rate = routing.minFullTrackCapPerUm();
  const auto capacity_rank = [&](const MasterTiming& master) {
    const double wire_reach = full_track_rate > 0.0 ? master.hard_cap_pf / full_track_rate : master.safe_wirelength_um;
    return std::tuple{master.driver.liberty.timing_arc.negative_unate == invert, std::min(master.loadLimitPf(all_terminal), master.hard_cap_pf),
                      all_terminal ? master.wireLimitUm(true) : std::min(master.safe_wirelength_um, wire_reach)};
  };
  const auto capacity = std::ranges::max_element(timing.masters(), {}, capacity_rank);
  if (capacity == timing.masters().end() || capacity->driver.liberty.timing_arc.negative_unate != invert) {
    return std::nullopt;
  }
  double minimum_area = std::numeric_limits<double>::infinity();
  double minimum_input_cap = std::numeric_limits<double>::infinity();
  for (const auto& master : timing.masters()) {
    const auto& cell = master.driver.liberty;
    if (cell.timing_arc.negative_unate == invert) {
      minimum_area = std::min(minimum_area, cell.area_um2);
      if (all_terminal) {
        minimum_input_cap = std::min(minimum_input_cap, cell.input_cap_pf);
      }
    }
  }
  // When reach sets the trunk depth, splitting a legal leaf also adds a
  // receiver to a long upstream route. Keep its wire in the comparison.
  const LeafSizing sizing{minimum_area, all_terminal && placement.needsLongTrunk()};
  const auto pull_budgets_dbu = huddler ? huddler->pullBudgetsDbu() : std::span<const double>{};
  const auto started = std::chrono::steady_clock::now();
  AssignmentSplits splits;
  auto pending = AssignClockLoads(loads, routing, *capacity, options.max_fanout, options.minimum_clusters, work, pull_budgets_dbu,
                                  all_terminal ? nullptr : &splits, huddler && huddler->leafAdjacent(), placement.usesPromotedTrunkAccess(),
                                  placement.pricesPromotedPartitions(), placement.usesPromotedReach());
  // The uncongested level retains the leaf-adjacent, minimum input-cap
  // solution. Drive alternatives belong where the frontier runs out of reach.
  auto certification_options = options;
  certification_options.price_trunk_depth &= options.compression_target.has_value() || splits.cap + splits.full_track > 0U;
  const auto assigned = std::chrono::steady_clock::now();
  const auto needs_driver = [&](const auto& members) -> bool { return members.size() != 1U || invert || terminal(loads[members.front()]); };
  struct CertifiedGroup
  {
    std::vector<PlacedCluster> clusters;
    std::vector<PulledChild> pulled_children;
    std::size_t irreducible_terminals = 0U;
    double max_irreducible_wire_um = 0.0;
    bool success = true;
  };
  const auto certify = [&](LoadGroup root) -> CertifiedGroup {
    CertifiedGroup certified;
    std::vector<LoadGroup> groups;
    groups.push_back(std::move(root));
    while (!groups.empty()) {
      auto members = std::move(groups.back());
      groups.pop_back();
      if (!needs_driver(members)) {
        certified.clusters.push_back({std::move(members), std::nullopt});
        continue;
      }
      auto driver = select(loads, members, parallel_placement, options.upstream_polarity, certification_options.price_trunk_depth);
      if (huddler && options.compression_target && members.size() >= kMinBranchFanout) {
        auto shared = huddler->huddleCluster(members, parallel_placement, options.upstream_polarity, true, options.compression_target);
        if (shared && (!driver || parallel_placement.sourceDistanceUm(shared->driver->load) < parallel_placement.sourceDistanceUm(driver->load))) {
          std::ranges::move(shared->pulled_children, std::back_inserter(certified.pulled_children));
          certified.clusters.push_back({std::move(shared->members), std::move(shared->driver)});
          continue;
        }
      }
      if (driver) {
        if (!sizing.compact && members.size() >= 2U && sizing.upsized(*driver)
            && (all_terminal || std::ranges::all_of(members, [&](auto id) -> bool { return terminal(loads[id]); }))) {
          if (auto leaves = splitLeaf(loads, members, *driver, parallel_placement, options.upstream_polarity)) {
            groups.push_back(std::move(leaves->back()));
            groups.push_back(std::move(leaves->front()));
            continue;
          }
        }
        certified.clusters.push_back({std::move(members), std::move(driver)});
        continue;
      }
      if (members.size() <= 1U) {
        if (members.size() == 1U && invert) {
          if (auto buffered = select(loads, members, parallel_placement, loads[members.front()].polarity)) {
            certified.clusters.push_back({std::move(members), std::move(buffered)});
            continue;
          }
        }
        if (members.size() == 1U && terminal(loads[members.front()])) {
          const auto& leaf_load = loads[members.front()];
          auto fallback = parallel_placement.selectIrreducibleSingleTerminal(leaf_load, options.upstream_polarity);
          if (!fallback && invert) {
            fallback = parallel_placement.selectIrreducibleSingleTerminal(leaf_load, leaf_load.polarity);
          }
          if (fallback) {
            ++certified.irreducible_terminals;
            certified.max_irreducible_wire_um = std::max(certified.max_irreducible_wire_um, fallback->route.wirelength_um);
            certified.clusters.push_back({std::move(members), std::move(*fallback)});
            continue;
          }
        }
        certified.success = false;
        break;
      }
      if (huddler) {
        auto huddled = huddler->huddleCluster(members, parallel_placement, options.upstream_polarity);
        if (!huddled) {
          huddled = huddler->huddleCluster(members, parallel_placement, options.upstream_polarity, true);
        }
        if (huddled) {
          std::ranges::move(huddled->pulled_children, std::back_inserter(certified.pulled_children));
          certified.clusters.push_back({std::move(huddled->members), std::move(huddled->driver)});
          continue;
        }
      }
      auto halves = split(loads, members, routing);
      groups.push_back(std::move(halves.back()));
      groups.push_back(std::move(halves.front()));
    }
    return certified;
  };
  const auto workers = static_cast<int>(Wrapper::queryParallelWorkerCount());
  std::vector<CertifiedGroup> certified(pending.size());
  std::vector<std::exception_ptr> errors(pending.size());
#pragma omp parallel for schedule(static) num_threads(workers) if (!omp_in_parallel() && workers > 1 && pending.size() >= static_cast<std::size_t>(workers))
  for (std::ptrdiff_t index = 0; index < std::ssize(pending); ++index) {
    try {
      certified[index] = certify(std::move(pending[index]));
    } catch (...) {
      errors[index] = std::current_exception();
    }
  }
  std::vector<PlacedCluster> result;
  std::vector<PulledChild> pulled_children;
  std::size_t irreducible_terminals = 0U;
  double max_irreducible_wire_um = 0.0;
  // Match the original depth-first stack order before mutating shared groups.
  for (auto index = certified.size(); index > 0U; --index) {
    auto& group = certified[index - 1U];
    if (errors[index - 1U]) {
      std::rethrow_exception(errors[index - 1U]);
    }
    if (!group.success) {
      return std::nullopt;
    }
    irreducible_terminals += group.irreducible_terminals;
    max_irreducible_wire_um = std::max(max_irreducible_wire_um, group.max_irreducible_wire_um);
    std::ranges::move(group.clusters, std::back_inserter(result));
    std::ranges::move(group.pulled_children, std::back_inserter(pulled_children));
  }
  if (irreducible_terminals > 0U) {
    CTSLOG.warn(Loc::current(), "Clock cluster level used irreducible single-terminal fallback: count=", irreducible_terminals,
                ", max_wirelength_um=", max_irreducible_wire_um);
  }
  // Any post-split repair must price the same child poses that AppendCluster
  // will use, including when a pulled child changes groups.
  std::vector<ClockLoad> effective_loads;
  if (!pulled_children.empty()) {
    effective_loads.assign(loads.begin(), loads.end());
    for (const auto& child : pulled_children) {
      effective_loads[child.member] = child.driver.load;
    }
    loads = effective_loads;
  }
  const auto certified_clusters = result.size();
  const auto certified_at = std::chrono::steady_clock::now();
  const PlacementBounds limits(timing, routing);
  repair(loads, result, parallel_placement, routing, certification_options, all_terminal, sizing, timing.stageDelay(), limits);
  const auto repaired = std::chrono::steady_clock::now();
  rebalance(loads, result, parallel_placement, routing, options, sizing, all_terminal, limits);
  const auto rebalanced = std::chrono::steady_clock::now();
  if (!pulled_children.empty()) {
    std::vector<PlacedCluster*> owners(loads.size());
    for (auto& cluster : result) {
      for (const auto member : cluster.members) {
        owners[member] = &cluster;
      }
    }
    for (auto& child : pulled_children) {
      owners[child.member]->pulled_children.push_back(std::move(child));
    }
  }
  if (all_terminal && !sizing.compact) {
    splitStretchedLeaves(loads, result, parallel_placement, routing, options.upstream_polarity, minimum_input_cap);
  }
  CTSLOG.info(Loc::current(), "Clock cluster level: loads=", loads.size(), ", clusters=", result.size(), ", compact_leaves=", sizing.compact,
              ", assigned_clusters=", pending.size(), ", certified_clusters=", certified_clusters, ", assignment_fanout_splits=", splits.fanout,
              ", assignment_cap_splits=", splits.cap, ", assignment_full_track_splits=", splits.full_track,
              ", assignment_s=", std::chrono::duration<double>(assigned - started).count(),
              ", certification_s=", std::chrono::duration<double>(certified_at - assigned).count(),
              ", repair_s=", std::chrono::duration<double>(repaired - certified_at).count(),
              ", rebalance_s=", std::chrono::duration<double>(rebalanced - repaired).count(),
              ", leaf_split_s=", std::chrono::duration<double>(std::chrono::steady_clock::now() - rebalanced).count());
  return result;
}

}  // namespace icts::clustering

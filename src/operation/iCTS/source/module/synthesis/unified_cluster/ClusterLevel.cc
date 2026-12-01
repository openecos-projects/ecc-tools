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

#include <algorithm>
#include <array>
#include <cstdint>
#include <iterator>
#include <limits>
#include <numeric>
#include <tuple>
#include <utility>

namespace icts::unified_cluster {
namespace {

constexpr std::size_t kMinBranchFanout = 2U;

auto select(std::span<const TimedClockLoad> loads, const LoadGroup& members, const DriverCandidatePlacement& placement, Polarity polarity)
    -> std::optional<DriverChoice>
{
  std::vector<TimedClockLoad> cluster;
  cluster.reserve(members.size());
  for (const auto index : members) {
    cluster.push_back(loads[index]);
  }
  return placement.select(cluster, polarity);
}

auto clusterCenter(std::span<const TimedClockLoad> loads, const PlacedCluster& cluster) -> Point<int>
{
  return cluster.driver ? cluster.driver->output : loads[cluster.members.front()].access_geom.point;
}

auto terminal(const TimedClockLoad& load) -> bool
{
  return load.kind == LoadKind::kSinkFF || load.kind == LoadKind::kSinkMacro;
}

auto splitCap(std::span<const TimedClockLoad> loads, std::span<const std::size_t> members, const ClusterRouting& routing) -> double
{
  auto lower = loads[members.front()].access_geom.point;
  auto upper = lower;
  double cap = 0.0;
  std::vector<TimedClockLoad> children;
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

auto visitCuts(std::span<const TimedClockLoad> loads, const LoadGroup& group, const auto& visit) -> void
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

auto split(std::span<const TimedClockLoad> loads, const LoadGroup& group, const ClusterRouting& routing) -> std::array<LoadGroup, 2U>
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

auto groupHpwl(std::span<const TimedClockLoad> loads, std::span<const std::size_t> members) -> double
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

auto splitLeaf(std::span<const TimedClockLoad> loads, const LoadGroup& members, const DriverChoice& driver, const DriverCandidatePlacement& placement,
               Polarity polarity) -> std::optional<std::array<LoadGroup, 2U>>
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

  [[nodiscard]] auto permits(const LeafCost& separate, const LeafCost& merged) const -> bool
  {
    return merged.arrival <= std::min(separate.arrival, level_latest) + stage_delay;
  }
};

auto consolidatesTrunk(const LeafCost& separate, const LeafCost& merged, const TrunkArrivalBudget& arrival) -> bool
{
  return merged.area < separate.area && merged.wire < separate.wire && arrival.permits(separate, merged);
}

auto clusterInput(std::span<const TimedClockLoad> loads, const PlacedCluster& cluster) -> const TimedClockLoad&
{
  return cluster.driver ? cluster.driver->load : loads[cluster.members.front()];
}

auto includeTrunk(LeafCost& cost, const PlacedCluster& cluster, std::span<const TimedClockLoad> loads) -> void
{
  cost.include(cluster.driver);
  cost.arrival = std::max(cost.arrival, clusterInput(loads, cluster).arrival_max_ns);
}

auto inputReach(const ClusterRouting& routing, const TimedClockLoad& from, const TimedClockLoad& to) -> std::optional<double>
{
  const auto route = routing.measure(from.access_geom.point, std::span(&to, 1U), from.access_geom.pin_layers);
  return route ? std::optional{route->wirelength_um} : std::nullopt;
}

auto nearestRemainingReach(std::span<const TimedClockLoad> loads, std::span<const PlacedCluster> clusters, const PlacedCluster& removed,
                           const ClusterRouting& routing) -> std::optional<double>
{
  const auto& from = clusterInput(loads, removed);
  std::optional<double> nearest;
  for (const auto& peer : clusters) {
    if (&peer == &removed || peer.members.empty()) {
      continue;
    }
    const auto& to = clusterInput(loads, peer);
    if (nearest && ManhattanDbu(from.access_geom.point, to.access_geom.point) / routing.rc().dbu_per_um >= *nearest) {
      continue;
    }
    if (const auto reach = inputReach(routing, from, to); reach && (!nearest || *reach < *nearest)) {
      nearest = reach;
    }
  }
  return nearest;
}

auto mayMerge(std::span<const TimedClockLoad> loads, const PlacedCluster& first, const PlacedCluster& second, const DriverChoice& replacement,
              const ClusterRouting& routing, bool all_terminal, const LeafSizing& sizing, const TrunkArrivalBudget& arrival) -> bool
{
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

auto distribute(std::span<const TimedClockLoad> loads, std::vector<PlacedCluster>& clusters, std::size_t index, const LoadGroup& neighbors,
                const DriverCandidatePlacement& placement, const ClusterRouting& routing, const ClusterLevelOptions& options, const LeafSizing& sizing,
                bool all_terminal, const TrunkArrivalBudget& arrival) -> bool
{
  auto& small = clusters[index];
  const auto slots = std::accumulate(neighbors.begin(), neighbors.end(), std::size_t{0U}, [&](auto available, auto peer) -> std::size_t {
    const auto count = clusters[peer].members.size();
    return count == 0U ? available : available + options.max_fanout - count;
  });
  if (slots < small.members.size()) {
    return false;
  }
  std::vector<std::optional<PlacedCluster>> replacements(neighbors.size());
  const auto current = [&](std::size_t i) -> const PlacedCluster& {
    const auto& replacement = replacements[i];
    return replacement ? *replacement : clusters[neighbors[i]];
  };
  LoadGroup order;
  order.reserve(neighbors.size());
  for (const auto member : small.members) {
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
      auto members = current(i).members;
      members.push_back(member);
      if (auto driver = select(loads, members, placement, options.upstream_polarity);
          driver && (!all_terminal || fitsWireBudget(original, small, members.size() - original.members.size(), *driver))) {
        replacement = PlacedCluster{std::move(members), std::move(driver)};
        added = true;
        break;
      }
    }
    if (!added) {
      return false;
    }
  }
  if (!all_terminal || std::ranges::any_of(replacements, [&](const auto& replacement) -> bool {
        return replacement && replacement->driver && sizing.upsized(*replacement->driver);
      })) {
    LeafCost separate;
    separate.include(small.driver);
    if (!all_terminal) {
      // Dissolving this cluster eliminates its input from the parent net.
      const auto reach = nearestRemainingReach(loads, clusters, small, routing);
      if (!reach) {
        return false;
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
      return false;
    }
  }
  for (std::size_t i = 0U; i < neighbors.size(); ++i) {
    auto& replacement = replacements[i];
    if (replacement) {
      clusters[neighbors[i]] = std::move(*replacement);
    }
  }
  small.members.clear();
  return true;
}

auto repair(std::span<const TimedClockLoad> loads, std::vector<PlacedCluster>& clusters, const DriverCandidatePlacement& placement,
            const ClusterRouting& routing, const ClusterLevelOptions& options, bool all_terminal, const LeafSizing& sizing, double stage_delay) -> void
{
  TrunkArrivalBudget arrival{-std::numeric_limits<double>::infinity(), stage_delay};
  for (const auto& cluster : clusters) {
    const auto& load = cluster.driver ? cluster.driver->load : loads[cluster.members.front()];
    arrival.level_latest = std::max(arrival.level_latest, load.arrival_max_ns);
  }
  const auto center = [&](const PlacedCluster& cluster) -> Point<int> { return clusterCenter(loads, cluster); };
  for (unsigned round = 0U; round < 2U; ++round) {
    if (clusters.size() <= 1U) {
      return;
    }
    std::vector<Point<int>> centers;
    centers.reserve(clusters.size());
    for (const auto& cluster : clusters) {
      centers.push_back(center(cluster));
    }
    const auto neighbors = NearestGroups(centers);
    std::size_t active = clusters.size();
    bool changed = false;
    const auto merge_threshold = options.max_fanout - 1U;
    LoadGroup order(clusters.size());
    std::iota(order.begin(), order.end(), 0U);
    std::ranges::sort(order, [&](auto a, auto b) -> bool { return std::pair{clusters[a].members.size(), a} < std::pair{clusters[b].members.size(), b}; });
    for (const auto index : order) {
      auto& small = clusters[index];
      if (small.members.empty() || (small.members.size() >= kMinBranchFanout && small.members.size() > merge_threshold)) {
        continue;
      }
      auto nearby = neighbors[index];
      const auto key = [&](std::size_t peer) -> std::pair<double, std::size_t> { return {routing.distance(center(small), center(clusters[peer])), peer}; };
      std::erase_if(nearby, [&](std::size_t peer) -> bool { return clusters[peer].members.empty(); });
      std::ranges::sort(nearby, {}, key);
      for (const auto peer : nearby) {
        auto& other = clusters[peer];
        const auto combined = other.members.size() + small.members.size();
        if (active > options.minimum_clusters && combined <= options.max_fanout) {
          auto merged = other.members;
          merged.insert(merged.end(), small.members.begin(), small.members.end());
          if (auto driver = select(loads, merged, placement, options.upstream_polarity);
              driver && mayMerge(loads, other, small, *driver, routing, all_terminal, sizing, arrival)) {
            other = {std::move(merged), std::move(driver)};
            small.members.clear();
            --active;
            changed = true;
            break;
          }
        }
        if (all_terminal || small.members.size() >= kMinBranchFanout || combined < 2U * kMinBranchFanout || options.max_fanout < kMinBranchFanout) {
          continue;
        }
        const auto transfer_count = kMinBranchFanout - small.members.size();
        auto donor = other.members;
        const auto distance = [&](std::size_t member) -> double { return routing.distance(center(small), loads[member].access_geom.point); };
        const auto boundary = donor.begin() + static_cast<std::ptrdiff_t>(transfer_count);
        std::partial_sort(donor.begin(), boundary, donor.end(), [&](auto a, auto b) -> bool { return std::pair{distance(a), a} < std::pair{distance(b), b}; });
        auto receiver = small.members;
        receiver.insert(receiver.end(), donor.begin(), boundary);
        donor.erase(donor.begin(), boundary);
        auto receiver_driver = select(loads, receiver, placement, options.upstream_polarity);
        if (receiver_driver && fitsWireBudget(small, other, transfer_count, *receiver_driver)) {
          if (auto donor_driver = select(loads, donor, placement, options.upstream_polarity);
              donor_driver && receiver_driver->route.wirelength_um + donor_driver->route.wirelength_um <= wirelength(small) + wirelength(other)) {
            small = {std::move(receiver), std::move(receiver_driver)};
            other = {std::move(donor), std::move(donor_driver)};
            changed = true;
            break;
          }
        }
      }
      if ((all_terminal || small.driver) && active > options.minimum_clusters && !small.members.empty() && small.members.size() <= merge_threshold
          && distribute(loads, clusters, index, nearby, placement, routing, options, sizing, all_terminal, arrival)) {
        --active;
        changed = true;
      }
    }
    std::erase_if(clusters, [](const auto& cluster) -> bool { return cluster.members.empty(); });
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
                  const LoadGroup& remaining, const DriverChoice& donor, LoadGroup members, DriverChoice receiver, bool all_terminal) -> void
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
    best = ClusterPairTrial{peer, {remaining, donor}, {std::move(members), std::move(receiver)}, change};
  }
}

auto rebalance(std::span<const TimedClockLoad> loads, std::vector<PlacedCluster>& clusters, const DriverCandidatePlacement& placement,
               const ClusterRouting& routing, const ClusterLevelOptions& options, const LeafSizing& sizing, bool all_terminal) -> void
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

  // Certify at most one edit per donor. Joint cuts can move multiple boundary
  // loads or exchange loads between full neighbors in a single feasible edit.
  for (std::size_t index = 0U; index < clusters.size(); ++index) {
    auto& source = clusters[index];
    if (source.members.size() < 2U || !source.driver || (!all_terminal && !sizing.upsized(*source.driver))) {
      continue;
    }
    std::optional<ClusterPairTrial> best;
    for (const auto member : source.members) {
      LoadGroup receivers;
      const auto point = points[member];
      const auto distance = routing.distance(point, source.driver->output);
      for (const auto peer : neighbors[member]) {
        const auto& destination = clusters[peer];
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
      const auto donor = select(loads, remaining, placement, options.upstream_polarity);
      if (!donor) {
        continue;
      }
      for (const auto peer : receivers) {
        const auto& destination = clusters[peer];
        const double old_area = source.driver->master->driver.liberty.area_um2 + destination.driver->master->driver.liberty.area_um2;
        const double min_area = donor->master->driver.liberty.area_um2 + sizing.minimum_area;
        if (all_terminal ? min_area > old_area : min_area >= old_area) {
          continue;
        }
        auto members = destination.members;
        members.push_back(member);
        if (all_terminal && min_area == old_area
            && donor->route.wirelength_um + groupHpwl(loads, members) / routing.rc().dbu_per_um >= wirelength(source) + wirelength(destination)) {
          continue;
        }
        if (auto receiver = select(loads, members, placement, options.upstream_polarity)) {
          considerPair(best, peer, source, destination, remaining, *donor, std::move(members), std::move(*receiver), all_terminal);
        }
      }
    }
    for (const auto peer : nearby_groups[index]) {
      const auto& destination = clusters[peer];
      if (!destination.driver) {
        continue;
      }
      auto members = source.members;
      members.insert(members.end(), destination.members.begin(), destination.members.end());
      const bool at_minimum_area = all_terminal && !sizing.upsized(*source.driver) && !sizing.upsized(*destination.driver);
      visitCuts(loads, members, [&](auto left, auto right) -> void {
        if (left.size() > options.max_fanout || right.size() > options.max_fanout) {
          return;
        }
        if (at_minimum_area
            && ((groupHpwl(loads, left) + groupHpwl(loads, right)) / routing.rc().dbu_per_um >= wirelength(source) + wirelength(destination)
                || std::ranges::is_permutation(left, source.members) || std::ranges::is_permutation(right, source.members))) {
          return;
        }
        const LoadGroup lhs(left.begin(), left.end());
        const auto donor = select(loads, lhs, placement, options.upstream_polarity);
        if (!donor) {
          return;
        }
        LoadGroup rhs(right.begin(), right.end());
        if (auto receiver = select(loads, rhs, placement, options.upstream_polarity)) {
          considerPair(best, peer, source, destination, lhs, *donor, std::move(rhs), std::move(*receiver), all_terminal);
        }
      });
    }
    if (best) {
      source = std::move(best->donor);
      clusters[best->receiver] = std::move(best->destination);
    }
  }
}

auto splitStretchedLeaves(std::span<const TimedClockLoad> loads, std::vector<PlacedCluster>& clusters, const DriverCandidatePlacement& placement,
                          const ClusterRouting& routing, Polarity polarity, double minimum_input_cap) -> void
{
  const auto& rc = routing.rc();
  const double cap_per_um = rc.capacitance_per_um_pf > 0.0 ? rc.capacitance_per_um_pf : rc.timing_capacitance_per_um_pf;
  if (clusters.size() < 2U || cap_per_um <= 0.0) {
    return;
  }
  const auto initial_size = clusters.size();
  for (std::size_t index = 0U; index < initial_size; ++index) {
    const auto& cluster = clusters[index];
    if (!cluster.driver || cluster.members.size() < 2U * kMinBranchFanout || wirelength(cluster) <= 0.0) {
      continue;
    }
    const auto& original = cluster.driver->load;
    const double pin_cap_floor = 2.0 * minimum_input_cap - original.pin_cap_pf;
    std::optional<std::array<PlacedCluster, 2U>> best;
    double best_saving = 0.0;
    visitCuts(loads, cluster.members, [&](auto left, auto right) -> void {
      if (left.size() < kMinBranchFanout || right.size() < kMinBranchFanout) {
        return;
      }
      const double wire_floor = (groupHpwl(loads, left) + groupHpwl(loads, right)) / rc.dbu_per_um;
      const double optimistic_saving = wirelength(cluster) - wire_floor;
      if (optimistic_saving <= 0.0 || optimistic_saving * cap_per_um - pin_cap_floor <= best_saving) {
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
      if (saved_um <= 0.0 || saved_um * cap_per_um - pin_cap <= best_saving) {
        return;
      }
      const auto& a = first->load.access_geom.point;
      const auto& b = second->load.access_geom.point;
      const auto& origin = original.access_geom.point;
      const auto& added = ManhattanDbu(a, origin) <= ManhattanDbu(b, origin) ? b : a;
      double extra_dbu = ManhattanDbu(a, b);
      for (std::size_t peer = 0U; peer < clusters.size() && extra_dbu > 0.0; ++peer) {
        if (peer != index) {
          extra_dbu = std::min(extra_dbu, ManhattanDbu(added, clusterInput(loads, clusters[peer]).access_geom.point));
        }
      }
      const double net_saving_um = saved_um - extra_dbu / rc.dbu_per_um;
      const double saving_pf = net_saving_um * cap_per_um - pin_cap;
      if (net_saving_um > 0.0 && saving_pf > best_saving) {
        best_saving = saving_pf;
        best = std::array{PlacedCluster{std::move(lhs), std::move(first)}, PlacedCluster{std::move(rhs), std::move(second)}};
      }
    });
    if (best) {
      clusters[index] = std::move(best->front());
      clusters.push_back(std::move(best->back()));
    }
  }
}

}  // namespace

auto BuildClusterLevel(std::span<const TimedClockLoad> loads, const TierTimingModel& timing, const ClusterRouting& routing,
                       const DriverCandidatePlacement& placement, const ClusterLevelOptions& options, AssignmentWork& work)
    -> std::optional<std::vector<PlacedCluster>>
{
  if (loads.empty()) {
    return std::vector<PlacedCluster>{};
  }
  const bool invert = loads.front().polarity != options.upstream_polarity;
  const auto capacity = std::find_if(timing.masters().rbegin(), timing.masters().rend(),
                                     [&](const auto& master) -> bool { return master.driver.liberty.timing_arc.negative_unate == invert; });
  if (capacity == timing.masters().rend()) {
    return std::nullopt;
  }
  const bool all_terminal = std::ranges::all_of(loads, terminal);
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
  const LeafSizing sizing{minimum_area};
  auto pending = AssignClockLoads(loads, routing, *capacity, options.max_fanout, options.minimum_clusters, work);
  std::vector<PlacedCluster> result;
  while (!pending.empty()) {
    auto members = std::move(pending.back());
    pending.pop_back();
    if (members.size() == 1U && !invert && !terminal(loads[members.front()])) {
      result.push_back({std::move(members), std::nullopt});
      continue;
    }
    if (auto driver = select(loads, members, placement, options.upstream_polarity)) {
      if (members.size() >= 2U && sizing.upsized(*driver)
          && (all_terminal || std::ranges::all_of(members, [&](auto id) -> bool { return terminal(loads[id]); }))) {
        if (auto leaves = splitLeaf(loads, members, *driver, placement, options.upstream_polarity)) {
          pending.push_back(std::move(leaves->back()));
          pending.push_back(std::move(leaves->front()));
          continue;
        }
      }
      result.push_back({std::move(members), std::move(driver)});
      continue;
    }
    if (members.size() <= 1U) {
      return std::nullopt;
    }
    auto halves = split(loads, members, routing);
    pending.push_back(std::move(halves.back()));
    pending.push_back(std::move(halves.front()));
  }
  repair(loads, result, placement, routing, options, all_terminal, sizing, timing.stageDelay());
  rebalance(loads, result, placement, routing, options, sizing, all_terminal);
  if (all_terminal) {
    splitStretchedLeaves(loads, result, placement, routing, options.upstream_polarity, minimum_input_cap);
  }
  return result;
}

}  // namespace icts::unified_cluster

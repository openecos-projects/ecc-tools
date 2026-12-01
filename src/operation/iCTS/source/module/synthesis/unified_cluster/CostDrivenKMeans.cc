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
 * @file CostDrivenKMeans.cc
 * @brief Dispersed seeding and bounded-neighborhood K-means assignment.
 */

#include "CostDrivenKMeans.hh"

#include <algorithm>
#include <array>
#include <boost/geometry.hpp>
#include <boost/geometry/index/rtree.hpp>
#include <cmath>
#include <iterator>
#include <limits>
#include <numeric>
#include <tuple>
#include <utility>

namespace icts::unified_cluster {
namespace {
namespace bg = boost::geometry;
namespace bgi = boost::geometry::index;
using IndexPoint = bg::model::point<double, 2U, bg::cs::cartesian>;
using Center = std::pair<IndexPoint, std::size_t>;
using CenterTree = bgi::rtree<Center, bgi::quadratic<16U>>;
constexpr unsigned kNearestCenters = 12U;
constexpr unsigned kAssignmentRounds = 5U;

auto pointForIndex(const Point<int>& point) -> IndexPoint
{
  return {static_cast<double>(point.get_x()), static_cast<double>(point.get_y())};
}

auto makeIndex(std::span<const Point<int>> centers) -> CenterTree
{
  std::vector<Center> entries;
  entries.reserve(centers.size());
  for (std::size_t index = 0U; index < centers.size(); ++index) {
    entries.emplace_back(pointForIndex(centers[index]), index);
  }
  return {entries.begin(), entries.end()};
}

struct GroupStats
{
  Rect<int> bounds;
  double cap_pf = 0.0;
  double min_arrival = std::numeric_limits<double>::infinity();
  double max_arrival = -std::numeric_limits<double>::infinity();
  std::size_t count = 0U;
  double detour_dbu = 0.0;

  [[nodiscard]] auto hpwl() const -> double { return ManhattanDbu(bounds.get_lower_left(), bounds.get_upper_right()); }

  [[nodiscard]] auto spread() const -> double { return count == 0U ? 0.0 : max_arrival - min_arrival; }

  auto priceDetour(const ClusterRouting& routing) -> void
  {
    detour_dbu = count > 1U ? routing.detourLowerBound(bounds.get_lower_left(), bounds.get_upper_right()) : 0.0;
  }

  auto add(const TimedClockLoad& load) -> void
  {
    const auto point = load.access_geom.point;
    bounds = count == 0U ? Rect<int>(point, point)
                         : Rect<int>(std::min(bounds.get_min_x(), point.get_x()), std::min(bounds.get_min_y(), point.get_y()),
                                     std::max(bounds.get_max_x(), point.get_x()), std::max(bounds.get_max_y(), point.get_y()));
    cap_pf += load.pin_cap_pf;
    min_arrival = std::min(min_arrival, load.arrival_min_ns);
    max_arrival = std::max(max_arrival, load.arrival_max_ns);
    ++count;
  }
};

struct Cluster
{
  LoadGroup members;
  GroupStats stats;
  Point<int> center;
};

struct AssignmentCost
{
  const ClusterRouting* routing;
  double cap_per_dbu;
  double delay_per_dbu;
  double safe_cap_pf;
  unsigned max_fanout;

  [[nodiscard]] auto feasible(const GroupStats& group) const -> bool
  {
    return group.count <= max_fanout && group.cap_pf + group.hpwl() * cap_per_dbu <= safe_cap_pf;
  }

  [[nodiscard]] auto distance(const Point<int>& center, const TimedClockLoad& load) const -> double
  {
    return routing->distance(center, load.access_geom.point);
  }
};

auto summarize(std::span<const TimedClockLoad> loads, std::span<const std::size_t> members, std::size_t omitted) -> GroupStats
{
  GroupStats stats;
  for (const auto member : members) {
    if (member != omitted) {
      stats.add(loads[member]);
    }
  }
  return stats;
}

auto mean(std::span<const TimedClockLoad> loads, const LoadGroup& members) -> Point<int>
{
  double x = 0.0;
  double y = 0.0;
  for (const auto member : members) {
    x += loads[member].access_geom.point.get_x();
    y += loads[member].access_geom.point.get_y();
  }
  const auto count = static_cast<double>(members.size());
  return {static_cast<int>(std::round(x / count)), static_cast<int>(std::round(y / count))};
}

// Start with disjoint, balanced spatial regions. Split a seed further only if
// even its bounding-box cap estimate cannot fit.
auto seed(std::span<const TimedClockLoad> loads, std::span<std::size_t> members, std::size_t count, const AssignmentCost& cost, bool all_terminal)
    -> std::vector<Cluster>
{
  std::vector<Cluster> clusters;
  clusters.reserve(count);
  std::vector<std::pair<std::span<std::size_t>, std::size_t>> pending{{members, count}};
  while (!pending.empty()) {
    auto [region, groups] = pending.back();
    pending.pop_back();
    auto stats = summarize(loads, region, loads.size());
    if (groups == 1U && (region.size() == 1U || cost.feasible(stats))) {
      stats.priceDetour(*cost.routing);
      LoadGroup members_to_assign(region.begin(), region.end());
      const auto center = mean(loads, members_to_assign);
      clusters.push_back({std::move(members_to_assign), stats, center});
      continue;
    }

    groups = std::max(groups, std::size_t{2U});
    const auto left = groups / 2U;
    // Share the rounding slack across the two sides instead of leaving a
    // single group with the entire remainder.
    const auto balanced = (region.size() * left + groups / 2U) / groups;
    const bool along_x
        = static_cast<double>(stats.bounds.get_max_x()) - stats.bounds.get_min_x() >= static_cast<double>(stats.bounds.get_max_y()) - stats.bounds.get_min_y();
    const bool obstructed = all_terminal && cost.routing->intersectsObstructions(stats.bounds);
    const auto price = [&](std::span<const std::size_t> indices, std::size_t cut) -> std::tuple<double, double, double, double> {
      auto first = summarize(loads, indices.first(cut), loads.size());
      auto second = summarize(loads, indices.subspan(cut), loads.size());
      if (obstructed) {
        first.priceDetour(*cost.routing);
        second.priceDetour(*cost.routing);
      }
      return std::tuple{std::max(first.detour_dbu, second.detour_dbu), first.detour_dbu + second.detour_dbu, first.hpwl() + second.hpwl(),
                        std::max(first.hpwl(), second.hpwl())};
    };
    const auto partition = [&](std::span<std::size_t> indices, bool x_axis) -> std::size_t {
      const auto key = [&](std::size_t member) -> std::tuple<int, int, std::size_t> {
        const auto point = loads[member].access_geom.point;
        return x_axis ? std::tuple{point.get_x(), point.get_y(), member} : std::tuple{point.get_y(), point.get_x(), member};
      };
      const auto fanout = static_cast<std::size_t>(cost.max_fanout);
      if (!all_terminal || groups != 2U || indices.size() >= 2U * fanout) {
        std::nth_element(indices.begin(), indices.begin() + static_cast<std::ptrdiff_t>(balanced), indices.end(),
                         [&](auto lhs, auto rhs) -> bool { return key(lhs) < key(rhs); });
        return balanced;
      }
      std::ranges::sort(indices, {}, key);
      const auto last = std::min(indices.size() - 1U, fanout);
      const auto first = indices.size() > fanout ? indices.size() - fanout : 1U;
      auto gap_cut = balanced;
      auto largest_gap = int64_t{0};
      for (auto cut = first; cut <= last; ++cut) {
        const auto gap = static_cast<int64_t>(std::get<0>(key(indices[cut]))) - std::get<0>(key(indices[cut - 1U]));
        if (gap > largest_gap) {
          largest_gap = gap;
          gap_cut = cut;
        }
      }
      if (gap_cut != balanced) {
        const auto gap_cost = price(indices, gap_cut);
        const auto balanced_cost = price(indices, balanced);
        if (std::get<2>(gap_cost) < std::get<2>(balanced_cost) && gap_cost < balanced_cost) {
          return gap_cut;
        }
      }
      return balanced;
    };
    auto cut = partition(region, along_x);
    if (all_terminal) {
      LoadGroup alternate(region.begin(), region.end());
      const auto alternate_cut = partition(alternate, !along_x);
      if (price(alternate, alternate_cut) < price(region, cut)) {
        std::ranges::copy(alternate, region.begin());
        cut = alternate_cut;
      }
    } else if (cost.routing->intersectsObstructions(stats.bounds)) {
      LoadGroup alternate(region.begin(), region.end());
      partition(alternate, !along_x);
      const auto detours = [&](std::span<const std::size_t> indices) -> std::pair<double, double> {
        auto first = summarize(loads, indices.first(balanced), loads.size());
        auto second = summarize(loads, indices.subspan(balanced), loads.size());
        first.priceDetour(*cost.routing);
        second.priceDetour(*cost.routing);
        return {std::max(first.detour_dbu, second.detour_dbu), first.detour_dbu + second.detour_dbu};
      };
      if (detours(alternate) < detours(region)) {
        std::ranges::copy(alternate, region.begin());
      }
    }
    pending.emplace_back(region.subspan(cut), groups - left);
    pending.emplace_back(region.first(cut), left);
  }
  return clusters;
}

struct NearbyCenters
{
  std::array<std::size_t, kNearestCenters> ids{};
  std::size_t count = 0U;
  double regret = 0.0;
};

auto findNearbyCenters(std::span<const TimedClockLoad> loads, std::span<const Point<int>> centers, std::span<const std::size_t> owners,
                       const AssignmentCost& cost, AssignmentWork& work) -> std::vector<NearbyCenters>
{
  const auto tree = makeIndex(centers);
  std::vector<NearbyCenters> nearby(loads.size());
  std::vector<Center> nearest;
  nearest.reserve(kNearestCenters);
  for (std::size_t member = 0U; member < loads.size(); ++member) {
    const auto point = loads[member].access_geom.point;
    nearest.clear();
    tree.query(bgi::nearest(pointForIndex(point), kNearestCenters), std::back_inserter(nearest));
    ++work.nearest_queries;
    work.candidates_scored += nearest.size();
    auto& candidates = nearby[member];
    double closest = std::numeric_limits<double>::infinity();
    for (const auto& candidate : nearest) {
      const auto peer = candidate.second;
      if (peer != owners[member]) {
        candidates.ids[candidates.count++] = peer;
        closest = std::min(closest, cost.distance(centers[peer], loads[member]));
      }
    }
    candidates.regret = cost.distance(centers[owners[member]], loads[member]) - closest;
  }
  return nearby;
}

struct Reassignment
{
  std::size_t peer = 0U;
  std::size_t exchanged = 0U;
  double gain = 0.0;
  GroupStats sender;
  GroupStats receiver;

  auto consider(std::size_t peer_index, std::size_t peer_member, GroupStats from, GroupStats to, const Cluster& old_sender, const Cluster& old_receiver,
                double distance_delta, double raw_distance_delta, const AssignmentCost& cost) -> void
  {
    if (!cost.feasible(from) || !cost.feasible(to)) {
      return;
    }
    from.priceDetour(*cost.routing);
    to.priceDetour(*cost.routing);
    const double hpwl_delta = from.hpwl() + to.hpwl() - old_sender.stats.hpwl() - old_receiver.stats.hpwl();
    const double detour_delta = from.detour_dbu + to.detour_dbu - old_sender.stats.detour_dbu - old_receiver.stats.detour_dbu;
    const double wire_delta = hpwl_delta + detour_delta;
    const bool saves_detour = detour_delta < 0.0 || distance_delta < raw_distance_delta;
    if (hpwl_delta >= 0.0 && (!saves_detour || distance_delta + wire_delta >= 0.0)) {
      return;
    }
    const double spread_delta = from.spread() + to.spread() - old_sender.stats.spread() - old_receiver.stats.spread();
    const double improvement = -(cost.delay_per_dbu * (distance_delta + wire_delta) + spread_delta);
    if (improvement > gain || (improvement == gain && gain > 0.0 && std::pair{peer_index, peer_member} < std::pair{peer, exchanged})) {
      *this = {peer_index, peer_member, improvement, from, to};
    }
  }
};

auto refine(std::span<const TimedClockLoad> loads, const AssignmentCost& cost, std::vector<Cluster>& clusters, LoadGroup& order,
            std::vector<std::size_t>& owners, AssignmentWork& work) -> bool
{
  std::vector<Point<int>> centers;
  centers.reserve(clusters.size());
  for (auto& cluster : clusters) {
    const auto proposed = mean(loads, cluster.members);
    if (proposed != cluster.center) {
      // Center updates must preserve the same potential as membership updates.
      const double delta = std::accumulate(cluster.members.begin(), cluster.members.end(), 0.0, [&](double sum, auto member) -> double {
        return sum + cost.distance(proposed, loads[member]) - cost.distance(cluster.center, loads[member]);
      });
      if (delta < 0.0) {
        cluster.center = proposed;
      }
    }
    centers.push_back(cluster.center);
  }
  const auto nearby = findNearbyCenters(loads, centers, owners, cost, work);
  std::ranges::sort(order, [&](auto lhs, auto rhs) -> bool { return std::pair{-nearby[lhs].regret, lhs} < std::pair{-nearby[rhs].regret, rhs}; });
  bool changed = false;
  for (const auto member : order) {
    const auto owner = owners[member];
    auto& sender = clusters[owner];
    const auto& load = loads[member];
    const auto from = summarize(loads, sender.members, member);
    const double owner_distance = cost.distance(centers[owner], load);
    const double owner_manhattan = ManhattanDbu(centers[owner], load.access_geom.point);
    Reassignment best;
    for (const auto peer : std::span(nearby[member].ids).first(nearby[member].count)) {
      if (peer == owner) {
        continue;
      }
      const auto& receiver = clusters[peer];
      const double distance_delta = cost.distance(centers[peer], load) - owner_distance;
      const double raw_distance_delta = ManhattanDbu(centers[peer], load.access_geom.point) - owner_manhattan;
      auto to = receiver.stats;
      to.add(load);
      if (from.count > 1U) {
        best.consider(peer, loads.size(), from, to, sender, receiver, distance_delta, raw_distance_delta, cost);
      }

      // Try the boundary member that gains the most in center distance.
      auto other = receiver.members.front();
      double gain = -std::numeric_limits<double>::infinity();
      for (const auto candidate : receiver.members) {
        const double improvement = cost.distance(centers[peer], loads[candidate]) - cost.distance(centers[owner], loads[candidate]);
        if (improvement > gain) {
          other = candidate;
          gain = improvement;
        }
      }
      if (distance_delta >= gain) {
        continue;
      }
      auto swapped_from = from;
      swapped_from.add(loads[other]);
      auto swapped_to = summarize(loads, receiver.members, other);
      swapped_to.add(load);
      const auto& point = loads[other].access_geom.point;
      const double raw_delta = raw_distance_delta + ManhattanDbu(centers[owner], point) - ManhattanDbu(centers[peer], point);
      best.consider(peer, other, swapped_from, swapped_to, sender, receiver, distance_delta - gain, raw_delta, cost);
    }
    if (best.gain <= 0.0) {
      continue;
    }
    auto& receiver = clusters[best.peer];
    owners[member] = best.peer;
    const auto position = std::ranges::find(sender.members, member);
    if (best.exchanged == loads.size()) {
      sender.members.erase(position);
      receiver.members.push_back(member);
    } else {
      *position = best.exchanged;
      *std::ranges::find(receiver.members, best.exchanged) = member;
      owners[best.exchanged] = owner;
    }
    sender.stats = best.sender;
    receiver.stats = best.receiver;
    changed = true;
  }
  return changed;
}

auto terminal(const TimedClockLoad& load) -> bool
{
  return load.kind == LoadKind::kSinkFF || load.kind == LoadKind::kSinkMacro;
}

}  // namespace

auto AssignClockLoads(std::span<const TimedClockLoad> loads, const ClusterRouting& routing, const MasterTiming& capacity, unsigned max_fanout,
                      std::size_t minimum_clusters, AssignmentWork& work) -> std::vector<LoadGroup>
{
  if (loads.empty()) {
    return {};
  }
  const auto& rc = routing.rc();
  const double cap_per_um = std::max(rc.capacitance_per_um_pf, rc.timing_capacitance_per_um_pf);
  const double delay_per_um = cap_per_um * capacity.slope_ns_per_pf + capacity.intercept_ns / std::max(1.0, capacity.safe_wirelength_um);
  // When the RC model has no wire cap, use one DBU of physical improvement as
  // a tie-break for equal arrival windows.
  const AssignmentCost cost{&routing, cap_per_um / rc.dbu_per_um, std::max(delay_per_um / rc.dbu_per_um, std::numeric_limits<double>::epsilon()),
                            capacity.safe_cap_pf, max_fanout};
  LoadGroup order(loads.size());
  std::iota(order.begin(), order.end(), 0U);
  const auto count = std::clamp(std::max(minimum_clusters, (loads.size() + max_fanout - 1U) / max_fanout), std::size_t{1U}, loads.size());
  const bool all_terminal = std::ranges::all_of(loads, terminal);
  auto clusters = seed(loads, order, count, cost, all_terminal);
  std::vector<std::size_t> owners(loads.size());
  for (std::size_t index = 0U; index < clusters.size(); ++index) {
    for (const auto member : clusters[index].members) {
      owners[member] = index;
    }
  }
  for (unsigned round = 0U; round < kAssignmentRounds && clusters.size() > 1U; ++round) {
    if (!refine(loads, cost, clusters, order, owners, work)) {
      break;
    }
  }
  std::vector<LoadGroup> groups;
  groups.reserve(clusters.size());
  for (auto& cluster : clusters) {
    groups.push_back(std::move(cluster.members));
  }
  return groups;
}

auto NearestGroups(std::span<const Point<int>> centers) -> std::vector<LoadGroup>
{
  auto neighbors = NearestGroups(centers, centers);
  for (std::size_t index = 0U; index < centers.size(); ++index) {
    std::erase(neighbors[index], index);
  }
  return neighbors;
}

auto NearestGroups(std::span<const Point<int>> centers, std::span<const Point<int>> query_points) -> std::vector<LoadGroup>
{
  const auto tree = makeIndex(centers);
  std::vector<LoadGroup> neighbors(query_points.size());
  for (std::size_t index = 0U; index < query_points.size(); ++index) {
    for (auto candidate = tree.qbegin(bgi::nearest(pointForIndex(query_points[index]), kNearestCenters)); candidate != tree.qend(); ++candidate) {
      neighbors[index].push_back(candidate->second);
    }
  }
  return neighbors;
}

}  // namespace icts::unified_cluster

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

#include <omp.h>

#include <algorithm>
#include <array>
#include <boost/geometry.hpp>
#include <boost/geometry/index/rtree.hpp>
#include <cmath>
#include <exception>
#include <iterator>
#include <limits>
#include <numeric>
#include <tuple>
#include <utility>

#include "io/Wrapper.hh"

namespace icts::clustering {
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
  bool has_built = false;
  double detour_dbu = 0.0;

  [[nodiscard]] auto hpwl() const -> double { return ManhattanDbu(bounds.get_lower_left(), bounds.get_upper_right()); }

  [[nodiscard]] auto spread() const -> double { return count == 0U ? 0.0 : max_arrival - min_arrival; }

  auto priceDetour(const RouteEstimator& routing, bool local_access) -> void
  {
    if (count <= 1U) {
      detour_dbu = 0.0;
      return;
    }
    const auto low = bounds.get_lower_left();
    const auto high = bounds.get_upper_right();
    detour_dbu = routing.detourLowerBound(low, high);
    if (local_access) {
      detour_dbu = std::max(detour_dbu, routing.pinAccessDetourLowerBound(low, high));
    }
  }

  auto add(const ClockLoad& load) -> void
  {
    const auto point = load.access_geom.point;
    bounds = count == 0U ? Rect<int>(point, point)
                         : Rect<int>(std::min(bounds.get_min_x(), point.get_x()), std::min(bounds.get_min_y(), point.get_y()),
                                     std::max(bounds.get_max_x(), point.get_x()), std::max(bounds.get_max_y(), point.get_y()));
    cap_pf += load.pin_cap_pf;
    min_arrival = std::min(min_arrival, load.arrival_min_ns);
    max_arrival = std::max(max_arrival, load.arrival_max_ns);
    has_built |= load.kind == LoadKind::kBuiltBuffer;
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
  const RouteEstimator* routing;
  double cap_per_dbu;
  double delay_per_dbu;
  double safe_cap_pf;
  double terminal_stack_pf;
  double full_track_cap_per_dbu;
  double hard_cap_pf;
  unsigned max_fanout;
  bool local_access;
  bool promoted_trunks;
  bool promoted_partitions;
  bool promoted_reach;

  [[nodiscard]] auto load(const GroupStats& group, double hpwl) const -> double
  {
    const auto extra = group.count > 0U ? group.count - 1U : 0U;
    return group.cap_pf + hpwl * cap_per_dbu + (hpwl > 0.0 ? terminal_stack_pf * extra : 0.0);
  }
  [[nodiscard]] auto feasible(const GroupStats& group, double hpwl) const -> bool
  {
    return group.count <= max_fanout && load(group, hpwl) <= safe_cap_pf && (!group.has_built || group.cap_pf + hpwl * full_track_cap_per_dbu <= hard_cap_pf);
  }

  [[nodiscard]] auto feasible(const GroupStats& group) const -> bool { return feasible(group, group.hpwl()); }

  [[nodiscard]] auto distance(const Point<int>& center, const ClockLoad& load) const -> double
  {
    const auto& point = load.access_geom.point;
    const auto distance = routing->distance(center, point);
    return local_access ? std::max(distance, ManhattanDbu(center, point) + routing->pinAccessDetourLowerBound(center, point)) : distance;
  }
};

auto summarize(std::span<const ClockLoad> loads, std::span<const std::size_t> members, std::size_t omitted) -> GroupStats
{
  GroupStats stats;
  for (const auto member : members) {
    if (member != omitted) {
      stats.add(loads[member]);
    }
  }
  return stats;
}

auto mean(std::span<const ClockLoad> loads, const LoadGroup& members) -> Point<int>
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

auto shrunkHpwl(std::span<const ClockLoad> loads, std::span<const std::size_t> region, const Rect<int>& bounds, std::span<const double> pull_budgets_dbu,
                const AssignmentCost& cost) -> double
{
  const Point<int> target{std::midpoint(bounds.get_min_x(), bounds.get_max_x()), std::midpoint(bounds.get_min_y(), bounds.get_max_y())};
  auto low = bounds.get_upper_right();
  auto high = bounds.get_lower_left();
  for (const auto id : region) {
    const auto& origin = loads[id].access_geom.point;
    const auto pulled = PullToward(origin, target, pull_budgets_dbu[id]);
    const auto point = cost.promoted_trunks                                                        ? cost.routing->trunkAccessTarget(origin, pulled)
                       : !cost.promoted_reach && cost.routing->blocksPinAccessMove(origin, pulled) ? origin
                                                                                                   : pulled;
    low = {std::min(low.get_x(), point.get_x()), std::min(low.get_y(), point.get_y())};
    high = {std::max(high.get_x(), point.get_x()), std::max(high.get_y(), point.get_y())};
  }
  return ManhattanDbu(low, high);
}

// Keep a single region when its children can physically shrink its bounding box.
auto seed(std::span<const ClockLoad> loads, std::span<std::size_t> members, std::size_t count, const AssignmentCost& cost, bool all_terminal,
          std::span<const double> pull_budgets_dbu, AssignmentSplits* splits) -> std::vector<Cluster>
{
  std::vector<Cluster> clusters;
  clusters.reserve(count);
  std::vector<std::pair<std::span<std::size_t>, std::size_t>> pending{{members, count}};
  while (!pending.empty()) {
    auto [region, groups] = pending.back();
    pending.pop_back();
    auto stats = summarize(loads, region, loads.size());
    if (groups == 1U
        && (region.size() == 1U || cost.feasible(stats)
            || (!pull_budgets_dbu.empty() && cost.feasible(stats, shrunkHpwl(loads, region, stats.bounds, pull_budgets_dbu, cost))))) {
      stats.priceDetour(*cost.routing, cost.local_access);
      LoadGroup members_to_assign(region.begin(), region.end());
      const auto center = mean(loads, members_to_assign);
      clusters.push_back({std::move(members_to_assign), stats, center});
      continue;
    }

    if (groups == 1U && splits != nullptr) {
      const auto hpwl = pull_budgets_dbu.empty() ? stats.hpwl() : shrunkHpwl(loads, region, stats.bounds, pull_budgets_dbu, cost);
      if (stats.count > cost.max_fanout) {
        ++splits->fanout;
      } else if (cost.load(stats, hpwl) > cost.safe_cap_pf) {
        ++splits->cap;
      } else {
        ++splits->full_track;
      }
    }
    groups = std::max(groups, std::size_t{2U});
    const auto left = groups / 2U;
    // Share the rounding slack across the two sides instead of leaving a
    // single group with the entire remainder.
    const auto balanced = (region.size() * left + groups / 2U) / groups;
    const bool along_x
        = static_cast<double>(stats.bounds.get_max_x()) - stats.bounds.get_min_x() >= static_cast<double>(stats.bounds.get_max_y()) - stats.bounds.get_min_y();
    const bool price_both_axes = all_terminal || cost.promoted_partitions;
    const bool obstructed = cost.local_access || (price_both_axes && cost.routing->intersectsObstructions(stats.bounds));
    const auto price = [&](std::span<const std::size_t> indices, std::size_t cut) -> std::tuple<double, double, double, double> {
      auto first = summarize(loads, indices.first(cut), loads.size());
      auto second = summarize(loads, indices.subspan(cut), loads.size());
      if (obstructed) {
        first.priceDetour(*cost.routing, cost.local_access);
        second.priceDetour(*cost.routing, cost.local_access);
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
      if (!price_both_axes || groups != 2U || indices.size() >= 2U * fanout) {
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
    if (price_both_axes) {
      LoadGroup alternate(region.begin(), region.end());
      const auto alternate_cut = partition(alternate, !along_x);
      if (price(alternate, alternate_cut) < price(region, cut)) {
        std::ranges::copy(alternate, region.begin());
        cut = alternate_cut;
      }
    } else if (cost.local_access || cost.routing->intersectsObstructions(stats.bounds)) {
      LoadGroup alternate(region.begin(), region.end());
      partition(alternate, !along_x);
      const auto detours = [&](std::span<const std::size_t> indices) -> std::pair<double, double> {
        auto first = summarize(loads, indices.first(balanced), loads.size());
        auto second = summarize(loads, indices.subspan(balanced), loads.size());
        first.priceDetour(*cost.routing, cost.local_access);
        second.priceDetour(*cost.routing, cost.local_access);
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
};

auto findNearbyCenters(std::span<const ClockLoad> loads, std::span<const Point<int>> centers, AssignmentWork& work, int workers) -> std::vector<NearbyCenters>
{
  const auto tree = makeIndex(centers);
  std::vector<NearbyCenters> nearby(loads.size());
  std::size_t scored = 0U;
  std::exception_ptr exception;
#pragma omp parallel num_threads(workers) if (!omp_in_parallel() && workers > 1 && loads.size() > static_cast<std::size_t>(workers)) reduction(+ : scored)
  {
    std::vector<Center> nearest;
#pragma omp for schedule(static)
    for (std::ptrdiff_t member = 0; member < std::ssize(loads); ++member) {
      try {
        const auto point = loads[member].access_geom.point;
        nearest.clear();
        tree.query(bgi::nearest(pointForIndex(point), kNearestCenters), std::back_inserter(nearest));
        scored += nearest.size();
        auto& candidates = nearby[member];
        for (const auto& candidate : nearest) {
          candidates.ids[candidates.count++] = candidate.second;
        }
      } catch (...) {
#pragma omp critical(icts_assignment_query_failure)
        if (!exception) {
          exception = std::current_exception();
        }
      }
    }
  }
  if (exception) {
    std::rethrow_exception(exception);
  }
  work.nearest_queries += loads.size();
  work.candidates_scored += scored;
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
    from.priceDetour(*cost.routing, cost.local_access);
    to.priceDetour(*cost.routing, cost.local_access);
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

struct AssignmentHistory
{
  std::vector<Point<int>> centers;
  std::vector<NearbyCenters> nearby;
  std::vector<std::size_t> versions;
  std::vector<std::size_t> failed_at;
  std::size_t revision = 0U;
};

auto refine(std::span<const ClockLoad> loads, const AssignmentCost& cost, std::vector<Cluster>& clusters, LoadGroup& order, std::vector<std::size_t>& owners,
            AssignmentWork& work, int workers, AssignmentHistory& history) -> bool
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
  if (centers != history.centers) {
    history.nearby = findNearbyCenters(loads, centers, work, workers);
    history.centers = centers;
    std::ranges::fill(history.failed_at, 0U);
  }
  const auto& nearby = history.nearby;
  auto& versions = history.versions;
  const auto peers = [&](std::size_t member) { return std::span(nearby[member].ids).first(nearby[member].count); };
  // The original candidate roster excludes the owner at the start of the round,
  // even if an earlier swap changes the owner before this load is visited.
  const auto round_owners = owners;
  std::vector<double> regret(loads.size());
#pragma omp parallel for schedule(static) num_threads(workers) if (!omp_in_parallel() && workers > 1 && loads.size() > static_cast<std::size_t>(workers))
  for (std::ptrdiff_t member = 0; member < std::ssize(loads); ++member) {
    auto closest = std::numeric_limits<double>::infinity();
    for (const auto peer : peers(member)) {
      if (peer != owners[member]) {
        closest = std::min(closest, cost.distance(centers[peer], loads[member]));
      }
    }
    regret[member] = cost.distance(centers[owners[member]], loads[member]) - closest;
  }
  std::ranges::sort(order, [&](auto lhs, auto rhs) -> bool { return std::pair{-regret[lhs], lhs} < std::pair{-regret[rhs], rhs}; });
  const auto choose = [&](std::size_t member, std::size_t owner) -> Reassignment {
    auto last_change = versions[owner];
    for (const auto peer : peers(member)) {
      last_change = std::max(last_change, versions[peer]);
    }
    // Versions use one monotonically increasing clock. Any subsequent edit
    // to the owner or a candidate invalidates this exact negative result.
    if (owner == round_owners[member] && history.failed_at[member] > last_change) {
      return {};
    }
    const auto& sender = clusters[owner];
    const auto& load = loads[member];
    const auto from = summarize(loads, sender.members, member);
    const double owner_distance = cost.distance(centers[owner], load);
    const double owner_manhattan = ManhattanDbu(centers[owner], load.access_geom.point);
    Reassignment best;
    for (const auto peer : peers(member)) {
      if (peer == owner || peer == round_owners[member]) {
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
    return best;
  };

  bool changed = false;
  const auto commit = [&](std::size_t member, const Reassignment& best) {
    const auto owner = owners[member];
    auto& sender = clusters[owner];
    if (best.gain <= 0.0) {
      history.failed_at[member] = owner == round_owners[member] ? history.revision + 1U : 0U;
      return;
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
    versions[owner] = versions[best.peer] = ++history.revision;
    changed = true;
  };

  if (omp_in_parallel() || workers == 1 || order.size() < 1024U) {
    for (const auto member : order) {
      commit(member, choose(member, owners[member]));
    }
    return changed;
  }

  struct Candidate
  {
    Reassignment edit;
    std::size_t owner;
    std::size_t owner_version;
    std::array<std::size_t, kNearestCenters> peer_versions{};
    std::exception_ptr error;
  };
  // The regret order is the authority for greedy edits. Read the same
  // cluster snapshot in parallel and reprice only conflicting reads.
  constexpr std::size_t batch_size = 512U;
  std::vector<Candidate> candidates(std::min(batch_size, order.size()));
  for (std::size_t first = 0U; first < order.size(); first += batch_size) {
    const auto count = static_cast<std::ptrdiff_t>(std::min(batch_size, order.size() - first));
#pragma omp parallel for schedule(static) num_threads(workers) if (!omp_in_parallel())
    for (std::ptrdiff_t offset = 0; offset < count; ++offset) {
      const auto member = order[first + offset];
      auto& candidate = candidates[offset];
      const auto owner = owners[member];
      candidate.owner = owner;
      candidate.owner_version = versions[owner];
      for (std::size_t peer = 0U; peer < nearby[member].count; ++peer) {
        candidate.peer_versions[peer] = versions[nearby[member].ids[peer]];
      }
      try {
        candidate.edit = choose(member, owner);
      } catch (...) {
        candidate.error = std::current_exception();
      }
    }
    for (std::ptrdiff_t offset = 0; offset < count; ++offset) {
      const auto member = order[first + offset];
      const auto& candidate = candidates[offset];
      bool stale = candidate.owner != owners[member] || candidate.owner_version != versions[candidate.owner];
      for (std::size_t peer = 0U; !stale && peer < nearby[member].count; ++peer) {
        stale = candidate.peer_versions[peer] != versions[nearby[member].ids[peer]];
      }
      if (stale) {
        commit(member, choose(member, owners[member]));
      } else if (candidate.error) {
        std::rethrow_exception(candidate.error);
      } else {
        commit(member, candidate.edit);
      }
      candidates[offset].error = {};
    }
  }
  return changed;
}

auto terminal(const ClockLoad& load) -> bool
{
  return load.kind == LoadKind::kSinkFF || load.kind == LoadKind::kSinkMacro;
}

}  // namespace

auto PullToward(const Point<int>& origin, const Point<int>& target, double budget_dbu) -> Point<int>
{
  const auto distance = ManhattanDbu(origin, target);
  if (budget_dbu >= distance) {
    return target;
  }
  const auto dx = static_cast<double>(target.get_x()) - origin.get_x();
  const auto dy = static_cast<double>(target.get_y()) - origin.get_y();
  const auto step = std::floor(budget_dbu);
  const auto x_step = std::round(step * std::abs(dx) / distance);
  return {static_cast<int>(origin.get_x() + std::copysign(x_step, dx)), static_cast<int>(origin.get_y() + std::copysign(step - x_step, dy))};
}

auto AssignClockLoads(std::span<const ClockLoad> loads, const RouteEstimator& routing, const MasterTiming& capacity, unsigned max_fanout,
                      std::size_t minimum_clusters, AssignmentWork& work, std::span<const double> pull_budgets_dbu, AssignmentSplits* splits,
                      bool leaf_adjacent, bool promoted_trunks, bool promoted_partitions, bool promoted_reach) -> std::vector<LoadGroup>
{
  const auto workers = static_cast<int>(Wrapper::queryParallelWorkerCount());
  if (loads.empty()) {
    return {};
  }
  const auto& rc = routing.rc();
  const double cap_per_um = std::max(rc.capacitance_per_um_pf, rc.timing_capacitance_per_um_pf);
  const double delay_per_um = cap_per_um * capacity.slope_ns_per_pf + capacity.intercept_ns / std::max(1.0, capacity.safe_wirelength_um);
  // When the RC model has no wire cap, use one DBU of physical improvement as
  // a tie-break for equal arrival windows.
  const bool all_terminal = std::ranges::all_of(loads, terminal);
  const AssignmentCost cost{
      &routing,
      cap_per_um / rc.dbu_per_um,
      std::max(delay_per_um / rc.dbu_per_um, std::numeric_limits<double>::epsilon()),
      capacity.loadLimitPf(all_terminal) - (all_terminal ? capacity.accessReservePf(1U) : 0.0),
      all_terminal ? capacity.terminal_stack_pf : 0.0,
      routing.minFullTrackCapPerUm() / rc.dbu_per_um,
      capacity.hard_cap_pf,
      max_fanout,
      !promoted_reach && (all_terminal || (leaf_adjacent && !promoted_trunks && !promoted_partitions)) && routing.hasPinAccessObstructions(),
      !all_terminal && promoted_trunks,
      !all_terminal && promoted_partitions,
      promoted_reach};
  LoadGroup order(loads.size());
  std::iota(order.begin(), order.end(), 0U);
  const auto count = std::clamp(std::max(minimum_clusters, (loads.size() + max_fanout - 1U) / max_fanout), std::size_t{1U}, loads.size());
  auto clusters = seed(loads, order, count, cost, all_terminal, pull_budgets_dbu, splits);
  std::vector<std::size_t> owners(loads.size());
  for (std::size_t index = 0U; index < clusters.size(); ++index) {
    for (const auto member : clusters[index].members) {
      owners[member] = index;
    }
  }
  AssignmentHistory history{.versions = std::vector<std::size_t>(clusters.size()), .failed_at = std::vector<std::size_t>(loads.size())};
  for (unsigned round = 0U; round < kAssignmentRounds && clusters.size() > 1U; ++round) {
    if (!refine(loads, cost, clusters, order, owners, work, workers, history)) {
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
  const auto workers = static_cast<int>(Wrapper::queryParallelWorkerCount());
  std::exception_ptr error;
#pragma omp parallel for schedule(static) num_threads(workers) if (!omp_in_parallel() && workers > 1 && query_points.size() >= 1024U)
  for (std::ptrdiff_t index = 0; index < std::ssize(query_points); ++index) {
    try {
      auto& group = neighbors[index];
      group.reserve(std::min(centers.size(), static_cast<std::size_t>(kNearestCenters)));
      for (auto candidate = tree.qbegin(bgi::nearest(pointForIndex(query_points[index]), kNearestCenters)); candidate != tree.qend(); ++candidate) {
        group.push_back(candidate->second);
      }
    } catch (...) {
#pragma omp critical(icts_cluster_nearest_failure)
      if (!error) {
        error = std::current_exception();
      }
    }
  }
  if (error) {
    std::rethrow_exception(error);
  }
  return neighbors;
}

}  // namespace icts::clustering

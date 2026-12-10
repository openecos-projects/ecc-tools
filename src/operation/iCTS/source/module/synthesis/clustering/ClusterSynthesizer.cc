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
 * @file ClusterSynthesizer.cc
 * @brief Build synchronous clock trunk levels and close the tree at its source.
 */

#include "ClusterSynthesizer.hh"

#include <omp.h>

#include <algorithm>
#include <array>
#include <boost/geometry.hpp>
#include <boost/geometry/geometries/box.hpp>
#include <boost/geometry/geometries/point.hpp>
#include <boost/geometry/index/rtree.hpp>
#include <boost/graph/adjacency_list.hpp>
#include <boost/graph/max_cardinality_matching.hpp>
#include <chrono>
#include <cmath>
#include <exception>
#include <iterator>
#include <limits>
#include <numeric>
#include <optional>
#include <ranges>
#include <set>
#include <string>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#include "ClusterTree.hh"
#include "Logger.hh"
#include "config/Config.hh"
#include "io/Wrapper.hh"

namespace icts::clustering {
namespace {

auto positive(double value) -> bool
{
  return std::isfinite(value) && value > 0.0;
}

auto nonnegative(double value) -> bool
{
  return std::isfinite(value) && value >= 0.0;
}

auto validPoint(const Point<int>& point) -> bool
{
  return point.get_x() >= 0 && point.get_y() >= 0;
}

auto validInput(const ClusterSynthInput& input) -> bool
{
  if (input.root_net == nullptr || input.root_net->get_driver() == nullptr || input.loads.empty() || (!input.timing && input.masters.empty())
      || input.max_fanout < Config::kMinFanout || input.max_fanout > Config::kMaxFanout || !validPoint(input.source.point)
      || input.source.point != input.root_net->get_driver()->get_location() || !positive(input.source.cap_limit_pf) || !positive(input.max_cap_pf)
      || !positive(input.max_slew_ns) || !nonnegative(input.target_skew_ns) || !std::ranges::all_of(input.source.slew_ns, nonnegative)
      || (input.source.early_slew_ns && !std::ranges::all_of(*input.source.early_slew_ns, nonnegative)) || input.route_rc.dbu_per_um <= 0
      || input.minimum_route_pitch_dbu <= 0.0 || !std::isfinite(input.minimum_route_pitch_dbu)) {
    return false;
  }
  const auto& rc = input.route_rc;
  const std::array coefficients{rc.resistance_per_um_ohm, rc.capacitance_per_um_pf, rc.timing_capacitance_per_um_pf, rc.capacitance_end_pf,
                                rc.timing_capacitance_end_pf};
  if (!std::ranges::all_of(coefficients, nonnegative)) {
    return false;
  }
  const auto valid_obstruction = [](const ClockWireRect& box) -> bool {
    constexpr int lower = std::numeric_limits<int>::min();
    constexpr int upper = std::numeric_limits<int>::max();
    return box.xmin >= lower && box.ymin >= lower && box.xmax <= upper && box.ymax <= upper && box.xmin < box.xmax && box.ymin < box.ymax;
  };
  if (!std::ranges::all_of(input.routeObstructions().horizontal_blocked, valid_obstruction)
      || !std::ranges::all_of(input.routeObstructions().vertical_blocked, valid_obstruction)) {
    return false;
  }
  std::unordered_set<const Pin*> pins;
  std::size_t weight = 0U;
  for (const auto& load : input.loads) {
    if (load.pin == nullptr || load.pin == input.root_net->get_driver() || !pins.insert(load.pin).second || load.kind == LoadKind::kBuiltBuffer
        || !validPoint(load.access_geom.point) || load.access_geom.point != load.pin->get_location() || !nonnegative(load.pin_cap_pf)
        || !positive(load.slew_limit_ns) || !std::isfinite(load.arrival_min_ns) || !std::isfinite(load.arrival_max_ns)
        || load.arrival_max_ns < load.arrival_min_ns || load.sink_weight == 0U || load.sink_weight > std::numeric_limits<std::size_t>::max() - weight) {
      return false;
    }
    weight += load.sink_weight;
  }
  return true;
}

auto failure(std::string reason) -> ClockBuildResult
{
  ClockBuildResult result;
  result.summary.failure_reason = std::move(reason);
  return result;
}

struct AscentCohorts
{
  std::array<LoadGroup, 2U> loads;
  bool deferred_built = false;
  bool deferred_existing = false;
};

auto levelCohorts(const ArrivalFrontier& frontier, std::span<const ClusterNode> nodes, Polarity source_polarity, double stage_delay, bool defer_built,
                  bool defer_existing = true) -> AscentCohorts
{
  const auto is_hub = [&](const auto& entry) -> bool { return nodes[entry.second].load.kind == LoadKind::kBuiltBuffer; };
  const auto first_hub = std::ranges::find_if(frontier, is_hub);
  const auto last_hub = std::ranges::find_if(frontier.rbegin(), frontier.rend(), is_hub);
  std::optional<double> built_defer_cutoff;
  if (defer_built) {
    std::optional<double> prev_built_arrival;
    for (const auto& [arrival, id] : frontier) {
      const auto& load = nodes[id].load;
      if (load.kind == LoadKind::kBuiltBuffer && load.polarity == source_polarity) {
        if (prev_built_arrival && arrival - *prev_built_arrival >= stage_delay) {
          built_defer_cutoff = arrival;
          break;
        }
        prev_built_arrival = arrival;
      }
    }
  }
  AscentCohorts cohorts;
  for (const auto& [arrival, id] : frontier) {
    const auto& load = nodes[id].load;
    if (first_hub != frontier.end() && load.polarity == source_polarity) {
      // A preserved branch may already set the late frontier.
      if (defer_existing && load.kind == LoadKind::kExistingClockBranch && arrival > last_hub->first && arrival - first_hub->first >= stage_delay) {
        cohorts.deferred_existing = true;
        continue;
      }
      if (built_defer_cutoff && load.kind == LoadKind::kBuiltBuffer && arrival >= *built_defer_cutoff) {
        cohorts.deferred_built = true;
        continue;
      }
    }
    const auto phase = load.polarity == Polarity::kInverted ? 1U : 0U;
    cohorts.loads[phase].push_back(id);
  }
  return cohorts;
}

using FrontierCost = std::pair<std::size_t, double>;

enum class TrunkPullBudget
{
  kFullReach,
  kLoadSpan
};

struct SourceLeg
{
  double length_um = 0.0;
  double hop_um = 0.0;
  FrontierCost cost{};
  double stage_pressure = 0.0;
};

class FrontierReach
{
 public:
  FrontierReach(const ClusterSynthInput& input, const StageTimingModel& timing, const RouteEstimator& routing, double length_bound_um)
      : _input(input), _timing(timing), _routing(routing), _through_um(RepeaterReachUm(timing, routing, input.max_slew_ns, length_bound_um))
  {
  }

  auto leg(const ClockLoad& load, std::size_t height) const -> SourceLeg
  {
    const auto route = _routing.measure(_input.source.point, std::span(&load, 1U), _input.source.pin_layers);
    if (!route) {
      const auto inf = std::numeric_limits<double>::infinity();
      return {inf, 0.0, {std::numeric_limits<std::size_t>::max(), inf}, inf};
    }
    const double length = route->wirelength_um;
    const double cap = std::max(route->physical_load_pf, route->timing_load_pf);
    const double limit = LoadConstrainedCap(_input.source.cap_limit_pf, _input.source.electrical.cap_forced, std::span(&load, 1U));
    const double excess = std::max(0.0, cap - limit);
    const double deficit = cap > load.pin_cap_pf ? length * std::min(1.0, excess / (cap - load.pin_cap_pf)) : length;
    const double hop = RepeaterReachUm(_timing, _routing, _input.max_slew_ns, length, load);
    if (excess <= 0.0) {
      return {length, hop, {height, 0.0}, static_cast<double>(height)};
    }
    if (hop <= 0.0 || _through_um <= 0.0) {
      return {length, hop, {std::numeric_limits<std::size_t>::max(), deficit}, std::numeric_limits<double>::infinity()};
    }
    const auto stages = 1U + static_cast<std::size_t>(std::ceil(std::max(0.0, deficit - hop) / _through_um));
    const double pressure = static_cast<double>(height) + (deficit <= hop ? deficit / hop : 1.0 + (deficit - hop) / _through_um);
    return {length, hop, {height + stages, deficit}, pressure};
  }

 private:
  const ClusterSynthInput& _input;
  const StageTimingModel& _timing;
  const RouteEstimator& _routing;
  double _through_um;
};

auto frontierLengthBound(const DriverPlacement& placement, const ArrivalFrontier& frontier, std::span<const ClusterNode> nodes) -> double
{
  double bound_um = 0.0;
  for (const auto& [arrival, id] : frontier) {
    const double length = placement.sourceDistanceUm(nodes[id].load);
    if (std::isfinite(length)) {
      bound_um = std::max(bound_um, length);
    }
  }
  return bound_um;
}

auto pullTrunkTowardSource(const ClusterSynthInput& input, const RouteEstimator& routing, const DriverPlacement& placement, const FrontierReach& reach,
                           std::size_t frontier_max_stages, const DriverChoice& current, std::span<const ClockLoad> loads, std::size_t height,
                           TrunkPullBudget budget) -> std::optional<DriverChoice>
{
  if (std::ranges::all_of(loads, [](const auto& load) { return load.kind == LoadKind::kSinkFF || load.kind == LoadKind::kSinkMacro; })) {
    return std::nullopt;
  }
  const auto initial_leg = reach.leg(current.load, height);
  auto in_box = placement.pullTrunkWithinLoads(current, loads, input.target_skew_ns);
  if (initial_leg.cost.first < frontier_max_stages) {
    return in_box;
  }
  const auto& start = in_box ? *in_box : current;
  const auto start_leg = in_box ? reach.leg(start.load, height) : initial_leg;
  const auto closes_leg = [&](const SourceLeg& leg) { return leg.cost.first < frontier_max_stages || leg.cost.second == 0.0; };
  if (start_leg.cost.second == 0.0 || !std::isfinite(start_leg.length_um) || (!input.source.default_port_cap_budget && closes_leg(start_leg))) {
    return in_box;
  }
  const auto objective = input.source.default_port_cap_budget ? DriverPlacement::TrunkPull::kRecoverDepth : DriverPlacement::TrunkPull::kWireNeutral;
  auto pulled = placement.pullTrunkTowardSource(start, loads, input.target_skew_ns, input.minimum_route_pitch_dbu, objective);
  if (!pulled) {
    return in_box;
  }
  if (budget == TrunkPullBudget::kLoadSpan && objective == DriverPlacement::TrunkPull::kRecoverDepth && start_leg.cost.first == frontier_max_stages) {
    const auto bounds = LoadBounds(loads);
    const double span_dbu = ManhattanDbu(bounds.get_lower_left(), bounds.get_upper_right()) + CellSpanDbu(start.placement.geometry);
    if (ManhattanDbu(start.output, pulled->output) > span_dbu) {
      auto local = placement.pullTrunkTowardSource(start, loads, input.target_skew_ns, input.minimum_route_pitch_dbu, objective, span_dbu);
      const auto local_stages = local ? reach.leg(local->load, height).cost.first : start_leg.cost.first;
      if (reach.leg(pulled->load, height).cost.first >= local_stages) {
        return local ? std::move(local) : std::move(in_box);
      }
    }
  }
  // A limiting trunk needs reach for its next shared parent as well as its
  // own source leg. Keep that margin when recovering depth.
  if (objective == DriverPlacement::TrunkPull::kRecoverDepth || !closes_leg(reach.leg(pulled->load, height))) {
    return pulled;
  }
  // Once the trunk is below the limiting depth, retain the first legal step.
  double low = 0.0;
  double high = start_leg.length_um * routing.rc().dbu_per_um + CellSpanDbu(start.placement.geometry);
  const double min_step = std::max(input.minimum_route_pitch_dbu, CellSpanDbu(start.placement.geometry));
  while (high - low > min_step) {
    const double trial_pull = std::midpoint(low, high);
    auto trial = placement.pullTrunkTowardSource(start, loads, input.target_skew_ns, input.minimum_route_pitch_dbu, objective, trial_pull);
    if (trial && closes_leg(reach.leg(trial->load, height))) {
      pulled = std::move(trial);
      high = trial_pull;
    } else {
      low = trial_pull;
    }
  }
  return pulled;
}

auto pullTrunkNodeTowardSource(const ClusterSynthInput& input, const RouteEstimator& routing, const DriverPlacement& placement, std::vector<ClusterNode>& nodes,
                               std::size_t id, const FrontierReach& reach, std::size_t frontier_max_stages, TrunkPullBudget budget) -> void
{
  auto& node = nodes[id];
  if (!node.driver || node.children.size() < 2U) {
    return;
  }
  std::vector<ClockLoad> loads;
  loads.reserve(node.children.size());
  for (const auto child : node.children) {
    loads.push_back(nodes[child].load);
  }
  auto pulled = pullTrunkTowardSource(input, routing, placement, reach, frontier_max_stages, *node.driver, loads, node.height, budget);
  if (pulled) {
    node.load = pulled->load;
    node.driver = std::move(*pulled);
  }
}

auto ascend(const ClusterSynthInput& input, const StageTimingModel& timing, const RouteEstimator& routing, const DriverPlacement& placement,
            const TreeLevel& level, ArrivalFrontier& frontier, std::vector<ClusterNode>& nodes, DriverAnchorPullStats& pulls, TrunkPullBudget budget) -> bool
{
  const bool trunk_level = std::ranges::any_of(frontier, [&](const auto& entry) {
    const auto kind = nodes[entry.second].load.kind;
    return kind == LoadKind::kBuiltBuffer || kind == LoadKind::kExistingClockBranch;
  });
  const FrontierReach reach(input, timing, routing, trunk_level ? frontierLengthBound(placement, frontier, nodes) : 0.0);
  std::size_t frontier_max_stages = 0U;
  if (trunk_level) {
    for (const auto& [arrival, id] : frontier) {
      frontier_max_stages = std::max(frontier_max_stages, reach.leg(nodes[id].load, nodes[id].height).cost.first);
    }
  }
  LoadGroup hubs;
  for (std::size_t phase = 0U; phase < level.cohorts.size(); ++phase) {
    for (const auto& cluster : level.clusters[phase]) {
      if (!cluster.driver) {
        continue;
      }
      auto trial = cluster;
      hubs.push_back(AppendCluster(nodes, trial, level.cohorts[phase]));
      for (const auto member : cluster.members) {
        const auto child = level.cohorts[phase][member];
        frontier.erase({nodes[child].load.arrival_max_ns, child});
      }
    }
  }
  const auto workers = static_cast<int>(Wrapper::queryParallelWorkerCount());
  std::vector<std::exception_ptr> errors(hubs.size());
#pragma omp parallel for schedule(static) num_threads(workers) if (!omp_in_parallel() && workers > 1 && hubs.size() >= 32U)
  for (std::ptrdiff_t index = 0; index < std::ssize(hubs); ++index) {
    try {
      AbsorbBuiltChildren(placement, nodes, hubs[index], input.max_fanout, input.target_skew_ns);
    } catch (...) {
      errors[index] = std::current_exception();
    }
  }
  for (const auto& error : errors) {
    if (error) {
      std::rethrow_exception(error);
    }
  }
  PullFrontierDriverAnchors(routing, placement, nodes, hubs, pulls, true, input.target_skew_ns);
#pragma omp parallel for schedule(static) num_threads(workers) if (!omp_in_parallel() && workers > 1 && hubs.size() >= 32U)
  for (std::ptrdiff_t index = 0; index < std::ssize(hubs); ++index) {
    try {
      pullTrunkNodeTowardSource(input, routing, placement, nodes, hubs[index], reach, frontier_max_stages, budget);
    } catch (...) {
      errors[index] = std::current_exception();
    }
  }
  for (const auto& error : errors) {
    if (error) {
      std::rethrow_exception(error);
    }
  }
  for (const auto id : hubs) {
    frontier.emplace(nodes[id].load.arrival_max_ns, id);
  }
  return !hubs.empty();
}

struct FrontierMerge
{
  PlacedCluster cluster;
  FrontierCost cost;
};

struct MergeEdge
{
  std::size_t first;
  std::size_t second;
  FrontierMerge merge;
};

auto matchFrontier(std::span<const MergeEdge> edges, std::span<const SourceLeg> legs) -> std::vector<std::size_t>
{
  if (edges.empty()) {
    return {};
  }
  using Graph = boost::adjacency_list<boost::vecS, boost::vecS, boost::undirectedS>;
  using Vertex = boost::graph_traits<Graph>::vertex_descriptor;
  const auto unmatched = boost::graph_traits<Graph>::null_vertex();
  const auto matching = [&](std::optional<FrontierCost> limit, std::size_t waiting) -> std::pair<std::vector<Vertex>, std::size_t> {
    Graph graph(legs.size() + waiting);
    for (const auto& edge : edges) {
      if (!limit || edge.merge.cost <= *limit) {
        boost::add_edge(edge.first, edge.second, graph);
      }
    }
    if (limit) {
      for (std::size_t i = 0U; i < legs.size(); ++i) {
        if (legs[i].cost <= *limit) {
          for (std::size_t j = 0U; j < waiting; ++j) {
            boost::add_edge(i, legs.size() + j, graph);
          }
        }
      }
    }
    std::vector<Vertex> mates(boost::num_vertices(graph), unmatched);
    auto mate_map = boost::make_iterator_property_map(mates.begin(), boost::get(boost::vertex_index, graph));
    boost::edmonds_maximum_cardinality_matching(graph, mate_map);
    const auto size = boost::matching_size(graph, mate_map);
    return {std::move(mates), size};
  };

  const auto cardinality = matching(std::nullopt, 0U).second;
  const std::size_t waiting = legs.size() - cardinality - cardinality;
  std::vector<FrontierCost> costs;
  costs.reserve(edges.size() + legs.size());
  for (const auto& edge : edges) {
    costs.push_back(edge.merge.cost);
  }
  for (const auto& leg : legs) {
    costs.push_back(leg.cost);
  }
  std::ranges::sort(costs);
  const auto last = std::ranges::unique(costs).begin();
  const auto optimum
      = std::partition_point(costs.begin(), last, [&](const FrontierCost& limit) { return matching(limit, waiting).second != cardinality + waiting; });
  auto mates = matching(*optimum, waiting).first;
  mates.resize(legs.size());
  return mates;
}

auto directedMerges(const ClusterSynthInput& input, const StageTimingModel& timing, const RouteEstimator& routing, const DriverPlacement& placement,
                    std::span<const ClusterNode> nodes, const LoadGroup& ids, std::span<const SourceLeg> legs, const FrontierReach& reach,
                    std::size_t frontier_max_stages, bool early_only, TrunkPullBudget budget) -> std::vector<FrontierMerge>
{
  if (ids.size() < 2U) {
    return {};
  }
  const auto point = [&](std::size_t i) { return nodes[ids[i]].load.access_geom.point; };
  const double dbu = routing.rc().dbu_per_um;
  const double wire_bound = std::ranges::max_element(timing.masters(), {}, &MasterTiming::safe_wirelength_um)->safe_wirelength_um * dbu;
  const double max_hard_cap = std::ranges::max_element(timing.masters(), {}, &MasterTiming::hard_cap_pf)->hard_cap_pf;
  const double min_full_track_cap_per_um = routing.minFullTrackCapPerUm();
  const double trunk_wire_bound = min_full_track_cap_per_um > 0.0 ? std::min(wire_bound, (max_hard_cap / min_full_track_cap_per_um) * dbu) : wire_bound;
  const bool all_built = std::ranges::all_of(ids, [&](auto id) { return nodes[id].load.kind == LoadKind::kBuiltBuffer; });
  const double scan_bound = all_built ? trunk_wire_bound : wire_bound;
  const auto fits_cap_lower_bound = [&](std::span<const std::size_t> members) -> bool {
    double pin_cap = 0.0;
    bool has_built = false;
    int min_x = std::numeric_limits<int>::max();
    int min_y = std::numeric_limits<int>::max();
    int max_x = std::numeric_limits<int>::min();
    int max_y = std::numeric_limits<int>::min();
    for (const auto index : members) {
      const auto& load = nodes[ids[index]].load;
      pin_cap += load.pin_cap_pf;
      has_built = has_built || load.kind == LoadKind::kBuiltBuffer;
      const auto p = load.access_geom.point;
      min_x = std::min(min_x, p.get_x());
      min_y = std::min(min_y, p.get_y());
      max_x = std::max(max_x, p.get_x());
      max_y = std::max(max_y, p.get_y());
    }
    const double hpwl_dbu = static_cast<double>(max_x - min_x) + static_cast<double>(max_y - min_y);
    if (hpwl_dbu > (has_built ? trunk_wire_bound : wire_bound)) {
      return false;
    }
    if (has_built && min_full_track_cap_per_um > 0.0) {
      return pin_cap + (hpwl_dbu / dbu) * min_full_track_cap_per_um <= max_hard_cap;
    }
    return pin_cap <= max_hard_cap;
  };
  const auto price = [&](LoadGroup members) -> std::optional<FrontierMerge> {
    if (!fits_cap_lower_bound(members)) {
      return std::nullopt;
    }
    std::vector<ClockLoad> loads;
    loads.reserve(members.size());
    std::size_t height = 0U;
    for (const auto index : members) {
      const auto& child = nodes[ids[index]];
      height = std::max(height, child.height);
      loads.push_back(child.load);
    }
    if (early_only) {
      const auto [early, late] = std::ranges::minmax_element(loads, {}, &ClockLoad::arrival_max_ns);
      if (late->arrival_max_ns - early->arrival_max_ns >= timing.stageDelay()) {
        return std::nullopt;
      }
    }
    if (auto driver = placement.selectMerge(loads, input.source.polarity)) {
      if (auto pulled = pullTrunkTowardSource(input, routing, placement, reach, frontier_max_stages, *driver, loads, height + 1U, budget)) {
        driver = std::move(pulled);
      }
      const auto cost = reach.leg(driver->load, height + 1U).cost;
      return FrontierMerge{{std::move(members), std::move(driver)}, cost};
    }
    return std::nullopt;
  };
  if (!early_only && ids.size() <= input.max_fanout
      && std::ranges::all_of(ids, [&](auto id) { return nodes[id].load.polarity == nodes[ids.front()].load.polarity; })) {
    LoadGroup all(ids.size());
    std::iota(all.begin(), all.end(), std::size_t{0U});
    if (auto merge = price(std::move(all)); merge && (!input.source.default_port_cap_budget || merge->cost.first <= frontier_max_stages)) {
      return {std::move(*merge)};
    }
  }
  std::vector<MergeEdge> edges;
  for (std::size_t i = 0U; i < ids.size(); ++i) {
    for (std::size_t j = i + 1U; j < ids.size() && point(j).get_x() - static_cast<double>(point(i).get_x()) <= scan_bound; ++j) {
      const auto& a = nodes[ids[i]].load;
      const auto& b = nodes[ids[j]].load;
      const double pair_bound = (a.kind == LoadKind::kBuiltBuffer || b.kind == LoadKind::kBuiltBuffer) ? trunk_wire_bound : wire_bound;
      if (a.polarity != b.polarity || ManhattanDbu(point(i), point(j)) > pair_bound
          || (early_only && std::abs(a.arrival_max_ns - b.arrival_max_ns) >= timing.stageDelay())) {
        continue;
      }
      if (auto merge = price({i, j})) {
        edges.push_back({i, j, std::move(*merge)});
      }
    }
  }
  if (input.source.default_port_cap_budget && std::ranges::any_of(edges, [&](const auto& edge) { return edge.merge.cost.first <= frontier_max_stages; })) {
    std::erase_if(edges, [&](const auto& edge) { return edge.merge.cost.first > frontier_max_stages; });
  }
  std::ranges::sort(edges, {},
                    [&](const MergeEdge& edge) { return std::tuple{edge.merge.cost, edge.merge.cluster.driver->score_ns, edge.first, edge.second}; });
  const auto mates = matchFrontier(edges, legs);
  std::vector<FrontierMerge> groups;
  if (mates.empty()) {
    return groups;
  }
  for (auto& edge : edges) {
    if (mates[edge.first] == edge.second) {
      groups.push_back(std::move(edge.merge));
    }
  }
  for (std::size_t i = 0U; i < mates.size(); ++i) {
    if (mates[i] >= mates.size()) {
      groups.push_back({{{i}, std::nullopt}, legs[i].cost});
    }
  }
  if (input.source.default_port_cap_budget) {
    std::ranges::stable_sort(groups, std::greater{}, [&](const auto& group) {
      return std::ranges::max(group.cluster.members | std::views::transform([&](auto member) { return legs[member].cost; }));
    });
  }
  for (std::size_t i = 0U; i < groups.size(); ++i) {
    auto& group = groups[i];
    if (!group.cluster.driver || group.cluster.members.empty()) {
      continue;
    }
    while (group.cluster.members.size() < input.max_fanout) {
      std::optional<FrontierMerge> best;
      std::size_t joined = 0U;
      for (std::size_t j = 0U; j < groups.size(); ++j) {
        const auto& other = groups[j];
        if (j == i || other.cluster.members.empty() || group.cluster.members.size() + other.cluster.members.size() > input.max_fanout
            || nodes[ids[group.cluster.members.front()]].load.polarity != nodes[ids[other.cluster.members.front()]].load.polarity
            || ManhattanDbu(point(group.cluster.members.front()), point(other.cluster.members.front())) > scan_bound) {
          continue;
        }
        auto members = group.cluster.members;
        members.insert(members.end(), other.cluster.members.begin(), other.cluster.members.end());
        if (auto merged = price(std::move(members));
            merged && merged->cost.first <= std::max({frontier_max_stages, group.cost.first, other.cost.first}) && (!best || merged->cost < best->cost)) {
          best = std::move(merged);
          joined = j;
        }
      }
      if (!best) {
        break;
      }
      group = std::move(*best);
      groups[joined] = {};
    }
  }
  std::erase_if(groups, [](const auto& group) { return !group.cluster.driver || group.cluster.members.empty(); });
  LoadGroup dissolve_order(groups.size());
  std::iota(dissolve_order.begin(), dissolve_order.end(), std::size_t{0});
  std::ranges::stable_sort(dissolve_order, {}, [&](auto index) { return groups[index].cluster.members.size(); });
  for (const auto index : dissolve_order) {
    const auto& donor = groups[index];
    if (donor.cluster.members.empty()) {
      continue;
    }
    std::vector<std::optional<FrontierMerge>> replacements(groups.size());
    auto members = donor.cluster.members;
    std::ranges::stable_sort(members, std::greater{}, [&](auto member) { return legs[member].cost; });
    bool complete = true;
    for (const auto member : members) {
      std::optional<FrontierMerge> best;
      std::size_t receiver = 0U;
      for (std::size_t peer = 0U; peer < groups.size(); ++peer) {
        const auto& group = replacements[peer] ? *replacements[peer] : groups[peer];
        if (peer == index || group.cluster.members.empty() || group.cluster.members.size() == input.max_fanout
            || nodes[ids[member]].load.polarity != nodes[ids[group.cluster.members.front()]].load.polarity
            || ManhattanDbu(point(member), point(group.cluster.members.front())) > scan_bound) {
          continue;
        }
        auto joined = group.cluster.members;
        joined.push_back(member);
        if (auto merged = price(std::move(joined));
            merged && merged->cost.first <= std::max({frontier_max_stages, donor.cost.first, group.cost.first}) && (!best || merged->cost < best->cost)) {
          receiver = peer;
          best = std::move(merged);
        }
      }
      if (!best) {
        complete = false;
        break;
      }
      replacements[receiver] = std::move(best);
    }
    if (complete) {
      for (std::size_t peer = 0U; peer < groups.size(); ++peer) {
        if (replacements[peer]) {
          groups[peer] = std::move(*replacements[peer]);
        }
      }
      groups[index] = {};
    }
  }
  std::erase_if(groups, [](const auto& group) { return group.cluster.members.empty(); });
  return groups;
}

auto unaryAncestors(std::span<const ClusterNode> nodes, std::size_t id) -> std::vector<Point<int>>
{
  std::vector<Point<int>> visited;
  std::size_t cur = id;
  while (true) {
    visited.push_back(nodes[cur].load.access_geom.point);
    if (nodes[cur].children.size() != 1U) {
      return visited;
    }
    cur = nodes[cur].children.front();
  }
}

namespace bg = boost::geometry;
namespace bgi = boost::geometry::index;

using FrontierSpatialPoint = bg::model::point<double, 2U, bg::cs::cartesian>;
using FrontierSpatialValue = std::pair<FrontierSpatialPoint, std::size_t>;
using FrontierSpatialTree = bgi::rtree<FrontierSpatialValue, bgi::quadratic<16U, 4U>>;

struct FrontierSpatialIndexes
{
  std::array<FrontierSpatialTree, 2U> all;
  std::array<FrontierSpatialTree, 2U> outside_candidates;
};

auto frontierPolarityIndex(Polarity polarity) -> std::size_t
{
  return polarity == Polarity::kInverted ? 1U : 0U;
}

auto spatialPoint(const Point<int>& point) -> FrontierSpatialPoint
{
  return {static_cast<double>(point.get_x()), static_cast<double>(point.get_y())};
}

auto buildFrontierSpatialIndexes(const ArrivalFrontier& frontier, std::span<const std::size_t> candidates, std::span<const ClusterNode> nodes)
    -> FrontierSpatialIndexes
{
  FrontierSpatialIndexes indexes;
  std::unordered_set<std::size_t> candidate_ids(candidates.begin(), candidates.end());
  for (const auto& [arrival, id] : frontier) {
    const auto& load = nodes[id].load;
    const FrontierSpatialValue value{spatialPoint(load.access_geom.point), id};
    const auto polarity = frontierPolarityIndex(load.polarity);
    indexes.all[polarity].insert(value);
    if (!candidate_ids.contains(id)) {
      indexes.outside_candidates[polarity].insert(value);
    }
  }
  return indexes;
}

auto nearestFrontierPeer(const FrontierSpatialTree& index, const Point<int>& point, std::size_t id, const RouteEstimator& routing,
                         std::span<const ClusterNode> nodes) -> std::optional<std::size_t>
{
  if (index.empty()) {
    return std::nullopt;
  }
  std::vector<FrontierSpatialValue> nearest;
  index.query(bgi::nearest(spatialPoint(point), std::min(index.size(), std::size_t{2U})), std::back_inserter(nearest));
  std::optional<std::pair<double, std::size_t>> best;
  const auto consider = [&](std::size_t other) {
    if (other == id) {
      return;
    }
    const auto key = std::pair{routing.distance(point, nodes[other].load.access_geom.point), other};
    if (!best || key < *best) {
      best = key;
    }
  };
  for (const auto& value : nearest) {
    consider(value.second);
  }
  if (!best || !std::isfinite(best->first)) {
    for (const auto& value : index) {
      consider(value.second);
    }
    return best ? std::optional{best->second} : std::nullopt;
  }

  // Route distance is Manhattan length plus a nonnegative obstruction detour.
  // Every route-distance improvement therefore lies inside this indexed box.
  const double radius = std::ceil(best->first);
  const auto& origin = nodes[id].load.access_geom.point;
  const double origin_x = static_cast<double>(origin.get_x());
  const double origin_y = static_cast<double>(origin.get_y());
  const bg::model::box<FrontierSpatialPoint> bounds{{origin_x - radius, origin_y - radius}, {origin_x + radius, origin_y + radius}};
  for (auto candidate = index.qbegin(bgi::intersects(bounds)); candidate != index.qend(); ++candidate) {
    consider(candidate->second);
  }
  return best->second;
}

auto advanceIsolatedCandidates(const ClusterSynthInput& input, const StageTimingModel& timing, const RouteEstimator& routing, const DriverPlacement& placement,
                               const FrontierReach& reach, ArrivalFrontier& frontier, std::vector<ClusterNode>& nodes, std::span<const std::size_t> candidates,
                               const std::unordered_map<std::size_t, SourceLeg>& source_legs, bool early_only, bool has_far, RootClosureCache* cache) -> bool
{
  if (candidates.empty()) {
    return false;
  }
  const auto indexes = buildFrontierSpatialIndexes(frontier, candidates, nodes);
  struct HopProposal
  {
    std::size_t id = 0U;
    std::optional<DriverChoice> hop;
    std::exception_ptr error;
  };
  std::vector<HopProposal> proposals(candidates.size());
  for (std::size_t index = 0U; index < candidates.size(); ++index) {
    proposals[index].id = candidates[index];
  }
  const auto evaluate = [&](std::size_t index) {
    auto& proposal = proposals[index];
    const auto id = proposal.id;
    const auto& load = nodes[id].load;
    const auto& leg = source_legs.at(id);
    if (!frontier.contains({load.arrival_max_ns, id})) {
      return;
    }
    const auto beyond_one_hop = std::round((leg.length_um - leg.hop_um) * routing.rc().dbu_per_um) >= input.minimum_route_pitch_dbu;
    if (has_far && !beyond_one_hop) {
      return;
    }
    const auto progresses = [&](const DriverChoice& choice) -> bool {
      const auto distance = placement.sourceDistanceUm(choice.load);
      return std::isfinite(leg.length_um) && std::isfinite(distance)
             && std::round((leg.length_um - distance) * routing.rc().dbu_per_um) >= input.minimum_route_pitch_dbu;
    };
    const auto visited = unaryAncestors(nodes, id);
    auto hop = AdvanceIsolatedLoad(input, routing, placement, timing, load, input.source.point, true, visited, cache);
    if (!hop || early_only) {
      const auto polarity = frontierPolarityIndex(load.polarity);
      const auto& peer_index = hop ? indexes.outside_candidates[polarity] : indexes.all[polarity];
      const auto peer_id = nearestFrontierPeer(peer_index, load.access_geom.point, id, routing, nodes);
      if (peer_id) {
        const auto& other = nodes[*peer_id].load;
        const auto junction = RectilinearJunction(input.source.point, load.access_geom.point, other.access_geom.point);
        auto step = AdvanceIsolatedLoad(input, routing, placement, timing, load, junction, false, {}, cache);
        if (step && progresses(*step)
            && (!hop || std::abs(step->load.arrival_max_ns - other.arrival_max_ns) < std::abs(load.arrival_max_ns - other.arrival_max_ns))) {
          const std::array stepped{step->load, other};
          auto joined = placement.selectMerge(stepped, input.source.polarity);
          const auto full_reach = std::floor(leg.hop_um * routing.rc().dbu_per_um / input.minimum_route_pitch_dbu) * input.minimum_route_pitch_dbu;
          const auto step_dbu = std::round(step->route.wirelength_um * routing.rc().dbu_per_um);
          if (!hop && (joined || step_dbu >= full_reach)) {
            hop = std::move(step);
          } else if (joined) {
            const auto height = std::max(nodes[id].height + 1U, nodes[*peer_id].height) + 1U;
            const auto via_junction = reach.leg(joined->load, height).cost;
            if (via_junction.first <= std::max(leg.cost.first + (leg.cost.first != std::numeric_limits<std::size_t>::max()), height)) {
              hop = std::move(step);
            }
          }
        }
      }
    }
    if (hop && progresses(*hop)) {
      proposal.hop = std::move(hop);
    }
  };

  const auto workers = static_cast<int>(Wrapper::queryParallelWorkerCount());
  if (workers > 1 && !omp_in_parallel() && candidates.size() >= 64U) {
#pragma omp parallel for schedule(dynamic, 16) num_threads(workers) if (!omp_in_parallel() && workers > 1 && candidates.size() >= 64U)
    for (std::ptrdiff_t index = 0; index < std::ssize(proposals); ++index) {
      try {
        evaluate(static_cast<std::size_t>(index));
      } catch (...) {
        proposals[static_cast<std::size_t>(index)].error = std::current_exception();
      }
    }
  } else {
    for (std::size_t index = 0U; index < proposals.size(); ++index) {
      evaluate(index);
    }
  }
  for (const auto& proposal : proposals) {
    if (proposal.error) {
      std::rethrow_exception(proposal.error);
    }
  }
  bool advanced = false;
  for (auto& proposal : proposals) {
    if (!proposal.hop) {
      continue;
    }
    const auto id = proposal.id;
    frontier.erase({nodes[id].load.arrival_max_ns, id});
    PlacedCluster cluster{{0U}, std::move(*proposal.hop)};
    const auto parent = AppendCluster(nodes, cluster, std::span(&id, 1U));
    frontier.emplace(nodes[parent].load.arrival_max_ns, parent);
    advanced = true;
  }
  return advanced;
}

auto advanceDirectedFrontier(const ClusterSynthInput& input, const StageTimingModel& timing, const RouteEstimator& routing, const DriverPlacement& placement,
                             const TreeLevel& level, ArrivalFrontier& frontier, std::vector<ClusterNode>& nodes, bool early_only, bool compare_regular,
                             TrunkPullBudget budget, RootClosureCache* cache = nullptr) -> bool
{
  LoadGroup ids;
  if (compare_regular) {
    for (const auto& [arrival, id] : frontier) {
      ids.push_back(id);
    }
  } else {
    for (const auto& cohort : level.cohorts) {
      ids.insert(ids.end(), cohort.begin(), cohort.end());
    }
  }
  if (ids.empty()) {
    return false;
  }
  const auto point_key = [&](auto id) {
    const auto& point = nodes[id].load.access_geom.point;
    return std::tuple{point.get_x(), point.get_y(), id};
  };
  std::ranges::sort(ids, {}, point_key);
  const FrontierReach reach(input, timing, routing, frontierLengthBound(placement, frontier, nodes));
  std::unordered_map<std::size_t, SourceLeg> source_legs;
  std::size_t frontier_max_stages = 0U;
  for (const auto& [arrival, id] : frontier) {
    const auto leg = reach.leg(nodes[id].load, nodes[id].height);
    frontier_max_stages = std::max(frontier_max_stages, leg.cost.first);
    source_legs.emplace(id, leg);
  }
  const auto beyond_one_hop
      = [&](const SourceLeg& leg) -> bool { return std::round((leg.length_um - leg.hop_um) * routing.rc().dbu_per_um) >= input.minimum_route_pitch_dbu; };
  const bool has_far = std::ranges::any_of(source_legs, [&](const auto& entry) { return beyond_one_hop(entry.second); });
  if (compare_regular && !has_far && (!early_only || timing.bufferedDelayPerUm() <= 0.0)) {
    return false;
  }
  std::vector<SourceLeg> legs;
  legs.reserve(ids.size());
  for (const auto id : ids) {
    legs.push_back(source_legs.at(id));
  }
  auto merges = directedMerges(input, timing, routing, placement, nodes, ids, legs, reach, frontier_max_stages, early_only && !compare_regular, budget);
  if (!merges.empty()) {
    const auto before = nodes.size();
    auto directed_frontier = frontier;
    for (auto& merge : merges) {
      for (const auto member : merge.cluster.members) {
        const auto id = ids[member];
        directed_frontier.erase({nodes[id].load.arrival_max_ns, id});
      }
      const auto parent = AppendCluster(nodes, merge.cluster, ids);
      if (AbsorbBuiltChildren(placement, nodes, parent, input.max_fanout, input.target_skew_ns)) {
        pullTrunkNodeTowardSource(input, routing, placement, nodes, parent, reach, frontier_max_stages, budget);
      }
      directed_frontier.emplace(nodes[parent].load.arrival_max_ns, parent);
    }
    if (compare_regular) {
      const auto score = [&](const ArrivalFrontier& candidate) {
        std::vector<ClockLoad> roots;
        roots.reserve(candidate.size());
        std::size_t stages = 0U;
        std::size_t height = 0U;
        std::vector<double> pressures;
        for (const auto& [arrival, id] : candidate) {
          roots.push_back(nodes[id].load);
          height = std::max(height, nodes[id].height);
          const auto leg = reach.leg(nodes[id].load, nodes[id].height);
          stages = std::max(stages, leg.cost.first);
          if (input.source.default_port_cap_budget && !early_only) {
            pressures.push_back(leg.stage_pressure);
          }
        }
        std::ranges::sort(pressures, std::greater{});
        const auto route = roots.size() <= EffectiveRootMaxFanout(input) ? routing.measure(input.source.point, roots, input.source.pin_layers) : std::nullopt;
        const auto limit = LoadConstrainedCap(input.source.cap_limit_pf, input.source.electrical.cap_forced, roots);
        const auto cap = route ? std::max(route->physical_load_pf, route->timing_load_pf) : std::numeric_limits<double>::infinity();
        const bool needs_level = cap > limit || std::ranges::any_of(roots, [&](const auto& root) { return root.polarity != input.source.polarity; });
        return std::tuple{std::max(stages, height + static_cast<std::size_t>(needs_level)), std::move(pressures), roots.size()};
      };
      const auto directed_end = nodes.size();
      auto regular_frontier = frontier;
      DriverAnchorPullStats trial_pulls;
      // Price the regular frontier with the same absorption and placement it
      // receives when selected. Trial ascent copies nodes it needs to move.
      if (ascend(input, timing, routing, placement, level, regular_frontier, nodes, trial_pulls, budget)) {
        const auto regular_score = score(regular_frontier);
        const auto directed_score = score(directed_frontier);
        const auto& [regular_stages, regular_pressure, regular_roots] = regular_score;
        const auto& [directed_stages, directed_pressure, directed_roots] = directed_score;
        CTSLOG.info(Loc::current(), "UnifiedCluster ascent comparison: root=", input.root_net->get_name(), ", frontier=", frontier.size(),
                    ", regular_stages=", regular_stages, ", regular_roots=", regular_roots, ", directed_stages=", directed_stages,
                    ", directed_roots=", directed_roots);
        if (regular_score <= directed_score) {
          nodes.resize(before);
          return false;
        }
      }
      nodes.resize(directed_end);
    }
    frontier = std::move(directed_frontier);
    return true;
  }
  if (compare_regular) {
    return false;
  }

  return advanceIsolatedCandidates(input, timing, routing, placement, reach, frontier, nodes, ids, source_legs, early_only, has_far, cache)
         || (has_far && advanceIsolatedCandidates(input, timing, routing, placement, reach, frontier, nodes, ids, source_legs, early_only, false, cache));
}

struct WideClosure
{
  ClosedTree tree;
  std::vector<ClusterNode> suffix;
  std::size_t before = 0U;
};

struct ClosureSelectionState
{
  std::optional<ClosedTree> best = std::nullopt;
  std::optional<ClosedTree> best_mixed = std::nullopt;
  std::vector<ClusterNode> best_suffix;
  std::size_t best_before = 0U;
  std::optional<ClosedTree> best_legal_mixed = std::nullopt;
  std::vector<ClusterNode> best_legal_mixed_suffix;
  std::size_t best_legal_mixed_before = 0U;
  std::optional<WideClosure> best_two_stage = std::nullopt;
  DirectClosureRejections direct_rejections{};
  std::set<LoadGroup> priced_direct_frontiers;
  std::size_t priced_frontiers = 0;
  std::size_t pruned_frontiers = 0;
  std::shared_ptr<RootClosureCache> cache;
  std::chrono::steady_clock::duration closure_time{};
};

auto closureDepthLowerBound(const ClusterSynthInput& input, const RouteEstimator& routing, const StageTimingModel& timing) -> double
{
  // Repeated ceil division computes the first D with Fs * F^D >= N.
  std::size_t fanout_depth = 0;
  auto loads = input.loads.size();
  while (loads > EffectiveRootMaxFanout(input)) {
    loads = 1U + (loads - 1U) / input.max_fanout;
    ++fanout_depth;
  }
  const double cap_per_um = routing.minWireCapPerUm();
  if (!(cap_per_um > 0.0)) {
    return static_cast<double>(fanout_depth);
  }
  const double source_um = input.source.cap_limit_pf / cap_per_um;
  double stage_um = 0.0;
  for (const auto& master : timing.masters()) {
    const auto& geometry = master.driver.geometry;
    const double cell_um = ManhattanDbu(geometry.input_offset_dbu, geometry.output_offset_dbu) / routing.rc().dbu_per_um;
    stage_um = std::max(stage_um, master.hard_cap_pf / cap_per_um + cell_um);
  }
  double length_lb = 0.0;
  for (const auto& load : input.loads) {
    length_lb = std::max(length_lb, ManhattanDbu(input.source.point, load.access_geom.point) / routing.rc().dbu_per_um);
  }
  // Triangle inequality applies to the original terminals even when a hub
  // is moved. Ignore pin/end/coupling cap and add the full pin displacement.
  // Round the ratio toward zero so a boundary at an integral hop stays legal.
  const double wire_depth = std::ceil(std::nextafter(std::max(0.0, length_lb - source_um) / stage_um, 0.0));
  return std::max(static_cast<double>(fanout_depth), wire_depth);
}

auto retainedDepth(const ArrivalFrontier& frontier, std::span<const ClusterNode> nodes) -> std::size_t
{
  std::size_t depth = 0U;
  for (const auto& entry : frontier) {
    auto id = entry.second;
    // Source closure can drop leading unary repeaters. Ascent can absorb
    // one child on a path only by replacing it with a new parent stage.
    while (nodes[id].children.size() == 1U) {
      id = nodes[id].children.front();
    }
    depth = std::max(depth, nodes[id].height);
  }
  return depth;
}

auto tryDirectSingleLoadClosure(const ClusterSynthInput& input, const RouteEstimator& routing, const DriverPlacement& placement, const StageTimingModel& timing,
                                std::vector<ClusterNode>& nodes, AssignmentWork& work, ClusterSynthMetrics* metrics) -> std::optional<ClockBuildResult>
{
  if (input.loads.size() != 1U || !input.source.liberty.has_value() || nodes[0U].load.polarity != input.source.polarity
      || routing.pinAccessDetours(input.source.point, input.loads) != 0U) {
    return std::nullopt;
  }
  if (auto direct = CloseTree(input, routing, placement, timing, nodes, LoadGroup{0U}, work);
      direct && direct->candidate_kind == "direct" && direct->metrics.leaf_fanouts.empty() && direct->metrics.internal_fanouts.empty()) {
    const auto& summary = direct->metrics;
    const auto [min_depth, max_depth] = std::ranges::minmax(summary.depths);
    CTSLOG.info(Loc::current(), "UnifiedCluster closure: root=", input.root_net->get_name(), ", roots=", direct->roots.size(), ", min_depth=", min_depth,
                ", max_depth=", max_depth, ", checked_nets=", summary.checked_net_count, ", area_um2=", summary.buffer_area_um2,
                ", arrival_min_ns=", summary.arrival_min_ns, ", arrival_max_ns=", summary.arrival_max_ns, ", wirelength_um=", summary.routed_wirelength_um,
                ", target_skew_ns=", input.target_skew_ns, ", direct_roots=", direct->direct_roots, ", candidate_kind=", direct->candidate_kind);
    if (metrics != nullptr) {
      *metrics = std::move(direct->metrics);
      metrics->nearest_queries = work.nearest_queries;
      metrics->candidates_scored = work.candidates_scored;
    }
    return MaterializeTree(input, nodes, direct->roots);
  }
  nodes.resize(input.loads.size());
  return std::nullopt;
}

auto considerFrontierClosure(const ClusterSynthInput& input, const RouteEstimator& routing, const DriverPlacement& placement, const StageTimingModel& timing,
                             const ArrivalFrontier& frontier, std::vector<ClusterNode>& nodes, AssignmentWork& work, const TreeLevel* level,
                             ClosureSelectionState& state) -> void
{
  LoadGroup roots;
  roots.reserve(frontier.size());
  for (const auto& [arrival, id] : frontier) {
    roots.push_back(id);
  }
  if (level == nullptr && !state.priced_direct_frontiers.insert(roots).second) {
    return;
  }
  ++state.priced_frontiers;
  const auto before = nodes.size();
  const auto started = std::chrono::steady_clock::now();
  if (!state.cache) {
    state.cache = MakeRootClosureCache(input, timing, routing);
  }
  auto closed = CloseTree(input, routing, placement, timing, nodes, roots, work, level, &state.direct_rejections, state.cache.get());
  state.closure_time += std::chrono::steady_clock::now() - started;
  if (closed) {
    const auto [min_depth, max_depth] = std::ranges::minmax(closed->metrics.depths);
    CTSLOG.info(Loc::current(), "UnifiedCluster closure trial: root=", input.root_net->get_name(), ", frontier=", frontier.size(),
                ", roots=", closed->roots.size(), ", kind=", closed->candidate_kind, ", min_depth=", min_depth, ", max_depth=", max_depth,
                ", checked_nets=", closed->metrics.checked_net_count, ", area_um2=", closed->metrics.buffer_area_um2, ", skew_ns=", closed->metrics.skewNs(),
                ", wirelength_um=", closed->metrics.routed_wirelength_um);
    const auto suffix = nodes.begin() + static_cast<std::ptrdiff_t>(before);
    const bool mixed = closed->candidate_kind.starts_with("mixed_");
    if (!CanCloseFrontier(frontier.size(), EffectiveRootMaxFanout(input))) {
      if (!state.best_two_stage || BetterClosure(*closed, state.best_two_stage->tree, input.target_skew_ns, true)) {
        state.best_two_stage = WideClosure{std::move(*closed), {std::make_move_iterator(suffix), std::make_move_iterator(nodes.end())}, before};
      }
      nodes.resize(before);
      return;
    }
    if (mixed && closed->metrics.skewNs() <= input.target_skew_ns + kClosureTolerance
        && (!state.best_legal_mixed || BetterClosure(closed->metrics, state.best_legal_mixed->metrics))) {
      state.best_legal_mixed = *closed;
      state.best_legal_mixed_before = before;
      state.best_legal_mixed_suffix.assign(suffix, nodes.end());
    }
    if (!state.best || BetterClosure(*closed, *state.best, input.target_skew_ns, true)) {
      if (state.best && state.best->candidate_kind.starts_with("mixed_")) {
        state.best_mixed = std::move(state.best);
      }
      state.best = std::move(closed);
      state.best_before = before;
      state.best_suffix.assign(std::make_move_iterator(suffix), std::make_move_iterator(nodes.end()));
    } else if (mixed && (!state.best_mixed || BetterClosure(closed->metrics, state.best_mixed->metrics))) {
      state.best_mixed = std::move(closed);
    }
  }
  nodes.resize(before);
}

auto selectBestClosure(ClosureSelectionState& state, double target_skew_ns) -> void
{
  if (state.best && state.best_legal_mixed && !state.best->candidate_kind.starts_with("mixed_")
      && BetterClosure(*state.best_legal_mixed, *state.best, target_skew_ns, true)) {
    state.best = std::move(state.best_legal_mixed);
    state.best_suffix = std::move(state.best_legal_mixed_suffix);
    state.best_before = state.best_legal_mixed_before;
    state.best_mixed.reset();
  }
  // Compare the side branch with the completed greedy search. Mixed-closure
  // protection can otherwise drop a wide tree before a later direct tree wins.
  if (state.best_two_stage && (!state.best || BetterClosure(state.best_two_stage->tree, *state.best, target_skew_ns, true))) {
    state.best = std::move(state.best_two_stage->tree);
    state.best_suffix = std::move(state.best_two_stage->suffix);
    state.best_before = state.best_two_stage->before;
  }
}

auto materializeBestClosure(const ClusterSynthInput& input, const RouteEstimator& routing, const DriverPlacement& placement, const StageTimingModel& timing,
                            std::vector<ClusterNode>& nodes, ClosureSelectionState& state, const AssignmentWork& work, ClusterSynthMetrics* metrics,
                            DriverAnchorPullStats& pulls) -> ClockBuildResult
{
  if (!state.best.has_value()) {
    return failure("no polarity-compatible, DRV-legal FLUTE clock tree could be closed");
  }
  auto& best = *state.best;
  // Ascent keeps the winning frontier intact. Rebase only its saved closure nodes.
  const auto offset = nodes.size() - state.best_before;
  const auto rebase = [&](std::size_t& id) -> void {
    if (id >= state.best_before) {
      id += offset;
    }
  };
  std::ranges::for_each(best.roots, rebase);
  for (auto& node : state.best_suffix) {
    std::ranges::for_each(node.children, rebase);
    nodes.push_back(std::move(node));
  }
  if (input.source.default_port_cap_budget) {
    const auto started = std::chrono::steady_clock::now();
    CompactClosedTree(input, routing, placement, timing, nodes, best);
    CTSLOG.info(Loc::current(), "UnifiedCluster winner compression: root=", input.root_net->get_name(),
                ", wall_s=", std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count());
  }
  const auto& summary = best.metrics;
  const auto [min_depth, max_depth] = std::ranges::minmax(summary.depths);
  CTSLOG.info(Loc::current(), "UnifiedCluster closure: root=", input.root_net->get_name(), ", roots=", best.roots.size(), ", min_depth=", min_depth,
              ", max_depth=", max_depth, ", checked_nets=", summary.checked_net_count, ", area_um2=", summary.buffer_area_um2,
              ", arrival_min_ns=", summary.arrival_min_ns, ", arrival_max_ns=", summary.arrival_max_ns, ", wirelength_um=", summary.routed_wirelength_um,
              ", target_skew_ns=", input.target_skew_ns, ", direct_roots=", best.direct_roots, ", candidate_kind=", best.candidate_kind);
  if (state.best_mixed.has_value() && (best.candidate_kind == "direct" || best.candidate_kind == "buffered")) {
    const auto& mixed = state.best_mixed->metrics;
    CTSLOG.info(Loc::current(), "UnifiedCluster mixed closure rejected: root=", input.root_net->get_name(), ", mixed_kind=", state.best_mixed->candidate_kind,
                ", mixed_roots=", state.best_mixed->roots.size(), ", mixed_area_um2=", mixed.buffer_area_um2, ", mixed_arrival_min_ns=", mixed.arrival_min_ns,
                ", mixed_arrival_max_ns=", mixed.arrival_max_ns, ", mixed_wirelength_um=", mixed.routed_wirelength_um);
  }
  pulls += best.pulls;
  if (metrics != nullptr) {
    *metrics = std::move(best.metrics);
    metrics->nearest_queries = work.nearest_queries;
    metrics->candidates_scored = work.candidates_scored;
  }
  return MaterializeTree(input, nodes, best.roots);
}

}  // namespace

auto AdvanceStalledFrontier(const ClusterSynthInput& input, const StageTimingModel& timing, const RouteEstimator& routing, const DriverPlacement& placement,
                            const TreeLevel& level, ArrivalFrontier& frontier, std::vector<ClusterNode>& nodes, bool early_only) -> bool
{
  return advanceDirectedFrontier(input, timing, routing, placement, level, frontier, nodes, early_only, false, TrunkPullBudget::kFullReach);
}

namespace {

auto buildFailure(const ClusterSynthInput& input, std::string reason, const auto& frontier, const DriverPlacement* placement = nullptr,
                  const DirectClosureRejections& rejections = {}) -> ClockBuildResult
{
  if (!input.report_failure) {
    return failure(std::move(reason));
  }
  std::size_t inverted = 0U;
  double nearest = std::numeric_limits<double>::infinity();
  double farthest = 0.0;
  for (const auto& load : frontier) {
    inverted += static_cast<std::size_t>(load.polarity == Polarity::kInverted);
    if (placement != nullptr) {
      const double distance = placement->sourceDistanceUm(load);
      nearest = std::min(nearest, distance);
      farthest = std::max(farthest, distance);
    }
  }
  const auto& source = input.source;
  const auto early = source.early_slew_ns.value_or(source.slew_ns);
  const bool distances_available = placement != nullptr && !frontier.empty();
  CTSLOG.warn(Loc::current(), "UnifiedCluster build failed: root=", input.root_net ? input.root_net->get_name() : "<missing>", ", reason=", reason,
              ", frontier=", frontier.size(), ", source_point=[", source.point.get_x(), ",", source.point.get_y(), "], source_slew_ns=[", source.slew_ns[0],
              ",", source.slew_ns[1], "], source_early_slew_ns=[", early[0], ",", early[1], "], source_cap_limit_pf=", source.cap_limit_pf,
              ", source_master=", source.liberty ? source.liberty->cell_master : "<port/unmodeled>", ", source_cap_forced=", source.electrical.cap_forced,
              ", source_ignore_loads=", input.root_ignore_fanout, ", source_slew_limit_ns=[", source.electrical.slew_ns[0].value_or(input.max_slew_ns), ",",
              source.electrical.slew_ns[1].value_or(input.max_slew_ns), "], source_distance_um=[", distances_available ? std::to_string(nearest) : "n/a", ",",
              distances_available ? std::to_string(farthest) : "n/a", "], polarities={noninverted=", frontier.size() - inverted, ", inverted=", inverted,
              "}, direct_rejections={fanout=", rejections.fanout, ", polarity=", rejections.polarity, ", route=", rejections.route, ", cap=", rejections.cap,
              ", driver_model=", rejections.driver_model, ", driver_slew=", rejections.driver_slew, ", child_slew=", rejections.child_slew, "}");
  return failure(std::move(reason));
}

}  // namespace

auto ClusterSynthesizer::build(const ClusterSynthInput& input, ClusterSynthMetrics* metrics, DriverAnchorPullStats* clock_pulls) -> ClockBuildResult
{
  if (metrics != nullptr) {
    *metrics = {};
  }
  if (!validInput(input)) {
    return buildFailure(input, "invalid unified clock clustering input", input.loads);
  }
  const auto root_fanout_budget = EffectiveRootMaxFanout(input);
  if (root_fanout_budget == 0U) {
    return buildFailure(input, "root net ignore loads leave no fanout budget for clock synthesis", input.loads);
  }
  const auto standalone_timing = input.timing ? std::nullopt : StageTimingModel::calibrate(input.masters, input.route_rc, input.max_cap_pf, input.max_slew_ns);
  const auto* timing = input.timing ? input.timing.get() : (standalone_timing ? &*standalone_timing : nullptr);
  if (!timing) {
    return buildFailure(input, "no Liberty buffer provides a self-consistent reference slew", input.loads);
  }
  if (!input.concise) {
    CTSLOG.info(Loc::current(), "TierTimingModel: root=", input.root_net->get_name(), ", reference_slew_ns=", timing->referenceSlew().front(),
                ", stage_delay_ns=", timing->stageDelay(), ", robust_slew_limit_ns=", timing->robustSlewLimit());
    for (const auto& master : timing->masters()) {
      CTSLOG.info(Loc::current(), "TierTimingModel master: root=", input.root_net->get_name(), ", master=", master.driver.liberty.cell_master,
                  ", safe_cap_pf=", master.safe_cap_pf, ", safe_slew_ns=", master.safe_slew_ns, ", safe_wirelength_um=", master.safe_wirelength_um);
    }
  }
  std::optional<RouteEstimator> standalone_routing;
  if (!input.physical) {
    standalone_routing.emplace(input.route_rc, input.obstructions, input.pin_access_obstructions, input.occupancy, input.technology);
  }
  const auto& routing = input.physical ? *input.physical->routing : *standalone_routing;
  const DriverPlacement placement(*timing, routing, input.placementEnvironment(), input.source.point, input.max_slew_ns, input.source.pin_layers,
                                  DriverPlacement::TrunkAnchors::kSourceFacing, input.prepared_placement);
  std::optional<ClusterSynthInput> adjusted;
  if (input.source.default_port_cap_budget && !input.source.liberty.has_value()) {
    double port_budget = timing->unbufferedPortCapLimit(input.source.cap_limit_pf);
    if (const auto min_entry_cap = placement.minSingleEntryCapFromSource(); min_entry_cap && *min_entry_cap > port_budget) {
      port_budget = std::min(input.source.cap_limit_pf, *min_entry_cap * 1.1);
    }
    if (port_budget < input.source.cap_limit_pf) {
      adjusted.emplace(input);
      adjusted->source.cap_limit_pf = port_budget;
      CTSLOG.info(Loc::current(), "Unbuffered primary port cap budget: root=", input.root_net->get_name(), ", source_cap_pf=", input.source.cap_limit_pf,
                  ", port_budget_pf=", port_budget);
    }
  }
  const auto& effective_input = adjusted ? *adjusted : input;
  std::vector<ClusterNode> nodes;
  nodes.reserve(effective_input.loads.size());
  ArrivalFrontier frontier;
  for (const auto& load : effective_input.loads) {
    frontier.emplace(load.arrival_max_ns, nodes.size());
    nodes.emplace_back();
    nodes.back().load = load;
  }

  AssignmentWork work;
  DriverAnchorPullStats local_pulls;
  auto& pulls = clock_pulls != nullptr ? *clock_pulls : local_pulls;
  if (auto direct_build = tryDirectSingleLoadClosure(effective_input, routing, placement, *timing, nodes, work, metrics)) {
    return std::move(*direct_build);
  }
  // Establish the leaf stage before source closure or arrival-driven ascent.
  // Preserved branches participate only after all raw sinks have drivers.
  TreeLevel leaves;
  for (const auto& [arrival, id] : frontier) {
    const auto& load = nodes[id].load;
    if (load.kind == LoadKind::kSinkFF || load.kind == LoadKind::kSinkMacro) {
      leaves.cohorts[load.polarity == Polarity::kInverted ? 1U : 0U].push_back(id);
    }
  }
  if ((!leaves.cohorts[0].empty() || !leaves.cohorts[1].empty())
      && (!BuildTreeLevel(effective_input, *timing, routing, placement, nodes, leaves, work)
          || !ascend(effective_input, *timing, routing, placement, leaves, frontier, nodes, pulls, TrunkPullBudget::kFullReach))) {
    return buildFailure(effective_input, "raw clock loads have no DRV-legal leaf stage", effective_input.loads, &placement);
  }

  struct AscentTrial
  {
    std::vector<ClusterNode> nodes;
    ClosureSelectionState closure;
    AssignmentWork work;
    DriverAnchorPullStats pulls;
    std::string frontiers;
    std::size_t ascent_rounds = 0U;
    std::size_t zeno_rounds = 0U;
    std::size_t first_zeno_round = 0U;
    std::size_t max_zeno_hops = 0U;
    ArrivalFrontier stalled;
  };
  const auto initial_arrivals = std::ranges::minmax_element(input.loads, {}, &ClockLoad::arrival_max_ns);
  const bool structural_offset = initial_arrivals.max->arrival_max_ns - initial_arrivals.min->arrival_max_ns >= timing->stageDelay();
  const bool compare_pull_budgets = effective_input.source.default_port_cap_budget && frontier.size() > root_fanout_budget && !structural_offset;
  const double physical_depth = closureDepthLowerBound(effective_input, routing, *timing);
  const auto trial_ascent = [&](AscentTrial& trial, ArrivalFrontier active, TrunkPullBudget budget) {
    auto& [trial_nodes, state, trial_work, stats, frontiers, ascent_rounds, zeno_rounds, first_zeno_round, max_zeno_hops, stalled] = trial;
    const auto ascent_started = std::chrono::steady_clock::now();
    frontiers = std::to_string(active.size());
    while (!active.empty()) {
      const auto dominated = [&](const ClosedTree& incumbent) {
        return effective_input.target_skew_ns > 0.0 && incumbent.metrics.skewNs() <= effective_input.target_skew_ns + kClosureTolerance
               && std::max(physical_depth, static_cast<double>(retainedDepth(active, trial_nodes))) > std::ranges::max(incumbent.metrics.depths);
      };
      if ((state.best && dominated(*state.best)) || (state.best_two_stage && dominated(state.best_two_stage->tree))) {
        ++state.pruned_frontiers;
        break;
      }
      const bool fits_source = active.size() <= root_fanout_budget;
      if (fits_source) {
        considerFrontierClosure(effective_input, routing, placement, *timing, active, trial_nodes, trial_work, nullptr, state);
        if (active.size() == 1U && state.best) {
          break;
        }
      }
      // Price source closures alongside ascent while the greedy level is available.
      const auto try_ascend = [&](AscentCohorts cohorts) -> bool {
        TreeLevel level{.cohorts = std::move(cohorts.loads)};
        if (BuildTreeLevel(effective_input, *timing, routing, placement, trial_nodes, level, trial_work)) {
          if (!fits_source && level.clusters[0].size() + level.clusters[1].size() < std::size_t{2U} * root_fanout_budget) {
            considerFrontierClosure(effective_input, routing, placement, *timing, active, trial_nodes, trial_work, &level, state);
          }
          if (CanCloseFrontier(active.size(), root_fanout_budget)
              && advanceDirectedFrontier(effective_input, *timing, routing, placement, level, active, trial_nodes, cohorts.deferred_built, true, budget,
                                         state.cache.get())) {
            return true;
          }
          const std::size_t before_size = active.size();
          if (ascend(effective_input, *timing, routing, placement, level, active, trial_nodes, stats, budget)) {
            const std::size_t after_size = active.size();
            // Advance the isolated branches together only when merging shrinks
            // an oversized frontier by less than one fanout fraction.
            if (after_size > root_fanout_budget && before_size > after_size && (before_size - after_size) * effective_input.max_fanout < before_size) {
              const FrontierReach reach(effective_input, *timing, routing, frontierLengthBound(placement, active, trial_nodes));
              std::unordered_map<std::size_t, SourceLeg> source_legs;
              const auto beyond_one_hop = [&](const SourceLeg& leg) {
                return std::round((leg.length_um - leg.hop_um) * routing.rc().dbu_per_um) >= effective_input.minimum_route_pitch_dbu;
              };
              LoadGroup isolated;
              for (std::size_t phase = 0U; phase < level.clusters.size(); ++phase) {
                for (const auto& cluster : level.clusters[phase]) {
                  if (cluster.driver || cluster.members.size() != 1U || cluster.members.front() >= level.cohorts[phase].size()) {
                    continue;
                  }
                  const auto id = level.cohorts[phase][cluster.members.front()];
                  if (!active.contains({trial_nodes[id].load.arrival_max_ns, id})) {
                    continue;
                  }
                  auto leg = reach.leg(trial_nodes[id].load, trial_nodes[id].height);
                  if (beyond_one_hop(leg)) {
                    isolated.push_back(id);
                    source_legs.emplace(id, std::move(leg));
                  }
                }
              }
              const auto before_hops = trial_nodes.size();
              advanceIsolatedCandidates(effective_input, *timing, routing, placement, reach, active, trial_nodes, isolated, source_legs, false, true,
                                        state.cache.get());
              if (zeno_rounds++ == 0U) {
                first_zeno_round = ascent_rounds + 1U;
              }
              max_zeno_hops = std::max(max_zeno_hops, trial_nodes.size() - before_hops);
            }
            return true;
          }
        }
        return advanceDirectedFrontier(effective_input, *timing, routing, placement, level, active, trial_nodes, cohorts.deferred_built, false, budget,
                                       state.cache.get());
      };
      // Preserve the arrival-tier fallback for input branches with a downstream
      // offset. Stage delay differences created by this build are priced locally.
      auto cohorts = levelCohorts(active, trial_nodes, effective_input.source.polarity, timing->stageDelay(), structural_offset, true);
      const bool deferred_built = cohorts.deferred_built;
      const bool deferred_existing = cohorts.deferred_existing;
      bool advanced = try_ascend(std::move(cohorts));
      if (!advanced && deferred_built) {
        advanced = try_ascend(levelCohorts(active, trial_nodes, effective_input.source.polarity, timing->stageDelay(), false, true));
      }
      if (!advanced && deferred_existing) {
        advanced = try_ascend(levelCohorts(active, trial_nodes, effective_input.source.polarity, timing->stageDelay(), false, false));
      }
      if (!advanced) {
        break;
      }
      ++ascent_rounds;
      frontiers += "->" + std::to_string(active.size());
    }
    const auto ascent_s = std::chrono::duration<double>(std::chrono::steady_clock::now() - ascent_started - state.closure_time).count();
    CTSLOG.info(Loc::current(), "Clock cluster ascent: root=", effective_input.root_net->get_name(),
                ", closure_s=", std::chrono::duration<double>(state.closure_time).count(), ", ascent_s=", ascent_s, ", zeno_rounds=", zeno_rounds,
                ", max_zeno_hops=", max_zeno_hops);
    selectBestClosure(state, effective_input.target_skew_ns);
    if (!state.best) {
      stalled = std::move(active);
    }
  };

  std::optional<AscentTrial> local_pull;
  if (compare_pull_budgets) {
    local_pull.emplace(AscentTrial{.nodes = nodes});
    trial_ascent(*local_pull, frontier, TrunkPullBudget::kLoadSpan);
  }
  AscentTrial full_pull{.nodes = std::move(nodes)};
  if (local_pull && local_pull->closure.cache) {
    full_pull.closure.cache = std::move(local_pull->closure.cache);
    ResetRootClosureFrontier(*full_pull.closure.cache);
  }
  trial_ascent(full_pull, std::move(frontier), TrunkPullBudget::kFullReach);
  full_pull.closure.cache.reset();
  // Compare complete, jointly routed closures. A reach estimate for
  // individual branches cannot tell which placement shares the port wire.
  const bool keep_local
      = local_pull && local_pull->closure.best
        && (!full_pull.closure.best || BetterClosure(*local_pull->closure.best, *full_pull.closure.best, effective_input.target_skew_ns, true));
  auto& winner = keep_local ? *local_pull : full_pull;
  LoadGroup stalled_roots;
  if (!winner.closure.best && effective_input.report_failure) {
    stalled_roots.reserve(winner.stalled.size());
    for (const auto& [arrival, id] : winner.stalled) {
      stalled_roots.push_back(id);
    }
    // Preserve the normal selection order. Only extend the search when
    // ascent and ordinary source closure produced no legal candidate.
    winner.closure.best = RecoverSourceClosure(effective_input, routing, placement, *timing, winner.nodes, stalled_roots);
    winner.closure.best_before = winner.nodes.size();
  }
  work.nearest_queries += full_pull.work.nearest_queries;
  work.candidates_scored += full_pull.work.candidates_scored;
  if (local_pull) {
    work.nearest_queries += local_pull->work.nearest_queries;
    work.candidates_scored += local_pull->work.candidates_scored;
  }
  CTSLOG.info(Loc::current(), "UnifiedCluster frontiers: root=", effective_input.root_net->get_name(), ", frontiers=", winner.frontiers,
              ", trunk_pull=", keep_local ? "load_span" : "full_reach", ", priced_frontiers=", winner.closure.priced_frontiers,
              ", pruned_frontiers=", winner.closure.pruned_frontiers);
  const auto& rejections = winner.closure.direct_rejections;
  CTSLOG.info(Loc::current(), "UnifiedCluster direct closure rejections: root=", effective_input.root_net->get_name(), ", fanout=", rejections.fanout,
              ", polarity=", rejections.polarity, ", route=", rejections.route, ", cap=", rejections.cap, ", driver_model=", rejections.driver_model,
              ", driver_slew=", rejections.driver_slew, ", child_slew=", rejections.child_slew);
  if (winner.closure.best) {
    pulls += winner.pulls;
    auto result = materializeBestClosure(effective_input, routing, placement, *timing, winner.nodes, winner.closure, work, metrics, pulls);
    if (metrics != nullptr) {
      metrics->ascent_rounds = winner.ascent_rounds;
      metrics->first_zeno_round = winner.first_zeno_round;
      metrics->max_zeno_hops = winner.max_zeno_hops;
    }
    return result;
  }
  const auto stalled_loads = stalled_roots | std::views::transform([&](auto id) -> const ClockLoad& { return winner.nodes[id].load; });
  return buildFailure(effective_input, "no polarity-compatible, DRV-legal FLUTE clock tree could be closed", stalled_loads, &placement, rejections);
}

}  // namespace icts::clustering

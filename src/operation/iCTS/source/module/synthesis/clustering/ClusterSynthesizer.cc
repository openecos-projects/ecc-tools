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
#include <bit>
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
#include <string>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#include "ClusterTree.hh"
#include "FastSTAClockNetParasitic.hh"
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
  kRadialSlack,
  kRadialDeficit,
  kLoadSpan,
  kIntermediateReach,
  kDepthCompression,
  kPromotedReach,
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
  FrontierReach(const ClusterSynthInput& input, const StageTimingModel& timing, const RouteEstimator& routing, double length_bound_um,
                std::optional<RadialPullCoverage> radial = std::nullopt, bool price_source_exposure = false)
      : _input(input),
        _timing(timing),
        _routing(routing),
        _through_um(RepeaterReachUm(timing, routing, input.max_slew_ns, length_bound_um)),
        _radial(radial),
        _price_source_exposure(price_source_exposure)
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
    const double cap = std::max(_input.source.full_track_cap_limit_pf ? route->physical_load_pf : route->fullTrackLoadPf(), route->timing_load_pf);
    const double limit = LoadConstrainedCap(_input.source.cap_limit_pf, _input.source.electrical.cap_forced, std::span(&load, 1U));
    const auto deficit_for = [&](double demand, double budget) {
      if (demand <= budget) {
        return 0.0;
      }
      return demand > load.pin_cap_pf ? length * std::min(1.0, (demand - budget) / (demand - load.pin_cap_pf)) : length;
    };
    double deficit = deficit_for(cap, limit);
    bool requires_repeater = cap > limit;
    if (_price_source_exposure && load.kind == LoadKind::kBuiltBuffer) {
      const double full_limit = LoadConstrainedCap(_input.source.full_track_cap_limit_pf.value_or(_input.source.cap_limit_pf),
                                                   _input.source.electrical.cap_forced, std::span(&load, 1U));
      const double projected = RouteEstimator::projectedDriverLoadPf(*route, full_limit, true, false, true);
      deficit = std::max(deficit, deficit_for(projected, full_limit));
      requires_repeater |= projected > full_limit;
    }
    const double hop = RepeaterReachUm(_timing, _routing, _input.max_slew_ns, length, load);
    if (!requires_repeater) {
      return {length, hop, {height, 0.0}, static_cast<double>(height)};
    }
    if (hop <= 0.0 || _through_um <= 0.0) {
      return {length, hop, {std::numeric_limits<std::size_t>::max(), deficit}, std::numeric_limits<double>::infinity()};
    }
    const auto stages = 1U + static_cast<std::size_t>(std::ceil(std::max(0.0, deficit - hop) / _through_um));
    const double pressure = static_cast<double>(height) + (deficit <= hop ? deficit / hop : 1.0 + (deficit - hop) / _through_um);
    return {length, hop, {height + stages, deficit}, pressure};
  }

  auto uncoveredUm(const SourceLeg& leg, std::size_t available_hops) const -> double
  {
    const double covered = available_hops == 0U ? 0.0 : leg.hop_um + (available_hops - 1U) * _through_um;
    return std::max(0.0, leg.cost.second - covered);
  }

  auto radialDeficitUm(const SourceLeg& leg, std::size_t height, std::size_t frontier_max_stages) const -> double
  {
    if (_radial) {
      const auto remaining = _radial->depth > height ? _radial->depth - height : 0U;
      return std::max(0.0, leg.length_um - (_radial->source_um + remaining * _radial->stage_um));
    }
    const auto remaining = frontier_max_stages > height ? frontier_max_stages - height - 1U : 0U;
    return uncoveredUm(leg, remaining);
  }

 private:
  const ClusterSynthInput& _input;
  const StageTimingModel& _timing;
  const RouteEstimator& _routing;
  double _through_um;
  std::optional<RadialPullCoverage> _radial;
  bool _price_source_exposure;
};

auto fanoutDepth(const ClusterSynthInput& input, std::size_t loads) -> std::size_t
{
  // First D with source_fanout * stage_fanout^D >= loads. Construction
  // rejects an impossible unary tree before enumerating its frontiers.
  std::size_t depth = 0U;
  while (loads > EffectiveRootMaxFanout(input)) {
    loads = 1U + (loads - 1U) / input.max_fanout;
    ++depth;
  }
  return depth;
}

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
                           TrunkPullBudget budget, std::optional<ArrivalWindow> frontier_window = std::nullopt) -> std::optional<DriverChoice>
{
  if (std::ranges::all_of(loads, [](const auto& load) { return load.kind == LoadKind::kSinkFF || load.kind == LoadKind::kSinkMacro; })) {
    return std::nullopt;
  }
  const auto initial_leg = reach.leg(current.load, height);
  auto in_box = placement.pullTrunkWithinLoads(current, loads, input.target_skew_ns);
  const bool depth_limited = budget == TrunkPullBudget::kDepthCompression || initial_leg.cost.first >= frontier_max_stages;
  if (budget != TrunkPullBudget::kRadialDeficit && !depth_limited && (!input.source.default_port_cap_budget || budget != TrunkPullBudget::kIntermediateReach)) {
    return in_box;
  }
  const auto& start = in_box ? *in_box : current;
  const auto start_leg = in_box ? reach.leg(start.load, height) : initial_leg;
  if (budget == TrunkPullBudget::kRadialDeficit) {
    const double deficit_dbu = reach.radialDeficitUm(start_leg, height, frontier_max_stages) * routing.rc().dbu_per_um;
    if ((loads.size() < 2U && !placement.pricesPromotedPartitions()) || !(deficit_dbu > 0.0) || !std::isfinite(start_leg.length_um)) {
      return in_box;
    }
    if (auto moved = placement.pullTrunkTowardSource(start, loads, input.target_skew_ns, input.minimum_route_pitch_dbu,
                                                     DriverPlacement::TrunkPull::kRadialDeficit, deficit_dbu)) {
      return moved;
    }
    return in_box;
  }
  const auto closes_leg = [&](const SourceLeg& leg) { return leg.cost.first < frontier_max_stages || leg.cost.second == 0.0; };
  if (start_leg.cost.second == 0.0 || !std::isfinite(start_leg.length_um) || (!input.source.default_port_cap_budget && closes_leg(start_leg))) {
    return in_box;
  }
  const auto objective
      = input.source.default_port_cap_budget && depth_limited ? DriverPlacement::TrunkPull::kRecoverDepth : DriverPlacement::TrunkPull::kWireNeutral;
  const bool intermediate_pull = !depth_limited;
  std::optional<ArrivalWindow> arrival_window;
  if (intermediate_pull) {
    arrival_window = frontier_window.value_or(ArrivalWindow{start.load.arrival_min_ns, start.load.arrival_max_ns});
  }
  const double dbu = routing.rc().dbu_per_um;
  const double cell_span = CellSpanDbu(start.placement.geometry);
  const double placement_step = std::max(input.minimum_route_pitch_dbu, cell_span);
  const double source_length_dbu = start_leg.length_um * dbu + cell_span;
  const bool extends_trunk = objective == DriverPlacement::TrunkPull::kRecoverDepth;
  const bool bounds_pull = extends_trunk || routing.hasPinAccessObstructions();
  double pull_dbu = source_length_dbu;
  if (bounds_pull && budget != TrunkPullBudget::kPromotedReach) {
    const auto available_hops = frontier_max_stages > height ? frontier_max_stages - height - 1U : 0U;
    const double deficit_dbu = reach.uncoveredUm(start_leg, available_hops) * dbu;
    // Bound displacement around macro access corridors even when the move
    // can trade wire between adjacent levels. A solitary receiver offers
    // no shared wire over which to amortize an exterior extension.
    if (!(deficit_dbu > 0.0) || (extends_trunk && loads.size() == 1U)) {
      return in_box;
    }
    pull_dbu = deficit_dbu + placement_step;
    if (budget == TrunkPullBudget::kLoadSpan) {
      const auto bounds = LoadBounds(loads);
      pull_dbu = std::min(pull_dbu, ManhattanDbu(bounds.get_lower_left(), bounds.get_upper_right()) + placement_step);
    }
  }
  auto pulled = placement.pullTrunkTowardSource(start, loads, input.target_skew_ns, input.minimum_route_pitch_dbu, objective,
                                                bounds_pull ? pull_dbu : std::numeric_limits<double>::max(), arrival_window);
  if (!pulled) {
    return in_box;
  }
  // A limiting trunk needs reach for its next shared parent as well as its
  // own source leg. Keep that margin when recovering depth.
  if (intermediate_pull || objective == DriverPlacement::TrunkPull::kRecoverDepth || !closes_leg(reach.leg(pulled->load, height))) {
    return pulled;
  }
  // Once the trunk is below the limiting depth, retain the first legal step.
  double low = 0.0;
  double high = pull_dbu;
  while (high - low > placement_step) {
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
                               std::size_t id, const FrontierReach& reach, std::size_t frontier_max_stages, TrunkPullBudget budget,
                               std::optional<ArrivalWindow> frontier_window = std::nullopt) -> void
{
  auto& node = nodes[id];
  if (!node.driver || node.children.empty()
      || (node.children.size() == 1U && !(budget == TrunkPullBudget::kRadialDeficit && placement.pricesPromotedPartitions()))) {
    return;
  }
  std::vector<ClockLoad> loads;
  loads.reserve(node.children.size());
  for (const auto child : node.children) {
    loads.push_back(nodes[child].load);
  }
  auto pulled = pullTrunkTowardSource(input, routing, placement, reach, frontier_max_stages, *node.driver, loads, node.height, budget, frontier_window);
  if (pulled) {
    node.load = pulled->load;
    node.driver = std::move(*pulled);
  }
}

auto ascend(const ClusterSynthInput& input, const StageTimingModel& timing, const RouteEstimator& routing, const DriverPlacement& placement,
            const TreeLevel& level, ArrivalFrontier& frontier, std::vector<ClusterNode>& nodes, DriverAnchorPullStats& pulls, TrunkPullBudget budget,
            std::optional<RadialPullCoverage> radial = std::nullopt) -> bool
{
  const bool trunk_level = std::ranges::any_of(frontier, [&](const auto& entry) {
    const auto kind = nodes[entry.second].load.kind;
    return kind == LoadKind::kBuiltBuffer || kind == LoadKind::kExistingClockBranch;
  });
  const FrontierReach reach(input, timing, routing, trunk_level ? frontierLengthBound(placement, frontier, nodes) : 0.0, radial,
                            placement.pricesPromotedPartitions());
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
  std::optional<ArrivalWindow> frontier_window;
  if (budget == TrunkPullBudget::kIntermediateReach) {
    frontier_window = {std::numeric_limits<double>::infinity(), -std::numeric_limits<double>::infinity()};
    const auto include = [&](std::size_t id) {
      const auto& load = nodes[id].load;
      frontier_window->min_ns = std::min(frontier_window->min_ns, load.arrival_min_ns);
      frontier_window->max_ns = std::max(frontier_window->max_ns, load.arrival_max_ns);
    };
    for (const auto id : hubs) {
      include(id);
    }
    for (const auto& [arrival, id] : frontier) {
      include(id);
    }
  }
#pragma omp parallel for schedule(static) num_threads(workers) if (!omp_in_parallel() && workers > 1 && hubs.size() >= 32U)
  for (std::ptrdiff_t index = 0; index < std::ssize(hubs); ++index) {
    try {
      pullTrunkNodeTowardSource(input, routing, placement, nodes, hubs[index], reach, frontier_max_stages, budget, frontier_window);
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

namespace bg = boost::geometry;
namespace bgi = boost::geometry::index;

using FrontierSpatialPoint = bg::model::point<double, 2U, bg::cs::cartesian>;
using FrontierSpatialValue = std::pair<FrontierSpatialPoint, std::size_t>;
using FrontierSpatialTree = bgi::rtree<FrontierSpatialValue, bgi::quadratic<16U, 4U>>;

auto frontierPolarityIndex(Polarity polarity) -> std::size_t
{
  return polarity == Polarity::kInverted ? 1U : 0U;
}

auto spatialPoint(const Point<int>& point) -> FrontierSpatialPoint
{
  return {static_cast<double>(point.get_x()), static_cast<double>(point.get_y())};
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
  // Trunk placement can legally fall back to characterized hard limits.
  // Prune only by the physical cap lower bound before fully pricing a merge.
  const double trunk_wire_bound = min_full_track_cap_per_um > 0.0 ? (max_hard_cap / min_full_track_cap_per_um) * dbu : wire_bound;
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
  const bool large_frontier = ids.size() > 64U;
  const auto parallel_placement = placement.withoutCertificationReuse();
  const auto& price_placement = large_frontier ? parallel_placement : placement;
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
    if (auto driver = price_placement.selectMerge(loads, input.source.polarity)) {
      if (auto pulled = pullTrunkTowardSource(input, routing, price_placement, reach, frontier_max_stages, *driver, loads, height + 1U, budget)) {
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
  if (!large_frontier) {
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
  } else {
    // On large frontiers where the wire-cap bound spans most of the die,
    // exhaustive O(N^2) pair pricing and dense Edmonds matching blow up
    // runtime without improving local trunk pairings. Restrict candidate
    // edges to spatial K-nearest same-polarity neighbors and price in parallel.
    std::array<FrontierSpatialTree, 2U> spatial;
    for (std::size_t i = 0U; i < ids.size(); ++i) {
      const auto pol = frontierPolarityIndex(nodes[ids[i]].load.polarity);
      spatial[pol].insert({spatialPoint(point(i)), i});
    }
    const std::size_t k_neighbors = std::clamp<std::size_t>(input.max_fanout, 16U, 24U);
    std::vector<std::pair<std::size_t, std::size_t>> candidate_pairs;
    candidate_pairs.reserve(ids.size() * k_neighbors);
    std::vector<FrontierSpatialValue> nearest;
    nearest.reserve(k_neighbors + 1U);
    for (std::size_t i = 0U; i < ids.size(); ++i) {
      const auto& a = nodes[ids[i]].load;
      const auto& tree = spatial[frontierPolarityIndex(a.polarity)];
      nearest.clear();
      tree.query(bgi::nearest(spatialPoint(point(i)), std::min(tree.size(), k_neighbors + 1U)), std::back_inserter(nearest));
      for (const auto& entry : nearest) {
        const auto j = entry.second;
        if (j == i) {
          continue;
        }
        const auto& b = nodes[ids[j]].load;
        const double pair_bound = (a.kind == LoadKind::kBuiltBuffer || b.kind == LoadKind::kBuiltBuffer) ? trunk_wire_bound : wire_bound;
        if (ManhattanDbu(point(i), point(j)) > pair_bound || (early_only && std::abs(a.arrival_max_ns - b.arrival_max_ns) >= timing.stageDelay())) {
          continue;
        }
        candidate_pairs.emplace_back(std::min(i, j), std::max(i, j));
      }
    }
    std::ranges::sort(candidate_pairs);
    candidate_pairs.erase(std::ranges::unique(candidate_pairs).begin(), candidate_pairs.end());
    std::vector<std::optional<FrontierMerge>> priced_edges(candidate_pairs.size());
    std::vector<std::exception_ptr> errors(candidate_pairs.size());
    const auto workers = static_cast<int>(Wrapper::queryParallelWorkerCount());
#pragma omp parallel for schedule(dynamic, 16) num_threads(workers) if (!omp_in_parallel() && workers > 1 && candidate_pairs.size() >= 64U)
    for (std::ptrdiff_t idx = 0; idx < std::ssize(candidate_pairs); ++idx) {
      try {
        const auto [first, second] = candidate_pairs[static_cast<std::size_t>(idx)];
        priced_edges[static_cast<std::size_t>(idx)] = price({first, second});
      } catch (...) {
        errors[static_cast<std::size_t>(idx)] = std::current_exception();
      }
    }
    for (std::size_t idx = 0U; idx < candidate_pairs.size(); ++idx) {
      if (errors[idx]) {
        std::rethrow_exception(errors[idx]);
      }
      if (priced_edges[idx]) {
        edges.push_back({candidate_pairs[idx].first, candidate_pairs[idx].second, std::move(*priced_edges[idx])});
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
  std::ranges::stable_sort(groups, std::greater{}, [&](const auto& group) {
    return std::ranges::max(group.cluster.members | std::views::transform([&](auto member) { return legs[member].cost; }));
  });
  const auto aggregate_cost = [](const FrontierMerge& merge) {
    const auto& driver = *merge.cluster.driver;
    return std::tuple{merge.cost.first, driver.master->driver.liberty.area_um2 / static_cast<double>(merge.cluster.members.size()), merge.cost.second,
                      driver.load.arrival_max_ns, driver.route.wirelength_um};
  };
  const auto group_anchor = [&](const FrontierMerge& group) -> Point<int> {
    if (group.cluster.driver) {
      return group.cluster.driver->output;
    }
    return point(group.cluster.members.front());
  };
  constexpr std::size_t max_large_group_peers = 16U;
  const auto workers = static_cast<int>(Wrapper::queryParallelWorkerCount());
  for (std::size_t i = 0U; i < groups.size(); ++i) {
    auto& group = groups[i];
    if (!group.cluster.driver || group.cluster.members.empty()) {
      continue;
    }
    while (group.cluster.members.size() < input.max_fanout) {
      std::optional<FrontierMerge> best;
      std::size_t joined = 0U;
      if (large_frontier) {
        std::vector<std::pair<double, std::size_t>> peer_candidates;
        const auto anchor_i = group_anchor(group);
        LoadGroup probe_members;
        for (std::size_t j = 0U; j < groups.size(); ++j) {
          const auto& other = groups[j];
          if (j == i || other.cluster.members.empty() || group.cluster.members.size() + other.cluster.members.size() > input.max_fanout
              || nodes[ids[group.cluster.members.front()]].load.polarity != nodes[ids[other.cluster.members.front()]].load.polarity
              || ManhattanDbu(point(group.cluster.members.front()), point(other.cluster.members.front())) > scan_bound) {
            continue;
          }
          probe_members = group.cluster.members;
          probe_members.insert(probe_members.end(), other.cluster.members.begin(), other.cluster.members.end());
          if (!fits_cap_lower_bound(probe_members)) {
            continue;
          }
          peer_candidates.emplace_back(ManhattanDbu(anchor_i, group_anchor(other)), j);
        }
        if (peer_candidates.size() > max_large_group_peers) {
          std::nth_element(peer_candidates.begin(), peer_candidates.begin() + static_cast<std::ptrdiff_t>(max_large_group_peers), peer_candidates.end());
          peer_candidates.resize(max_large_group_peers);
          std::ranges::sort(peer_candidates, {}, [](const auto& entry) -> std::size_t { return entry.second; });
        }
        std::vector<std::optional<FrontierMerge>> priced_peers(peer_candidates.size());
        std::vector<std::exception_ptr> peer_errors(peer_candidates.size());
#pragma omp parallel for schedule(static) num_threads(workers) if (!omp_in_parallel() && workers > 1 && peer_candidates.size() >= 4U)
        for (std::ptrdiff_t idx = 0; idx < std::ssize(peer_candidates); ++idx) {
          try {
            const auto j = peer_candidates[static_cast<std::size_t>(idx)].second;
            auto members = group.cluster.members;
            members.insert(members.end(), groups[j].cluster.members.begin(), groups[j].cluster.members.end());
            priced_peers[static_cast<std::size_t>(idx)] = price(std::move(members));
          } catch (...) {
            peer_errors[static_cast<std::size_t>(idx)] = std::current_exception();
          }
        }
        for (std::size_t idx = 0U; idx < peer_candidates.size(); ++idx) {
          if (peer_errors[idx]) {
            std::rethrow_exception(peer_errors[idx]);
          }
          const auto j = peer_candidates[idx].second;
          auto& merged = priced_peers[idx];
          if (merged && merged->cost.first <= std::max({frontier_max_stages, group.cost.first, groups[j].cost.first})
              && (!best || aggregate_cost(*merged) < aggregate_cost(*best))) {
            best = std::move(merged);
            joined = j;
          }
        }
      } else {
        for (std::size_t j = 0U; j < groups.size(); ++j) {
          const auto& other = groups[j];
          if (j == i || other.cluster.members.empty() || group.cluster.members.size() + other.cluster.members.size() > input.max_fanout
              || nodes[ids[group.cluster.members.front()]].load.polarity != nodes[ids[other.cluster.members.front()]].load.polarity
              || ManhattanDbu(point(group.cluster.members.front()), point(other.cluster.members.front())) > scan_bound) {
            continue;
          }
          auto members = group.cluster.members;
          members.insert(members.end(), other.cluster.members.begin(), other.cluster.members.end());
          if (auto merged = price(std::move(members)); merged && merged->cost.first <= std::max({frontier_max_stages, group.cost.first, other.cost.first})
                                                       && (!best || aggregate_cost(*merged) < aggregate_cost(*best))) {
            best = std::move(merged);
            joined = j;
          }
        }
      }
      if (!best) {
        break;
      }
      group = std::move(*best);
      groups[joined] = {};
    }
  }
  std::erase_if(groups, [](const auto& group) -> bool { return !group.cluster.driver || group.cluster.members.empty(); });
  LoadGroup dissolve_order(groups.size());
  std::iota(dissolve_order.begin(), dissolve_order.end(), std::size_t{0});
  std::ranges::stable_sort(dissolve_order, {}, [&](auto index) -> std::size_t { return groups[index].cluster.members.size(); });
  constexpr std::size_t max_large_dissolve_peers = 12U;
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
      if (large_frontier) {
        std::vector<std::pair<double, std::size_t>> peer_candidates;
        const auto member_pt = point(member);
        LoadGroup probe_joined;
        for (std::size_t peer = 0U; peer < groups.size(); ++peer) {
          const auto& group = replacements[peer] ? *replacements[peer] : groups[peer];
          if (peer == index || group.cluster.members.empty() || group.cluster.members.size() == input.max_fanout
              || nodes[ids[member]].load.polarity != nodes[ids[group.cluster.members.front()]].load.polarity
              || ManhattanDbu(member_pt, point(group.cluster.members.front())) > scan_bound) {
            continue;
          }
          probe_joined = group.cluster.members;
          probe_joined.push_back(member);
          if (!fits_cap_lower_bound(probe_joined)) {
            continue;
          }
          peer_candidates.emplace_back(ManhattanDbu(member_pt, group_anchor(group)), peer);
        }
        if (peer_candidates.size() > max_large_dissolve_peers) {
          std::nth_element(peer_candidates.begin(), peer_candidates.begin() + static_cast<std::ptrdiff_t>(max_large_dissolve_peers), peer_candidates.end());
          peer_candidates.resize(max_large_dissolve_peers);
          std::ranges::sort(peer_candidates, {}, [](const auto& entry) -> std::size_t { return entry.second; });
        }
        std::vector<std::optional<FrontierMerge>> priced_peers(peer_candidates.size());
        std::vector<std::exception_ptr> peer_errors(peer_candidates.size());
#pragma omp parallel for schedule(static) num_threads(workers) if (!omp_in_parallel() && workers > 1 && peer_candidates.size() >= 4U)
        for (std::ptrdiff_t idx = 0; idx < std::ssize(peer_candidates); ++idx) {
          try {
            const auto peer = peer_candidates[static_cast<std::size_t>(idx)].second;
            const auto& group = replacements[peer] ? *replacements[peer] : groups[peer];
            auto joined = group.cluster.members;
            joined.push_back(member);
            priced_peers[static_cast<std::size_t>(idx)] = price(std::move(joined));
          } catch (...) {
            peer_errors[static_cast<std::size_t>(idx)] = std::current_exception();
          }
        }
        for (std::size_t idx = 0U; idx < peer_candidates.size(); ++idx) {
          if (peer_errors[idx]) {
            std::rethrow_exception(peer_errors[idx]);
          }
          const auto peer = peer_candidates[idx].second;
          const auto& group = replacements[peer] ? *replacements[peer] : groups[peer];
          auto& merged = priced_peers[idx];
          if (merged && merged->cost.first <= std::max({frontier_max_stages, donor.cost.first, group.cost.first}) && (!best || merged->cost < best->cost)) {
            receiver = peer;
            best = std::move(merged);
          }
        }
      } else {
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

struct FrontierSpatialIndexes
{
  std::array<FrontierSpatialTree, 2U> all;
  std::array<FrontierSpatialTree, 2U> outside_candidates;
};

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
                               const std::unordered_map<std::size_t, SourceLeg>& source_legs, bool early_only, bool has_far, RootClosureCache* cache,
                               std::size_t* guided_hops = nullptr) -> bool
{
  if (candidates.empty()) {
    return false;
  }
  const auto indexes = buildFrontierSpatialIndexes(frontier, candidates, nodes);
  const bool prefer_shared_trunks = guided_hops != nullptr;
  struct HopProposal
  {
    std::size_t id = 0U;
    std::optional<DriverChoice> hop;
    std::exception_ptr error;
    bool toward_peer = false;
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
    if (!hop || early_only || prefer_shared_trunks) {
      const auto polarity = frontierPolarityIndex(load.polarity);
      const auto& peer_index = hop && early_only ? indexes.outside_candidates[polarity] : indexes.all[polarity];
      const auto peer_id = nearestFrontierPeer(peer_index, load.access_geom.point, id, routing, nodes);
      if (peer_id) {
        const auto& other = nodes[*peer_id].load;
        const auto junction = RectilinearJunction(input.source.point, load.access_geom.point, other.access_geom.point);
        const double dbu = routing.rc().dbu_per_um;
        const bool shares_long_trunk = prefer_shared_trunks && ManhattanDbu(input.source.point, junction) > leg.hop_um * dbu;
        auto step
            = !hop || early_only || shares_long_trunk ? AdvanceIsolatedLoad(input, routing, placement, timing, load, junction, false, {}, cache) : std::nullopt;
        if (step && hop && shares_long_trunk && progresses(*step) && step->route.wirelength_um >= hop->route.wirelength_um - input.minimum_route_pitch_dbu / dbu
            && ManhattanDbu(step->load.access_geom.point, other.access_geom.point) < ManhattanDbu(hop->load.access_geom.point, other.access_geom.point)) {
          // Use a full legal hop toward a common junction when it brings the
          // two tails together faster than independent source-directed hops.
          hop = std::move(step);
          step.reset();
          proposal.toward_peer = true;
        }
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
    if (proposal.toward_peer) {
      ++*guided_hops;
    }
    advanced = true;
  }
  return advanced;
}

auto advanceDirectedFrontier(const ClusterSynthInput& input, const StageTimingModel& timing, const RouteEstimator& routing, const DriverPlacement& placement,
                             const TreeLevel& level, ArrivalFrontier& frontier, std::vector<ClusterNode>& nodes, bool early_only, bool compare_regular,
                             TrunkPullBudget budget, RootClosureCache* cache = nullptr, std::optional<RadialPullCoverage> radial = std::nullopt) -> bool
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
  const FrontierReach reach(input, timing, routing, frontierLengthBound(placement, frontier, nodes), radial, placement.pricesPromotedPartitions());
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
      // When a single ascent fits the source fanout, compare the local
      // stages the two alternatives actually build. Preserved arcs below
      // this boundary are already priced in each load's arrival window.
      // Regional trunks still need their end-to-end height for handoff.
      const auto local_height = [&](const auto& self, std::size_t id) -> std::size_t {
        const auto& node = nodes[id];
        if (!node.driver) {
          return 0U;
        }
        std::size_t height = 0U;
        for (const auto child : node.children) {
          height = std::max(height, self(self, child));
        }
        return height + 1U;
      };
      const auto score = [&](const ArrivalFrontier& candidate, bool local) {
        // At depth H, only the branches already H levels deep must
        // terminate directly at the source. Shorter branches may still
        // share intermediate drivers. Charging the complete frontier as
        // mandatory direct load overprices mixed-height trees.
        std::vector<ClockLoad> roots;
        roots.reserve(candidate.size());
        std::size_t stages = 0U;
        std::size_t height = 0U;
        std::vector<double> pressures;
        for (const auto& [arrival, id] : candidate) {
          const auto branch_height = local ? local_height(local_height, id) : nodes[id].height;
          if (branch_height > height) {
            height = branch_height;
            if (!local) {
              roots.clear();
            }
          }
          // A proposed one-step closure has to fit the pins of every arm.
          if (local || branch_height == height) {
            roots.push_back(nodes[id].load);
          }
          const auto leg = reach.leg(nodes[id].load, branch_height);
          stages = std::max(stages, leg.cost.first);
          if (input.source.default_port_cap_budget && !early_only) {
            pressures.push_back(leg.stage_pressure);
          }
        }
        std::ranges::sort(pressures, std::greater{});
        const auto route = roots.size() <= EffectiveRootMaxFanout(input) ? routing.measure(input.source.point, roots, input.source.pin_layers) : std::nullopt;
        const auto limit = LoadConstrainedCap(input.source.cap_limit_pf, input.source.electrical.cap_forced, roots);
        const auto cap = route ? std::max(input.source.full_track_cap_limit_pf ? route->physical_load_pf : route->fullTrackLoadPf(), route->timing_load_pf)
                               : std::numeric_limits<double>::infinity();
        const bool needs_level = cap > limit || std::ranges::any_of(roots, [&](const auto& root) { return root.polarity != input.source.polarity; });
        const auto depth = std::max({stages, height + static_cast<std::size_t>(needs_level), fanoutDepth(input, candidate.size())});
        return std::tuple{depth, std::move(pressures), candidate.size()};
      };
      const auto directed_end = nodes.size();
      auto regular_frontier = frontier;
      DriverAnchorPullStats trial_pulls;
      // Price the regular frontier with the same absorption and placement it
      // receives when selected. Trial ascent copies nodes it needs to move.
      if (ascend(input, timing, routing, placement, level, regular_frontier, nodes, trial_pulls, budget, radial)) {
        const bool local = !placement.needsLongTrunk() && std::min(regular_frontier.size(), directed_frontier.size()) <= EffectiveRootMaxFanout(input)
                           && std::ranges::any_of(input.loads, [](const ClockLoad& load) { return load.downstream_depth != 0U; });
        const auto regular_score = score(regular_frontier, local);
        const auto directed_score = score(directed_frontier, local);
        const auto& [regular_stages, regular_pressure, regular_roots] = regular_score;
        const auto& [directed_stages, directed_pressure, directed_roots] = directed_score;
        CTSLOG.info(Loc::current(), "UnifiedCluster ascent comparison: root=", input.root_net->get_name(), ", frontier=", frontier.size(),
                    ", regular_stages=", regular_stages, ", regular_roots=", regular_roots, ", directed_stages=", directed_stages,
                    ", directed_roots=", directed_roots, ", local_stages=", local);
        // On large frontiers, do not let directed merging inflate the next
        // frontier root count at the exact same projected stage count merely
        // due to a minor stage-pressure tie-break.
        if (regular_score <= directed_score || (frontier.size() > 64U && regular_stages == directed_stages && directed_roots > regular_roots)) {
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

auto shareSparseFrontier(const ClusterSynthInput& input, const StageTimingModel& timing, const RouteEstimator& routing, const DriverPlacement& placement,
                         ArrivalFrontier& frontier, std::vector<ClusterNode>& nodes, RootClosureCache* cache) -> bool
{
  if (frontier.size() < 2U || frontier.size() > 2U * EffectiveRootMaxFanout(input)) {
    return false;
  }
  LoadGroup roots;
  roots.reserve(frontier.size());
  for (const auto& [arrival, id] : frontier) {
    roots.push_back(id);
  }
  if (!JoinSparseTrunkCorridors(input, routing, placement, timing, nodes, roots, cache)) {
    return false;
  }
  CTSLOG.info(Loc::current(), "UnifiedCluster shared sparse trunk: root=", input.root_net->get_name(), ", previous_roots=", frontier.size(),
              ", shared_roots=", roots.size());
  frontier.clear();
  for (const auto id : roots) {
    frontier.emplace(nodes[id].load.arrival_max_ns, id);
  }
  return true;
}

struct TrunkReach
{
  double source_um;
  double stage_um;
};

auto trunkReach(const ClusterSynthInput& input, const RouteEstimator& routing, const StageTimingModel& timing, double span_um) -> TrunkReach
{
  const auto& rc = routing.rc();
  const double cap_rate = routing.minWireCapPerUm();
  const auto cap_reach = [&](double cap) { return cap_rate > 0.0 ? std::min(span_um, cap / cap_rate) : span_um; };
  const double source_cap_reach = cap_reach(input.source.cap_limit_pf);
  const auto& source = input.source;
  const auto* cell = source.liberty ? &*source.liberty : nullptr;
  const double source_limit
      = cell ? std::min(input.max_slew_ns, UsableElectricalLimit(cell->output_slew_limit_ns).value_or(input.max_slew_ns)) : input.max_slew_ns;
  double source_um = 0.0;
  double stage_cap = 0.0;
  double cell_span = 0.0;
  for (const auto& master : timing.masters()) {
    const auto& geometry = master.driver.geometry;
    stage_cap = std::max(stage_cap, master.hard_cap_pf);
    cell_span = std::max(cell_span, ManhattanDbu(geometry.input_offset_dbu, geometry.output_offset_dbu) / rc.dbu_per_um);
    if (source_um >= source_cap_reach) {
      continue;
    }
    // First leg: price the actual driving cell or port, never a
    // hypothetical repeater at the source. A receiver must satisfy both
    // the output constraint and its own transition limit after wire RC.
    const auto& receiver = master.driver;
    const double pin = receiver.liberty.input_cap_pf;
    const auto legal = [&](double length) {
      const double wire = length * rc.timing_capacitance_per_um_pf + rc.timing_capacitance_end_pf;
      const double load = pin + wire;
      if (load > source.cap_limit_pf || pin + length * rc.capacitance_per_um_pf + rc.capacitance_end_pf > source.cap_limit_pf) {
        return false;
      }
      const double elmore = length * rc.resistance_per_um_ohm * (pin + std::midpoint(0.0, wire)) * icts::kOhmPfToNs;
      for (const auto mode : {FastStaAnalysisKind::kLate, FastStaAnalysisKind::kEarly}) {
        const auto& slew = mode == FastStaAnalysisKind::kEarly && source.early_slew_ns ? *source.early_slew_ns : source.slew_ns;
        const auto drive = cell ? StageTimingModel::evaluateDriver(*cell, slew, load, mode) : std::optional<DriverTiming>{{.slew_ns = slew}};
        if (!drive || !drive->acceptsSlew(source.electrical.slew_ns, source_limit)) {
          return false;
        }
        const auto child = StageTimingModel::evaluateChild(*drive, elmore, &receiver.liberty);
        for (std::size_t edge = 0; edge < child.worst_slew_ns.size(); ++edge) {
          if (child.worst_slew_ns[edge] > receiver.input_limits.slew_ns[edge].value_or(master.safe_input_slew_ns)) {
            return false;
          }
        }
      }
      return true;
    };
    if (legal(source_cap_reach)) {
      source_um = source_cap_reach;
      continue;
    }
    double upper = source_cap_reach;
    while (upper - source_um > 1.0 / rc.dbu_per_um) {
      const double mid = std::midpoint(source_um, upper);
      if (legal(mid)) {
        source_um = mid;
      } else {
        upper = mid;
      }
    }
  }
  const auto hop = RepeaterReachUm(timing, routing, input.max_slew_ns, span_um);
  return {std::min(source_cap_reach, source_um), std::min(cap_reach(stage_cap), hop) + cell_span};
}

auto closureDepthLowerBound(const ClusterSynthInput& input, const RouteEstimator& routing, const StageTimingModel& timing) -> double
{
  const auto fanout_depth = fanoutDepth(input, input.loads.size());
  double length_lb = 0.0;
  for (const auto& load : input.loads) {
    length_lb = std::max(length_lb, ManhattanDbu(input.source.point, load.access_geom.point) / routing.rc().dbu_per_um);
  }
  const auto reach = trunkReach(input, routing, timing, length_lb);
  if (!(reach.stage_um > 0.0)) {
    return static_cast<double>(fanout_depth);
  }
  const double wire_depth = std::ceil(std::nextafter(std::max(0.0, length_lb - reach.source_um) / reach.stage_um, 0.0));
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

auto balancesDepth(const ClusterSynthMetrics& balanced, const ClusterSynthMetrics& mixed) -> bool
{
  const auto [shallow, deep] = std::ranges::minmax_element(balanced.depths);
  const auto [mixed_shallow, mixed_deep] = std::ranges::minmax_element(mixed.depths);
  return *deep == *mixed_deep && *shallow > *mixed_shallow && balanced.skewNs() < mixed.skewNs() && balanced.arrival_max_ns <= mixed.arrival_max_ns
         && balanced.routed_wirelength_um <= mixed.routed_wirelength_um
         && balanced.weighted_arrival_sum_ns * balanced.buffer_area_um2 <= mixed.weighted_arrival_sum_ns * mixed.buffer_area_um2;
}

auto betterFrontierClosure(const ClosedTree& candidate, const ClosedTree& incumbent, const ClosureSelectionState& state, double target_skew_ns,
                           double stage_delay_ns) -> bool
{
  const auto candidate_depth = std::ranges::max(candidate.metrics.depths);
  const auto incumbent_depth = std::ranges::max(incumbent.metrics.depths);
  if (state.price_driven_source) {
    return BetterDrivenSourceClosure(candidate, incumbent, target_skew_ns);
  }
  if ((state.prioritize_depth || state.balance_depth) && candidate_depth != incumbent_depth) {
    return candidate_depth < incumbent_depth;
  }
  if (state.price_source_headroom) {
    const auto key = [&](const ClosedTree& tree) {
      const auto& metrics = tree.metrics;
      return std::tuple{metrics.skewNs() > target_skew_ns + kClosureTolerance, metrics.source_full_track_load_pf, metrics.routed_wirelength_um,
                        metrics.arrival_max_ns, metrics.buffer_area_um2};
    };
    return key(candidate) < key(incumbent);
  }
  if (state.balance_depth && (balancesDepth(candidate.metrics, incumbent.metrics) || balancesDepth(incumbent.metrics, candidate.metrics))) {
    return balancesDepth(candidate.metrics, incumbent.metrics);
  }
  if (state.compress_trunks && candidate.metrics.weighted_arrival_sum_ns != incumbent.metrics.weighted_arrival_sum_ns) {
    return candidate.metrics.weighted_arrival_sum_ns < incumbent.metrics.weighted_arrival_sum_ns;
  }
  return BetterClosure(candidate, incumbent, target_skew_ns, true, stage_delay_ns);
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
  auto closed
      = CloseTree(input, routing, placement, timing, nodes, roots, work, level, &state.direct_rejections, state.cache.get(), ClosureMemoization::kEnabled,
                  state.compress_trunks || (state.balance_depth && input.source.default_port_cap_budget), state.price_driven_source);
  state.closure_time += std::chrono::steady_clock::now() - started;
  if (closed) {
    if (state.contract_frontier_closures && frontier.size() <= input.max_fanout) {
      const auto depth = std::ranges::max(closed->metrics.depths);
      CompactClosedTree(input, routing, placement, timing, nodes, *closed);
      CompactClosedTree(input, routing, placement, timing, nodes, *closed, ClosureMemoization::kEnabled, true);
      CTSLOG.info(Loc::current(), "Clock promoted frontier contraction: root=", input.root_net->get_name(), ", frontier=", frontier.size(),
                  ", depth_before=", depth, ", depth_after=", std::ranges::max(closed->metrics.depths));
    }
    const auto [min_depth, max_depth] = std::ranges::minmax(closed->metrics.depths);
    CTSLOG.info(Loc::current(), "UnifiedCluster closure trial: root=", input.root_net->get_name(), ", frontier=", frontier.size(),
                ", roots=", closed->roots.size(), ", kind=", closed->candidate_kind, ", min_depth=", min_depth, ", max_depth=", max_depth,
                ", checked_nets=", closed->metrics.checked_net_count, ", area_um2=", closed->metrics.buffer_area_um2, ", skew_ns=", closed->metrics.skewNs(),
                ", wirelength_um=", closed->metrics.routed_wirelength_um, ", source_wire_um=", closed->metrics.source_wirelength_um,
                ", source_full_track_load_pf=", closed->metrics.source_full_track_load_pf,
                ", pin_access_crossed_nets=", closed->metrics.pin_access_crossed_nets, ", pin_access_crossing_um=", closed->metrics.pin_access_crossing_um);
    const auto suffix = nodes.begin() + static_cast<std::ptrdiff_t>(before);
    const bool mixed = closed->candidate_kind.starts_with("mixed_");
    if (!CanCloseFrontier(frontier.size(), EffectiveRootMaxFanout(input))) {
      if (!state.best_two_stage || betterFrontierClosure(*closed, state.best_two_stage->tree, state, input.target_skew_ns, timing.stageDelay())) {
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
    if (!state.best || betterFrontierClosure(*closed, *state.best, state, input.target_skew_ns, timing.stageDelay())) {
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

auto selectBestClosure(ClosureSelectionState& state, double target_skew_ns, double stage_delay_ns) -> void
{
  if (state.best && state.best_legal_mixed && !state.best->candidate_kind.starts_with("mixed_")
      && betterFrontierClosure(*state.best_legal_mixed, *state.best, state, target_skew_ns, stage_delay_ns)) {
    state.best = std::move(state.best_legal_mixed);
    state.best_suffix = std::move(state.best_legal_mixed_suffix);
    state.best_before = state.best_legal_mixed_before;
    state.best_mixed.reset();
  }
  // Compare the side branch with the completed greedy search. Mixed-closure
  // protection can otherwise drop a wide tree before a later direct tree wins.
  if (state.best_two_stage && (!state.best || betterFrontierClosure(state.best_two_stage->tree, *state.best, state, target_skew_ns, stage_delay_ns))) {
    state.best = std::move(state.best_two_stage->tree);
    state.best_suffix = std::move(state.best_two_stage->suffix);
    state.best_before = state.best_two_stage->before;
  }
}

// Connectivity search works with ideal terminals. Allocate physical drivers
// bottom up, once both the child fanout and the upstream budget are known.
// All reservations belong to this forest and expire if it is discarded.
auto assignDriverSites(const ClusterSynthInput& input, const RouteEstimator& routing, const DriverPlacement& placement, const StageTimingModel& timing,
                       std::vector<ClusterNode>& nodes, ClosedTree& tree) -> bool
{
  const auto& roots = tree.roots;
  const auto base = input.occupied_placement ? input.occupied_placement : input.prepared_placement;
  if (!base && input.placementEnvironment().rows.empty()) {
    return true;
  }
  const auto rows = base ? base : LocalLegalization::prepareCellEnvironment(input.placementEnvironment());
  const auto no_parent = nodes.size();
  std::vector<std::size_t> parents(nodes.size(), no_parent);
  LoadGroup order;
  for (auto id : roots) {
    if (nodes[id].driver) {
      order.push_back(id);
    }
  }
  for (std::size_t i = 0; i < order.size(); ++i) {
    for (auto child : nodes[order[i]].children) {
      if (nodes[child].driver) {
        parents[child] = order[i];
        order.push_back(child);
      }
    }
  }
  const bool independent = input.source.default_port_cap_budget
                           && std::ranges::all_of(input.loads, [](const auto& l) { return l.kind == LoadKind::kSinkFF || l.kind == LoadKind::kSinkMacro; });
  const auto loads = [&](const LoadGroup& ids) {
    std::vector<ClockLoad> result;
    result.reserve(ids.size());
    for (auto id : ids) {
      result.push_back(nodes[id].load);
    }
    return result;
  };
  const bool detailed = timing.reservesAccess() || ((routing.hasPinAccessObstructions() || routing.hasTrackPromotion()) && routing.hasSpatialCoupling());
  const auto delivered = detailed ? ClosedDriverSlews(input, routing, nodes, roots) : std::vector<DeliveredSlew>{};
  LocalLegalization::OccupiedRows occupied;
  std::vector<double> displacement;
  std::size_t blocked = 0U;
  std::size_t over_budget = 0U;
  double largest_move = 0.0;
  for (const auto id : order | std::views::reverse) {
    auto& branch = nodes[id];
    auto& driver = *branch.driver;
    const auto parent = parents[id];
    const auto& pins = parent == no_parent ? roots : nodes[parent].children;
    const auto* upstream = parent == no_parent ? nullptr : &*nodes[parent].driver;
    const auto source = upstream ? upstream->output : input.source.point;
    const auto& layers = upstream ? upstream->master->driver.output_layers : input.source.pin_layers;
    const auto children = loads(branch.children);
    auto siblings = loads(pins);
    const auto slot = static_cast<std::size_t>(std::ranges::find(pins, id) - pins.begin());
    const bool trunk
        = std::ranges::any_of(children, [](const auto& load) { return load.kind == LoadKind::kBuiltBuffer || load.kind == LoadKind::kExistingClockBranch; });
    const auto accepts = [&](const MasterTiming& model, const NetParasitics& route, const FastStaPiModel& pi) {
      if (!detailed || (!trunk && !model.reservesAccess())) {
        return true;
      }
      const auto cap = LoadConstrainedCap(model.hard_cap_pf, model.driver.output_limits.cap_forced, children);
      const double base_projection = RouteEstimator::projectedDriverLoadPf(route, cap, trunk, !trunk, independent);
      const double projected = model.reservesAccess() ? model.operatingLoadPf(route, base_projection, trunk ? 0U : children.size()) : base_projection;
      if (model.reservesAccess() && projected > std::min(cap, model.loadLimitPf(!trunk)))
        return false;
      const auto& cell = model.driver.liberty;
      const auto limit = std::min(model.reservesAccess() ? model.operatingLimitNs(!trunk) : input.max_slew_ns,
                                  UsableElectricalLimit(cell.output_slew_limit_ns).value_or(input.max_slew_ns));
      const EdgeValues fallback{model.safe_slew_ns, model.safe_slew_ns};
      for (const auto mode : {FastStaAnalysisKind::kLate, FastStaAnalysisKind::kEarly}) {
        const auto& slew = delivered.empty() ? fallback : (mode == FastStaAnalysisKind::kLate ? delivered[id].late : delivered[id].early);
        const auto response = StageTimingModel::projectedDriverSlew(cell, slew, pi, route.timing_load_pf, projected, mode);
        const auto& pins = model.driver.output_limits.slew_ns;
        if (!response || (*response)[0] > std::min(limit, pins[0].value_or(limit)) || (*response)[1] > std::min(limit, pins[1].value_or(limit))) {
          return false;
        }
      }
      return true;
    };
    // Assign provisionally. A larger cell changes both the pin load and
    // the legal site. Commit its reservation only after checking both nets.
    struct Site
    {
      LocalLegalization::CellPlacement cell;
      NetParasitics route;
      double nearest_um;
      double displacement_um;
      bool over_budget;
      bool slew_ok;
    };
    const auto locate = [&](const DriverChoice& choice, bool replacing) -> std::optional<Site> {
      siblings[slot] = replacing ? choice.load : branch.load;
      const auto& master = *choice.master;
      const auto lower_limit = LoadConstrainedCap(master.hard_cap_pf, master.driver.output_limits.cap_forced, children);
      const auto upper_limit = upstream ? LoadConstrainedCap(upstream->master->hard_cap_pf, upstream->master->driver.output_limits.cap_forced, siblings)
                                        : LoadConstrainedCap(input.source.full_track_cap_limit_pf.value_or(input.source.cap_limit_pf),
                                                             input.source.electrical.cap_forced, siblings);
      const auto ratio = [&](const NetParasitics& net, double cap, bool internal) {
        if (!(cap > 0)) {
          return 0.0;
        }
        const auto projected = RouteEstimator::projectedDriverLoadPf(net, cap, internal, !internal, independent);
        return std::max({net.physical_load_pf, net.timing_load_pf, projected, internal ? net.fullTrackLoadPf() : 0.0}) / cap;
      };
      const auto target = choice.output;
      LocalLegalization::CellRequest request{.name = std::to_string(id), .desired_output = target, .geometry = master.driver.geometry};
      const auto search = [&](const LocalLegalization::CellRequest& cell) {
        return occupied.plan({.cells = {cell}, .prepared_environment = rows, .additional_reserved_rects = {}});
      };
      const auto nearest = search(request);
      if (!nearest.success) {
        return std::nullopt;
      }
      const double move = static_cast<double>(nearest.total_displacement) / routing.rc().dbu_per_um;
      // Only a blocked neighbourhood may request a slot. The full forest
      // allocation must prove there is room before it moves any input cell.
      const auto radius = master.driver.geometry.height_dbu;
      const auto provisional = input.occupied_placement && input.prepared_placement && nearest.total_displacement > radius
                                   ? occupied.plan({.cells = {request}, .prepared_environment = input.prepared_placement, .additional_reserved_rects = {}})
                                   : LocalLegalization::CellOutput{};
      // The provisional solver can move by up to one footprint to reduce
      // overlap with movable cells. Keep that option when closer than a hole.
      const bool local_slot = provisional.success && provisional.total_displacement < nearest.total_displacement
                              && provisional.total_displacement <= int64_t{radius} + master.driver.geometry.width_dbu;
      // Preserve the reach of this branch. A small improvement in a sibling's
      // projected load cannot justify jumping beyond a neighbouring footprint.
      const auto max_distance = nearest.total_displacement + master.driver.geometry.width_dbu;
      using Cost = std::tuple<double, double, bool, double, double, double>;
      std::optional<Cost> best;
      std::optional<NetParasitics> chosen_route;
      bool slew_ok = false;
      auto chosen = nearest.placements.front();
      std::vector<Point<int>> seen;
      const auto price = [&](const LocalLegalization::CellPlacement& cell) {
        const auto output = cell.origin + cell.geometry.output_offset_dbu;
        const auto pin = cell.origin + cell.geometry.input_offset_dbu;
        if (ManhattanDbu(target, output) > max_distance || std::ranges::find(seen, output) != seen.end() || !routing.outsideObstructions(pin)
            || !routing.outsideObstructions(output)) {
          return;
        }
        seen.push_back(output);
        auto& access = siblings[slot].access_geom;
        access.point = pin;
        access.cell_footprint = Rect<int>{cell.origin, cell.origin + Point<int>{cell.geometry.width_dbu, cell.geometry.height_dbu}};
        FastStaPiModel pi;
        auto down = routing.measure(output, children, master.driver.output_layers, detailed && (trunk || master.reservesAccess()) ? &pi : nullptr);
        auto up = routing.measure(source, siblings, layers);
        if (!up || !down) {
          return;
        }
        // The child pin and the legal station are both part of the parent load.
        if (replacing && upstream && upstream->master->reservesAccess()) {
          const auto projected = RouteEstimator::projectedDriverLoadPf(*up, upper_limit, true, false, independent);
          if (upstream->master->operatingLoadPf(*up, projected, 0U) > std::min(upper_limit, upstream->master->safe_cap_pf))
            return;
        }
        const auto over = std::max({1.0, ratio(*up, upper_limit, true), ratio(*down, lower_limit, trunk)}) - 1.0;
        const bool legal_slew = accepts(master, *down, pi);
        if (replacing && (over > 0.0 || !legal_slew)) {
          return;
        }
        double crossing = routing.pinAccessCrossingUm(source, pin);
        for (const auto& child : children) {
          crossing += routing.pinAccessCrossingUm(output, child.access_geom.point);
        }
        const auto length = up->wirelength_um + down->wirelength_um;
        const auto reach = master.wireLimitUm(!trunk) > 0.0 ? std::max(0.0, down->wirelength_um - master.wireLimitUm(!trunk)) : 0.0;
        const auto distance = ManhattanDbu(target, output) / routing.rc().dbu_per_um;
        const Cost cost{over, crossing, !legal_slew, reach, distance, length};
        if (!best || cost < *best) {
          slew_ok = legal_slew;
          best = cost;
          chosen = cell;
          chosen_route = std::move(down);
        }
      };
      if (local_slot) {
        price(provisional.placements.front());
      }
      if (!best) {
        price(nearest.placements.front());
      }
      if (!best || (!local_slot && (std::get<0>(*best) > 0.0 || std::get<1>(*best) > 0.0 || std::get<2>(*best) || std::get<3>(*best) > 0.0))) {
        const auto box = LoadBounds(children);
        const auto downstream = box.clamp(target);
        const auto upstream_pin = source + (target - (replacing ? choice.load : branch.load).access_geom.point);
        for (auto anchor : {downstream, box.clamp(upstream_pin),
                            Point<int>{std::midpoint(upstream_pin.get_x(), downstream.get_x()), std::midpoint(upstream_pin.get_y(), downstream.get_y())}}) {
          if (anchor != target) {
            request.desired_output = anchor;
            if (const auto trial = search(request); trial.success) {
              price(trial.placements.front());
            }
          }
        }
        request.desired_output = target;
        request.output_net_bounds = box;
        request.input_net_bounds = Rect<int>{source, source};
        if (const auto trial = search(request); trial.success) {
          price(trial.placements.front());
        }
      }
      if (!best) {
        return std::nullopt;
      }
      return Site{chosen, std::move(*chosen_route), move, std::get<4>(*best), std::get<0>(*best) > 0.0, slew_ok};
    };
    auto site = locate(driver, false);
    if (!site) {
      return false;
    }
    if (!site->slew_ok) {
      std::optional<DriverChoice> replacement;
      for (const auto& model : timing.masters()) {
        if (&model == driver.master || (replacement && model.driver.liberty.area_um2 >= replacement->master->driver.liberty.area_um2)) {
          continue;
        }
        auto trial = placement.recertifyAt(driver, model, children);
        if (trial) {
          if (auto legal = locate(*trial, true)) {
            site = std::move(legal);
            replacement = std::move(trial);
          }
        }
      }
      if (replacement) {
        tree.metrics.buffer_area_um2 += replacement->master->driver.liberty.area_um2 - driver.master->driver.liberty.area_um2;
        driver = std::move(*replacement);
        branch.load = driver.load;
      }
    }
    const auto& chosen = site->cell;
    displacement.push_back(site->nearest_um);
    blocked += site->nearest_um > 0.0;
    occupied.insert(id, chosen);
    over_budget += site->over_budget;
    largest_move = std::max(largest_move, site->displacement_um);
    driver.route = std::move(site->route);
    driver.placement = chosen;
    driver.output = chosen.origin + chosen.geometry.output_offset_dbu;
    branch.load.access_geom.point = chosen.origin + chosen.geometry.input_offset_dbu;
    branch.load.access_geom.cell_footprint = Rect<int>{chosen.origin, chosen.origin + Point<int>{chosen.geometry.width_dbu, chosen.geometry.height_dbu}};
    driver.load = branch.load;
  }
  if (!displacement.empty() && !input.concise) {
    std::ranges::sort(displacement);
    const auto n = displacement.size();
    if (blocked > 0) {
      const auto begin = n - blocked;
      CTSLOG.info(Loc::current(), "Clock blocked anchors: root=", input.root_net->get_name(), ", cells=", blocked,
                  ", nearest_p50_um=", displacement[begin + (blocked - 1) / 2], ", nearest_p95_um=", displacement[n - 1 - blocked / 20],
                  ", nearest_max_um=", displacement.back());
    }
    CTSLOG.info(Loc::current(), "Clock site allocation: root=", input.root_net->get_name(), ", drivers=", n, ", blocked=", blocked,
                ", nearest_p50_um=", displacement[(n - 1) / 2], ", nearest_p95_um=", displacement[n - 1 - n / 20], ", nearest_max_um=", displacement.back(),
                ", selected_max_um=", largest_move, ", budget_conflicts=", over_budget);
  }
  return true;
}

auto materializeBestClosure(const ClusterSynthInput& input, const RouteEstimator& routing, const DriverPlacement& placement, const StageTimingModel& timing,
                            std::vector<ClusterNode>& nodes, ClosureSelectionState& state, const AssignmentWork& work, ClusterSynthMetrics* metrics,
                            DriverAnchorPullStats& pulls, bool compress_depth, std::span<const ClusterNode> radial_seed, const LoadGroup& radial_frontier,
                            const DriverPlacement* promoted_placement, bool align_boundaries) -> ClockBuildResult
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
  if (state.geometric_depth != 0U || (input.source.default_port_cap_budget && !input.source.preserved_cell)) {
    const auto started = std::chrono::steady_clock::now();
    const auto before = std::ranges::max(best.metrics.depths);
    const auto before_skew_ns = best.metrics.skewNs();
    const auto ceiling = input.source.preserved_cell    ? std::optional{before_skew_ns}
                         : state.preserve_balanced_skew ? std::optional{std::max(before_skew_ns, input.target_skew_ns)}
                                                        : std::nullopt;
    CompactClosedTree(input, routing, placement, timing, nodes, best, ClosureMemoization::kEnabled, false, ceiling);
    if (compress_depth && std::ranges::max(best.metrics.depths) > closureDepthLowerBound(input, routing, timing)) {
      const auto previous_depth = std::ranges::max(best.metrics.depths);
      CompactClosedTree(input, routing, placement, timing, nodes, best, ClosureMemoization::kEnabled, true, ceiling);
      if (std::ranges::max(best.metrics.depths) > closureDepthLowerBound(input, routing, timing) + 1.0) {
        ContractTreeDepth(input, routing, placement, timing, nodes, best);
      }
      CTSLOG.info(Loc::current(), "Clock certified depth contraction: root=", input.root_net->get_name(), ", before=", previous_depth,
                  ", after=", std::ranges::max(best.metrics.depths));
    }
    CTSLOG.info(Loc::current(), "UnifiedCluster winner compression: root=", input.root_net->get_name(), ", depth_before=", before,
                ", depth_after=", std::ranges::max(best.metrics.depths),
                ", wall_s=", std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count());
  }
  if (!radial_frontier.empty()) {
    const auto started = std::chrono::steady_clock::now();
    const auto elapsed = [&] { return std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count(); };
    const auto depth = best.metrics.max_generated_depth;
    const auto target = TargetRadialDepth(input, timing, routing, radial_seed, radial_frontier);
    // An unbuffered source can redistribute wire through the current
    // number of stages. A fixed source still needs to save a stage.
    const auto max_trial_depth = depth == 0U ? 0U : input.source.default_port_cap_budget ? depth : std::min(depth - 1U, target);
    auto radial = max_trial_depth > 0U
                      ? PlanRadialTree(input, timing, routing, placement, radial_seed, radial_frontier, max_trial_depth, &best.metrics, best.roots.size())
                      : std::nullopt;
    if (radial) {
      const auto& candidate = radial->tree.metrics;
      const auto radial_depth = candidate.max_generated_depth;
      const auto mean = candidate.weighted_arrival_sum_ns / candidate.terminal_count;
      CTSLOG.info(Loc::current(), "Clock radial topology: root=", input.root_net->get_name(), ", frontier=", radial_frontier.size(), ", target_depth=", target,
                  ", depth=", radial_depth, ", area_um2=", candidate.buffer_area_um2, ", mean_ns=", mean, ", latest_ns=", candidate.arrival_max_ns,
                  ", skew_ns=", candidate.skewNs(), ", wall_s=", elapsed(), ", retained=1");
      best = std::move(radial->tree);
      nodes = std::move(radial->nodes);
    } else {
      CTSLOG.info(Loc::current(), "Clock radial topology: root=", input.root_net->get_name(), ", frontier=", radial_frontier.size(), ", target_depth=", target,
                  ", searched_depth=", max_trial_depth, ", wall_s=", elapsed(), ", retained=0");
    }
  }
  if (promoted_placement != nullptr) {
    CompactPromotedTrunks(input, routing, *promoted_placement, nodes, best);
  }
  // Geometric construction already balanced this frontier against its
  // own depth and arrival limits. Keep that timing certificate intact.
  if (!state.preserve_balanced_skew) {
    BalanceDrivenRootStages(input, routing, placement, nodes, best);
  }
  LoadGroup delay_nodes;
  const auto delay_stages = align_boundaries ? AlignBoundaryBranches(input, routing, placement, timing, nodes, best, delay_nodes) : 0U;
  best.metrics.boundary_delay_stages = delay_stages;
  if (!assignDriverSites(input, routing, placement, timing, nodes, best)) {
    return failure("no routable legal row site for a generated clock driver");
  }
  const auto& summary = best.metrics;
  const auto [min_depth, max_depth] = std::ranges::minmax(summary.depths);
  CTSLOG.info(Loc::current(), "UnifiedCluster closure: root=", input.root_net->get_name(), ", roots=", best.roots.size(), ", min_depth=", min_depth,
              ", max_depth=", max_depth, ", checked_nets=", summary.checked_net_count, ", area_um2=", summary.buffer_area_um2,
              ", arrival_min_ns=", summary.arrival_min_ns, ", arrival_max_ns=", summary.arrival_max_ns, ", wirelength_um=", summary.routed_wirelength_um,
              ", late_rise_ns=[", summary.edge_arrival_min_ns[0], ",", summary.edge_arrival_max_ns[0], "], late_fall_ns=[", summary.edge_arrival_min_ns[1], ",",
              summary.edge_arrival_max_ns[1], "], same_mode_skew_ns=", summary.skewNs(), ", target_skew_ns=", input.target_skew_ns,
              ", direct_roots=", best.direct_roots, ", candidate_kind=", best.candidate_kind, ", delay_stages=", delay_stages);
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
  return MaterializeTree(input, nodes, best.roots, delay_nodes);
}

}  // namespace

auto AdvanceStalledFrontier(const ClusterSynthInput& input, const StageTimingModel& timing, const RouteEstimator& routing, const DriverPlacement& placement,
                            const TreeLevel& level, ArrivalFrontier& frontier, std::vector<ClusterNode>& nodes, bool early_only) -> bool
{
  return advanceDirectedFrontier(input, timing, routing, placement, level, frontier, nodes, early_only, false, TrunkPullBudget::kRadialSlack);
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
  if (input.max_fanout == 1U && input.loads.size() > root_fanout_budget) {
    return buildFailure(input, "unary clock stages cannot distribute the requested loads", input.loads);
  }
  const auto standalone_timing
      = input.timing ? std::nullopt
                     : StageTimingModel::calibrateTopology(input.masters, input.route_rc, input.max_cap_pf, input.max_slew_ns, input.design_slew_ns);
  const auto* timing = input.timing ? input.timing.get() : (standalone_timing ? &*standalone_timing : nullptr);
  if (!timing) {
    return buildFailure(input, "no Liberty buffer provides a self-consistent reference slew", input.loads);
  }
  if (!input.concise) {
    CTSLOG.info(Loc::current(), "TierTimingModel: root=", input.root_net->get_name(), ", reference_slew_ns=", timing->referenceSlew().front(),
                ", stage_delay_ns=", timing->stageDelay(), ", robust_slew_limit_ns=", timing->robustSlewLimit());
    for (const auto& master : timing->masters()) {
      CTSLOG.info(Loc::current(), "TierTimingModel master: root=", input.root_net->get_name(), ", master=", master.driver.liberty.cell_master,
                  ", safe_cap_pf=", master.safe_cap_pf, ", safe_slew_ns=", master.safe_slew_ns, ", safe_wirelength_um=", master.safe_wirelength_um,
                  ", operating_slew_ns=", master.transition_budget_ns, ", landing_pf=", master.access_pf,
                  ", stack_pf=", input.route_rc.access_stack_pf.value_or(0.0), ", terminal_cap_pf=", master.terminal_cap_pf,
                  ", terminal_slew_ns=", master.terminal_slew_ns, ", terminal_access_pf=", master.accessReservePf(1U));
    }
  }
  std::optional<RouteEstimator> standalone_routing;
  if (!input.physical) {
    standalone_routing.emplace(input.route_rc, input.obstructions, input.pin_access_obstructions, input.occupancy, input.technology);
  }
  const auto& routing = input.physical ? *input.physical->routing : *standalone_routing;
  const bool independent_routes = input.source.default_port_cap_budget && std::ranges::all_of(input.loads, [](const ClockLoad& load) {
                                    return load.kind == LoadKind::kSinkFF || load.kind == LoadKind::kSinkMacro;
                                  });
  // A pairwise tree provides one electrical reach per halving without
  // assuming every branch can fill its maximum fanout.
  const auto required_depth = closureDepthLowerBound(input, routing, *timing);
  const auto pairwise_depth = std::bit_width(input.loads.size() - 1U);
  const bool wire_limited = required_depth > pairwise_depth;
  const auto sizing = wire_limited ? DriverPlacement::TrunkSizing::kLongReach : DriverPlacement::TrunkSizing::kMinimumArea;
  const DriverPlacement placement(*timing, routing, input.placementEnvironment(), input.source.point, input.max_slew_ns, input.source.pin_layers,
                                  DriverPlacement::TrunkAnchors::kSourceFacing, input.prepared_placement, DriverPlacement::ExteriorPull::kUnrestricted,
                                  independent_routes, DriverPlacement::TrunkAccess::kPinAccess, sizing);
  const auto compact_placement = independent_routes
                                     ? std::optional<DriverPlacement>(std::in_place, *timing, routing, input.placementEnvironment(), input.source.point,
                                                                      input.max_slew_ns, input.source.pin_layers, DriverPlacement::TrunkAnchors::kSourceFacing,
                                                                      input.prepared_placement, DriverPlacement::ExteriorPull::kBoundedLeavesAndTrunks,
                                                                      independent_routes, DriverPlacement::TrunkAccess::kPinAccess, sizing)
                                     : std::nullopt;
  std::optional<ClusterSynthInput> adjusted;
  const bool ideal_port_waveform = input.source.slew_ns == EdgeValues{} && input.source.early_slew_ns.value_or(EdgeValues{}) == EdgeValues{};
  // The ideal port waveform is prescribed independently of load. Its closure
  // uses the full-track electrical limit while driven and non-ideal sources
  // continue to use the characterized or calibrated source budget.
  if (input.source.default_port_cap_budget && !input.source.liberty.has_value() && !ideal_port_waveform) {
    double port_budget = timing->unbufferedPortCapLimit(input.source.cap_limit_pf);
    if (const auto min_entry_cap = placement.minSingleEntryCapFromSource(); min_entry_cap && *min_entry_cap > port_budget) {
      port_budget = std::min(input.source.cap_limit_pf, *min_entry_cap);
    }
    if (port_budget < input.source.cap_limit_pf) {
      adjusted.emplace(input);
      adjusted->source.full_track_cap_limit_pf = input.source.cap_limit_pf;
      adjusted->source.cap_limit_pf = port_budget;
      CTSLOG.info(Loc::current(), "Unbuffered primary port cap budget: root=", input.root_net->get_name(), ", source_cap_pf=", input.source.cap_limit_pf,
                  ", port_budget_pf=", port_budget);
    }
  }
  // When floorplan obstructions place every legal standard-cell site beyond the
  // worst-case full-track capacitance of a fixed source while real physical and
  // timing capacitance remain legal, bound the full-track guard by the exact
  // irreducible single-entry geometric floor rather than failing closure.
  {
    const auto& source_ref = adjusted ? adjusted->source : input.source;
    const double current_full_track_limit = source_ref.full_track_cap_limit_pf.value_or(source_ref.cap_limit_pf);
    if (current_full_track_limit > 0.0) {
      const auto prepared_entry = placement.minSingleEntrySourceCap(nullptr, source_ref.cap_limit_pf, source_ref.default_port_cap_budget);
      const auto occupied_entry = input.occupied_placement
                                      ? placement.minSingleEntrySourceCap(input.occupied_placement, source_ref.cap_limit_pf, source_ref.default_port_cap_budget)
                                      : std::nullopt;
      std::optional<double> floor_pf;
      if (prepared_entry && prepared_entry->full_track_pf > current_full_track_limit) {
        floor_pf = prepared_entry->full_track_pf;
      }
      if (occupied_entry && occupied_entry->full_track_pf > current_full_track_limit) {
        floor_pf = floor_pf ? std::max(*floor_pf, occupied_entry->full_track_pf) : occupied_entry->full_track_pf;
      }
      if (floor_pf) {
        if (!adjusted) {
          adjusted.emplace(input);
        }
        adjusted->source.full_track_cap_limit_pf = *floor_pf + kClosureTolerance;
        CTSLOG.info(Loc::current(), "Irreducible source entrance full-track floor: root=", input.root_net->get_name(),
                    ", cap_limit_pf=", adjusted->source.cap_limit_pf, ", full_track_floor_pf=", *adjusted->source.full_track_cap_limit_pf);
      }
    }
  }
  const auto& effective_input = adjusted ? *adjusted : input;
  const auto seed_frontier = [&](std::vector<ClusterNode>& seed_nodes) {
    ArrivalFrontier seed;
    seed_nodes.reserve(effective_input.loads.size());
    for (const auto& load : effective_input.loads) {
      seed.emplace(load.arrival_max_ns, seed_nodes.size());
      seed_nodes.emplace_back().load = load;
      seed_nodes.back().height = load.downstream_depth;
    }
    return seed;
  };
  std::vector<ClusterNode> nodes;
  auto frontier = seed_frontier(nodes);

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
          || !ascend(effective_input, *timing, routing, placement, leaves, frontier, nodes, pulls, TrunkPullBudget::kRadialSlack))) {
    return buildFailure(effective_input, "raw clock loads have no DRV-legal leaf stage", effective_input.loads, &placement);
  }

  // The competing planner shares only the leaf forest. The bounded search is
  // useful on upper frontiers and leaves the existing large-frontier ascent
  // available for clocks that require more subdivision.
  std::vector<ClusterNode> radial_seed;
  LoadGroup radial_frontier;
  // Bound the alternate radial search per source entry by one level of
  // receivers for each bisection of its legal fanout range.
  const auto radial_work_per_entry = static_cast<std::size_t>(input.max_fanout) * std::bit_width(input.max_fanout);
  const bool within_radial_work = frontier.empty() || 1U + (frontier.size() - 1U) / root_fanout_budget <= radial_work_per_entry;
  if (!wire_limited && frontier.size() > root_fanout_budget && within_radial_work) {
    radial_seed = nodes;
    for (const auto& entry : frontier) {
      radial_frontier.push_back(entry.second);
    }
  } else if (!within_radial_work) {
    CTSLOG.info(Loc::current(), "Clock radial topology skipped: root=", effective_input.root_net->get_name(), ", frontier=", frontier.size(),
                ", reason=frontier_work_bound");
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
    bool used_shared_corridor = false;
    bool tried_geometric_trunk = false;
  };
  const auto initial_arrivals = std::ranges::minmax_element(input.loads, {}, &ClockLoad::arrival_max_ns);
  const bool structural_offset = initial_arrivals.max->arrival_max_ns - initial_arrivals.min->arrival_max_ns >= timing->stageDelay();
  const bool driven_macro_frontier = effective_input.source.liberty.has_value() && routing.hasPinAccessObstructions() && frontier.size() > root_fanout_budget;
  const bool crowded_driven_source = driven_macro_frontier && 1U + (frontier.size() - 1U) / effective_input.max_fanout > root_fanout_budget;
  const bool try_intermediate_pull = effective_input.source.default_port_cap_budget && frontier.size() > root_fanout_budget;
  const bool compare_pull_budgets = try_intermediate_pull && !structural_offset;
  const bool compare_trunk_drivers = timing->masters().size() > 1U && frontier.size() > 1U && std::ranges::any_of(frontier, [&](const auto& entry) {
                                       return nodes[entry.second].load.kind == LoadKind::kBuiltBuffer;
                                     });
  const bool has_enclosing_room = effective_input.source.feeds_parent_region && effective_input.source.enclosing_generated_depth > 0U;
  const bool align_boundaries = effective_input.align_boundary_latency && (structural_offset || has_enclosing_room);
  const double physical_depth = adjusted ? closureDepthLowerBound(effective_input, routing, *timing) : required_depth;
  const auto trial_ascent = [&](AscentTrial& trial, ArrivalFrontier active, TrunkPullBudget budget, bool price_trunk_depth = false,
                                const DriverPlacement* placement_override = nullptr, std::optional<RadialPullCoverage> radial = std::nullopt,
                                bool contract_frontier_closures = false, bool share_corridors = true) {
    const bool bounded = budget != TrunkPullBudget::kRadialSlack && budget != TrunkPullBudget::kRadialDeficit;
    const auto& trial_placement = placement_override ? *placement_override : compact_placement && bounded ? *compact_placement : placement;
    auto& [trial_nodes, state, trial_work, stats, frontiers, ascent_rounds, zeno_rounds, first_zeno_round, max_zeno_hops, stalled, used_shared_corridor,
           tried_geometric_trunk] = trial;
    state.prioritize_depth = price_trunk_depth || budget == TrunkPullBudget::kRadialDeficit || budget == TrunkPullBudget::kPromotedReach;
    state.compress_trunks = budget == TrunkPullBudget::kDepthCompression;
    state.price_driven_source = crowded_driven_source;
    state.price_source_headroom = radial.has_value();
    state.contract_frontier_closures = contract_frontier_closures;
    state.balance_depth
        = budget != TrunkPullBudget::kPromotedReach
          && ((independent_routes && routing.hasTrackPromotion() && routing.hasPinAccessObstructions() && try_intermediate_pull) || driven_macro_frontier);
    const auto ascent_started = std::chrono::steady_clock::now();
    share_corridors &= wire_limited;
    std::size_t guided_hops = 0U;
    bool previous_sparse = false;
    std::optional<std::size_t> rejected_frontier;
    frontiers = std::to_string(active.size());
    while (!active.empty()) {
      const auto dominated = [&](const ClosedTree& incumbent) {
        return effective_input.target_skew_ns > 0.0 && incumbent.metrics.skewNs() <= effective_input.target_skew_ns + kClosureTolerance
               && std::max(physical_depth, static_cast<double>(retainedDepth(active, trial_nodes))) > incumbent.metrics.max_path_depth;
      };
      if ((state.best && dominated(*state.best)) || (state.best_two_stage && dominated(state.best_two_stage->tree))) {
        ++state.pruned_frontiers;
        break;
      }
      const auto geometric_close = [&](std::size_t incumbent_depth = 0U, const ClusterSynthMetrics* incumbent_metrics = nullptr, bool spatial = false) {
        const auto before = trial_nodes.size();
        LoadGroup roots;
        roots.reserve(active.size());
        for (const auto& [arrival, id] : active) {
          roots.push_back(id);
        }
        struct GeometricTrial
        {
          ClosureSelectionState closure;
          std::vector<ClusterNode> suffix;
          LoadGroup roots;
          std::size_t geometry_size = 0U;
          GeometricTrunkStats staging;
          GeometricTiming objective = GeometricTiming::kShortestRoute;
        };
        const auto try_geometry
            = [&](GeometricTiming objective, std::size_t max_depth_cap = 0U, const GeometricTrial* existing = nullptr) -> std::optional<GeometricTrial> {
          GeometricTrial trial;
          trial.objective = objective;
          // Geometric and regular closures compete in the same source
          // comparison. Carry its macro crossing policy into the trial so
          // that an unmeasured route cannot appear to have zero crossings.
          trial.closure.price_driven_source = state.price_driven_source;
          trial.closure.cache = MakeRootClosureCache(effective_input, *timing, routing);
          std::optional<LoadGroup> geometric;
          if (existing != nullptr) {
            trial_nodes.insert(trial_nodes.end(), existing->suffix.begin(), existing->suffix.begin() + existing->geometry_size);
            trial.staging = existing->staging;
            if (BalanceGeometricTrunk(effective_input, routing, trial_placement, *timing, trial_nodes, before, existing->roots, roots.size(),
                                      *trial.closure.cache, trial.staging, max_depth_cap)) {
              geometric = existing->roots;
            }
          } else {
            geometric = BuildGeometricTrunk(effective_input, routing, trial_placement, *timing, trial_nodes, roots, *trial.closure.cache, objective,
                                            &trial.staging, max_depth_cap);
          }
          if (geometric) {
            ArrivalFrontier finish;
            for (const auto id : *geometric) {
              finish.emplace(trial_nodes[id].load.arrival_max_ns, id);
            }
            trial.roots = *geometric;
            trial.geometry_size = trial_nodes.size() - before;
            considerFrontierClosure(effective_input, routing, trial_placement, *timing, finish, trial_nodes, trial_work, nullptr, trial.closure);
            selectBestClosure(trial.closure, effective_input.target_skew_ns, timing->stageDelay());
            if (!trial.closure.best && effective_input.report_failure) {
              trial.closure.best = RecoverSourceClosure(effective_input, routing, trial_placement, *timing, trial_nodes, *geometric);
              trial.closure.best_before = trial_nodes.size();
            }
          }
          if (!trial.closure.best) {
            trial_nodes.resize(before);
            return std::nullopt;
          }
          trial.closure.cache.reset();
          trial.suffix.assign(std::make_move_iterator(trial_nodes.begin() + before), std::make_move_iterator(trial_nodes.end()));
          trial_nodes.resize(before);
          return trial;
        };
        if (spatial) {
          auto corridor = try_geometry(GeometricTiming::kSpatialCorridor);
          if (!corridor)
            return false;
          if (corridor->staging.radial_split) {
            auto whole = try_geometry(GeometricTiming::kSpatialUnsplit);
            if (whole) {
              const auto& split_metrics = corridor->closure.best->metrics;
              const auto& whole_metrics = whole->closure.best->metrics;
              const bool keep = KeepSourceFlight(split_metrics, corridor->staging, whole_metrics, whole->staging, effective_input.target_skew_ns);
              CTSLOG.info(Loc::current(), "Radial flight comparison: root=", effective_input.root_net->get_name(), ", kept=", keep,
                          ", split_depth=", split_metrics.max_path_depth, ", whole_depth=", whole_metrics.max_path_depth,
                          ", split_feed=", corridor->staging.feeder_stages, ", whole_feed=", whole->staging.feeder_stages,
                          ", split_wire_um=", split_metrics.routed_wirelength_um, ", whole_wire_um=", whole_metrics.routed_wirelength_um,
                          ", split_latest_ns=", split_metrics.arrival_max_ns, ", whole_latest_ns=", whole_metrics.arrival_max_ns,
                          ", split_skew_ns=", split_metrics.skewNs(), ", whole_skew_ns=", whole_metrics.skewNs());
              if (!keep)
                corridor = std::move(whole);
            }
          }
          const auto& metrics = corridor->closure.best->metrics;
          CTSLOG.info(Loc::current(), "Spatial trunk: root=", effective_input.root_net->get_name(), ", frontier=", roots.size(),
                      ", generated_stages=", corridor->suffix.size(), ", wire_um=", metrics.routed_wirelength_um, ", depth=", metrics.max_path_depth,
                      ", initial_skew_ns=", corridor->staging.initial_skew_ns, ", skew_ns=", metrics.skewNs(), ", pads=", corridor->staging.inserted_pads,
                      ", feeder_stages=", corridor->staging.feeder_stages);
          trial_nodes.insert(trial_nodes.end(), std::make_move_iterator(corridor->suffix.begin()), std::make_move_iterator(corridor->suffix.end()));
          frontiers += "->" + std::to_string(corridor->roots.size());
          state = std::move(corridor->closure);
          state.preserve_balanced_skew = true;
          state.geometric_depth = state.best->metrics.max_path_depth;
          return true;
        }
        auto shortest = try_geometry(GeometricTiming::kShortestRoute);
        const auto shortest_depth = shortest ? shortest->closure.best->metrics.max_path_depth : 0U;
        const auto balance_depth = incumbent_depth != 0U ? incumbent_depth : shortest_depth;
        const auto fanout = static_cast<std::size_t>(effective_input.max_fanout);
        const bool wide_frontier = roots.size() > fanout * fanout;
        const auto improves = [&](const ClusterSynthMetrics& candidate, const ClusterSynthMetrics& incumbent) {
          // Compare worst arrival and the part of skew above the requested
          // bound in the same units. Compare the measured latency penalty
          // with the skew saving, and charge each extra level at least one
          // characterized delay. Adding both penalties would charge the
          // latency of the inserted levels twice.
          const double target = effective_input.target_skew_ns;
          const double saved_skew = std::max(incumbent.skewNs(), target) - std::max(candidate.skewNs(), target);
          const double saved_delay = incumbent.arrival_max_ns - candidate.arrival_max_ns;
          const auto extra = candidate.max_path_depth - std::min(candidate.max_path_depth, incumbent.max_path_depth);
          const double budget = saved_delay + saved_skew;
          if (budget <= kClosureTolerance || extra * timing->stageDelay() > std::max(saved_skew, budget) + kClosureTolerance) {
            return false;
          }
          if (saved_skew > kClosureTolerance) {
            return true;
          }
          return candidate.max_path_depth <= incumbent.max_path_depth && candidate.routed_wirelength_um <= incumbent.routed_wirelength_um
                 && candidate.buffer_area_um2 <= incumbent.buffer_area_um2;
        };
        std::optional<GeometricTrial> balanced;
        bool tried_compact = false;
        if (!shortest || shortest->closure.best->metrics.skewNs() > effective_input.target_skew_ns) {
          // Where the shortest trunk needs few repeaters per merge level,
          // try the compact timing geometry before pricing the padded trunk.
          tried_compact = wide_frontier && shortest && shortest_depth <= physical_depth + std::bit_width(roots.size() - 1U);
          if (tried_compact) {
            auto compact = try_geometry(GeometricTiming::kCompactArrivalBalanced, balance_depth);
            if (compact && improves(compact->closure.best->metrics, shortest->closure.best->metrics)
                && compact->closure.best->metrics.skewNs() <= effective_input.target_skew_ns + kClosureTolerance) {
              balanced = std::move(compact);
            }
          }
          if (!balanced) {
            balanced = try_geometry(GeometricTiming::kArrivalBalanced, balance_depth);
          }
        }
        if (!tried_compact && wide_frontier && balanced && balanced->staging.pad_budget > 0U
            && balanced->staging.inserted_pads >= balanced->staging.pad_budget / 2U && balanced->staging.arrival_splits != 0U) {
          for (const auto objective : {GeometricTiming::kCompactArrivalBalanced, GeometricTiming::kCompactShiftedHubs}) {
            auto compact = try_geometry(objective, balance_depth);
            if (!compact) {
              continue;
            }
            const auto& scoped = compact->closure.best->metrics;
            const auto& incumbent = balanced->closure.best->metrics;
            const auto buffers = [](const auto& metrics) { return metrics.internal_fanouts.size() + metrics.leaf_fanouts.size(); };
            const bool lower_cost = (scoped.max_path_depth <= incumbent.max_path_depth && buffers(scoped) < buffers(incumbent))
                                    || (scoped.max_path_depth < incumbent.max_path_depth && buffers(scoped) <= buffers(incumbent));
            const bool comparably_balanced
                = scoped.skewNs() <= incumbent.skewNs() + timing->stageDelay() && scoped.arrival_max_ns <= incumbent.arrival_max_ns + timing->stageDelay();
            const bool useful
                = (!shortest || improves(scoped, shortest->closure.best->metrics))
                  && (improves(scoped, incumbent)
                      || (lower_cost && comparably_balanced && scoped.routed_wirelength_um <= incumbent.routed_wirelength_um + kClosureTolerance));
            CTSLOG.info(Loc::current(), "Compact geometric trunk comparison: root=", effective_input.root_net->get_name(), ", frontier=", roots.size(),
                        ", modeled_skew_ns=", scoped.skewNs(), ", modeled_latest_ns=", scoped.arrival_max_ns, ", buffers=", buffers(scoped),
                        ", depth=", scoped.max_path_depth, ", wire_um=", scoped.routed_wirelength_um, ", retained=", useful);
            if (useful) {
              balanced = std::move(compact);
              break;
            }
          }
        }
        // When pads alone cost at least a full layer of binary joins,
        // compare a partition balanced inside its original depth.
        // Keep both legal closures until wire, depth and timing are priced.
        const auto fork_count = 1U + (roots.size() - 1U) / 2U;
        const bool expensive_padding = balanced && balanced->staging.inserted_pads >= fork_count;
        const bool long_feeder = balanced && !balanced->staging.source_facing && balance_depth != 0U && balanced->staging.final_depth <= balance_depth
                                 && balanced->closure.best->metrics.max_path_depth > balance_depth;
        if (balanced && wide_frontier && (expensive_padding || long_feeder) && balanced->staging.arrival_splits != 0U) {
          // Center the spatial subtrees, then price the shared source
          // connection with the actual slew and complete feeder depth.
          if (auto projected = try_geometry(GeometricTiming::kProjectedCohorts, balance_depth)) {
            const auto& from = balanced->closure.best->metrics;
            const auto& to = projected->closure.best->metrics;
            const auto buffers = [](const auto& metrics) { return metrics.internal_fanouts.size() + metrics.leaf_fanouts.size(); };
            const bool wins_handoff
                = WinsProjectedHandoff(to, from, incumbent_metrics, timing->stageDelay(), effective_input.target_skew_ns, expensive_padding, balance_depth);
            const bool useful
                = (wins_handoff || (buffers(to) < buffers(from) && improves(to, from))) && (!shortest || improves(to, shortest->closure.best->metrics));
            CTSLOG.info(Loc::current(), "Geometric entrance comparison: root=", effective_input.root_net->get_name(), ", frontier=", roots.size(),
                        ", source_facing=", projected->staging.source_facing, ", trunk_depth=", projected->staging.final_depth,
                        ", trunk_latest_ns=", projected->staging.final_latest_ns, ", trunk_skew_ns=", projected->staging.final_skew_ns,
                        ", initial_skew_ns=", projected->staging.initial_skew_ns, ", mixed_forks=", projected->staging.mixed_forks,
                        ", inserted_pads=", projected->staging.inserted_pads, ", buffers_before=", buffers(from), ", buffers_after=", buffers(to),
                        ", depth=", to.max_path_depth, ", skew_ns=", to.skewNs(), ", latest_ns=", to.arrival_max_ns, ", wire_um=", to.routed_wirelength_um,
                        ", wins_handoff=", wins_handoff, ", retained=", useful);
            if (useful) {
              balanced = std::move(projected);
            }
          }
        }
        if (balanced && wide_frontier && expensive_padding && balanced->staging.arrival_splits != 0U) {
          auto neutral = try_geometry(GeometricTiming::kDepthNeutral);
          if (neutral) {
            const auto& from = balanced->closure.best->metrics;
            const auto& to = neutral->closure.best->metrics;
            const auto buffers = [](const auto& metrics) { return metrics.internal_fanouts.size() + metrics.leaf_fanouts.size(); };
            const bool useful = buffers(to) < buffers(from) && to.routed_wirelength_um <= from.routed_wirelength_um && to.max_path_depth <= from.max_path_depth
                                && to.arrival_max_ns + std::max(to.skewNs(), effective_input.target_skew_ns)
                                       <= from.arrival_max_ns + std::max(from.skewNs(), effective_input.target_skew_ns) + kClosureTolerance
                                && (!shortest || improves(to, shortest->closure.best->metrics));
            CTSLOG.info(Loc::current(), "Geometric depth-neutral comparison: root=", effective_input.root_net->get_name(), ", frontier=", roots.size(),
                        ", raw_skew_before_ns=", balanced->staging.initial_skew_ns, ", raw_skew_after_ns=", neutral->staging.initial_skew_ns,
                        ", mixed_before=", balanced->staging.mixed_forks, ", mixed_after=", neutral->staging.mixed_forks,
                        ", pads_before=", balanced->staging.inserted_pads, ", pads_after=", neutral->staging.inserted_pads, ", buffers_before=", buffers(from),
                        ", buffers_after=", buffers(to), ", depth=", to.max_path_depth, ", skew_ns=", to.skewNs(), ", latest_ns=", to.arrival_max_ns,
                        ", wire_um=", to.routed_wirelength_um, ", retained=", useful);
            if (useful) {
              balanced = std::move(neutral);
            }
          }
        }
        bool reused_shortest = false;
        const bool changed_geometry = !balanced || balanced->staging.arrival_splits != 0U || balanced->staging.shifted_hubs != 0U;
        if (shortest && changed_geometry && (!balanced || !improves(balanced->closure.best->metrics, shortest->closure.best->metrics))
            && shortest->closure.best->metrics.skewNs() > effective_input.target_skew_ns + timing->stageDelay()) {
          auto pinned = try_geometry(GeometricTiming::kBalanceOnShortestRoute, incumbent_depth, &*shortest);
          reused_shortest = true;
          if (pinned && improves(pinned->closure.best->metrics, shortest->closure.best->metrics)) {
            balanced = std::move(pinned);
          }
        }
        if (balanced && incumbent_metrics && balanced->staging.depth_cap > balanced->staging.initial_depth) {
          const auto& candidate = balanced->closure.best->metrics;
          const auto& incumbent = *incumbent_metrics;
          const auto buffers = [](const auto& metrics) { return metrics.internal_fanouts.size() + metrics.leaf_fanouts.size(); };
          const auto lowers_physical_cost = [&](const auto& metrics) {
            return metrics.routed_wirelength_um < incumbent.routed_wirelength_um && buffers(metrics) < buffers(incumbent)
                   && metrics.arrival_max_ns <= incumbent.arrival_max_ns + kClosureTolerance;
          };
          const auto depth_budget = incumbent.max_path_depth + CompactTierDepthAllowance(candidate, incumbent, timing->stageDelay());
          if (candidate.max_path_depth > depth_budget && lowers_physical_cost(candidate)) {
            // Reserve the measured source entrance outside the trunk's
            // padding depth. This is one reprice of the same geometry.
            const auto trunk_depth = balanced->staging.final_depth;
            const auto entrance_depth = candidate.max_path_depth - std::min(candidate.max_path_depth, trunk_depth);
            const auto retry_depth = std::max(balanced->staging.initial_depth, depth_budget - std::min(depth_budget, entrance_depth));
            if (retry_depth < balanced->staging.depth_cap) {
              const auto* reuse = balanced->objective == GeometricTiming::kBalanceOnShortestRoute && shortest ? &*shortest : nullptr;
              auto repriced = try_geometry(balanced->objective, retry_depth + balanced->staging.feeder_stages, reuse);
              if (repriced && repriced->closure.best->metrics.max_path_depth <= depth_budget && lowers_physical_cost(repriced->closure.best->metrics)) {
                // Let the complete handoff comparison decide the permitted
                // skew trade after reserving the entrance, using both legal trees.
                balanced = std::move(repriced);
              }
              if (balanced->objective != GeometricTiming::kArrivalBalanced
                  && !KeepLowerCostTier(balanced->closure.best->metrics, incumbent, timing->stageDelay(), effective_input.target_skew_ns)) {
                // Moving hubs toward their critical arms changes how much
                // arrival spread the same constrained entrance must absorb.
                auto shifted = try_geometry(GeometricTiming::kArrivalBalanced, depth_budget);
                if (shifted) {
                  const auto& revised = shifted->closure.best->metrics;
                  if (revised.max_path_depth <= depth_budget && lowers_physical_cost(revised) && revised.skewNs() < balanced->closure.best->metrics.skewNs()) {
                    balanced = std::move(shifted);
                  }
                }
              }
            }
          }
        }
        if (balanced && incumbent_metrics && effective_input.source.enclosing_generated_depth != 0U) {
          // A parent region can publish a tighter bound than the local
          // comparison. Reprice with the actual excess of the closed tree.
          const auto depth = balanced->closure.best->metrics.max_generated_depth;
          const auto bound = effective_input.source.enclosing_generated_depth;
          if (depth > bound && balanced->staging.depth_cap > balanced->staging.initial_depth) {
            const auto remaining = balanced->staging.depth_cap - balanced->staging.initial_depth;
            const auto limit = balanced->staging.depth_cap - std::min(depth - bound, remaining);
            const auto* reuse = balanced->objective == GeometricTiming::kBalanceOnShortestRoute && shortest ? &*shortest : nullptr;
            auto repriced = try_geometry(balanced->objective, limit + balanced->staging.feeder_stages, reuse);
            if (repriced && repriced->closure.best->metrics.max_generated_depth <= bound
                && KeepLowerCostTier(repriced->closure.best->metrics, *incumbent_metrics, timing->stageDelay(), effective_input.target_skew_ns)) {
              balanced = std::move(repriced);
            }
          }
        }
        const bool use_balanced = balanced && (!shortest || improves(balanced->closure.best->metrics, shortest->closure.best->metrics));
        auto& winner = use_balanced ? balanced : shortest;
        if (winner) {
          // Charge extra levels to measured skew improvement. Bound the
          // latest arrival penalty by one characterized stage and retain
          // the full macro crossing comparison for driven sources.
          const bool balances_source = state.best && !state.price_driven_source && use_balanced && state.best->metrics.skewNs() > effective_input.target_skew_ns
                                       && winner->closure.best->metrics.arrival_max_ns <= state.best->metrics.arrival_max_ns + timing->stageDelay()
                                       && improves(winner->closure.best->metrics, state.best->metrics);
          if (state.best && !balances_source
              && (winner->closure.best->metrics.max_path_depth > state.best->metrics.max_path_depth
                  || !betterFrontierClosure(*winner->closure.best, *state.best, state, effective_input.target_skew_ns, timing->stageDelay()))) {
            trial_nodes.resize(before);
            return false;
          }
          const auto chosen = winner->closure.best->metrics.depths.size();
          trial_nodes.insert(trial_nodes.end(), std::make_move_iterator(winner->suffix.begin()), std::make_move_iterator(winner->suffix.end()));
          frontiers += "->" + std::to_string(winner->roots.size());
          CTSLOG.info(Loc::current(), "UnifiedCluster geometric trunk: root=", effective_input.root_net->get_name(), ", frontier=", roots.size(),
                      ", trunk_stages=", trial_nodes.size() - before, ", endpoints=", chosen, ", balanced=", use_balanced,
                      ", source_facing=", winner->staging.source_facing, ", shifted_hubs=", winner->staging.shifted_hubs,
                      ", inserted_pads=", winner->staging.inserted_pads, ", pad_budget=", winner->staging.pad_budget,
                      ", base_pad_budget=", winner->staging.base_pad_budget, ", extended_pads=", winner->staging.extended_pads,
                      ", subtree_buffers=", winner->staging.subtree_buffers, ", mixed_fork_padded_endpoints=", winner->staging.mixed_fork_padded_endpoints,
                      ", arrival_splits=", winner->staging.arrival_splits, ", max_split_spread_ns=", winner->staging.max_split_spread_ns,
                      ", reused_shortest=", reused_shortest, ", edge_attempts=", winner->staging.edge_attempts, ", mixed_forks=", winner->staging.mixed_forks,
                      ", first_padded_endpoints=", winner->staging.first_padded_endpoints, ", max_padded_endpoints=", winner->staging.max_padded_endpoints,
                      ", reloaded_stages=", winner->staging.reloaded_stages, ", requeued_edges=", winner->staging.requeued_edges,
                      ", depth_limited_edges=", winner->staging.depth_limited_edges, ", rejected_pad_edges=", winner->staging.rejected_pad_edges,
                      ", retained_early_edges=", winner->staging.retained_early_edges, ", initial_skew_ns=", winner->staging.initial_skew_ns,
                      ", retained_window_floor_ns=", winner->staging.retained_window_floor_ns, ", final_skew_ns=", winner->staging.final_skew_ns,
                      ", target_arrival_ns=", winner->staging.target_arrival_ns, ", final_latest_ns=", winner->staging.final_latest_ns,
                      ", initial_depth=", winner->staging.initial_depth, ", depth_cap=", winner->staging.depth_cap,
                      ", final_depth=", winner->staging.final_depth, ", shortest_skew_ns=", shortest ? shortest->closure.best->metrics.skewNs() : 0.0,
                      ", balanced_skew_ns=", balanced ? balanced->closure.best->metrics.skewNs() : 0.0,
                      ", shortest_depth=", shortest ? shortest->closure.best->metrics.max_path_depth : 0U,
                      ", balanced_depth=", balanced ? balanced->closure.best->metrics.max_path_depth : 0U,
                      ", shortest_latest_ns=", shortest ? shortest->closure.best->metrics.arrival_max_ns : 0.0,
                      ", balanced_latest_ns=", balanced ? balanced->closure.best->metrics.arrival_max_ns : 0.0);
          state = std::move(winner->closure);
          state.preserve_balanced_skew = use_balanced;
          // Hand off the complete budget. Each alternative reserves
          // its own feeder exactly once before adding delay stages.
          state.geometric_depth = state.best->metrics.max_path_depth;
          return true;
        }
        trial_nodes.resize(before);
        CTSLOG.warn(Loc::current(), "UnifiedCluster geometric trunk could not close: root=", effective_input.root_net->get_name(), ", frontier=", roots.size());
        return false;
      };
      const bool fits_source = active.size() <= root_fanout_budget;
      if (fits_source || active.size() <= effective_input.max_fanout) {
        considerFrontierClosure(effective_input, routing, trial_placement, *timing, active, trial_nodes, trial_work, nullptr, state);
        if (state.best && state.best_before == trial_nodes.size() && state.best->candidate_kind == "narrow_partition") {
          frontiers += "->" + std::to_string(state.best->roots.size());
          break;
        }
        if (active.size() == 1U && state.best) {
          break;
        }
      }
      // Price source closures alongside ascent while the greedy level is available.
      bool current_sparse = false;
      const auto try_ascend = [&](AscentCohorts cohorts) -> bool {
        if (tried_geometric_trunk) {
          return false;
        }
        TreeLevel level{.cohorts = std::move(cohorts.loads)};
        const auto before_size = active.size();
        const auto sparse_progress
            = [&] { return active.size() < before_size && before_size - active.size() <= std::max(std::size_t{1}, before_size / effective_input.max_fanout); };
        const auto share_sparse = [&] {
          if (share_corridors && !cohorts.deferred_built && !cohorts.deferred_existing
              && shareSparseFrontier(effective_input, *timing, routing, trial_placement, active, trial_nodes, state.cache.get())) {
            used_shared_corridor = true;
            return true;
          }
          return false;
        };
        const bool built
            = BuildTreeLevel(effective_input, *timing, routing, trial_placement, trial_nodes, level, trial_work, price_trunk_depth, state.compress_trunks);
        std::size_t merged = 0U;
        for (const auto& groups : level.clusters) {
          for (const auto& group : groups) {
            if (group.driver) {
              merged += group.members.size() - 1U;
            }
          }
        }
        current_sparse = built && merged > 0U && merged * effective_input.max_fanout < active.size();
        const bool advance_isolated = current_sparse && zeno_rounds == 0U && !previous_sparse;
        const bool stalled_merge = !built || merged == 0U || zeno_rounds != 0U || (previous_sparse && current_sparse);
        // Plan the shared corridor while leaf drivers still occupy their
        // original sites. A sparse first level must retain the synchronous
        // advance of isolated legs. A pure boundary has no leaf forest
        // to regroup and uses the directed boundary ascent.
        if (wire_limited && !price_trunk_depth && !state.best && !state.best_two_stage && built && merged != 0U && !current_sparse && ascent_rounds == 0U
            && std::ranges::any_of(active, [&](const auto& item) { return trial_nodes[item.second].driver.has_value(); })
            && geometric_close(0U, nullptr, true)) {
          tried_geometric_trunk = true;
          return false;
        }
        // Allow isolated branches a synchronous hop. When progress stalls,
        // compare against source reach alone, otherwise budget one stage
        // per remaining pairwise level.
        const bool first_hop = advance_isolated && active.size() - merged > root_fanout_budget;
        const bool wide = fanoutDepth(effective_input, active.size() - merged) > 1U;
        // Preserve the directed ascent until it stalls in a depth trial
        // or on a compact frontier within the source's branching reach.
        const bool price_geometry = !price_trunk_depth && (wide || wire_limited) && merged * 2U < active.size();
        // Isolated hops change positions without merging branches. Retry
        // a rejected geometric handoff only after a real contraction.
        if (!first_hop && active.size() > 1U && (stalled_merge || price_geometry) && (!rejected_frontier || active.size() < *rejected_frontier)) {
          const double span_um = frontierLengthBound(trial_placement, active, trial_nodes);
          const auto reach = trunkReach(effective_input, routing, *timing, span_um);
          const auto pairwise_levels = std::bit_width(active.size() - 1U);
          if (span_um > reach.source_um + (stalled_merge ? 0U : pairwise_levels) * reach.stage_um) {
            const auto count_before = trial_nodes.size();
            const auto prefix = frontiers;
            if (geometric_close()) {
              CTSLOG.info(Loc::current(), "Geometric handoff trigger: root=", effective_input.root_net->get_name(), ", frontier=", active.size(),
                          ", merged=", merged, ", stalled=", stalled_merge, ", wide=", wide, ", wire_limited=", wire_limited, ", span_um=", span_um,
                          ", source_reach_um=", reach.source_um, ", stage_reach_um=", reach.stage_um);
              tried_geometric_trunk = true;
              if (!built || merged == 0U || fits_source) {
                return false;
              }
              // A low-fanout tier can still earn its cells by sharing the
              // next several reaches. Compare complete legal trunks.
              auto incumbent = state.takeTier();
              std::vector<ClusterNode> incumbent_nodes(std::make_move_iterator(trial_nodes.begin() + count_before), std::make_move_iterator(trial_nodes.end()));
              trial_nodes.resize(count_before);
              auto incumbent_frontiers = std::move(frontiers);
              auto incumbent_active = active;
              auto incumbent_stats = stats;
              unsigned incumbent_tiers = 0U;
              frontiers = prefix;
              const auto fanout = static_cast<std::size_t>(effective_input.max_fanout);
              // Padding on one tier cannot price the corridor sharing of a later merge.
              const bool compare_all_tiers = effective_input.source.preserved_cell && before_size > fanout * fanout;
              unsigned tier_limit = before_size > fanout * fanout ? 2U : 1U;
              for (unsigned tier_step = 1U; tier_step <= tier_limit; ++tier_step) {
                if (tier_step != 1U) {
                  auto next_cohorts = levelCohorts(active, trial_nodes, effective_input.source.polarity, timing->stageDelay(), structural_offset, true);
                  level = TreeLevel{.cohorts = std::move(next_cohorts.loads)};
                  if (!BuildTreeLevel(effective_input, *timing, routing, trial_placement, trial_nodes, level, trial_work, price_trunk_depth,
                                      state.compress_trunks)) {
                    break;
                  }
                }
                const auto previous_size = active.size();
                if (!ascend(effective_input, *timing, routing, trial_placement, level, active, trial_nodes, stats, budget) || active.size() >= previous_size) {
                  break;
                }
                frontiers += "->" + std::to_string(active.size());
                const auto tier_frontiers = frontiers;
                const auto tier_size = trial_nodes.size();
                // The alternate tier inherits the depth of a measured legal
                // trunk. Its shortest geometry can have a much longer path.
                if (geometric_close(compare_all_tiers ? incumbent.geometric_depth : 0U, compare_all_tiers ? &incumbent.best->metrics : nullptr)) {
                  const auto& direct_metrics = incumbent.best->metrics;
                  const auto& tier = state.best->metrics;
                  const auto buffers = [](const auto& metrics) { return metrics.internal_fanouts.size() + metrics.leaf_fanouts.size(); };
                  const bool keep_tier = KeepLowerCostTier(tier, direct_metrics, timing->stageDelay(), effective_input.target_skew_ns);
                  // Saving cells and wire justifies pricing the last
                  // compact tier even when this tier already improved timing.
                  if (ExtendCompactTierSearch(tier_step, tier_limit, active.size(), fanout, buffers(tier) < buffers(direct_metrics),
                                              tier.routed_wirelength_um < direct_metrics.routed_wirelength_um)) {
                    ++tier_limit;
                  }
                  CTSLOG.info(Loc::current(), "Geometric handoff comparison: root=", effective_input.root_net->get_name(), ", direct_frontier=", before_size,
                              ", tier_frontier=", active.size(), ", direct_depth=", direct_metrics.max_path_depth, ", tier_depth=", tier.max_path_depth,
                              ", direct_buffers=", buffers(direct_metrics), ", tier_buffers=", buffers(tier),
                              ", direct_wire_um=", direct_metrics.routed_wirelength_um, ", tier_wire_um=", tier.routed_wirelength_um,
                              ", direct_skew_ns=", direct_metrics.skewNs(), ", tier_skew_ns=", tier.skewNs(),
                              ", direct_latest_ns=", direct_metrics.arrival_max_ns, ", tier_latest_ns=", tier.arrival_max_ns,
                              ", direct_area_um2=", direct_metrics.buffer_area_um2, ", tier_area_um2=", tier.buffer_area_um2,
                              ", direct_generated_depth=", direct_metrics.max_generated_depth, ", tier_generated_depth=", tier.max_generated_depth,
                              ", tier_step=", tier_step, ", tier_limit=", tier_limit, ", incumbent_tiers=", incumbent_tiers, ", retained_tier=", keep_tier);
                  if (keep_tier) {
                    if (tier_step == tier_limit) {
                      ascent_rounds += tier_step;
                      return false;
                    }
                    incumbent_nodes.assign(trial_nodes.begin() + count_before, trial_nodes.begin() + tier_size);
                    incumbent_nodes.insert(incumbent_nodes.end(), std::make_move_iterator(trial_nodes.begin() + tier_size),
                                           std::make_move_iterator(trial_nodes.end()));
                    incumbent = state.takeTier();
                    incumbent_frontiers = frontiers;
                    incumbent_active = active;
                    incumbent_stats = stats;
                    incumbent_tiers = tier_step;
                  } else if (tier.routed_wirelength_um >= direct_metrics.routed_wirelength_um
                             && (compare_all_tiers ? tier.max_path_depth >= direct_metrics.max_path_depth : buffers(tier) >= buffers(direct_metrics))) {
                    // A rejected tier with neither shorter routes nor a
                    // shallower path has bought no additional physical reach.
                    // Keep the legal direct route instead of rebuilding
                    // another complete partition of the same corridors.
                    break;
                  }
                }
                trial_nodes.resize(tier_size);
                frontiers = tier_frontiers;
                state = {.price_driven_source = incumbent.price_driven_source};
              }
              trial_nodes.resize(count_before);
              trial_nodes.insert(trial_nodes.end(), std::make_move_iterator(incumbent_nodes.begin()), std::make_move_iterator(incumbent_nodes.end()));
              frontiers = std::move(incumbent_frontiers);
              active = std::move(incumbent_active);
              stats = incumbent_stats;
              state = std::move(incumbent);
              ascent_rounds += incumbent_tiers;
              return false;
            }
            rejected_frontier = active.size();
          }
        }
        if (built) {
          if (!fits_source && level.clusters[0].size() + level.clusters[1].size() < std::size_t{2U} * root_fanout_budget) {
            considerFrontierClosure(effective_input, routing, trial_placement, *timing, active, trial_nodes, trial_work, &level, state);
          }
          if (CanCloseFrontier(active.size(), root_fanout_budget)
              && advanceDirectedFrontier(effective_input, *timing, routing, trial_placement, level, active, trial_nodes, cohorts.deferred_built, true, budget,
                                         state.cache.get(), radial)) {
            if (sparse_progress()) {
              share_sparse();
            }
            return true;
          }
          if (ascend(effective_input, *timing, routing, trial_placement, level, active, trial_nodes, stats, budget, radial)) {
            const std::size_t after_size = active.size();
            // Advance the isolated branches together only when merging shrinks
            // the frontier by no more than one fanout fraction.
            if (!advance_isolated && sparse_progress() && share_sparse()) {
              return true;
            }
            if (after_size > root_fanout_budget && sparse_progress()
                && (share_corridors || (before_size - after_size) * effective_input.max_fanout < before_size)) {
              const FrontierReach reach(effective_input, *timing, routing, frontierLengthBound(trial_placement, active, trial_nodes));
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
                  if (!active.contains(std::pair{trial_nodes[id].load.arrival_max_ns, id})) {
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
              advanceIsolatedCandidates(effective_input, *timing, routing, trial_placement, reach, active, trial_nodes, isolated, source_legs, false, true,
                                        state.cache.get(), share_corridors && isolated.size() > root_fanout_budget ? &guided_hops : nullptr);
              used_shared_corridor |= guided_hops != 0U;
              if (zeno_rounds++ == 0U) {
                first_zeno_round = ascent_rounds + 1U;
              }
              max_zeno_hops = std::max(max_zeno_hops, trial_nodes.size() - before_hops);
            }
            return true;
          }
        }
        if (share_sparse()) {
          return true;
        }
        return advanceDirectedFrontier(effective_input, *timing, routing, trial_placement, level, active, trial_nodes, cohorts.deferred_built, false, budget,
                                       state.cache.get(), radial);
      };
      // A fixed source and macro access detours can make an upper branch a full
      // stage later. Grow the earlier cohort before adding delay to that branch.
      auto cohorts = levelCohorts(active, trial_nodes, effective_input.source.polarity, timing->stageDelay(), structural_offset || driven_macro_frontier, true);
      const bool deferred_built = cohorts.deferred_built;
      const bool deferred_existing = cohorts.deferred_existing;
      bool deferred_entrance = false;
      if (radial) {
        const auto direct_entrance = [&](std::size_t id) {
          const auto& entry = trial_nodes[id];
          const auto& load = entry.load;
          return entry.height >= radial->depth && load.kind == LoadKind::kBuiltBuffer && load.polarity == effective_input.source.polarity
                 && ManhattanDbu(effective_input.source.point, load.access_geom.point) <= radial->source_um * routing.rc().dbu_per_um
                 && trial_placement.sourceDistanceUm(load) <= radial->source_um;
        };
        for (auto& cohort : cohorts.loads) {
          deferred_entrance |= std::erase_if(cohort, direct_entrance) != 0U;
        }
      }
      bool advanced = try_ascend(std::move(cohorts));
      if (!advanced && deferred_entrance) {
        advanced = try_ascend(levelCohorts(active, trial_nodes, effective_input.source.polarity, timing->stageDelay(), deferred_built, true));
      }
      if (!advanced && deferred_built) {
        advanced = try_ascend(levelCohorts(active, trial_nodes, effective_input.source.polarity, timing->stageDelay(), false, true));
      }
      if (!advanced && deferred_existing) {
        advanced = try_ascend(levelCohorts(active, trial_nodes, effective_input.source.polarity, timing->stageDelay(), false, false));
      }
      if (!advanced) {
        break;
      }
      // Retries with other arrival cohorts belong to the same round.
      previous_sparse = current_sparse;
      ++ascent_rounds;
      frontiers += "->" + std::to_string(active.size());
    }
    const auto ascent_s = std::chrono::duration<double>(std::chrono::steady_clock::now() - ascent_started - state.closure_time).count();
    CTSLOG.info(Loc::current(), "Clock cluster ascent: root=", effective_input.root_net->get_name(),
                ", closure_s=", std::chrono::duration<double>(state.closure_time).count(), ", ascent_s=", ascent_s, ", zeno_rounds=", zeno_rounds,
                ", max_zeno_hops=", max_zeno_hops, ", guided_trunk_hops=", guided_hops);
    selectBestClosure(state, effective_input.target_skew_ns, timing->stageDelay());
    if (!state.best) {
      stalled = std::move(active);
    }
  };

  std::optional<AscentTrial> local_pull;
  if (compare_pull_budgets && !wire_limited) {
    local_pull.emplace(AscentTrial{.nodes = nodes});
    // Compare load-span and full-reach pulls under the same sizing
    // objective. Depth-priced drivers compete in their own trial below.
    trial_ascent(*local_pull, frontier, TrunkPullBudget::kLoadSpan);
  }
  const bool keep_start = try_intermediate_pull || compare_trunk_drivers;
  AscentTrial full_pull{.nodes = keep_start ? nodes : std::move(nodes)};
  const auto leaf_prefix = full_pull.nodes.size();
  if (local_pull && local_pull->closure.cache) {
    full_pull.closure.cache = std::move(local_pull->closure.cache);
    ResetRootClosureFrontier(*full_pull.closure.cache);
  }
  trial_ascent(full_pull, frontier, TrunkPullBudget::kRadialSlack);
  if (!full_pull.closure.best && !full_pull.tried_geometric_trunk && full_pull.used_shared_corridor && (!local_pull || !local_pull->closure.best)) {
    full_pull.nodes.resize(leaf_prefix);
    full_pull = AscentTrial{.nodes = std::move(full_pull.nodes)};
    trial_ascent(full_pull, frontier, TrunkPullBudget::kRadialSlack, false, nullptr, std::nullopt, false, false);
  }
  full_pull.closure.cache.reset();
  // Compare independently certified complete closures before retaining
  // intermediate moves, whose local wire savings can change later merges.
  const auto better = [&](const AscentTrial& candidate, const AscentTrial& incumbent) {
    if (!candidate.closure.best || !incumbent.closure.best) {
      return candidate.closure.best.has_value();
    }
    if (crowded_driven_source) {
      return betterFrontierClosure(*candidate.closure.best, *incumbent.closure.best, candidate.closure, effective_input.target_skew_ns, timing->stageDelay());
    }
    const auto depth = [](const AscentTrial& trial) { return std::ranges::max(trial.closure.best->metrics.depths); };
    if (independent_routes && depth(candidate) != depth(incumbent)) {
      return depth(candidate) < depth(incumbent);
    }
    if (independent_routes && routing.hasPinAccessObstructions()) {
      const auto& trial = candidate.closure.best->metrics;
      const auto& current = incumbent.closure.best->metrics;
      const bool balanced = balancesDepth(trial, current);
      if (balanced || balancesDepth(current, trial)) {
        return balanced;
      }
    }
    return BetterClosure(*candidate.closure.best, *incumbent.closure.best, effective_input.target_skew_ns, true, timing->stageDelay());
  };
  auto* winner_ptr = &full_pull;
  std::string_view pull_name = "radial_slack";
  work.nearest_queries += full_pull.work.nearest_queries;
  work.candidates_scored += full_pull.work.candidates_scored;
  if (local_pull) {
    work.nearest_queries += local_pull->work.nearest_queries;
    work.candidates_scored += local_pull->work.candidates_scored;
    if (better(*local_pull, full_pull)) {
      winner_ptr = &*local_pull;
      pull_name = "load_span";
    }
  }
  // A complete geometric merge has already compared the direct and
  // regional tiers. Do not rebuild the same wire-limited forest under
  // each leaf-pull, promotion and depth-recovery policy.
  const bool merged_trunk = full_pull.tried_geometric_trunk && full_pull.closure.best.has_value();
  std::optional<AscentTrial> bounded_pull;
  if (!merged_trunk && independent_routes && try_intermediate_pull) {
    const DriverPlacement bounded_leaves(*timing, routing, input.placementEnvironment(), input.source.point, input.max_slew_ns, input.source.pin_layers,
                                         DriverPlacement::TrunkAnchors::kSourceFacing, input.prepared_placement, DriverPlacement::ExteriorPull::kBoundedLeaves,
                                         independent_routes);
    bounded_pull.emplace(AscentTrial{.nodes = nodes});
    trial_ascent(*bounded_pull, frontier, TrunkPullBudget::kRadialSlack, false, &bounded_leaves);
    bounded_pull->closure.cache.reset();
    work.nearest_queries += bounded_pull->work.nearest_queries;
    work.candidates_scored += bounded_pull->work.candidates_scored;
    if (better(*bounded_pull, *winner_ptr)) {
      winner_ptr = &*bounded_pull;
      pull_name = "bounded_leaves";
    }
  }
  std::optional<AscentTrial> deficit_pull;
  if (!merged_trunk && independent_routes && try_intermediate_pull && routing.hasPinAccessObstructions()
      && (!winner_ptr->closure.best || std::ranges::max(winner_ptr->closure.best->metrics.depths) > physical_depth)) {
    deficit_pull.emplace(AscentTrial{.nodes = nodes});
    auto deficit_frontier = frontier;
    std::optional<RadialPullCoverage> radial;
    if (winner_ptr->closure.best && !radial_frontier.empty()) {
      auto ids = radial_frontier;
      const auto& incumbent = *winner_ptr->closure.best;
      const auto incumbent_depth = std::ranges::max(incumbent.metrics.depths);
      if (incumbent_depth > 1U) {
        radial = PullRadialDeficitLeaves(effective_input, *timing, routing, placement, deficit_pull->nodes, ids, incumbent_depth - 1U, incumbent.roots.size());
      }
      if (radial && radial->moved != 0U) {
        deficit_frontier.clear();
        for (const auto id : ids) {
          deficit_frontier.emplace(deficit_pull->nodes[id].load.arrival_max_ns, id);
        }
        CTSLOG.info(Loc::current(), "UnifiedCluster deficit ascent: root=", effective_input.root_net->get_name(), ", depth=", radial->depth,
                    ", moved_frontier_drivers=", radial->moved);
      }
    }
    trial_ascent(*deficit_pull, std::move(deficit_frontier), TrunkPullBudget::kRadialDeficit, false, nullptr, radial);
    deficit_pull->closure.cache.reset();
    work.nearest_queries += deficit_pull->work.nearest_queries;
    work.candidates_scored += deficit_pull->work.candidates_scored;
    if (deficit_pull->closure.best
        && (!winner_ptr->closure.best
            || std::ranges::max(deficit_pull->closure.best->metrics.depths) < std::ranges::max(winner_ptr->closure.best->metrics.depths))) {
      winner_ptr = &*deficit_pull;
      pull_name = "radial_deficit";
    }
  }
  std::optional<AscentTrial> intermediate_pull;
  if (!merged_trunk && try_intermediate_pull) {
    intermediate_pull.emplace(AscentTrial{.nodes = compare_trunk_drivers ? nodes : std::move(nodes)});
    trial_ascent(*intermediate_pull, compare_trunk_drivers ? frontier : std::move(frontier), TrunkPullBudget::kIntermediateReach);
    work.nearest_queries += intermediate_pull->work.nearest_queries;
    work.candidates_scored += intermediate_pull->work.candidates_scored;
    const auto no_regression = [](const ClusterSynthMetrics& candidate, const ClusterSynthMetrics& incumbent) {
      return std::ranges::max(candidate.depths) <= std::ranges::max(incumbent.depths) && candidate.weighted_arrival_sum_ns <= incumbent.weighted_arrival_sum_ns
             && candidate.buffer_area_um2 <= incumbent.buffer_area_um2 && candidate.skewNs() <= incumbent.skewNs();
    };
    if (better(*intermediate_pull, *winner_ptr)
        && (!winner_ptr->closure.best || no_regression(intermediate_pull->closure.best->metrics, winner_ptr->closure.best->metrics))) {
      winner_ptr = &*intermediate_pull;
      pull_name = "intermediate_reach";
    }
  }
  const bool can_compress = !merged_trunk && compare_trunk_drivers && effective_input.source.default_port_cap_budget && ideal_port_waveform;
  std::optional<AscentTrial> promoted_closure;
  if (can_compress && compact_placement && routing.hasTrackPromotion() && routing.hasPinAccessObstructions() && winner_ptr->closure.best
      && std::ranges::max(winner_ptr->closure.best->metrics.depths) > physical_depth + 1.0) {
    // Allow one shared branch level above the fanout and reach lower
    // bound. A deeper incumbent warrants a second partition on the
    // capacity plane with the original, pin-access-certified leaf forest.
    const DriverPlacement promoted(*timing, routing, input.placementEnvironment(), input.source.point, input.max_slew_ns, input.source.pin_layers,
                                   DriverPlacement::TrunkAnchors::kSourceFacing, input.prepared_placement,
                                   DriverPlacement::ExteriorPull::kBoundedLeavesAndTrunks, true, DriverPlacement::TrunkAccess::kPromotedPartition);
    promoted_closure.emplace(AscentTrial{.nodes = nodes});
    trial_ascent(*promoted_closure, frontier, TrunkPullBudget::kLoadSpan, false, &promoted, std::nullopt, true);
    if (promoted_closure->closure.best && std::ranges::max(promoted_closure->closure.best->metrics.depths) > physical_depth + 1.0) {
      AscentTrial stronger{.nodes = nodes};
      trial_ascent(stronger, frontier, TrunkPullBudget::kLoadSpan, true, &promoted, std::nullopt, true);
      auto& current = *promoted_closure;
      const double drive_step
          = std::ranges::min(timing->masters() | std::views::transform([](const MasterTiming& master) { return master.driver.liberty.area_um2; }));
      if (stronger.closure.best
          && PrefersDepthCompression(stronger.closure.best->metrics, current.closure.best->metrics, drive_step, effective_input.target_skew_ns)) {
        stronger.work.nearest_queries += current.work.nearest_queries;
        stronger.work.candidates_scored += current.work.candidates_scored;
        current = std::move(stronger);
      } else {
        current.work.nearest_queries += stronger.work.nearest_queries;
        current.work.candidates_scored += stronger.work.candidates_scored;
      }
    }
    promoted_closure->closure.cache.reset();
    work.nearest_queries += promoted_closure->work.nearest_queries;
    work.candidates_scored += promoted_closure->work.candidates_scored;
    const auto& trial = promoted_closure->closure.best;
    const auto& incumbent = winner_ptr->closure.best->metrics;
    if (trial && std::ranges::max(trial->metrics.depths) <= std::ranges::max(incumbent.depths)
        && trial->metrics.skewNs() <= std::max(incumbent.skewNs(), input.target_skew_ns) && trial->metrics.arrival_max_ns <= incumbent.arrival_max_ns
        && trial->metrics.routed_wirelength_um <= incumbent.routed_wirelength_um && trial->metrics.buffer_area_um2 <= incumbent.buffer_area_um2) {
      winner_ptr = &*promoted_closure;
      pull_name = "promoted_contraction";
    }
  }
  std::optional<AscentTrial> depth_trial;
  std::optional<AscentTrial> promoted_deficit;
  if (promoted_closure && winner_ptr->closure.best && std::ranges::max(winner_ptr->closure.best->metrics.depths) > physical_depth + 1.0) {
    const auto& incumbent = *winner_ptr->closure.best;
    const auto limit = std::ranges::max(incumbent.metrics.depths) - 1U;
    const DriverPlacement promoted(*timing, routing, input.placementEnvironment(), input.source.point, input.max_slew_ns, input.source.pin_layers,
                                   DriverPlacement::TrunkAnchors::kSourceFacing, input.prepared_placement,
                                   DriverPlacement::ExteriorPull::kBoundedLeavesAndTrunks, true, DriverPlacement::TrunkAccess::kPromotedPartition);
    promoted_deficit.emplace(AscentTrial{.nodes = nodes});
    auto seed = radial_frontier;
    const auto reach = PullRadialDeficitLeaves(effective_input, *timing, routing, promoted, promoted_deficit->nodes, seed, limit, incumbent.roots.size());
    auto active = frontier;
    if (reach && reach->moved != 0U) {
      active.clear();
      for (const auto id : seed) {
        active.emplace(promoted_deficit->nodes[id].load.arrival_max_ns, id);
      }
    }
    trial_ascent(*promoted_deficit, std::move(active), TrunkPullBudget::kRadialDeficit, true, &promoted, reach, true);
    promoted_deficit->closure.cache.reset();
    work.nearest_queries += promoted_deficit->work.nearest_queries;
    work.candidates_scored += promoted_deficit->work.candidates_scored;
    const auto& trial = promoted_deficit->closure.best;
    const double stage_area
        = std::ranges::min(timing->masters() | std::views::transform([](const MasterTiming& master) { return master.driver.liberty.area_um2; }));
    if (trial && trial->metrics.routed_wirelength_um <= incumbent.metrics.routed_wirelength_um
        && PrefersDepthCompression(trial->metrics, incumbent.metrics, stage_area, input.target_skew_ns)) {
      winner_ptr = &*promoted_deficit;
      pull_name = "promoted_depth_deficit";
    }
  }
  // Long-reach sizing already prices the upstream pin cost and driver
  // response at every merge. A geometric trunk is then staged by physical
  // reach, independently of the fanout-only depth selector.
  if (compare_trunk_drivers && !(wire_limited && merged_trunk)
      && (!winner_ptr->closure.best || std::ranges::max(winner_ptr->closure.best->metrics.depths) > physical_depth)) {
    depth_trial.emplace(AscentTrial{.nodes = can_compress ? nodes : std::move(nodes)});
    // Estimate reachable depth with physical RC and full-track trunk
    // limits, retaining pin-access obstructions. As in promoted recovery,
    // price the complete projection at the allocated parent/child sites.
    const DriverPlacement depth_placement(*timing, routing, input.placementEnvironment(), input.source.point, input.max_slew_ns, input.source.pin_layers,
                                          DriverPlacement::TrunkAnchors::kSourceFacing, input.prepared_placement, DriverPlacement::ExteriorPull::kUnrestricted,
                                          independent_routes, DriverPlacement::TrunkAccess::kDepthReach, sizing);
    trial_ascent(*depth_trial, can_compress ? frontier : std::move(frontier), TrunkPullBudget::kRadialSlack, true, &depth_placement);
    depth_trial->closure.cache.reset();
    work.nearest_queries += depth_trial->work.nearest_queries;
    work.candidates_scored += depth_trial->work.candidates_scored;
    if (depth_trial->closure.best) {
      const auto& candidate = depth_trial->closure.best->metrics;
      const auto* incumbent = winner_ptr->closure.best ? &winner_ptr->closure.best->metrics : nullptr;
      const auto accepts_depth = [&]() {
        if (incumbent == nullptr) {
          return true;
        }
        const auto candidate_depth = std::ranges::max(candidate.depths);
        const auto incumbent_depth = std::ranges::max(incumbent->depths);
        if (!(candidate_depth < incumbent_depth && candidate.arrival_max_ns <= incumbent->arrival_max_ns
              && candidate.weighted_arrival_sum_ns * candidate.buffer_area_um2 <= incumbent->weighted_arrival_sum_ns * incumbent->buffer_area_um2)) {
          return false;
        }
        if (incumbent->skewNs() <= input.target_skew_ns) {
          return candidate.skewNs() <= input.target_skew_ns;
        }
        const double latest_gain = incumbent->arrival_max_ns - candidate.arrival_max_ns;
        const double saved_delay = static_cast<double>(incumbent_depth - candidate_depth) * timing->stageDelay();
        return candidate.skewNs() - incumbent->skewNs() <= std::min(latest_gain, saved_delay);
      };
      const bool accept = crowded_driven_source ? better(*depth_trial, *winner_ptr) : accepts_depth();
      CTSLOG.info(Loc::current(), "Clock upper trunk selection: root=", input.root_net->get_name(), ", depth=", std::ranges::max(candidate.depths),
                  ", area_um2=", candidate.buffer_area_um2, ", skew_ns=", candidate.skewNs(), ", latest_ns=", candidate.arrival_max_ns,
                  ", mean_ns=", candidate.weighted_arrival_sum_ns / candidate.terminal_count, ", retained=", accept);
      if (accept) {
        winner_ptr = &*depth_trial;
        pull_name = "depth_priced_drivers";
      }
    }
  }
  const auto shared_depth_bound
      = promoted_closure && !radial_frontier.empty()
            ? std::max(physical_depth, static_cast<double>(TargetRadialDepth(input, *timing, routing, radial_seed, radial_frontier))) + 1.0
            : physical_depth + 1.0;
  std::optional<AscentTrial> promoted_recovery;
  std::optional<DriverPlacement> recovery_placement;
  if (promoted_closure && winner_ptr->closure.best && std::ranges::max(winner_ptr->closure.best->metrics.depths) > shared_depth_bound) {
    // Rebuild the hierarchy on the capacity plane while continuing to
    // certify every fixed receiver on its access plane.
    const auto& promoted
        = recovery_placement.emplace(*timing, routing, input.placementEnvironment(), input.source.point, input.max_slew_ns, input.source.pin_layers,
                                     DriverPlacement::TrunkAnchors::kSourceFacing, input.prepared_placement, DriverPlacement::ExteriorPull::kUnrestricted,
                                     independent_routes, DriverPlacement::TrunkAccess::kPromotedReach);
    auto& recovery = promoted_recovery.emplace();
    auto active = seed_frontier(recovery.nodes);
    TreeLevel recovery_leaves{.cohorts = leaves.cohorts};
    if (BuildTreeLevel(effective_input, *timing, routing, promoted, recovery.nodes, recovery_leaves, recovery.work)
        && ascend(effective_input, *timing, routing, promoted, recovery_leaves, active, recovery.nodes, recovery.pulls, TrunkPullBudget::kPromotedReach)) {
      trial_ascent(recovery, std::move(active), TrunkPullBudget::kPromotedReach, false, &promoted);
    }
    recovery.closure.cache.reset();
    work.nearest_queries += recovery.work.nearest_queries;
    work.candidates_scored += recovery.work.candidates_scored;
    if (recovery.closure.best) {
      const auto& candidate = recovery.closure.best->metrics;
      const auto& incumbent = winner_ptr->closure.best->metrics;
      const auto depth = std::ranges::max(candidate.depths);
      const bool accept = depth <= shared_depth_bound && candidate.weighted_arrival_sum_ns < incumbent.weighted_arrival_sum_ns
                          && candidate.arrival_max_ns <= incumbent.arrival_max_ns && candidate.buffer_area_um2 <= incumbent.buffer_area_um2;
      CTSLOG.info(Loc::current(), "Clock promoted depth recovery: root=", input.root_net->get_name(), ", frontiers=", recovery.frontiers,
                  ", target_depth=", shared_depth_bound, ", depth=", depth, ", area_um2=", candidate.buffer_area_um2,
                  ", mean_ns=", candidate.weighted_arrival_sum_ns / candidate.terminal_count, ", latest_ns=", candidate.arrival_max_ns,
                  ", skew_ns=", candidate.skewNs(), ", wirelength_um=", candidate.routed_wirelength_um, ", retained=", accept);
      if (accept) {
        winner_ptr = &recovery;
        pull_name = "promoted_depth_recovery";
      }
    }
  }
  std::optional<AscentTrial> compression;
  const bool recovered_depth = promoted_recovery && winner_ptr == &*promoted_recovery;
  if (can_compress && !recovered_depth && winner_ptr->closure.best && std::ranges::max(winner_ptr->closure.best->metrics.depths) > physical_depth) {
    compression.emplace();
    const auto directional = independent_routes && routing.hasTrackPromotion() && routing.hasPinAccessObstructions()
                                 ? std::optional<DriverPlacement>(std::in_place, *timing, routing, input.placementEnvironment(), input.source.point,
                                                                  input.max_slew_ns, input.source.pin_layers, DriverPlacement::TrunkAnchors::kSourceFacing,
                                                                  input.prepared_placement, DriverPlacement::ExteriorPull::kBoundedLeavesAndTrunks,
                                                                  independent_routes, DriverPlacement::TrunkAccess::kPromotedDirections)
                                 : std::nullopt;
    if (directional) {
      // Reconsider the partition using directional upper reach. Fixed
      // terminals still require their measured lower-plane connections.
      auto seed = seed_frontier(compression->nodes);
      TreeLevel directional_leaves{.cohorts = leaves.cohorts};
      if (BuildTreeLevel(effective_input, *timing, routing, *directional, compression->nodes, directional_leaves, compression->work)
          && ascend(effective_input, *timing, routing, *directional, directional_leaves, seed, compression->nodes, compression->pulls,
                    TrunkPullBudget::kRadialSlack)) {
        LoadGroup ids;
        ids.reserve(seed.size());
        for (const auto& [arrival, id] : seed) {
          ids.push_back(id);
        }
        const auto& best = *winner_ptr->closure.best;
        const auto depth = std::ranges::max(best.metrics.depths) - 1U;
        const auto coverage = PullRadialDeficitLeaves(effective_input, *timing, routing, *directional, compression->nodes, ids, depth, best.roots.size());
        if (coverage && coverage->moved > 0U) {
          seed.clear();
          for (const auto id : ids) {
            seed.emplace(compression->nodes[id].load.arrival_max_ns, id);
          }
        }
        trial_ascent(*compression, std::move(seed), TrunkPullBudget::kRadialDeficit, true, &*directional, coverage);
      }
    } else {
      compression->nodes = std::move(nodes);
      trial_ascent(*compression, std::move(frontier), TrunkPullBudget::kDepthCompression, true);
    }
    compression->closure.cache.reset();
    work.nearest_queries += compression->work.nearest_queries;
    work.candidates_scored += compression->work.candidates_scored;
    if (compression->closure.best) {
      const auto& candidate = compression->closure.best->metrics;
      const auto& incumbent = winner_ptr->closure.best->metrics;
      // The freed stage can fund stronger drivers. Bound that investment by
      // the area of the smallest characterized buffer.
      const double area_allowance
          = std::ranges::min(timing->masters() | std::views::transform([](const MasterTiming& master) { return master.driver.liberty.area_um2; }));
      const bool accept = PrefersDepthCompression(candidate, incumbent, area_allowance, input.target_skew_ns);
      CTSLOG.info(Loc::current(), "Clock depth compression: root=", input.root_net->get_name(), ", depth=", std::ranges::max(candidate.depths),
                  ", area_um2=", candidate.buffer_area_um2, ", mean_ns=", candidate.weighted_arrival_sum_ns / candidate.terminal_count,
                  ", latest_ns=", candidate.arrival_max_ns, ", retained=", accept);
      if (accept) {
        winner_ptr = &*compression;
        pull_name = "depth_compression";
      }
    }
  }
  auto& winner = *winner_ptr;
  CTSLOG.info(Loc::current(), "UnifiedCluster frontiers: root=", effective_input.root_net->get_name(), ", frontiers=", winner.frontiers,
              ", trunk_pull=", pull_name, ", priced_frontiers=", winner.closure.priced_frontiers, ", pruned_frontiers=", winner.closure.pruned_frontiers);
  const auto& rejections = winner.closure.direct_rejections;
  CTSLOG.info(Loc::current(), "UnifiedCluster direct closure rejections: root=", effective_input.root_net->get_name(), ", fanout=", rejections.fanout,
              ", polarity=", rejections.polarity, ", route=", rejections.route, ", cap=", rejections.cap, ", projected_cap=", rejections.projected_cap,
              ", driver_model=", rejections.driver_model, ", driver_slew=", rejections.driver_slew, ", child_slew=", rejections.child_slew);
  LoadGroup stalled_roots;
  if (!winner.closure.best && effective_input.report_failure && !winner.tried_geometric_trunk) {
    stalled_roots.reserve(winner.stalled.size());
    for (const auto& [arrival, id] : winner.stalled) {
      stalled_roots.push_back(id);
    }
    winner.closure.best = RecoverSourceClosure(effective_input, routing, placement, *timing, winner.nodes, stalled_roots);
    winner.closure.best_before = winner.nodes.size();
  }
  if (winner.closure.best) {
    pulls += winner.pulls;
    auto result = materializeBestClosure(effective_input, routing, placement, *timing, winner.nodes, winner.closure, work, metrics, pulls,
                                         can_compress && !recovered_depth, radial_seed, radial_frontier, recovered_depth ? &*recovery_placement : nullptr,
                                         align_boundaries);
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

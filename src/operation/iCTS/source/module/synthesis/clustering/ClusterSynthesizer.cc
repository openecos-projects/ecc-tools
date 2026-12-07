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

#include <algorithm>
#include <array>
#include <cmath>
#include <iterator>
#include <limits>
#include <optional>
#include <set>
#include <string>
#include <unordered_set>
#include <utility>

#include "ClusterTree.hh"
#include "Logger.hh"
#include "config/Config.hh"

namespace icts::clustering {
namespace {

constexpr double kClosureTolerance = 1e-9;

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
  if (input.root_net == nullptr || input.root_net->get_driver() == nullptr || input.loads.empty() || input.masters.empty()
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
  if (!std::ranges::all_of(input.obstructions.horizontal_blocked, valid_obstruction)
      || !std::ranges::all_of(input.obstructions.vertical_blocked, valid_obstruction)) {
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

using ArrivalFrontier = std::set<std::pair<double, std::size_t>>;

struct AscentCohorts
{
  std::array<LoadGroup, 2U> loads;
  bool deferred_built = false;
};

auto levelCohorts(const ArrivalFrontier& frontier, std::span<const ClusterNode> nodes, Polarity source_polarity, double stage_delay, bool defer_built)
    -> AscentCohorts
{
  const auto is_hub = [&](const auto& entry) -> bool { return nodes[entry.second].load.kind == LoadKind::kBuiltBuffer; };
  const auto first_hub = std::ranges::find_if(frontier, is_hub);
  const auto last_hub = std::ranges::find_if(frontier.rbegin(), frontier.rend(), is_hub);
  AscentCohorts cohorts;
  for (const auto& [arrival, id] : frontier) {
    const auto& load = nodes[id].load;
    if (first_hub != frontier.end() && load.polarity == source_polarity) {
      // A preserved branch may already set the late frontier.
      if (load.kind == LoadKind::kExistingClockBranch && arrival > last_hub->first && arrival - first_hub->first >= stage_delay) {
        continue;
      }
      if (defer_built && load.kind == LoadKind::kBuiltBuffer && arrival >= first_hub->first + stage_delay) {
        cohorts.deferred_built = true;
        continue;
      }
    }
    const auto phase = load.polarity == Polarity::kInverted ? 1U : 0U;
    cohorts.loads[phase].push_back(id);
  }
  return cohorts;
}

auto ascend(const RouteEstimator& routing, const DriverPlacement& placement, TreeLevel& level, ArrivalFrontier& frontier, std::vector<ClusterNode>& nodes,
            DriverAnchorPullStats& pulls, bool copy_on_write, double target_skew_ns) -> bool
{
  const auto before = nodes.size();
  std::array<LoadGroup, 2U> parents;
  for (std::size_t phase = 0U; phase < level.cohorts.size(); ++phase) {
    parents[phase].reserve(level.clusters[phase].size());
    for (auto& cluster : level.clusters[phase]) {
      parents[phase].push_back(AppendCluster(nodes, cluster, level.cohorts[phase]));
    }
  }
  if (nodes.size() == before) {
    return false;
  }
  for (std::size_t phase = 0U; phase < level.cohorts.size(); ++phase) {
    for (const auto id : level.cohorts[phase]) {
      frontier.erase({nodes[id].load.arrival_max_ns, id});
    }
    for (const auto id : parents[phase]) {
      if (id >= before) {
        PullDriverAnchors(routing, placement, nodes, id, pulls, copy_on_write, target_skew_ns);
      }
      frontier.emplace(nodes[id].load.arrival_max_ns, id);
    }
  }
  return true;
}

auto advanceStalledFrontier(const ClusterSynthInput& input, const StageTimingModel& timing, const RouteEstimator& routing, const DriverPlacement& placement,
                            const std::array<LoadGroup, 2U>& cohorts, ArrivalFrontier& frontier, std::vector<ClusterNode>& nodes, bool early_only) -> bool
{
  const auto before = nodes.size();
  for (const auto& cohort : cohorts) {
    for (const auto id : cohort) {
      const auto load = nodes[id].load;
      if (!frontier.contains({load.arrival_max_ns, id})) {
        continue;
      }
      using RoutedPeer = std::pair<double, std::size_t>;
      std::vector<RoutedPeer> pair_peers;
      const auto measure_peer = [&](std::size_t peer) -> std::optional<RoutedPeer> {
        if (peer == id || peer >= before || nodes[peer].load.polarity != load.polarity) {
          return std::nullopt;
        }
        const auto route = routing.measure(load.access_geom.point, std::span(&nodes[peer].load, 1U));
        if (route) {
          return RoutedPeer{route->wirelength_um, peer};
        }
        return std::nullopt;
      };
      const auto add_pair_peer = [&](std::size_t peer) -> void {
        if (const auto routed = measure_peer(peer)) {
          pair_peers.push_back(*routed);
        }
      };
      if (early_only) {
        for (const auto peer : cohort) {
          const auto arrival = nodes[peer].load.arrival_max_ns;
          if (std::abs(arrival - load.arrival_max_ns) < timing.stageDelay() && frontier.contains({arrival, peer})) {
            add_pair_peer(peer);
          }
        }
      } else {
        for (const auto& [arrival, peer] : frontier) {
          add_pair_peer(peer);
        }
      }
      std::ranges::sort(pair_peers);
      bool joined = false;
      for (const auto& [distance, peer] : pair_peers) {
        const std::array loads{load, nodes[peer].load};
        if (auto driver = placement.select(loads, input.source.polarity)) {
          const std::array members{id, peer};
          PlacedCluster cluster{{0U, 1U}, std::move(driver)};
          frontier.erase({load.arrival_max_ns, id});
          frontier.erase({nodes[peer].load.arrival_max_ns, peer});
          const auto parent = AppendCluster(nodes, cluster, members);
          frontier.emplace(nodes[parent].load.arrival_max_ns, parent);
          joined = true;
          break;
        }
      }
      if (joined) {
        continue;
      }

      std::optional<RoutedPeer> junction_peer;
      if (!pair_peers.empty()) {
        junction_peer = pair_peers.front();
      }
      if (early_only) {
        for (const auto& [arrival, peer] : frontier) {
          if (const auto routed = measure_peer(peer); routed && (!junction_peer || *routed < *junction_peer)) {
            junction_peer = routed;
          }
        }
      }
      std::optional<DriverChoice> driver;
      if (junction_peer) {
        const auto point = nodes[junction_peer->second].load.access_geom.point;
        const auto junction = RectilinearJunction(input.source.point, load.access_geom.point, point);
        driver = AdvanceIsolatedLoad(input, routing, placement, timing, load, junction);
        if (driver) {
          // The median is source-facing in L1 geometry. Verify that placement
          // and macro detours preserve that progress.
          const auto original = routing.measure(input.source.point, std::span(&load, 1U), input.source.pin_layers);
          const auto upstream = routing.measure(input.source.point, std::span(&driver->load, 1U), input.source.pin_layers);
          if (!original || !upstream || upstream->wirelength_um >= original->wirelength_um) {
            driver.reset();
          }
        }
      }
      if (!driver) {
        driver = AdvanceIsolatedLoad(input, routing, placement, timing, load, input.source.point);
      }
      if (driver) {
        frontier.erase({load.arrival_max_ns, id});
        PlacedCluster cluster{{0U}, std::move(driver)};
        const auto parent = AppendCluster(nodes, cluster, std::span(&id, 1U));
        frontier.emplace(nodes[parent].load.arrival_max_ns, parent);
      }
    }
  }
  return nodes.size() > before;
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
};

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
  const auto before = nodes.size();
  if (auto closed = CloseTree(input, routing, placement, timing, nodes, roots, work, level, &state.direct_rejections)) {
    const auto suffix = nodes.begin() + static_cast<std::ptrdiff_t>(before);
    const bool mixed = closed->candidate_kind.starts_with("mixed_");
    if (!CanCloseFrontier(frontier.size(), EffectiveRootMaxFanout(input))) {
      if (!state.best_two_stage || BetterClosure(*closed, state.best_two_stage->tree)) {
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
    if (!state.best || BetterClosure(*closed, *state.best)) {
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

auto selectBestClosure(ClosureSelectionState& state) -> void
{
  if (state.best && state.best_legal_mixed && !state.best->candidate_kind.starts_with("mixed_")
      && state.best_legal_mixed->metrics.arrival_max_ns < state.best->metrics.arrival_max_ns - kClosureTolerance
      && state.best_legal_mixed->metrics.buffer_area_um2 < state.best->metrics.buffer_area_um2 - kClosureTolerance) {
    state.best = std::move(state.best_legal_mixed);
    state.best_suffix = std::move(state.best_legal_mixed_suffix);
    state.best_before = state.best_legal_mixed_before;
    state.best_mixed.reset();
  }
  // Compare the side branch with the completed greedy search. Mixed-closure
  // protection can otherwise drop a wide tree before a later direct tree wins.
  if (state.best_two_stage && (!state.best || BetterClosure(state.best_two_stage->tree, *state.best))) {
    state.best = std::move(state.best_two_stage->tree);
    state.best_suffix = std::move(state.best_two_stage->suffix);
    state.best_before = state.best_two_stage->before;
  }
}

auto materializeBestClosure(const ClusterSynthInput& input, std::vector<ClusterNode>& nodes, ClosureSelectionState& state, const AssignmentWork& work,
                            ClusterSynthMetrics* metrics, DriverAnchorPullStats& pulls) -> ClockBuildResult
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

auto ClusterSynthesizer::build(const ClusterSynthInput& input, ClusterSynthMetrics* metrics, DriverAnchorPullStats* clock_pulls) -> ClockBuildResult
{
  if (metrics != nullptr) {
    *metrics = {};
  }
  if (!validInput(input)) {
    return failure("invalid unified clock clustering input");
  }
  const auto root_fanout_budget = EffectiveRootMaxFanout(input);
  if (root_fanout_budget == 0U) {
    return failure("root net ignore loads leave no fanout budget for clock synthesis");
  }
  const auto timing = StageTimingModel::calibrate(input.masters, input.route_rc, input.max_cap_pf, input.max_slew_ns);
  if (!timing) {
    return failure("no Liberty buffer provides a self-consistent reference slew");
  }
  CTSLOG.info(Loc::current(), "TierTimingModel: root=", input.root_net->get_name(), ", reference_slew_ns=", timing->referenceSlew().front(),
              ", stage_delay_ns=", timing->stageDelay(), ", robust_slew_limit_ns=", timing->robustSlewLimit());
  for (const auto& master : timing->masters()) {
    CTSLOG.info(Loc::current(), "TierTimingModel master: root=", input.root_net->get_name(), ", master=", master.driver.liberty.cell_master,
                ", safe_cap_pf=", master.safe_cap_pf, ", safe_wirelength_um=", master.safe_wirelength_um);
  }
  const RouteEstimator routing(input.route_rc, input.obstructions, input.pin_access_obstructions, input.occupancy, input.technology);
  const DriverPlacement placement(*timing, routing, input.placement, input.source.point, input.max_slew_ns, input.source.pin_layers);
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
          || !ascend(routing, placement, leaves, frontier, nodes, pulls, false, effective_input.target_skew_ns))) {
    return failure("raw clock loads have no DRV-legal leaf stage");
  }

  ClosureSelectionState state;
  auto frontiers = std::to_string(frontier.size());
  while (!frontier.empty()) {
    const bool fits_source = frontier.size() <= root_fanout_budget;
    if (fits_source) {
      considerFrontierClosure(effective_input, routing, placement, *timing, frontier, nodes, work, nullptr, state);
      if (frontier.size() == 1U) {
        break;
      }
    }
    // Price source closures alongside ascent while the greedy level is available.
    const auto try_ascend = [&](AscentCohorts cohorts) -> bool {
      TreeLevel level{.cohorts = std::move(cohorts.loads)};
      if (BuildTreeLevel(effective_input, *timing, routing, placement, nodes, level, work)) {
        if (!fits_source && level.clusters[0].size() + level.clusters[1].size() < std::size_t{2U} * root_fanout_budget) {
          considerFrontierClosure(effective_input, routing, placement, *timing, frontier, nodes, work, &level, state);
        }
        if (ascend(routing, placement, level, frontier, nodes, pulls,
                   state.best.has_value() || state.best_legal_mixed.has_value() || state.best_two_stage.has_value(), effective_input.target_skew_ns)) {
          return true;
        }
      }
      return advanceStalledFrontier(effective_input, *timing, routing, placement, level.cohorts, frontier, nodes, cohorts.deferred_built);
    };
    auto cohorts = levelCohorts(frontier, nodes, effective_input.source.polarity, timing->stageDelay(), true);
    const bool deferred_built = cohorts.deferred_built;
    if (!try_ascend(std::move(cohorts))
        && (!deferred_built || !try_ascend(levelCohorts(frontier, nodes, effective_input.source.polarity, timing->stageDelay(), false)))) {
      break;
    }
    frontiers += "->" + std::to_string(frontier.size());
  }
  selectBestClosure(state);
  CTSLOG.info(Loc::current(), "UnifiedCluster frontiers: root=", effective_input.root_net->get_name(), ", frontiers=", frontiers);
  CTSLOG.info(Loc::current(), "UnifiedCluster direct closure rejections: root=", effective_input.root_net->get_name(),
              ", fanout=", state.direct_rejections.fanout, ", polarity=", state.direct_rejections.polarity, ", route=", state.direct_rejections.route,
              ", cap=", state.direct_rejections.cap, ", driver_model=", state.direct_rejections.driver_model,
              ", driver_slew=", state.direct_rejections.driver_slew, ", child_slew=", state.direct_rejections.child_slew);
  if (state.best) {
    return materializeBestClosure(effective_input, nodes, state, work, metrics, pulls);
  }
  return failure("no polarity-compatible, DRV-legal FLUTE clock tree could be closed");
}

}  // namespace icts::clustering

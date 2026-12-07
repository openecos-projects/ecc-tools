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
/** @file DelayOpt.cc @brief Electrical margin and critical-path shortening. */
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <numeric>
#include <tuple>
#include <utility>
#include <vector>

#include "ClockTreeModel.hh"

namespace icts::optimization {
namespace {

auto lateEdgeSum(const TimingWindow& window) -> double
{
  double sum = 0.0;
  for (const auto state : {2U, 3U}) {
    if ((window.valid & (1U << state)) != 0U) {
      sum += window.max[state];
    }
  }
  return std::isfinite(sum) ? sum : std::numeric_limits<double>::infinity();
}

auto minLateSlack(const TimingWindow& clock, const TimingWindow& stage) -> double
{
  double slack = std::numeric_limits<double>::infinity();
  for (const auto state : {2U, 3U}) {
    if ((clock.valid & stage.valid & (1U << state)) != 0U) {
      slack = std::min(slack, clock.max[state] - stage.max[state]);
    }
  }
  return slack;
}

auto midpoint(const Point<int>& a, const Point<int>& b) -> Point<int>
{
  return {std::midpoint(a.get_x(), b.get_x()), std::midpoint(a.get_y(), b.get_y())};
}

auto marginObjective(const ClockTreeModel& tree, NodeId id) -> std::optional<Objective>
{
  const auto& stage = tree.nodes()[id];
  if (std::max({stage.cap_pf, stage.timing_cap_pf, stage.full_track_trunk_load_pf}) > stage.cap_limit_pf || tree.utilization(id, false) > 1.0) {
    return Objective::kMargin;
  }
  return tree.lateOutputSlew(id) > tree.environment().robust_slew_limit_ns ? std::optional{Objective::kSlewMargin} : std::nullopt;
}

auto relieveElectricalOnce(ClockTreeModel& tree, NodeId id, Objective objective, bool repair) -> bool
{
  const auto* cell = tree.nodes()[id].cell;
  for (const auto& master : tree.environment().masters) {
    if (cell != nullptr && master.liberty.area_um2 > cell->area_um2 && tree.resize(id, master, objective)) {
      return true;
    }
  }
  // Try placement after sizing. The family transition target does not justify an extra stage.
  if (objective == Objective::kSlewMargin) {
    const auto& stage = tree.nodes()[id];
    const auto farthest
        = *std::ranges::max_element(stage.children, {}, [&](NodeId child) -> double { return icts::ManhattanDbu(stage.output, tree.nodes()[child].input); });
    const auto target = tree.nodes()[farthest].input;
    return tree.move(id, target, std::nullopt, objective) || tree.move(id, midpoint(stage.output, target), std::nullopt, objective);
  }
  // Start with a coherent distal group. A smaller cut can leave enough
  // capacitance or fanout headroom on the receiving stage or the parent.
  const auto branch = tree.nodes()[id];
  auto children = branch.children;
  std::ranges::sort(children, {},
                    [&](NodeId child) -> std::pair<double, NodeId> { return {icts::ManhattanDbu(branch.output, tree.nodes()[child].input), child}; });
  const auto far = tree.nodes()[children.back()].input;
  const bool leaf = tree.leaf(id);
  const double unlimited = std::numeric_limits<double>::infinity();
  for (std::size_t count = (children.size() + 1U) / 2U; count > 0U; count /= 2U) {
    const auto group = std::span<const NodeId>(children).last(count);
    if (leaf && tree.splitLeaf(id, group, far, objective)) {
      return true;
    }
    if ((!leaf || children.size() == 1U || repair) && tree.insert(id, group, midpoint(branch.output, far), objective, unlimited)) {
      return true;
    }
  }
  return false;
}

auto relieveElectrical(ClockTreeModel& tree, NodeId id) -> void
{
  const auto& stage = tree.nodes()[id];
  if (!stage.edit_net || stage.cap_limit_pf <= 0.0 || stage.children.empty()) {
    return;
  }
  const auto objective = marginObjective(tree, id);
  if (!objective) {
    return;
  }
  if (*objective == Objective::kSlewMargin) {
    const auto& environment = tree.environment();
    for (std::size_t attempt = 0; attempt < environment.masters.size() && tree.lateOutputSlew(id) > environment.robust_slew_limit_ns; ++attempt) {
      if (!relieveElectricalOnce(tree, id, *objective, false)) {
        break;
      }
    }
    return;
  }
  const bool repair = tree.utilization(id, false) > 1.0;
  const auto max_attempts = repair ? stage.children.size() + tree.environment().masters.size() : 1U;
  for (std::size_t attempt = 0; attempt < max_attempts; ++attempt) {
    if (!relieveElectricalOnce(tree, id, *objective, repair) || !repair || tree.utilization(id, false) <= 1.0) {
      return;
    }
  }
}

auto tryReparent(ClockTreeModel& tree, NodeId child, Objective objective) -> bool
{
  const auto parent = tree.nodes()[child].parent;
  const auto ancestor = tree.nodes()[parent].parent;
  if (ancestor == kNoNode || !tree.nodes()[child].generated || tree.nodes()[parent].children.size() < 2U) {
    return false;
  }
  if (tree.reparent(child, ancestor, objective)) {
    return true;
  }
  const auto& point = tree.nodes()[child].input;
  const auto cutoff = tree.window(ancestor).latest();
  std::vector<std::pair<double, NodeId>> peers;
  for (const auto peer : tree.nodes()[ancestor].children) {
    if (peer != parent && tree.nodes()[peer].generated && !tree.leaf(peer) && tree.window(peer).latest() < cutoff) {
      peers.emplace_back(icts::ManhattanDbu(point, tree.nodes()[peer].output), peer);
    }
  }
  std::ranges::sort(peers);
  return std::ranges::any_of(peers, [&](const auto& peer) -> bool { return tree.reparent(child, peer.second, objective); });
}

auto relieveCriticalLoad(ClockTreeModel& tree, NodeId id) -> void
{
  const auto stage = tree.nodes()[id];
  if (!stage.edit_net || stage.cap_limit_pf <= 0.0 || std::max(stage.cap_pf, stage.timing_cap_pf) <= stage.cap_limit_pf) {
    return;
  }
  const auto cutoff = tree.window().latest() - tree.environment().target_ns;
  std::vector<NodeId> early;
  for (const auto child : stage.children) {
    if (tree.nodes()[child].reconnect && tree.window(child).latest() < cutoff) {
      early.push_back(child);
    }
  }
  std::ranges::sort(early, {},
                    [&](NodeId child) -> std::pair<double, NodeId> { return {-icts::ManhattanDbu(stage.output, tree.nodes()[child].input), child}; });
  for (const auto child : early) {
    if (tree.window(child).latest() < tree.window().latest() - tree.environment().target_ns && tryReparent(tree, child, Objective::kCriticalMargin)
        && std::max(tree.nodes()[id].cap_pf, tree.nodes()[id].timing_cap_pf) <= tree.nodes()[id].cap_limit_pf) {
      return;
    }
  }
  const auto refreshed_cutoff = tree.window().latest() - tree.environment().target_ns;
  std::erase_if(early, [&](NodeId child) -> bool { return tree.nodes()[child].parent != id || tree.window(child).latest() >= refreshed_cutoff; });
  if (early.empty()) {
    return;
  }
  const auto anchor = tree.nodes()[early.front()].input;
  for (std::size_t count = early.size(); count > 0U; count /= 2U) {
    const auto group = std::span<const NodeId>(early).first(count);
    const bool accepted = tree.leaf(id)
                              ? tree.splitLeaf(id, group, anchor, Objective::kCriticalDelay)
                              : tree.insert(id, group, midpoint(stage.output, anchor), Objective::kCriticalDelay, std::numeric_limits<double>::infinity());
    if (accepted) {
      return;
    }
  }
}

auto shortenFork(ClockTreeModel& tree, NodeId id) -> void
{
  const auto stage = tree.nodes()[id];
  if (stage.children.empty() || tree.leaf(id)) {
    return;
  }
  const auto clock = tree.window();
  const auto late = *std::ranges::min_element(stage.children, {}, [&](NodeId child) -> std::pair<double, double> {
    const auto window = tree.window(child);
    return {minLateSlack(clock, window), -window.latest()};
  });
  const auto target = tree.nodes()[late].input;
  if (stage.parent != kNoNode) {
    const auto median = tree.medianAnchor(stage.parent, stage.children);
    if (median != target
        && (tree.move(id, median, std::nullopt, Objective::kCriticalDelay)
            || tree.move(id, midpoint(stage.output, median), std::nullopt, Objective::kCriticalDelay))) {
      tryReparent(tree, late, Objective::kCriticalDelay);
      return;
    }
  }
  for (const double fraction : {1.0, 0.5}) {
    const Point<int> anchor{static_cast<int>(std::lround(std::lerp(stage.output.get_x(), target.get_x(), fraction))),
                            static_cast<int>(std::lround(std::lerp(stage.output.get_y(), target.get_y(), fraction)))};
    if (tree.move(id, anchor, std::nullopt, Objective::kCriticalDelay)) {
      break;
    }
  }
  tryReparent(tree, late, Objective::kCriticalDelay);
}

auto mergeSiblingRepeaters(ClockTreeModel& tree, NodeId parent) -> void
{
  const auto clock = tree.window();
  std::vector<NodeId> repeaters;
  for (const auto id : tree.nodes()[parent].children) {
    const auto& stage = tree.nodes()[id];
    if (stage.active && stage.generated && stage.children.size() == 1U && !tree.leaf(id) && minLateSlack(clock, tree.window(id)) > kTimingEpsilonNs) {
      repeaters.push_back(id);
    }
  }
  for (std::size_t first = 0U; first < repeaters.size(); ++first) {
    for (std::size_t second = first + 1U; second < repeaters.size(); ++second) {
      if (tree.merge(repeaters[first], repeaters[second], Objective::kCriticalDelay)
          || tree.merge(repeaters[second], repeaters[first], Objective::kCriticalDelay)) {
        return;
      }
    }
  }
}

struct TrunkRejection
{
  NodeId net = kNoNode;
  std::size_t revision = 0;
};

struct StagePrices
{
  NodeId id;
  Signal signal;
  double cap_pf = 0.0;
  double timing_pf = 0.0;
  double reserve_pf = 0.0;
  std::vector<std::pair<const FastStaLibertyCell*, std::optional<CouplingResponse>>> masters;
  std::vector<TrunkRejection> rejected;
};

}  // namespace

auto ClockTreeModel::recoverCouplingSensitivity() -> double
{
  const auto masters = environment().masters;
  const auto* routing = environment().routing;
  const bool spatial = routing != nullptr && routing->hasSpatialCoupling();
  SizingCache cache;
  std::vector<StagePrices> stages;
  for (const auto id : stageIds()) {
    const auto& stage = _nodes[id];
    if (stage.generated && stage.resize && !stage.balancing && stage.cell != nullptr && stage.placement) {
      stages.push_back({.id = id, .signal = {}, .masters = {}, .rejected = std::vector<TrunkRejection>(masters.size())});
    }
  }
  std::vector<std::size_t> revisions(_nodes.size());
  double reduced_ns = 0.0;
  for (;;) {
    const double latest = window().latest();
    std::vector<std::tuple<bool, double, double, std::size_t, std::size_t, double>> candidates;
    for (std::size_t i = 0; i < stages.size(); ++i) {
      auto& prices = stages[i];
      const auto id = prices.id;
      const auto& stage = _nodes[id];
      if ((spatial ? stage.route_load_reserve_pf <= 0.0 : stage.timing_cap_pf <= stage.cap_pf)
          || !wireDominates(id, stage.cap_pf + stage.route_load_reserve_pf)) {
        continue;
      }
      if (prices.signal != stage.signal || prices.cap_pf != stage.cap_pf || prices.timing_pf != stage.timing_cap_pf
          || prices.reserve_pf != stage.route_load_reserve_pf) {
        prices.signal = stage.signal;
        prices.cap_pf = stage.cap_pf;
        prices.timing_pf = stage.timing_cap_pf;
        prices.reserve_pf = stage.route_load_reserve_pf;
        prices.masters.clear();
      }
      const auto response = [&](const FastStaLibertyCell& cell) -> std::optional<CouplingResponse> {
        for (const auto& [master, value] : prices.masters) {
          if (master == &cell) {
            return value;
          }
        }
        return prices.masters.emplace_back(&cell, routeLoadResponse(id, cell)).second;
      };
      const auto before = response(*stage.cell);
      if (!before) {
        continue;
      }
      const double slack = latest - window(id).latest();
      const double excess_risk = std::max(0.0, before->delay_penalty_ns - slack);
      if (excess_risk == 0.0 && slack >= environment().target_ns) {
        continue;
      }
      for (std::size_t index = 0U; index < masters.size(); ++index) {
        const auto& master = masters[index];
        const double added_area = master.liberty.area_um2 - stage.cell->area_um2;
        const auto& blocked = prices.rejected[index];
        if ((blocked.net != kNoNode && revisions[blocked.net] == blocked.revision) || added_area <= 0.0 || !canResize(id, master)) {
          continue;
        }
        const auto after = response(master.liberty);
        if (after && before->output_slew_ns - after->output_slew_ns > kTimingEpsilonNs) {
          const double reduction = before->delay_penalty_ns - after->delay_penalty_ns;
          if (reduction > kTimingEpsilonNs) {
            candidates.emplace_back(excess_risk == 0.0, -reduction / added_area, -excess_risk, i, index, before->delay_penalty_ns);
          }
        }
      }
    }
    std::ranges::sort(candidates);
    const auto accepted = std::ranges::find_if(candidates, [&](const auto& candidate) -> bool {
      const auto& [has_headroom, efficiency, risk, i, index, before_ns] = candidate;
      auto& stage = stages[i];
      cache.rejected_trunk = kNoNode;
      if (!applyResize(stage.id, masters[index], Objective::kLoadedSlewMargin, nullptr, &cache)) {
        if (cache.rejected_trunk != kNoNode) {
          stage.rejected[index] = {cache.rejected_trunk, revisions[cache.rejected_trunk]};
        }
        return false;
      }
      // This pass only resizes in place. A changed driver or receiver can
      // invalidate a physical capacitance rejection on exactly these nets.
      ++revisions[stage.id];
      ++revisions[_nodes[stage.id].parent];
      reduced_ns += before_ns - routeLoadResponse(stage.id, masters[index].liberty).value().delay_penalty_ns;
      return true;
    });
    if (accepted == candidates.end()) {
      return reduced_ns;
    }
  }
}

auto RepairClockDrv(ClockTreeModel& tree) -> void
{
  for (const auto id : tree.stageIds()) {
    if (tree.utilization(id, false) > 1.0) {
      relieveElectrical(tree, id);
    }
  }
}

auto OptimizeClockDelay(ClockTreeModel& tree, bool size_for_coupling, std::string_view clock, unsigned checkpoint) -> CouplingSizingResult
{
  for (unsigned round = 0U; round < 2U; ++round) {
    for (const auto id : tree.stageIds()) {
      relieveElectrical(tree, id);
    }
  }
  if (!size_for_coupling) {
    StraightenClockChains(tree, Objective::kStraighten);
  }
  struct NodeSnapshot
  {
    bool active = false;
    NodeId parent = kNoNode;
    Point<int> input;
    Point<int> output;
    std::size_t child_count = 0U;
  };
  std::vector<NodeSnapshot> baseline_nodes;
  const std::size_t edits_before = tree.edits();
  if (!size_for_coupling) {
    const auto& current = tree.nodes();
    baseline_nodes.reserve(current.size());
    for (const auto& node : current) {
      baseline_nodes.push_back({node.active, node.parent, node.input, node.output, node.children.size()});
    }
  }
  tree.strengthenDelayCuts(clock, checkpoint);
  for (double previous = std::numeric_limits<double>::infinity(); lateEdgeSum(tree.window()) < previous - kTimingEpsilonNs;) {
    const auto clock_window = tree.window();
    previous = lateEdgeSum(clock_window);
    const auto stages = tree.stageIds();
    std::vector<std::tuple<double, double, NodeId>> criticality;
    criticality.reserve(stages.size());
    for (const auto id : stages) {
      const auto window = tree.window(id);
      criticality.emplace_back(minLateSlack(clock_window, window), -window.latest(), id);
    }
    std::ranges::sort(criticality);
    // Recheck both late frontiers after each edit.
    for (const auto& [slack, latest, id] : criticality) {
      if (!tree.nodes()[id].active || minLateSlack(tree.window(), tree.window(id)) > kTimingEpsilonNs) {
        continue;
      }
      relieveCriticalLoad(tree, id);
      const bool generated = tree.nodes()[id].generated;
      if (generated && (tree.bypass(id, Objective::kCriticalDelay) || tree.bypassWithParentRecenter(id, Objective::kCriticalDelay))) {
        continue;
      }
      mergeSiblingRepeaters(tree, id);
      if (!generated) {
        continue;
      }
      shortenFork(tree, id);
      // Prefer the smallest strength increase that improves the clock.
      const auto* cell = tree.nodes()[id].cell;
      for (const auto& master : tree.environment().masters) {
        if (master.liberty.area_um2 > cell->area_um2 && tree.resize(id, master, Objective::kCriticalDelay)) {
          break;
        }
      }
    }
  }
  if (!size_for_coupling && tree.edits() > edits_before) {
    const auto& updated = tree.nodes();
    std::vector<std::uint8_t> touched(updated.size(), 0U);
    const auto mark = [&](NodeId id) -> void {
      if (id < touched.size()) {
        touched[id] = 1U;
      }
    };
    for (NodeId id = 0U; id < updated.size(); ++id) {
      if (id >= baseline_nodes.size()) {
        mark(id);
        mark(updated[id].parent);
        continue;
      }
      const auto& prev = baseline_nodes[id];
      const auto& cur = updated[id];
      if (cur.active != prev.active || cur.parent != prev.parent || cur.input != prev.input || cur.output != prev.output
          || cur.children.size() != prev.child_count) {
        mark(id);
        mark(prev.parent);
        mark(cur.parent);
      }
    }
    StraightenClockChains(tree, Objective::kStraighten, touched);
  }
  return size_for_coupling ? RecoverCouplingMargin(tree) : CouplingSizingResult{};
}

auto RecoverCouplingMargin(ClockTreeModel& tree) -> CouplingSizingResult
{
  const double before_funding = tree.area();
  const auto edits_before = tree.edits();
  FundLoadedSlewRecovery(tree);
  const double after_funding = tree.area();
  const auto funding_count = tree.edits() - edits_before;
  const double reduction_ns = tree.recoverCouplingSensitivity();
  return {.funding_downsizes = funding_count,
          .freed_area_um2 = before_funding - after_funding,
          .sensitivity_upsizes = tree.edits() - edits_before - funding_count,
          .spent_area_um2 = tree.area() - after_funding,
          .sensitivity_reduced_ns = reduction_ns};
}

}  // namespace icts::optimization

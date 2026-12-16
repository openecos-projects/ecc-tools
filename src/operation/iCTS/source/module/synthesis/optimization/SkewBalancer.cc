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
/** @file SkewBalancer.cc @brief Balance early clock branches within the area budget. */
#include <algorithm>
#include <cmath>
#include <optional>
#include <span>
#include <tuple>
#include <utility>
#include <vector>

#include "ClockTreeModel.hh"
#include "Logger.hh"

namespace icts::optimization {
namespace {

auto towards(const Point<int>& from, const Point<int>& to, double fraction) -> Point<int>
{
  return {static_cast<int>(std::lround(std::lerp(from.get_x(), to.get_x(), fraction))),
          static_cast<int>(std::lround(std::lerp(from.get_y(), to.get_y(), fraction)))};
}

auto balanceForks(ClockTreeModel& tree) -> void
{
  std::vector<std::pair<double, NodeId>> forks;
  for (const auto id : tree.stageIds()) {
    const auto& branch = tree.nodes()[id];
    if (branch.children.size() >= 2U && !tree.leaf(id)) {
      forks.emplace_back(-tree.window(id).skew(), id);
    }
  }
  std::ranges::sort(forks);
  for (const auto& [skew, id] : forks) {
    if (tree.window().skew() <= tree.environment().target_ns) {
      return;
    }
    const auto stage = tree.nodes()[id];
    if (stage.children.size() < 2U || tree.leaf(id) || tree.window(id).skew() <= tree.environment().target_ns) {
      continue;
    }
    const auto slow = *std::ranges::max_element(stage.children, {}, [&](NodeId child) -> double { return tree.window(child).latest(); });
    if (!std::isfinite(tree.window(slow).latest())) {
      continue;
    }
    const auto target = tree.nodes()[slow].input;
    for (const double fraction : {1.0, 0.5}) {
      if (tree.move(id, towards(stage.output, target, fraction), std::nullopt, Objective::kBalance)) {
        break;
      }
    }
    if (tree.window().skew() <= tree.environment().target_ns) {
      return;
    }
    if (stage.parent == kNoNode || tree.reparent(slow, stage.parent)) {
      continue;
    }
    auto parents = tree.nodes()[stage.parent].children;
    std::erase(parents, id);
    std::ranges::sort(parents, {},
                      [&](NodeId parent) -> std::pair<double, NodeId> { return {icts::ManhattanDbu(target, tree.nodes()[parent].output), parent}; });
    for (const auto parent : parents) {
      if (tree.reparent(slow, parent)) {
        break;
      }
    }
  }
}

auto isEarly(const ClockTreeModel& tree, NodeId id, const TimingWindow& clock, const CoupledTimingWindows& coupled, double required_slack_ns) -> bool
{
  const auto branch = tree.window(id);
  const auto& environment = tree.environment();
  const auto& exposed = coupled.branch_windows[id];
  const auto& late_limit = coupled.padding_limits.empty() ? coupled.clock : coupled.padding_limits[id];
  bool early = false;
  for (std::size_t state = 2; state < 4; ++state) {
    const auto bit = 1U << state;
    if ((branch.valid & clock.valid & bit) == 0U) {
      continue;
    }
    if ((late_limit.valid & bit) == 0U) {
      return false;
    }
    const double limit = std::isfinite(late_limit.max[state]) ? late_limit.max[state] : clock.max[state];
    if ((exposed.valid & bit) == 0U || exposed.max[state] >= limit - required_slack_ns) {
      return false;
    }
    early = early || branch.min[state] < clock.max[state] - environment.target_ns;
  }
  return early;
}

struct PaddingSite
{
  NodeId parent;
  std::vector<NodeId> group;
};

auto deficit(const ClockTreeModel& tree, const TimingWindow& clock, const TimingWindow& branch_window) -> double
{
  double worst = 0.0;
  for (std::size_t state = 2U; state < branch_window.min.size(); ++state) {
    if ((branch_window.valid & clock.valid & (1U << state)) != 0U) {
      worst = std::max(worst, clock.max[state] - tree.environment().target_ns - branch_window.min[state]);
    }
  }
  return worst;
}

auto downsizeEarlyFrontier(ClockTreeModel& tree) -> void
{
  const auto clock = tree.window();
  const auto coupled = tree.coupledTimingWindows();
  std::vector<std::pair<double, NodeId>> order;
  for (const auto id : tree.stageIds()) {
    const auto& stage = tree.nodes()[id];
    if (stage.generated && stage.resize && isEarly(tree, id, clock, coupled, 0.0)) {
      order.emplace_back(-deficit(tree, clock, tree.window(id)), id);
    }
  }
  std::ranges::sort(order);
  for (const auto& [gap, id] : order) {
    if (tree.window().skew() <= tree.environment().target_ns) {
      break;
    }
    DownsizeEarlyBranch(tree, id);
  }
}

auto limitingDeficit(const TimingWindow& clock, const TimingWindow& branch_window, double target_ns) -> double
{
  const double worst_skew = clock.skew();
  for (std::size_t state = 2U; state < clock.min.size(); ++state) {
    if ((clock.valid & branch_window.valid & (1U << state)) != 0U && clock.max[state] - clock.min[state] >= worst_skew - kTimingEpsilonNs
        && branch_window.min[state] <= clock.min[state] + kTimingEpsilonNs) {
      return worst_skew - target_ns;
    }
  }
  return 0.0;
}

using PaddingPriority = std::tuple<double, double, std::size_t>;

auto paddingPriority(const ClockTreeModel& tree, const TimingWindow& clock, const PaddingSite& site) -> PaddingPriority
{
  const auto& env = tree.environment();
  double pin_cap = 0.0;
  double benefit = 0.0;
  double worst = 0.0;
  for (const auto id : site.group) {
    const auto branch_window = tree.window(id);
    const double gap = deficit(tree, clock, branch_window);
    pin_cap += tree.nodes()[id].pin_cap_pf;
    benefit += gap * static_cast<double>(branch_window.endpoints);
    worst = std::max(worst, limitingDeficit(clock, branch_window, env.target_ns));
  }
  const auto master = std::ranges::find_if(env.masters, [&](const auto& candidate) -> bool {
    const auto& cell = candidate.liberty;
    return cell.timing_arc.positive_unate && cell.area_um2 > 0.0 && pin_cap <= env.cap_limit_pf
           && (cell.output_cap_limit_pf <= 0.0 || pin_cap <= cell.output_cap_limit_pf);
  });
  // Pin capacitance gives a lower bound on the area needed at the site.
  const double leverage = master == env.masters.end() ? 0.0 : benefit / master->liberty.area_um2;
  return {-worst, -leverage, tree.depth(site.parent)};
}

auto splitPaddingSite(const ClockTreeModel& tree, PaddingSite site, std::vector<PaddingSite>& pending) -> void
{
  const auto x = [&](NodeId child) -> int { return tree.nodes()[child].input.get_x(); };
  const auto y = [&](NodeId child) -> int { return tree.nodes()[child].input.get_y(); };
  const auto xs = std::ranges::minmax_element(site.group, {}, x);
  const auto ys = std::ranges::minmax_element(site.group, {}, y);
  const bool horizontal = static_cast<double>(x(*xs.max)) - x(*xs.min) >= static_cast<double>(y(*ys.max)) - y(*ys.min);
  std::ranges::sort(site.group, {}, [&](NodeId child) -> std::tuple<int, int, NodeId> {
    return horizontal ? std::tuple{x(child), y(child), child} : std::tuple{y(child), x(child), child};
  });
  const auto middle = site.group.begin() + static_cast<std::ptrdiff_t>(site.group.size() / 2U);
  pending.push_back({site.parent, {middle, site.group.end()}});
  site.group.erase(middle, site.group.end());
  pending.push_back(std::move(site));
}

auto insertAtBestAnchor(ClockTreeModel& tree, const TimingWindow& clock, const PaddingSite& site, std::span<const TimingWindow> limits, double area_ceiling,
                        std::vector<NodeId>& late_overflow) -> bool
{
  const auto largest = *std::ranges::max_element(site.group, {}, [&](NodeId id) -> double {
    const auto branch_window = tree.window(id);
    return deficit(tree, clock, branch_window) * static_cast<double>(branch_window.endpoints);
  });
  const auto& parent = tree.nodes()[site.parent];
  const auto source = parent.output;
  const auto receiver = tree.nodes()[largest].input;
  const auto midpoint = towards(source, receiver, 0.5);
  // Changing the anchor shares wire load differently between the drivers.
  // Compare the legal placements by how much timing deficit one stage clears.
  std::vector anchors{midpoint};
  if (receiver != midpoint) {
    anchors.push_back(receiver);
  }
  if (!parent.balancing && source != midpoint && source != receiver) {
    anchors.push_back(source);
  }
  std::optional<ClockTreeModel> best;
  std::tuple<double, double, double> best_score;
  for (const auto& anchor : anchors) {
    if (anchor == source && parent.balancing) {
      continue;
    }
    auto trial = tree;
    std::vector<NodeId> overflow;
    if (!trial.insert(site.parent, site.group, anchor, Objective::kPadding, area_ceiling, limits, &overflow)) {
      if (!overflow.empty() && (late_overflow.empty() || overflow.size() < late_overflow.size())) {
        late_overflow = std::move(overflow);
      }
      continue;
    }
    const auto& pad = trial.nodes().back();
    const bool same_origin = parent.placement && pad.placement && parent.placement->origin == pad.placement->origin;
    if ((same_origin && (source != receiver || anchor == source)) || (source != receiver && pad.input == source)) {
      continue;
    }
    double remaining = 0.0;
    for (const auto id : site.group) {
      remaining = std::max(remaining, deficit(trial, clock, trial.window(id)));
    }
    const auto score = std::tuple{trial.window().skew(), remaining, trial.area()};
    if (!best || score < best_score) {
      best_score = score;
      best = std::move(trial);
    }
  }
  if (best) {
    tree = std::move(*best);
  }
  return best.has_value();
}

auto padEarlyFrontier(ClockTreeModel& tree, const TimingWindow& clock, double area_ceiling) -> bool
{
  const auto coupled = tree.coupledTimingWindows();
  std::vector<PaddingSite> pending;
  for (const auto id : tree.stageIds()) {
    const auto& stage = tree.nodes()[id];
    if (!stage.edit_net || tree.leaf(id)) {
      continue;
    }
    std::vector<NodeId> group;
    for (const auto child : stage.children) {
      const auto& branch = tree.nodes()[child];
      if (branch.generated && branch.reconnect && isEarly(tree, child, clock, coupled, tree.environment().min_stage_delay_ns)) {
        group.push_back(child);
      }
    }
    if (!group.empty()) {
      pending.push_back({id, std::move(group)});
    }
  }

  while (!pending.empty()) {
    const auto best = std::ranges::min_element(pending, {}, [&](const auto& site) -> PaddingPriority { return paddingPriority(tree, clock, site); });
    // A group's other early branches may share a pad, but the group must
    // reach an endpoint on the clock's limiting skew boundary.
    if (std::get<0>(paddingPriority(tree, clock, *best)) >= 0.0) {
      break;
    }
    auto site = std::move(*best);
    pending.erase(best);
    std::vector<NodeId> late_overflow;
    if (insertAtBestAnchor(tree, clock, site, coupled.padding_limits, area_ceiling, late_overflow)) {
      return true;
    }
    if (!late_overflow.empty()) {
      std::erase_if(site.group, [&](NodeId child) -> bool { return std::ranges::find(late_overflow, child) != late_overflow.end(); });
      pending.push_back(std::move(site));
    } else if (site.group.size() > 1U) {
      splitPaddingSite(tree, std::move(site), pending);
    }
  }
  return false;
}

auto figureOfMerit(const ClockTreeModel& tree) -> double
{
  const auto timing = tree.window();
  return (timing.latest() + timing.skew()) * tree.area();
}

}  // namespace

auto BalanceClockSkew(ClockTreeModel& tree, double area_ceiling, std::string_view clock_name, unsigned checkpoint) -> void
{
  for (unsigned round = 0U; round < 2U && tree.window().skew() > tree.environment().target_ns; ++round) {
    const auto before = tree.edits();
    balanceForks(tree);
    if (before == tree.edits()) {
      break;
    }
  }
  if (tree.window().skew() > tree.environment().target_ns) {
    downsizeEarlyFrontier(tree);
  }
  if (tree.window().skew() <= tree.environment().target_ns || tree.area() >= area_ceiling) {
    return;
  }
  auto best_tree = tree;
  auto best_fom = figureOfMerit(tree);
  // Rebuild the sites and their priorities after each change to the clock window.
  for (auto clock = tree.window(); clock.skew() > tree.environment().target_ns && tree.area() < area_ceiling; clock = tree.window()) {
    if (!padEarlyFrontier(tree, clock, area_ceiling)) {
      break;
    }
    const auto fom = figureOfMerit(tree);
    if (fom < best_fom) {
      best_tree = tree;
      best_fom = fom;
    }
  }
  const auto skew = tree.window().skew();
  const auto fom = figureOfMerit(tree);
  if (fom > best_fom + kFigureOfMeritTolerance) {
    CTSLOG.info(Loc::current(), "Unified padding rollback: checkpoint=", checkpoint, ", clock=", clock_name,
                ", stages=", tree.nodes().size() - best_tree.nodes().size(), ", area_saved_um2=", tree.area() - best_tree.area(),
                ", skew_before_ps=", skew * 1000.0, ", skew_retained_ps=", best_tree.window().skew() * 1000.0, ", fom_saved_ns_um2=", fom - best_fom);
    tree = std::move(best_tree);
  }
}

}  // namespace icts::optimization

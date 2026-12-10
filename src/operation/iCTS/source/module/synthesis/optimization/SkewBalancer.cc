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
auto CollectDownsizeSubtreeStages(std::span<const Branch> branches, NodeId root, std::vector<NodeId>& stages) -> void
{
  stages.clear();
  std::vector<NodeId> pending{root};
  while (!pending.empty()) {
    const auto id = pending.back();
    pending.pop_back();
    const auto& stage = branches[id];
    for (const auto child : stage.driverData().children) {
      if (branches[child].parent == id) {
        pending.push_back(child);
      }
    }
    if (stage.active && stage.driver() && stage.generated && stage.resize) {
      stages.push_back(id);
    }
  }
}

namespace {

auto towards(const Point<int>& from, const Point<int>& to, double fraction) -> Point<int>
{
  return {static_cast<int>(std::lround(std::lerp(from.get_x(), to.get_x(), fraction))),
          static_cast<int>(std::lround(std::lerp(from.get_y(), to.get_y(), fraction)))};
}

auto editable(const Branch& branch) -> bool
{
  return branch.generated && (branch.move || branch.resize || branch.edit_net || branch.reconnect);
}

auto editableSubtreeRoots(const ClockTreeModel& tree) -> std::vector<NodeId>
{
  std::vector<NodeId> roots;
  for (const auto id : tree.stageIds()) {
    const auto& branch = tree.nodes()[id];
    if (editable(branch) && (branch.parent == kNoNode || !editable(tree.nodes()[branch.parent]))) {
      roots.push_back(id);
    }
  }
  return roots;
}

auto hasFixedSubtreeBoundary(const ClockTreeModel& tree) -> bool
{
  for (const auto root : editableSubtreeRoots(tree)) {
    const auto parent = tree.nodes()[root].parent;
    if (parent != kNoNode && (tree.nodes()[parent].clock_gate || tree.nodes()[parent].parent != kNoNode)) {
      return true;
    }
  }
  return false;
}

auto balanceForks(ClockTreeModel& tree) -> void
{
  std::vector<std::pair<double, NodeId>> forks;
  for (const auto id : tree.stageIds()) {
    const auto& branch = tree.nodes()[id];
    if (branch.driverData().children.size() >= 2U && !tree.leaf(id)) {
      forks.emplace_back(-tree.window(id).skew(), id);
    }
  }
  std::ranges::sort(forks);
  for (const auto& [skew, id] : forks) {
    const auto stage = tree.nodes()[id];
    if (stage.driverData().children.size() < 2U || tree.leaf(id) || tree.window(id).skew() <= tree.environment().target_ns) {
      continue;
    }
    const auto slow = *std::ranges::max_element(stage.driverData().children, {}, [&](NodeId child) -> double { return tree.window(child).latest(); });
    if (!std::isfinite(tree.window(slow).latest())) {
      continue;
    }
    const auto target = tree.nodes()[slow].input;
    for (const double fraction : {1.0, 0.5}) {
      if (tree.move(id, towards(stage.driverData().output, target, fraction), std::nullopt, Objective::kBalance)) {
        break;
      }
    }
    if (tree.window().skew() <= tree.environment().target_ns) {
      return;
    }
    if (stage.parent == kNoNode || tree.reparent(slow, stage.parent)) {
      continue;
    }
    auto parents = tree.nodes()[stage.parent].driverData().children;
    std::erase(parents, id);
    std::ranges::sort(parents, {}, [&](NodeId parent) -> std::pair<double, NodeId> {
      return {icts::ManhattanDbu(target, tree.nodes()[parent].driverData().output), parent};
    });
    for (const auto parent : parents) {
      if (tree.reparent(slow, parent)) {
        break;
      }
    }
  }
}

auto balanceShallowLeaves(ClockTreeModel& tree) -> void
{
  const auto* routing = tree.environment().routing;
  if (routing == nullptr || hasFixedSubtreeBoundary(tree)) {
    return;
  }
  const auto stages = tree.stageIds();
  const double cap_rate = routing->minFullTrackCapPerUm();
  const double dbu = routing->rc().dbu_per_um;
  std::vector<std::pair<std::size_t, NodeId>> receivers;
  for (const auto id : stages) {
    const auto& stage = tree.nodes()[id];
    if (stage.generated && stage.move && stage.edit_net && !tree.leaf(id)
        && std::ranges::any_of(stage.driverData().children, [&](auto child) { return tree.nodes()[child].generated && tree.leaf(child); })) {
      receivers.emplace_back(tree.depth(id), id);
    }
  }
  for (const auto id : stages) {
    const auto clock = tree.window();
    if (clock.skew() <= tree.environment().target_ns) {
      return;
    }
    const auto& stage = tree.nodes()[id];
    const auto branch = tree.window(id);
    if (!stage.generated || !stage.move || !stage.reconnect || !tree.leaf(id) || branch.latest() + tree.environment().min_stage_delay_ns >= clock.latest()
        || std::ranges::any_of(stage.driverData().children, [&](auto child) { return tree.nodes()[child].driver(); })) {
      continue;
    }
    const auto depth = tree.depth(id);
    std::vector<std::pair<double, NodeId>> peers;
    for (const auto& [receiver_depth, peer] : receivers) {
      const auto& receiver = tree.nodes()[peer];
      const double distance = icts::ManhattanDbu(stage.input, receiver.driverData().output);
      if (receiver_depth == depth && receiver.driverData().children.size() < receiver.driverData().fanout_limit
          && (cap_rate <= 0.0 || dbu <= 0.0 || distance / dbu * cap_rate + stage.inputData().pin_cap_pf <= receiver.driverData().cap_limit_pf)) {
        peers.emplace_back(distance, peer);
      }
    }
    std::ranges::sort(peers);
    std::ranges::any_of(peers, [&](const auto& peer) { return tree.reparent(id, peer.second, Objective::kBalance); });
  }
}

auto isEarly(const ClockTreeModel& tree, const TimingWindow& branch, const TimingWindow& clock, const TimingWindow& exposed, const TimingWindow& late_limit,
             double required_slack_ns) -> bool
{
  const auto& environment = tree.environment();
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
  if (!hasFixedSubtreeBoundary(tree)) {
    const auto clock = tree.window();
    const auto coupled = tree.coupledTimingWindows();
    std::vector<std::pair<double, NodeId>> order;
    for (const auto id : tree.stageIds()) {
      const auto& stage = tree.nodes()[id];
      if (stage.generated && stage.resize) {
        const auto branch = tree.window(id);
        const auto& limit = coupled.padding_limits.empty() ? coupled.clock : coupled.padding_limits[id];
        if (isEarly(tree, branch, clock, coupled.branch_windows[id], limit, 0.0)) {
          order.emplace_back(-deficit(tree, clock, branch), id);
        }
      }
    }
    std::ranges::sort(order);
    for (const auto& [gap, id] : order) {
      if (tree.window().skew() <= tree.environment().target_ns) {
        break;
      }
      DownsizeEarlyBranch(tree, id);
    }
    return;
  }
  std::vector<NodeId> subtree_stages;
  for (const auto root : editableSubtreeRoots(tree)) {
    const auto clock = tree.window(root);
    if (clock.skew() <= tree.environment().target_ns) {
      continue;
    }
    std::vector<std::pair<double, NodeId>> order;
    CollectDownsizeSubtreeStages(tree.nodes(), root, subtree_stages);
    for (const auto id : subtree_stages) {
      const auto branch = tree.window(id);
      bool early = false;
      for (std::size_t state = 2U; state < branch.min.size(); ++state) {
        if ((branch.valid & clock.valid & (1U << state)) != 0U) {
          early = early || branch.min[state] < clock.max[state] - tree.environment().target_ns;
        }
      }
      if (early) {
        order.emplace_back(-deficit(tree, clock, branch), id);
      }
    }
    std::ranges::sort(order);
    for (const auto& [gap, id] : order) {
      if (tree.window(root).skew() <= tree.environment().target_ns) {
        break;
      }
      DownsizeEarlyBranch(tree, id);
    }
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
    pin_cap += tree.nodes()[id].inputData().pin_cap_pf;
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
  const auto source = tree.nodes()[site.parent].driverData().output;
  const auto parent_pose = tree.nodes()[site.parent].driverData().placement;
  const bool balancing = tree.nodes()[site.parent].balancing;
  const auto receiver = tree.nodes()[largest].input;
  const auto midpoint = towards(source, receiver, 0.5);
  // Changing the anchor shares wire load differently between the drivers.
  // Compare the legal placements by how much timing deficit one stage clears.
  std::vector anchors{midpoint};
  if (receiver != midpoint) {
    anchors.push_back(receiver);
  }
  if (!balancing && source != midpoint && source != receiver) {
    anchors.push_back(source);
  }
  std::optional<Point<int>> best_anchor;
  std::tuple<double, double, double> best_score;
  for (const auto& anchor : anchors) {
    if (anchor == source && balancing) {
      continue;
    }
    const ClockTreeModel::InsertionObserver score = [&](const ClockTreeModel& trial, double area) {
      const auto& pad = trial.nodes().back();
      const bool same_origin = parent_pose && pad.driverData().placement && parent_pose->origin == pad.driverData().placement->origin;
      if ((same_origin && (source != receiver || anchor == source)) || (source != receiver && pad.input == source)) {
        return;
      }
      double remaining = 0.0;
      for (const auto id : site.group) {
        remaining = std::max(remaining, deficit(trial, clock, trial.window(id)));
      }
      const auto rank = std::tuple{trial.window().skew(), remaining, area};
      if (!best_anchor || rank < best_score) {
        best_score = rank;
        best_anchor = anchor;
      }
    };
    std::vector<NodeId> overflow;
    if (!tree.insert(site.parent, site.group, anchor, Objective::kPadding, area_ceiling, limits, &overflow, &score) && !overflow.empty()
        && (late_overflow.empty() || overflow.size() < late_overflow.size())) {
      late_overflow = std::move(overflow);
    }
  }
  return best_anchor && tree.insert(site.parent, site.group, *best_anchor, Objective::kPadding, area_ceiling, limits);
}

auto padEarlyFrontier(ClockTreeModel& tree, const TimingWindow& clock, double area_ceiling, std::vector<TimingWindow>& limits) -> bool
{
  const bool spatial = tree.environment().routing != nullptr && tree.environment().routing->hasSpatialCoupling();
  const auto global = spatial ? TimingWindow{} : tree.coupledClockWindow();
  struct RankedSite
  {
    PaddingPriority priority;
    std::size_t order;
    PaddingSite site;
  };
  std::vector<RankedSite> pending;
  std::size_t order = 0U;
  const auto later = [](const RankedSite& lhs, const RankedSite& rhs) { return std::tie(lhs.priority, lhs.order) > std::tie(rhs.priority, rhs.order); };
  const auto queue_site = [&](PaddingSite site) {
    const auto priority = paddingPriority(tree, clock, site);
    pending.push_back({priority, order++, std::move(site)});
    std::push_heap(pending.begin(), pending.end(), later);
  };
  std::vector<NodeId> children;
  std::vector<TimingWindow> nominal;
  struct SiteRange
  {
    NodeId parent;
    std::size_t begin;
    std::size_t end;
  };
  std::vector<SiteRange> sites;
  for (const auto id : tree.stageIds()) {
    const auto& stage = tree.nodes()[id];
    if (!stage.edit_net || tree.leaf(id)) {
      continue;
    }
    const auto begin = children.size();
    bool limiting = false;
    for (const auto child : stage.driverData().children) {
      const auto& branch = tree.nodes()[child];
      if (branch.generated && branch.reconnect) {
        const auto window = tree.window(child);
        limiting |= limitingDeficit(clock, window, tree.environment().target_ns) > 0.0;
        children.push_back(child);
        nominal.push_back(window);
      }
    }
    // The queue discards groups that reach no limiting endpoint. Retain
    // their canonical positions only for the groups that can enter a trial.
    if (limiting) {
      sites.push_back({id, begin, children.size()});
    } else {
      children.resize(begin);
      nominal.resize(begin);
    }
  }
  const auto exposed = tree.coupledPaddingWindows(children, limits);
  for (const auto& [parent, begin, end] : sites) {
    std::vector<NodeId> group;
    for (std::size_t i = begin; i < end; ++i) {
      const auto child = children[i];
      const auto& limit = spatial ? limits[child] : global;
      if (isEarly(tree, nominal[i], clock, exposed[i], limit, tree.environment().min_stage_delay_ns)) {
        group.push_back(child);
      }
    }
    if (!group.empty()) {
      queue_site({parent, std::move(group)});
    }
  }

  while (!pending.empty()) {
    // A group's other early branches may share a pad, but the group must
    // reach an endpoint on the clock's limiting skew boundary.
    if (std::get<0>(pending.front().priority) >= 0.0) {
      break;
    }
    std::pop_heap(pending.begin(), pending.end(), later);
    auto site = std::move(pending.back().site);
    pending.pop_back();
    std::vector<NodeId> late_overflow;
    if (insertAtBestAnchor(tree, clock, site, limits, area_ceiling, late_overflow)) {
      return true;
    }
    if (!late_overflow.empty()) {
      std::erase_if(site.group, [&](NodeId child) -> bool { return std::ranges::find(late_overflow, child) != late_overflow.end(); });
      queue_site(std::move(site));
    } else if (site.group.size() > 1U) {
      std::vector<PaddingSite> split;
      splitPaddingSite(tree, std::move(site), split);
      for (auto& next : split) {
        queue_site(std::move(next));
      }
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
  balanceShallowLeaves(tree);
  const bool excess_skew
      = hasFixedSubtreeBoundary(tree)
            ? std::ranges::any_of(editableSubtreeRoots(tree), [&](NodeId root) { return tree.window(root).skew() > tree.environment().target_ns; })
            : tree.window().skew() > tree.environment().target_ns;
  if (excess_skew) {
    downsizeEarlyFrontier(tree);
  }
  if (hasFixedSubtreeBoundary(tree)) {
    return;
  }
  const double padding_bound = tree.environment().padding_skew_bound_ns.value_or(tree.environment().target_ns);
  if (tree.window().skew() <= padding_bound || tree.area() >= area_ceiling) {
    return;
  }
  tree.beginPaddingJournal();
  auto best_fom = figureOfMerit(tree);
  auto best_stage_count = tree.nodes().size();
  auto best_area = tree.area();
  auto best_skew = tree.window().skew();
  std::vector<TimingWindow> limits;
  // Rebuild the sites and their priorities after each change to the clock window.
  for (auto clock = tree.window(); clock.skew() > padding_bound && tree.area() < area_ceiling; clock = tree.window()) {
    if (!padEarlyFrontier(tree, clock, area_ceiling, limits)) {
      break;
    }
    const auto fom = figureOfMerit(tree);
    // Intermediate pads can drift on wide forks. Keep a checkpoint-safe
    // prefix in case subsequent padding cannot close those forks.
    if (fom < best_fom && tree.preservesPaddedClockPaths()) {
      tree.keepPaddingPrefix();
      best_stage_count = tree.nodes().size();
      best_area = tree.area();
      best_skew = tree.window().skew();
      best_fom = fom;
    }
  }
  const auto skew = tree.window().skew();
  const auto fom = figureOfMerit(tree);
  const bool preserves_paths = tree.preservesPaddedClockPaths();
  const bool rollback = !preserves_paths || fom > best_fom + kFigureOfMeritTolerance;
  if (rollback) {
    CTSLOG.info(Loc::current(), "Unified padding rollback: checkpoint=", checkpoint, ", clock=", clock_name,
                ", stages=", tree.nodes().size() - best_stage_count, ", area_saved_um2=", tree.area() - best_area, ", skew_before_ps=", skew * 1000.0,
                ", skew_retained_ps=", best_skew * 1000.0, ", fom_saved_ns_um2=", fom - best_fom, ", preserves_clock_paths=", preserves_paths);
  }
  tree.finishPaddingJournal(!rollback);
}

}  // namespace icts::optimization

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
#include <ranges>
#include <span>
#include <tuple>
#include <unordered_map>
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
  const double cap_rate = routing->minWireCapPerUm();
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

auto paddingTargetNs(const ClockTreeModel& tree) -> double
{
  return tree.environment().padding_skew_bound_ns.value_or(tree.environment().target_ns);
}

auto isEarly(const TimingWindow& branch, const TimingWindow& clock, const TimingWindow& exposed, const TimingWindow& late_limit, double required_slack_ns,
             double target_ns) -> bool
{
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
    early = early || branch.min[state] < clock.max[state] - target_ns;
  }
  return early;
}

struct PaddingSite
{
  NodeId parent;
  std::vector<NodeId> group;
};

auto deficit(const TimingWindow& clock, const TimingWindow& branch_window, double target_ns) -> double
{
  double worst = 0.0;
  for (std::size_t state = 2U; state < branch_window.min.size(); ++state) {
    if ((branch_window.valid & clock.valid & (1U << state)) != 0U) {
      worst = std::max(worst, clock.max[state] - target_ns - branch_window.min[state]);
    }
  }
  return worst;
}

auto downsizeEarlyFrontier(ClockTreeModel& tree) -> void
{
  const double target_ns = tree.environment().target_ns;
  if (!hasFixedSubtreeBoundary(tree)) {
    const auto clock = tree.window();
    const auto& coupled = tree.coupledTimingWindows();
    std::vector<std::pair<double, NodeId>> order;
    for (const auto id : tree.stageIds()) {
      const auto& stage = tree.nodes()[id];
      if (stage.generated && stage.resize) {
        const auto branch = tree.window(id);
        const auto& limit = coupled.padding_limits.empty() ? coupled.clock : coupled.padding_limits[id];
        if (isEarly(branch, clock, coupled.branch_windows[id], limit, 0.0, target_ns)) {
          order.emplace_back(-deficit(clock, branch, target_ns), id);
        }
      }
    }
    std::ranges::sort(order);
    for (const auto& [gap, id] : order) {
      if (tree.window().skew() <= target_ns) {
        break;
      }
      DownsizeEarlyBranch(tree, id);
    }
    return;
  }
  std::vector<NodeId> subtree_stages;
  for (const auto root : editableSubtreeRoots(tree)) {
    const auto clock = tree.window(root);
    if (clock.skew() <= target_ns) {
      continue;
    }
    std::vector<std::pair<double, NodeId>> order;
    CollectDownsizeSubtreeStages(tree.nodes(), root, subtree_stages);
    for (const auto id : subtree_stages) {
      const auto branch = tree.window(id);
      bool early = false;
      for (std::size_t state = 2U; state < branch.min.size(); ++state) {
        if ((branch.valid & clock.valid & (1U << state)) != 0U) {
          early = early || branch.min[state] < clock.max[state] - target_ns;
        }
      }
      if (early) {
        order.emplace_back(-deficit(clock, branch, target_ns), id);
      }
    }
    std::ranges::sort(order);
    for (const auto& [gap, id] : order) {
      if (tree.window(root).skew() <= target_ns) {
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

auto weakenLimitingTrunks(ClockTreeModel& tree, std::string_view clock_name) -> void
{
  const auto& env = tree.environment();
  const auto before = tree.window();
  if (env.independent_routes || !env.routing->hasPinAccessObstructions() || before.skew() <= env.target_ns) {
    return;
  }
  auto stages = tree.stageIds();
  std::ranges::stable_sort(stages, {}, [&](NodeId id) -> std::size_t { return tree.depth(id); });
  std::size_t examined = 0U;
  std::size_t resized = 0U;
  std::size_t moved = 0U;
  const double wire_cap_per_dbu = env.routing->extensionCapPf(1.0);
  for (std::size_t sweep = 0U; sweep < before.generated_depth; ++sweep) {
    const auto incumbent = tree.window();
    const auto initial_edits = tree.edits();
    for (const auto id : stages) {
      const auto clock = tree.window();
      const auto& node = tree.nodes()[id];
      if (!node.active || !node.generated || !node.resize || node.balancing) {
        continue;
      }
      const auto branch = tree.window(id);
      if (clock.skew() <= env.target_ns || limitingDeficit(clock, branch, env.target_ns) <= 0.0 || branch.latest() >= clock.latest() - kTimingEpsilonNs) {
        continue;
      }
      ++examined;
      const auto area = node.driverData().cell->area_um2;
      const auto output = node.driverData().output;
      const auto target = tree.medianAnchor(id, node.driverData().children);
      const auto try_resize = [&](const DriverMaster& master) {
        if (master.liberty.area_um2 >= area) {
          return false;
        }
        // Transfer part of the driven wire to the supply. This can recover
        // slew headroom for a smaller driver without adding another stage.
        for (const auto& anchor : {output, towards(output, target, 0.5), target}) {
          if ((anchor == output || node.move) && !env.routing->blocksPinAccessMove(output, anchor) && tree.resizeEarlyTrunk(id, master, anchor)) {
            return true;
          }
        }
        return false;
      };
      if (!tree.leaf(id) && std::ranges::any_of(env.masters | std::views::reverse, try_resize)) {
        ++resized;
        continue;
      }
      if (!node.move || node.parent == kNoNode || !(wire_cap_per_dbu > 0.0)) {
        continue;
      }
      const auto& source = tree.nodes()[node.parent].driverData();
      const auto& driver = node.driverData();
      const auto headroom
          = [](const BranchDriverData& drive) { return drive.cap_limit_pf - std::max({drive.cap_pf, drive.timing_cap_pf, drive.route_load_pf}); };
      // Use a lateral shift when the next Liberty drive step is too coarse.
      // Both adjoining nets pay the added wire from their own cap headroom.
      const double cap_per_step = wire_cap_per_dbu * std::max<std::size_t>(1U, driver.children.size());
      const double shift = std::min(headroom(source) / wire_cap_per_dbu, headroom(driver) / cap_per_step);
      const auto incoming = output - source.output;
      for (const auto fraction : {0.25, 0.5, 0.75}) {
        const auto step = static_cast<int>(std::lround(shift * fraction));
        if (step <= 0) {
          break;
        }
        const Point<int> perpendicular = std::abs(incoming.get_x()) > std::abs(incoming.get_y()) ? Point<int>{0, step} : Point<int>{step, 0};
        if (std::ranges::any_of(std::array{output + perpendicular, output - perpendicular}, [&](const auto& anchor) {
              return !env.routing->blocksPinAccessMove(output, anchor) && tree.move(id, anchor, std::nullopt, Objective::kBalance);
            })) {
          ++moved;
          break;
        }
      }
    }
    if (tree.edits() == initial_edits || tree.window().skew() <= env.target_ns || tree.window().skew() >= incumbent.skew() - kTimingEpsilonNs) {
      break;
    }
  }
  CTSLOG.info(Loc::current(), "Clock early trunk sizing: clock=", clock_name, ", examined=", examined, ", resized=", resized, ", moved=", moved,
              ", skew_before_ps=", before.skew() * 1000.0, ", skew_after_ps=", tree.window().skew() * 1000.0);
}

using PaddingPriority = std::tuple<double, double, std::size_t>;

auto paddingPriority(const ClockTreeModel& tree, const TimingWindow& clock, const PaddingSite& site) -> PaddingPriority
{
  const auto& env = tree.environment();
  const double padding_bound = paddingTargetNs(tree);
  double pin_cap = 0.0;
  double benefit = 0.0;
  double worst = 0.0;
  for (const auto id : site.group) {
    const auto branch_window = tree.window(id);
    const double gap = deficit(clock, branch_window, padding_bound);
    pin_cap += tree.nodes()[id].inputData().pin_cap_pf;
    benefit += gap * static_cast<double>(branch_window.endpoints);
    worst = std::max(worst, limitingDeficit(clock, branch_window, padding_bound));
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
  const double padding_bound = paddingTargetNs(tree);
  const auto largest = *std::ranges::max_element(site.group, {}, [&](NodeId id) -> double {
    const auto branch_window = tree.window(id);
    return deficit(clock, branch_window, padding_bound) * static_cast<double>(branch_window.endpoints);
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
        remaining = std::max(remaining, deficit(clock, trial.window(id), padding_bound));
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

struct PaddingDiagnostics
{
  std::size_t depth_blocked = 0U;
  std::size_t queued_sites = 0U;
  std::size_t attempted_sites = 0U;
  std::size_t overflow_prunes = 0U;
  std::size_t splits = 0U;
};

auto padEarlyFrontier(ClockTreeModel& tree, const TimingWindow& clock, double area_ceiling, std::vector<TimingWindow>& limits,
                      PaddingDiagnostics* diagnostics = nullptr) -> bool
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
  const bool bound_depth = tree.environment().checkpoint == Checkpoint::kSkewBalance;
  const bool connected = tree.hasConnectedClockPaths();
  const double padding_bound = paddingTargetNs(tree);
  std::vector<std::optional<std::size_t>> late_depths(tree.nodes().size());
  for (const auto id : tree.stageIds()) {
    const auto& stage = tree.nodes()[id];
    if (!stage.edit_net || (tree.leaf(id) && (!connected || tree.environment().independent_routes))) {
      continue;
    }
    auto subtree = id;
    while (tree.nodes()[subtree].parent != kNoNode && !tree.nodes()[tree.nodes()[subtree].parent].clock_gate) {
      subtree = tree.nodes()[subtree].parent;
    }
    auto& late_leg_depth = late_depths[subtree];
    if (bound_depth && !late_leg_depth) {
      late_leg_depth = connected ? tree.environment().padding_depth_limit.value_or(clock.generated_depth) : tree.lateLegDepth(subtree);
    }
    const auto begin = children.size();
    bool limiting = false;
    for (const auto child : stage.driverData().children) {
      if (!tree.canReconnect(child, id, true)) {
        continue;
      }
      const auto window = tree.window(child);
      const bool child_limiting = limitingDeficit(clock, window, padding_bound) > 0.0;
      if (late_leg_depth && !tree.canPadToDepth(child, *late_leg_depth)) {
        if (diagnostics != nullptr && child_limiting) {
          ++diagnostics->depth_blocked;
        }
        continue;
      }
      limiting |= child_limiting;
      children.push_back(child);
      nominal.push_back(window);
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
  const double required_slack = connected ? 0.0 : tree.environment().min_stage_delay_ns;
  for (const auto& [parent, begin, end] : sites) {
    std::vector<NodeId> group;
    for (std::size_t i = begin; i < end; ++i) {
      const auto child = children[i];
      const auto& limit = spatial ? limits[child] : global;
      if (isEarly(nominal[i], clock, exposed[i], limit, required_slack, padding_bound)) {
        group.push_back(child);
      }
    }
    if (!group.empty()) {
      if (diagnostics != nullptr) {
        ++diagnostics->queued_sites;
      }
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
    if (diagnostics != nullptr) {
      ++diagnostics->attempted_sites;
    }
    std::vector<NodeId> late_overflow;
    if (insertAtBestAnchor(tree, clock, site, limits, area_ceiling, late_overflow)) {
      return true;
    }
    if (!late_overflow.empty()) {
      if (diagnostics != nullptr) {
        ++diagnostics->overflow_prunes;
      }
      std::erase_if(site.group, [&](NodeId child) -> bool { return std::ranges::find(late_overflow, child) != late_overflow.end(); });
      queue_site(std::move(site));
    } else if (site.group.size() > 1U) {
      if (diagnostics != nullptr) {
        ++diagnostics->splits;
      }
      std::vector<PaddingSite> split;
      splitPaddingSite(tree, std::move(site), split);
      for (auto& next : split) {
        queue_site(std::move(next));
      }
    }
  }
  return false;
}

auto balanceDomainFrontier(ClockTreeModel& tree, std::string_view clock_name, bool accelerate_late_only = false) -> void
{
  const auto& env = tree.environment();
  const auto initial = tree.window();
  const auto initial_edits = tree.edits();
  auto stages = tree.stageIds();
  // An editable ancestor can adjust a complete branch while preserving
  // the sink-to-sink timing below it. Try it before its individual leaves.
  std::ranges::stable_sort(stages, {}, [&](NodeId id) -> std::size_t { return tree.depth(id); });
  std::vector<NodeId> early_legs;
  std::vector<NodeId> late_legs;
  for (const auto id : stages) {
    const auto clock = tree.window();
    if (clock.skew() <= env.target_ns) {
      break;
    }
    const auto& stage = tree.nodes()[id];
    if (!stage.generated || !stage.resize || stage.driverData().cell == nullptr) {
      continue;
    }
    const auto branch = tree.window(id);
    bool late = false;
    bool early = false;
    for (const auto edge : {2U, 3U}) {
      if ((clock.valid & branch.valid & (1U << edge)) != 0U && clock.max[edge] - clock.min[edge] > env.target_ns) {
        late |= branch.max[edge] >= clock.max[edge] - kTimingEpsilonNs;
        early |= branch.min[edge] <= clock.min[edge] + kTimingEpsilonNs;
      }
    }
    if (early == late || (accelerate_late_only && early) || (stage.balancing && (late || env.checkpoint != Checkpoint::kSkewBalance))) {
      continue;
    }
    (early ? early_legs : late_legs).push_back(id);
    if (late && (tree.bypass(id, Objective::kBalance) || tree.bypassWithParentRecenter(id, Objective::kBalance))) {
      continue;
    }
    const double area = stage.driverData().cell->area_um2;
    const auto resize = [&](const DriverMaster& master) {
      return (late ? master.liberty.area_um2 > area : master.liberty.area_um2 < area) && tree.resize(id, master, Objective::kBalance);
    };
    const bool resized = late ? std::ranges::any_of(env.masters, resize) : std::ranges::any_of(env.masters | std::views::reverse, resize);
    if (!resized && stage.move && stage.parent != kNoNode && !stage.driverData().children.empty()) {
      const auto from = stage.driverData().output;
      const auto target = tree.medianAnchor(late ? stage.parent : id, stage.driverData().children);
      const auto move_toward = [&](const Point<int>& destination) {
        return std::ranges::any_of(std::array{destination, towards(from, destination, 0.5)}, [&](const auto& anchor) {
          return !env.routing->blocksPinAccessMove(from, anchor) && tree.move(id, anchor, std::nullopt, Objective::kBalance);
        });
      };
      if (!move_toward(target) && early && env.checkpoint == Checkpoint::kSkewBalance) {
        // A supply-facing move can transfer wire delay to the weaker
        // downstream driver and raise the limiting early arrival.
        move_toward(tree.nodes()[stage.parent].driverData().output);
      }
    }
  }
  if (!accelerate_late_only) {
    for (const auto late : late_legs) {
      if (tree.window().skew() <= env.target_ns || !tree.nodes()[late].active) {
        continue;
      }
      std::ranges::any_of(early_legs, [&](NodeId early) { return tree.nodes()[early].active && tree.exchangeDriveForSkew(early, late); });
    }
  }
  CTSLOG.info(Loc::current(), "Clock domain frontier balance: clock=", clock_name, ", edits=", tree.edits() - initial_edits,
              ", skew_before_ps=", initial.skew() * 1000.0, ", skew_after_ps=", tree.window().skew() * 1000.0);
}

auto downsizeLimitingEarlyFrontier(ClockTreeModel& tree, double bound_ns, std::string_view clock_name) -> void
{
  const auto& env = tree.environment();
  const auto initial = tree.window();
  if (initial.skew() <= bound_ns + kTimingEpsilonNs) {
    return;
  }
  const auto initial_edits = tree.edits();
  auto stages = tree.stageIds();
  std::ranges::stable_sort(stages, {}, [&](NodeId id) -> std::size_t { return tree.depth(id); });
  for (std::size_t sweep = 0U; sweep < initial.generated_depth; ++sweep) {
    const auto sweep_edits = tree.edits();
    for (const auto id : stages) {
      const auto current = tree.window();
      if (current.skew() <= bound_ns + kTimingEpsilonNs) {
        break;
      }
      const auto& stage = tree.nodes()[id];
      if (!stage.active || !stage.generated || !stage.resize || stage.driverData().cell == nullptr) {
        continue;
      }
      const auto branch = tree.window(id);
      if (limitingDeficit(current, branch, bound_ns) <= 0.0 || branch.latest() >= current.latest() - kTimingEpsilonNs) {
        continue;
      }
      const double area = stage.driverData().cell->area_um2;
      (void) std::ranges::any_of(env.masters | std::views::reverse, [&](const DriverMaster& master) -> bool {
        return master.liberty.area_um2 < area && tree.resize(id, master, Objective::kBalance);
      });
    }
    if (tree.edits() == sweep_edits || tree.window().skew() <= bound_ns + kTimingEpsilonNs) {
      break;
    }
  }
  CTSLOG.info(Loc::current(), "Clock early frontier downsize: clock=", clock_name, ", edits=", tree.edits() - initial_edits,
              ", skew_before_ps=", initial.skew() * 1000.0, ", skew_after_ps=", tree.window().skew() * 1000.0);
}
struct TimedPathPaddingState
{
  ClockTreeModel& tree;
  double area_ceiling;
  std::unordered_map<NodeId, bool>& rejected;
  std::size_t &attempted_pads, &inserted_pads, &pruned, &revision;
};
auto tryTimedPathPad(TimedPathPaddingState& state, NodeId id, std::size_t late_depth) -> bool
{
  auto& tree = state.tree;
  if (state.revision != tree.edits()) {
    state.rejected.clear();
    state.revision = tree.edits();
  }
  if (tree.area() >= state.area_ceiling || !tree.canPadToDepth(id, late_depth) || state.rejected.contains(id))
    return false;
  const auto parent = tree.nodes()[id].parent;
  if (parent == kNoNode || !tree.canReconnect(id, parent, true))
    return false;
  ++state.attempted_pads;
  const auto anchor = towards(tree.nodes()[parent].driverData().output, tree.nodes()[id].input, 0.5);
  std::vector<NodeId> overflow;
  bool inserted = tree.insert(parent, std::span(&id, 1U), anchor, Objective::kPadding, state.area_ceiling, {}, &overflow);
  if (!inserted && overflow.empty() && anchor != tree.nodes()[id].input) {
    inserted = tree.insert(parent, std::span(&id, 1U), tree.nodes()[id].input, Objective::kPadding, state.area_ceiling, {}, &overflow);
  }
  if (!inserted)
    state.rejected.emplace(id, !overflow.empty());
  state.inserted_pads += inserted;
  return inserted;
}
auto padTimedPathLeg(TimedPathPaddingState& state, NodeId first, NodeId fork, std::size_t late_depth) -> bool
{
  auto& tree = state.tree;
  // A divergent subtree can contain both shallow and full-depth sinks.
  // Walk only the early leg and try the editable edges below that mix.
  const auto stop = fork == kNoNode ? kNoNode : tree.nodes()[fork].parent;
  for (auto id = first; id != stop && id != kNoNode; id = tree.nodes()[id].parent) {
    // Every ancestor also feeds this subtree. A depth violation or a
    // blocked endpoint cannot be resolved by padding still more loads.
    if (tree.area() >= state.area_ceiling || !tree.canPadToDepth(id, late_depth)) {
      ++state.pruned;
      break;
    }
    if (tryTimedPathPad(state, id, late_depth))
      return true;
    if (const auto prior = state.rejected.find(id); prior != state.rejected.end() && prior->second) {
      ++state.pruned;
      break;
    }
  }
  return false;
}
auto balanceTimedPaths(ClockTreeModel& tree, double area_ceiling, std::string_view clock_name, bool allow_leaf_padding = true) -> void
{
  const auto stages = tree.stageIds().size();
  const auto budget = static_cast<std::size_t>(std::ceil(std::sqrt(stages)));
  balanceShallowLeaves(tree);
  auto candidates = tree.skewCandidates(budget);
  const auto prior_edits = tree.edits();
  std::size_t shallow_pairs = 0U, attempted_pads = 0U, inserted_pads = 0U;
  // Several paths may point at the same early edge. A rejection only
  // applies to the current revision, before the next committed edit.
  std::unordered_map<NodeId, bool> rejected;
  // A late leg can be shared by many path pairs. Its drive and median
  // trials depend only on the stage and the current physical revision.
  std::unordered_map<NodeId, std::size_t> failed_shorten;
  auto revision = tree.edits();
  std::size_t pruned = 0U;
  TimedPathPaddingState padding{tree, area_ceiling, rejected, attempted_pads, inserted_pads, pruned, revision};
  const bool refresh_paths = tree.environment().routing->hasPinAccessObstructions();
  std::size_t next = 0U;
  for (std::size_t checked = 0U; next < candidates.size() && checked < budget; ++checked) {
    const auto before_edit = tree.edits();
    const auto path = candidates[next++];
    const auto refresh = [&] {
      if (refresh_paths && tree.edits() != before_edit) {
        candidates = tree.skewCandidates(budget - checked - 1U);
        next = 0U;
      }
    };
    const auto [late_fork, early_fork] = ClockForkLegs(path, tree.nodes(), [&](NodeId id) { return tree.depth(id) + 1U; });
    const auto early_parent = tree.nodes()[path.early].parent;
    const auto first_early = tree.environment().independent_routes ? early_parent : path.early;
    const auto late_depth = tree.generatedDepth(path.late);
    const double pad_floor = std::max(tree.environment().min_stage_delay_ns, paddingTargetNs(tree));
    const bool shallow_early = tree.generatedDepth(path.early) < late_depth && path.timing.skew_ns > pad_floor;
    shallow_pairs += shallow_early ? 1U : 0U;
    const bool prefer_latency = tree.environment().independent_routes;
    if (!prefer_latency && shallow_early
        && ((early_fork != kNoNode && tryTimedPathPad(padding, early_fork, late_depth)) || padTimedPathLeg(padding, first_early, early_fork, late_depth))) {
      refresh();
      continue;
    }
    const auto stop = late_fork == kNoNode ? path.late : tree.nodes()[late_fork].parent;
    const auto try_shorten = [&](NodeId id) {
      if (id == kNoNode || id == stop || !editable(tree.nodes()[id])) {
        return false;
      }
      const auto& driver = tree.nodes()[id].driverData();
      if (driver.cell == nullptr || driver.children.empty()) {
        return false;
      }
      const auto failed = failed_shorten.find(id);
      if (failed != failed_shorten.end() && failed->second == tree.edits()) {
        ++pruned;
        return false;
      }
      for (const auto& master : tree.environment().masters) {
        if (master.liberty.area_um2 > driver.cell->area_um2 && tree.resize(id, master, Objective::kBalance)) {
          return true;
        }
      }
      const auto target = tree.medianAnchor(id, driver.children);
      if (tree.move(id, target, std::nullopt, Objective::kBalance) || tree.move(id, towards(driver.output, target, 0.5), std::nullopt, Objective::kBalance)) {
        return true;
      }
      failed_shorten[id] = tree.edits();
      return false;
    };
    // The divergent trunk can move the entire late leg with a single
    // Liberty sizing edit, which also reduces its wire-load sensitivity.
    bool shortened = prefer_latency && try_shorten(late_fork);
    for (auto late = tree.nodes()[path.late].parent; !shortened && late != stop && late != kNoNode; late = tree.nodes()[late].parent) {
      if (prefer_latency && late == late_fork) {
        continue;
      }
      if (try_shorten(late)) {
        shortened = true;
        break;
      }
    }
    if (shortened || (refresh_paths && tree.exchangeDriveForSkew(early_fork, late_fork))) {
      refresh();
      continue;
    }
    if (prefer_latency && allow_leaf_padding && shallow_early && padTimedPathLeg(padding, early_parent, early_fork, late_depth)) {
      refresh();
      continue;
    }
    for (const auto id : {early_fork, early_parent}) {
      if (id == kNoNode || !editable(tree.nodes()[id])) {
        continue;
      }
      const auto before = tree.edits();
      DownsizeEarlyBranch(tree, id);
      if (tree.edits() != before) {
        break;
      }
    }
    refresh();
  }
  std::size_t padding_pairs = 0U;
  if (hasFixedSubtreeBoundary(tree) && tree.window().skew() > tree.environment().target_ns && tree.area() < area_ceiling) {
    const auto padding_candidates = tree.skewCandidates(budget, true);
    padding_pairs = padding_candidates.size();
    for (const auto& path : padding_candidates) {
      const auto early = tree.environment().independent_routes ? tree.nodes()[path.early].parent : path.early;
      const auto fork = ClockForkLegs(path, tree.nodes(), [&](NodeId id) { return tree.depth(id) + 1U; }).second;
      padTimedPathLeg(padding, early, fork, tree.generatedDepth(path.late));
    }
  }
  CTSLOG.info(Loc::current(), "Timing-connected clock skew: clock=", clock_name, ", pruned_legs=", pruned, ", candidate_pairs=", candidates.size(),
              ", shallow_pairs=", shallow_pairs, ", padding_pairs=", padding_pairs, ", padding_sites=", attempted_pads, ", balancing_stages=", inserted_pads,
              ", edits=", tree.edits() - prior_edits);
}
}  // namespace
auto ClockTreeModel::exchangeDriveForSkew(NodeId early, NodeId late) -> bool
{
  if (early == kNoNode || late == kNoNode || early == late || leaf(early) || leaf(late)) {
    return false;
  }
  const auto* fast = _nodes[early].driverData().cell;
  const auto* slow = _nodes[late].driverData().cell;
  if (fast == nullptr || slow == nullptr) {
    return false;
  }
  // Exchange area along divergent paths. Both new input loads and the
  // output slew of the donor are certified in the same transaction.
  const auto& masters = environment().masters;
  const auto donor_masters = masters | std::views::reverse;
  for (const auto& stronger : masters) {
    const double needed = stronger.liberty.area_um2 - slow->area_um2;
    if (needed <= 0.0 || !canResize(late, stronger)) {
      continue;
    }
    const auto weaker = std::ranges::find_if(
        donor_masters, [&](const DriverMaster& master) { return fast->area_um2 - master.liberty.area_um2 >= needed && canResize(early, master); });
    if (weaker == donor_masters.end()) {
      continue;
    }
    auto donor = resizeReplacement(early, *weaker, Objective::kBalance);
    auto receiver = resizeReplacement(late, stronger, Objective::kBalance);
    if (donor && receiver && edit({{early, std::move(*donor)}, {late, std::move(*receiver)}}, late, Objective::kBalance)) {
      return true;
    }
  }
  return false;
}
auto AccelerateLateSubtrees(ClockTreeModel& tree, std::string_view clock_name, LateSubtreeSearch* search) -> void
{
  const auto& env = tree.environment();
  if (search && search->exhausted && tree.edits() == 0U) {
    return;
  }
  const auto initial = tree.window();
  if (env.independent_routes || !env.routing->hasPinAccessObstructions() || !hasFixedSubtreeBoundary(tree) || initial.skew() <= env.target_ns) {
    return;
  }
  auto stages = tree.stageIds();
  std::ranges::stable_sort(stages, {}, [&](NodeId id) -> std::size_t { return tree.depth(id); });
  std::size_t examined = 0U;
  std::size_t collapsed = 0U;
  std::size_t resized = 0U;
  for (const auto id : stages) {
    const auto clock = tree.window();
    if (clock.skew() <= env.target_ns) {
      break;
    }
    const auto& stage = tree.nodes()[id];
    if (!stage.active || !stage.generated || stage.balancing || stage.parent == kNoNode || stage.driverData().cell == nullptr
        || (env.checkpoint != Checkpoint::kSkewBalance && tree.leaf(id))) {
      continue;
    }
    const auto branch = tree.window(id);
    const auto margin = std::max(kTimingEpsilonNs, env.min_stage_delay_ns);
    bool limits_skew = false;
    bool isolated = true;
    for (const auto edge : {2U, 3U}) {
      if ((clock.valid & branch.valid & (1U << edge)) != 0U) {
        limits_skew |= clock.max[edge] - clock.min[edge] > env.target_ns && branch.max[edge] >= clock.max[edge] - margin;
        isolated &= branch.min[edge] > clock.min[edge] + kTimingEpsilonNs;
      }
    }
    if (!limits_skew || !isolated) {
      continue;
    }
    ++examined;
    const auto& driver = stage.driverData();
    const auto& parent = tree.nodes()[stage.parent];
    // When the feeder costs less capacitance than the pin it drives, the
    // repeater may contribute more cell delay than wire isolation.
    const auto feeder_dbu = env.routing->distance(parent.driverData().output, stage.input);
    if (!tree.leaf(id) && parent.generated && env.routing->extensionCapPf(feeder_dbu) <= stage.inputData().pin_cap_pf
        && (tree.bypass(id, Objective::kLateSubtree) || tree.bypassWithParentRecenter(id, Objective::kLateSubtree))) {
      ++collapsed;
      continue;
    }
    const double area = driver.cell->area_um2;
    if (std::ranges::any_of(env.masters, [&](const DriverMaster& master) { return master.liberty.area_um2 > area && tree.resizeLateSubtree(id, master); })) {
      ++resized;
      continue;
    }
    if (env.checkpoint == Checkpoint::kSkewBalance && stage.move) {
      const auto output = tree.nodes()[id].driverData().output;
      const auto target = tree.medianAnchor(id, tree.nodes()[id].driverData().children);
      for (const double fraction : {1.0, 0.5, 0.25}) {
        const auto point = towards(output, target, fraction);
        if (!env.routing->blocksPinAccessMove(output, point) && tree.move(id, point, std::nullopt, Objective::kLateSubtree)) {
          break;
        }
      }
    }
  }
  if (search && tree.edits() == 0U) {
    search->exhausted = true;
  }
  const auto final = tree.window();
  CTSLOG.info(Loc::current(), "Clock late subtree acceleration: clock=", clock_name, ", examined=", examined, ", collapsed=", collapsed, ", resized=", resized,
              ", rise_min_before_ps=", initial.min[2] * 1000.0, ", rise_min_after_ps=", final.min[2] * 1000.0, ", rise_max_before_ps=", initial.max[2] * 1000.0,
              ", rise_max_after_ps=", final.max[2] * 1000.0);
}
auto BalanceClockSkew(ClockTreeModel& tree, double area_ceiling, std::string_view clock_name, unsigned checkpoint, bool hidden_minimum) -> void
{
  const bool connected = tree.hasConnectedClockPaths();
  const double padding_bound = paddingTargetNs(tree);
  const double independent_pad_trigger = padding_bound + tree.environment().min_stage_delay_ns;
  const bool independent_connected = connected && !hasFixedSubtreeBoundary(tree) && tree.environment().independent_routes;
  if (connected) {
    BalanceUnpaddedClockFrontier(tree, clock_name, nullptr, hidden_minimum);
    // Connected endpoints can share an early frontier across several timed
    // pairs. Price the limiting frontier before spending area on individual
    // paths. The generated depth of the whole clock bounds these group edits.
    if (!hasFixedSubtreeBoundary(tree)) {
      // On independent routes, accelerate timing-connected late legs first so
      // small skew deficits are resolved by lowering max latency rather than
      // weakening early trunks or inserting unnecessary balancing tiers. When
      // residual skew warrants shared upper-trunk padding, defer single-pair
      // leaf padding until after the global early-frontier pass.
      const bool defer_leaf_padding = independent_connected && tree.window().skew() > independent_pad_trigger + kTimingEpsilonNs && tree.area() < area_ceiling;
      balanceTimedPaths(tree, area_ceiling, clock_name, !defer_leaf_padding);
      if (!independent_connected) {
        return;
      }
      if (tree.window().skew() <= independent_pad_trigger + kTimingEpsilonNs || tree.area() >= area_ceiling) {
        return;
      }
    }
  } else {
    if (tree.window().skew() <= tree.environment().target_ns
        && std::ranges::none_of(editableSubtreeRoots(tree), [&](NodeId root) { return tree.window(root).skew() > tree.environment().target_ns; })) {
      return;
    }
    balanceForks(tree);
    balanceShallowLeaves(tree);
    if (tree.window().skew() > tree.environment().target_ns
        || std::ranges::any_of(editableSubtreeRoots(tree), [&](NodeId root) { return tree.window(root).skew() > tree.environment().target_ns; })) {
      downsizeEarlyFrontier(tree);
    }
  }
  if (tree.window().skew() <= padding_bound || tree.area() >= area_ceiling) {
    if (connected && !independent_connected) {
      balanceTimedPaths(tree, area_ceiling, clock_name);
    }
    return;
  }
  tree.beginPaddingJournal();
  const auto initial_stage_count = tree.nodes().size();
  const auto initial_area = tree.area();
  const auto initial_skew = tree.window().skew();
  auto best_stage_count = initial_stage_count;
  auto best_area = initial_area;
  auto best_skew = initial_skew;
  std::vector<TimingWindow> limits;
  // Every successful pad consumes a site on the existing tree. The
  // prefix is retained once its limiting skew and directed paths improve.
  const auto site_budget = tree.stageIds().size();
  auto clock = tree.window();
  PaddingDiagnostics last_diag{};
  bool stopped_by_no_pad = false;
  for (std::size_t pad = 0; pad < site_budget && clock.skew() > padding_bound && tree.area() < area_ceiling; ++pad) {
    last_diag = {};
    if (!padEarlyFrontier(tree, clock, area_ceiling, limits, &last_diag)) {
      stopped_by_no_pad = true;
      break;
    }
    clock = tree.window();
    if (clock.skew() < best_skew - kTimingEpsilonNs && tree.preservesPaddedClockPaths()) {
      tree.keepPaddingPrefix();
      best_stage_count = tree.nodes().size();
      best_area = tree.area();
      best_skew = clock.skew();
    }
  }
  const bool rollback = tree.nodes().size() > best_stage_count;
  if (rollback) {
    CTSLOG.info(Loc::current(), "Unified padding rollback: checkpoint=", checkpoint, ", clock=", clock_name,
                ", stages=", tree.nodes().size() - best_stage_count, ", area_saved_um2=", tree.area() - best_area, ", skew_before_ps=", clock.skew() * 1000.0,
                ", skew_retained_ps=", best_skew * 1000.0);
  }
  tree.finishPaddingJournal(!rollback);
  const char* stop_reason = "site_budget";
  if (clock.skew() <= padding_bound) {
    stop_reason = "target_met";
  } else if (tree.area() >= area_ceiling) {
    stop_reason = "area_ceiling";
  } else if (stopped_by_no_pad) {
    stop_reason = "no_legal_site";
  }
  CTSLOG.info(Loc::current(), "Clock early frontier padding: clock=", clock_name, ", pads=", best_stage_count - initial_stage_count,
              ", area_added_um2=", best_area - initial_area, ", skew_before_ps=", initial_skew * 1000.0, ", skew_after_ps=", best_skew * 1000.0,
              ", stop=", stop_reason, ", last_depth_blocked=", last_diag.depth_blocked, ", last_queued=", last_diag.queued_sites,
              ", last_attempted=", last_diag.attempted_sites, ", last_overflow_prunes=", last_diag.overflow_prunes, ", last_splits=", last_diag.splits);
  if (connected) {
    if (independent_connected && best_stage_count > initial_stage_count && tree.window().skew() > padding_bound + kTimingEpsilonNs) {
      // After shared early-frontier padding commits, accelerate the global
      // late frontier (strictly global-skew-reducing edits only) and resize
      // limiting early stages (including depth-capped balancing stages)
      // without wire-stretching moves.
      balanceDomainFrontier(tree, clock_name, true);
      downsizeLimitingEarlyFrontier(tree, padding_bound, clock_name);
    }
    if (!independent_connected || best_stage_count > initial_stage_count) {
      balanceTimedPaths(tree, area_ceiling, clock_name, true);
    }
    if (!tree.environment().independent_routes && tree.environment().routing->hasPinAccessObstructions()) {
      BalanceUnpaddedClockFrontier(tree, clock_name, nullptr, hidden_minimum);
      weakenLimitingTrunks(tree, clock_name);
    }
  }
}
auto BalanceUnpaddedClockFrontier(ClockTreeModel& tree, std::string_view clock_name, LateSubtreeSearch* search, bool hidden_minimum) -> void
{
  const auto& env = tree.environment();
  if (env.independent_routes || !env.routing->hasPinAccessObstructions() || !tree.hasConnectedClockPaths() || tree.window().skew() <= env.target_ns) {
    return;
  }
  const bool accelerate = !(hidden_minimum && env.has_fixed_subtree_boundary && env.checkpoint == Checkpoint::kSkewBalance);
  if (accelerate) {
    AccelerateLateSubtrees(tree, clock_name, search);
  }
  const auto before = tree.edits();
  balanceDomainFrontier(tree, clock_name);
  if (accelerate && tree.edits() != before && env.checkpoint == Checkpoint::kSkewBalance) {
    AccelerateLateSubtrees(tree, clock_name);
  }
}
}  // namespace icts::optimization

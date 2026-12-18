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
/** @file AreaRecovery.cc @brief Reclaim strength and under-filled trunks with late slack. */
#include <algorithm>
#include <map>
#include <sstream>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include "ClockTreeModel.hh"
#include "Logger.hh"

namespace icts::optimization {
namespace {

auto neighbors(const ClockTreeModel& tree, NodeId id) -> std::vector<NodeId>
{
  const auto& nodes = tree.nodes();
  const auto parent = nodes[id].parent;
  const auto ancestor = nodes[parent].parent;
  const bool terminal = tree.leaf(id);
  std::vector<NodeId> result;
  const auto append = [&](NodeId root) -> void {
    for (const auto peer : nodes[root].driverData().children) {
      if (peer != id && nodes[peer].generated && tree.leaf(peer) == terminal
          && nodes[id].driverData().children.size() + nodes[peer].driverData().children.size() <= nodes[peer].driverData().fanout_limit) {
        result.push_back(peer);
      }
    }
  };
  append(parent);
  if (ancestor != kNoNode) {
    for (const auto other : nodes[ancestor].driverData().children) {
      if (other != parent && nodes[other].generated && !nodes[other].driverData().children.empty() && !tree.leaf(other)) {
        append(other);
      }
    }
  }
  std::ranges::sort(result, {}, [&](NodeId peer) -> std::pair<double, NodeId> {
    return {icts::ManhattanDbu(nodes[id].driverData().output, nodes[peer].driverData().output), peer};
  });
  return result;
}

struct DownsizeCounts
{
  // Count candidate attempts, including multiple smaller masters per stage.
  std::map<std::tuple<std::string_view, std::string_view, bool, std::string_view>, std::size_t> attempts;

  auto report(const ClockTreeModel& tree, std::string_view objective) const -> void
  {
    std::ostringstream detail;
    std::size_t total = 0U;
    std::size_t accepted = 0U;
    for (const auto& [key, count] : attempts) {
      const auto& [from, to, trunk, reason] = key;
      total += count;
      if (reason == "accepted") {
        accepted += count;
      }
      detail << " " << from << ">" << to << "/" << (trunk ? "trunk" : "leaf") << "/" << reason << "=" << count;
    }
    CTSLOG.info(Loc::current(), "Clock downsize outcomes: clock=", tree.environment().clock_name, ", objective=", objective, ", attempts=", total,
                ", accepted=", accepted, ", outcomes=", detail.str());
  }
};

auto downsize(ClockTreeModel& tree, NodeId id, Objective objective, const TimingWindow* baseline = nullptr, DownsizeCounts* counts = nullptr) -> void
{
  const auto* original = tree.nodes()[id].driverData().cell;
  for (const auto& master : tree.environment().masters) {
    if (master.liberty.area_um2 >= original->area_um2) {
      break;
    }
    const bool accepted = tree.resize(id, master, objective, baseline);
    if (counts) {
      const auto reason = accepted ? std::string_view{"accepted"} : tree.lastDownsizeReason();
      ++counts->attempts[{original->cell_master, master.liberty.cell_master, !tree.leaf(id), reason}];
    }
    if (accepted) {
      break;
    }
  }
}

auto lateSlack(const ClockTreeModel& tree, NodeId id) -> double
{
  return tree.window().latest() - tree.window(id).latest();
}

auto hasRecoverySlack(const ClockTreeModel& tree, NodeId id) -> bool
{
  return lateSlack(tree, id) > kTimingEpsilonNs;
}

auto mergeBranches(ClockTreeModel& tree, NodeId id, const TimingWindow* baseline) -> void
{
  if (lateSlack(tree, id) <= kTimingEpsilonNs) {
    return;
  }
  for (const auto peer : neighbors(tree, id)) {
    if ((baseline == nullptr || hasRecoverySlack(tree, peer)) && tree.merge(id, peer, Objective::kFinalMerge, baseline)) {
      break;
    }
  }
}

auto recoverySweep(ClockTreeModel& tree, Objective strength_objective, DownsizeCounts& counts, const TimingWindow* baseline = nullptr,
                   bool topology_only = false, double area_floor = 0.0) -> void
{
  std::vector<std::tuple<double, double, NodeId>> strength_order;
  std::vector<std::tuple<bool, double, double, NodeId>> merge_order;
  const auto& masters = tree.environment().masters;
  for (const auto id : tree.stageIds()) {
    const auto& stage = tree.nodes()[id];
    if (!stage.generated || stage.parent == kNoNode) {
      continue;
    }
    if (!topology_only) {
      const auto smallest = std::ranges::find_if(
          masters, [&](const auto& master) -> bool { return master.liberty.area_um2 < stage.driverData().cell->area_um2 && tree.canResize(id, master); });
      if (smallest != masters.end()) {
        strength_order.emplace_back(smallest->liberty.area_um2 - stage.driverData().cell->area_um2, stage.driverData().timing_cap_pf, id);
      }
    }
    const bool terminal = tree.leaf(id);
    if (strength_objective == Objective::kFinalDownsize && (!terminal || tree.environment().routing->hasSpatialCoupling())) {
      merge_order.emplace_back(terminal, -stage.driverData().cell->area_um2, stage.driverData().timing_cap_pf, id);
    }
  }
  const auto eligible = [&](NodeId id) -> bool { return baseline == nullptr || hasRecoverySlack(tree, id); };
  const auto recover_topology = [&] {
    std::ranges::sort(merge_order);
    for (const auto& [terminal, area, cap, id] : merge_order) {
      if (tree.nodes()[id].active && eligible(id)) {
        mergeBranches(tree, id, baseline);
      }
    }
  };
  const bool topology_first = tree.environment().checkpoint == Checkpoint::kPowerAreaRecovery && tree.environment().independent_routes;
  if (topology_first) {
    recover_topology();
  }
  std::ranges::sort(strength_order);
  for (const auto& [area, cap, id] : strength_order) {
    if (strength_objective == Objective::kSlewFundingDownsize && tree.area() <= area_floor)
      break;
    if (tree.nodes()[id].active && eligible(id)) {
      const auto before = tree.edits();
      if (strength_objective == Objective::kFinalDownsize && hasRecoverySlack(tree, id)) {
        DownsizeEarlyBranch(tree, id);
      }
      if (tree.edits() == before) {
        downsize(tree, id, strength_objective, baseline, &counts);
      }
    }
  }
  if (!topology_first) {
    recover_topology();
  }
}

}  // namespace

auto ClockTreeModel::improvesEarlyBranchSkew(Objective objective, const TimingWindow& before, const TimingWindow& after) -> bool
{
  return objective == Objective::kEarlyDownsize && after.skew() < before.skew() - kTimingEpsilonNs;
}

auto DownsizeEarlyBranch(ClockTreeModel& tree, NodeId id) -> void
{
  if (hasRecoverySlack(tree, id)) {
    downsize(tree, id, Objective::kEarlyDownsize);
  }
}

auto FundLoadedSlewRecovery(ClockTreeModel& tree, double required_area) -> void
{
  if (!(required_area > 0.0))
    return;
  DownsizeCounts counts;
  recoverySweep(tree, Objective::kSlewFundingDownsize, counts, nullptr, false, tree.area() - required_area);
  counts.report(tree, "slew_funding");
}

auto RecoverClockArea(ClockTreeModel& tree, bool final_recovery, bool coupling_recovered) -> void
{
  DownsizeCounts counts;
  const bool topology_only = final_recovery && coupling_recovered && tree.environment().checkpoint == Checkpoint::kPowerAreaRecovery;
  if (tree.environment().checkpoint == Checkpoint::kPowerAreaRecovery) {
    auto stages = tree.stageIds();
    const bool topology_first = tree.environment().independent_routes && tree.environment().routing->hasTrackPromotion();
    if (topology_first) {
      std::ranges::stable_sort(stages, {}, [&](NodeId id) { return tree.nodes()[id].driverData().children.size(); });
    }
    for (const auto id : stages) {
      const auto& branch = tree.nodes()[id];
      if (!branch.active || !branch.generated || !tree.leaf(id) || branch.parent == kNoNode) {
        continue;
      }
      if (topology_first && hasRecoverySlack(tree, id) && tree.distributeUnderfilledLeaf(id)) {
        continue;
      }
      if (!topology_only) {
        downsize(tree, id, Objective::kFinalDownsize, nullptr, &counts);
      }
      if (!topology_first && hasRecoverySlack(tree, id)) {
        tree.distributeUnderfilledLeaf(id);
      }
    }
  }
  if (final_recovery) {
    const auto baseline = tree.window();
    // Funding has already swept the legal drive strengths on a committed
    // coupling pass. Revisit merges only if the first sweep changed the tree.
    const auto initial_edits = tree.edits();
    recoverySweep(tree, Objective::kFinalDownsize, counts, nullptr, topology_only);
    if (!topology_only || tree.edits() != initial_edits) {
      recoverySweep(tree, Objective::kFinalDownsize, counts, &baseline, topology_only);
    }
    for (const auto id : tree.stageIds()) {
      const auto& stage = tree.nodes()[id];
      if (stage.active && stage.balancing && hasRecoverySlack(tree, id)) {
        tree.bypass(id, Objective::kFinalMerge);
        continue;
      }
      if (tree.bypass(id, Objective::kRepeaterCollapse) || tree.bypassWithParentRecenter(id, Objective::kRepeaterCollapse)) {
        continue;
      }
      if (stage.active && stage.generated && !stage.balancing && stage.parent != kNoNode && !tree.leaf(id) && hasRecoverySlack(tree, id)) {
        const auto& parent = tree.nodes()[stage.parent].driverData();
        if (parent.children.size() - 1U + stage.driverData().children.size() <= parent.fanout_limit && !tree.bypass(id, Objective::kFinalMerge)) {
          tree.bypassWithParentRecenter(id, Objective::kFinalMerge);
        }
      }
    }
    counts.report(tree, "final");
    return;
  }
  for (;;) {
    const auto before = tree.edits();
    std::vector<std::tuple<double, double, NodeId>> slack_order;
    for (const auto id : tree.stageIds()) {
      const auto& node = tree.nodes()[id];
      if (node.generated) {
        slack_order.emplace_back(tree.window(id).latest(), -node.driverData().cell->area_um2, id);
      }
    }
    std::ranges::sort(slack_order);
    for (const auto& [latest, area, id] : slack_order) {
      const auto stage = tree.nodes()[id];
      if (!stage.active || stage.parent == kNoNode) {
        continue;
      }
      const auto slack = lateSlack(tree, id);
      const auto before_downsize = tree.edits();
      DownsizeEarlyBranch(tree, id);
      if (tree.edits() == before_downsize && slack > kTimingEpsilonNs) {
        downsize(tree, id, Objective::kDownsize);
      }
      if (tree.bypass(id, Objective::kRepeaterCollapse) || tree.bypassWithParentRecenter(id, Objective::kRepeaterCollapse)) {
        continue;
      }
      if (slack <= kTimingEpsilonNs || tree.leaf(id)) {
        continue;
      }
      for (const auto peer : neighbors(tree, id)) {
        if (tree.merge(id, peer, Objective::kRecovery)) {
          break;
        }
      }
    }
    if (before == tree.edits()) {
      break;
    }
  }
  counts.report(tree, "final");
}

}  // namespace icts::optimization

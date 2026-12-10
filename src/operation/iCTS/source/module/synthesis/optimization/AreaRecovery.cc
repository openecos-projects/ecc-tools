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
#include <tuple>
#include <utility>
#include <vector>

#include "ClockTreeModel.hh"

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
    // Only the closest adjacent parent contributes candidates.
    const auto point = nodes[id].input;
    std::optional<std::pair<double, NodeId>> nearest;
    for (const auto other : nodes[ancestor].driverData().children) {
      if (other != parent && nodes[other].generated && !nodes[other].driverData().children.empty() && !tree.leaf(other)) {
        const auto key = std::pair{icts::ManhattanDbu(point, nodes[other].driverData().output), other};
        if (!nearest || key < *nearest) {
          nearest = key;
        }
      }
    }
    if (nearest) {
      append(nearest->second);
    }
  }
  std::ranges::sort(result, {}, [&](NodeId peer) -> std::pair<double, NodeId> {
    return {icts::ManhattanDbu(nodes[id].driverData().output, nodes[peer].driverData().output), peer};
  });
  return result;
}

auto downsize(ClockTreeModel& tree, NodeId id, Objective objective, const TimingWindow* baseline = nullptr) -> void
{
  const double area = tree.nodes()[id].driverData().cell->area_um2;
  for (const auto& master : tree.environment().masters) {
    if (master.liberty.area_um2 >= area || tree.resize(id, master, objective, baseline)) {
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

auto recoverySweep(ClockTreeModel& tree, Objective strength_objective, const TimingWindow* baseline = nullptr) -> void
{
  std::vector<std::tuple<double, double, NodeId>> strength_order;
  std::vector<std::tuple<bool, double, double, NodeId>> merge_order;
  const auto& masters = tree.environment().masters;
  for (const auto id : tree.stageIds()) {
    const auto& stage = tree.nodes()[id];
    if (!stage.generated || stage.parent == kNoNode) {
      continue;
    }
    const auto smallest = std::ranges::find_if(
        masters, [&](const auto& master) -> bool { return master.liberty.area_um2 < stage.driverData().cell->area_um2 && tree.canResize(id, master); });
    if (smallest != masters.end()) {
      strength_order.emplace_back(smallest->liberty.area_um2 - stage.driverData().cell->area_um2, stage.driverData().timing_cap_pf, id);
    }
    const bool terminal = tree.leaf(id);
    if (strength_objective == Objective::kFinalDownsize && (!terminal || tree.environment().routing->hasSpatialCoupling())) {
      merge_order.emplace_back(terminal, -stage.driverData().cell->area_um2, stage.driverData().timing_cap_pf, id);
    }
  }
  const auto eligible = [&](NodeId id) -> bool { return baseline == nullptr || hasRecoverySlack(tree, id); };
  std::ranges::sort(strength_order);
  for (const auto& [area, cap, id] : strength_order) {
    if (eligible(id)) {
      const auto before = tree.edits();
      if (strength_objective == Objective::kFinalDownsize && hasRecoverySlack(tree, id)) {
        DownsizeEarlyBranch(tree, id);
      }
      if (tree.edits() == before) {
        downsize(tree, id, strength_objective, baseline);
      }
    }
  }
  std::ranges::sort(merge_order);
  for (const auto& [terminal, area, cap, id] : merge_order) {
    if (tree.nodes()[id].active && eligible(id)) {
      mergeBranches(tree, id, baseline);
    }
  }
}

}  // namespace

auto DownsizeEarlyBranch(ClockTreeModel& tree, NodeId id) -> void
{
  if (hasRecoverySlack(tree, id)) {
    downsize(tree, id, Objective::kEarlyDownsize);
  }
}

auto FundLoadedSlewRecovery(ClockTreeModel& tree) -> void
{
  recoverySweep(tree, Objective::kSlewFundingDownsize);
}

auto RecoverClockArea(ClockTreeModel& tree, bool final_recovery) -> void
{
  if (final_recovery) {
    const auto baseline = tree.window();
    recoverySweep(tree, Objective::kFinalDownsize);
    recoverySweep(tree, Objective::kFinalDownsize, &baseline);
    for (const auto id : tree.stageIds()) {
      const auto& stage = tree.nodes()[id];
      if (stage.active && stage.balancing && hasRecoverySlack(tree, id)) {
        tree.bypass(id, Objective::kFinalMerge);
        continue;
      }
      if (tree.bypass(id, Objective::kRepeaterCollapse) || tree.bypassWithParentRecenter(id, Objective::kRepeaterCollapse)) {
        continue;
      }
      if (stage.generated && !stage.balancing && stage.driverData().children.size() == 2U && tree.environment().routing->hasSpatialCoupling()
          && !tree.bypass(id, Objective::kFinalMerge)) {
        tree.bypassWithParentRecenter(id, Objective::kFinalMerge);
      }
    }
    return;
  }
  for (unsigned round = 0U; round < 2U; ++round) {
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
}

}  // namespace icts::optimization

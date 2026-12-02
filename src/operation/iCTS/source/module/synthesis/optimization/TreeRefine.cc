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
/** @file TreeRefine.cc @brief Coalesce sibling delay stages and improve adjacent net geometry. */
#include <algorithm>
#include <array>
#include <cstddef>
#include <numeric>
#include <optional>
#include <tuple>
#include <vector>

#include "ClockTreeModel.hh"
#include "Logger.hh"
#include "geometry/Rect.hh"

namespace icts::optimization {

namespace {

auto midpoint(const Point<int>& from, const Point<int>& to) -> Point<int>
{
  return {std::midpoint(from.get_x(), to.get_x()), std::midpoint(from.get_y(), to.get_y())};
}

auto includePoint(const Rect<int>& bounds, const Point<int>& point) -> Rect<int>
{
  return {std::min(bounds.get_min_x(), point.get_x()), std::min(bounds.get_min_y(), point.get_y()), std::max(bounds.get_max_x(), point.get_x()),
          std::max(bounds.get_max_y(), point.get_y())};
}

auto pullSourceRoot(ClockTreeModel& tree, NodeId source, NodeId root) -> bool
{
  const auto port = tree.nodes()[source].output;
  const auto output = tree.nodes()[root].output;
  Rect<int> siblings{port, port};
  for (const auto child : tree.nodes()[source].children) {
    if (child != root) {
      siblings = includePoint(siblings, tree.nodes()[child].input);
    }
  }
  const Point<int> spine_x{port.get_x(), output.get_y()};
  const Point<int> spine_y{output.get_x(), port.get_y()};
  const auto clamped = siblings.clamp(output);
  const auto half = midpoint(output, port);
  const std::array anchors{spine_x,
                           spine_y,
                           clamped,
                           port,
                           midpoint(output, spine_x),
                           midpoint(output, spine_y),
                           midpoint(output, clamped),
                           half,
                           midpoint(port, half),
                           midpoint(output, half)};
  std::vector<Point<int>> offered;
  offered.reserve(anchors.size());
  std::optional<SourceLoadMoveScore> best_score;
  Point<int> best_anchor;
  for (const auto& anchor : anchors) {
    if (anchor == output || std::ranges::find(offered, anchor) != offered.end()) {
      continue;
    }
    offered.push_back(anchor);
    if (const auto score = tree.scoreSourceLoadMove(root, anchor); score && (!best_score || *score < *best_score)) {
      best_score = score;
      best_anchor = anchor;
    }
  }
  return best_score && tree.move(root, best_anchor, std::nullopt, Objective::kSourceLoad);
}

auto polishUnbufferedSourceRoots(ClockTreeModel& tree) -> void
{
  for (const auto source : tree.stageIds()) {
    const auto& port = tree.nodes()[source];
    if (port.parent != kNoNode || port.cell != nullptr || !port.edit_net || port.children.size() < 2U) {
      continue;
    }
    const double cap_before = std::max(port.cap_pf, port.timing_cap_pf);
    std::size_t offered = 0U;
    std::size_t moved = 0U;
    for (std::size_t round = 0U; round < 2U; ++round) {
      std::vector<std::pair<double, NodeId>> roots;
      for (const auto id : port.children) {
        const auto& root = tree.nodes()[id];
        if (root.active && root.move && root.generated && !root.children.empty()) {
          roots.emplace_back(-icts::ManhattanDbu(port.output, root.input), id);
        }
      }
      std::ranges::sort(roots);
      const auto before = moved;
      for (const auto& [distance, id] : roots) {
        ++offered;
        moved += static_cast<std::size_t>(pullSourceRoot(tree, source, id));
      }
      if (moved == before) {
        break;
      }
    }
    if (offered > 0U) {
      CTSLOG.info(Loc::current(), "CP8 source root polish: net=", port.net, ", offered=", offered, ", moved=", moved, ", cap_before_pf=", cap_before,
                  ", cap_after_pf=", std::max(port.cap_pf, port.timing_cap_pf));
    }
  }
}

}  // namespace

auto RefineClockTree(ClockTreeModel& tree) -> void
{
  const auto stages = tree.stageIds();
  for (const auto id : stages) {
    const auto children = tree.nodes()[id].children;
    std::vector<NodeId> buffers;
    for (const auto child : children) {
      if (tree.nodes()[child].active && tree.nodes()[child].balancing) {
        buffers.push_back(child);
      }
    }
    std::vector<std::tuple<double, NodeId, NodeId>> pairs;
    for (std::size_t keeper = 0U; keeper < buffers.size(); ++keeper) {
      for (std::size_t donor = keeper + 1U; donor < buffers.size(); ++donor) {
        const auto keep = buffers[keeper];
        const auto drop = buffers[donor];
        pairs.emplace_back(icts::ManhattanDbu(tree.nodes()[drop].output, tree.nodes()[keep].output), keep, drop);
      }
    }
    std::ranges::sort(pairs);
    for (const auto& [distance, keeper, donor] : pairs) {
      if (tree.nodes()[donor].active && tree.nodes()[keeper].active && !tree.merge(donor, keeper, Objective::kCoalesce)) {
        tree.merge(keeper, donor, Objective::kCoalesce);
      }
    }
  }
  polishUnbufferedSourceRoots(tree);
  for (const auto id : stages) {
    const auto branch = tree.nodes()[id];
    if (!branch.active || !branch.move || branch.parent == kNoNode || tree.leaf(id) || branch.children.empty()) {
      continue;
    }
    std::vector<int> x{tree.nodes()[branch.parent].output.get_x()};
    std::vector<int> y{tree.nodes()[branch.parent].output.get_y()};
    for (const auto child : branch.children) {
      const auto point = tree.nodes()[child].input;
      x.push_back(point.get_x());
      y.push_back(point.get_y());
    }
    std::ranges::sort(x);
    std::ranges::sort(y);
    const auto middle = x.size() / 2U;
    const Point<int> median{x[middle], y[middle]};
    const Point<int> local{std::midpoint(branch.output.get_x(), median.get_x()), std::midpoint(branch.output.get_y(), median.get_y())};
    tree.move(id, local, std::nullopt, Objective::kPolish);
    constexpr std::array orientations{CellOrientation::kN, CellOrientation::kFN, CellOrientation::kS, CellOrientation::kFS};
    for (const auto orientation : orientations) {
      const auto& current = tree.nodes()[id];
      const auto pose = current.placement;
      if (pose && pose->orientation != orientation) {
        tree.move(id, current.output, orientation, Objective::kPolish);
      }
    }
  }
}

}  // namespace icts::optimization

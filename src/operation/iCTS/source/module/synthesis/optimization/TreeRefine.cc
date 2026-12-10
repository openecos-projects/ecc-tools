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
#include <omp.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <numeric>
#include <optional>
#include <span>
#include <tuple>
#include <vector>

#include "ClockTreeModel.hh"
#include "Logger.hh"
#include "geometry/Rect.hh"
#include "io/Wrapper.hh"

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
  const auto port = tree.nodes()[source].driverData().output;
  const auto output = tree.nodes()[root].driverData().output;
  Rect<int> siblings{port, port};
  for (const auto child : tree.nodes()[source].driverData().children) {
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
    if (port.parent != kNoNode || port.driverData().cell != nullptr || !port.edit_net || port.driverData().children.size() < 2U) {
      continue;
    }
    const double cap_before = std::max(port.driverData().cap_pf, port.driverData().timing_cap_pf);
    std::size_t offered = 0U;
    std::size_t moved = 0U;
    for (std::size_t round = 0U; round < 2U; ++round) {
      std::vector<std::pair<double, NodeId>> roots;
      for (const auto id : port.driverData().children) {
        const auto& root = tree.nodes()[id];
        if (root.active && root.move && root.generated && !root.driverData().children.empty()) {
          roots.emplace_back(-icts::ManhattanDbu(port.driverData().output, root.input), id);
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
      CTSLOG.info(Loc::current(), "CP8 source root polish: net=", port.driverData().net.value(), ", offered=", offered, ", moved=", moved,
                  ", cap_before_pf=", cap_before, ", cap_after_pf=", std::max(port.driverData().cap_pf, port.driverData().timing_cap_pf));
    }
  }
}

}  // namespace

auto StraightenClockChains(ClockTreeModel& tree, Objective objective, std::span<const std::uint8_t> touched_nodes) -> void
{
  const auto is_chain_member = [&](NodeId id) -> bool {
    const auto& nodes = tree.nodes();
    const auto& node = nodes[id];
    return node.active && node.move && node.generated && !node.balancing && node.parent != kNoNode && node.driverData().children.size() == 1U && node.edit_net
           && nodes[node.parent].edit_net;
  };
  const auto try_add_anchor = [](std::vector<Point<int>>& anchors, const Point<int>& candidate, const Point<int>& current) -> void {
    if (candidate != current && std::ranges::find(anchors, candidate) == anchors.end()) {
      anchors.push_back(candidate);
    }
  };

  const auto node_quant_dbu = [&](NodeId id) -> double {
    const auto& node = tree.nodes()[id];
    if (node.driverData().placement.has_value()) {
      const auto& geom = node.driverData().placement->geometry;
      return 2.0 * static_cast<double>(geom.width_dbu + geom.height_dbu);
    }
    const auto master = std::ranges::find_if(tree.environment().masters, [&](const auto& item) -> bool { return &item.liberty == node.driverData().cell; });
    if (master != tree.environment().masters.end()) {
      return 2.0 * static_cast<double>(master->geometry.width_dbu + master->geometry.height_dbu);
    }
    return 0.0;
  };
  const auto* routing = tree.environment().routing;

  struct ChainCandidate
  {
    std::vector<NodeId> chain;
    Rect<int> span_box;
    bool clear_box;
    std::vector<Point<int>> chord_targets;
    std::vector<Point<int>> clamped_targets;
    std::vector<Point<int>> half_clamped_targets;
  };
  const auto price = [&](NodeId head) -> std::optional<ChainCandidate> {
    if (!is_chain_member(head) || is_chain_member(tree.nodes()[head].parent)) {
      return std::nullopt;
    }
    std::vector<NodeId> chain;
    for (auto id = head; is_chain_member(id); id = tree.nodes()[id].driverData().children.front()) {
      chain.push_back(id);
    }
    const auto& nodes = tree.nodes();
    const auto start_node = nodes[chain.front()].parent;
    const auto end_node = nodes[chain.back()].driverData().children.front();
    if (!touched_nodes.empty()) {
      const auto was_touched = [&](NodeId id) -> bool { return id < touched_nodes.size() && touched_nodes[id] != 0U; };
      if (!was_touched(start_node) && !was_touched(end_node) && std::ranges::none_of(chain, was_touched)) {
        return std::nullopt;
      }
    }
    const auto start = nodes[start_node].driverData().output;
    const auto end = nodes[end_node].input;
    const Rect<int> span_box{start, end};
    double via_dbu = icts::ManhattanDbu(start, nodes[chain.front()].input);
    double chain_quant_dbu = 0.0;
    for (std::size_t i = 0U; i < chain.size(); ++i) {
      chain_quant_dbu += node_quant_dbu(chain[i]);
      if (i + 1U < chain.size()) {
        via_dbu += icts::ManhattanDbu(nodes[chain[i]].driverData().output, nodes[chain[i + 1U]].input);
      }
    }
    via_dbu += icts::ManhattanDbu(nodes[chain.back()].driverData().output, end);
    const double direct_dbu = routing != nullptr ? routing->distance(start, end) : icts::ManhattanDbu(start, end);
    if (via_dbu - direct_dbu <= chain_quant_dbu) {
      return std::nullopt;
    }

    const bool clear_box = routing == nullptr || !routing->intersectsObstructions(span_box);
    std::vector<Point<int>> chord_targets;
    std::vector<Point<int>> clamped_targets;
    std::vector<Point<int>> half_clamped_targets;
    chord_targets.reserve(chain.size());
    clamped_targets.reserve(chain.size());
    half_clamped_targets.reserve(chain.size());
    for (std::size_t i = 0U; i < chain.size(); ++i) {
      const auto current = tree.nodes()[chain[i]].driverData().output;
      const auto clamped = span_box.clamp(current);
      clamped_targets.push_back(clamped);
      half_clamped_targets.push_back(midpoint(current, clamped));
      const double ratio = static_cast<double>(i + 1U) / static_cast<double>(chain.size() + 1U);
      chord_targets.emplace_back(static_cast<int>(std::lround(std::lerp(start.get_x(), end.get_x(), ratio))),
                                 static_cast<int>(std::lround(std::lerp(start.get_y(), end.get_y(), ratio))));
    }
    return ChainCandidate{std::move(chain), span_box, clear_box, std::move(chord_targets), std::move(clamped_targets), std::move(half_clamped_targets)};
  };
  const auto apply = [&](ChainCandidate& candidate) {
    const auto& [chain, span_box, clear_box, chord_targets, clamped_targets, half_clamped_targets] = candidate;
    if (chain.size() >= 2U) {
      if (!(clear_box && tree.moveChain(chain, chord_targets, objective)) && !tree.moveChain(chain, clamped_targets, objective)
          && objective == Objective::kPolish) {
        tree.moveChain(chain, half_clamped_targets, objective);
      }
    }

    for (std::size_t i = 0U; i < chain.size(); ++i) {
      const auto id = chain[i];
      const auto& updated = tree.nodes();
      if (!updated[id].active || updated[id].driverData().children.size() != 1U) {
        continue;
      }
      const auto parent_out = updated[updated[id].parent].driverData().output;
      const auto child_in = updated[updated[id].driverData().children.front()].input;
      const auto current = updated[id].driverData().output;
      const Rect<int> hop_box{parent_out, child_in};
      const double hop_via_dbu = icts::ManhattanDbu(parent_out, updated[id].input) + icts::ManhattanDbu(current, child_in);
      const double hop_direct_dbu = routing != nullptr ? routing->distance(parent_out, child_in) : icts::ManhattanDbu(parent_out, child_in);
      const double span_excess_dbu = 2.0 * icts::ManhattanDbu(current, span_box.clamp(current));
      const double quant_dbu = node_quant_dbu(id);
      if (hop_via_dbu - hop_direct_dbu <= quant_dbu && span_excess_dbu <= quant_dbu) {
        continue;
      }
      std::vector<Point<int>> anchors;
      anchors.reserve(4U);
      if (clear_box) {
        try_add_anchor(anchors, chord_targets[i], current);
      }
      const auto clamped = hop_box.clamp(current);
      try_add_anchor(anchors, clamped, current);
      try_add_anchor(anchors, midpoint(parent_out, child_in), current);
      try_add_anchor(anchors, midpoint(current, clamped), current);
      for (const auto& anchor : anchors) {
        if (tree.move(id, anchor, std::nullopt, objective)) {
          break;
        }
      }
    }
  };
  const auto stages = tree.stageIds();
  const auto workers = static_cast<int>(Wrapper::queryParallelWorkerCount());
  if (omp_in_parallel() || workers == 1 || stages.size() < 128U) {
    for (const auto id : stages) {
      if (auto candidate = price(id)) {
        apply(*candidate);
      }
    }
    return;
  }
  // Maximal unary chains share no movable nodes. Price their geometry
  // against fixed boundary pins and retain the original timing-edit order.
  std::vector<std::optional<ChainCandidate>> candidates(stages.size());
  std::vector<std::exception_ptr> errors(stages.size());
#pragma omp parallel for schedule(guided, 16) num_threads(workers)
  for (std::ptrdiff_t slot = 0; slot < std::ssize(stages); ++slot) {
    try {
      candidates[slot] = price(stages[slot]);
    } catch (...) {
      errors[slot] = std::current_exception();
    }
  }
  for (std::size_t slot = 0U; slot < candidates.size(); ++slot) {
    if (errors[slot]) {
      std::rethrow_exception(errors[slot]);
    }
    if (candidates[slot]) {
      apply(*candidates[slot]);
    }
  }
}

auto RefineClockTree(ClockTreeModel& tree) -> void
{
  const auto stages = tree.stageIds();
  for (const auto id : stages) {
    const auto children = tree.nodes()[id].driverData().children;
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
        pairs.emplace_back(icts::ManhattanDbu(tree.nodes()[drop].driverData().output, tree.nodes()[keep].driverData().output), keep, drop);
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
    if (!branch.active || !branch.move || branch.parent == kNoNode || tree.leaf(id) || branch.driverData().children.empty()) {
      continue;
    }
    std::vector<int> x{tree.nodes()[branch.parent].driverData().output.get_x()};
    std::vector<int> y{tree.nodes()[branch.parent].driverData().output.get_y()};
    for (const auto child : branch.driverData().children) {
      const auto point = tree.nodes()[child].input;
      x.push_back(point.get_x());
      y.push_back(point.get_y());
    }
    std::ranges::sort(x);
    std::ranges::sort(y);
    const auto middle = x.size() / 2U;
    const Point<int> median{x[middle], y[middle]};
    const Point<int> local{std::midpoint(branch.driverData().output.get_x(), median.get_x()),
                           std::midpoint(branch.driverData().output.get_y(), median.get_y())};
    tree.move(id, local, std::nullopt, Objective::kPolish);
    constexpr std::array orientations{CellOrientation::kN, CellOrientation::kFN, CellOrientation::kS, CellOrientation::kFS};
    for (const auto orientation : orientations) {
      const auto& current = tree.nodes()[id];
      const auto pose = current.driverData().placement;
      if (pose && pose->orientation != orientation) {
        tree.move(id, current.driverData().output, orientation, Objective::kPolish);
      }
    }
  }
  StraightenClockChains(tree, Objective::kPolish);
}

}  // namespace icts::optimization

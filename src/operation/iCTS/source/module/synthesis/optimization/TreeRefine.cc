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
#include <string>
#include <tuple>
#include <vector>

#include "ClockTreeModel.hh"
#include "FLUTERouter.hh"
#include "Logger.hh"
#include "geometry/Rect.hh"
#include "io/Wrapper.hh"
#include "routing/legalization/ClockCellPlacement.hh"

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

auto receiverBox(const std::vector<Branch>& nodes, NodeId id, NodeId moving = kNoNode, const Point<int>& pin = {}) -> Rect<int>
{
  const auto& children = nodes[id].driverData().children;
  const auto location = [&](NodeId child) { return child == moving ? pin : nodes[child].input; };
  const auto first = location(children.front());
  return std::accumulate(children.begin(), children.end(), Rect<int>{first, first},
                         [&](const auto& box, NodeId child) { return includePoint(box, location(child)); });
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

auto pullTrunkInsideReceiverBox(ClockTreeModel& tree, NodeId id, const Point<int>& nearest, bool promoted_access = false) -> bool
{
  const auto& branch = tree.nodes()[id];
  const auto output = branch.driverData().output;
  if (nearest == output) {
    return false;
  }
  const auto& supply = tree.nodes()[branch.parent].driverData();
  const auto& routing = *tree.environment().routing;
  const double headroom = supply.cap_limit_pf - supply.full_track_trunk_load_pf;
  const double relocation_dbu = ManhattanDbu(output, nearest);
  const auto extension_cap
      = routing.hasPinAccessObstructions() ? routing.promotedTrackExtensionCapPf(relocation_dbu) : routing.fullTrackExtensionCapPf(relocation_dbu);
  const auto fraction = extension_cap > 0.0 ? std::clamp(headroom / extension_cap, 0.0, 1.0) : 1.0;
  const auto within_headroom = Point<int>{static_cast<int>(std::lround(std::lerp(output.get_x(), nearest.get_x(), fraction))),
                                          static_cast<int>(std::lround(std::lerp(output.get_y(), nearest.get_y(), fraction)))};
  const bool repaired = tree.environment().compact_repaired_trunks && !tree.leaf(id);
  const double access_before = repaired ? tree.adjacentPinAccessCrossingUm(id, output) : 0.0;
  const auto blocks_move = [&](const Point<int>& from, const Point<int>& to) {
    return promoted_access && !tree.leaf(id) ? routing.blocksTrunkAccessMove(from, to) : routing.blocksPinAccessMove(from, to);
  };
  const auto try_move = [&](const Point<int>& anchor) {
    if (anchor == output) {
      return false;
    }
    // The preceding route need not follow the displacement of the cell.
    // For a clean trunk, certify the new adjacent nets at the snapped site.
    const auto check_access = [&](const LocalLegalization::CellPlacement& pose) {
      return !repaired || tree.adjacentPinAccessCrossingUm(id, pose.origin + pose.geometry.output_offset_dbu) <= access_before;
    };
    return (repaired || !blocks_move(output, anchor)) && tree.move(id, anchor, std::nullopt, Objective::kTrunkRecenter, check_access);
  };
  const std::array anchors{nearest, within_headroom, midpoint(output, within_headroom)};
  if (std::ranges::any_of(anchors, try_move)) {
    return true;
  }
  if (promoted_access && !tree.leaf(id)) {
    const std::array axial{Point<int>{nearest.get_x(), output.get_y()}, Point<int>{output.get_x(), nearest.get_y()}};
    for (const auto& anchor : axial) {
      for (const auto& point : {anchor, midpoint(output, anchor)}) {
        if (try_move(point)) {
          return true;
        }
      }
    }
  }
  if (!tree.environment().independent_routes || !tree.nodes()[branch.parent].move) {
    return false;
  }
  const std::array pair{id, branch.parent};
  const auto supply_target = supply.output + (nearest - output);
  const std::array supported{nearest, midpoint(supply.output, supply_target)};
  return !blocks_move(output, supported.front()) && !blocks_move(supply.output, supported.back()) && tree.moveChain(pair, supported, Objective::kTrunkRecenter);
}

auto recenterPinAccess(ClockTreeModel& tree, NodeId id) -> void
{
  const auto& branch = tree.nodes()[id];
  const auto& routing = *tree.environment().routing;
  const auto output = branch.driverData().output;
  const double initial_crossing = tree.adjacentPinAccessCrossingUm(id, output);
  if (initial_crossing <= 0.0 || !branch.driverData().placement) {
    return;
  }
  const auto& geometry = branch.driverData().placement->geometry;
  const double cell_span = static_cast<double>(geometry.width_dbu) + geometry.height_dbu;
  std::vector<Point<int>> clear;
  // A legal site on the other side of a corner can be off both axes
  // of the ideal bend, especially on alternating rows.
  for (int dx : {-geometry.width_dbu, 0, geometry.width_dbu}) {
    for (int dy : {-geometry.height_dbu, 0, geometry.height_dbu}) {
      if (dx || dy) {
        clear.push_back(output + Point<int>{dx, dy});
      }
    }
  }
  const auto consider_leg = [&](Point<int> from, Point<int> to) {
    if (routing.pinAccessCrossingUm(from, to) <= 0.0) {
      return;
    }
    const auto delta = to - from;
    for (const auto bend : {output + Point<int>{delta.get_x(), 0}, output + Point<int>{0, delta.get_y()}}) {
      if (routing.blocksPinAccessMove(output, bend) || tree.adjacentPinAccessCrossingUm(id, bend) >= initial_crossing) {
        continue;
      }
      auto farther = bend;
      auto nearer = output;
      const auto best_crossing = tree.adjacentPinAccessCrossingUm(id, bend);
      // Find the nearest point that clears as much as the bend itself.
      while (ManhattanDbu(nearer, farther) > cell_span) {
        const auto middle = midpoint(nearer, farther);
        if (middle == nearer || middle == farther) {
          break;
        }
        if (tree.adjacentPinAccessCrossingUm(id, middle) <= best_crossing) {
          farther = middle;
        } else {
          nearer = middle;
        }
      }
      clear.push_back(farther);
      clear.push_back(midpoint(farther, bend));
    }
  };
  for (const auto child : branch.driverData().children) {
    consider_leg(output, tree.nodes()[child].input);
  }
  consider_leg(branch.input, tree.nodes()[branch.parent].driverData().output);
  std::ranges::stable_sort(clear, {},
                           [&](const auto& anchor) { return std::pair{tree.adjacentPinAccessCrossingUm(id, anchor), ManhattanDbu(output, anchor)}; });
  std::ranges::any_of(clear, [&](const auto& anchor) { return tree.move(id, anchor, std::nullopt, Objective::kPinAccess); });
}

auto overlappingFootprints(ClockTreeModel& tree, NodeId id, const LocalLegalization::CellPlacement& pose, ClockPlacementCache& cache) -> std::size_t
{
  const auto bounds = [](const LocalLegalization::CellPlacement& cell) {
    return Rect<int>{cell.origin, cell.origin + Point<int>{cell.geometry.width_dbu, cell.geometry.height_dbu}};
  };
  const auto body = bounds(pose);
  const auto intersects = [&](const Rect<int>& other) {
    return std::max(body.get_min_x(), other.get_min_x()) < std::min(body.get_max_x(), other.get_max_x())
           && std::max(body.get_min_y(), other.get_min_y()) < std::min(body.get_max_y(), other.get_max_y());
  };
  std::size_t count = 0U;
  if (const auto* wrapper = tree.environment().wrapper) {
    count = std::ranges::count_if(cache.nearby(*wrapper, body), [&](const auto* instance) { return intersects(instance->bounds); });
  }
  return count + tree.generatedOverlaps(id, pose);
}

auto recenterLeafOnSteinerTree(ClockTreeModel& tree, NodeId id, const Point<int>& median, ClockPlacementCache& cache) -> bool
{
  const auto& branch = tree.nodes()[id];
  const auto& children = branch.driverData().children;
  const auto driver = branch.driverData().output;
  const auto source = tree.nodes()[branch.parent].driverData().output;
  std::vector<FLUTERouter::ClockTerminal> sinks;
  sinks.reserve(children.size());
  for (const auto child : children) {
    sinks.push_back({{std::to_string(child), tree.nodes()[child].input}, 0.0, 0.0});
  }
  const auto first = sinks.back();
  sinks.pop_back();
  const auto steiner = FLUTERouter::buildTree(first, sinks);
  // Project the current pose and the median onto the actual sink tree.
  // Break equal-distance ties by the incoming wire, then coordinates.
  std::vector<Point<int>> anchors;
  for (const auto& reference : {driver, median}) {
    std::optional<Point<int>> best;
    const auto cost = [&](const auto& point) { return std::tuple{ManhattanDbu(reference, point), ManhattanDbu(source, point), point.get_x(), point.get_y()}; };
    for (const auto& node : steiner.get_nodes()) {
      for (const auto edge : node.child_edge_ids) {
        const auto target = steiner.get_nodes()[steiner.get_edges()[edge].target_node_id].location;
        const Point<int> bend{target.get_x(), node.location.get_y()};
        for (const auto point : {Rect<int>{node.location, bend}.clamp(reference), Rect<int>{bend, target}.clamp(reference)}) {
          if (point != driver && (!best || cost(point) < cost(*best))) {
            best = point;
          }
        }
      }
    }
    if (best && std::ranges::find(anchors, *best) == anchors.end()) {
      anchors.push_back(*best);
    }
  }
  const auto prior_overlaps = branch.driverData().placement ? overlappingFootprints(tree, id, *branch.driverData().placement, cache) : 0U;
  const auto placement_check = [&](const auto& pose) { return overlappingFootprints(tree, id, pose, cache) <= prior_overlaps; };
  return std::ranges::any_of(anchors, [&](const auto& point) {
    return point != driver && !tree.environment().routing->blocksPinAccessMove(driver, point)
           && tree.move(id, point, std::nullopt, Objective::kPolish, placement_check);
  });
}

auto redistributeTrunkReceivers(ClockTreeModel& tree, std::span<const NodeId> stages) -> void
{
  const auto& nodes = tree.nodes();
  const auto bounds = [&](std::span<const NodeId> receivers, NodeId omitted) {
    std::optional<Rect<int>> region;
    for (const auto receiver : receivers) {
      if (receiver != omitted) {
        const auto point = nodes[receiver].input;
        region = region ? includePoint(*region, point) : Rect<int>{point, point};
      }
    }
    return region;
  };
  std::size_t coupled = 0U;
  for (const auto donor : stages) {
    const auto& branch = nodes[donor];
    const auto& from = branch.driverData();
    if (!branch.active || !branch.generated || from.children.size() < 2U) {
      continue;
    }
    const auto depth = tree.depth(donor);
    const auto original = DriverExteriorDbu(nodes, donor);
    using Transfer = std::tuple<double, double, NodeId, NodeId>;
    std::vector<Transfer> candidates;
    for (const auto child : from.children) {
      if (!nodes[child].generated || !nodes[child].reconnect) {
        continue;
      }
      const auto reduced = bounds(from.children, child);
      const double donor_exterior = ManhattanDbu(from.output, reduced->clamp(from.output));
      const auto pin = nodes[child].input;
      for (const auto peer : stages) {
        const auto& receiver = nodes[peer];
        const auto& to = receiver.driverData();
        if (peer == donor || !receiver.active || !receiver.generated || tree.depth(peer) != depth || to.children.size() >= to.fanout_limit
            || to.full_track_trunk_load_pf + nodes[child].inputData().pin_cap_pf > to.cap_limit_pf) {
          continue;
        }
        const auto prior = bounds(to.children, kNoNode);
        if (!prior) {
          continue;
        }
        const auto widened = includePoint(*prior, pin);
        const double span_growth
            = ManhattanDbu(widened.get_lower_left(), widened.get_upper_right()) - ManhattanDbu(prior->get_lower_left(), prior->get_upper_right());
        const double receiver_exterior = ManhattanDbu(to.output, widened.clamp(to.output));
        const double gain = original + DriverExteriorDbu(nodes, peer) - donor_exterior - receiver_exterior;
        if (gain > 0.0) {
          candidates.emplace_back(-gain, span_growth, child, peer);
        }
      }
    }
    std::ranges::sort(candidates);
    for (const auto& [gain, span_growth, child, peer] : candidates) {
      if (tree.reparent(child, peer, Objective::kTrunkRecenter)) {
        break;
      }
      const auto& receiving = nodes[peer];
      if (!receiving.move || receiving.parent == kNoNode || receiving.parent != branch.parent) {
        continue;
      }
      const auto joined = includePoint(receiverBox(nodes, peer), nodes[child].input);
      const auto output = receiving.driverData().output;
      const auto near = joined.clamp(output);
      const auto source = nodes[receiving.parent].driverData().output;
      if (std::ranges::any_of(std::array{near, joined.clamp(source), midpoint(output, near), Point<int>{near.get_x(), output.get_y()},
                                         Point<int>{output.get_x(), near.get_y()}},
                              [&](const auto& anchor) { return anchor != output && tree.reparent(child, peer, Objective::kTrunkRecenter, anchor); })) {
        ++coupled;
        break;
      }
    }
  }
  if (coupled != 0U) {
    CTSLOG.info(Loc::current(), "Trunk receiver transfers with relocation: accepted=", coupled);
  }
}

auto reclaimInteriorTrunks(ClockTreeModel& tree, std::span<const NodeId> stages) -> bool
{
  const auto& nodes = tree.nodes();
  auto interior = std::vector<NodeId>(stages.begin(), stages.end());
  std::erase_if(interior, [&](NodeId id) {
    const auto& branch = nodes[id];
    return !branch.move || branch.parent == kNoNode || !nodes[branch.parent].generated || branch.driverData().children.empty();
  });
  std::ranges::stable_sort(interior, [&](NodeId a, NodeId b) { return tree.depth(a) > tree.depth(b); });

  std::size_t moved = 0U;
  std::size_t paired = 0U;
  std::size_t shared = 0U;
  std::size_t absorbed = 0U;
  for (const auto id : interior) {
    if (!nodes[id].active) {
      continue;
    }
    const auto parent = nodes[id].parent;
    const auto output = nodes[id].driverData().output;
    const auto receiver_box = receiverBox(nodes, id);
    const auto near = receiver_box.clamp(output);
    if (near == output) {
      continue;
    }
    const auto& supply = nodes[parent];
    const auto supply_output = supply.driverData().output;
    const auto old_pin = nodes[id].input;
    const auto pin_offset = old_pin - output;
    const auto absorb = [&](NodeId peer) {
      if (peer == id || tree.leaf(peer) || !nodes[peer].move || nodes[peer].driverData().children.empty()) {
        return false;
      }
      const auto peer_output = nodes[peer].driverData().output;
      const auto peer_receivers = receiverBox(nodes, peer);
      const auto joined = includePoint(peer_receivers, nodes[nodes[id].driverData().children.front()].input);
      const auto span = [](const auto& box) { return ManhattanDbu(box.get_lower_left(), box.get_upper_right()); };
      // Sharing must recover more of the two outgoing runs than the extra
      // span introduced by the additional receiver.
      if (span(joined) - span(peer_receivers) >= DriverExteriorDbu(nodes, id) + DriverExteriorDbu(nodes, peer)) {
        return false;
      }
      const auto facing_supply = joined.clamp(supply_output);
      const auto facing_peer = joined.clamp(peer_output);
      return std::ranges::any_of(std::array{facing_supply, facing_peer, midpoint(peer_output, facing_peer), peer_output},
                                 [&](const auto& anchor) { return tree.mergeTrunksAt(id, peer, anchor); });
    };
    if (nodes[id].driverData().children.size() == 1U && std::ranges::any_of(supply.driverData().children, absorb)) {
      ++absorbed;
      continue;
    }
    const auto shareSupply = [&](NodeId peer) {
      if (peer == id || !nodes[peer].move || tree.leaf(peer) || nodes[peer].driverData().children.empty()) {
        return false;
      }
      const auto peer_output = nodes[peer].driverData().output;
      const auto peer_target = receiverBox(nodes, peer).clamp(peer_output);
      const auto shared_step = [](int a, int b) {
        if ((a > 0 && b > 0) || (a < 0 && b < 0)) {
          return std::abs(a) < std::abs(b) ? a : b;
        }
        return 0;
      };
      const int dx = shared_step(near.get_x() - output.get_x(), peer_target.get_x() - peer_output.get_x());
      const int dy = shared_step(near.get_y() - output.get_y(), peer_target.get_y() - peer_output.get_y());
      for (const auto& shift : {Point<int>{dx, dy}, Point<int>{dx, 0}, Point<int>{0, dy}}) {
        const auto half = midpoint(Point<int>{}, shift);
        for (const auto& step : {shift, midpoint(half, shift), half, midpoint(Point<int>{}, half)}) {
          if (step != Point<int>{} && tree.moveChain(std::array{id, peer}, std::array{output + step, peer_output + step}, Objective::kTrunkRecenter)) {
            return true;
          }
        }
      }
      return false;
    };
    if (std::ranges::any_of(supply.driverData().children, shareSupply)) {
      ++shared;
      continue;
    }
    Rect<int> shared{supply_output, supply_output};
    for (const auto child : supply.driverData().children) {
      if (child != id) {
        shared = includePoint(shared, nodes[child].input);
      }
    }
    const auto on_shared_run = shared.clamp(near + pin_offset) - pin_offset;
    const auto middle = midpoint(output, near);
    const auto old_access = tree.adjacentPinAccessCrossingUm(id, output);
    const auto old_exterior = DriverExteriorDbu(nodes, id) + DriverExteriorDbu(nodes, parent);
    const auto staysClear = [&](const LocalLegalization::CellPlacement& pose) {
      return tree.adjacentPinAccessCrossingUm(id, pose.origin + pose.geometry.output_offset_dbu) <= old_access;
    };
    const std::array anchors{near,
                             on_shared_run,
                             Point<int>{near.get_x(), output.get_y()},
                             Point<int>{output.get_x(), near.get_y()},
                             middle,
                             midpoint(output, middle),
                             midpoint(middle, near)};
    for (const auto& anchor : anchors) {
      if (ManhattanDbu(anchor, receiver_box.clamp(anchor)) >= ManhattanDbu(output, near)) {
        continue;
      }
      if (tree.move(id, anchor, std::nullopt, Objective::kTrunkRecenter, staysClear)) {
        ++moved;
        break;
      }
      if (!supply.move || supply.parent == kNoNode) {
        continue;
      }
      const auto next_receivers = receiverBox(nodes, parent, id, anchor + pin_offset);
      const auto next_supply = next_receivers.clamp(supply_output);
      const auto supply_shift = supply_output + (anchor - output);
      const std::array parents{next_supply, midpoint(supply_output, next_supply), midpoint(supply_output, supply_shift),
                               midpoint(supply_output, anchor + pin_offset)};
      if (std::ranges::any_of(parents, [&](const auto& supply_anchor) {
            return supply_anchor != supply_output
                   && ManhattanDbu(anchor, receiver_box.clamp(anchor)) + ManhattanDbu(supply_anchor, next_receivers.clamp(supply_anchor)) < old_exterior
                   && tree.moveChain(std::array{id, parent}, std::array{anchor, supply_anchor}, Objective::kTrunkRecenter);
          })) {
        ++paired;
        break;
      }
    }
  }
  if (moved != 0U || paired != 0U || shared != 0U || absorbed != 0U) {
    CTSLOG.info(Loc::current(), "Interior trunk reclamation: single_moves=", moved, ", paired_moves=", paired, ", shared_supply_moves=", shared,
                ", absorbed_unary_stages=", absorbed);
    return true;
  }
  return false;
}

}  // namespace

auto CompactClosedRoutes(ClockTreeModel& tree) -> void
{
  auto stages = tree.stageIds();
  const bool outstanding = std::ranges::any_of(stages, [&](auto id) { return tree.utilization(id, false) > 1.0; });
  if (tree.environment().checkpoint != Checkpoint::kElectricalClosure && outstanding) {
    return;
  }
  const bool repaired_trunks = tree.environment().compact_repaired_trunks;
  const bool promoted_access = (outstanding || repaired_trunks) && tree.environment().routing->hasTrackPromotion();
  if (repaired_trunks) {
    std::erase_if(stages, [&](auto id) { return tree.leaf(id); });
    std::ranges::stable_sort(stages, {}, [&](NodeId id) { return DriverExteriorDbu(tree.nodes(), id); });
  }
  for (auto id : stages | std::views::reverse) {
    const auto& branch = tree.nodes()[id];
    const auto& driver = branch.driverData();
    if (!branch.move || branch.parent == kNoNode || driver.children.empty()) {
      continue;
    }
    auto low = tree.nodes()[driver.children.front()].input;
    auto high = low;
    for (auto child : driver.children) {
      const auto pin = tree.nodes()[child].input;
      low = {std::min(low.get_x(), pin.get_x()), std::min(low.get_y(), pin.get_y())};
      high = {std::max(high.get_x(), pin.get_x()), std::max(high.get_y(), pin.get_y())};
    }
    pullTrunkInsideReceiverBox(tree, id, Rect<int>{low, high}.clamp(driver.output), promoted_access);
  }
  if (repaired_trunks) {
    redistributeTrunkReceivers(tree, stages);
    // A paired move can free load for the receiving tiers on the next sweep.
    // Limit propagation to one sweep per tree level within this checkpoint.
    const auto levels = tree.window().generated_depth;
    for (std::size_t level = 0U; level < levels && reclaimInteriorTrunks(tree, stages); ++level) {
    }
  }
}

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
  const bool compact_pin_access = !tree.environment().independent_routes && tree.environment().routing->hasPinAccessObstructions();
  ClockPlacementCache overlap_cache;
  for (const auto id : stages) {
    const auto branch = tree.nodes()[id];
    if (!branch.active || !branch.move || branch.parent == kNoNode || branch.driverData().children.empty()) {
      continue;
    }
    if (compact_pin_access) {
      const auto output = branch.driverData().output;
      if (tree.leaf(id) && receiverBox(tree.nodes(), id).clamp(output) == output && tree.adjacentPinAccessCrossingUm(id, output) == 0.0) {
        continue;
      }
      const auto median = tree.medianAnchor(branch.parent, branch.driverData().children);
      if (tree.leaf(id) && !branch.resized_chain_net && branch.driverData().children.size() >= 2U
          && recenterLeafOnSteinerTree(tree, id, median, overlap_cache)) {
        continue;
      }
      if (median != output && !tree.environment().routing->blocksPinAccessMove(output, median) && tree.move(id, median, std::nullopt, Objective::kPolish)) {
        continue;
      }
    }
    if (tree.leaf(id)) {
      if (branch.resized_chain_net || branch.driverData().children.size() < 2U) {
        continue;
      }
      const auto& children = branch.driverData().children;
      auto low = tree.nodes()[children.front()].input;
      auto high = low;
      for (const auto child : children) {
        const auto& pin = tree.nodes()[child].input;
        low = {std::min(low.get_x(), pin.get_x()), std::min(low.get_y(), pin.get_y())};
        high = {std::max(high.get_x(), pin.get_x()), std::max(high.get_y(), pin.get_y())};
      }
      const auto output = branch.driverData().output;
      const auto nearest = Rect<int>{low, high}.clamp(output);
      if (compact_pin_access) {
        const auto median = Rect<int>{low, high}.clamp(tree.medianAnchor(id, children));
        if (median != output && !tree.environment().routing->blocksPinAccessMove(output, median)
            && tree.adjacentPinAccessCrossingUm(id, median) < tree.adjacentPinAccessCrossingUm(id, output)
            && tree.move(id, median, std::nullopt, Objective::kPinAccess)) {
          continue;
        }
      }
      if (nearest != output && !tree.move(id, nearest, std::nullopt, Objective::kPolish)) {
        const auto near = Point<int>{std::midpoint(output.get_x(), nearest.get_x()), std::midpoint(output.get_y(), nearest.get_y())};
        tree.move(id, near, std::nullopt, Objective::kPolish);
      }
      continue;
    }
    auto low = tree.nodes()[branch.driverData().children.front()].input;
    auto high = low;
    std::vector<int> x{tree.nodes()[branch.parent].driverData().output.get_x()};
    std::vector<int> y{tree.nodes()[branch.parent].driverData().output.get_y()};
    for (const auto child : branch.driverData().children) {
      const auto point = tree.nodes()[child].input;
      low = {std::min(low.get_x(), point.get_x()), std::min(low.get_y(), point.get_y())};
      high = {std::max(high.get_x(), point.get_x()), std::max(high.get_y(), point.get_y())};
      x.push_back(point.get_x());
      y.push_back(point.get_y());
    }
    std::ranges::sort(x);
    std::ranges::sort(y);
    const auto middle = x.size() / 2U;
    const Point<int> median{x[middle], y[middle]};
    const Point<int> local{std::midpoint(branch.driverData().output.get_x(), median.get_x()),
                           std::midpoint(branch.driverData().output.get_y(), median.get_y())};
    const auto output = branch.driverData().output;
    const auto nearest = Rect<int>{low, high}.clamp(output);
    const bool compacted_at_closure = tree.environment().independent_routes && tree.environment().routing->hasTrackPromotion();
    const bool recentered = tree.environment().checkpoint == Checkpoint::kPolish && !compacted_at_closure && pullTrunkInsideReceiverBox(tree, id, nearest);
    if (!recentered) {
      tree.move(id, local, std::nullopt, Objective::kPolish);
    }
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

auto RefineClockPinAccess(ClockTreeModel& tree) -> void
{
  for (const auto id : tree.stageIds()) {
    const auto& branch = tree.nodes()[id];
    if (branch.active && branch.generated && branch.move && branch.parent != kNoNode) {
      recenterPinAccess(tree, id);
    }
  }
}

}  // namespace icts::optimization

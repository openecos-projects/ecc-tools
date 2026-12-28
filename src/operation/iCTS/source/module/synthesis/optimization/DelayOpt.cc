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
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <limits>
#include <map>
#include <numeric>
#include <queue>
#include <ranges>
#include <sstream>
#include <tuple>
#include <utility>
#include <vector>

#include "ClockTreeModel.hh"
#include "Logger.hh"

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
  if (std::max({stage.driverData().cap_pf, stage.driverData().timing_cap_pf, stage.driverData().full_track_trunk_load_pf}) > stage.driverData().cap_limit_pf
      || tree.utilization(id, false) > 1.0) {
    return Objective::kMargin;
  }
  return tree.lateOutputSlew(id) > tree.stageSlewLimit(id) ? std::optional{Objective::kSlewMargin} : std::nullopt;
}

auto tryReparent(ClockTreeModel& tree, NodeId child, Objective objective) -> bool;

// If the driver and a receiver define the same side of the net box,
// moving either alone can leave its span unchanged. Move the two pins
// together towards the next terminal, then certify all three nets.
auto contractSharedEdge(ClockTreeModel& tree, NodeId id, double excess) -> bool
{
  const auto& stage = tree.nodes()[id];
  const auto& children = stage.driverData().children;
  if (!stage.move || !(excess > 0.0) || children.size() < 2U)
    return false;
  const auto output = stage.driverData().output;
  for (bool horizontal : {false, true}) {
    const auto axis = [&](Point<int> p) { return horizontal ? p.get_x() : p.get_y(); };
    for (int sign : {1, -1}) {
      const auto coord = [&](NodeId child) { return int64_t{sign} * axis(tree.nodes()[child].input); };
      const auto edge = *std::ranges::min_element(children, {}, coord);
      const auto& other = tree.nodes()[edge];
      if (!other.generated || !other.move)
        continue;
      const auto driver = int64_t{sign} * axis(output);
      const auto first = coord(edge);
      auto next = std::numeric_limits<int64_t>::max();
      for (auto child : children) {
        if (child != edge)
          next = std::min(next, coord(child));
      }
      const auto span = next - std::max(first, driver);
      if (span <= 0)
        continue;
      const auto cap = tree.environment().routing->fullTrackExtensionCapPf(span);
      const auto needed = cap > 0.0 ? static_cast<int64_t>(std::ceil(span * std::min(1.0, excess / cap))) : span;
      const auto shifted = [&](Point<int> p, int64_t step) {
        const auto value = static_cast<int>(axis(p) + sign * step);
        return horizontal ? Point<int>{value, p.get_y()} : Point<int>{p.get_x(), value};
      };
      const std::array pair{id, edge};
      for (const auto step : {needed, span, span / 2}) {
        if (step > 0 && tree.moveChain(pair, std::array{shifted(output, step), shifted(other.driverData().output, step)}, Objective::kMaterializedMargin))
          return true;
      }
    }
  }
  return false;
}

auto relieveElectricalOnce(ClockTreeModel& tree, NodeId id, Objective objective, bool repair) -> bool
{
  const auto& incumbent = tree.nodes()[id];
  if (!incumbent.edit_net || incumbent.driverData().cap_limit_pf <= 0.0 || incumbent.driverData().children.empty()) {
    return false;
  }
  if (incumbent.driverData().full_track_trunk_load_pf > incumbent.driverData().cap_limit_pf
      || (repair && incumbent.materialized_output_drv && (incumbent.conditional_output_repair || RequiresDetailedTrunkCap(incumbent, tree.nodes())))) {
    if (!incumbent.move) {
      for (const auto child : incumbent.driverData().children) {
        const auto& receiver = tree.nodes()[child];
        if (!receiver.move) {
          continue;
        }
        const auto desired = incumbent.driverData().output + (receiver.driverData().output - receiver.input);
        if (tree.moveReceiverForElectricalClosure(child, midpoint(receiver.driverData().output, desired))
            || tree.moveReceiverForElectricalClosure(child, desired)) {
          return true;
        }
      }
    }
    const auto point = incumbent.driverData().output;
    const auto& children = incumbent.driverData().children;
    const auto farthest = *std::ranges::max_element(children, {}, [&](NodeId child) { return ManhattanDbu(point, tree.nodes()[child].input); });
    auto low = tree.nodes()[farthest].input;
    auto high = low;
    for (const auto child : children) {
      const auto& pin = tree.nodes()[child].input;
      low = {std::min(low.get_x(), pin.get_x()), std::min(low.get_y(), pin.get_y())};
      high = {std::max(high.get_x(), pin.get_x()), std::max(high.get_y(), pin.get_y())};
    }
    const auto closest = Rect<int>{low, high}.clamp(point);
    const auto median = tree.medianAnchor(id, children);
    const auto toward = [&](const Point<int>& target, double fraction) {
      return Point<int>{static_cast<int>(std::lround(std::lerp(point.get_x(), target.get_x(), fraction))),
                        static_cast<int>(std::lround(std::lerp(point.get_y(), target.get_y(), fraction)))};
    };
    const auto& driver = incumbent.driverData();
    const double excess = std::max(0.0, driver.full_track_trunk_load_pf - driver.cap_limit_pf);
    const auto& placement = incumbent.driverData().placement;
    const auto site_span = placement ? static_cast<double>(placement->geometry.width_dbu) + placement->geometry.height_dbu : 0.0;
    const auto extension_cap = [&](double distance_dbu) {
      const auto& routing = *tree.environment().routing;
      return tree.environment().independent_routes ? routing.promotedTrackExtensionCapPf(distance_dbu) : routing.fullTrackExtensionCapPf(distance_dbu);
    };
    const double placement_margin = tree.environment().preserve_closure_depth ? extension_cap(site_span) : 0.0;
    const double wire = driver.full_track_trunk_load_pf - std::accumulate(children.begin(), children.end(), 0.0, [&](double sum, NodeId child) {
                          return sum + tree.nodes()[child].inputData().pin_cap_pf;
                        });
    const auto requested = wire > 0.0 ? std::clamp((excess + placement_margin) / wire, 0.0, 1.0) : 0.0;
    const auto target = closest != point ? closest : median;
    const std::array poses{toward(target, requested),   toward(target, std::min(1.0, 2.0 * requested)), target, midpoint(point, target), median,
                           tree.nodes()[farthest].input};
    for (auto pose = poses.begin(); pose != poses.end(); ++pose) {
      if (*pose != point && std::find(poses.begin(), pose, *pose) == pose && tree.move(id, *pose, std::nullopt, objective)) {
        return true;
      }
    }
    if (repair && tree.environment().independent_routes && incumbent.move) {
      // A diagonal pull can leave a channel in both directions at once.
      // Probe single-axis trims and leave the orthogonal access intact.
      for (const auto fraction : {requested / 2.0, requested, 2.0 * requested, 0.25, 0.5}) {
        const auto trim = toward(target, std::min(1.0, fraction));
        const std::array anchors{Point<int>{trim.get_x(), point.get_y()}, Point<int>{point.get_x(), trim.get_y()}};
        for (const auto& anchor : anchors) {
          if (anchor != point && tree.move(id, anchor, std::nullopt, objective)) {
            return true;
          }
        }
      }
    }
    const auto parent = incumbent.parent;
    if (objective == Objective::kMaterializedMargin && repair && excess > 0.0 && parent != kNoNode && incumbent.move && tree.environment().independent_routes
        && !tree.nodes()[parent].move && tree.nodes()[parent].source_net) {
      // A fixed source cannot follow its receiver during a cap repair.
      // Shorten another entry on the same net to fund the relocation.
      const auto& supply = tree.nodes()[parent].driverData();
      for (const auto peer : supply.children) {
        const auto& sibling = tree.nodes()[peer];
        if (peer == id || !sibling.generated || !sibling.move) {
          continue;
        }
        const auto peer_out = sibling.driverData().output;
        const auto peer_target = supply.output + (peer_out - sibling.input);
        const auto peer_distance = ManhattanDbu(peer_out, peer_target);
        if (peer_distance == 0.0) {
          continue;
        }
        const std::array pair{id, peer};
        for (const auto& desired : poses) {
          if (desired == point) {
            continue;
          }
          const auto step = ManhattanDbu(point, desired);
          const auto share = std::min(1.0, (step + site_span) / peer_distance);
          const Point<int> revised{static_cast<int>(std::lround(std::lerp(peer_out.get_x(), peer_target.get_x(), share))),
                                   static_cast<int>(std::lround(std::lerp(peer_out.get_y(), peer_target.get_y(), share)))};
          if (revised != peer_out && tree.moveChain(pair, std::array{desired, revised}, objective)) {
            return true;
          }
        }
      }
    }
    if (objective == Objective::kMaterializedMargin && parent != kNoNode && tree.nodes()[parent].move) {
      const auto supply = tree.nodes()[parent].driverData().output;
      const auto supply_target = tree.medianAnchor(parent, tree.nodes()[parent].driverData().children);
      const std::array chain{id, parent};
      for (const auto fraction : {requested, std::min(1.0, 2.0 * requested), 0.5}) {
        const auto desired = toward(target, fraction);
        if (desired != point) {
          const std::array translated{desired, supply + (desired - point)};
          const std::array recentered{desired, midpoint(supply_target, supply + (desired - point))};
          if (tree.moveChain(chain, translated, objective) || tree.moveChain(chain, recentered, objective)) {
            return true;
          }
          for (const auto sibling : tree.nodes()[parent].driverData().children) {
            const auto& support = tree.nodes()[sibling];
            if (sibling == id || !support.move || ManhattanDbu(translated.back(), support.input) <= ManhattanDbu(supply, support.input)) {
              continue;
            }
            const std::array supported{id, parent, sibling};
            const std::array anchors{desired, translated.back(), support.driverData().output + (desired - point)};
            if (tree.moveChain(supported, anchors, objective)) {
              return true;
            }
          }
        }
      }
    }
    if (repair && objective == Objective::kMaterializedMargin && tree.environment().independent_routes && incumbent.move) {
      // Moving both ends can divide the same excess between the upstream
      // and downstream stages. Price the relocated corridor as one edit.
      const auto& receiver = tree.nodes()[farthest];
      if (receiver.generated && receiver.move) {
        const auto output = receiver.driverData().output;
        const auto span = extension_cap(ManhattanDbu(point, receiver.input));
        const double fraction = span > 0.0 ? std::min(0.5, (excess + placement_margin) / span) : 0.0;
        const auto close = [&](const Point<int>& from, const Point<int>& to, double share) {
          return Point<int>{static_cast<int>(std::lround(std::lerp(from.get_x(), to.get_x(), share))),
                            static_cast<int>(std::lround(std::lerp(from.get_y(), to.get_y(), share)))};
        };
        for (const double portion : {fraction, std::min(0.5, fraction * 2.0), 0.5}) {
          const auto left = close(point, receiver.input, portion / 2.0);
          const auto right = close(output, point + (output - receiver.input), portion / 2.0);
          const std::array fork{id, farthest};
          const std::array anchors{left, right};
          if (tree.moveChain(fork, anchors, objective)) {
            return true;
          }
          if (parent != kNoNode && tree.nodes()[parent].move) {
            const auto supply = tree.nodes()[parent].driverData().output;
            const std::array supported{id, farthest, parent};
            const std::array supported_anchors{left, right, close(supply, left, portion / 2.0)};
            if (tree.moveChain(supported, supported_anchors, objective)) {
              return true;
            }
          }
        }
      }
    }
    if (repair && objective == Objective::kMaterializedMargin) {
      for (const auto child : children) {
        const auto& receiver = tree.nodes()[child];
        if (!receiver.generated || !receiver.move) {
          continue;
        }
        const auto anchor = receiver.driverData().output;
        const auto preferred = point + (anchor - receiver.input);
        const auto distance = ManhattanDbu(anchor, preferred);
        const double trim = extension_cap(distance);
        const auto fraction = trim > 0.0 ? std::clamp((excess + placement_margin) / trim, 0.0, 1.0) : 0.0;
        const auto gradual = Point<int>{static_cast<int>(std::lround(std::lerp(anchor.get_x(), preferred.get_x(), fraction))),
                                        static_cast<int>(std::lround(std::lerp(anchor.get_y(), preferred.get_y(), fraction)))};
        const std::array receiver_anchors{gradual, midpoint(anchor, preferred), preferred};
        const auto move_receiver = [&](const Point<int>& desired) { return desired != anchor && tree.moveReceiverForElectricalClosure(child, desired); };
        if (std::ranges::any_of(receiver_anchors, move_receiver) || tryReparent(tree, child, objective)) {
          return true;
        }
        if (tree.environment().independent_routes) {
          // A diagonal contraction can encounter the same macro edge as
          // the incumbent route. Try independent escapes on each axis.
          for (const auto& desired : receiver_anchors) {
            if (move_receiver({desired.get_x(), anchor.get_y()}) || move_receiver({anchor.get_x(), desired.get_y()})) {
              return true;
            }
          }
        }
      }
      if (tree.environment().row_repair && contractSharedEdge(tree, id, excess))
        return true;
    }
  }
  const auto* cell = incumbent.driverData().cell;
  for (const auto& master : tree.environment().masters) {
    if (cell != nullptr && master.liberty.area_um2 > cell->area_um2 && tree.resize(id, master, objective)) {
      return true;
    }
  }
  // Try placement after sizing. The operating slew target does not justify an extra stage.
  if (objective == Objective::kSlewMargin) {
    const auto& stage = tree.nodes()[id];
    const auto farthest = *std::ranges::max_element(
        stage.driverData().children, {}, [&](NodeId child) -> double { return icts::ManhattanDbu(stage.driverData().output, tree.nodes()[child].input); });
    const auto target = tree.nodes()[farthest].input;
    return tree.move(id, target, std::nullopt, objective) || tree.move(id, midpoint(stage.driverData().output, target), std::nullopt, objective);
  }
  // Start with a coherent distal group. A smaller cut can leave enough
  // capacitance or fanout headroom on the receiving stage or the parent.
  const auto branch = tree.nodes()[id];
  auto children = branch.driverData().children;
  std::ranges::sort(children, {}, [&](NodeId child) -> std::pair<double, NodeId> {
    return {icts::ManhattanDbu(branch.driverData().output, tree.nodes()[child].input), child};
  });
  const auto far = tree.nodes()[children.back()].input;
  const bool leaf = tree.leaf(id);
  if (leaf && objective == Objective::kMaterializedMargin) {
    for (const auto child : children | std::views::reverse) {
      if (tryReparent(tree, child, objective)) {
        return true;
      }
    }
  }
  const double unlimited = std::numeric_limits<double>::infinity();
  if (repair && tree.environment().preserve_closure_depth) {
    // Try the other loads on a full net as well. Moving the most distant
    // receiver is not always the best cut when the wire is shared.
    if (!leaf) {
      for (const auto child : children | std::views::reverse) {
        if (tryReparent(tree, child, objective)) {
          return true;
        }
      }
    }
    // The new driver is a sibling, not a repeater in series. Use both
    // Manhattan axes and keep the parent fanout and timing checks in edit().
    for (bool horizontal : {true, false}) {
      auto group = children;
      const auto position = [&](NodeId child) {
        const auto& point = tree.nodes()[child].input;
        return horizontal ? point.get_x() : point.get_y();
      };
      std::ranges::sort(group, {}, [&](NodeId child) { return std::pair{position(child), child}; });
      const auto ids = std::span<const NodeId>(group);
      for (std::size_t cut = 1; cut < group.size(); ++cut) {
        if (position(group[cut - 1]) == position(group[cut])) {
          continue;
        }
        for (auto part : {ids.first(cut), ids.subspan(cut)}) {
          if (tree.splitBranch(id, part, tree.medianAnchor(id, part), objective)) {
            return true;
          }
        }
      }
    }
    // A median near the receivers can exceed the parent wire budget.
    // Share the donor's input corridor first, then try a junction on the
    // parent-to-donor path. A split adds no stage to either clock path.
    const bool has_fixed_receiver = leaf || std::ranges::any_of(children, [&](NodeId child) { return !tree.nodes()[child].generated; });
    if (has_fixed_receiver && objective == Objective::kMaterializedMargin && tree.environment().row_repair && branch.parent != kNoNode) {
      const auto supply = tree.nodes()[branch.parent].driverData().output;
      const auto output = branch.driverData().output;
      const auto corridor = Rect<int>{Point<int>{std::min(supply.get_x(), output.get_x()), std::min(supply.get_y(), output.get_y())},
                                      Point<int>{std::max(supply.get_x(), output.get_x()), std::max(supply.get_y(), output.get_y())}};
      for (const auto child : children | std::views::reverse) {
        const auto load = tree.nodes()[child].input;
        const auto junction = corridor.clamp(load);
        const auto group = std::span(&child, 1U);
        if (tree.splitBranch(id, group, output, objective) || (junction != output && tree.splitBranch(id, group, junction, objective))
            || tree.splitBranch(id, group, midpoint(output, load), objective)) {
          return true;
        }
      }
    }
    // Reuse a level already present on a deeper sibling only after the
    // same-level edits above fail. edit() still enforces the depth ceiling.
    if (objective == Objective::kMaterializedMargin && !leaf && branch.materialized_output_drv) {
      const auto output = branch.driverData().output;
      for (const auto child : children | std::views::reverse) {
        const auto destination = tree.nodes()[child].input;
        const auto center = midpoint(output, destination);
        const std::array anchors{center, midpoint(output, center), midpoint(center, destination)};
        for (const auto& anchor : anchors) {
          if (tree.insert(id, std::span(&child, 1U), anchor, objective, unlimited)) {
            return true;
          }
        }
      }
    }
    return false;
  }
  if (!tree.environment().preserve_closure_depth && objective == Objective::kMaterializedMargin
      && tree.insert(id, children, branch.driverData().output, objective, unlimited)) {
    return true;
  }
  for (std::size_t count = (children.size() + 1U) / 2U; count > 0U; count /= 2U) {
    const auto group = std::span<const NodeId>(children).last(count);
    if ((leaf || objective == Objective::kMaterializedMargin) && tree.splitBranch(id, group, far, objective)) {
      return true;
    }
    if ((!leaf || children.size() == 1U || repair) && tree.insert(id, group, midpoint(branch.driverData().output, far), objective, unlimited)) {
      return true;
    }
    if (objective == Objective::kMaterializedMargin && tree.insert(id, group, branch.driverData().output, objective, unlimited)) {
      return true;
    }
  }
  return false;
}

auto relieveElectrical(ClockTreeModel& tree, NodeId id) -> void
{
  const auto& stage = tree.nodes()[id];
  if (!stage.edit_net || stage.driverData().cap_limit_pf <= 0.0 || stage.driverData().children.empty()) {
    return;
  }
  const auto objective = marginObjective(tree, id);
  if (!objective) {
    return;
  }
  if (*objective == Objective::kSlewMargin) {
    const auto& environment = tree.environment();
    for (std::size_t attempt = 0; attempt < environment.masters.size() && tree.lateOutputSlew(id) > tree.stageSlewLimit(id); ++attempt) {
      if (!relieveElectricalOnce(tree, id, *objective, false)) {
        break;
      }
    }
    return;
  }
  const bool repair = tree.utilization(id, false) > 1.0;
  const std::array incumbent_slew_limits{stage.outputLimitNs(false), stage.outputLimitNs(true)};
  const auto max_attempts = repair ? stage.driverData().children.size() + tree.environment().masters.size() : 1U;
  for (std::size_t attempt = 0; attempt < max_attempts; ++attempt) {
    if (!relieveElectricalOnce(tree, id, *objective, repair) || !repair) {
      return;
    }
    if (tree.utilization(id, false) <= 1.0) {
      // A repaired net can receive a different resolved limit on writeback.
      // Try to recover its incumbent transition margin before materializing.
      const auto& slew = tree.nodes()[id].driverData().output_slew;
      for (const auto edge : {2U, 3U}) {
        if ((slew.valid & (1U << edge)) != 0U && slew.values[edge] > incumbent_slew_limits[edge - 2U]) {
          relieveElectricalOnce(tree, id, Objective::kSlewMargin, false);
          break;
        }
      }
      return;
    }
  }
}

auto tryReparent(ClockTreeModel& tree, NodeId child, Objective objective) -> bool
{
  const auto parent = tree.nodes()[child].parent;
  const auto ancestor = tree.nodes()[parent].parent;
  const bool electrical = objective == Objective::kMaterializedMargin;
  const bool terminal = electrical && tree.nodes()[child].endpoint && !tree.nodes()[child].driver();
  if ((!tree.nodes()[child].generated && !terminal) || (ancestor == kNoNode && !electrical)) {
    return false;
  }
  // After ordinary placement and sibling transfers stall, allow a
  // terminal to use spare capacitance on a same-depth leaf. The editor
  // still certifies the gate boundary, phase, placement and both loads.
  const auto& donor = tree.nodes()[parent].driverData();
  const bool repair_leaf
      = terminal && tree.environment().row_repair && tree.environment().preserve_closure_depth && donor.full_track_trunk_load_pf > donor.cap_limit_pf;
  const bool can_transfer = donor.children.size() > 1U;
  if (!electrical && !can_transfer) {
    return false;
  }
  if (can_transfer && !terminal && ancestor != kNoNode && tree.reparent(child, ancestor, objective)) {
    return true;
  }
  const auto& point = tree.nodes()[child].input;
  const auto cutoff = electrical ? 0.0 : tree.window(ancestor).latest();
  std::vector<std::pair<double, NodeId>> peers;
  const auto candidates = electrical ? tree.stageIds() : tree.nodes()[ancestor].driverData().children;
  const auto parent_depth = tree.depth(parent);
  const auto current_span = ManhattanDbu(point, tree.nodes()[parent].driverData().output);
  for (const auto peer : candidates) {
    const auto& receiver = tree.nodes()[peer];
    if (peer == parent || !receiver.generated || (terminal && !tree.leaf(peer)) || (!electrical && tree.leaf(peer))
        || receiver.driverData().children.size() >= receiver.driverData().fanout_limit) {
      continue;
    }
    const auto distance = ManhattanDbu(point, receiver.driverData().output);
    const auto& driver = receiver.driverData();
    const double headroom = driver.cap_limit_pf - driver.full_track_trunk_load_pf;
    const bool room_for_access = electrical && (tree.environment().independent_routes || repair_leaf)
                                 && headroom > tree.nodes()[child].inputData().pin_cap_pf + tree.environment().routing->fullTrackExtensionCapPf(distance);
    if (electrical ? tree.depth(peer) == parent_depth && (distance < current_span || room_for_access) : tree.window(peer).latest() < cutoff) {
      if (tree.environment().row_repair && electrical && !tree.canReconnect(child, peer)) {
        continue;
      }
      peers.emplace_back(distance, peer);
    }
  }
  std::ranges::sort(peers);
  const auto budget = electrical ? std::min(peers.size(), tree.nodes()[parent].driverData().fanout_limit) : peers.size();
  if (can_transfer && std::ranges::any_of(std::span(peers).first(budget), [&](const auto& peer) { return tree.reparent(child, peer.second, objective); })) {
    return true;
  }
  if (repair_leaf && can_transfer) {
    // A fixed receiver may be just outside a peer's reach. Recenter the
    // peer and transfer the pin in one depth- and phase-preserving edit.
    for (const auto& [distance, peer] : std::span(peers).first(budget)) {
      const auto& sink = tree.nodes()[peer].driverData();
      auto members = sink.children;
      members.push_back(child);
      const auto median = tree.medianAnchor(peer, members);
      if (tree.reparent(child, peer, objective, median) || tree.reparent(child, peer, objective, midpoint(sink.output, point))) {
        return true;
      }
    }
  }
  // Two full sibling nets can exchange subtrees without adding a
  // receiver. The editor verifies both clock boundaries and phases,
  // including in the presence of a shared gate or mux.
  if (!electrical || (!tree.environment().independent_routes && !repair_leaf && (terminal || !tree.environment().preserve_closure_depth))) {
    return false;
  }
  const auto origin = tree.nodes()[parent].driverData().output;
  std::vector<std::pair<double, NodeId>> exchanges;
  for (const auto peer : candidates) {
    const auto& other = tree.nodes()[peer];
    if (peer == parent || !other.generated || terminal != tree.leaf(peer) || tree.depth(peer) != parent_depth) {
      continue;
    }
    const auto output = other.driverData().output;
    const double incoming = ManhattanDbu(point, output);
    if (incoming >= current_span) {
      continue;
    }
    for (const auto choice : other.driverData().children) {
      const auto position = tree.nodes()[choice].input;
      const double outgoing = ManhattanDbu(position, origin);
      const double gain = current_span + ManhattanDbu(position, output) - incoming - outgoing;
      const auto& stage = other.driverData();
      const auto headroom = stage.cap_limit_pf - stage.full_track_trunk_load_pf;
      const auto extension = std::max(0.0, incoming - ManhattanDbu(position, output));
      const auto extra = tree.environment().independent_routes ? tree.environment().routing->promotedTrackExtensionCapPf(extension)
                                                               : tree.environment().routing->fullTrackExtensionCapPf(extension);
      if (outgoing < current_span && (gain > 0.0 || extra < headroom)) {
        exchanges.emplace_back(-gain, choice);
      }
    }
  }
  std::ranges::sort(exchanges);
  const auto limit = std::min(exchanges.size(), tree.nodes()[parent].driverData().fanout_limit);
  const auto exchange = [&](auto candidate) { return tree.exchangeReceiversForElectricalClosure(child, candidate.second); };
  if (std::ranges::any_of(std::span(exchanges).first(limit), exchange)) {
    return true;
  }
  if ((terminal && !repair_leaf) || !tree.environment().preserve_closure_depth) {
    return false;
  }
  // A farther receiver can still share an existing run. Price the change
  // in both net bounding boxes before certifying the complete routes.
  const auto reach = [&](NodeId id, NodeId omitted, const Point<int>& added) {
    const auto& stage = tree.nodes()[id].driverData();
    auto low = stage.output;
    auto high = stage.output;
    const auto include = [&](const Point<int>& pin) {
      low = {std::min(low.get_x(), pin.get_x()), std::min(low.get_y(), pin.get_y())};
      high = {std::max(high.get_x(), pin.get_x()), std::max(high.get_y(), pin.get_y())};
    };
    for (const auto receiver : stage.children) {
      if (receiver != omitted) {
        include(tree.nodes()[receiver].input);
      }
    }
    include(added);
    return ManhattanDbu(low, high);
  };
  const double donor_reach = reach(parent, kNoNode, origin);
  std::vector<std::pair<double, NodeId>> shared;
  for (const auto peer : candidates) {
    const auto& other = tree.nodes()[peer];
    if (peer == parent || !other.generated || tree.leaf(peer) != terminal || tree.depth(peer) != parent_depth) {
      continue;
    }
    const double peer_reach = reach(peer, kNoNode, other.driverData().output);
    for (const auto receiver : other.driverData().children) {
      const auto opposite = tree.nodes()[receiver].input;
      const auto donor_gain = donor_reach - reach(parent, child, opposite);
      const auto peer_gain = peer_reach - reach(peer, receiver, point);
      if (donor_gain > 0.0 && donor_gain + peer_gain >= 0.0) {
        shared.emplace_back(-donor_gain - peer_gain, receiver);
      }
    }
  }
  std::ranges::sort(shared);
  return std::ranges::any_of(std::span(shared).first(std::min(shared.size(), tree.nodes()[parent].driverData().fanout_limit)), exchange);
}

auto relieveCriticalLoad(ClockTreeModel& tree, NodeId id) -> void
{
  const auto stage = tree.nodes()[id];
  if (!stage.edit_net || stage.driverData().cap_limit_pf <= 0.0
      || std::max(stage.driverData().cap_pf, stage.driverData().timing_cap_pf) <= stage.driverData().cap_limit_pf) {
    return;
  }
  const auto cutoff = tree.window().latest() - tree.environment().target_ns;
  std::vector<NodeId> early;
  for (const auto child : stage.driverData().children) {
    if (tree.nodes()[child].reconnect && tree.window(child).latest() < cutoff) {
      early.push_back(child);
    }
  }
  std::ranges::sort(
      early, {}, [&](NodeId child) -> std::pair<double, NodeId> { return {-icts::ManhattanDbu(stage.driverData().output, tree.nodes()[child].input), child}; });
  for (const auto child : early) {
    if (tree.window(child).latest() < tree.window().latest() - tree.environment().target_ns && tryReparent(tree, child, Objective::kCriticalMargin)
        && std::max(tree.nodes()[id].driverData().cap_pf, tree.nodes()[id].driverData().timing_cap_pf) <= tree.nodes()[id].driverData().cap_limit_pf) {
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
    const bool accepted = tree.leaf(id) ? tree.splitBranch(id, group, anchor, Objective::kCriticalDelay)
                                        : tree.insert(id, group, midpoint(stage.driverData().output, anchor), Objective::kCriticalDelay,
                                                      std::numeric_limits<double>::infinity());
    if (accepted) {
      return;
    }
  }
}

auto shortenFork(ClockTreeModel& tree, NodeId id) -> void
{
  const auto stage = tree.nodes()[id];
  if (stage.driverData().children.empty() || tree.leaf(id)) {
    return;
  }
  const auto clock = tree.window();
  const auto late = *std::ranges::min_element(stage.driverData().children, {}, [&](NodeId child) -> std::pair<double, double> {
    const auto window = tree.window(child);
    return {minLateSlack(clock, window), -window.latest()};
  });
  const auto target = tree.nodes()[late].input;
  if (stage.parent != kNoNode) {
    const auto median = tree.medianAnchor(stage.parent, stage.driverData().children);
    if (median != target
        && (tree.move(id, median, std::nullopt, Objective::kCriticalDelay)
            || tree.move(id, midpoint(stage.driverData().output, median), std::nullopt, Objective::kCriticalDelay))) {
      tryReparent(tree, late, Objective::kCriticalDelay);
      return;
    }
  }
  for (const double fraction : {1.0, 0.5}) {
    const Point<int> anchor{static_cast<int>(std::lround(std::lerp(stage.driverData().output.get_x(), target.get_x(), fraction))),
                            static_cast<int>(std::lround(std::lerp(stage.driverData().output.get_y(), target.get_y(), fraction)))};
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
  for (const auto id : tree.nodes()[parent].driverData().children) {
    const auto& stage = tree.nodes()[id];
    if (stage.active && stage.generated && stage.driverData().children.size() == 1U && !tree.leaf(id)
        && minLateSlack(clock, tree.window(id)) > kTimingEpsilonNs) {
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

auto ClockTreeModel::sizeDetailedRouteTrunks(double area_ceiling) -> void
{
  if (!environment().routing->hasSpatialCoupling()) {
    return;
  }
  struct Candidate
  {
    bool within_slew_workpoint;
    double remaining_slack;
    double efficiency;
    NodeId stage;
    const DriverMaster* master;
  };
  const bool independent = environment().independent_routes;
  const bool refresh = environment().routing->hasPinAccessObstructions();
  const auto before = edits();
  std::size_t offered = 0U;
  SizingCache cache;
  // Updates change both the loaded stage and its supply. Reprice the next
  // round against the retained masters and their new input loads.
  const std::size_t rounds = refresh ? environment().masters.size() : 1U;
  for (std::size_t round = 0; round < rounds; ++round) {
    std::vector<Candidate> candidates;
    const auto clock = window();
    const double latest = clock.latest();
    const bool close_shared_skew = refresh && !independent && clock.skew() > environment().target_ns;
    for (const auto id : stageIds()) {
      const auto& node = _nodes[id];
      const auto& driver = node.driverData();
      if (!node.generated || !node.resize || leaf(id) || driver.cell == nullptr
          || (independent ? !RequiresDetailedTrunkCap(node, _nodes) : !wireDominates(id, driver.full_track_trunk_load_pf))) {
        continue;
      }
      const auto baseline = routeLoadResponse(id, *driver.cell);
      if (!baseline) {
        continue;
      }
      if (close_shared_skew && minLateSlack(clock, window(id)) > baseline->delay_penalty_ns + kTimingEpsilonNs) {
        // Spending drive on a branch whose projected exposure fits in
        // its late slack leaves less area for the limiting endpoints.
        continue;
      }
      const double si_workpoint = std::min(stageSlewLimit(id), loadedSlewLimit(0.0));
      const double sinks = static_cast<double>(node.localWindow().endpoints);
      const auto upstream_delay = [&](const FastStaLibertyCell& receiver) {
        const auto parent = node.parent;
        if (parent == kNoNode || _nodes[parent].driverData().cell == nullptr) {
          return 0.0;
        }
        const auto& upstream = _nodes[parent].driverData();
        const double load = upstream.timing_cap_pf + upstream.route_load_reserve_pf;
        const auto response = loadResponse(_nodes[parent], *upstream.cell, load, load + receiver.input_cap_pf - driver.cell->input_cap_pf);
        return response ? response->delay_penalty_ns : 0.0;
      };
      for (const auto& master : environment().masters) {
        const double area = master.liberty.area_um2 - driver.cell->area_um2;
        if (area <= 0.0 || !canResize(id, master)) {
          continue;
        }
        const auto response = routeLoadResponse(id, master.liberty);
        if (!response || response->output_slew_ns >= baseline->output_slew_ns) {
          continue;
        }
        const double stage_gain = baseline->projected_delay_ns - response->projected_delay_ns;
        if (!independent) {
          if (stage_gain > 0.0) {
            candidates.push_back({false, latest - window(id).latest() - baseline->delay_penalty_ns, stage_gain / area, id, &master});
          }
          continue;
        }
        const double upstream_penalty = upstream_delay(master.liberty);
        const auto parent = node.parent;
        const double upstream_sinks = parent == kNoNode ? sinks : static_cast<double>(_nodes[parent].localWindow().endpoints);
        const double gain = sinks * stage_gain - upstream_sinks * upstream_penalty;
        if (gain > kTimingEpsilonNs || baseline->output_slew_ns > si_workpoint) {
          const double slack = latest - window(id).latest();
          const double exposure = std::max(0.0, baseline->delay_penalty_ns - slack);
          const double recovered = std::min(exposure, std::max(0.0, baseline->delay_penalty_ns - response->delay_penalty_ns));
          candidates.push_back({baseline->output_slew_ns <= si_workpoint, refresh ? -exposure : 0.0, (gain + (refresh ? recovered : 0.0)) / area, id, &master});
        }
      }
    }
    std::ranges::stable_sort(candidates, {}, [](const Candidate& candidate) {
      return std::tuple{candidate.within_slew_workpoint, candidate.remaining_slack, -candidate.efficiency, candidate.stage};
    });
    const auto before_round = edits();
    offered += candidates.size();
    std::vector<bool> repriced(_nodes.size());
    for (const auto& candidate : candidates) {
      const auto& driver = _nodes[candidate.stage].driverData();
      if (!repriced[candidate.stage] && area() - driver.cell->area_um2 + candidate.master->liberty.area_um2 <= area_ceiling + 1e-9) {
        repriced[candidate.stage] = applyResize(candidate.stage, *candidate.master, Objective::kLoadedSlewMargin, nullptr, &cache);
      }
    }
    if (edits() == before_round) {
      break;
    }
  }
  CTSLOG.info(Loc::current(), "Projected-load trunk sizing: clock=", environment().clock_name, ", candidates=", offered, ", accepted=", edits() - before);
}

auto ClockTreeModel::trimLateBoundaryDelay() -> void
{
  for (const auto id : stageIds()) {
    const auto& stage = _nodes[id];
    if (!stage.active || !stage.boundary_delay || stage.driverData().children.size() != 1U || minLateSlack(window(), window(id)) > kTimingEpsilonNs) {
      continue;
    }
    // Only trim a marked alignment stage on the limiting leg. All edits
    // retain the normal reconnect, polarity, depth and directed checks.
    if (bypass(id, Objective::kCriticalDelay)) {
      continue;
    }
    const auto* cell = stage.driverData().cell;
    for (const auto& master : environment().masters) {
      if (cell && master.liberty.area_um2 > cell->area_um2 && resize(id, master, Objective::kCriticalDelay)) {
        break;
      }
    }
  }
}

// Quote the smallest effective upgrade on each exposed leg before
// spending slack elsewhere. This is a funding bound, not an edit:
// each resize still needs a site, parent capacity and full path checks.
auto ClockTreeModel::operatingUpgradeArea() const -> double
{
  double demand = 0.0;
  const double latest = window().latest();
  for (const auto id : stageIds()) {
    const auto& stage = _nodes[id];
    if (!stage.generated || !stage.resize || stage.balancing || stage.parent == kNoNode)
      continue;
    const auto* model = masterTiming(stage);
    if (!model || !model->reservesAccess())
      continue;
    const auto& cell = *stage.driverData().cell;
    const auto before = routeLoadResponse(id, cell);
    if (!before)
      continue;
    if (before->output_slew_ns <= model->operatingLimitNs(DrivesOnlyTerminals(stage, _nodes))
        && latest - window(id).latest() >= std::max(environment().target_ns, before->delay_penalty_ns))
      continue;
    double best = std::numeric_limits<double>::infinity();
    for (const auto& candidate : environment().masters) {
      const double cost = candidate.liberty.area_um2 - cell.area_um2;
      if (cost <= 0.0 || cost >= best || !canResize(id, candidate))
        continue;
      const auto after = routeLoadResponse(id, candidate.liberty);
      if (after && after->output_slew_ns < before->output_slew_ns && after->delay_penalty_ns < before->delay_penalty_ns)
        best = cost;
    }
    if (std::isfinite(best))
      demand += best;
  }
  return demand;
}

auto ClockTreeModel::recoverCouplingSensitivity(double area_ceiling) -> double
{
  using Clock = std::chrono::steady_clock;
  using Seconds = std::chrono::duration<double>;
  struct Trials
  {
    std::size_t count = 0U;
    Clock::duration time{};
  };
  constexpr auto reason_count = static_cast<std::size_t>(EditRejection::kCount);
  constexpr std::array<std::string_view, reason_count> reasons{"accepted",   "placement", "area",      "before_timing", "after_timing",
                                                               "net",        "route",     "trunk_cap", "cap",           "output_slew",
                                                               "input_slew", "recovery",  "objective", "clock_paths"};
  std::array<Trials, reason_count> trials;
  Clock::duration scan_time{};
  Clock::duration sort_time{};
  std::size_t rounds = 0U;
  std::size_t ranked = 0U;
  std::size_t trunk_cache_filtered = 0U;
  const auto masters = environment().masters;
  const auto* routing = environment().routing;
  const bool spatial = routing != nullptr && routing->hasSpatialCoupling();
  const bool guarded = environment().timing && environment().timing->reservesAccess();
  SizingCache cache;
  std::vector<StagePrices> stages;
  for (const auto id : stageIds()) {
    const auto& stage = _nodes[id];
    if (stage.parent != kNoNode && stage.generated && stage.resize && !stage.balancing && stage.driverData().cell != nullptr && stage.driverData().placement) {
      stages.push_back({.id = id, .signal = {}, .masters = {}, .rejected = std::vector<TrunkRejection>(masters.size())});
    }
  }
  std::vector<std::size_t> revisions(_nodes.size());
  // Ranking the full clock after every resize dominates the work on large
  // trees. Use one ranking for a group of edits to disjoint driver nets.
  const std::size_t batch_size = std::max(std::size_t{1}, environment().fanout_limit);
  std::vector<std::size_t> batch_touched(batch_size > 1U ? _nodes.size() : 0U);
  // This pass only changes drive and pose. The absolute latest of a
  // subtree depends on its local window and the signals on its root path.
  // Invalidate ancestors and the supply cone of each accepted resize once
  // per batch. Slack still uses the current global latest on every round.
  struct Exposure
  {
    double latest = 0.0;
    std::optional<CouplingResponse> response;
    bool dirty = true;
  };
  std::vector<Exposure> exposure(stages.size());
  std::vector<NodeId> slot(_nodes.size(), kNoNode);
  for (std::size_t i = 0; i < stages.size(); ++i) {
    slot[stages[i].id] = i;
  }
  std::vector<std::size_t> visited(_nodes.size());
  std::vector<NodeId> pending;
  const auto invalidate = [&](NodeId supply) {
    const auto mark = [&](NodeId id) {
      if (slot[id] != kNoNode) {
        exposure[slot[id]].dirty = true;
      }
    };
    for (auto id = _nodes[supply].parent; id != kNoNode; id = _nodes[id].parent) {
      mark(id);
    }
    pending.push_back(supply);
    while (!pending.empty()) {
      const auto id = pending.back();
      pending.pop_back();
      if (visited[id] == rounds)
        continue;
      visited[id] = rounds;
      mark(id);
      for (const auto child : _nodes[id].driverData().children) {
        if (_nodes[child].driver())
          pending.push_back(child);
      }
    }
  };
  std::size_t repriced = 0U;
  double reduced_ns = 0.0;
  for (;;) {
    ++rounds;
    const auto scan_started = Clock::now();
    const double latest = window().latest();
    std::vector<std::tuple<bool, double, double, std::size_t, std::size_t, double>> candidates;
    for (std::size_t i = 0; i < stages.size(); ++i) {
      auto& prices = stages[i];
      const auto id = prices.id;
      const auto& stage = _nodes[id];
      const auto response = [&](const FastStaLibertyCell& cell) -> std::optional<CouplingResponse> {
        for (const auto& [master, value] : prices.masters) {
          if (master == &cell) {
            return value;
          }
        }
        return prices.masters.emplace_back(&cell, routeLoadResponse(id, cell)).second;
      };
      auto& quote = exposure[i];
      if (quote.dirty) {
        ++repriced;
        quote.dirty = false;
        quote.response.reset();
        if (!guarded
            && ((spatial ? stage.driverData().route_load_reserve_pf <= 0.0 : stage.driverData().timing_cap_pf <= stage.driverData().cap_pf)
                || !wireDominates(id, stage.driverData().cap_pf + stage.driverData().route_load_reserve_pf))) {
          continue;
        }
        if (prices.signal != stage.signal || prices.cap_pf != stage.driverData().cap_pf || prices.timing_pf != stage.driverData().timing_cap_pf
            || prices.reserve_pf != stage.driverData().route_load_reserve_pf) {
          prices.signal = stage.signal;
          prices.cap_pf = stage.driverData().cap_pf;
          prices.timing_pf = stage.driverData().timing_cap_pf;
          prices.reserve_pf = stage.driverData().route_load_reserve_pf;
          prices.masters.clear();
        }
        quote.response = response(*stage.driverData().cell);
        if (quote.response) {
          quote.latest = window(id).latest();
        }
      }
      const auto& before = quote.response;
      if (!before) {
        continue;
      }
      const double slack = latest - quote.latest;
      const double excess_risk = std::max(0.0, before->delay_penalty_ns - slack);
      const auto* model = guarded ? masterTiming(stage) : nullptr;
      const bool exposed = model && model->reservesAccess() && before->output_slew_ns > model->operatingLimitNs(DrivesOnlyTerminals(stage, _nodes));
      if (!exposed && excess_risk == 0.0 && slack >= environment().target_ns) {
        continue;
      }
      for (std::size_t index = 0U; index < masters.size(); ++index) {
        const auto& master = masters[index];
        const double added_area = master.liberty.area_um2 - stage.driverData().cell->area_um2;
        const auto& blocked = prices.rejected[index];
        if (blocked.net != kNoNode && revisions[blocked.net] == blocked.revision) {
          ++trunk_cache_filtered;
          continue;
        }
        if (added_area <= 0.0 || _area + added_area > area_ceiling + 1e-9 || !canResize(id, master)) {
          continue;
        }
        const auto after = response(master.liberty);
        if (after && before->output_slew_ns - after->output_slew_ns > kTimingEpsilonNs) {
          const double reduction = before->delay_penalty_ns - after->delay_penalty_ns;
          if (reduction > kTimingEpsilonNs) {
            candidates.emplace_back(!exposed && excess_risk == 0.0, -reduction / added_area, -excess_risk, i, index, before->delay_penalty_ns);
          }
        }
      }
    }
    const auto sort_started = Clock::now();
    scan_time += sort_started - scan_started;
    ranked += candidates.size();
    std::ranges::sort(candidates);
    sort_time += Clock::now() - sort_started;
    std::size_t accepted = 0U;
    for (const auto& candidate : candidates) {
      const auto& [has_headroom, efficiency, risk, i, index, before_ns] = candidate;
      auto& stage = stages[i];
      const auto parent = _nodes[stage.id].parent;
      const double added_area = masters[index].liberty.area_um2 - _nodes[stage.id].driverData().cell->area_um2;
      if (added_area <= 0.0 || _area + added_area > area_ceiling + 1e-9) {
        continue;
      }
      double current_penalty = before_ns;
      if (accepted != 0U) {
        if (batch_touched[stage.id] == rounds || batch_touched[parent] == rounds) {
          continue;
        }
        const auto before = routeLoadResponse(stage.id, *_nodes[stage.id].driverData().cell);
        const auto after = routeLoadResponse(stage.id, masters[index].liberty);
        const double slack = window().latest() - window(stage.id).latest();
        if (!before || !after || before->output_slew_ns - after->output_slew_ns <= kTimingEpsilonNs
            || before->delay_penalty_ns - after->delay_penalty_ns <= kTimingEpsilonNs
            || ((!guarded || has_headroom) && slack >= before->delay_penalty_ns && slack >= environment().target_ns)) {
          continue;
        }
        current_penalty = before->delay_penalty_ns;
      }
      cache.rejected_trunk = kNoNode;
      cache.rejection = EditRejection::kNone;
      const auto trial_started = Clock::now();
      const bool resized = applyResize(stage.id, masters[index], Objective::kLoadedSlewMargin, nullptr, &cache);
      auto& stats = trials[static_cast<std::size_t>(cache.rejection)];
      stats.time += Clock::now() - trial_started;
      ++stats.count;
      if (!resized) {
        if (cache.rejected_trunk != kNoNode) {
          stage.rejected[index] = {cache.rejected_trunk, revisions[cache.rejected_trunk]};
        }
        continue;
      }
      // This pass only resizes in place. A changed driver or receiver can
      // invalidate a physical capacitance rejection on exactly these nets.
      invalidate(parent);
      ++revisions[stage.id];
      ++revisions[parent];
      reduced_ns += current_penalty - routeLoadResponse(stage.id, masters[index].liberty).value().delay_penalty_ns;
      if (++accepted == batch_size) {
        break;
      }
      batch_touched[stage.id] = batch_touched[parent] = rounds;
    }
    if (accepted == 0U) {
      std::ostringstream distribution;
      for (std::size_t i = 0; i < reasons.size(); ++i) {
        if (trials[i].count > 0U) {
          distribution << " " << reasons[i] << "=" << trials[i].count << "/" << Seconds(trials[i].time).count();
        }
      }
      CTSLOG.info(Loc::current(), "Coupling sizing trials: clock=", environment().clock_name, ", rounds=", rounds, ", ranked_candidates=", ranked,
                  ", repriced_stages=", repriced, ", reused_stages=", rounds * stages.size() - repriced, ", trunk_cache_filtered=", trunk_cache_filtered,
                  ", price_queries=", cache.price_queries, ", price_hits=", cache.price_hits, ", route_hits=", cache.route_hits,
                  ", route_wall_s=", Seconds(cache.route_time).count(), ", scan_wall_s=", Seconds(scan_time).count(),
                  ", sort_wall_s=", Seconds(sort_time).count(), ", outcomes_count/seconds=", distribution.str());
      return reduced_ns;
    }
  }
}

void ClockTreeModel::recoverTrunkHeadroom()
{
  // Conditioned gate chains carry a full timing and route certificate.
  // Their final polish already uses that certificate to constrain edits.
  if (!_environment->routing->hasSpatialCoupling() || std::ranges::any_of(_nodes, [](const Branch& branch) { return branch.resized_chain_net; })) {
    return;
  }
  constexpr auto objective = Objective::kTrunkHeadroom;
  constexpr double cap_epsilon_pf = 1e-10;
  const auto exposure = [&](NodeId id) {
    const auto& branch = _nodes[id];
    if (!branch.generated || !branch.edit_net || branch.driverData().children.empty() || !RequiresFullTrackCap(branch, _nodes)
        || branch.driverData().full_track_trunk_load_pf <= branch.driverData().cap_limit_pf / 2.0) {
      return 0.0;
    }
    const auto route = price(id);
    return route ? route->projectedTrunkLoadPf(branch.driverData().cap_limit_pf) - branch.driverData().cap_limit_pf : 0.0;
  };
  std::vector<std::pair<double, NodeId>> exposed;
  std::map<std::size_t, std::vector<NodeId>> stages_by_depth;
  for (const auto id : stageIds()) {
    if (_nodes[id].generated && _nodes[id].edit_net && !leaf(id)) {
      stages_by_depth[depth(id)].push_back(id);
    }
    if (const auto excess = exposure(id); excess > cap_epsilon_pf) {
      exposed.emplace_back(-excess, id);
    }
  }
  std::ranges::sort(exposed);
  std::size_t improved = 0U;
  std::size_t closed = 0U;
  for (const auto& entry : exposed) {
    const auto id = entry.second;
    const auto excess = exposure(id);
    if (excess <= cap_epsilon_pf) {
      ++closed;
      continue;
    }
    const auto& branch = _nodes[id];
    const auto children = branch.driverData().children;
    const auto point = branch.driverData().output;
    const auto median = medianAnchor(id, children);
    const auto farthest = *std::ranges::max_element(children, {}, [&](NodeId child) { return ManhattanDbu(point, _nodes[child].input); });
    const auto far = _nodes[farthest].input;
    const auto parent = branch.parent;
    const auto before = edits();
    const auto route = price(id);
    // Estimate the distance that needs to move from this trunk onto
    // adjoining nets. The transaction prices the actual legalized route.
    const auto trim_fraction = std::clamp(excess / route->full_track_wire_cap_pf, 0.0, 1.0);
    const auto along = [](const Point<int>& start, const Point<int>& end, double fraction) {
      return Point<int>{static_cast<int>(std::lround(std::lerp(start.get_x(), end.get_x(), fraction))),
                        static_cast<int>(std::lround(std::lerp(start.get_y(), end.get_y(), fraction)))};
    };
    const std::array anchors{
        along(point, far, trim_fraction), along(point, far, trim_fraction / 2.0), median, midpoint(point, median), midpoint(point, far), far};
    for (auto anchor = anchors.begin(); anchor != anchors.end(); ++anchor) {
      if (*anchor != point && std::find(anchors.begin(), anchor, *anchor) == anchor && move(id, *anchor, std::nullopt, objective)
          && exposure(id) <= cap_epsilon_pf) {
        break;
      }
    }
    if (exposure(id) > cap_epsilon_pf && parent != kNoNode && _nodes[parent].move) {
      const auto driver = _nodes[id].driverData().output;
      const auto supplier = _nodes[parent].driverData().output;
      const std::array chain{id, parent};
      for (const auto fraction : {trim_fraction, 2.0 * trim_fraction, 0.5}) {
        const auto target = along(driver, far, std::min(1.0, fraction));
        const auto support = along(supplier, target, std::min(1.0, fraction));
        const std::array anchors{target, support};
        if (moveChain(chain, anchors, objective) && exposure(id) <= cap_epsilon_pf) {
          break;
        }
      }
    }
    if (exposure(id) > cap_epsilon_pf && _nodes[farthest].driver()) {
      const auto driver = _nodes[id].driverData().output;
      const auto receiver = _nodes[farthest].driverData().output;
      for (const auto fraction : {trim_fraction, 0.25, 0.5, 0.75, 1.0}) {
        const auto target = along(receiver, driver, fraction);
        const std::array chain{id, farthest};
        const std::array anchors{along(driver, receiver, fraction / 2.0), target};
        const std::array receiver_only{driver, target};
        if ((moveChain(chain, receiver_only, objective) || moveChain(chain, anchors, objective)) && exposure(id) <= cap_epsilon_pf) {
          break;
        }
      }
    }
    if (parent != kNoNode && exposure(id) > cap_epsilon_pf && _nodes[farthest].parent == id && children.size() >= 2U) {
      const double old_span = ManhattanDbu(far, _nodes[id].driverData().output);
      std::vector<std::pair<double, NodeId>> peers;
      for (const auto peer : stages_by_depth[depth(id)]) {
        const auto& destination = _nodes[peer].driverData();
        if (peer == id || destination.children.size() >= destination.fanout_limit) {
          continue;
        }
        const double span = ManhattanDbu(far, destination.output);
        if (span < old_span && canReconnect(farthest, peer)) {
          peers.emplace_back(span, peer);
        }
      }
      std::ranges::sort(peers);
      const auto trials = std::min(peers.size(), children.size());
      std::ranges::any_of(std::span{peers}.first(trials), [&](const auto& peer) { return reparent(farthest, peer.second, objective); });
    }
    improved += edits() != before;
    closed += exposure(id) <= cap_epsilon_pf;
  }
  if (!exposed.empty()) {
    CTSLOG.info(Loc::current(), "Clock trunk routing headroom: clock=", _environment->clock_name, ", exposed=", exposed.size(), ", improved=", improved,
                ", closed=", closed);
  }
}

auto RepairClockDrv(ClockTreeModel& tree, std::span<const NodeId> materialized_violating_nodes, bool measured_only,
                    const std::unordered_set<std::string>* skip_nets, std::unordered_set<std::string>* stalled_nets_out) -> void
{
  std::vector<bool> targeted(tree.nodes().size());
  for (const auto id : materialized_violating_nodes) {
    if (id >= targeted.size()) {
      continue;
    }
    targeted[id] = true;
    const auto& node = tree.nodes()[id];
    if (const auto parent = node.parent; parent != kNoNode && (node.materialized_input_drv || !node.materialized_output_drv)) {
      targeted[parent] = true;
    }
  }
  for (const auto id : tree.stageIds()) {
    if (measured_only && !targeted[id]) {
      continue;
    }
    const auto& net_name = tree.nodes()[id].netName();
    if (skip_nets != nullptr && !net_name.empty() && skip_nets->contains(net_name)) {
      continue;
    }
    const bool trace = targeted[id] && tree.environment().row_repair != nullptr && tree.environment().preserve_closure_depth;
    const auto initial_edits = tree.edits();
    if (trace) {
      tree._repair_rejections.fill(0U);
    }
    const auto exposed_trunk = [&] {
      const auto& driver = tree.nodes()[id].driverData();
      return driver.full_track_trunk_load_pf > driver.cap_limit_pf && !tree.leaf(id);
    };
    if (targeted[id] && tree.environment().preserve_closure_depth && (exposed_trunk() || tree.utilization(id, false) <= 1.0)) {
      // An exposed trunk needs the materialized policy even if it is
      // already above budget in the local model. Only that policy can
      // transfer generated subtrees or split them beside their donor.
      const bool output_drv = tree.nodes()[id].materialized_output_drv;
      const auto projected_legal = [&] {
        if (!output_drv) {
          return true;
        }
        const auto timing = tree.price(id);
        if (!timing) {
          return false;
        }
        const auto& branch = tree.nodes()[id];
        const auto& nominal = branch.driverData().output_slew;
        for (std::size_t edge = 0; edge < nominal.values.size(); ++edge) {
          const auto& projected = timing->projected_output_slew;
          const auto& distributed = timing->distributed_projected_slew;
          const double limit = branch.outputLimitNs((edge & 1U) != 0U);
          const auto mask = 1U << edge;
          if ((distributed.valid & mask) && distributed.values[edge] > limit + kTimingEpsilonNs) {
            return false;
          }
          if ((projected.valid & mask)
              && (projected.values[edge] > limit + kTimingEpsilonNs
                  || ((nominal.valid & mask) && nominal.values[edge] + projected.values[edge] - timing->output_slew.values[edge] > limit + kTimingEpsilonNs))) {
            return false;
          }
        }
        return true;
      };
      const auto attempts = tree.nodes()[id].driverData().children.size() + 1U;
      for (std::size_t attempt = 0U; attempt < attempts; ++attempt) {
        if (!relieveElectricalOnce(tree, id, Objective::kMaterializedMargin, true)
            || (tree.utilization(id, false) <= 1.0 && !exposed_trunk() && projected_legal())) {
          break;
        }
      }
    } else {
      const auto before = tree.edits();
      if (tree.utilization(id, false) > 1.0) {
        relieveElectrical(tree, id);
      }
      if (targeted[id] && tree.edits() == before) {
        relieveElectricalOnce(tree, id, Objective::kMaterializedMargin, true);
      }
    }
    if (trace && tree.edits() == initial_edits && tree.nodes()[id].materialized_output_drv) {
      if (tree.repairDriverPair(id)) {
        CTSLOG.info(Loc::current(), "Clock electrical joint edit: net=", tree.nodes()[id].netName(),
                    ", parent=", tree.nodes()[tree.nodes()[id].parent].netName());
      } else if (!tree.leaf(id) && tree.pullTrunkReceiver(id)) {
        CTSLOG.info(Loc::current(), "Clock electrical receiver pull: net=", tree.nodes()[id].netName());
      } else if (!tree.leaf(id) && tree.downsizeTrunkReceiver(id)) {
        CTSLOG.info(Loc::current(), "Clock electrical receiver downsize: net=", tree.nodes()[id].netName());
      }
    }
    if (stalled_nets_out != nullptr && targeted[id] && tree.edits() == initial_edits && !net_name.empty()) {
      stalled_nets_out->insert(net_name);
    }
    if (trace) {
      using Reason = ClockTreeModel::EditRejection;
      const auto count = [&](Reason rejection) { return tree._repair_rejections[static_cast<std::size_t>(rejection)]; };
      CTSLOG.info(Loc::current(), "Clock electrical retry: net=", tree.nodes()[id].netName(), ", edits=", tree.edits() - initial_edits,
                  ", placement=", count(Reason::kPlacement), ", route=", count(Reason::kRoute), ", projected_cap=", count(Reason::kTrunkCap),
                  ", cap=", count(Reason::kCap), ", output_slew=", count(Reason::kOutputSlew), ", input_slew=", count(Reason::kInputSlew),
                  ", objective=", count(Reason::kObjective), ", clock_paths=", count(Reason::kClockPaths));
    }
  }
}

auto ClockTreeModel::sizeCriticalTrunks(std::string_view clock, unsigned checkpoint) -> bool
{
  constexpr auto objective = Objective::kTrunkSizing;
  const bool before_skew_balance = checkpoint == 2U;
  const auto masters = environment().masters;
  const auto stages = stageIds();
  const double initial_area = area();
  const auto edits_before = edits();
  const double initial_arrival = clock.empty() ? 0.0 : totalLateArrival();
  SizingCache cache;
  using Candidate = std::tuple<double, NodeId, std::size_t, std::size_t>;
  std::priority_queue<Candidate, std::vector<Candidate>, std::greater<>> candidates;
  std::vector<std::size_t> revision(_nodes.size());
  std::size_t ranked = 0U;
  std::array<std::size_t, static_cast<std::size_t>(EditRejection::kCount)> outcomes{};
  decltype(outcomes) probe_outcomes{};
  const auto eligible = [&](NodeId id) {
    if (id == kNoNode) {
      return false;
    }
    const auto& stage = _nodes[id];
    return stage.generated && !stage.balancing && stage.resize && !leaf(id) && stage.driverData().cell != nullptr;
  };
  std::vector<std::vector<NodeId>> levels;
  double trunk_area = 0.0;
  std::size_t trunk_count = 0U;
  std::size_t trunk_fanout = 0U;
  for (const auto id : stages) {
    if (eligible(id)) {
      const auto level = depth(id);
      if (levels.size() <= level) {
        levels.resize(level + 1U);
      }
      levels[level].push_back(id);
      trunk_area += _nodes[id].driverData().cell->area_um2;
      trunk_fanout += _nodes[id].driverData().children.size();
      ++trunk_count;
    }
  }
  const double checkpoint_ceiling = _area_ceiling;
  if (before_skew_balance && trunk_fanout != 0U) {
    // Reserve the equivalent area of one tier feeding the existing trunks
    // at their measured mean fanout. Each edit must also improve total ADP.
    const double mean_fanout = static_cast<double>(trunk_fanout) / trunk_count;
    const double distributed_reserve = trunk_area / mean_fanout;
    // Preserve a wider entrance's characterized drive allowance when that
    // already exceeds the distributed reserve.
    double entrance_footprint = 0.0;
    for (const auto id : levels.size() > 1U ? std::span<const NodeId>(levels[1]) : std::span<const NodeId>{}) {
      double area = _nodes[id].driverData().cell->area_um2;
      for (const auto& master : masters | std::views::reverse) {
        if (master.liberty.area_um2 <= area) {
          break;
        }
        const auto replacement = resizeReplacement(id, master, objective);
        double gain = 0.0;
        if (replacement && edit({{id, *replacement}}, id, objective, nullptr, nullptr, nullptr, nullptr, &cache, &gain, true, true) && gain > 0.0) {
          area = master.liberty.area_um2;
          break;
        }
      }
      entrance_footprint += area;
    }
    const double entrance_reserve = masters.empty() ? 0.0 : entrance_footprint - masters.front().liberty.area_um2;
    _area_ceiling = std::min(_area_ceiling, initial_area + std::max(distributed_reserve, entrance_reserve));
  }
  std::size_t batch_members = 0U;
  std::size_t batch_commits = 0U;
  using Replacement = std::pair<NodeId, Branch>;
  std::vector<std::vector<Branch>> stronger_options(_nodes.size());
  std::vector<std::size_t> option(_nodes.size());
  const auto fits = [&](const Branch& stage, double new_area) { return (area() - stage.driverData().cell->area_um2) + new_area <= _area_ceiling + 1e-9; };
  struct SingleTrial
  {
    bool legal;
    double gain;
    EditRejection rejection;
    NodeId trunk;
    NodeId late;
    NodeId early;
  };
  using TrialKey = std::tuple<NodeId, const FastStaLibertyCell*, bool>;
  std::map<TrialKey, SingleTrial> single_trials;
  auto trial_revision = edits();
  double trial_arrival = totalLateArrival();
  std::size_t reused_single_trials = 0U;
  std::size_t probe_stops = 0U;
  const auto test_single = [&](NodeId id, const Branch& replacement, bool probe, double& gain) {
    if (trial_revision != edits()) {
      single_trials.clear();
      trial_revision = edits();
      trial_arrival = totalLateArrival();
    }
    // A legal probe already measured the sink sum for this exact pose.
    // Use the same area arithmetic and strict ADP test as edit().
    // An electrical failure can precede the measurement, so its default
    // zero gain must not suppress a coordinated supply or path repair.
    if (!probe) {
      const auto prior = single_trials.find({id, replacement.driverData().cell, true});
      if (prior != single_trials.end()) {
        const auto& result = prior->second;
        const double next_area = area() - _nodes[id].driverData().cell->area_um2 + replacement.driverData().cell->area_um2;
        if ((result.legal && next_area * (trial_arrival - result.gain) >= area() * trial_arrival) || result.rejection == EditRejection::kObjective) {
          ++probe_stops;
          gain = result.gain;
          cache.rejection = EditRejection::kObjective;
          cache.rejected_trunk = cache.rejected_late = cache.rejected_early = kNoNode;
          return false;
        }
      }
    }
    const TrialKey key{id, replacement.driverData().cell, probe};
    if (const auto found = single_trials.find(key); found != single_trials.end()) {
      const auto& trial = found->second;
      gain = trial.gain;
      cache.rejection = trial.rejection;
      cache.rejected_trunk = trial.trunk;
      cache.rejected_late = trial.late;
      cache.rejected_early = trial.early;
      ++reused_single_trials;
      return trial.legal;
    }
    // The replacement and legalized pose are deterministic for a master on
    // this retained tree. Both modes are read-only, but enforce different budgets.
    const bool legal = edit({{id, replacement}}, id, objective, nullptr, nullptr, nullptr, nullptr, &cache, &gain, before_skew_balance, probe);
    single_trials.emplace(key, SingleTrial{legal, gain, cache.rejection, cache.rejected_trunk, cache.rejected_late, cache.rejected_early});
    return legal;
  };
  const auto commit_batch = [&](const std::vector<Replacement>& batch) {
    const double before_area = area();
    const double before_arrival = totalLateArrival();
    if (!edit(batch, batch.front().first, objective, nullptr, nullptr, nullptr, nullptr, &cache, nullptr, before_skew_balance)) {
      ++outcomes[static_cast<std::size_t>(cache.rejection)];
      return false;
    }
    ++batch_commits;
    batch_members += batch.size();
    if (!clock.empty()) {
      CTSLOG.info(Loc::current(), "Coordinated trunk sizing: checkpoint=", checkpoint, ", clock=", clock, ", depth=", depth(batch.front().first),
                  ", members=", batch.size(), ", area_added_um2=", area() - before_area, ", sink_arrival_gain_ns=", before_arrival - totalLateArrival(),
                  ", adp_before=", before_arrival * before_area, ", adp_after=", totalLateArrival() * area());
    }
    return true;
  };
  const auto try_batch = [&](auto&& self, std::vector<Replacement> batch) -> void {
    while (batch.size() > 1U) {
      if (commit_batch(batch)) {
        return;
      }
      // Splitting isolates conflicting edits. A failed whole-level cost
      // objective is not a conflict between disjoint nets.
      if (cache.rejection == EditRejection::kObjective) {
        return;
      }
      if (cache.rejection == EditRejection::kTrunkCap) {
        const auto net = cache.rejected_trunk;
        const auto drop = std::ranges::find_if(batch | std::views::reverse, [&](const auto& entry) { return _nodes[entry.first].parent == net; });
        if (drop.base() != batch.begin()) {
          batch.erase(std::prev(drop.base()));
          continue;
        }
      }
      if (cache.rejection == EditRejection::kClockPaths) {
        const auto on_leg = [&](NodeId id, NodeId endpoint) {
          for (auto node = endpoint; node != kNoNode; node = _nodes[node].parent) {
            if (node == id) {
              return true;
            }
          }
          return false;
        };
        const auto late_match = std::ranges::find_if(batch, [&](const auto& entry) {
          const auto id = entry.first;
          return on_leg(id, cache.rejected_late) && !on_leg(id, cache.rejected_early) && option[id] + 1U < stronger_options[id].size();
        });
        const auto early_match = std::ranges::find_if(batch, [&](const auto& entry) {
          const auto id = entry.first;
          return on_leg(id, cache.rejected_early) && !on_leg(id, cache.rejected_late) && option[id] + 1U < stronger_options[id].size();
        });
        if (late_match != batch.end() && early_match != batch.end()) {
          const auto late = late_match->first;
          const auto early = early_match->first;
          late_match->second = stronger_options[late][++option[late]];
          early_match->second = stronger_options[early][++option[early]];
          continue;
        }
        if (late_match != batch.end()) {
          const auto id = late_match->first;
          late_match->second = stronger_options[id][++option[id]];
          continue;
        }
        const auto drop = std::ranges::find_if(batch, [&](const auto& entry) { return on_leg(entry.first, cache.rejected_early); });
        if (drop != batch.end()) {
          batch.erase(drop);
          continue;
        }
      }
      if (cache.rejection == EditRejection::kArea) {
        const auto lowest_weight
            = std::ranges::min_element(batch, {}, [&](const auto& entry) { return std::pair{_nodes[entry.first].localWindow().endpoints, entry.first}; });
        batch.erase(lowest_weight);
        continue;
      }
      // Prefer a split between parent nets so siblings can retry together.
      const auto center = batch.begin() + batch.size() / 2U;
      const auto different_parent = [&](const auto& entry) { return _nodes[entry.first].parent != _nodes[center->first].parent; };
      auto middle = std::ranges::find_if(center, batch.end(), different_parent);
      if (middle == batch.end()) {
        const auto last = std::ranges::find_if(std::make_reverse_iterator(center), batch.rend(), different_parent);
        middle = last.base() == batch.begin() ? center : last.base();
      }
      self(self, {batch.begin(), middle});
      self(self, {middle, batch.end()});
      return;
    }
  };
  for (;;) {
    const auto round_start = edits();
    for (const auto& level : levels) {
      if (level.size() < 2U) {
        continue;
      }
      std::vector<Replacement> batch;
      for (const auto id : level) {
        auto& options = stronger_options[id];
        options.clear();
        option[id] = 0U;
        const auto old_area = _nodes[id].driverData().cell->area_um2;
        for (const auto& master : masters) {
          if (master.liberty.area_um2 <= old_area || !fits(_nodes[id], master.liberty.area_um2)) {
            continue;
          }
          const auto next = resizeReplacement(id, master, objective);
          double gain = 0.0;
          if (next) {
            const bool legal = test_single(id, *next, true, gain);
            ++probe_outcomes[static_cast<std::size_t>(cache.rejection)];
            if (legal && gain > 0.0) {
              options.push_back(*next);
            }
          } else {
            ++probe_outcomes[static_cast<std::size_t>(EditRejection::kPlacement)];
          }
        }
        if (!options.empty()) {
          batch.emplace_back(id, options.front());
        }
      }
      std::ranges::sort(batch, {}, [&](const auto& entry) {
        const auto id = entry.first;
        return std::tuple{_nodes[id].parent, -static_cast<double>(_nodes[id].localWindow().endpoints), id};
      });
      if (batch.size() > 1U && batch.size() <= masters.size() && _nodes[batch.front().first].parent == _nodes[batch.back().first].parent) {
        auto coordinated = batch;
        const auto match_strengths = [&](auto&& search, std::size_t slot, double added_area) -> bool {
          if (area() + added_area > _area_ceiling) {
            return false;
          }
          if (slot == coordinated.size()) {
            return commit_batch(coordinated);
          }
          auto& [id, next] = coordinated[slot];
          for (const auto& replacement : stronger_options[id]) {
            next = replacement;
            if (search(search, slot + 1U, added_area + next.driverData().cell->area_um2 - _nodes[id].driverData().cell->area_um2)) {
              return true;
            }
          }
          return false;
        };
        if (match_strengths(match_strengths, 0U, 0.0)) {
          continue;
        }
      }
      const auto level_start = edits();
      try_batch(try_batch, std::move(batch));
      if (edits() != level_start && !level.empty() && depth(level.front()) > 1U) {
        break;
      }
    }
    if (edits() == round_start) {
      break;
    }
  }
  std::size_t coupled_commits = 0U;
  const bool conditioned_chain = std::ranges::any_of(_nodes, [](const Branch& node) { return node.resized_chain_net; });
  const auto try_adjacent = [&](NodeId id, const DriverMaster& master) {
    const auto ranked = resizeReplacement(id, master, objective);
    if (!ranked) {
      return std::optional<NodeId>{};
    }
    auto neighbors = _nodes[id].driverData().children;
    neighbors.push_back(_nodes[id].parent);
    std::erase_if(neighbors, [&](NodeId neighbor) { return !eligible(neighbor); });
    std::ranges::stable_sort(neighbors, std::greater{}, [&](NodeId neighbor) { return _nodes[neighbor].localWindow().endpoints; });
    // A useful single edit provides an electrically feasible starting point.
    // Test its nearest supplying or receiving trunk before publishing it.
    for (const auto neighbor : neighbors) {
      const auto area_before = _nodes[neighbor].driverData().cell->area_um2;
      for (const auto& alternative : masters) {
        if (alternative.liberty.area_um2 <= area_before || !fits(_nodes[neighbor], alternative.liberty.area_um2)) {
          continue;
        }
        const auto adjacent = resizeReplacement(neighbor, alternative, objective);
        double gain = 0.0;
        if (!adjacent || !test_single(neighbor, *adjacent, true, gain) || gain <= 0.0) {
          continue;
        }
        if (commit_batch({{id, *ranked}, {neighbor, *adjacent}})) {
          ++coupled_commits;
          return std::optional{neighbor};
        }
      }
    }
    return std::optional<NodeId>{};
  };
  const auto rank = [&](NodeId id) {
    const auto& stage = _nodes[id];
    if (!eligible(id)) {
      return;
    }
    ++revision[id];
    const double old_area = stage.driverData().cell->area_um2;
    for (std::size_t index = 0U; index < masters.size(); ++index) {
      const auto& master = masters[index];
      const double added_area = master.liberty.area_um2 - old_area;
      if (added_area <= 0.0 || !fits(stage, master.liberty.area_um2)) {
        continue;
      }
      const auto replacement = resizeReplacement(id, master, objective);
      double gain = 0.0;
      if (replacement) {
        const bool legal = test_single(id, *replacement, false, gain);
        ++outcomes[static_cast<std::size_t>(cache.rejection)];
        if (legal) {
          candidates.emplace(-gain / added_area, id, index, revision[id]);
          ++ranked;
        }
      }
    }
  };
  for (;;) {
    const auto round_start = edits();
    for (const auto id : stages) {
      rank(id);
    }
    while (!candidates.empty()) {
      const auto [negative_efficiency, id, index, ranked_revision] = candidates.top();
      candidates.pop();
      if (revision[id] != ranked_revision) {
        continue;
      }
      const auto before_area = area();
      const auto before_arrival = totalLateArrival();
      const auto coupled = conditioned_chain && before_skew_balance ? try_adjacent(id, masters[index]) : std::optional<NodeId>{};
      if (coupled || applyResize(id, masters[index], objective, nullptr, &cache, before_skew_balance)) {
        if (!clock.empty() && !coupled) {
          CTSLOG.info(Loc::current(), "Single trunk sizing: checkpoint=", checkpoint, ", clock=", clock, ", depth=", depth(id),
                      ", area_added_um2=", area() - before_area, ", sink_arrival_gain_ns=", before_arrival - totalLateArrival());
        }
        rank(id);
        const auto parent = _nodes[id].parent;
        if (parent != kNoNode) {
          rank(parent);
          for (const auto sibling : _nodes[parent].driverData().children) {
            if (sibling != id) {
              rank(sibling);
            }
          }
        }
        for (const auto child : _nodes[id].driverData().children) {
          rank(child);
        }
        if (coupled) {
          rank(*coupled);
          for (const auto child : _nodes[*coupled].driverData().children) {
            rank(child);
          }
        }
      }
    }
    // Revisit distant branches once the local queue drains. A change at the
    // clock-wide timing frontier can make a previously rejected edit legal.
    if (edits() == round_start) {
      break;
    }
  }
  std::size_t no_gain_stops = 0U;
  std::size_t parent_stops = 0U;
  // A cap- or path-blocked resize may need a different tier to change in the
  // same transaction. Start from the loaded upper branches and use the failed
  // check to pick the next stage. All edits share the ordinary CP2 budgets.
  if (conditioned_chain || (before_skew_balance && ranked == 0U)) {
    for (const auto& level : levels) {
      auto sources = level;
      std::ranges::stable_sort(sources, std::greater{}, [&](NodeId id) { return _nodes[id].localWindow().endpoints; });
      for (const auto source : sources) {
        if (std::ranges::none_of(_nodes[source].driverData().children, eligible) && !eligible(_nodes[source].parent)) {
          continue;
        }
        std::vector<Replacement> proposal;
        const auto strengthen = [&](NodeId id) {
          if (id == kNoNode || !eligible(id)) {
            return false;
          }
          const auto old = std::ranges::find(proposal, id, &Replacement::first);
          const double old_area = (old == proposal.end() ? _nodes[id] : old->second).driverData().cell->area_um2;
          for (const auto& master : masters) {
            if (master.liberty.area_um2 > old_area && fits(_nodes[id], master.liberty.area_um2)) {
              if (auto replacement = resizeReplacement(id, master, objective)) {
                if (old == proposal.end()) {
                  proposal.emplace_back(id, std::move(*replacement));
                } else {
                  old->second = std::move(*replacement);
                }
                return true;
              }
            }
          }
          return false;
        };
        if (!strengthen(source)) {
          continue;
        }
        bool cap_blocked = false;
        for (std::size_t step = 0U; step < levels.size(); ++step) {
          if (proposal.size() > 1U && commit_batch(proposal)) {
            ++coupled_commits;
            break;
          }
          if (proposal.size() == 1U) {
            double gain = 0.0;
            const bool legal = test_single(source, proposal.front().second, false, gain);
            // Electrical checks can terminate before gain is evaluated.
            // Preserve a supply-limited pair independently of that missing value.
            cap_blocked = cache.rejection == EditRejection::kTrunkCap || cache.rejection == EditRejection::kCap;
            if (!legal && !cap_blocked && gain <= 0.0) {
              ++no_gain_stops;
              break;
            }
          }
          if (proposal.size() == 2U && proposal.back().first == _nodes[source].parent && cache.rejection == EditRejection::kObjective) {
            // A previously cap-blocked receiver may now fit a faster
            // master on the same pair. Never add another ancestor here.
            if (cap_blocked && strengthen(source)) {
              continue;
            }
            ++parent_stops;
            break;
          }
          if (cache.rejection == EditRejection::kArea) {
            break;
          }
          if (cache.rejection == EditRejection::kTrunkCap) {
            if (!strengthen(cache.rejected_trunk)) {
              break;
            }
            continue;
          }
          if (cache.rejection == EditRejection::kClockPaths && cache.rejected_late != kNoNode) {
            const auto on_early_leg = [&](NodeId id) {
              for (auto early = cache.rejected_early; early != kNoNode; early = _nodes[early].parent) {
                if (early == id) {
                  return true;
                }
              }
              return false;
            };
            bool matched = false;
            for (auto id = cache.rejected_late; id != kNoNode && !on_early_leg(id); id = _nodes[id].parent) {
              if (std::ranges::find(proposal, id, &Replacement::first) == proposal.end() && strengthen(id)) {
                matched = true;
                break;
              }
            }
            if (matched) {
              continue;
            }
          }
          if (cache.rejection == EditRejection::kObjective && proposal.size() > 1U && strengthen(source)) {
            continue;
          }
          // When the sized cell is faster in isolation, its own input
          // load can dominate. Reprice the supplying trunk before reducing
          // the load or accepting a smaller improvement.
          auto parent = _nodes[proposal.back().first].parent;
          if (parent == kNoNode || !strengthen(parent)) {
            break;
          }
        }
      }
    }
  }
  const double sizing_ceiling = _area_ceiling;
  _area_ceiling = checkpoint_ceiling;
  if (!clock.empty()) {
    const double final_arrival = totalLateArrival();
    CTSLOG.info(
        Loc::current(), "Sink-weighted trunk sizing: checkpoint=", checkpoint, ", clock=", clock, ", ranked=", ranked, ", accepted=", edits() - edits_before,
        ", no_gain_stops=", no_gain_stops, ", parent_objective_stops=", parent_stops, ", batch_commits=", batch_commits, ", batch_members=", batch_members,
        ", coupled_commits=", coupled_commits, ", area_added_um2=", area() - initial_area, ", area_ceiling_um2=", sizing_ceiling,
        ", adp_before=", initial_area * initial_arrival, ", adp_after=", area() * final_arrival, ", sink_arrival_gain_ns=", initial_arrival - final_arrival,
        ", reused_single_trials=", reused_single_trials, ", probe_stops=", probe_stops,
        ", trunk_cap_rejected=", outcomes[static_cast<std::size_t>(EditRejection::kTrunkCap)],
        ", slew_rejected=", outcomes[static_cast<std::size_t>(EditRejection::kOutputSlew)] + outcomes[static_cast<std::size_t>(EditRejection::kInputSlew)],
        ", objective_rejected=", outcomes[static_cast<std::size_t>(EditRejection::kObjective)],
        ", path_rejected=", outcomes[static_cast<std::size_t>(EditRejection::kClockPaths)],
        ", area_rejected=", outcomes[static_cast<std::size_t>(EditRejection::kArea)],
        ", probe_area_rejected=", probe_outcomes[static_cast<std::size_t>(EditRejection::kArea)],
        ", probe_trunk_cap_rejected=", probe_outcomes[static_cast<std::size_t>(EditRejection::kTrunkCap)],
        ", probe_output_slew_rejected=", probe_outcomes[static_cast<std::size_t>(EditRejection::kOutputSlew)],
        ", probe_input_slew_rejected=", probe_outcomes[static_cast<std::size_t>(EditRejection::kInputSlew)],
        ", probe_placement_rejected=", probe_outcomes[static_cast<std::size_t>(EditRejection::kPlacement)]);
  }
  return batch_commits != 0U;
}

auto OptimizeClockDelay(ClockTreeModel& tree, bool size_for_coupling, std::string_view clock, unsigned checkpoint) -> CouplingSizingResult
{
  const bool pipeline = tree.environment().checkpoint == Checkpoint::kDelayReduction;
  if (!pipeline) {
    for (unsigned round = 0U; round < 2U; ++round) {
      for (const auto id : tree.stageIds()) {
        relieveElectrical(tree, id);
      }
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
      baseline_nodes.push_back({node.active, node.parent, node.input, node.driverData().output, node.driverData().children.size()});
    }
  }
  const auto& environment = tree.environment();
  const bool shared_boundary = pipeline && !environment.independent_routes && environment.has_fixed_subtree_boundary;
  // Collapse can remove alignment shared by otherwise independent sinks.
  // Leave that topology to recovery under the full directed path budget.
  if (pipeline && !shared_boundary) {
    for (const auto id : tree.stageIds()) {
      auto removed = tree.bypass(id, Objective::kRepeaterCollapse);
      if (!removed) {
        tree.bypassWithParentRecenter(id, Objective::kRepeaterCollapse);
      }
    }
  }
  if (!size_for_coupling) {
    const auto sizing_checkpoint = pipeline ? static_cast<unsigned>(Checkpoint::kDelayReduction) : checkpoint;
    const bool skew_limited
        = pipeline && !environment.independent_routes && environment.routing->hasPinAccessObstructions() && tree.window().skew() > environment.target_ns;
    if (skew_limited) {
      tree.strengthenDelayCuts(clock, sizing_checkpoint);
    }
    const bool sized = !shared_boundary && tree.sizeCriticalTrunks(clock, sizing_checkpoint);
    if (!sized && !skew_limited) {
      tree.strengthenDelayCuts(clock, sizing_checkpoint);
    }
  }
  auto previous = std::numeric_limits<double>::infinity();
  for (std::size_t sweep = 0; (!pipeline || sweep == 0U) && lateEdgeSum(tree.window()) < previous - kTimingEpsilonNs; ++sweep) {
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
      if (!size_for_coupling && tree.leaf(id)) {
        const auto* cell = tree.nodes()[id].driverData().cell;
        for (const auto& master : tree.environment().masters) {
          if (master.liberty.area_um2 > cell->area_um2 && tree.resize(id, master, Objective::kCriticalDelay)) {
            break;
          }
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
      if (cur.active != prev.active || cur.parent != prev.parent || cur.input != prev.input || cur.driverData().output != prev.output
          || cur.driverData().children.size() != prev.child_count) {
        mark(id);
        mark(prev.parent);
        mark(cur.parent);
      }
    }
    StraightenClockChains(tree, Objective::kStraighten, touched);
  }
  return size_for_coupling ? RecoverCouplingMargin(tree) : CouplingSizingResult{};
}

auto RecoverCouplingMargin(ClockTreeModel& tree, double area_ceiling) -> CouplingSizingResult
{
  const double before_funding = tree.area();
  const auto edits_before = tree.edits();
  if (tree.environment().timing && tree.environment().timing->reservesAccess()) {
    const auto demand = tree.operatingUpgradeArea();
    const auto funding = std::max(0.0, demand - (area_ceiling - before_funding));
    CTSLOG.info(Loc::current(), "Clock operating margin: clock=", tree.environment().clock_name, ", upgrade_area_um2=", demand, ", funding_um2=", funding);
    FundLoadedSlewRecovery(tree, funding);
  } else {
    FundLoadedSlewRecovery(tree);
  }
  const double after_funding = tree.area();
  const auto funding_count = tree.edits() - edits_before;
  const double reduction_ns = tree.recoverCouplingSensitivity(area_ceiling);
  return {.funding_downsizes = funding_count,
          .freed_area_um2 = before_funding - after_funding,
          .sensitivity_upsizes = tree.edits() - edits_before - funding_count,
          .spent_area_um2 = tree.area() - after_funding,
          .sensitivity_reduced_ns = reduction_ns};
}

}  // namespace icts::optimization

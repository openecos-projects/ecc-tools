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
/** @file ClockEditDelta.cc @brief Bounded topology, placement and strength edit construction. */
#include <algorithm>
#include <cmath>
#include <functional>
#include <iomanip>
#include <limits>
#include <map>
#include <numeric>
#include <set>
#include <string>
#include <utility>

#include "ClockTreeModel.hh"
#include "Logger.hh"
#include "io/Wrapper.hh"

namespace icts::optimization {
namespace {

auto limit(double design, double liberty) -> double
{
  return liberty > 0.0 ? std::min(design, liberty) : design;
}

auto relocate(Branch& branch, const LocalLegalization::CellPlacement& pose) -> void
{
  branch.editDriver().placement = pose;
  branch.input = pose.origin + pose.geometry.input_offset_dbu;
  branch.editDriver().output = pose.origin + pose.geometry.output_offset_dbu;
}

auto setMaster(Branch& branch, const icts::DriverMaster& master, const ClockOptEnv& environment) -> void
{
  branch.editDriver().cell = &master.liberty;
  branch.editInput().receiver_cell = &master.liberty;
  branch.editInput().input_layers = master.input_layers;
  branch.editDriver().output_layers = master.output_layers;
  branch.editInput().pin_cap_pf = master.liberty.input_cap_pf;
  for (std::size_t edge = 0U; edge < 2U; ++edge) {
    branch.editInput().input_limit_by_edge_ns[edge] = limit(environment.slewLimitNs(edge), master.liberty.input_slew_limit_ns);
    branch.editDriver().output_limit_by_edge_ns[edge] = limit(environment.slewLimitNs(edge), master.liberty.output_slew_limit_ns);
  }
  branch.editInput().input_limit_ns = std::min(branch.editInput().input_limit_by_edge_ns[0], branch.editInput().input_limit_by_edge_ns[1]);
  branch.editDriver().output_limit_ns = std::min(branch.editDriver().output_limit_by_edge_ns[0], branch.editDriver().output_limit_by_edge_ns[1]);
  branch.editDriver().cap_limit_pf = limit(environment.cap_limit_pf, master.liberty.output_cap_limit_pf);
  branch.editDriver().driver_cap_limit_pf = branch.driverData().cap_limit_pf;
  if (environment.electrical_limits == nullptr || environment.wrapper == nullptr) {
    return;
  }
  const auto resolve = [&](const std::string& port, std::optional<double> cap_fallback) -> ClockPinElectricalLimits {
    const auto name = branch.driverData().instance.empty() ? std::string{} : branch.driverData().instance.value() + "/" + port;
    const auto& cell_master = master.liberty.cell_master;
    return environment.electrical_limits->clockPin({name, cell_master, port}, environment.wrapper->readLibertyElectricalPin(cell_master, port),
                                                   environment.clock_name, UsableElectricalLimit(environment.slew_limit_ns), cap_fallback,
                                                   environment.design_slew_limit_ns, environment.design_cap_limit_pf);
  };
  const auto input = resolve(master.liberty.input_port, std::nullopt);
  const auto output = resolve(master.liberty.output_port, UsableElectricalLimit(environment.cap_limit_pf));
  for (std::size_t edge = 0U; edge < 2U; ++edge) {
    branch.editInput().input_limit_by_edge_ns[edge] = input.slew_ns[edge].value_or(std::numeric_limits<double>::infinity());
    branch.editDriver().output_limit_by_edge_ns[edge] = output.slew_ns[edge].value_or(std::numeric_limits<double>::infinity());
  }
  branch.editInput().input_edge_limits_resolved = true;
  branch.editDriver().output_edge_limits_resolved = true;
  branch.editInput().input_limit_ns = std::ranges::min(branch.inputData().input_limit_by_edge_ns);
  branch.editDriver().output_limit_ns = std::ranges::min(branch.driverData().output_limit_by_edge_ns);
  branch.editDriver().cap_limit_pf = output.cap_pf.value_or(std::numeric_limits<double>::infinity());
  branch.editDriver().driver_cap_limit_pf = branch.driverData().cap_limit_pf;
  branch.editDriver().driver_cap_forced = output.cap_forced;
  branch.editInput().receiver_cap_limit_pf = input.cap_pf;
}
}  // namespace

auto ClockTreeModel::editChain(std::span<const NodeId> chain, std::span<const Point<int>> desired_outputs, Objective objective,
                               std::span<const DriverMaster* const> masters) -> bool
{
  if (chain.empty() || chain.size() != desired_outputs.size() || (!masters.empty() && masters.size() != chain.size())) {
    return false;
  }
  std::vector<LocalLegalization::CellRequest> requests;
  requests.reserve(chain.size());
  std::vector<std::pair<NodeId, Branch>> replacements;
  replacements.reserve(chain.size());
  for (std::size_t i = 0U; i < chain.size(); ++i) {
    const auto id = chain[i];
    auto next = _nodes[id];
    if (!next.move || !next.active || next.parent == kNoNode || !next.edit_net || !_nodes[next.parent].edit_net) {
      return false;
    }
    if (!masters.empty() && masters[i]) {
      setMaster(next, *masters[i], *_environment);
    }
    const auto master = std::ranges::find_if(_environment->masters, [&](const auto& item) -> bool { return &item.liberty == next.driverData().cell; });
    if (master == _environment->masters.end()) {
      return false;
    }
    requests.push_back({.name = "chain_" + std::to_string(id), .desired_output = desired_outputs[i], .geometry = master->geometry});
    replacements.emplace_back(id, std::move(next));
  }
  const auto placed = placeEdit(
      {
          .environment = {},
          .cells = std::move(requests),
          .prepared_environment = _environment->placement,
          .additional_reserved_rects = {},
      },
      chain);
  if (!placed.success || placed.placements.size() != chain.size()) {
    return false;
  }
  bool moved_any = false;
  for (std::size_t i = 0U; i < chain.size(); ++i) {
    const auto id = chain[i];
    auto& next = replacements[i].second;
    relocate(next, placed.placements[i]);
    moved_any = moved_any || next.driverData().cell != _nodes[id].driverData().cell || next.input != _nodes[id].input
                || next.driverData().output != _nodes[id].driverData().output;
  }
  if (!moved_any || !edit(replacements, chain.front(), objective)) {
    return false;
  }
  if (_capture_edits) {
    _captured_edits.push_back({.kind = EditKind::kMoveChain,
                               .objective = objective,
                               .target = chain.front(),
                               .desired_output = {},
                               .chain_outputs = {desired_outputs.begin(), desired_outputs.end()},
                               .direct_nodes = {chain.begin(), chain.end()},
                               .upstream_parent = _nodes[chain.front()].parent});
  }
  return true;
}

auto ClockTreeModel::medianAnchor(NodeId parent, std::span<const NodeId> children) const -> Point<int>
{
  // Coordinate-wise medians minimize total Manhattan distance.
  std::vector<int> xs{_nodes[parent].driverData().output.get_x()};
  std::vector<int> ys{_nodes[parent].driverData().output.get_y()};
  xs.reserve(children.size() + 1U);
  ys.reserve(children.size() + 1U);
  for (const auto id : children) {
    xs.push_back(_nodes[id].input.get_x());
    ys.push_back(_nodes[id].input.get_y());
  }
  const auto median = [](std::vector<int>& coordinates) -> int {
    const auto middle = coordinates.begin() + static_cast<std::ptrdiff_t>(coordinates.size() / 2U);
    std::ranges::nth_element(coordinates, middle);
    return *middle;
  };
  return {median(xs), median(ys)};
}

auto ClockTreeModel::recenterBypassParent(std::vector<std::pair<NodeId, Branch>>& changes, NodeId parent, Objective objective) -> bool
{
  auto& next = changes.back().second;
  const auto& current = _nodes[parent];
  const auto anchor = medianAnchor(current.parent, next.driverData().children);
  const auto orientation = current.driverData().placement ? std::optional{current.driverData().placement->orientation} : std::nullopt;
  const auto try_master = [&](const icts::DriverMaster& master) -> bool {
    const auto placement = pose(master, anchor, orientation, std::span(&parent, 1U));
    if (!placement) {
      return false;
    }
    relocate(next, *placement);
    setMaster(next, master, *_environment);
    return (next.input != current.input || next.driverData().output != current.driverData().output || next.driverData().cell != current.driverData().cell)
           && edit(changes, parent, objective);
  };
  const auto current_master
      = std::ranges::find_if(_environment->masters, [&](const auto& master) -> bool { return &master.liberty == current.driverData().cell; });
  if (current_master != _environment->masters.end() && try_master(*current_master)) {
    return true;
  }
  for (const auto& master : _environment->masters) {
    if (master.liberty.area_um2 > current.driverData().cell->area_um2 && canResize(parent, master) && try_master(master)) {
      return true;
    }
  }
  return false;
}

auto ClockTreeModel::bypass(NodeId id, Objective objective) -> bool
{
  return bypassImpl(id, objective, false);
}

auto ClockTreeModel::bypassWithParentRecenter(NodeId id, Objective objective) -> bool
{
  return bypassImpl(id, objective, true);
}

auto ClockTreeModel::bypassImpl(NodeId id, Objective objective, bool recenter_parent) -> bool
{
  auto removed = _nodes[id];
  if (!removed.active || !removed.remove || removed.parent == kNoNode || removed.driverData().children.empty()
      || (objective != Objective::kLateSubtree && removed.driverData().children.size() > 2U) || leaf(id)) {
    return false;
  }
  if (objective == Objective::kRepeaterCollapse && (!removed.generated || removed.balancing || removed.driverData().children.size() != 1U)) {
    return false;
  }
  // Delay reduction protects padding away from the late frontier. Final
  // recovery lets the clock-window comparison decide whether it is needed.
  if (objective != Objective::kFinalMerge && removed.balancing && window(id).latest() < window().latest() - kTimingEpsilonNs) {
    return false;
  }
  const auto parent_id = removed.parent;
  auto parent = _nodes[parent_id];
  if (recenter_parent
      && (!removed.generated || (removed.driverData().children.size() != 1U && objective != Objective::kFinalMerge && objective != Objective::kLateSubtree)
          || !parent.move || parent.driverData().cell == nullptr || parent.parent == kNoNode || !_nodes[parent.parent].edit_net)) {
    return false;
  }
  std::erase(parent.editDriver().children, id);
  if (parent.driverData().children.size() + removed.driverData().children.size() > parent.driverData().fanout_limit) {
    return false;
  }
  removed.active = false;
  std::vector<std::pair<NodeId, Branch>> changes{{id, std::move(removed)}};
  for (const auto child : _nodes[id].driverData().children) {
    if (!canReconnect(child, parent_id)) {
      return false;
    }
    auto next = _nodes[child];
    next.parent = parent_id;
    parent.editDriver().children.push_back(child);
    changes.emplace_back(child, std::move(next));
  }
  changes.emplace_back(parent_id, std::move(parent));
  const auto apply = [&] {
    if (objective != Objective::kLateSubtree) {
      return edit(changes, parent_id, objective);
    }
    SizingCache witness;
    return edit(changes, parent_id, objective, nullptr, nullptr, nullptr, nullptr, &witness) || repairSkewPaths(changes, parent_id, witness, objective);
  };
  bool accepted = recenter_parent ? recenterBypassParent(changes, parent_id, objective) : apply();
  if (!accepted && objective == Objective::kLateSubtree && !recenter_parent && _nodes[parent_id].generated) {
    // Removing a cell frees area and changes the electrical load on its
    // predecessor. Try driving the joined wire with that area in the same edit.
    const auto& current = _nodes[parent_id].driverData();
    for (const auto& master : _environment->masters) {
      if (master.liberty.area_um2 <= current.cell->area_um2 || master.liberty.area_um2 > current.cell->area_um2 + _nodes[id].driverData().cell->area_um2) {
        continue;
      }
      if (auto driver = resizeReplacement(parent_id, master, objective)) {
        driver->editDriver().children = changes.back().second.driverData().children;
        changes.back().second = std::move(*driver);
        if (apply()) {
          accepted = true;
          break;
        }
      }
    }
  }
  if (!accepted) {
    return false;
  }
  if (_capture_edits) {
    _captured_edits.push_back({.kind = recenter_parent ? EditKind::kBypassWithParentRecenter : EditKind::kBypass,
                               .objective = objective,
                               .target = id,
                               .desired_output = {},
                               .chain_outputs = {},
                               .direct_nodes = _nodes[id].driverData().children,
                               .upstream_parent = parent_id});
  }
  return true;
}

auto ClockTreeModel::hasBalancingHeadroom(NodeId child, std::size_t before, std::size_t after) const -> bool
{
  if (after <= before) {
    return true;
  }
  const auto branch = window(child);
  const auto clock = window();
  const double required = static_cast<double>(after - before) * std::max(kTimingEpsilonNs, _environment->min_stage_delay_ns);
  for (std::size_t state = 2U; state < 4U; ++state) {
    if ((branch.valid & clock.valid & (1U << state)) != 0U && clock.max[state] - branch.max[state] < required) {
      return false;
    }
  }
  return true;
}

auto ClockTreeModel::distributeUnderfilledLeaf(NodeId donor, std::span<const NodeId> expected) -> bool
{
  auto removed = _nodes[donor];
  const auto parent = removed.parent;
  if (!removed.active || !removed.remove || removed.balancing || !leaf(donor) || parent == kNoNode || !_nodes[parent].edit_net) {
    return false;
  }
  struct Receiver
  {
    NodeId id;
    Branch branch;
    double reach;
  };
  std::vector<Receiver> receivers;
  std::size_t free_slots = 0U;
  const auto gather = [&](NodeId feeder) {
    for (const auto id : _nodes[feeder].driverData().children) {
      const auto& node = _nodes[id];
      const auto& driver = node.driverData();
      if (id != donor && node.active && node.generated && node.edit_net && !node.balancing && leaf(id) && depth(id) <= depth(donor)
          && driver.children.size() < driver.fanout_limit) {
        free_slots += driver.fanout_limit - driver.children.size();
        double reach = 0.0;
        for (const auto load : driver.children) {
          reach = std::max(reach, _environment->routing->distance(driver.output, _nodes[load].input));
        }
        receivers.push_back({id, node, reach});
      }
    }
  };
  gather(parent);
  if (const auto grandparent = _nodes[parent].parent; grandparent != kNoNode) {
    for (const auto peer : _nodes[grandparent].driverData().children) {
      if (peer != parent && _nodes[peer].generated) {
        gather(peer);
      }
    }
  }
  const auto& loads = _nodes[donor].driverData().children;
  const bool independently_routed = _environment->independent_routes && _environment->routing->hasTrackPromotion();
  if (loads.empty() || loads.size() > free_slots) {
    return false;
  }
  std::vector<std::pair<NodeId, Branch>> edits;
  for (const auto load : loads) {
    const auto original_reach = _environment->routing->distance(removed.driverData().output, _nodes[load].input);
    const auto distance = [&](const auto& receiver) {
      const auto& [id, node, reach] = receiver;
      if (node.driverData().children.size() >= node.driverData().fanout_limit || !canReconnect(load, id)) {
        return std::numeric_limits<double>::infinity();
      }
      const auto next = _environment->routing->distance(node.driverData().output, _nodes[load].input);
      // Independent leaves may combine adjacent delivery regions. The
      // transaction checks the resulting load, transition and clock paths.
      const double bound = independently_routed ? reach + original_reach : std::max(reach, original_reach);
      return next <= bound ? next : std::numeric_limits<double>::infinity();
    };
    const auto target = std::ranges::min_element(receivers, {}, distance);
    if (!std::isfinite(distance(*target))) {
      return false;
    }
    auto node = _nodes[load];
    node.parent = target->id;
    target->branch.editDriver().children.push_back(load);
    edits.emplace_back(load, std::move(node));
  }
  for (auto& [id, node, reach] : receivers) {
    if (node.driverData().children.size() != _nodes[id].driverData().children.size()) {
      edits.emplace_back(id, std::move(node));
    }
  }
  auto feeder = _nodes[parent];
  std::erase(feeder.editDriver().children, donor);
  removed.active = false;
  edits.emplace_back(parent, std::move(feeder));
  edits.emplace_back(donor, std::move(removed));
  // Record the feeder and every load/destination pair atomically. A
  // filtered replay must not silently select different receiving leaves.
  std::vector<NodeId> direct;
  if (_capture_edits || !expected.empty()) {
    direct = {donor, parent};
    for (const auto& [id, next] : edits) {
      if (next.parent != _nodes[id].parent) {
        direct.push_back(id);
        direct.push_back(next.parent);
      }
    }
    if (!expected.empty() && !std::ranges::equal(direct, expected)) {
      return false;
    }
  }
  if (!edit(edits, parent, Objective::kFinalMerge)) {
    return false;
  }
  if (_capture_edits) {
    _captured_edits.push_back({.kind = EditKind::kDistributeLeaf,
                               .objective = Objective::kFinalMerge,
                               .target = donor,
                               .desired_output = {},
                               .chain_outputs = {},
                               .direct_nodes = std::move(direct),
                               .upstream_parent = parent});
  }
  return true;
}

}  // namespace icts::optimization

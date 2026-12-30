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

auto collectSplitChildren(const std::vector<Branch>& nodes, NodeId donor, std::span<const NodeId> children, Objective objective, Branch& retained, NodeId next,
                          std::vector<std::pair<NodeId, Branch>>& changes) -> bool
{
  for (const auto child : children) {
    const auto& receiver = nodes[child];
    const bool generated_branch = objective == Objective::kMaterializedMargin && receiver.generated;
    const bool preserved_branch = objective == Objective::kMaterializedMargin && !receiver.generated && receiver.driver() && receiver.repair_reconnect;
    if (receiver.parent != donor || (!receiver.endpoint && !generated_branch && !preserved_branch) || (!receiver.reconnect && !preserved_branch)) {
      return false;
    }
    auto moved = receiver;
    moved.parent = next;
    changes.emplace_back(child, std::move(moved));
    std::erase(retained.editDriver().children, child);
  }
  return true;
}

}  // namespace

auto ClockTreeModel::merge(NodeId donor, NodeId keeper, Objective objective, const TimingWindow* recovery_baseline) -> bool
{
  return mergeImpl(donor, keeper, objective, recovery_baseline, std::nullopt);
}

auto ClockTreeModel::mergeTrunksAt(NodeId donor, NodeId keeper, const Point<int>& anchor) -> bool
{
  if (_nodes[donor].parent != _nodes[keeper].parent || _nodes[donor].driverData().children.size() != 1U || !_nodes[keeper].move) {
    return false;
  }
  return mergeImpl(donor, keeper, Objective::kTrunkRecenter, nullptr, std::nullopt, anchor);
}

auto ClockTreeModel::mergeImpl(NodeId donor, NodeId keeper, Objective objective, const TimingWindow* recovery_baseline,
                               std::optional<std::size_t> forced_master, std::optional<Point<int>> anchor) -> bool
{
  auto removed = _nodes[donor];
  auto retained = _nodes[keeper];
  const bool terminal_merge = objective == Objective::kFinalMerge && leaf(donor) && leaf(keeper);
  if (donor == keeper || !removed.active || !retained.active || !removed.remove || !retained.generated || !retained.edit_net || removed.parent == kNoNode
      || retained.parent == kNoNode || (!terminal_merge && (leaf(donor) || leaf(keeper))) || removed.driverData().children.empty()
      || retained.driverData().children.size() + removed.driverData().children.size() > retained.driverData().fanout_limit) {
    return false;
  }
  if (terminal_merge && depth(keeper) > depth(donor)) {
    return false;
  }
  const auto old_parent = removed.parent;
  const auto other_parent = retained.parent;
  if (old_parent != other_parent
      && (_nodes[old_parent].parent == kNoNode || _nodes[old_parent].parent != _nodes[other_parent].parent
          || _nodes[old_parent].driverData().children.size() <= 1U)) {
    return false;
  }
  if (!_nodes[old_parent].edit_net) {
    return false;
  }
  auto parent = _nodes[old_parent];
  std::erase(parent.editDriver().children, donor);
  removed.active = false;
  std::vector<std::pair<NodeId, Branch>> changes{{donor, std::move(removed)}, {old_parent, std::move(parent)}};
  const auto old_stages = balancingAncestors(donor);
  const auto new_stages = balancingAncestors(keeper);
  for (const auto child : _nodes[donor].driverData().children) {
    if (!canReconnect(child, keeper) || !hasBalancingHeadroom(child, old_stages, new_stages)) {
      return false;
    }
    auto next = _nodes[child];
    next.parent = keeper;
    retained.editDriver().children.push_back(child);
    changes.emplace_back(child, std::move(next));
  }
  changes.emplace_back(keeper, std::move(retained));
  const auto focus = old_parent == other_parent ? old_parent : _nodes[old_parent].parent;
  const auto keeper_area = _nodes[keeper].driverData().cell->area_um2;
  const auto combined_area = keeper_area + _nodes[donor].driverData().cell->area_um2;
  const auto try_merge = [&](std::size_t master_index) -> bool {
    if (master_index != kNoNode) {
      const auto& master = _environment->masters[master_index];
      if (master.liberty.area_um2 <= keeper_area || master.liberty.area_um2 >= combined_area - 1e-9) {
        return false;
      }
      auto resized = resizeReplacement(keeper, master, objective);
      if (!resized) {
        return false;
      }
      auto& next_keeper = changes.back().second;
      resized->editDriver().children = std::move(next_keeper.editDriver().children);
      next_keeper = std::move(*resized);
    }
    if (anchor) {
      auto& next_keeper = changes.back().second;
      const auto master = std::ranges::find_if(_environment->masters, [&](const auto& item) { return &item.liberty == next_keeper.driverData().cell; });
      const auto placed = master == _environment->masters.end() ? std::nullopt : pose(*master, *anchor, std::nullopt, std::array{donor, keeper});
      if (!placed) {
        return false;
      }
      relocate(next_keeper, *placed);
    }
    if (!edit(changes, focus, objective, nullptr, recovery_baseline)) {
      return false;
    }
    if (_capture_edits) {
      auto direct_nodes = _nodes[donor].driverData().children;
      direct_nodes.push_back(keeper);
      _captured_edits.push_back({.kind = EditKind::kMerge,
                                 .objective = objective,
                                 .target = donor,
                                 .keeper = keeper,
                                 .master_index = master_index,
                                 .desired_output = anchor.value_or(Point<int>{}),
                                 .chain_outputs = {},
                                 .use_baseline = recovery_baseline != nullptr,
                                 .direct_nodes = std::move(direct_nodes),
                                 .upstream_parent = old_parent});
    }
    return true;
  };
  if (forced_master) {
    return try_merge(*forced_master);
  }
  if (try_merge(kNoNode)) {
    return true;
  }
  if (objective == Objective::kCoalesce || objective == Objective::kRecovery || objective == Objective::kFinalMerge || objective == Objective::kCriticalDelay) {
    for (std::size_t index = 0U; index < _environment->masters.size(); ++index) {
      const auto area = _environment->masters[index].liberty.area_um2;
      if (area >= combined_area - 1e-9) {
        break;
      }
      if (area > keeper_area && try_merge(index)) {
        return true;
      }
    }
  }
  return false;
}

auto ClockTreeModel::takeCapturedEdits() -> std::vector<ClockTreeEdit>
{
  return std::exchange(_captured_edits, {});
}

auto ClockTreeModel::replayEdit(const ClockTreeEdit& saved_edit, const TimingWindow* baseline) -> bool
{
  const auto* const recovery_baseline = saved_edit.use_baseline ? baseline : nullptr;
  if (saved_edit.use_baseline && recovery_baseline == nullptr) {
    return false;
  }
  switch (saved_edit.kind) {
    case EditKind::kPadding:
      return insert(saved_edit.target, saved_edit.direct_nodes, saved_edit.desired_output, saved_edit.objective, _area_ceiling);
    case EditKind::kResize:
      return applyResize(saved_edit.target, _environment->masters[saved_edit.master_index], saved_edit.objective, recovery_baseline, nullptr,
                         saved_edit.before_skew_balance);
    case EditKind::kResizeBatch: {
      std::vector<std::pair<NodeId, Branch>> replacements;
      for (std::size_t i = 0U; i < saved_edit.direct_nodes.size(); ++i) {
        const auto id = saved_edit.direct_nodes[i];
        if (id >= _nodes.size() || !_nodes[id].active || saved_edit.batch_masters[i] >= _environment->masters.size()) {
          return false;
        }
        const auto& master = _environment->masters[saved_edit.batch_masters[i]];
        const auto& current = _nodes[id];
        const bool resize = current.driverData().cell != &master.liberty;
        if (resize ? !canResize(id, master) : !current.move) {
          return false;
        }
        // A path partner can move without changing drive. Re-legalize the
        // recorded pose against the surviving edits, then reprice the group.
        const auto output = saved_edit.chain_outputs[i];
        const auto orientation = current.driverData().placement ? std::optional{current.driverData().placement->orientation} : std::nullopt;
        const auto placed = pose(master, output, orientation, std::span(&id, 1U));
        if (!placed) {
          return false;
        }
        auto& next = replacements.emplace_back(id, current).second;
        relocate(next, *placed);
        if (resize) {
          setMaster(next, master, *_environment);
        } else if (next.driverData().output == current.driverData().output
                   || _environment->routing->blocksPinAccessMove(current.driverData().output, next.driverData().output)) {
          return false;
        }
      }
      CutTrial cut;
      return edit(replacements, saved_edit.target, saved_edit.objective, nullptr, nullptr, saved_edit.delay_cut ? &cut : nullptr, nullptr, nullptr, nullptr,
                  saved_edit.before_skew_balance);
    }
    case EditKind::kDistributeLeaf:
      return distributeUnderfilledLeaf(saved_edit.target, saved_edit.direct_nodes);
    case EditKind::kReparent:
      return _nodes[saved_edit.target].parent == saved_edit.upstream_parent
             && reparent(saved_edit.target, saved_edit.keeper, saved_edit.objective,
                         saved_edit.chain_outputs.empty() ? std::nullopt : std::optional{saved_edit.chain_outputs.front()});
    case EditKind::kMove:
      return move(saved_edit.target, saved_edit.desired_output, saved_edit.orientation, saved_edit.objective);
    case EditKind::kMoveChain:
      return moveChain(saved_edit.direct_nodes, saved_edit.chain_outputs, saved_edit.objective);
    case EditKind::kBypass:
      return bypass(saved_edit.target, saved_edit.objective);
    case EditKind::kBypassWithParentRecenter:
      return bypassWithParentRecenter(saved_edit.target, saved_edit.objective);
    case EditKind::kMerge:
      if (saved_edit.objective == Objective::kTrunkRecenter) {
        return mergeTrunksAt(saved_edit.target, saved_edit.keeper, saved_edit.desired_output);
      }
      return mergeImpl(saved_edit.target, saved_edit.keeper, saved_edit.objective, recovery_baseline, saved_edit.master_index);
  }
  return false;
}

auto ClockTreeModel::reparent(NodeId child, NodeId to, Objective objective, std::optional<Point<int>> anchor) -> bool
{
  auto branch = _nodes[child];
  const auto from = branch.parent;
  const bool terminal_transfer
      = objective == Objective::kMaterializedMargin && branch.endpoint && !branch.driver() && from != kNoNode && leaf(to) && depth(from) == depth(to);
  if (!branch.active || (!branch.generated && !terminal_transfer) || from == kNoNode || child == to || from == to || !_nodes[to].active
      || !_nodes[from].edit_net || (leaf(to) && objective != Objective::kMaterializedMargin) || _nodes[from].driverData().children.size() < 2U
      || _nodes[to].driverData().children.size() >= _nodes[to].driverData().fanout_limit || !canReconnect(child, to)) {
    return false;
  }
  const auto ancestor = _nodes[from].parent;
  const bool compact_trunks = objective == Objective::kTrunkRecenter && _environment->compact_repaired_trunks;
  const bool use_peer_stage
      = _nodes[to].generated
        && (((objective == Objective::kTrunkHeadroom || objective == Objective::kMaterializedMargin || compact_trunks) && depth(from) == depth(to))
            || (objective == Objective::kBalance && leaf(child) && depth(child) == depth(to)
                && std::ranges::none_of(branch.driverData().children, [&](auto id) { return _nodes[id].driver(); })));
  // An ancestor, an adjacent branch, or a same-depth driver cannot
  // be a descendant of the branch being moved.
  if ((!use_peer_stage && (ancestor == kNoNode || (to != ancestor && _nodes[to].parent != ancestor)))
      || !hasBalancingHeadroom(child, balancingAncestors(from), balancingAncestors(to))) {
    return false;
  }
  auto old_parent = _nodes[from];
  std::erase(old_parent.editDriver().children, child);
  auto parent = _nodes[to];
  if (anchor) {
    const bool repair = objective == Objective::kMaterializedMargin && _environment->preserve_closure_depth && _environment->row_repair;
    if ((!compact_trunks && !repair) || !use_peer_stage || !parent.move || (!repair && parent.parent != ancestor)) {
      return false;
    }
    const auto master = std::ranges::find_if(_environment->masters, [&](const auto& item) { return &item.liberty == parent.driverData().cell; });
    const auto placed = master == _environment->masters.end() ? std::nullopt : pose(*master, *anchor, std::nullopt, std::span(&to, 1U));
    if (!placed) {
      return false;
    }
    relocate(parent, *placed);
  }
  parent.editDriver().children.push_back(child);
  branch.parent = to;
  const auto focus
      = use_peer_stage || objective == Objective::kCriticalMargin || objective == Objective::kTrunkHeadroom || objective == Objective::kMaterializedMargin
            ? from
            : ancestor;
  if (!edit({{from, std::move(old_parent)}, {to, std::move(parent)}, {child, std::move(branch)}}, focus, objective)) {
    return false;
  }
  if (_capture_edits) {
    _captured_edits.push_back({.kind = EditKind::kReparent,
                               .objective = objective,
                               .target = child,
                               .keeper = to,
                               .desired_output = {},
                               .chain_outputs = {},
                               .direct_nodes = {child, from, to},
                               .upstream_parent = from});
    if (anchor) {
      _captured_edits.back().chain_outputs.push_back(*anchor);
    }
  }
  return true;
}

auto ClockTreeModel::exchangeReceiversForElectricalClosure(NodeId first, NodeId second) -> bool
{
  auto a = _nodes[first];
  auto b = _nodes[second];
  const auto parent_a = a.parent;
  const auto parent_b = b.parent;
  if (!a.active || !b.active || parent_a == kNoNode || parent_b == kNoNode || parent_a == parent_b || depth(parent_a) != depth(parent_b)
      || !canReconnect(first, parent_b) || !canReconnect(second, parent_a) || balancingAncestors(parent_a) != balancingAncestors(parent_b)) {
    return false;
  }
  auto left = _nodes[parent_a];
  auto right = _nodes[parent_b];
  std::ranges::replace(left.editDriver().children, first, second);
  std::ranges::replace(right.editDriver().children, second, first);
  std::swap(a.parent, b.parent);
  return edit({{parent_a, std::move(left)}, {parent_b, std::move(right)}, {first, std::move(a)}, {second, std::move(b)}}, parent_a,
              Objective::kMaterializedMargin);
}

auto ClockTreeModel::insertStage(std::vector<std::pair<NodeId, Branch>>& changes, NodeId focus, const Point<int>& anchor, Objective objective,
                                 double area_ceiling, std::span<const NodeId> padded, std::span<const TimingWindow> padding_limits,
                                 std::vector<NodeId>* late_overflow, const InsertionObserver* observe) -> bool
{
  auto& inserted = changes.back().second;
  const bool inverting = inserted.driverData().cell != nullptr && inserted.driverData().cell->timing_arc.negative_unate;
  const bool padding = objective == Objective::kPadding;
  const bool prefer_robust = objective == Objective::kMargin || objective == Objective::kMaterializedMargin || objective == Objective::kSlewMargin
                             || objective == Objective::kCriticalMargin || padding;
  std::optional<Branch> fallback;
  std::optional<double> minimum_pad_area;
  std::shared_ptr<const CoupledSnapshot> retained_limits;
  // On a directed early frontier, the placement may be feasible with a
  // faster pad whose delay fits between the early target and the late edge.
  const bool independent_time_limited_padding = _environment->independent_routes && _environment->padding_depth_limit.has_value();
  const bool time_limited_padding = padding && _environment->checkpoint == Checkpoint::kSkewBalance
                                    && (independent_time_limited_padding || _environment->routing->hasPinAccessObstructions()) && hasConnectedClockPaths();
  // Masters are ordered by area. Two independent pads need at least two
  // copies of the cheapest master with the required unateness.
  double split_area = 0.0;
  if (padded.size() > 1U) {
    const auto smallest = std::ranges::find_if(_environment->masters,
                                               [inverting](const auto& master) -> bool { return master.liberty.timing_arc.negative_unate == inverting; });
    if (smallest != _environment->masters.end()) {
      split_area = 2.0 * smallest->liberty.area_um2;
    }
  }
  for (const auto& master : _environment->masters) {
    const double area = master.liberty.area_um2;
    if (_area + area > area_ceiling + 1e-9
        || (!time_limited_padding && minimum_pad_area
            && (padded.size() == 1U ? area > *minimum_pad_area : area > *minimum_pad_area + 1e-9 && area >= split_area - 1e-9))) {
      break;
    }
    if (master.liberty.timing_arc.negative_unate != inverting) {
      continue;
    }
    if (const auto placed = pose(master, anchor, std::nullopt)) {
      relocate(inserted, *placed);
      setMaster(inserted, master, *_environment);
      // The coupled windows depend only on the retained tree. Compute
      // them once, after a legal master fits both the area and the site.
      if (!padded.empty() && padding_limits.empty() && _environment->routing->hasSpatialCoupling()) {
        padding_limits = coupledTimingWindows().padding_limits;
        // Keep the span alive if an insertion observer prices a trial.
        retained_limits = _coupled_snapshot;
      }
      InsertionTrial trial{.padded = padded, .padding_limits = padding_limits, .late_overflow = {}, .observe = observe};
      if (edit(changes, focus, objective, prefer_robust || observe != nullptr ? &trial : nullptr)) {
        if (late_overflow != nullptr) {
          late_overflow->clear();
        }
        return true;
      }
      // Preserve the minimum electrically legal area when checking timing.
      if (padding && trial.electrically_legal) {
        if (!minimum_pad_area) {
          minimum_pad_area = area;
        }
        if (late_overflow != nullptr && !trial.late_overflow.empty() && (padded.size() == 1U || trial.late_overflow.size() < padded.size())
            && (late_overflow->empty() || trial.late_overflow.size() < late_overflow->size())) {
          *late_overflow = std::move(trial.late_overflow);
        }
      }
      if (trial.above_robust_slew && !fallback) {
        fallback = inserted;
      }
    }
  }
  if (padding || !fallback) {
    return false;
  }
  inserted = std::move(*fallback);
  InsertionTrial trial{.padded = {}, .padding_limits = {}, .late_overflow = {}, .observe = observe};
  return edit(changes, focus, objective, observe == nullptr ? nullptr : &trial);
}

auto ClockTreeModel::trySplitBranchWithSmaller(std::vector<std::pair<NodeId, Branch>>& changes, NodeId donor, const Point<int>& anchor, Objective objective)
    -> bool
{
  const auto& stage = changes[changes.size() - 2U].second.driverData();
  std::vector<const DriverMaster*> smaller;
  for (const auto& master : _environment->masters) {
    if (canResize(donor, master) && master.liberty.input_cap_pf < stage.cell->input_cap_pf && master.liberty.area_um2 < stage.cell->area_um2) {
      smaller.push_back(&master);
    }
  }
  std::ranges::stable_sort(smaller, {}, [](const auto* master) { return master->liberty.input_cap_pf; });
  for (const auto* master : smaller) {
    const auto placed = placeEdit({.environment = {},
                                   .cells = {{.name = "retained", .desired_output = stage.output, .geometry = master->geometry},
                                             {.name = "inserted", .desired_output = anchor, .geometry = master->geometry}},
                                   .prepared_environment = _environment->placement,
                                   .additional_reserved_rects = {}},
                                  std::span(&donor, 1U));
    if (!placed.success || placed.placements.size() != 2U) {
      continue;
    }
    auto pair = changes;
    auto& keep = pair[pair.size() - 2U].second;
    auto& sibling = pair.back().second;
    relocate(keep, placed.placements.front());
    relocate(sibling, placed.placements.back());
    setMaster(keep, *master, *_environment);
    setMaster(sibling, *master, *_environment);
    if (edit(pair, donor, objective)) {
      return true;
    }
  }
  return false;
}

auto ClockTreeModel::insert(NodeId parent_id, std::span<const NodeId> children, const Point<int>& anchor, Objective objective, double area_ceiling,
                            std::span<const TimingWindow> padding_limits, std::vector<NodeId>* late_overflow, const InsertionObserver* observe) -> bool
{
  if (late_overflow != nullptr) {
    late_overflow->clear();
  }
  auto parent = _nodes[parent_id];
  if (!parent.active || !parent.edit_net || children.empty() || children.size() > _environment->fanout_limit) {
    return false;
  }
  const auto next = _nodes.size();
  Branch inserted;
  inserted.generated = true;
  inserted.new_buffer = true;
  inserted.balancing = objective == Objective::kPadding;
  inserted.parent = parent_id;
  inserted.signal = parent.signal;
  inserted.signal.falling = newInputPhase(parent_id);
  inserted.editDriver().fanout_limit = _environment->fanout_limit;
  inserted.move = inserted.resize = inserted.remove = inserted.reconnect = inserted.edit_net = true;
  std::vector<std::pair<NodeId, Branch>> changes;
  const bool require_raw_stage_headroom = inserted.balancing && !hasConnectedClockPaths();
  for (const auto child : children) {
    const auto& branch = _nodes[child];
    // Splitting the RC load can add less delay than a standalone stage.
    // Directed timing certifies that difference on the routed trial.
    if (branch.parent != parent_id || !canReconnect(child, parent_id, inserted.balancing)
        || (require_raw_stage_headroom && !hasBalancingHeadroom(child, 0U, 1U))) {
      return false;
    }
    auto load = _nodes[child];
    load.parent = next;
    changes.emplace_back(child, std::move(load));
    inserted.editDriver().children.push_back(child);
    std::erase(parent.editDriver().children, child);
  }
  // Prefer sibling leaf stages. A hard violation can also need an in-series
  // split when the upstream driver has no headroom for another sibling.
  const bool repair = objective == Objective::kMaterializedMargin || (objective == Objective::kMargin && utilization(parent_id, false) > 1.0);
  if (leaf(parent_id) && !parent.driverData().children.empty() && !repair
      && !(inserted.balancing && !_environment->independent_routes && _environment->has_fixed_subtree_boundary)) {
    return false;
  }
  parent.editDriver().children.push_back(next);
  changes.emplace_back(parent_id, std::move(parent));
  const auto padded = inserted.balancing ? children : std::span<const NodeId>{};
  changes.emplace_back(next, std::move(inserted));
  const bool applied = insertStage(changes, parent_id, anchor, objective, area_ceiling, padded, padding_limits, late_overflow, observe);
  if (applied && !observe && _capture_edits && !padded.empty()) {
    _captured_edits.push_back({.kind = EditKind::kPadding,
                               .objective = objective,
                               .target = parent_id,
                               .desired_output = anchor,
                               .chain_outputs = {},
                               .direct_nodes = {padded.begin(), padded.end()},
                               .upstream_parent = parent_id});
  }
  return applied;
}

auto ClockTreeModel::splitBranch(NodeId donor, std::span<const NodeId> children, const Point<int>& anchor, Objective objective) -> bool
{
  auto retained = _nodes[donor];
  if (!retained.generated || !retained.edit_net || retained.parent == kNoNode || children.empty() || children.size() >= retained.driverData().children.size()) {
    return false;
  }
  const auto parent_id = retained.parent;
  auto parent = _nodes[parent_id];
  if (!parent.edit_net || parent.driverData().children.size() >= parent.driverData().fanout_limit) {
    return false;
  }
  const auto next = _nodes.size();
  auto inserted = retained;
  inserted.editDriver().net.clear();
  inserted.input_pin.clear();
  inserted.editDriver().instance.clear();
  inserted.new_buffer = true;
  inserted.editDriver().children.assign(children.begin(), children.end());
  inserted.editDriver().cap_pf = 0.0;
  parent.editDriver().children.push_back(next);
  std::vector<std::pair<NodeId, Branch>> changes{{parent_id, std::move(parent)}};
  if (!collectSplitChildren(_nodes, donor, children, objective, retained, next, changes)) {
    return false;
  }
  changes.emplace_back(donor, std::move(retained));
  changes.emplace_back(next, std::move(inserted));
  // insertStage already searches the new arm, but leaves the old
  // driver's input capacitance on the supply. Reprice both halves
  // together when the extra input cannot fit alongside the old cell.
  const auto insert_only = [&] { return insertStage(changes, donor, anchor, objective, std::numeric_limits<double>::infinity()); };
  const bool materialized = objective == Objective::kMaterializedMargin;
  if (!materialized && insert_only()) {
    return true;
  }
  if ((materialized || (objective == Objective::kMargin && leaf(donor))) && _nodes[donor].move
      && trySplitBranchWithSmaller(changes, donor, anchor, objective)) {
    return true;
  }
  return materialized && insert_only();
}

}  // namespace icts::optimization

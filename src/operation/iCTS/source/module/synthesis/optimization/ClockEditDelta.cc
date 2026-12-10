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
#include <iomanip>
#include <limits>
#include <map>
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
  branch.placement = pose;
  branch.input = pose.origin + pose.geometry.input_offset_dbu;
  branch.output = pose.origin + pose.geometry.output_offset_dbu;
}

auto setMaster(Branch& branch, const icts::DriverMaster& master, const ClockOptEnv& environment) -> void
{
  branch.cell = &master.liberty;
  branch.receiver_cell = &master.liberty;
  branch.input_layers = master.input_layers;
  branch.output_layers = master.output_layers;
  branch.pin_cap_pf = master.liberty.input_cap_pf;
  for (std::size_t edge = 0U; edge < 2U; ++edge) {
    branch.input_limit_by_edge_ns[edge] = limit(environment.slewLimitNs(edge), master.liberty.input_slew_limit_ns);
    branch.output_limit_by_edge_ns[edge] = limit(environment.slewLimitNs(edge), master.liberty.output_slew_limit_ns);
  }
  branch.input_limit_ns = std::min(branch.input_limit_by_edge_ns[0], branch.input_limit_by_edge_ns[1]);
  branch.output_limit_ns = std::min(branch.output_limit_by_edge_ns[0], branch.output_limit_by_edge_ns[1]);
  branch.cap_limit_pf = limit(environment.cap_limit_pf, master.liberty.output_cap_limit_pf);
  branch.driver_cap_limit_pf = branch.cap_limit_pf;
  if (environment.electrical_limits == nullptr || environment.wrapper == nullptr) {
    return;
  }
  const auto resolve = [&](const std::string& port, std::optional<double> cap_fallback) -> ClockPinElectricalLimits {
    const auto name = branch.instance.empty() ? std::string{} : branch.instance + "/" + port;
    const auto& cell_master = master.liberty.cell_master;
    return environment.electrical_limits->clockPin({name, cell_master, port}, environment.wrapper->queryLibertyElectricalPin(cell_master, port),
                                                   environment.clock_name, UsableElectricalLimit(environment.slew_limit_ns), cap_fallback,
                                                   environment.design_slew_limit_ns, environment.design_cap_limit_pf);
  };
  const auto input = resolve(master.liberty.input_port, std::nullopt);
  const auto output = resolve(master.liberty.output_port, UsableElectricalLimit(environment.cap_limit_pf));
  for (std::size_t edge = 0U; edge < 2U; ++edge) {
    branch.input_limit_by_edge_ns[edge] = input.slew_ns[edge].value_or(std::numeric_limits<double>::infinity());
    branch.output_limit_by_edge_ns[edge] = output.slew_ns[edge].value_or(std::numeric_limits<double>::infinity());
  }
  branch.input_edge_limits_resolved = true;
  branch.output_edge_limits_resolved = true;
  branch.input_limit_ns = std::ranges::min(branch.input_limit_by_edge_ns);
  branch.output_limit_ns = std::ranges::min(branch.output_limit_by_edge_ns);
  branch.cap_limit_pf = output.cap_pf.value_or(std::numeric_limits<double>::infinity());
  branch.driver_cap_limit_pf = branch.cap_limit_pf;
  branch.driver_cap_forced = output.cap_forced;
  branch.receiver_cap_limit_pf = input.cap_pf;
}

}  // namespace

auto ClockTreeModel::canResize(NodeId id, const icts::DriverMaster& master) const -> bool
{
  const auto& stage = _nodes[id];
  return stage.resize && stage.active && stage.parent != kNoNode && stage.edit_net && _nodes[stage.parent].edit_net && stage.cell != nullptr
         && stage.cell != &master.liberty && stage.cell->input_port == master.liberty.input_port && stage.cell->output_port == master.liberty.output_port
         && stage.cell->timing_arc.negative_unate == master.liberty.timing_arc.negative_unate;
}

auto ClockTreeModel::resizeReplacement(NodeId id, const icts::DriverMaster& master, Objective objective) const -> std::optional<Branch>
{
  if (!canResize(id, master)) {
    return std::nullopt;
  }
  auto next = _nodes[id];
  if (objective == Objective::kEarlyDownsize && (!next.generated || master.liberty.area_um2 >= next.cell->area_um2)) {
    return std::nullopt;
  }
  const auto orientation = next.placement ? std::optional{next.placement->orientation} : std::nullopt;
  std::optional<LocalLegalization::CellPlacement> placed;
  if (objective == Objective::kLoadedSlewMargin) {
    if (!next.placement) {
      return std::nullopt;
    }
    const auto fixed = LocalLegalization::checkCellAnchors({
        .environment = {},
        .cells = {{.name = master.liberty.cell_master,
                   .desired_output = next.output,
                   .geometry = master.geometry,
                   .required_pose = LocalLegalization::CellPose{next.placement->origin, orientation}}},
        .prepared_environment = _environment->placement,
        .additional_reserved_rects = {},
    });
    if (fixed.success && !fixed.placements.empty()) {
      placed = fixed.placements.front();
    }
  } else {
    placed = pose(master, next.output, orientation);
  }
  if (!placed) {
    return std::nullopt;
  }
  relocate(next, *placed);
  setMaster(next, master, *_environment);
  return next;
}

auto ClockTreeModel::resize(NodeId id, const icts::DriverMaster& master, Objective objective, const TimingWindow* recovery_baseline) -> bool
{
  return applyResize(id, master, objective, recovery_baseline, nullptr);
}

auto ClockTreeModel::applyResize(NodeId id, const icts::DriverMaster& master, Objective objective, const TimingWindow* recovery_baseline, SizingCache* cache)
    -> bool
{
  auto next = resizeReplacement(id, master, objective);
  if (!next || !edit({{id, std::move(*next)}}, id, objective, nullptr, recovery_baseline, nullptr, nullptr, cache)) {
    return false;
  }
  if (_capture_edits) {
    const auto masters = _environment->masters;
    const auto selected = std::ranges::find_if(masters, [&](const auto& candidate) -> bool { return &candidate == &master; });
    _captured_edits.push_back({.kind = EditKind::kResize,
                               .objective = objective,
                               .target = id,
                               .master_index = static_cast<std::size_t>(selected - masters.begin()),
                               .desired_output = {},
                               .chain_outputs = {},
                               .use_baseline = recovery_baseline != nullptr,
                               .direct_nodes = {id},
                               .upstream_parent = _nodes[id].parent});
  }
  return true;
}

auto ClockTreeModel::strengthenDelayCuts(std::string_view clock, unsigned checkpoint) -> void
{
  constexpr auto objective = Objective::kCriticalDelay;
  std::set<NodeId> excluded;
  for (;;) {
    std::vector<NodeId> frontier;
    for (NodeId id = 0; id < _nodes.size(); ++id) {
      if (_nodes[id].parent == kNoNode && _nodes[id].active && _nodes[id].window.endpoints != 0U) {
        frontier.push_back(id);
      }
    }
    std::vector<std::pair<NodeId, Branch>> replacements;
    for (std::size_t i = 0U; i < frontier.size(); ++i) {
      const auto id = frontier[i];
      const auto& stage = _nodes[id];
      if (!stage.active || stage.window.endpoints == 0U) {
        continue;
      }
      if (stage.generated && !stage.balancing && stage.cell != nullptr && !excluded.contains(id)) {
        // The environment's master list is ordered by area.
        for (const auto& master : _environment->masters) {
          if (master.liberty.area_um2 > stage.cell->area_um2) {
            if (auto next = resizeReplacement(id, master, objective)) {
              replacements.emplace_back(id, std::move(*next));
              break;
            }
          }
        }
        if (!replacements.empty() && replacements.back().first == id) {
          continue;
        }
      }
      frontier.insert(frontier.end(), stage.children.begin(), stage.children.end());
    }
    if (replacements.empty()) {
      return;
    }

    const auto before = window();
    const auto before_area = area();
    std::map<std::string_view, std::size_t> masters;
    std::string stages;
    if (!clock.empty()) {
      for (const auto& [id, next] : replacements) {
        ++masters[_nodes[id].cell->cell_master];
        if (!stages.empty()) {
          stages += '|';
        }
        stages += std::to_string(id) + '@' + std::to_string(depth(id));
      }
    }
    CutTrial cut;
    const bool accepted = edit(replacements, replacements.front().first, objective, nullptr, nullptr, &cut);
    if (!clock.empty()) {
      std::string counts;
      for (const auto& [master, count] : masters) {
        if (!counts.empty()) {
          counts += '|';
        }
        counts.append(master).append(":").append(std::to_string(count));
      }
      const auto after_latest = cut.after ? cut.after->latest() * 1000.0 : std::numeric_limits<double>::quiet_NaN();
      const auto after_skew = cut.after ? cut.after->skew() * 1000.0 : std::numeric_limits<double>::quiet_NaN();
      CTSLOG.info(Loc::current(), std::setprecision(std::numeric_limits<double>::max_digits10), "Unified delay cut: checkpoint=", checkpoint, ", clock=", clock,
                  ", members=", replacements.size(), ", masters_before=", counts, ", node_ids_and_depths=", stages, ", area_before_um2=", before_area,
                  ", area_after_um2=", cut.area_um2, ", latest_before_ps=", before.latest() * 1000.0, ", latest_after_ps=", after_latest,
                  ", skew_before_ps=", before.skew() * 1000.0, ", skew_after_ps=", after_skew, ", result=", accepted ? "accepted" : cut.rejection);
    }
    if (accepted) {
      excluded.clear();
      continue;
    }
    if (cut.rejection != "electrical_or_length") {
      return;
    }
    if (replacements.size() == 1U) {
      excluded.insert(replacements.front().first);
      continue;
    }

    // A whole-cut failure can come from the combined load on a parent.
    // Descend only past stages that fail the same legality checks on their own.
    const auto excluded_count = excluded.size();
    for (const auto& replacement : replacements) {
      CutTrial single{.after = std::nullopt, .observe_only = true};
      edit({replacement}, replacement.first, objective, nullptr, nullptr, &single);
      if (single.rejection == "electrical_or_length") {
        excluded.insert(replacement.first);
      }
    }
    if (excluded.size() == excluded_count) {
      return;
    }
  }
}

auto ClockTreeModel::move(NodeId id, const Point<int>& desired_output, std::optional<CellOrientation> orientation, Objective objective) -> bool
{
  return moveImpl(id, desired_output, orientation, objective, nullptr);
}

auto ClockTreeModel::scoreSourceLoadMove(NodeId id, const Point<int>& desired_output) -> std::optional<SourceLoadMoveScore>
{
  SourceLoadMoveScore score;
  if (!moveImpl(id, desired_output, std::nullopt, Objective::kSourceLoad, &score)) {
    return std::nullopt;
  }
  return score;
}

auto ClockTreeModel::moveImpl(NodeId id, const Point<int>& desired_output, std::optional<CellOrientation> orientation, Objective objective,
                              SourceLoadMoveScore* source_load_trial) -> bool
{
  auto next = _nodes[id];
  if (!next.move || !next.active || next.parent == kNoNode || !next.edit_net || !_nodes[next.parent].edit_net) {
    return false;
  }
  const auto master = std::ranges::find_if(_environment->masters, [&](const auto& item) -> bool { return &item.liberty == next.cell; });
  if (master == _environment->masters.end()) {
    return false;
  }
  const auto placed = pose(*master, desired_output, orientation);
  if (!placed) {
    return false;
  }
  relocate(next, *placed);
  if (next.input == _nodes[id].input && next.output == _nodes[id].output) {
    return false;
  }
  if (!edit({{id, std::move(next)}}, id, objective, nullptr, nullptr, nullptr, source_load_trial)) {
    return false;
  }
  if (_capture_edits && source_load_trial == nullptr) {
    _captured_edits.push_back({.kind = EditKind::kMove,
                               .objective = objective,
                               .target = id,
                               .desired_output = desired_output,
                               .chain_outputs = {},
                               .orientation = orientation,
                               .direct_nodes = {id},
                               .upstream_parent = _nodes[id].parent});
  }
  return true;
}

auto ClockTreeModel::moveChain(std::span<const NodeId> chain, std::span<const Point<int>> desired_outputs, Objective objective) -> bool
{
  if (chain.empty() || chain.size() != desired_outputs.size()) {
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
    const auto master = std::ranges::find_if(_environment->masters, [&](const auto& item) -> bool { return &item.liberty == next.cell; });
    if (master == _environment->masters.end()) {
      return false;
    }
    requests.push_back({.name = "chain_" + std::to_string(id), .desired_output = desired_outputs[i], .geometry = master->geometry});
    replacements.emplace_back(id, std::move(next));
  }
  const auto placed = LocalLegalization::planCellAnchors({
      .environment = {},
      .cells = std::move(requests),
      .prepared_environment = _environment->placement,
      .additional_reserved_rects = {},
  });
  if (!placed.success || placed.placements.size() != chain.size()) {
    return false;
  }
  bool moved_any = false;
  for (std::size_t i = 0U; i < chain.size(); ++i) {
    const auto id = chain[i];
    auto& next = replacements[i].second;
    relocate(next, placed.placements[i]);
    moved_any = moved_any || next.input != _nodes[id].input || next.output != _nodes[id].output;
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
  std::vector<int> xs{_nodes[parent].output.get_x()};
  std::vector<int> ys{_nodes[parent].output.get_y()};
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
  const auto anchor = medianAnchor(current.parent, next.children);
  const auto orientation = current.placement ? std::optional{current.placement->orientation} : std::nullopt;
  const auto try_master = [&](const icts::DriverMaster& master) -> bool {
    const auto placement = pose(master, anchor, orientation);
    if (!placement) {
      return false;
    }
    relocate(next, *placement);
    setMaster(next, master, *_environment);
    return (next.input != current.input || next.output != current.output || next.cell != current.cell) && edit(changes, parent, objective);
  };
  const auto current_master = std::ranges::find_if(_environment->masters, [&](const auto& master) -> bool { return &master.liberty == current.cell; });
  if (current_master != _environment->masters.end() && try_master(*current_master)) {
    return true;
  }
  for (const auto& master : _environment->masters) {
    if (master.liberty.area_um2 > current.cell->area_um2 && canResize(parent, master) && try_master(master)) {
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
  if (!removed.active || !removed.remove || removed.parent == kNoNode || removed.children.empty() || removed.children.size() > 2U || leaf(id)) {
    return false;
  }
  if (objective == Objective::kRepeaterCollapse && (!removed.generated || removed.balancing || removed.children.size() != 1U)) {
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
      && (!removed.generated || removed.children.size() != 1U || !parent.move || parent.cell == nullptr || parent.parent == kNoNode
          || !_nodes[parent.parent].edit_net)) {
    return false;
  }
  std::erase(parent.children, id);
  if (parent.children.size() + removed.children.size() > parent.fanout_limit) {
    return false;
  }
  removed.active = false;
  std::vector<std::pair<NodeId, Branch>> changes{{id, std::move(removed)}};
  for (const auto child : _nodes[id].children) {
    if (!canReconnect(child, parent_id)) {
      return false;
    }
    auto next = _nodes[child];
    next.parent = parent_id;
    parent.children.push_back(child);
    changes.emplace_back(child, std::move(next));
  }
  changes.emplace_back(parent_id, std::move(parent));
  const bool accepted = recenter_parent ? recenterBypassParent(changes, parent_id, objective) : edit(changes, parent_id, objective);
  if (!accepted) {
    return false;
  }
  if (_capture_edits) {
    _captured_edits.push_back({.kind = recenter_parent ? EditKind::kBypassWithParentRecenter : EditKind::kBypass,
                               .objective = objective,
                               .target = id,
                               .desired_output = {},
                               .chain_outputs = {},
                               .direct_nodes = _nodes[id].children,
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

auto ClockTreeModel::merge(NodeId donor, NodeId keeper, Objective objective, const TimingWindow* recovery_baseline) -> bool
{
  return mergeImpl(donor, keeper, objective, recovery_baseline, std::nullopt);
}

auto ClockTreeModel::mergeImpl(NodeId donor, NodeId keeper, Objective objective, const TimingWindow* recovery_baseline,
                               std::optional<std::size_t> forced_master) -> bool
{
  auto removed = _nodes[donor];
  auto retained = _nodes[keeper];
  if (donor == keeper || !removed.active || !retained.active || !removed.remove || !retained.generated || !retained.edit_net || removed.parent == kNoNode
      || retained.parent == kNoNode || leaf(donor) || leaf(keeper) || removed.children.empty()
      || retained.children.size() + removed.children.size() > retained.fanout_limit) {
    return false;
  }
  const auto old_parent = removed.parent;
  const auto other_parent = retained.parent;
  if (old_parent != other_parent
      && (_nodes[old_parent].parent == kNoNode || _nodes[old_parent].parent != _nodes[other_parent].parent || _nodes[old_parent].children.size() <= 1U)) {
    return false;
  }
  if (!_nodes[old_parent].edit_net) {
    return false;
  }
  auto parent = _nodes[old_parent];
  std::erase(parent.children, donor);
  removed.active = false;
  std::vector<std::pair<NodeId, Branch>> changes{{donor, std::move(removed)}, {old_parent, std::move(parent)}};
  const auto old_stages = balancingAncestors(donor);
  const auto new_stages = balancingAncestors(keeper);
  for (const auto child : _nodes[donor].children) {
    if (!canReconnect(child, keeper) || !hasBalancingHeadroom(child, old_stages, new_stages)) {
      return false;
    }
    auto next = _nodes[child];
    next.parent = keeper;
    retained.children.push_back(child);
    changes.emplace_back(child, std::move(next));
  }
  changes.emplace_back(keeper, std::move(retained));
  const auto focus = old_parent == other_parent ? old_parent : _nodes[old_parent].parent;
  const auto keeper_area = _nodes[keeper].cell->area_um2;
  const auto combined_area = keeper_area + _nodes[donor].cell->area_um2;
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
      resized->children = std::move(next_keeper.children);
      next_keeper = std::move(*resized);
    }
    if (!edit(changes, focus, objective, nullptr, recovery_baseline)) {
      return false;
    }
    if (_capture_edits) {
      auto direct_nodes = _nodes[donor].children;
      direct_nodes.push_back(keeper);
      _captured_edits.push_back({.kind = EditKind::kMerge,
                                 .objective = objective,
                                 .target = donor,
                                 .keeper = keeper,
                                 .master_index = master_index,
                                 .desired_output = {},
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
    case EditKind::kResize:
      return resize(saved_edit.target, _environment->masters[saved_edit.master_index], saved_edit.objective, recovery_baseline);
    case EditKind::kMove:
      return move(saved_edit.target, saved_edit.desired_output, saved_edit.orientation, saved_edit.objective);
    case EditKind::kMoveChain:
      return moveChain(saved_edit.direct_nodes, saved_edit.chain_outputs, saved_edit.objective);
    case EditKind::kBypass:
      return bypass(saved_edit.target, saved_edit.objective);
    case EditKind::kBypassWithParentRecenter:
      return bypassWithParentRecenter(saved_edit.target, saved_edit.objective);
    case EditKind::kMerge:
      return mergeImpl(saved_edit.target, saved_edit.keeper, saved_edit.objective, recovery_baseline, saved_edit.master_index);
  }
  return false;
}

auto ClockTreeModel::reparent(NodeId child, NodeId to, Objective objective) -> bool
{
  auto branch = _nodes[child];
  const auto from = branch.parent;
  if (!branch.active || !branch.generated || from == kNoNode || from == to || !_nodes[to].active || !_nodes[from].edit_net || leaf(to)
      || _nodes[from].children.size() < 2U || _nodes[to].children.size() >= _nodes[to].fanout_limit || !canReconnect(child, to)) {
    return false;
  }
  const auto ancestor = _nodes[from].parent;
  // Only the grandparent or a sibling driver of the old parent can receive
  // the branch. This keeps the search bounded and cannot form a cycle.
  if (ancestor == kNoNode || (to != ancestor && _nodes[to].parent != ancestor)
      || !hasBalancingHeadroom(child, balancingAncestors(from), balancingAncestors(to))) {
    return false;
  }
  auto old_parent = _nodes[from];
  std::erase(old_parent.children, child);
  auto parent = _nodes[to];
  parent.children.push_back(child);
  branch.parent = to;
  const auto focus = objective == Objective::kCriticalMargin ? from : ancestor;
  return edit({{from, std::move(old_parent)}, {to, std::move(parent)}, {child, std::move(branch)}}, focus, objective);
}

auto ClockTreeModel::insertStage(std::vector<std::pair<NodeId, Branch>>& changes, NodeId focus, const Point<int>& anchor, Objective objective,
                                 double area_ceiling, std::span<const NodeId> padded, std::span<const TimingWindow> padding_limits,
                                 std::vector<NodeId>* late_overflow) -> bool
{
  auto& inserted = changes.back().second;
  const bool inverting = inserted.cell != nullptr && inserted.cell->timing_arc.negative_unate;
  const bool padding = objective == Objective::kPadding;
  const bool prefer_robust = objective == Objective::kMargin || objective == Objective::kSlewMargin || objective == Objective::kCriticalMargin || padding;
  std::optional<Branch> fallback;
  std::optional<double> minimum_pad_area;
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
        || (minimum_pad_area && (padded.size() == 1U ? area > *minimum_pad_area : area > *minimum_pad_area + 1e-9 && area >= split_area - 1e-9))) {
      break;
    }
    if (master.liberty.timing_arc.negative_unate != inverting) {
      continue;
    }
    if (const auto placed = pose(master, anchor, std::nullopt)) {
      relocate(inserted, *placed);
      setMaster(inserted, master, *_environment);
      InsertionTrial trial{.padded = padded, .padding_limits = padding_limits, .late_overflow = {}};
      if (edit(changes, focus, objective, prefer_robust ? &trial : nullptr)) {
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
        if (late_overflow != nullptr && !trial.late_overflow.empty() && trial.late_overflow.size() < padded.size()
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
  return edit(changes, focus, objective);
}

auto ClockTreeModel::insert(NodeId parent_id, std::span<const NodeId> children, const Point<int>& anchor, Objective objective, double area_ceiling,
                            std::span<const TimingWindow> padding_limits, std::vector<NodeId>* late_overflow) -> bool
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
  inserted.fanout_limit = _environment->fanout_limit;
  inserted.move = inserted.resize = inserted.remove = inserted.reconnect = inserted.edit_net = true;
  std::vector<std::pair<NodeId, Branch>> changes;
  for (const auto child : children) {
    const auto& branch = _nodes[child];
    if (branch.parent != parent_id || !canReconnect(child, parent_id) || (inserted.balancing && (!branch.generated || !hasBalancingHeadroom(child, 0U, 1U)))) {
      return false;
    }
    auto load = _nodes[child];
    load.parent = next;
    changes.emplace_back(child, std::move(load));
    inserted.children.push_back(child);
    std::erase(parent.children, child);
  }
  // Prefer sibling leaf stages. A hard violation can also need an in-series
  // split when the upstream driver has no headroom for another sibling.
  const bool repair = objective == Objective::kMargin && utilization(parent_id, false) > 1.0;
  if (leaf(parent_id) && !parent.children.empty() && !repair) {
    return false;
  }
  parent.children.push_back(next);
  changes.emplace_back(parent_id, std::move(parent));
  const auto padded = inserted.balancing ? children : std::span<const NodeId>{};
  changes.emplace_back(next, std::move(inserted));
  return insertStage(changes, parent_id, anchor, objective, area_ceiling, padded, padding_limits, late_overflow);
}

auto ClockTreeModel::splitLeaf(NodeId donor, std::span<const NodeId> children, const Point<int>& anchor, Objective objective) -> bool
{
  auto retained = _nodes[donor];
  if (!retained.generated || !retained.edit_net || retained.parent == kNoNode || children.empty() || children.size() >= retained.children.size()) {
    return false;
  }
  const auto parent_id = retained.parent;
  auto parent = _nodes[parent_id];
  if (!parent.edit_net || parent.children.size() >= parent.fanout_limit) {
    return false;
  }
  const auto next = _nodes.size();
  auto inserted = retained;
  inserted.net.clear();
  inserted.input_pin.clear();
  inserted.instance.clear();
  inserted.new_buffer = true;
  inserted.children.assign(children.begin(), children.end());
  inserted.cap_pf = 0.0;
  parent.children.push_back(next);
  std::vector<std::pair<NodeId, Branch>> changes{{parent_id, std::move(parent)}};
  for (const auto child : children) {
    if (_nodes[child].parent != donor || !_nodes[child].endpoint || !_nodes[child].reconnect) {
      return false;
    }
    auto moved = _nodes[child];
    moved.parent = next;
    changes.emplace_back(child, std::move(moved));
    std::erase(retained.children, child);
  }
  changes.emplace_back(donor, std::move(retained));
  changes.emplace_back(next, std::move(inserted));
  return insertStage(changes, donor, anchor, objective, std::numeric_limits<double>::infinity());
}

}  // namespace icts::optimization

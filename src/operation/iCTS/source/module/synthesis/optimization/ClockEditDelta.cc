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

auto ClockTreeModel::canResize(NodeId id, const icts::DriverMaster& master) const -> bool
{
  const auto& stage = _nodes[id];
  return stage.resize && stage.active && stage.parent != kNoNode && stage.edit_net && _nodes[stage.parent].edit_net && stage.driverData().cell != nullptr
         && stage.driverData().cell != &master.liberty && stage.driverData().cell->input_port == master.liberty.input_port
         && stage.driverData().cell->output_port == master.liberty.output_port
         && stage.driverData().cell->timing_arc.negative_unate == master.liberty.timing_arc.negative_unate;
}

auto ClockTreeModel::resizeReplacement(NodeId id, const icts::DriverMaster& master, Objective objective) const -> std::optional<Branch>
{
  if (!canResize(id, master)) {
    return std::nullopt;
  }
  auto next = _nodes[id];
  if (objective == Objective::kEarlyDownsize && (!next.generated || master.liberty.area_um2 >= next.driverData().cell->area_um2)) {
    return std::nullopt;
  }
  const auto orientation = next.driverData().placement ? std::optional{next.driverData().placement->orientation} : std::nullopt;
  std::optional<LocalLegalization::CellPlacement> placed;
  if (objective == Objective::kLoadedSlewMargin) {
    if (!next.driverData().placement) {
      return std::nullopt;
    }
    const auto fixed = placeEdit(
        {
            .environment = {},
            .cells = {{.name = master.liberty.cell_master,
                       .desired_output = next.driverData().output,
                       .geometry = master.geometry,
                       .required_pose = LocalLegalization::CellPose{next.driverData().placement->origin, orientation}}},
            .prepared_environment = _environment->placement,
            .additional_reserved_rects = {},
        },
        std::span(&id, 1U));
    if (fixed.success && !fixed.placements.empty()) {
      placed = fixed.placements.front();
    }
  }
  if (!placed && (objective != Objective::kLoadedSlewMargin || _environment->checkpoint == Checkpoint::kDelayReduction)) {
    placed = pose(master, next.driverData().output, orientation, std::span(&id, 1U));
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
  _downsize_reason = {};
  return applyResize(id, master, objective, recovery_baseline, nullptr);
}

auto ClockTreeModel::resizeEarlyTrunk(NodeId id, const icts::DriverMaster& master, const Point<int>& anchor) -> bool
{
  constexpr auto objective = Objective::kEarlyDownsize;
  auto next = resizeReplacement(id, master, objective);
  if (!next) {
    return false;
  }
  const auto& before = _nodes[id];
  const auto orientation = before.driverData().placement ? std::optional{before.driverData().placement->orientation} : std::nullopt;
  if (const auto placed = pose(master, anchor, orientation, std::span(&id, 1U))) {
    relocate(*next, *placed);
    SizingCache witness;
    witness.capture_resize_group = true;
    std::vector<std::pair<NodeId, Branch>> edits{{id, std::move(*next)}};
    const bool accepted = edit(edits, id, objective, nullptr, nullptr, nullptr, nullptr, &witness) || repairSkewPaths(std::move(edits), id, witness, objective);
    CTSLOG.info(Loc::current(), "Early trunk load transfer: stage=", id, ", result=", static_cast<unsigned>(witness.rejection),
                ", path_excess_ps=", witness.rejected_path_excess_ns * 1000.0, ", retained=", accepted);
    return accepted;
  }
  return false;
}

auto ClockTreeModel::resizeLateSubtree(NodeId id, const icts::DriverMaster& master) -> bool
{
  constexpr auto objective = Objective::kLateSubtree;
  const auto key = std::pair{id, &master.liberty};
  if (_rejected_late_sizes.contains(key)) {
    ++_path_work.late_pruned;
    return false;
  }
  auto resized = resizeReplacement(id, master, objective);
  if (!resized) {
    return false;
  }
  std::vector<std::pair<NodeId, Branch>> edits{{id, std::move(*resized)}};
  SizingCache witness;
  witness.capture_resize_group = true;
  if (edit(edits, id, objective, nullptr, nullptr, nullptr, nullptr, &witness)) {
    return true;
  }
  if (witness.rejection == EditRejection::kArea) {
    const auto clock = window();
    const double required = _area + master.liberty.area_um2 - _nodes[id].driverData().cell->area_um2 - _area_ceiling;
    auto donors = stageIds();
    std::ranges::stable_sort(donors, {}, [&](NodeId donor) { return depth(donor); });
    for (const auto donor : donors) {
      const auto& stage = _nodes[donor];
      if (donor == id || !stage.generated || !stage.resize || stage.balancing || stage.driverData().cell == nullptr) {
        continue;
      }
      const auto arrival = window(donor);
      if (std::ranges::none_of(std::array{2U, 3U}, [&](unsigned edge) {
            const bool valid = (clock.valid & arrival.valid & (1U << edge)) != 0U;
            return valid && arrival.min[edge] <= clock.min[edge] + kTimingEpsilonNs && arrival.max[edge] < clock.max[edge] - kTimingEpsilonNs;
          })) {
        continue;
      }
      for (const auto& weaker : _environment->masters | std::views::reverse) {
        if (stage.driverData().cell->area_um2 - weaker.liberty.area_um2 + 1e-9 < required) {
          continue;
        }
        if (auto replacement = resizeReplacement(donor, weaker, Objective::kEarlyDownsize)) {
          edits.emplace_back(donor, std::move(*replacement));
          if (edit(edits, id, objective, nullptr, nullptr, nullptr, nullptr, &witness)) {
            return true;
          }
          if (witness.rejection == EditRejection::kClockPaths) {
            break;
          }
          edits.pop_back();
        }
      }
      if (edits.size() > 1U) {
        break;
      }
    }
  }
  if (repairSkewPaths(std::move(edits), id, witness, objective)) {
    return true;
  }
  if (witness.rejection == EditRejection::kClockPaths || witness.rejection == EditRejection::kTrunkCap || witness.rejection == EditRejection::kCap) {
    _rejected_late_sizes.insert(key);
  }
  return false;
}

auto ClockTreeModel::repairSkewPaths(std::vector<std::pair<NodeId, Branch>> edits, NodeId id, SizingCache witness, Objective objective) -> bool
{
  const auto clock = window();
  std::set<std::size_t> repaired;
  // These failures belong to this proposed size and divergent path.
  // Different sites of one master remain independent candidates.
  using Partner = std::tuple<NodeId, const FastStaLibertyCell*, int, int, int, int>;
  std::set<Partner> blocked;
  // Repair an exposed directed check by delaying its lower arrival or
  // advancing its upper arrival on the divergent legs of the same edit.
  while (witness.rejected_path && witness.rejected_late != kNoNode && witness.rejected_early != kNoNode
         && ((objective != Objective::kEarlyDownsize && objective != Objective::kLateSubtree) || edits.size() <= clock.generated_depth)) {
    const auto upper = witness.rejected_late;
    const auto lower = witness.rejected_early;
    ++_path_work.directed_repairs;
    const auto reaches = [&](NodeId node, NodeId sink) {
      for (; sink != kNoNode; sink = _nodes[sink].parent) {
        if (node == sink) {
          return true;
        }
      }
      return false;
    };
    std::optional<std::pair<NodeId, Branch>> next_edit;
    SizingCache next_witness;
    const auto try_partner = [&](NodeId peer, Branch partner) {
      const auto& driver = partner.driverData();
      const Partner key{peer, driver.cell, partner.input.get_x(), partner.input.get_y(), driver.output.get_x(), driver.output.get_y()};
      if (objective == Objective::kLateSubtree && blocked.contains(key)) {
        ++_path_work.late_pruned;
        return false;
      }
      edits.emplace_back(peer, std::move(partner));
      SizingCache trial{.capture_resize_group = witness.capture_resize_group, .verify_path_first = witness.rejected_path};
      if (edit(edits, id, objective, nullptr, nullptr, nullptr, nullptr, &trial)) {
        return true;
      }
      const bool no_gain = trial.rejection == EditRejection::kClockPaths && trial.rejected_path == witness.rejected_path
                           && trial.rejected_path_excess_ns >= witness.rejected_path_excess_ns - kTimingEpsilonNs;
      if (objective == Objective::kLateSubtree
          && (no_gain || trial.rejection == EditRejection::kTrunkCap || trial.rejection == EditRejection::kCap || trial.rejection == EditRejection::kOutputSlew
              || trial.rejection == EditRejection::kInputSlew)) {
        blocked.insert(key);
      }
      // A late acceleration may use its divergent leg to reduce this deficit.
      // Trading it for a different failed check gives no bound on the cascade.
      const bool same_check = trial.rejected_path == witness.rejected_path;
      if (trial.rejected_path && (objective != Objective::kLateSubtree || same_check) && !repaired.contains(*trial.rejected_path)) {
        const bool resolves = trial.rejected_path != witness.rejected_path;
        const double remaining = resolves ? 0.0 : trial.rejected_path_excess_ns;
        const double best_remaining = !next_edit                                            ? witness.rejected_path_excess_ns
                                      : next_witness.rejected_path != witness.rejected_path ? 0.0
                                                                                            : next_witness.rejected_path_excess_ns;
        if ((resolves && !next_edit) || remaining < best_remaining - kTimingEpsilonNs) {
          next_edit = edits.back();
          next_witness = trial;
        }
      }
      edits.pop_back();
      return false;
    };
    std::size_t available_stages = 0U;
    const auto repair_leg = [&](NodeId sink, NodeId opposite, bool downsize) {
      std::vector<NodeId> leg;
      for (auto peer = _nodes[sink].parent; peer != kNoNode && !reaches(peer, opposite); peer = _nodes[peer].parent) {
        leg.push_back(peer);
        const auto& stage = _nodes[peer];
        if (objective == Objective::kLateSubtree && stage.generated && (stage.move || stage.resize) && !stage.balancing && stage.driverData().cell
            && std::ranges::find(edits, peer, &std::pair<NodeId, Branch>::first) == edits.end()) {
          ++available_stages;
        }
      }
      // A shared stage can resolve the check across all of its endpoints.
      // A leaf edit may expose the same deficit on the next sibling.
      for (const auto peer : leg | std::views::reverse) {
        const auto& branch = _nodes[peer];
        if (!branch.generated || (!branch.resize && !branch.move) || branch.balancing || branch.driverData().cell == nullptr
            || std::ranges::find(edits, peer, &std::pair<NodeId, Branch>::first) != edits.end()) {
          continue;
        }
        const auto arrival = window(peer);
        if (downsize ? reaches(peer, id) || arrival.max[2] >= clock.max[2] || arrival.max[3] >= clock.max[3]
                     : arrival.min[2] <= clock.min[2] + kTimingEpsilonNs || arrival.min[3] <= clock.min[3] + kTimingEpsilonNs) {
          continue;
        }
        const auto& masters = _environment->masters;
        const auto* cell = branch.driverData().cell;
        if (branch.move && branch.parent != kNoNode && !branch.driverData().children.empty()) {
          const auto master = std::ranges::find_if(masters, [&](const DriverMaster& candidate) { return &candidate.liberty == cell; });
          const auto origin = branch.driverData().output;
          const auto anchor = downsize ? _nodes[branch.parent].driverData().output : medianAnchor(peer, branch.driverData().children);
          const auto span = icts::ManhattanDbu(origin, anchor);
          if (master != masters.end() && span > 0.0) {
            // Trade input and output wire along the branch for a finer
            // timing adjustment than one discrete Liberty drive step.
            const auto step = std::min(0.5, master->geometry.width_dbu / span);
            for (const auto fraction : {step, std::sqrt(0.5 * step), 0.5}) {
              const Point<int> point{static_cast<int>(std::lround(std::lerp(origin.get_x(), anchor.get_x(), fraction))),
                                     static_cast<int>(std::lround(std::lerp(origin.get_y(), anchor.get_y(), fraction)))};
              if (const auto placed = pose(*master, point, std::nullopt, std::span(&peer, 1U))) {
                auto partner = _nodes[peer];
                relocate(partner, *placed);
                const auto output = partner.driverData().output;
                if (output != origin && !_environment->routing->blocksPinAccessMove(origin, output) && try_partner(peer, std::move(partner))) {
                  return true;
                }
              }
            }
          }
        }
        if (objective == Objective::kEarlyDownsize && downsize && branch.move && branch.parent != kNoNode) {
          const auto& supply = _nodes[branch.parent].driverData();
          const auto& driver = branch.driverData();
          const auto output = driver.output;
          const auto headroom
              = [](const BranchDriverData& item) { return item.cap_limit_pf - std::max({item.cap_pf, item.timing_cap_pf, item.route_load_pf}); };
          const auto wire_cap = _environment->routing->extensionCapPf(1.0);
          const auto master = std::ranges::find_if(masters, [&](const auto& item) { return &item.liberty == cell; });
          const auto incoming = output - supply.output;
          if (wire_cap > 0.0 && master != masters.end()) {
            const auto shift = std::min(headroom(supply), headroom(driver) / std::max<std::size_t>(1U, driver.children.size())) / wire_cap;
            for (const auto fraction : {0.25, 0.5, 0.75}) {
              const auto step = static_cast<int>(std::lround(shift * fraction));
              if (step <= 0) {
                break;
              }
              const Point<int> offset = std::abs(incoming.get_x()) > std::abs(incoming.get_y()) ? Point<int>{0, step} : Point<int>{step, 0};
              for (const auto& anchor : {output + offset, output - offset}) {
                if (const auto placed = pose(*master, anchor, std::nullopt, std::span(&peer, 1U))) {
                  auto partner = branch;
                  relocate(partner, *placed);
                  if (!_environment->routing->blocksPinAccessMove(output, partner.driverData().output) && try_partner(peer, std::move(partner))) {
                    return true;
                  }
                }
              }
            }
          }
        }
        for (std::size_t step = 0U; step < masters.size(); ++step) {
          const auto& candidate = masters[downsize ? masters.size() - step - 1U : step];
          if (downsize ? candidate.liberty.area_um2 >= cell->area_um2 : candidate.liberty.area_um2 <= cell->area_um2) {
            continue;
          }
          if (auto partner = resizeReplacement(peer, candidate, downsize ? Objective::kEarlyDownsize : Objective::kLateSubtree);
              partner && try_partner(peer, std::move(*partner))) {
            return true;
          }
        }
        if (next_edit) {
          break;
        }
      }
      return false;
    };
    if (repair_leg(lower, upper, true) || repair_leg(upper, lower, false)) {
      return true;
    }
    if (!next_edit) {
      return false;
    }
    if (objective == Objective::kLateSubtree) {
      // Estimate progress on this check only. The selected partner has
      // already consumed one of the editable stages on the two fork legs.
      const auto remaining = available_stages - 1U;
      const double residual = next_witness.rejected_path_excess_ns;
      const double step_gain = witness.rejected_path_excess_ns - residual;
      if (step_gain * static_cast<double>(remaining) < residual) {
        break;
      }
    }
    edits.push_back(std::move(*next_edit));
    if (next_witness.rejected_path != witness.rejected_path) {
      repaired.insert(*witness.rejected_path);
    }
    witness = next_witness;
  }
  return false;
}

auto ClockTreeModel::applyResize(NodeId id, const icts::DriverMaster& master, Objective objective, const TimingWindow* recovery_baseline, SizingCache* cache,
                                 bool before_skew_balance) -> bool
{
  auto next = resizeReplacement(id, master, objective);
  if (!next) {
    _downsize_reason = canResize(id, master) ? "placement" : "ineligible";
    if (cache != nullptr) {
      cache->rejection = EditRejection::kPlacement;
    }
    return false;
  }
  if (!edit({{id, std::move(*next)}}, id, objective, nullptr, recovery_baseline, nullptr, nullptr, cache, nullptr, before_skew_balance)) {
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
                               .upstream_parent = _nodes[id].parent,
                               .before_skew_balance = before_skew_balance});
  }
  return true;
}

auto ClockTreeModel::strengthenDelayCuts(std::string_view clock, unsigned checkpoint) -> void
{
  const bool skew_limited = _environment->checkpoint == Checkpoint::kDelayReduction && !_environment->independent_routes
                            && _environment->routing->hasPinAccessObstructions() && window().skew() > _environment->target_ns;
  std::set<NodeId> excluded;
  for (;;) {
    const auto before = window();
    if (skew_limited && before.skew() <= _environment->target_ns) {
      return;
    }
    std::vector<NodeId> frontier;
    for (NodeId id = 0; id < _nodes.size(); ++id) {
      if (_nodes[id].parent == kNoNode && _nodes[id].active && _nodes[id].localWindow().endpoints != 0U) {
        frontier.push_back(id);
      }
    }
    std::vector<std::pair<NodeId, Branch>> replacements;
    for (std::size_t i = 0U; i < frontier.size(); ++i) {
      const auto id = frontier[i];
      const auto& stage = _nodes[id];
      if (!stage.active || stage.localWindow().endpoints == 0U) {
        continue;
      }
      if (skew_limited) {
        const auto branch = window(id);
        if (std::ranges::none_of(std::array{2U, 3U}, [&](unsigned edge) {
              return (before.valid & branch.valid & (1U << edge)) != 0U && branch.max[edge] >= before.max[edge] - kTimingEpsilonNs;
            })) {
          continue;
        }
      }
      if (stage.generated && !stage.balancing && stage.driverData().cell != nullptr && !excluded.contains(id)) {
        // The environment's master list is ordered by area.
        for (const auto& master : _environment->masters) {
          if (master.liberty.area_um2 > stage.driverData().cell->area_um2) {
            if (auto next = resizeReplacement(id, master, Objective::kCriticalDelay)) {
              replacements.emplace_back(id, std::move(*next));
              break;
            }
          }
        }
        if (!replacements.empty() && replacements.back().first == id) {
          continue;
        }
      }
      frontier.insert(frontier.end(), stage.driverData().children.begin(), stage.driverData().children.end());
    }
    if (replacements.empty()) {
      return;
    }

    const auto before_area = area();
    std::map<std::string_view, std::size_t> masters;
    std::string stages;
    if (!clock.empty()) {
      for (const auto& [id, next] : replacements) {
        ++masters[_nodes[id].driverData().cell->cell_master];
        if (!stages.empty()) {
          stages += '|';
        }
        stages += std::to_string(id) + '@' + std::to_string(depth(id));
      }
    }
    const bool trunk_cut = std::ranges::any_of(replacements, [&](const auto& entry) { return !leaf(entry.first); });
    // A limiting branch can have few sinks. Price its cut against the
    // endpoint envelope before allocating area to sink-weighted sizing.
    const auto objective = trunk_cut && !skew_limited ? Objective::kTrunkSizing : Objective::kCriticalDelay;
    const bool before_skew_balance = checkpoint == 2U;
    CutTrial cut;
    const bool accepted = edit(replacements, replacements.front().first, objective, nullptr, nullptr, &cut, nullptr, nullptr, nullptr, before_skew_balance);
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
    // A receiving cut can move a late branch independently of the
    // launch/capture legs tied to its higher driver. Keep the existing
    // timing and electrical tests for each deeper trial.
    if (skew_limited && cut.rejection != "electrical_or_length") {
      for (const auto& [id, replacement] : replacements) {
        excluded.insert(id);
      }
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
      edit({replacement}, replacement.first, objective, nullptr, nullptr, &single, nullptr, nullptr, nullptr, before_skew_balance);
      if (single.rejection == "electrical_or_length") {
        excluded.insert(replacement.first);
      }
    }
    if (excluded.size() == excluded_count) {
      return;
    }
  }
}

auto ClockTreeModel::move(NodeId id, const Point<int>& desired_output, std::optional<CellOrientation> orientation, Objective objective,
                          const PlacementCheck& placement_check) -> bool
{
  return moveImpl(id, desired_output, orientation, objective, nullptr, kNoNode, placement_check);
}

auto ClockTreeModel::scoreSourceLoadMove(NodeId id, const Point<int>& desired_output) -> std::optional<SourceLoadMoveScore>
{
  SourceLoadMoveScore score;
  if (!moveImpl(id, desired_output, std::nullopt, Objective::kSourceLoad, &score)) {
    return std::nullopt;
  }
  return score;
}

auto ClockTreeModel::downsizeTrunkReceiver(NodeId focus) -> bool
{
  if (!_nodes[focus].active || !_nodes[focus].edit_net || !_nodes[focus].driver() || _capture_edits) {
    return false;
  }
  // Keep the violating driver and its input fixed. Start with the
  // nearest smaller load and reprice both sides of the receiver.
  const auto children = _nodes[focus].driverData().children;
  for (const auto child : children) {
    const auto& receiver = _nodes[child];
    if (!receiver.generated || !receiver.move || !receiver.driver() || !receiver.driverData().cell || utilization(child, false) > 1.0) {
      continue;
    }
    const auto& cell = *receiver.driverData().cell;
    std::vector<const DriverMaster*> candidates;
    for (const auto& master : _environment->masters) {
      if (canResize(child, master) && master.liberty.area_um2 < cell.area_um2 && master.liberty.input_cap_pf < receiver.inputData().pin_cap_pf) {
        candidates.push_back(&master);
      }
    }
    std::ranges::stable_sort(candidates, std::greater<>{}, [](const auto* m) { return std::pair{m->liberty.area_um2, m->liberty.input_cap_pf}; });
    for (const auto* master : candidates) {
      auto smaller = resizeReplacement(child, *master, Objective::kMaterializedMargin);
      const bool trace = _environment->row_repair && _environment->preserve_closure_depth;
      SlewRejection failure;
      SizingCache witness{.slew_rejection = &failure, .rejection = EditRejection::kPlacement};
      if (smaller
          && edit({{child, std::move(*smaller)}}, focus, Objective::kMaterializedMargin, nullptr, nullptr, nullptr, nullptr, trace ? &witness : nullptr)) {
        return true;
      }
      if (trace) {
        const auto reason = witness.rejection == EditRejection::kInputSlew    ? "input_slew"
                            : witness.rejection == EditRejection::kOutputSlew ? "output_slew"
                                                                              : "other";
        CTSLOG.info(Loc::current(), "Clock electrical receiver rejected: net=", _nodes[focus].netName(), ", child=", _nodes[child].netName(),
                    ", master=", master->liberty.cell_master, ", rejection=", reason, ", code=", static_cast<unsigned>(witness.rejection),
                    ", driver=", failure.driver == kNoNode ? "-" : _nodes[failure.driver].netName(), ", node=", failure.node, ", edge=", failure.edge,
                    ", before_ns=", failure.before_ns, ", after_ns=", failure.after_ns, ", limit_ns=", failure.limit_ns, ", modeled_ns=", failure.modeled_ns);
      }
    }
  }
  return false;
}

auto ClockTreeModel::pullTrunkReceiver(NodeId focus) -> bool
{
  const auto& stage = _nodes[focus];
  if (!stage.edit_net || !stage.active || !stage.driver() || _capture_edits) {
    return false;
  }
  const auto hub = stage.driverData().output;
  auto children = stage.driverData().children;
  std::erase_if(children, [&](NodeId id) {
    const auto& child = _nodes[id];
    return !child.active || !child.generated || !child.move || !child.edit_net || !child.driver();
  });
  const auto distance = [&](NodeId id) { return ManhattanDbu(hub, _nodes[id].input); };
  std::ranges::stable_sort(children, std::greater<>{}, distance);
  const double pitch = _environment->routing->minimumRoutePitchDbu();
  for (const auto id : children) {
    const auto pin = _nodes[id].input;
    const auto output = _nodes[id].driverData().output;
    const auto length = distance(id);
    // Coarse midpoint pulls can overdrive the receiver's own route.
    // Bisect the pull down to routing resolution. Keep the supply and
    // the focus fixed and price each snapped pose against the focus.
    const auto closer
        = [&](const LocalLegalization::CellPlacement& placed) { return ManhattanDbu(hub, placed.origin + placed.geometry.input_offset_dbu) < length; };
    for (double step = length / 2.0; step >= pitch; step /= 2.0) {
      const auto shift = [&](int a, int b) { return static_cast<int>(std::lround((static_cast<double>(b) - a) * step / length)); };
      const auto dx = shift(pin.get_x(), hub.get_x());
      const auto dy = shift(pin.get_y(), hub.get_y());
      const auto pull
          = [&](int x, int y) { return moveImpl(id, output + Point<int>{x, y}, std::nullopt, Objective::kMaterializedMargin, nullptr, focus, closer); };
      if (pull(dx, dy) || (dx && dy && (pull(dx, 0) || pull(0, dy)))) {
        return true;
      }
    }
  }
  return false;
}

auto ClockTreeModel::moveReceiverForElectricalClosure(NodeId receiver, const Point<int>& desired_output) -> bool
{
  return moveImpl(receiver, desired_output, std::nullopt, Objective::kMaterializedMargin, nullptr, _nodes[receiver].parent);
}

auto ClockTreeModel::moveImpl(NodeId id, const Point<int>& desired_output, std::optional<CellOrientation> orientation, Objective objective,
                              SourceLoadMoveScore* source_load_trial, NodeId repair_driver, const PlacementCheck& placement_check) -> bool
{
  auto next = _nodes[id];
  if (!next.move || !next.active || next.parent == kNoNode || !next.edit_net || !_nodes[next.parent].edit_net) {
    return false;
  }
  const auto master = std::ranges::find_if(_environment->masters, [&](const auto& item) -> bool { return &item.liberty == next.driverData().cell; });
  if (master == _environment->masters.end()) {
    return false;
  }
  auto placed = pose(*master, desired_output, orientation, std::span(&id, 1U));
  if (placed && objective == Objective::kSourceLoad && next.driverData().placement) {
    // A nearest-site tie can put the driver beyond a fixed sibling.
    // Stay on the stretch from the incumbent to the requested attachment.
    const auto origin = next.driverData().output;
    const auto point = placed->origin + placed->geometry.output_offset_dbu;
    const auto clamp = [](int x, int a, int b) { return std::clamp(x, std::min(a, b), std::max(a, b)); };
    const Point<int> bounded{clamp(point.get_x(), desired_output.get_x(), origin.get_x()), clamp(point.get_y(), desired_output.get_y(), origin.get_y())};
    if (bounded != point) {
      const auto reflected = bounded + (bounded - point);
      if (auto adjacent = pose(*master, reflected, orientation, std::span(&id, 1U))) {
        const auto where = adjacent->origin + adjacent->geometry.output_offset_dbu;
        if (ManhattanDbu(where, origin) < ManhattanDbu(point, origin)) {
          placed = std::move(adjacent);
        }
      }
    }
  }
  if (!placed || (placement_check && !placement_check(*placed))) {
    return false;
  }
  relocate(next, *placed);
  if (next.input == _nodes[id].input && next.driverData().output == _nodes[id].driverData().output) {
    return false;
  }
  const auto focus = repair_driver == kNoNode ? id : repair_driver;
  if (!edit({{id, std::move(next)}}, focus, objective, nullptr, nullptr, nullptr, source_load_trial)) {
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
  return editChain(chain, desired_outputs, objective, {});
}

auto ClockTreeModel::repairDriverPair(NodeId focus) -> bool
{
  const auto& driver = _nodes[focus];
  const auto parent = driver.parent;
  if (!driver.generated || !driver.move || parent == kNoNode || !_nodes[parent].generated || !_nodes[parent].move || _capture_edits) {
    return false;
  }
  const auto& stage = driver.driverData();
  const auto& source = _nodes[parent].driverData();
  if (!stage.cell || !source.cell || stage.children.empty()) {
    return false;
  }
  // Joint placement can reuse both old footprints. A larger receiver's
  // input capacitance, phase and new slew must be checked at the same
  // time as the load on its supply and on the next upstream stage.
  const auto choices = [&](NodeId id) {
    std::vector<const DriverMaster*> result{nullptr};
    for (const auto& master : _environment->masters) {
      if (canResize(id, master) && master.liberty.area_um2 > _nodes[id].driverData().cell->area_um2) {
        result.push_back(&master);
      }
    }
    return result;
  };
  const auto supplies = choices(parent);
  const auto receivers = choices(focus);
  const std::array chain{focus, parent};
  const auto center = medianAnchor(focus, stage.children);
  const auto offset = stage.output - driver.input;
  const auto supply_center = medianAnchor(parent, source.children);
  const auto midpoint = [](Point<int> a, Point<int> b) { return Point<int>{std::midpoint(a.get_x(), b.get_x()), std::midpoint(a.get_y(), b.get_y())}; };
  // A single edit must be able to shorten the donor's route and
  // reclaim wire on the supply. Try the original location as well as
  // the Manhattan median and its projections onto the existing axes.
  const std::array targets{stage.output, center, midpoint(stage.output, center), Point<int>{center.get_x(), stage.output.get_y()},
                           Point<int>{stage.output.get_x(), center.get_y()}};
  for (const auto* child_master : receivers) {
    for (const auto* supply_master : supplies) {
      const std::array masters{child_master, supply_master};
      for (auto it = targets.begin(); it != targets.end(); ++it) {
        if (std::find(targets.begin(), it, *it) != it) {
          continue;
        }
        const auto child_input = *it - offset;
        const std::array anchors{source.output, midpoint(source.output, child_input), midpoint(supply_center, child_input), child_input};
        for (auto pos = anchors.begin(); pos != anchors.end(); ++pos) {
          if (std::find(anchors.begin(), pos, *pos) != pos) {
            continue;
          }
          if (editChain(chain, std::array{*it, *pos}, Objective::kMaterializedMargin, masters)) {
            return true;
          }
        }
      }
    }
  }
  return false;
}

}  // namespace icts::optimization

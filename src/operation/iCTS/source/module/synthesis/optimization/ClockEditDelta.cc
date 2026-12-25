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
              = [](const BranchDriverData& item) { return item.cap_limit_pf - std::max({item.cap_pf, item.timing_cap_pf, item.full_track_trunk_load_pf}); };
          const auto wire_cap = _environment->routing->fullTrackExtensionCapPf(1.0);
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
    if (branch.parent != parent_id || !canReconnect(child, parent_id) || (inserted.balancing && !branch.generated)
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
  if (leaf(parent_id) && !parent.driverData().children.empty() && !repair) {
    return false;
  }
  parent.editDriver().children.push_back(next);
  changes.emplace_back(parent_id, std::move(parent));
  const auto padded = inserted.balancing ? children : std::span<const NodeId>{};
  changes.emplace_back(next, std::move(inserted));
  return insertStage(changes, parent_id, anchor, objective, area_ceiling, padded, padding_limits, late_overflow, observe);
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
  for (const auto child : children) {
    const auto& receiver = _nodes[child];
    const bool generated_branch = objective == Objective::kMaterializedMargin && receiver.generated;
    const bool preserved_branch = objective == Objective::kMaterializedMargin && !receiver.generated && receiver.driver() && receiver.repair_reconnect;
    if (receiver.parent != donor || (!receiver.endpoint && !generated_branch && !preserved_branch) || (!receiver.reconnect && !preserved_branch)) {
      return false;
    }
    auto moved = _nodes[child];
    moved.parent = next;
    changes.emplace_back(child, std::move(moved));
    std::erase(retained.editDriver().children, child);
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
  if ((materialized || (objective == Objective::kMargin && leaf(donor))) && _nodes[donor].move) {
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
  }
  return materialized && insert_only();
}

}  // namespace icts::optimization

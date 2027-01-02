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
/** @file ClockOptimizer.cc @brief Optimize the clock tree and evaluate timing at each checkpoint. */
#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iterator>
#include <limits>
#include <map>
#include <numeric>
#include <optional>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#include "ClockCheckpointDelta.hh"
#include "ClockEvalState.hh"
#include "ClockOptSession.hh"
#include "ClockOptimizer.hh"
#include "FastSTALiberty.hh"
#include "Lib.hh"
#include "LogTable.hh"
#include "Logger.hh"
#include "Monitor.hh"
#include "Utility.hh"
#include "config/Config.hh"
#include "data_manager/DataManager.hh"
#include "design/Clock.hh"
#include "design/ClockLayout.hh"
#include "design/Design.hh"
#include "io/Wrapper.hh"
#include "routing/legalization/ClockCellPlacement.hh"
#include "synthesis/conditioning/ClockGateResize.hh"
#include "synthesis/realization/ClockLayoutProjection.hh"
#include "utility/Utility.hh"

namespace icts::optimization {

auto CollectRemainingGateResizeSources(const PreexistingClockEdits& edits) -> std::unordered_set<std::string>
{
  std::unordered_set<std::string> remaining_sources;
  for (const auto& receipt : edits.gate_resizes) {
    remaining_sources.insert(receipt.gate);
  }
  return remaining_sources;
}

auto ExceedsSkewTarget(const TimingWindow& endpoints, double target_ns) -> bool
{
  return endpoints.skew() > target_ns;
}

auto certifyPreDelayGateResize(DataManager& manager, Design& design, ClockLayout& layout, ClockOptContext& facts, std::optional<FastStaContextId> previous,
                               ScopedFastStaContext& routes, const std::unordered_set<std::string>& touched_nets, bool& modified, const RouteLoads* cp1_loads)
    -> bool
{
  auto measured = collect(manager, design, layout, facts, routes, previous, previous ? &touched_nets : nullptr, nullptr, cp1_loads);
  if (!measured) {
    return false;
  }
  if (!allLegal(*measured)) {
    // The exact pin-cap and Access geometry of a widened gate can make its
    // incoming route over-cap. Let the established electrical repair move
    // the supply branch, then measure the entire proposal again.
    const auto gate_trunks_only = std::ranges::all_of(*measured, [](const ClockEvalState& clock) {
      return clock.violations.total() == clock.route_cap_violations
             && std::ranges::all_of(clock.violations.violating_nodes, [&](NodeId id) { return clock.branches[id].resized_chain_net; });
    });
    if (!gate_trunks_only) {
      return false;
    }
    auto old_balancing = facts.balancing_cells;
    std::unordered_set<std::string> dirty_rc_nets;
    modified = true;
    const auto repair = repairMaterializedViolations(design, layout, facts, *measured, false, dirty_rc_nets);
    facts.balancing_cells = std::move(old_balancing);
    modified = !repair || repair->physical > 0U;
    if (!repair || repair->physical == 0U || !verifyPlacement(design, manager.getWrapper()).valid) {
      return false;
    }
    ScopedFastStaContext checked;
    std::optional<std::vector<ClockEvalState>> repaired;
    // depend on the gate edits relative to CP1.
    if (cp1_loads != nullptr) {
      auto changed = touched_nets;
      changed.insert(dirty_rc_nets.begin(), dirty_rc_nets.end());
      repaired = collect(manager, design, layout, facts, checked, previous, &changed, nullptr, cp1_loads);
    } else {
      repaired = collect(manager, design, layout, facts, checked, routes.id(), &dirty_rc_nets);
    }
    measured = std::move(repaired);
    if (!measured || !allLegal(*measured)) {
      return false;
    }
    routes = std::move(checked);
    CTSLOG.info(Loc::current(), "Pre-CP2 clock gate supply repair: edits=", repair->physical);
  }
  if (const auto id = routes.id()) {
    manager.getFastSTA().extractClockProposalRoutes(*id, design, layout);
  }
  return true;
}

struct SharedBufferUpgrade
{
  std::string inst_name;
  Inst* inst = nullptr;
  std::string master;
  Point<int> origin;
  std::optional<CellOrientation> orientation;
};

namespace {

struct ClockGateTrialWitness
{
  std::unordered_set<std::string> rejected;
  std::unordered_set<std::string> shared;
  std::vector<const Net*> shared_nets;
  std::size_t nearest = std::numeric_limits<std::size_t>::max();
};

auto collectSharedClockLoads(const Net* net, std::size_t depth, std::size_t index, unsigned adverse, const std::map<std::string, std::string>& owners,
                             ClockGateTrialWitness& witness) -> void
{
  if (depth > witness.nearest || (index % 2U) != adverse) {
    return;
  }
  for (const auto* load : net->get_loads()) {
    const auto it = load && load->get_inst() ? owners.find(load->get_inst()->get_name()) : owners.end();
    if (it == owners.end()) {
      continue;
    }
    if (depth < witness.nearest) {
      witness.shared.clear();
      witness.shared_nets.clear();
    }
    witness.nearest = depth;
    witness.shared.insert(it->second);
    if (std::ranges::find(witness.shared_nets, net) == witness.shared_nets.end()) {
      witness.shared_nets.push_back(net);
    }
  }
}

auto collectClockGateTrialWitness(const Design& design, const FastStaGateBatch& batch, const PreexistingClockEdits& edits) -> ClockGateTrialWitness
{
  ClockGateTrialWitness witness;
  std::map<std::string, std::string> owners;
  for (const auto& receipt : edits.gate_resizes) {
    for (const auto& member : receipt.resized_instances) {
      owners.emplace(member, receipt.gate);
    }
  }
  const unsigned adverse = std::get<3>(batch.rejected) == FastStaTimingCheckKind::kSetup ? 0U : 1U;
  for (std::size_t i = 0; i < batch.failed_clock_pins.size(); ++i) {
    const auto* stage_pin = design.findPin(batch.failed_clock_pins[i]);
    std::unordered_set<const Pin*> visited;
    while (stage_pin && visited.insert(stage_pin).second) {
      if (const auto it = stage_pin->get_inst() ? owners.find(stage_pin->get_inst()->get_name()) : owners.end(); it != owners.end()) {
        witness.rejected.insert(it->second);
      }
      const auto* net = stage_pin->get_net();
      for (const auto* clock : design.get_clocks()) {
        if (const auto* arc = clock->findPropagationArc(stage_pin)) {
          net = arc->input_pin->get_net();
          break;
        }
      }
      if (net == nullptr) {
        break;
      }
      const auto depth = visited.size();
      collectSharedClockLoads(net, depth, i, adverse, owners, witness);
      stage_pin = net->get_driver();
    }
  }
  return witness;
}

}  // namespace

auto applyBufferState(Inst& inst, const std::string& master, const Point<int>& origin, CellOrientation orientation, const Wrapper& wrapper) -> bool
{
  const auto geometry = wrapper.queryCellMasterGeometry(master);
  const auto oriented = geometry ? geometry->oriented(orientation) : std::nullopt;
  if (!oriented
      || !std::ranges::all_of(inst.get_pins(), [&](const Pin* pin) { return pin != nullptr && oriented->signal_pin_offsets.contains(pin->get_name()); }))
    return false;
  inst.set_cell_master(master);
  inst.set_location(origin);
  inst.set_master_pin_geometry(orientation);
  inst.set_orientation(orientation);
  for (auto* pin : inst.get_pins())
    pin->set_location(origin + oriented->signal_pin_offsets.at(pin->get_name()));
  return true;
}

auto rollbackSharedClockBuffer(SharedBufferUpgrade& saved, const Wrapper& wrapper, Design& design, ClockLayout& layout, ClockPlacementCache* cache) -> void
{
  if (saved.inst_name.empty() || !saved.orientation)
    return;
  auto* inst = design.findInst(saved.inst_name);
  if (inst == nullptr)
    return;
  saved.inst = inst;
  applyBufferState(*inst, saved.master, saved.origin, *saved.orientation, wrapper);
  (void) ClockLayoutProjection::refreshNetGeometry(layout, design);
  if (cache)
    cache->refreshOccupied(design, wrapper);
  saved = {};
}

auto isNonInvertingBufferCell(const FastStaLibertyCell& cell) -> bool
{
  return cell.timing_arc.positive_unate && !cell.timing_arc.negative_unate
         && std::ranges::all_of(cell.timing_arcs, [](const auto& arc) { return arc.positive_unate && !arc.negative_unate; });
}

auto upgradeSharedClockBuffer(Design& design, ClockLayout& layout, const Design& input, Wrapper& wrapper, ClockPlacementCache* cache,
                              std::span<const Net* const> shared_nets, std::span<const std::string> allowed_buffers,
                              std::unordered_map<std::string, std::unordered_set<std::string>>& tried_masters,
                              std::unordered_set<std::string>& exhausted_buffers, std::unordered_map<std::string, SharedBufferUpgrade>& upgrades,
                              std::string& upgraded_net) -> bool
{
  for (const auto* net : shared_nets) {
    auto* output = net == nullptr ? nullptr : net->get_driver();
    auto* inst = output == nullptr ? nullptr : output->get_inst();
    if (inst == nullptr || inst->is_dont_touch() || !inst->is_buffer() || input.findInst(inst->get_name()) != nullptr || cache == nullptr
        || !inst->get_orientation() || inst->get_placement_status() == PlacementStatus::kFixed || inst->get_placement_status() == PlacementStatus::kCover)
      continue;
    const auto key = inst->get_name();
    if (exhausted_buffers.contains(key))
      continue;
    const auto current_cell = FastStaLiberty::extractBufferCell(wrapper, inst->get_cell_master());
    if (!current_cell || !isNonInvertingBufferCell(*current_cell))
      continue;
    auto* current_lib = wrapper.findLibertyCell(inst->get_cell_master());
    const bool is_buffer = current_lib != nullptr && current_lib->isBuffer();
    const bool is_inverter = current_lib != nullptr && current_lib->isInverter();
    if (current_lib != nullptr && (!is_buffer || is_inverter))
      continue;
    auto masters = std::vector<std::string>(allowed_buffers.begin(), allowed_buffers.end());
    std::ranges::stable_sort(masters, [&](const auto& a, const auto& b) {
      return wrapper.queryCellOutPinCapTableAxisMax(a).value_or(0.0) < wrapper.queryCellOutPinCapTableAxisMax(b).value_or(0.0);
    });
    const auto current_cap = wrapper.queryCellOutPinCapTableAxisMax(inst->get_cell_master()).value_or(0.0);
    const auto current_area = wrapper.queryCellAreaUm2(inst->get_cell_master()).value_or(0.0);
    const auto compatible_master = [&](const std::string& master) -> bool {
      if (tried_masters[key].contains(master))
        return false;
      // Omitted timing_sense can make an inverter's arc appear positive unate.
      if (current_lib != nullptr) {
        auto* cand_lib = wrapper.findLibertyCell(master);
        if (cand_lib == nullptr || cand_lib->isBuffer() != is_buffer || cand_lib->isInverter() != is_inverter)
          return false;
      }
      const auto cand_cell = FastStaLiberty::extractBufferCell(wrapper, master);
      if (!cand_cell || !isNonInvertingBufferCell(*cand_cell) || cand_cell->input_port != current_cell->input_port
          || cand_cell->output_port != current_cell->output_port)
        return false;
      const auto geometry = wrapper.queryCellMasterGeometry(master);
      const auto oriented = geometry ? geometry->oriented(*inst->get_orientation()) : std::nullopt;
      if (!oriented
          || !std::ranges::all_of(inst->get_pins(), [&](const Pin* pin) { return pin != nullptr && oriented->signal_pin_offsets.contains(pin->get_name()); }))
        return false;
      return wrapper.queryCellOutPinCapTableAxisMax(master).value_or(0.0) > current_cap && wrapper.queryCellAreaUm2(master).value_or(0.0) > current_area;
    };
    const auto found = std::ranges::find_if(masters, compatible_master);
    if (found == masters.end()) {
      exhausted_buffers.insert(key);
      const auto net_key = net->get_name();
      if (auto saved = upgrades.find(net_key); saved != upgrades.end()) {
        rollbackSharedClockBuffer(saved->second, wrapper, design, layout, cache);
        upgrades.erase(saved);
        if (upgraded_net == net_key)
          upgraded_net.clear();
      }
      continue;
    }
    tried_masters[key].insert(*found);
    PreexistingInstEdit edit{.inst_name = key,
                             .original_master = inst->get_cell_master(),
                             .new_master = *found,
                             .original_location = inst->get_location(),
                             .new_location = inst->get_location(),
                             .original_orientation = inst->get_orientation(),
                             .new_orientation = inst->get_orientation()};
    std::vector<PreexistingInstEdit> targets{edit};
    const auto plan = PlanClockGateResizePlacement(design, wrapper, targets, false, *cache);
    if (!plan || plan->empty() || !plan->front().new_orientation)
      continue;
    const auto net_key = net->get_name();
    if (!upgrades.contains(net_key))
      upgrades.emplace(
          net_key,
          SharedBufferUpgrade{
              .inst_name = key, .inst = inst, .master = inst->get_cell_master(), .origin = inst->get_location(), .orientation = inst->get_orientation()});
    const auto& applied = plan->front();
    auto saved = upgrades.find(net_key);
    if (!applyBufferState(*inst, applied.new_master, applied.new_location, *applied.new_orientation, wrapper))
      continue;
    if (!ClockLayoutProjection::refreshNetGeometry(layout, design).ok() || !cache->refreshOccupied(design, wrapper)) {
      if (saved != upgrades.end()) {
        rollbackSharedClockBuffer(saved->second, wrapper, design, layout, cache);
        upgrades.erase(saved);
      }
      continue;
    }
    CTSLOG.info(Loc::current(), "Shared buffer upgrade: inst=", key, ", ", edit.original_master, "->", applied.new_master);
    upgraded_net = net_key;
    return true;
  }
  return false;
}

auto finalCulpritClocks(std::span<const std::string> names, std::string_view from, std::string_view to) -> std::vector<std::size_t>
{
  std::vector<std::size_t> result;
  for (const auto target : {from, to}) {
    if (target.empty()) {
      continue;
    }
    for (std::size_t i = 0; i < names.size(); ++i) {
      if (names[i] == target && std::ranges::find(result, i) == result.end()) {
        result.push_back(i);
      }
    }
  }
  return result;
}

auto applyFinalCulpritStep(std::vector<bool>& completed, std::vector<bool>& handled, std::span<const std::size_t> order, unsigned step) -> bool
{
  if (order.empty() || step > order.size()) {
    handled = completed;
    return false;
  }
  if (step == order.size()) {
    for (const auto index : order) {
      completed[index] = handled[index] = true;
    }
    return true;
  }
  completed[order[step]] = handled[order[step]] = true;
  return true;
}

auto restoreFrozenSources(Design& design, ClockLayout& layout, const Design& input, const Wrapper& wrapper, ClockPlacementCache* cache,
                          const ClockGateResizeBaseline* baseline, const FastStaGateBatch& batch, const PreexistingClockEdits& edits,
                          const std::unordered_set<std::string>& targets, const std::unordered_set<std::string>& shared,
                          std::unordered_map<std::string, SharedBufferUpgrade>& upgrades, std::string& last_upgrade_net,
                          std::unordered_set<std::string>& last_shared, unsigned& round) -> bool
{
  const auto restore_with_progress = [&]() -> bool {
    const auto before_remaining = edits.gate_resizes.size();
    if (!ClockGateResize::restoreSources(design, layout, input, wrapper, targets, baseline)) {
      return false;
    }
    return edits.gate_resizes.size() < before_remaining;
  };
  if (!restore_with_progress()) {
    for (auto& entry : upgrades) {
      rollbackSharedClockBuffer(entry.second, wrapper, design, layout, cache);
    }
    upgrades.clear();
    last_upgrade_net.clear();
    last_shared.clear();
    if (!restore_with_progress()) {
      return false;
    }
  }
  CTSLOG.info(Loc::current(), "Clock gate freeze retry: round=", ++round, ", kind=", batch.reason, ", group=", batch.failed_group,
              ", failed_pin=", batch.failed_pin, ", frozen_gates=", targets.size(), ", remaining=", edits.gate_resizes.size(), ", shared=", shared.size());
  return cache == nullptr || cache->refreshOccupied(design, wrapper);
}

auto rollbackLastUpgrade(Design& design, ClockLayout& layout, const Wrapper& wrapper, ClockPlacementCache* cache, const PreexistingClockEdits& edits,
                         std::unordered_map<std::string, SharedBufferUpgrade>& upgrades, std::unordered_set<std::string>& exhausted_buffers,
                         std::string& last_upgrade_net, std::unordered_set<std::string>& last_shared,
                         const std::function<bool(const std::unordered_set<std::string>&, const std::unordered_set<std::string>&)>& restore_frozen) -> bool
{
  if (last_upgrade_net.empty() || !upgrades.contains(last_upgrade_net)) {
    return false;
  }
  exhausted_buffers.insert(upgrades.at(last_upgrade_net).inst_name);
  rollbackSharedClockBuffer(upgrades.at(last_upgrade_net), wrapper, design, layout, cache);
  upgrades.erase(last_upgrade_net);
  last_upgrade_net.clear();
  auto previous = std::exchange(last_shared, {});
  std::unordered_set<std::string> active;
  for (const auto& receipt : edits.gate_resizes) {
    if (previous.contains(receipt.gate)) {
      active.insert(receipt.gate);
    }
  }
  return active.empty() || restore_frozen(active, active);
}

auto RunClockGateTrial(Design& design, ClockLayout& layout, const Design& input, Wrapper& wrapper, ClockPlacementCache* cache,
                       const ClockGateResizeBaseline* baseline, std::span<const std::string> allowed_buffers, FastStaGateBatch& batch,
                       const std::function<bool()>& capture) -> bool
{
  const auto& edits = design.preexisting_clock_edits();
  std::unordered_map<std::string, std::unordered_set<std::string>> tried_masters;
  std::unordered_set<std::string> exhausted_buffers;
  std::unordered_map<std::string, SharedBufferUpgrade> upgrades;
  std::string last_upgrade_net;
  std::unordered_set<std::string> last_shared;
  unsigned round = 0U;
  const std::function<bool(const std::unordered_set<std::string>&, const std::unordered_set<std::string>&)> restore_frozen
      = [&](const std::unordered_set<std::string>& targets, const std::unordered_set<std::string>& shared) {
          return restoreFrozenSources(design, layout, input, wrapper, cache, baseline, batch, edits, targets, shared, upgrades, last_upgrade_net, last_shared,
                                      round);
        };
  const auto restore_remaining_gate_resizes = [&]() -> std::optional<bool> {
    auto remaining_sources = CollectRemainingGateResizeSources(edits);
    if (remaining_sources.empty()) {
      return std::nullopt;
    }
    return restore_frozen(remaining_sources, {});
  };
  const auto rollback_all_upgrades = [&]() {
    for (auto& entry : upgrades) {
      rollbackSharedClockBuffer(entry.second, wrapper, design, layout, cache);
    }
    upgrades.clear();
    last_upgrade_net.clear();
    last_shared.clear();
  };
  while (!capture()) {
    const auto fail = [&](const char* reason) {
      rollback_all_upgrades();
      CTSLOG.info(Loc::current(), "Clock gate trial stopped: reason=", reason);
      return false;
    };
    if (batch.phase != FastStaGateBatch::Phase::kTrial)
      return fail("phase");
    if (!last_upgrade_net.empty() && (batch.reason == "key_mismatch" || batch.reason == "group_missing")) {
      if (rollbackLastUpgrade(design, layout, wrapper, cache, edits, upgrades, exhausted_buffers, last_upgrade_net, last_shared, restore_frozen))
        continue;
      return fail("rollbackLastUpgrade");
    }
    if (batch.failed_clock_pins.empty()) {
      if (rollbackLastUpgrade(design, layout, wrapper, cache, edits, upgrades, exhausted_buffers, last_upgrade_net, last_shared, restore_frozen))
        continue;
      return fail("no clock witness");
    }
    auto witness = collectClockGateTrialWitness(design, batch, edits);
    auto& rejected = witness.rejected;
    auto& shared = witness.shared;
    auto& shared_nets = witness.shared_nets;
    const auto& frozen = rejected.empty() ? shared : rejected;
    if (frozen.empty()) {
      if (rollbackLastUpgrade(design, layout, wrapper, cache, edits, upgrades, exhausted_buffers, last_upgrade_net, last_shared, restore_frozen))
        continue;
      if (!upgrades.empty()) {
        for (auto& entry : upgrades)
          rollbackSharedClockBuffer(entry.second, wrapper, design, layout, cache);
        upgrades.clear();
        last_upgrade_net.clear();
        last_shared.clear();
        continue;
      }
      if (const auto restored = restore_remaining_gate_resizes(); restored.has_value()) {
        if (!*restored)
          return fail("restoreSources");
        continue;
      }
      return fail("no resized supply");
    }
    if (rejected.empty() && !shared_nets.empty()
        && upgradeSharedClockBuffer(design, layout, input, wrapper, cache, shared_nets, allowed_buffers, tried_masters, exhausted_buffers, upgrades,
                                    last_upgrade_net)) {
      last_shared = shared;
      continue;
    }
    if (!restore_frozen(frozen, shared))
      return fail("restoreSources");
  }
  return true;
}

auto VerifyClockCheckpoints(std::unique_ptr<Design>& design, ClockLayout& layout, std::vector<ClockCheckpoint>& history, const std::function<bool()>& verify)
    -> bool
{
  while (!verify()) {
    if (history.empty())
      return false;
    auto last = std::move(history.back());
    history.pop_back();
    CTSLOG.info(Loc::current(), "Clock final rollback: checkpoint=", kCheckpoints.at(last.pass));
    if (last.delta != nullptr) {
      if (design == nullptr)
        return false;
      auto restored = ApplyClockCheckpointDelta(*design, layout, *last.delta);
      if (!restored.has_value())
        return false;
      design = std::move(restored->first);
      layout = std::move(restored->second);
    } else {
      if (last.design == nullptr)
        return false;
      design = std::move(last.design);
      layout = std::move(last.layout);
    }
    if (last.rebuild_clock_dag && !design->get_clock_dag().is_valid() && !design->rebuildClockDAG())
      return false;
  }
  return true;
}

}  // namespace icts::optimization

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
/** @file ClockCheckpointDeltaApply.cc @brief Streaming reverse delta application and pass checkpoint transitions. */
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <variant>
#include <vector>

#include "ClockCheckpointDelta.hh"
#include "ClockCheckpointDeltaInternal.hh"
#include "ClockOptSession.hh"
#include "ClockOptimizer.hh"
#include "data_manager/DataManager.hh"
#include "design/Clock.hh"
#include "design/ClockLayout.hh"
#include "design/Design.hh"
#include "design/Inst.hh"
#include "design/Net.hh"
#include "design/Pin.hh"
#include "routing/legalization/ClockCellPlacement.hh"
#include "utility/Utility.hh"

namespace icts::optimization {
namespace {

using detail::ClockDelta;
using detail::InstSnapshot;
using detail::NetSnapshot;
using detail::PinFullNameView;
using detail::PinSnapshot;
using detail::PreexistingClockEditsDelta;
using detail::PropagationArcSnapshot;
using detail::SequenceDelta;

using InstPinBinding = std::pair<Inst*, std::variant<const Inst*, const std::vector<std::string>*>>;

auto restorePreexistingEdits(const PreexistingClockEdits& after, const PreexistingClockEditsDelta& delta) -> PreexistingClockEdits
{
  PreexistingClockEdits out;
  out.inst_edits = after.inst_edits;
  for (const auto& key : delta.inst_edits_erase)
    out.inst_edits.erase(key);
  for (const auto& [key, edit] : delta.inst_edits_restore)
    out.inst_edits.insert_or_assign(key, edit);
  out.gate_resizes = delta.gate_resizes.has_value() ? *delta.gate_resizes : after.gate_resizes;
  out.absorbed_insts = delta.absorbed_insts.has_value() ? *delta.absorbed_insts : after.absorbed_insts;
  out.absorbed_preexisting_net_names
      = delta.absorbed_preexisting_net_names.has_value() ? *delta.absorbed_preexisting_net_names : after.absorbed_preexisting_net_names;
  out.rewired_preexisting_net_names
      = delta.rewired_preexisting_net_names.has_value() ? *delta.rewired_preexisting_net_names : after.rewired_preexisting_net_names;
  return out;
}

auto replayInsts(const Design& after_design, const SequenceDelta<InstSnapshot>& delta, Design& out, std::vector<InstPinBinding>& pin_bindings) -> bool
{
  const auto after_insts = after_design.get_insts();
  pin_bindings.reserve(delta.before_size);
  for (const auto& op : delta.ops) {
    if (const auto* span = std::get_if<SequenceDelta<InstSnapshot>::CopySpan>(&op); span != nullptr) {
      if (span->after_start + span->count > after_insts.size())
        return false;
      for (std::size_t k = 0; k < span->count; ++k) {
        const auto* src = after_insts[span->after_start + k];
        auto* dst = out.makeInst(src->get_name());
        dst->set_cell_master(src->get_cell_master());
        dst->set_type(src->get_type());
        dst->set_boundary_delay(src->is_boundary_delay());
        dst->set_location(src->get_location());
        dst->set_placement_status(src->get_placement_status());
        dst->set_dont_touch(src->is_dont_touch());
        dst->set_size_only(src->is_size_only());
        dst->set_pin_geometry(src->get_pin_geometry());
        dst->set_orientation(src->get_orientation());
        pin_bindings.emplace_back(dst, src);
      }
      continue;
    }
    const auto& snap = std::get<InstSnapshot>(op);
    auto* dst = out.makeInst(snap.name);
    dst->set_cell_master(snap.cell_master);
    dst->set_type(snap.type);
    dst->set_boundary_delay(snap.boundary_delay);
    dst->set_location(snap.location);
    dst->set_placement_status(snap.placement_status);
    dst->set_dont_touch(snap.dont_touch);
    dst->set_size_only(snap.size_only);
    dst->set_pin_geometry(snap.pin_geometry);
    dst->set_orientation(snap.orientation);
    pin_bindings.emplace_back(dst, &snap.pin_full_names);
  }
  return true;
}

auto replayPinObject(const std::string& name, PinType type, Point<int> location, bool is_io, const std::string* inst_name, Design& out) -> bool
{
  auto* dst = out.makePin(name);
  dst->set_type(type);
  dst->set_location(location);
  dst->set_io(is_io);
  if (inst_name != nullptr) {
    auto* inst = out.findInst(*inst_name);
    if (inst == nullptr)
      return false;
    dst->set_inst(inst);
  }
  return out.indexPin(dst);
}

auto replayPins(const Design& after_design, const SequenceDelta<PinSnapshot>& delta, Design& out) -> bool
{
  const auto after_pins = after_design.get_pins();
  for (const auto& op : delta.ops) {
    if (const auto* span = std::get_if<SequenceDelta<PinSnapshot>::CopySpan>(&op); span != nullptr) {
      if (span->after_start + span->count > after_pins.size())
        return false;
      for (std::size_t k = 0; k < span->count; ++k) {
        const auto* src = after_pins[span->after_start + k];
        const std::string* inst_name = src->get_inst() != nullptr ? &src->get_inst()->get_name() : nullptr;
        if (!replayPinObject(src->get_name(), src->get_type(), src->get_location(), src->is_io(), inst_name, out))
          return false;
      }
      continue;
    }
    const auto& snap = std::get<PinSnapshot>(op);
    const std::string* inst_name = snap.inst_name.has_value() ? &*snap.inst_name : nullptr;
    if (!replayPinObject(snap.name, snap.type, snap.location, snap.is_io, inst_name, out))
      return false;
  }
  return true;
}

auto bindInstPins(const Design& after_design, const std::vector<InstPinBinding>& pin_bindings, Design& out) -> bool
{
  std::string scratch;
  for (const auto& [inst, source] : pin_bindings) {
    std::vector<Pin*> pins;
    if (const auto* after_inst = std::get_if<const Inst*>(&source); after_inst != nullptr) {
      pins.reserve((*after_inst)->get_pins().size());
      for (const auto* src_pin : (*after_inst)->get_pins()) {
        auto* dst_pin = out.findPin(std::string(PinFullNameView(after_design, src_pin, scratch)));
        if (dst_pin == nullptr)
          return false;
        pins.push_back(dst_pin);
      }
    } else {
      const auto* names = std::get<const std::vector<std::string>*>(source);
      pins.reserve(names->size());
      for (const auto& full_name : *names) {
        auto* dst_pin = out.findPin(full_name);
        if (dst_pin == nullptr)
          return false;
        pins.push_back(dst_pin);
      }
    }
    inst->set_pins(std::move(pins));
  }
  return true;
}

auto replayPinsAndBindInsts(const Design& after_design, const SequenceDelta<PinSnapshot>& delta, const std::vector<InstPinBinding>& pin_bindings, Design& out)
    -> bool
{
  return replayPins(after_design, delta, out) && bindInstPins(after_design, pin_bindings, out);
}

auto resolvePinNamesForNet(const std::vector<std::string>& names, Net* dst_net, Design& out, std::vector<Pin*>& dst_pins) -> bool
{
  dst_pins.reserve(names.size());
  for (const auto& full_name : names) {
    auto* pin = out.findPin(full_name);
    if (pin == nullptr)
      return false;
    pin->set_net(dst_net);
    dst_pins.push_back(pin);
  }
  return true;
}

auto resolveAfterPinsForNet(const Design& after_design, const std::vector<Pin*>& src_pins, Net* dst_net, Design& out, std::vector<Pin*>& dst_pins,
                            std::string& scratch) -> bool
{
  dst_pins.reserve(src_pins.size());
  for (const auto* src_pin : src_pins) {
    auto* pin = out.findPin(std::string(PinFullNameView(after_design, src_pin, scratch)));
    if (pin == nullptr)
      return false;
    pin->set_net(dst_net);
    dst_pins.push_back(pin);
  }
  return true;
}

auto replayAfterNet(const Design& after_design, const Net& src, Design& out, std::string& scratch) -> bool
{
  auto* dst = out.makeNet(src.get_name());
  if (src.get_driver() != nullptr) {
    auto* drv = out.findPin(std::string(PinFullNameView(after_design, src.get_driver(), scratch)));
    if (drv == nullptr)
      return false;
    dst->set_driver(drv);
    drv->set_net(dst);
  }
  std::vector<Pin*> loads, ignore_loads;
  if (!resolveAfterPinsForNet(after_design, src.get_loads(), dst, out, loads, scratch)
      || !resolveAfterPinsForNet(after_design, src.get_ignore_loads(), dst, out, ignore_loads, scratch)) {
    return false;
  }
  dst->set_loads(std::move(loads));
  dst->set_ignore_loads(std::move(ignore_loads));
  dst->set_external_pad_terminal_overlap(src.has_external_pad_terminal_overlap());
  return true;
}

auto replayNetSnapshot(const NetSnapshot& snap, Design& out) -> bool
{
  auto* dst = out.makeNet(snap.name);
  if (snap.driver_pin.has_value()) {
    auto* drv = out.findPin(*snap.driver_pin);
    if (drv == nullptr)
      return false;
    dst->set_driver(drv);
    drv->set_net(dst);
  }
  std::vector<Pin*> loads, ignore_loads;
  if (!resolvePinNamesForNet(snap.load_pins, dst, out, loads) || !resolvePinNamesForNet(snap.ignore_load_pins, dst, out, ignore_loads))
    return false;
  dst->set_loads(std::move(loads));
  dst->set_ignore_loads(std::move(ignore_loads));
  dst->set_external_pad_terminal_overlap(snap.external_pad_terminal_overlap);
  return true;
}

auto replayNets(const Design& after_design, const SequenceDelta<NetSnapshot>& delta, const std::vector<std::pair<std::string, std::string>>& detached_pins,
                Design& out) -> bool
{
  const auto after_nets = after_design.get_nets();
  std::string scratch;
  for (const auto& op : delta.ops) {
    if (const auto* span = std::get_if<SequenceDelta<NetSnapshot>::CopySpan>(&op); span != nullptr) {
      if (span->after_start + span->count > after_nets.size())
        return false;
      for (std::size_t k = 0; k < span->count; ++k) {
        if (!replayAfterNet(after_design, *after_nets[span->after_start + k], out, scratch))
          return false;
      }
      continue;
    }
    if (!replayNetSnapshot(std::get<NetSnapshot>(op), out))
      return false;
  }
  for (const auto& [pin_name, net_name] : detached_pins) {
    auto* pin = out.findPin(pin_name);
    auto* net = out.findNet(net_name);
    if (pin == nullptr || net == nullptr)
      return false;
    pin->set_net(net);
  }
  return true;
}

auto replayClockNets(const Clock* after_clock, const SequenceDelta<std::string>& delta, Design& out, Clock& dst) -> bool
{
  for (const auto& op : delta.ops) {
    if (const auto* span = std::get_if<SequenceDelta<std::string>::CopySpan>(&op); span != nullptr) {
      if (after_clock == nullptr || span->after_start + span->count > after_clock->get_nets().size())
        return false;
      for (std::size_t k = 0; k < span->count; ++k) {
        auto* net = out.findNet(after_clock->get_nets()[span->after_start + k]->get_name());
        if (net == nullptr)
          return false;
        dst.add_net(net);
      }
      continue;
    }
    auto* net = out.findNet(std::get<std::string>(op));
    if (net == nullptr)
      return false;
    dst.add_net(net);
  }
  return true;
}

auto addRestoredArc(const PropagationArcSnapshot& snap, Design& out, Clock& dst) -> bool
{
  auto* inst = out.findInst(snap.inst_name);
  auto* in_pin = out.findPin(snap.input_pin);
  auto* out_pin = out.findPin(snap.output_pin);
  if (inst == nullptr || in_pin == nullptr || out_pin == nullptr)
    return false;
  return dst.addPropagationArc({inst, in_pin, out_pin, snap.kind, snap.origin, snap.path_buffer_weight, snap.mode_selected_mux}).ok();
}

auto replayClockArcs(const Design& after_design, const Clock* after_clock, const SequenceDelta<PropagationArcSnapshot>& delta, Design& out, Clock& dst) -> bool
{
  std::string scratch;
  for (const auto& op : delta.ops) {
    if (const auto* span = std::get_if<SequenceDelta<PropagationArcSnapshot>::CopySpan>(&op); span != nullptr) {
      if (after_clock == nullptr || span->after_start + span->count > after_clock->get_propagation_arcs().size())
        return false;
      for (std::size_t k = 0; k < span->count; ++k) {
        const auto& src_arc = after_clock->get_propagation_arcs()[span->after_start + k];
        if (src_arc.inst == nullptr)
          return false;
        const PropagationArcSnapshot snap{
            .inst_name = src_arc.inst->get_name(),
            .input_pin = std::string(PinFullNameView(after_design, src_arc.input_pin, scratch)),
            .output_pin = std::string(PinFullNameView(after_design, src_arc.output_pin, scratch)),
            .kind = src_arc.kind,
            .origin = src_arc.origin,
            .path_buffer_weight = src_arc.path_buffer_weight,
            .mode_selected_mux = src_arc.mode_selected_mux,
        };
        if (!addRestoredArc(snap, out, dst))
          return false;
      }
      continue;
    }
    if (!addRestoredArc(std::get<PropagationArcSnapshot>(op), out, dst))
      return false;
  }
  return true;
}

auto replayClockLoads(const Design& after_design, const Clock* after_clock, const ClockDelta& cd, Design& out, Clock& dst) -> bool
{
  std::vector<Pin*> loads;
  if (cd.loads.has_value()) {
    loads.reserve(cd.loads->size());
    for (const auto& name : *cd.loads) {
      auto* pin = out.findPin(name);
      if (pin == nullptr)
        return false;
      loads.push_back(pin);
    }
    dst.set_loads(std::move(loads));
    return true;
  }
  if (after_clock == nullptr)
    return false;
  std::string scratch;
  loads.reserve(after_clock->get_loads().size());
  for (const auto* src_pin : after_clock->get_loads()) {
    auto* pin = out.findPin(std::string(PinFullNameView(after_design, src_pin, scratch)));
    if (pin == nullptr)
      return false;
    loads.push_back(pin);
  }
  dst.set_loads(std::move(loads));
  return true;
}

auto replayClocks(const Design& after_design, const std::vector<ClockDelta>& clocks, Design& out) -> bool
{
  const auto after_clocks = after_design.get_clocks();
  for (const auto& cd : clocks) {
    const Clock* after_clock = nullptr;
    if (cd.after_clock_index.has_value()) {
      if (*cd.after_clock_index >= after_clocks.size())
        return false;
      after_clock = after_clocks[*cd.after_clock_index];
    }
    auto* dst = out.makeClock(cd.clock_name, cd.clock_net_name);
    dst->set_clock_period_ns(cd.clock_period_ns);
    dst->set_clock_period_source(cd.clock_period_source);
    dst->set_synthesis_region_suffix(cd.synthesis_region_suffix);
    if (cd.clock_source_pin.has_value()) {
      auto* src_pin = out.findPin(*cd.clock_source_pin);
      if (src_pin == nullptr)
        return false;
      dst->set_clock_source(src_pin);
    }
    if (cd.clock_source_net.has_value()) {
      auto* src_net = out.findNet(*cd.clock_source_net);
      if (src_net == nullptr)
        return false;
      dst->set_clock_source_net(src_net);
    }
    if (!replayClockLoads(after_design, after_clock, cd, out, *dst) || !replayClockNets(after_clock, cd.nets, out, *dst)
        || !replayClockArcs(after_design, after_clock, cd.propagation_arcs, out, *dst)) {
      return false;
    }
  }
  return true;
}

template <typename ItemT>
auto replayLayoutSequence(const std::vector<ItemT>* after_items, const SequenceDelta<ItemT>& delta, std::vector<ItemT>& out) -> bool
{
  out.reserve(delta.before_size);
  for (const auto& op : delta.ops) {
    if (const auto* span = std::get_if<typename SequenceDelta<ItemT>::CopySpan>(&op); span != nullptr) {
      if (after_items == nullptr || span->after_start + span->count > after_items->size())
        return false;
      out.insert(out.end(), after_items->begin() + static_cast<std::ptrdiff_t>(span->after_start),
                 after_items->begin() + static_cast<std::ptrdiff_t>(span->after_start + span->count));
    } else {
      out.push_back(std::get<ItemT>(op));
    }
  }
  return true;
}

auto captureBatchProgress(const FastStaGateBatch& batch, std::vector<decltype(FastStaGateBatch::State::retained)>& floors,
                          std::vector<std::uint64_t>& negative_keys) -> void
{
  floors.clear();
  negative_keys.clear();
  // Trials only clear flags on reference negatives. The ordered groups, pages and
  // one-based negative indices stay fixed, so no transient FastSTA pointers are needed.
  for (const auto& [group, state] : batch.groups) {
    floors.push_back(state.retained);
    for (const auto& [high, page] : state.pages)
      for (const auto& [index, slack] : page.negatives)
        negative_keys.push_back(page.keys.at(index - 1U));
  }
}

auto restoreBatchProgress(FastStaGateBatch& batch, const std::vector<decltype(FastStaGateBatch::State::retained)>& floors,
                          const std::vector<std::uint64_t>& negative_keys) -> void
{
  batch.recovered.clear();
  std::size_t floor = 0U, negative = 0U;
  for (auto& [group, state] : batch.groups) {
    state.retained = floors.at(floor++);
    for (auto& [high, page] : state.pages)
      for (const auto& [index, slack] : page.negatives)
        page.keys.at(index - 1U) = negative_keys.at(negative++);
  }
}

}  // namespace

auto ApplyClockCheckpointDelta(const Design& after_design, const ClockLayout& after_layout, const ClockCheckpointDelta& delta)
    -> std::optional<std::pair<std::unique_ptr<Design>, ClockLayout>>
{
  if (detail::ComputeAfterFingerprint(after_design, after_layout) != delta.fingerprint)
    return std::nullopt;
  auto restored = std::make_unique<Design>();
  ClockCheckpointDeltaDesignAccess::restoreMetadata(
      *restored, delta.edit_constraints_resolved, delta.dont_touch_insts.value_or(after_design.dont_touch_insts()),
      delta.size_only_insts.value_or(after_design.size_only_insts()), delta.dont_touch_nets.value_or(after_design.dont_touch_nets()),
      delta.constrained_nets.value_or(after_design.constrained_nets()),
      restorePreexistingEdits(after_design.preexisting_clock_edits(), delta.preexisting_edits));
  ClockCheckpointDeltaDesignAccess::reserveStorage(*restored, delta.insts.before_size, delta.pins.before_size, delta.nets.before_size);
  std::vector<InstPinBinding> pin_bindings;
  if (!replayInsts(after_design, delta.insts, *restored, pin_bindings) || !replayPinsAndBindInsts(after_design, delta.pins, pin_bindings, *restored)
      || !replayNets(after_design, delta.nets, delta.detached_pin_nets, *restored) || !replayClocks(after_design, delta.clocks, *restored)) {
    return std::nullopt;
  }
  ClockLayout restored_layout;
  restored_layout.set_design_dbu_per_um(delta.layout_dbu_per_um);
  restored_layout.markSynthesisComplete(delta.layout_synthesis_complete);
  restored_layout.markInstantiationDone(delta.layout_instantiation_done);
  const auto& after_layout_clocks = after_layout.get_clocks();
  for (const auto& lcd : delta.layout_clocks) {
    const ClockLayoutClock* after_clock = nullptr;
    if (lcd.after_clock_pos.has_value()) {
      if (*lcd.after_clock_pos >= after_layout_clocks.size())
        return std::nullopt;
      after_clock = &after_layout_clocks[*lcd.after_clock_pos];
    }
    auto& out_clock = restored_layout.ensureClock(lcd.clock_name, lcd.clock_net_name, lcd.clock_index);
    if (!replayLayoutSequence(after_clock != nullptr ? &after_clock->nets : nullptr, lcd.nets, out_clock.nets)
        || !replayLayoutSequence(after_clock != nullptr ? &after_clock->insts : nullptr, lcd.insts, out_clock.insts)) {
      return std::nullopt;
    }
  }
  return std::pair{std::move(restored), std::move(restored_layout)};
}

auto ReconstructCheckpointSnapshot(const Design& current_design, const ClockLayout& current_layout, std::span<const ClockCheckpoint> history,
                                   std::size_t target_index) -> std::optional<std::pair<std::unique_ptr<Design>, ClockLayout>>
{
  if (target_index >= history.size())
    return std::nullopt;
  if (history[target_index].design != nullptr) {
    auto cloned = history[target_index].design->clone(history[target_index].rebuild_clock_dag ? Design::ClockGraphClone::kRebuild
                                                                                              : Design::ClockGraphClone::kDeferRebuild);
    return std::pair{std::move(cloned), history[target_index].layout};
  }
  std::unique_ptr<Design> cursor_design;
  ClockLayout cursor_layout;
  const Design* active_design = &current_design;
  const ClockLayout* active_layout = &current_layout;
  for (std::size_t idx = history.size(); idx-- > target_index;) {
    const auto& checkpoint = history[idx];
    if (checkpoint.delta != nullptr) {
      auto restored = ApplyClockCheckpointDelta(*active_design, *active_layout, *checkpoint.delta);
      if (!restored.has_value())
        return std::nullopt;
      cursor_design = std::move(restored->first);
      cursor_layout = std::move(restored->second);
    } else if (checkpoint.design != nullptr) {
      cursor_design = checkpoint.design->clone(Design::ClockGraphClone::kDeferRebuild);
      cursor_layout = checkpoint.layout;
    } else {
      return std::nullopt;
    }
    active_design = cursor_design.get();
    active_layout = &cursor_layout;
  }
  if (cursor_design == nullptr)
    return std::nullopt;
  if (history[target_index].rebuild_clock_dag && !cursor_design->get_clock_dag().is_valid() && !cursor_design->rebuildClockDAG())
    return std::nullopt;
  return std::pair{std::move(cursor_design), std::move(cursor_layout)};
}

auto ClockOptPassState::saveCheckpoint(unsigned pass, std::vector<ClockCheckpoint>& history, std::vector<Progress>& progress) const -> bool
{
  if (!retained || !facts || !allLegal(*retained))
    return false;
  history.emplace_back(pass, retained_design->clone(Design::ClockGraphClone::kDeferRebuild), layout, retained_design->get_clock_dag().is_built());
  auto& saved = progress.emplace_back();
  saved.edits = accepted_edits;
  saved.optimized = clock_optimized;
  saved.balancing = facts->balancing_cells;
  saved.placement = facts->environment.placement;
  saved.gate_checks = gate_checks;
  saved.windows_complete.reserve(retained->size());
  for (const auto& clock : *retained)
    saved.windows_complete.push_back(clock.windows_complete);
  captureBatchProgress(batch, saved.floors, saved.negative_keys);
  return true;
}

auto ClockOptPassState::advanceWithCheckpoint(Checkpoint checkpoint, std::vector<ClockCheckpoint>& history, std::vector<Progress>& progress, bool compact)
    -> EditCounts
{
  const bool saved = saveCheckpoint(static_cast<unsigned>(checkpoint) - 1U, history, progress);
  const auto edits = advance(checkpoint);
  if (saved) {
    if (edits.physical == 0U) {
      history.pop_back();
      progress.pop_back();
    } else if (compact) {
      (void) CompactClockCheckpoint(history.back(), *retained_design, layout);
    }
  }
  return edits;
}

auto ClockOptPassState::runPreCp2WithCheckpoint(std::vector<ClockCheckpoint>& history, std::vector<Progress>& progress,
                                                std::vector<ClockOptKey>& resized_clocks, const std::function<std::optional<OptimizationSummary>()>& resize,
                                                bool cache_pre_resize_paths) -> std::optional<OptimizationSummary>
{
  if (!retained || !facts || !allLegal(*retained) || !retained_design->preexisting_clock_edits().gate_resizes.empty()) {
    if (!history.empty() && history.back().pass == 0U && history.back().delta == nullptr)
      (void) CompactClockCheckpoint(history.back(), *retained_design, layout);
    return std::nullopt;
  }
  // Electrical closure discards its checkpoint when CP1 was already legal.
  const bool has_cp2_checkpoint = !history.empty() && history.back().pass == 0U;
  if (has_cp2_checkpoint && history.back().delta != nullptr) {
    auto unpacked = ApplyClockCheckpointDelta(*retained_design, layout, *history.back().delta);
    if (!unpacked.has_value())
      return makeFailureSummary("unified_opt_pre_cp2_checkpoint_unpack_failed");
    history.back().design = std::move(unpacked->first);
    history.back().layout = std::move(unpacked->second);
    history.back().delta.reset();
  }
  const bool saved_pre_resize = !has_cp2_checkpoint && saveCheckpoint(0U, history, progress);
  if (history.empty() || progress.empty())
    return std::nullopt;
  const std::size_t resized_before = resized_clocks.size();
  const auto prior_resized_before = progress.back().resized_before;
  std::vector<decltype(FastStaGateBatch::State::retained)> pre_resize_floors;
  std::vector<std::uint64_t> pre_resize_negative_keys;
  if (!saved_pre_resize)
    captureBatchProgress(batch, pre_resize_floors, pre_resize_negative_keys);
  // Only gate resizing replaces the path limits used by collect() on rollback.
  if (cache_pre_resize_paths)
    progress.back().pre_resize_paths = copyPathLimitChecksOnly(facts->path_limits);
  progress.back().resized_before = resized_before;
  auto failure = resize();
  if (failure || retained_design->preexisting_clock_edits().gate_resizes.empty()) {
    if (saved_pre_resize) {
      history.pop_back();
      restoreProgress(progress, &resized_clocks);
    } else {
      progress.back().pre_resize_paths.reset();
      progress.back().resized_before = prior_resized_before;
      restoreBatchProgress(batch, pre_resize_floors, pre_resize_negative_keys);
      if (resized_clocks.size() > resized_before)
        resized_clocks.resize(resized_before);
      (void) CompactClockCheckpoint(history.back(), *retained_design, layout);
    }
    return failure;
  }
  (void) CompactClockCheckpoint(history.back(), *retained_design, layout);
  return failure;
}

auto ClockOptPassState::restoreProgress(std::vector<Progress>& progress, std::vector<ClockOptKey>* resized_clocks) -> bool
{
  if (!facts || progress.empty())
    return false;
  auto saved = std::move(progress.back());
  progress.pop_back();
  accepted_edits = saved.edits;
  clock_optimized = std::move(saved.optimized);
  facts->balancing_cells = std::move(saved.balancing);
  facts->environment.placement = std::move(saved.placement);
  gate_checks = std::move(saved.gate_checks);
  restoreBatchProgress(batch, saved.floors, saved.negative_keys);
  if (saved.pre_resize_paths && !shouldPreservePathLimitsOnRestore(facts->path_limits, *saved.pre_resize_paths))
    facts->path_limits = std::move(*saved.pre_resize_paths);
  if (saved.resized_before && resized_clocks != nullptr && retained_design->preexisting_clock_edits().gate_resizes.empty()
      && resized_clocks->size() > *saved.resized_before)
    resized_clocks->resize(*saved.resized_before);
  return true;
}

auto ReleaseTransientOptimizationState(DataManager& manager, std::optional<ClockOptContext>& facts, std::optional<std::vector<ClockEvalState>>& retained,
                                       std::vector<ClockOptPassState::Progress>& progress, ScopedFastStaContext& retained_context,
                                       ScopedFastStaContext* final_routes, ClockPlacementCache* placement_cache) -> void
{
  if (final_routes != nullptr)
    final_routes->reset();
  retained_context.reset();
  manager.getFastSTA().releaseDriverResponseLoadResponses();
  if (facts.has_value()) {
    facts->routing.reset();
    facts->environment.routing = nullptr;
    if (placement_cache != nullptr)
      facts->environment.placement.reset();
    facts->path_limits.clear();
  }
  for (auto& saved : progress) {
    if (placement_cache != nullptr)
      saved.placement.reset();
    if (saved.pre_resize_paths.has_value())
      stripPathLimitWindows(*saved.pre_resize_paths);
  }
  if (placement_cache != nullptr)
    placement_cache->release();
  if (retained.has_value()) {
    for (auto& clock : *retained) {
      std::vector<ClockEvalState::WindowViolation>{}.swap(clock.window_violations);
      std::vector<double>{}.swap(clock.raw_slack);
    }
  }
  (void) Utility::releaseMemory();
}

}  // namespace icts::optimization

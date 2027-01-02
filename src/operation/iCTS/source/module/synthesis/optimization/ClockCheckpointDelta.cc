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
/** @file ClockCheckpointDelta.cc @brief Reverse delta capture and compaction for clock checkpoints. */
#include "ClockCheckpointDelta.hh"

#include <algorithm>
#include <boost/unordered/unordered_flat_map.hpp>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "ClockCheckpointDeltaInternal.hh"
#include "ClockOptimizer.hh"
#include "design/CellPlacement.hh"
#include "design/Clock.hh"
#include "design/ClockLayout.hh"
#include "design/Design.hh"
#include "design/Inst.hh"
#include "design/Net.hh"
#include "design/Pin.hh"

namespace icts::optimization {
namespace detail {

namespace {

constexpr std::uint64_t kHashGoldenRatio = 0x9e3779b97f4a7c15ULL;
constexpr unsigned kHashShiftLeft = 6U;
constexpr unsigned kHashShiftRight = 2U;
constexpr std::uint64_t kFnvOffsetBasis = 14695981039346656037ULL;
constexpr std::uint64_t kFnvPrime = 1099511628211ULL;
constexpr std::uint64_t kOrientPresentFlag = 16U;

auto mixHash(std::uint64_t& hash, std::uint64_t value) -> void
{
  hash ^= value + kHashGoldenRatio + (hash << kHashShiftLeft) + (hash >> kHashShiftRight);
}

auto mixString(std::uint64_t& hash, std::string_view text) -> void
{
  std::uint64_t acc = kFnvOffsetBasis;
  for (const char ch : text) {
    acc ^= static_cast<unsigned char>(ch);
    acc *= kFnvPrime;
  }
  mixHash(hash, acc);
}

auto mixStringSet(std::uint64_t& hash, const std::set<std::string>& items) -> void
{
  mixHash(hash, items.size());
  for (const auto& item : items)
    mixString(hash, item);
}

auto mixSegmentListEndpoints(std::uint64_t& hash, const std::vector<ClockLayoutSegment>& segments) -> void
{
  mixHash(hash, segments.size());
  if (segments.empty())
    return;
  const auto mix_seg = [&](const ClockLayoutSegment& seg) -> void {
    mixHash(hash, static_cast<std::uint64_t>(seg.begin.get_x()));
    mixHash(hash, static_cast<std::uint64_t>(seg.begin.get_y()));
    mixHash(hash, static_cast<std::uint64_t>(seg.end.get_x()));
    mixHash(hash, static_cast<std::uint64_t>(seg.end.get_y()));
  };
  mix_seg(segments.front());
  if (segments.size() > 1U)
    mix_seg(segments.back());
}

auto mixInstsFingerprint(std::uint64_t& hash, const std::vector<Inst*>& insts) -> void
{
  for (const auto* inst : insts) {
    mixString(hash, inst->get_name());
    mixString(hash, inst->get_cell_master());
    mixHash(hash, static_cast<std::uint64_t>(inst->get_type()));
    mixHash(hash, static_cast<std::uint64_t>(inst->get_pin_geometry()));
    mixHash(hash, static_cast<std::uint64_t>(inst->is_boundary_delay()));
    mixHash(hash, static_cast<std::uint64_t>(inst->get_placement_status()));
    mixHash(hash, static_cast<std::uint64_t>(inst->is_dont_touch()));
    mixHash(hash, static_cast<std::uint64_t>(inst->is_size_only()));
    mixHash(hash, static_cast<std::uint64_t>(inst->get_location().get_x()));
    mixHash(hash, static_cast<std::uint64_t>(inst->get_location().get_y()));
    mixHash(hash, static_cast<std::uint64_t>(inst->get_orientation().value_or(CellOrientation::kN))
                      + (inst->get_orientation().has_value() ? kOrientPresentFlag : 0U));
    mixHash(hash, inst->get_pins().size());
  }
}

auto mixPinsAndNetsFingerprint(std::uint64_t& hash, const Design& design, const std::vector<Pin*>& pins, const std::vector<Net*>& nets, std::string& scratch)
    -> void
{
  for (const auto* pin : pins) {
    mixHash(hash, static_cast<std::uint64_t>(pin->get_type()));
    mixHash(hash, static_cast<std::uint64_t>(pin->is_io()));
    mixHash(hash, static_cast<std::uint64_t>(pin->get_location().get_x()));
    mixHash(hash, static_cast<std::uint64_t>(pin->get_location().get_y()));
  }
  for (const auto* net : nets) {
    mixString(hash, net->get_name());
    mixHash(hash, static_cast<std::uint64_t>(net->has_external_pad_terminal_overlap()));
    const auto* driver = net->get_driver();
    mixHash(hash, static_cast<std::uint64_t>(driver != nullptr));
    if (driver != nullptr)
      mixString(hash, PinFullNameView(design, driver, scratch));
    mixHash(hash, net->get_loads().size());
    for (const auto* load : net->get_loads())
      mixString(hash, PinFullNameView(design, load, scratch));
    mixHash(hash, net->get_ignore_loads().size());
    for (const auto* load : net->get_ignore_loads())
      mixString(hash, PinFullNameView(design, load, scratch));
  }
}

auto mixClocksFingerprint(std::uint64_t& hash, const Design& design, const std::vector<Clock*>& clocks, std::string& scratch) -> void
{
  for (const auto* clock : clocks) {
    mixString(hash, clock->get_clock_name());
    const auto& arcs = clock->get_propagation_arcs();
    mixHash(hash, arcs.size());
    for (const auto& arc : arcs) {
      mixHash(hash, static_cast<std::uint64_t>(arc.inst != nullptr));
      if (arc.inst != nullptr)
        mixString(hash, arc.inst->get_name());
      mixString(hash, PinFullNameView(design, arc.input_pin, scratch));
      mixString(hash, PinFullNameView(design, arc.output_pin, scratch));
      mixHash(hash, static_cast<std::uint64_t>(arc.kind));
      mixHash(hash, static_cast<std::uint64_t>(arc.origin));
    }
  }
}

auto mixLayoutFingerprint(AfterFingerprint& fp, const ClockLayout& layout) -> void
{
  for (const auto& clock_layout : layout.get_clocks()) {
    fp.layout_net_count += clock_layout.nets.size();
    fp.layout_inst_count += clock_layout.insts.size();
    mixString(fp.digest, clock_layout.clock_name);
    mixHash(fp.digest, clock_layout.nets.size());
    for (const auto& net : clock_layout.nets) {
      mixString(fp.digest, net.net_name);
      mixSegmentListEndpoints(fp.digest, net.routed_segments);
      mixSegmentListEndpoints(fp.digest, net.flyline_segments);
    }
    mixHash(fp.digest, clock_layout.insts.size());
    for (const auto& inst : clock_layout.insts) {
      mixString(fp.digest, inst.inst_name);
      mixString(fp.digest, inst.cell_master);
      mixHash(fp.digest, static_cast<std::uint64_t>(inst.origin.get_x()));
      mixHash(fp.digest, static_cast<std::uint64_t>(inst.origin.get_y()));
    }
  }
}

}  // namespace

auto PinFullNameView(const Design& design, const Pin* pin, std::string& scratch) -> std::string_view
{
  if (pin == nullptr)
    return {};
  const auto* inst = pin->get_inst();
  if (inst == nullptr)
    return pin->get_name();
  const auto& by_pin = ClockCheckpointDeltaDesignAccess::pinFullNameByPin(design);
  if (const auto it = by_pin.find(pin); it != by_pin.end()) {
    const auto& inst_name = inst->get_name();
    const auto& pin_name = pin->get_name();
    const auto& full = it->second;
    if (full.size() == inst_name.size() + 1U + pin_name.size() && full[inst_name.size()] == '/' && full.starts_with(inst_name) && full.ends_with(pin_name)) {
      return full;
    }
  }
  scratch = Design::getPinFullName(pin);
  return scratch;
}

auto ComputeAfterFingerprint(const Design& design, const ClockLayout& layout) -> AfterFingerprint
{
  const auto insts = design.get_insts();
  const auto pins = design.get_pins();
  const auto nets = design.get_nets();
  const auto clocks = design.get_clocks();
  const auto& edits = design.preexisting_clock_edits();
  AfterFingerprint fp{
      .inst_count = insts.size(),
      .pin_count = pins.size(),
      .net_count = nets.size(),
      .clock_count = clocks.size(),
      .layout_clock_count = layout.get_clocks().size(),
      .layout_net_count = 0U,
      .layout_inst_count = 0U,
      .inst_edit_count = edits.inst_edits.size(),
      .gate_resize_count = edits.gate_resizes.size(),
      .absorbed_inst_count = edits.absorbed_insts.size(),
      .absorbed_net_count = edits.absorbed_preexisting_net_names.size(),
      .rewired_net_count = edits.rewired_preexisting_net_names.size(),
      .digest = kFnvOffsetBasis,
  };
  mixHash(fp.digest, static_cast<std::uint64_t>(design.edit_constraints_resolved()));
  mixStringSet(fp.digest, design.dont_touch_insts());
  mixStringSet(fp.digest, design.size_only_insts());
  mixStringSet(fp.digest, design.dont_touch_nets());
  mixStringSet(fp.digest, design.constrained_nets());
  std::string scratch;
  mixInstsFingerprint(fp.digest, insts);
  mixPinsAndNetsFingerprint(fp.digest, design, pins, nets, scratch);
  mixClocksFingerprint(fp.digest, design, clocks, scratch);
  mixLayoutFingerprint(fp, layout);
  for (const auto& [name, edit] : edits.inst_edits) {
    mixString(fp.digest, name);
    mixString(fp.digest, edit.new_master);
    mixHash(fp.digest, static_cast<std::uint64_t>(edit.new_location.get_x()));
    mixHash(fp.digest, static_cast<std::uint64_t>(edit.new_location.get_y()));
  }
  for (const auto& receipt : edits.gate_resizes) {
    mixString(fp.digest, receipt.gate);
    mixHash(fp.digest, receipt.resized_instances.size());
  }
  return fp;
}

}  // namespace detail

namespace {

using detail::ClockDelta;
using detail::InstSnapshot;
using detail::LayoutClockDelta;
using detail::NetSnapshot;
using detail::PinFullNameView;
using detail::PinSnapshot;
using detail::PreexistingClockEditsDelta;
using detail::PropagationArcSnapshot;
using detail::SequenceDelta;

auto preexistingInstEditEqual(const PreexistingInstEdit& lhs, const PreexistingInstEdit& rhs) -> bool
{
  return lhs.inst_name == rhs.inst_name && lhs.original_master == rhs.original_master && lhs.new_master == rhs.new_master
         && lhs.original_location == rhs.original_location && lhs.new_location == rhs.new_location && lhs.original_orientation == rhs.original_orientation
         && lhs.new_orientation == rhs.new_orientation && lhs.resize_input == rhs.resize_input && lhs.resize_output == rhs.resize_output
         && lhs.resize_pin_bindings == rhs.resize_pin_bindings && lhs.placement_only == rhs.placement_only && lhs.slot_width_dbu == rhs.slot_width_dbu;
}

auto bufferMoveEqual(const ClockGateBufferMove& lhs, const ClockGateBufferMove& rhs) -> bool
{
  return lhs.inst_name == rhs.inst_name && lhs.master == rhs.master && lhs.original_origin == rhs.original_origin && lhs.new_origin == rhs.new_origin
         && lhs.orientation == rhs.orientation && lhs.pin_nets == rhs.pin_nets;
}

auto gateReceiptEqual(const ClockGateResizeReceipt& lhs, const ClockGateResizeReceipt& rhs) -> bool
{
  return lhs.gate == rhs.gate && lhs.resized_instances == rhs.resized_instances && lhs.moved_neighbors == rhs.moved_neighbors
         && std::ranges::equal(lhs.buffer_moves, rhs.buffer_moves, bufferMoveEqual);
}

auto absorbedInstEqual(const AbsorbedPreexistingInst& lhs, const AbsorbedPreexistingInst& rhs) -> bool
{
  return lhs.inst_name == rhs.inst_name && lhs.pin_names == rhs.pin_names;
}

auto layoutSegmentEqual(const ClockLayoutSegment& lhs, const ClockLayoutSegment& rhs) -> bool
{
  return lhs.begin == rhs.begin && lhs.end == rhs.end && lhs.net_role == rhs.net_role && lhs.sink_domain == rhs.sink_domain
         && lhs.synthesis_phase == rhs.synthesis_phase && lhs.clock_index == rhs.clock_index && lhs.topology_depth == rhs.topology_depth
         && lhs.topology_level == rhs.topology_level && lhs.routed == rhs.routed && lhs.degraded == rhs.degraded;
}

auto layoutNetEqual(const ClockLayoutNet& lhs, const ClockLayoutNet& rhs) -> bool
{
  return lhs.clock_name == rhs.clock_name && lhs.net_name == rhs.net_name && lhs.role == rhs.role && lhs.sink_domain == rhs.sink_domain
         && lhs.synthesis_phase == rhs.synthesis_phase && lhs.clock_index == rhs.clock_index && lhs.selected_depth == rhs.selected_depth
         && lhs.topology_level == rhs.topology_level && lhs.topology_level_count == rhs.topology_level_count
         && std::ranges::equal(lhs.routed_segments, rhs.routed_segments, layoutSegmentEqual)
         && std::ranges::equal(lhs.flyline_segments, rhs.flyline_segments, layoutSegmentEqual);
}

auto layoutInstEqual(const ClockLayoutInst& lhs, const ClockLayoutInst& rhs) -> bool
{
  return lhs.clock_name == rhs.clock_name && lhs.inst_name == rhs.inst_name && lhs.cell_master == rhs.cell_master && lhs.origin == rhs.origin
         && lhs.width_dbu == rhs.width_dbu && lhs.height_dbu == rhs.height_dbu && lhs.role == rhs.role && lhs.sink_domain == rhs.sink_domain
         && lhs.synthesis_phase == rhs.synthesis_phase && lhs.clock_index == rhs.clock_index && lhs.topology_depth == rhs.topology_depth
         && lhs.topology_level == rhs.topology_level;
}

auto capturePreexistingEditsDelta(const PreexistingClockEdits& before, const PreexistingClockEdits& after) -> PreexistingClockEditsDelta
{
  PreexistingClockEditsDelta out;
  auto b_it = before.inst_edits.begin();
  auto a_it = after.inst_edits.begin();
  while (b_it != before.inst_edits.end() || a_it != after.inst_edits.end()) {
    if (a_it == after.inst_edits.end() || (b_it != before.inst_edits.end() && b_it->first < a_it->first)) {
      out.inst_edits_restore.emplace_back(b_it->first, b_it->second);
      ++b_it;
    } else if (b_it == before.inst_edits.end() || a_it->first < b_it->first) {
      out.inst_edits_erase.push_back(a_it->first);
      ++a_it;
    } else {
      if (!preexistingInstEditEqual(b_it->second, a_it->second))
        out.inst_edits_restore.emplace_back(b_it->first, b_it->second);
      ++b_it;
      ++a_it;
    }
  }
  if (!std::ranges::equal(before.gate_resizes, after.gate_resizes, gateReceiptEqual))
    out.gate_resizes = before.gate_resizes;
  const bool absorbed_same = before.absorbed_insts.size() == after.absorbed_insts.size()
                             && std::ranges::equal(before.absorbed_insts, after.absorbed_insts, [](const auto& lhs, const auto& rhs) -> bool {
                                  return lhs.first == rhs.first && absorbedInstEqual(lhs.second, rhs.second);
                                });
  if (!absorbed_same)
    out.absorbed_insts = before.absorbed_insts;
  if (before.absorbed_preexisting_net_names != after.absorbed_preexisting_net_names)
    out.absorbed_preexisting_net_names = before.absorbed_preexisting_net_names;
  if (before.rewired_preexisting_net_names != after.rewired_preexisting_net_names)
    out.rewired_preexisting_net_names = before.rewired_preexisting_net_names;
  return out;
}

auto instMatches(const Design& before_design, const Inst& before_inst, const Design& after_design, const Inst& after_inst, std::string& b_buf,
                 std::string& a_buf) -> bool
{
  if (before_inst.get_cell_master() != after_inst.get_cell_master() || before_inst.get_type() != after_inst.get_type()
      || before_inst.get_location() != after_inst.get_location() || before_inst.get_pin_geometry() != after_inst.get_pin_geometry()
      || before_inst.get_orientation() != after_inst.get_orientation() || before_inst.is_boundary_delay() != after_inst.is_boundary_delay()
      || before_inst.get_placement_status() != after_inst.get_placement_status() || before_inst.is_dont_touch() != after_inst.is_dont_touch()
      || before_inst.is_size_only() != after_inst.is_size_only()) {
    return false;
  }
  const auto& b_pins = before_inst.get_pins();
  const auto& a_pins = after_inst.get_pins();
  if (b_pins.size() != a_pins.size())
    return false;
  for (std::size_t i = 0; i < b_pins.size(); ++i) {
    if (PinFullNameView(before_design, b_pins[i], b_buf) != PinFullNameView(after_design, a_pins[i], a_buf))
      return false;
  }
  return true;
}

auto captureInstsDelta(const Design& before_design, const Design& after_design) -> SequenceDelta<InstSnapshot>
{
  const auto before_insts = before_design.get_insts();
  const auto after_insts = after_design.get_insts();
  boost::unordered_flat_map<std::string_view, std::size_t> after_by_name;
  after_by_name.reserve(after_insts.size());
  for (std::size_t i = 0; i < after_insts.size(); ++i)
    after_by_name.try_emplace(after_insts[i]->get_name(), i);
  SequenceDelta<InstSnapshot> delta;
  delta.before_size = before_insts.size();
  std::string b_buf, a_buf;
  for (const auto* inst : before_insts) {
    if (const auto it = after_by_name.find(inst->get_name());
        it != after_by_name.end() && instMatches(before_design, *inst, after_design, *after_insts[it->second], b_buf, a_buf)) {
      delta.appendCopy(it->second);
      continue;
    }
    InstSnapshot snap{
        .name = inst->get_name(),
        .cell_master = inst->get_cell_master(),
        .type = inst->get_type(),
        .location = inst->get_location(),
        .pin_geometry = inst->get_pin_geometry(),
        .orientation = inst->get_orientation(),
        .boundary_delay = inst->is_boundary_delay(),
        .placement_status = inst->get_placement_status(),
        .dont_touch = inst->is_dont_touch(),
        .size_only = inst->is_size_only(),
        .pin_full_names = {},
    };
    snap.pin_full_names.reserve(inst->get_pins().size());
    for (const auto* pin : inst->get_pins())
      snap.pin_full_names.emplace_back(PinFullNameView(before_design, pin, b_buf));
    delta.ops.emplace_back(std::move(snap));
  }
  return delta;
}

auto capturePinsDelta(const Design& before_design, const Design& after_design, std::vector<std::pair<std::string, std::string>>& detached_pin_nets)
    -> SequenceDelta<PinSnapshot>
{
  const auto before_pins = before_design.get_pins();
  const auto after_pins = after_design.get_pins();
  std::deque<std::string> after_fallback_names;
  boost::unordered_flat_map<std::string_view, std::size_t> after_by_name;
  after_by_name.reserve(after_pins.size());
  std::string scratch;
  for (std::size_t i = 0; i < after_pins.size(); ++i) {
    scratch.clear();
    const auto view = PinFullNameView(after_design, after_pins[i], scratch);
    if (!scratch.empty()) {
      after_fallback_names.push_back(std::move(scratch));
      after_by_name.try_emplace(after_fallback_names.back(), i);
    } else {
      after_by_name.try_emplace(view, i);
    }
  }
  SequenceDelta<PinSnapshot> delta;
  delta.before_size = before_pins.size();
  std::string b_buf;
  for (const auto* pin : before_pins) {
    if (const auto* net = pin->get_net(); net != nullptr && net->get_driver() != pin && std::ranges::find(net->get_loads(), pin) == net->get_loads().end()
                                          && std::ranges::find(net->get_ignore_loads(), pin) == net->get_ignore_loads().end()) {
      detached_pin_nets.emplace_back(std::string(PinFullNameView(before_design, pin, b_buf)), net->get_name());
    }
    const auto full_name = PinFullNameView(before_design, pin, b_buf);
    if (const auto it = after_by_name.find(full_name); it != after_by_name.end()) {
      const auto* after_pin = after_pins[it->second];
      const bool same_inst = (pin->get_inst() == nullptr) == (after_pin->get_inst() == nullptr)
                             && (pin->get_inst() == nullptr || pin->get_inst()->get_name() == after_pin->get_inst()->get_name());
      if (same_inst && pin->get_name() == after_pin->get_name() && pin->get_type() == after_pin->get_type() && pin->get_location() == after_pin->get_location()
          && pin->is_io() == after_pin->is_io()) {
        delta.appendCopy(it->second);
        continue;
      }
    }
    delta.ops.emplace_back(PinSnapshot{
        .name = pin->get_name(),
        .type = pin->get_type(),
        .location = pin->get_location(),
        .inst_name = pin->get_inst() != nullptr ? std::optional<std::string>(pin->get_inst()->get_name()) : std::nullopt,
        .is_io = pin->is_io(),
    });
  }
  return delta;
}

auto pinListMatches(const Design& before_design, const std::vector<Pin*>& before_pins, const Design& after_design, const std::vector<Pin*>& after_pins,
                    std::string& b_buf, std::string& a_buf) -> bool
{
  if (before_pins.size() != after_pins.size())
    return false;
  for (std::size_t i = 0; i < before_pins.size(); ++i) {
    if (PinFullNameView(before_design, before_pins[i], b_buf) != PinFullNameView(after_design, after_pins[i], a_buf))
      return false;
  }
  return true;
}

auto captureNetsDelta(const Design& before_design, const Design& after_design) -> SequenceDelta<NetSnapshot>
{
  const auto before_nets = before_design.get_nets();
  const auto after_nets = after_design.get_nets();
  boost::unordered_flat_map<std::string_view, std::size_t> after_by_name;
  after_by_name.reserve(after_nets.size());
  for (std::size_t i = 0; i < after_nets.size(); ++i)
    after_by_name.try_emplace(after_nets[i]->get_name(), i);
  SequenceDelta<NetSnapshot> delta;
  delta.before_size = before_nets.size();
  std::string b_buf, a_buf;
  for (const auto* net : before_nets) {
    if (const auto it = after_by_name.find(net->get_name()); it != after_by_name.end()) {
      const auto* after_net = after_nets[it->second];
      const bool same_driver
          = (net->get_driver() == nullptr) == (after_net->get_driver() == nullptr)
            && (net->get_driver() == nullptr
                || PinFullNameView(before_design, net->get_driver(), b_buf) == PinFullNameView(after_design, after_net->get_driver(), a_buf));
      if (same_driver && net->has_external_pad_terminal_overlap() == after_net->has_external_pad_terminal_overlap()
          && pinListMatches(before_design, net->get_loads(), after_design, after_net->get_loads(), b_buf, a_buf)
          && pinListMatches(before_design, net->get_ignore_loads(), after_design, after_net->get_ignore_loads(), b_buf, a_buf)) {
        delta.appendCopy(it->second);
        continue;
      }
    }
    NetSnapshot snap{
        .name = net->get_name(),
        .driver_pin = std::nullopt,
        .load_pins = {},
        .ignore_load_pins = {},
        .external_pad_terminal_overlap = net->has_external_pad_terminal_overlap(),
    };
    if (net->get_driver() != nullptr)
      snap.driver_pin = std::string(PinFullNameView(before_design, net->get_driver(), b_buf));
    snap.load_pins.reserve(net->get_loads().size());
    for (const auto* load : net->get_loads())
      snap.load_pins.emplace_back(PinFullNameView(before_design, load, b_buf));
    snap.ignore_load_pins.reserve(net->get_ignore_loads().size());
    for (const auto* load : net->get_ignore_loads())
      snap.ignore_load_pins.emplace_back(PinFullNameView(before_design, load, b_buf));
    delta.ops.emplace_back(std::move(snap));
  }
  return delta;
}

auto arcMatches(const Design& before_design, const ClockPropagationArc& before_arc, const Design& after_design, const ClockPropagationArc& after_arc,
                std::string& b_buf, std::string& a_buf) -> bool
{
  return before_arc.inst != nullptr && after_arc.inst != nullptr && before_arc.inst->get_name() == after_arc.inst->get_name()
         && PinFullNameView(before_design, before_arc.input_pin, b_buf) == PinFullNameView(after_design, after_arc.input_pin, a_buf)
         && PinFullNameView(before_design, before_arc.output_pin, b_buf) == PinFullNameView(after_design, after_arc.output_pin, a_buf)
         && before_arc.kind == after_arc.kind && before_arc.origin == after_arc.origin && before_arc.path_buffer_weight == after_arc.path_buffer_weight
         && before_arc.mode_selected_mux == after_arc.mode_selected_mux;
}

auto captureClockNetsDelta(const Clock& before_clock, const Clock* after_clock) -> SequenceDelta<std::string>
{
  boost::unordered_flat_map<std::string_view, std::size_t> after_nets;
  if (after_clock != nullptr) {
    after_nets.reserve(after_clock->get_nets().size());
    for (std::size_t i = 0; i < after_clock->get_nets().size(); ++i)
      after_nets.try_emplace(after_clock->get_nets()[i]->get_name(), i);
  }
  SequenceDelta<std::string> delta;
  delta.before_size = before_clock.get_nets().size();
  for (const auto* net : before_clock.get_nets()) {
    if (const auto it = after_nets.find(net->get_name()); it != after_nets.end())
      delta.appendCopy(it->second);
    else
      delta.ops.emplace_back(net->get_name());
  }
  return delta;
}

auto captureClockArcsDelta(const Design& before_design, const Clock& before_clock, const Design& after_design, const Clock* after_clock)
    -> SequenceDelta<PropagationArcSnapshot>
{
  boost::unordered_flat_map<std::string_view, std::size_t> after_arcs;
  if (after_clock != nullptr) {
    after_arcs.reserve(after_clock->get_propagation_arcs().size());
    for (std::size_t i = 0; i < after_clock->get_propagation_arcs().size(); ++i) {
      if (after_clock->get_propagation_arcs()[i].inst != nullptr)
        after_arcs.try_emplace(after_clock->get_propagation_arcs()[i].inst->get_name(), i);
    }
  }
  SequenceDelta<PropagationArcSnapshot> delta;
  delta.before_size = before_clock.get_propagation_arcs().size();
  std::string b_buf, a_buf;
  for (const auto& arc : before_clock.get_propagation_arcs()) {
    if (after_clock != nullptr && arc.inst != nullptr) {
      if (const auto it = after_arcs.find(arc.inst->get_name());
          it != after_arcs.end() && arcMatches(before_design, arc, after_design, after_clock->get_propagation_arcs()[it->second], b_buf, a_buf)) {
        delta.appendCopy(it->second);
        continue;
      }
    }
    delta.ops.emplace_back(PropagationArcSnapshot{
        .inst_name = arc.inst != nullptr ? arc.inst->get_name() : std::string{},
        .input_pin = std::string(PinFullNameView(before_design, arc.input_pin, b_buf)),
        .output_pin = std::string(PinFullNameView(before_design, arc.output_pin, b_buf)),
        .kind = arc.kind,
        .origin = arc.origin,
        .path_buffer_weight = arc.path_buffer_weight,
        .mode_selected_mux = arc.mode_selected_mux,
    });
  }
  return delta;
}

auto findMatchingAfterClock(const std::vector<Clock*>& after_clocks, const ClockDelta& cd) -> std::pair<std::optional<std::size_t>, const Clock*>
{
  for (std::size_t i = 0; i < after_clocks.size(); ++i) {
    if (after_clocks[i]->get_clock_name() == cd.clock_name && after_clocks[i]->get_clock_net_name() == cd.clock_net_name)
      return {i, after_clocks[i]};
  }
  return {std::nullopt, nullptr};
}

auto captureClocksDelta(const Design& before_design, const Design& after_design) -> std::vector<ClockDelta>
{
  const auto before_clocks = before_design.get_clocks();
  const auto after_clocks = after_design.get_clocks();
  std::vector<ClockDelta> out;
  out.reserve(before_clocks.size());
  std::string b_buf, a_buf;
  for (const auto* clock : before_clocks) {
    ClockDelta cd{
        .clock_name = clock->get_clock_name(),
        .clock_net_name = clock->get_clock_net_name(),
        .clock_period_ns = clock->get_clock_period_ns(),
        .clock_period_source = clock->get_clock_period_source(),
        .synthesis_region_suffix = clock->get_synthesis_region_suffix(),
        .clock_source_pin = std::nullopt,
        .clock_source_net = std::nullopt,
        .after_clock_index = std::nullopt,
        .loads = std::nullopt,
        .nets = {},
        .propagation_arcs = {},
    };
    if (clock->get_clock_source() != nullptr)
      cd.clock_source_pin = std::string(PinFullNameView(before_design, clock->get_clock_source(), b_buf));
    if (clock->get_clock_source_net() != nullptr)
      cd.clock_source_net = clock->get_clock_source_net()->get_name();
    const auto [after_idx, after_clock] = findMatchingAfterClock(after_clocks, cd);
    cd.after_clock_index = after_idx;
    if (after_clock == nullptr || !pinListMatches(before_design, clock->get_loads(), after_design, after_clock->get_loads(), b_buf, a_buf)) {
      std::vector<std::string> loads;
      loads.reserve(clock->get_loads().size());
      for (const auto* load : clock->get_loads())
        loads.emplace_back(PinFullNameView(before_design, load, b_buf));
      cd.loads = std::move(loads);
    }
    cd.nets = captureClockNetsDelta(*clock, after_clock);
    cd.propagation_arcs = captureClockArcsDelta(before_design, *clock, after_design, after_clock);
    out.push_back(std::move(cd));
  }
  return out;
}

auto captureLayoutNetsDelta(const ClockLayoutClock& before_clock, const ClockLayoutClock* after_clock) -> SequenceDelta<ClockLayoutNet>
{
  boost::unordered_flat_map<std::string_view, std::size_t> after_nets;
  if (after_clock != nullptr) {
    after_nets.reserve(after_clock->nets.size());
    for (std::size_t i = 0; i < after_clock->nets.size(); ++i)
      after_nets.try_emplace(after_clock->nets[i].net_name, i);
  }
  SequenceDelta<ClockLayoutNet> delta;
  delta.before_size = before_clock.nets.size();
  for (const auto& net : before_clock.nets) {
    if (after_clock != nullptr) {
      if (const auto it = after_nets.find(net.net_name); it != after_nets.end() && layoutNetEqual(net, after_clock->nets[it->second])) {
        delta.appendCopy(it->second);
        continue;
      }
    }
    delta.ops.emplace_back(net);
  }
  return delta;
}

auto captureLayoutInstsDelta(const ClockLayoutClock& before_clock, const ClockLayoutClock* after_clock) -> SequenceDelta<ClockLayoutInst>
{
  boost::unordered_flat_map<std::pair<std::string_view, std::size_t>, std::size_t> after_insts;
  if (after_clock != nullptr) {
    boost::unordered_flat_map<std::string_view, std::size_t> seen_after;
    seen_after.reserve(after_clock->insts.size());
    after_insts.reserve(after_clock->insts.size());
    for (std::size_t i = 0; i < after_clock->insts.size(); ++i) {
      const auto occ = seen_after[after_clock->insts[i].inst_name]++;
      after_insts.try_emplace(std::pair{std::string_view(after_clock->insts[i].inst_name), occ}, i);
    }
  }
  SequenceDelta<ClockLayoutInst> delta;
  delta.before_size = before_clock.insts.size();
  boost::unordered_flat_map<std::string_view, std::size_t> seen_before;
  seen_before.reserve(before_clock.insts.size());
  for (const auto& inst : before_clock.insts) {
    const auto occ = seen_before[inst.inst_name]++;
    if (after_clock != nullptr) {
      if (const auto it = after_insts.find(std::pair{std::string_view(inst.inst_name), occ});
          it != after_insts.end() && layoutInstEqual(inst, after_clock->insts[it->second])) {
        delta.appendCopy(it->second);
        continue;
      }
    }
    delta.ops.emplace_back(inst);
  }
  return delta;
}

auto captureLayoutClocksDelta(const ClockLayout& before_layout, const ClockLayout& after_layout) -> std::vector<LayoutClockDelta>
{
  const auto& before_clocks = before_layout.get_clocks();
  const auto& after_clocks = after_layout.get_clocks();
  std::vector<LayoutClockDelta> out;
  out.reserve(before_clocks.size());
  for (const auto& before_clock : before_clocks) {
    LayoutClockDelta lcd{
        .clock_name = before_clock.clock_name,
        .clock_net_name = before_clock.clock_net_name,
        .clock_index = before_clock.clock_index,
        .after_clock_pos = std::nullopt,
        .nets = {},
        .insts = {},
    };
    const ClockLayoutClock* after_clock = nullptr;
    for (std::size_t i = 0; i < after_clocks.size(); ++i) {
      if (after_clocks[i].clock_index == before_clock.clock_index) {
        lcd.after_clock_pos = i;
        after_clock = &after_clocks[i];
        break;
      }
    }
    lcd.nets = captureLayoutNetsDelta(before_clock, after_clock);
    lcd.insts = captureLayoutInstsDelta(before_clock, after_clock);
    out.push_back(std::move(lcd));
  }
  return out;
}

}  // namespace

ClockCheckpoint::ClockCheckpoint(unsigned pass_in, std::unique_ptr<Design> design_in, ClockLayout layout_in, bool rebuild_clock_dag_in)
    : pass(pass_in), design(std::move(design_in)), layout(std::move(layout_in)), rebuild_clock_dag(rebuild_clock_dag_in)
{
}

auto CaptureClockCheckpointDelta(const Design& before_design, const ClockLayout& before_layout, const Design& after_design, const ClockLayout& after_layout)
    -> std::shared_ptr<const ClockCheckpointDelta>
{
  auto delta = std::make_shared<ClockCheckpointDelta>();
  delta->fingerprint = detail::ComputeAfterFingerprint(after_design, after_layout);
  delta->edit_constraints_resolved = before_design.edit_constraints_resolved();
  if (before_design.dont_touch_insts() != after_design.dont_touch_insts())
    delta->dont_touch_insts = before_design.dont_touch_insts();
  if (before_design.size_only_insts() != after_design.size_only_insts())
    delta->size_only_insts = before_design.size_only_insts();
  if (before_design.dont_touch_nets() != after_design.dont_touch_nets())
    delta->dont_touch_nets = before_design.dont_touch_nets();
  if (before_design.constrained_nets() != after_design.constrained_nets())
    delta->constrained_nets = before_design.constrained_nets();
  delta->preexisting_edits = capturePreexistingEditsDelta(before_design.preexisting_clock_edits(), after_design.preexisting_clock_edits());
  delta->insts = captureInstsDelta(before_design, after_design);
  delta->pins = capturePinsDelta(before_design, after_design, delta->detached_pin_nets);
  delta->nets = captureNetsDelta(before_design, after_design);
  delta->clocks = captureClocksDelta(before_design, after_design);
  delta->layout_dbu_per_um = before_layout.get_design_dbu_per_um();
  delta->layout_synthesis_complete = before_layout.isSynthesisComplete();
  delta->layout_instantiation_done = before_layout.isInstantiationDone();
  delta->layout_clocks = captureLayoutClocksDelta(before_layout, after_layout);
  return delta;
}

auto CompactClockCheckpoint(ClockCheckpoint& checkpoint, const Design& after_design, const ClockLayout& after_layout) -> bool
{
  if (checkpoint.delta != nullptr)
    return true;
  if (checkpoint.design == nullptr)
    return false;
  auto delta = CaptureClockCheckpointDelta(*checkpoint.design, checkpoint.layout, after_design, after_layout);
  if (delta == nullptr)
    return false;
  checkpoint.delta = std::move(delta);
  checkpoint.design.reset();
  checkpoint.layout.reset();
  std::vector<ClockLayoutClock>{}.swap(checkpoint.layout.get_clocks());
  return true;
}

}  // namespace icts::optimization

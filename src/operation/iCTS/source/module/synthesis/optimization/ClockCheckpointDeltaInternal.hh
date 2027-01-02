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
/** @file ClockCheckpointDeltaInternal.hh @brief Internal structures shared by checkpoint delta capture and apply. */
#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

#include "ClockCheckpointDelta.hh"
#include "design/CellPlacement.hh"
#include "design/Clock.hh"
#include "design/ClockLayout.hh"
#include "design/Design.hh"
#include "design/Inst.hh"
#include "design/Pin.hh"
#include "geometry/Point.hh"

namespace icts::optimization {

struct ClockCheckpointDeltaDesignAccess
{
  static auto pinFullNameByPin(const Design& design) -> const std::unordered_map<const Pin*, std::string>& { return design._pin_full_name_by_pin; }

  static auto restoreMetadata(Design& design, bool edit_constraints_resolved, std::set<std::string> dont_touch_insts, std::set<std::string> size_only_insts,
                              std::set<std::string> dont_touch_nets, std::set<std::string> constrained_nets, PreexistingClockEdits preexisting_edits) -> void
  {
    design._edit_constraints_resolved = edit_constraints_resolved;
    design._dont_touch_insts = std::move(dont_touch_insts);
    design._size_only_insts = std::move(size_only_insts);
    design._dont_touch_nets = std::move(dont_touch_nets);
    design._constrained_nets = std::move(constrained_nets);
    design._preexisting_clock_edits = std::move(preexisting_edits);
  }

  static auto reserveStorage(Design& design, std::size_t inst_count, std::size_t pin_count, std::size_t net_count) -> void
  {
    design._insts.reserve(inst_count);
    design._pins.reserve(pin_count);
    design._nets.reserve(net_count);
    design._inst_by_name.reserve(inst_count);
    design._inst_name_by_inst.reserve(inst_count);
    design._pin_by_full_name.reserve(pin_count);
    design._pin_full_name_by_pin.reserve(pin_count);
    design._net_by_name.reserve(net_count);
    design._net_name_by_net.reserve(net_count);
  }
};

namespace detail {

template <typename SnapshotT>
struct SequenceDelta
{
  struct CopySpan
  {
    std::size_t after_start = 0U;
    std::size_t count = 0U;
  };

  std::vector<std::variant<CopySpan, SnapshotT>> ops;
  std::size_t before_size = 0U;

  auto appendCopy(std::size_t after_index) -> void
  {
    if (!ops.empty()) {
      if (auto* span = std::get_if<CopySpan>(&ops.back()); span != nullptr && span->after_start + span->count == after_index) {
        ++span->count;
        return;
      }
    }
    ops.push_back(CopySpan{after_index, 1U});
  }
};

struct AfterFingerprint
{
  std::size_t inst_count = 0U;
  std::size_t pin_count = 0U;
  std::size_t net_count = 0U;
  std::size_t clock_count = 0U;
  std::size_t layout_clock_count = 0U;
  std::size_t layout_net_count = 0U;
  std::size_t layout_inst_count = 0U;
  std::size_t inst_edit_count = 0U;
  std::size_t gate_resize_count = 0U;
  std::size_t absorbed_inst_count = 0U;
  std::size_t absorbed_net_count = 0U;
  std::size_t rewired_net_count = 0U;
  std::uint64_t digest = 0U;

  auto operator==(const AfterFingerprint&) const -> bool = default;
};

struct InstSnapshot
{
  std::string name;
  std::string cell_master;
  InstType type = InstType::kUnknown;
  Point<int> location{-1, -1};
  InstPinGeometry pin_geometry = InstPinGeometry::kStored;
  std::optional<CellOrientation> orientation;
  bool boundary_delay = false;
  PlacementStatus placement_status = PlacementStatus::kUnknown;
  bool dont_touch = false;
  bool size_only = false;
  std::vector<std::string> pin_full_names;
};

struct PinSnapshot
{
  std::string name;
  PinType type = PinType::kOther;
  Point<int> location{-1, -1};
  std::optional<std::string> inst_name;
  bool is_io = false;
};

struct NetSnapshot
{
  std::string name;
  std::optional<std::string> driver_pin;
  std::vector<std::string> load_pins;
  std::vector<std::string> ignore_load_pins;
  bool external_pad_terminal_overlap = false;
};

struct PropagationArcSnapshot
{
  std::string inst_name;
  std::string input_pin;
  std::string output_pin;
  ClockPropagationKind kind = ClockPropagationKind::kBuffer;
  ClockPropagationOrigin origin = ClockPropagationOrigin::kSynthesized;
  int32_t path_buffer_weight = 1;
  bool mode_selected_mux = false;
};

struct ClockDelta
{
  std::string clock_name;
  std::string clock_net_name;
  double clock_period_ns = 0.0;
  std::string clock_period_source;
  std::string synthesis_region_suffix;
  std::optional<std::string> clock_source_pin;
  std::optional<std::string> clock_source_net;
  std::optional<std::size_t> after_clock_index;
  std::optional<std::vector<std::string>> loads;
  SequenceDelta<std::string> nets;
  SequenceDelta<PropagationArcSnapshot> propagation_arcs;
};

struct LayoutClockDelta
{
  std::string clock_name;
  std::string clock_net_name;
  std::size_t clock_index = 0U;
  std::optional<std::size_t> after_clock_pos;
  SequenceDelta<ClockLayoutNet> nets;
  SequenceDelta<ClockLayoutInst> insts;
};

struct PreexistingClockEditsDelta
{
  std::vector<std::string> inst_edits_erase;
  std::vector<std::pair<std::string, PreexistingInstEdit>> inst_edits_restore;
  std::optional<std::vector<ClockGateResizeReceipt>> gate_resizes;
  std::optional<std::map<std::string, AbsorbedPreexistingInst>> absorbed_insts;
  std::optional<std::set<std::string>> absorbed_preexisting_net_names;
  std::optional<std::set<std::string>> rewired_preexisting_net_names;
};

auto PinFullNameView(const Design& design, const Pin* pin, std::string& scratch) -> std::string_view;
auto ComputeAfterFingerprint(const Design& design, const ClockLayout& layout) -> AfterFingerprint;

}  // namespace detail

struct ClockCheckpointDelta
{
  detail::AfterFingerprint fingerprint;
  bool edit_constraints_resolved = false;
  std::optional<std::set<std::string>> dont_touch_insts;
  std::optional<std::set<std::string>> size_only_insts;
  std::optional<std::set<std::string>> dont_touch_nets;
  std::optional<std::set<std::string>> constrained_nets;
  detail::PreexistingClockEditsDelta preexisting_edits;
  detail::SequenceDelta<detail::InstSnapshot> insts;
  detail::SequenceDelta<detail::PinSnapshot> pins;
  std::vector<std::pair<std::string, std::string>> detached_pin_nets;
  detail::SequenceDelta<detail::NetSnapshot> nets;
  std::vector<detail::ClockDelta> clocks;
  int32_t layout_dbu_per_um = 1;
  bool layout_synthesis_complete = false;
  bool layout_instantiation_done = false;
  std::vector<detail::LayoutClockDelta> layout_clocks;
};

}  // namespace icts::optimization

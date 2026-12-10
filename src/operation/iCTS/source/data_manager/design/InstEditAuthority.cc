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
/**
 * @file InstEditAuthority.cc
 * @brief The whitelist that decides whether an existing clock-path instance may be edited
 */

#include "InstEditAuthority.hh"

#include "Clock.hh"
#include "Pin.hh"

namespace icts {

namespace {

auto deny(InstEditReason reason) -> InstEditDecision
{
  return InstEditDecision{.allowed = false, .reason = reason};
}

// Placement authority: a cell the DEF fixed, or a cover cell, is not the clock tree's to move. A
// status that was never resolved denies too, because "unknown" is not "free".
auto placement_editable(const Inst& inst) -> std::optional<InstEditReason>
{
  switch (inst.get_placement_status()) {
    case PlacementStatus::kFixed:
      return InstEditReason::kForbiddenPlacementFixed;
    case PlacementStatus::kCover:
      return InstEditReason::kForbiddenPlacementCover;
    case PlacementStatus::kPlaced:
    case PlacementStatus::kUnplaced:
      return std::nullopt;
    case PlacementStatus::kUnknown:
      return InstEditReason::kForbiddenPlacementUnknown;
  }
  return InstEditReason::kForbiddenPlacementUnknown;
}

// Only pass-through cells and function-preserving mux edits are eligible.
auto type_editable(const Inst& inst, InstEditAction action) -> std::optional<InstEditReason>
{
  if (action == InstEditAction::kResizeClockGate) {
    return (inst.is_clock_gate() || inst.is_mux()) ? std::nullopt : std::optional{InstEditReason::kForbiddenTypeClockGate};
  }
  if (inst.is_clock_gate()) {
    return InstEditReason::kForbiddenTypeClockGate;
  }
  if (inst.is_mux()) {
    return action == InstEditAction::kRemove ? std::optional{InstEditReason::kForbiddenTypeMux} : std::nullopt;
  }
  if (inst.is_sequential_sink()) {
    return InstEditReason::kForbiddenTypeSequential;
  }
  if (inst.is_clock_logic() || inst.is_boundary_load()) {
    return InstEditReason::kForbiddenTypeLogic;
  }
  if (inst.is_macro_block() || inst.is_io_pad()) {
    return InstEditReason::kForbiddenTypeMacroOrPad;
  }
  if (!inst.is_buffer() && !inst.is_inverter()) {
    return InstEditReason::kForbiddenTypeUnknown;
  }
  return std::nullopt;
}

// Attribute authority: the user's explicit constraints, and the state where they could not be read.
auto attribute_editable(const Inst& inst, InstEditAction action, const InstEditContext& context) -> std::optional<InstEditReason>
{
  if (context.constraints_unresolved) {
    // Not a constraint violation: an unreadable constraint is treated exactly like a present one,
    // because the two cannot be told apart and a wrong edit is unrecoverable.
    return InstEditReason::kForbiddenDontTouch;
  }
  if (inst.is_dont_touch()) {
    return InstEditReason::kForbiddenDontTouch;
  }
  if (context.locked_connection) {
    return InstEditReason::kForbiddenLockedConnection;
  }
  if (action == InstEditAction::kRemove && inst.is_size_only()) {
    return InstEditReason::kForbiddenSizeOnly;
  }
  return std::nullopt;
}

// Removal-only checks. A resize leaves the netlist's shape alone; a removal rewires it, so it has to
// prove that the cell is a redundant pass-through before it can go.
auto removal_editable(const Inst& inst, const InstEditContext& context) -> std::optional<InstEditReason>
{
  // Removing a cell merges its input net with its output net. That is only a rewiring if the cell is
  // a single-input, single-output stage: a gate's enable pin or a cell's second output would have
  // nowhere to go.
  std::size_t input_count = 0U;
  std::size_t output_count = 0U;
  for (const auto* pin : inst.get_pins()) {
    if (pin == nullptr) {
      continue;
    }
    if (pin->get_type() == PinType::kIn) {
      ++input_count;
    } else if (pin->get_type() == PinType::kOut) {
      ++output_count;
    } else if (pin->get_type() == PinType::kInOut) {
      // A bidirectional pin means this is not a simple stage.
      return InstEditReason::kForbiddenNotSingleInputOutput;
    }
  }
  if (input_count != 1U || output_count != 1U) {
    return InstEditReason::kForbiddenNotSingleInputOutput;
  }
  if (context.input_driver_count != 1U) {
    return InstEditReason::kForbiddenMultipleDrivers;
  }
  if (context.output_net_is_constrained) {
    return InstEditReason::kForbiddenNamedNet;
  }
  // An inverter inverts. Removing one flips the clock's polarity unless an even number go together,
  // and the polarity of a clock is functional, not an optimisation.
  if ((inst.is_inverter() && !context.inversion_paired) || context.polarity_flip) {
    return InstEditReason::kForbiddenPolarityFlip;
  }
  return std::nullopt;
}

}  // namespace

auto JudgeInstEdit(const Inst& inst, InstEditAction action, const InstEditContext& context) -> InstEditDecision
{
  if (auto reason = placement_editable(inst); reason.has_value()) {
    return deny(*reason);
  }
  if (auto reason = type_editable(inst, action); reason.has_value()) {
    return deny(*reason);
  }
  if (auto reason = attribute_editable(inst, action, context); reason.has_value()) {
    return deny(*reason);
  }
  if (action == InstEditAction::kRemove) {
    if (auto reason = removal_editable(inst, context); reason.has_value()) {
      return deny(*reason);
    }
  } else {
    if (context.function_family_mismatch) {
      return deny(InstEditReason::kForbiddenTypeUnknown);
    }
    if (context.polarity_flip) {
      return deny(InstEditReason::kForbiddenPolarityFlip);
    }
  }
  // The bounds are checked last because they are the only checks that depend on the candidate rather
  // than on the instance: an instance that fails an earlier rule should report that rule, not a
  // bound that was only evaluated for a candidate it was never eligible for.
  if (context.breaks_cap_bound) {
    return deny(InstEditReason::kForbiddenBreaksCapBound);
  }
  if (context.breaks_slew_bound) {
    return deny(InstEditReason::kForbiddenBreaksSlewBound);
  }
  if (context.parent_net_over_bound) {
    return deny(InstEditReason::kForbiddenParentNetOverBound);
  }
  return InstEditDecision{.allowed = true, .reason = InstEditReason::kAllowed};
}

auto ToString(InstEditReason reason) -> const char*
{
  switch (reason) {
    case InstEditReason::kAllowed:
      return "allowed";
    case InstEditReason::kForbiddenPlacementFixed:
      return "forbidden_placement_fixed";
    case InstEditReason::kForbiddenPlacementCover:
      return "forbidden_placement_cover";
    case InstEditReason::kForbiddenPlacementUnknown:
      return "forbidden_placement_unknown";
    case InstEditReason::kForbiddenTypeClockGate:
      return "forbidden_type_clock_gate";
    case InstEditReason::kForbiddenTypeMux:
      return "forbidden_type_mux";
    case InstEditReason::kForbiddenTypeSequential:
      return "forbidden_type_sequential";
    case InstEditReason::kForbiddenTypeLogic:
      return "forbidden_type_logic";
    case InstEditReason::kForbiddenTypeMacroOrPad:
      return "forbidden_type_macro_or_pad";
    case InstEditReason::kForbiddenTypeUnknown:
      return "forbidden_type_unknown";
    case InstEditReason::kForbiddenDontTouch:
      return "forbidden_dont_touch";
    case InstEditReason::kForbiddenSizeOnly:
      return "forbidden_size_only";
    case InstEditReason::kForbiddenLockedConnection:
      return "forbidden_locked_connection";
    case InstEditReason::kForbiddenNotSingleInputOutput:
      return "forbidden_not_single_input_output";
    case InstEditReason::kForbiddenMultipleDrivers:
      return "forbidden_multiple_drivers";
    case InstEditReason::kForbiddenNamedNet:
      return "forbidden_named_net";
    case InstEditReason::kForbiddenPolarityFlip:
      return "forbidden_polarity_flip";
    case InstEditReason::kForbiddenBreaksCapBound:
      return "forbidden_breaks_cap_bound";
    case InstEditReason::kForbiddenBreaksSlewBound:
      return "forbidden_breaks_slew_bound";
    case InstEditReason::kForbiddenParentNetOverBound:
      return "forbidden_parent_net_over_bound";
    case InstEditReason::kForbiddenNotClockInput:
      return "forbidden_not_clock_input";
  }
  return "forbidden_unknown";
}

}  // namespace icts

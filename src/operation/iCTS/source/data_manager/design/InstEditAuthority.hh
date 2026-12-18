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
 * @file InstEditAuthority.hh
 * @brief Which existing instances the clock tree may resize or remove, and why not
 *
 * The clock tree inserts its own buffers, and until now that was all it did. A reference CTS run on
 * the same placement also resizes and absorbs cells that were already there, which is a large part
 * of why its skew is smaller. This header is the gate that has to exist before any of that is
 * allowed: it decides, with no side effects, whether a given instance may be edited.
 *
 * The rule is a whitelist. Every condition has to hold, and anything that cannot be positively
 * established - an unresolved placement status, an unknown cell type, a constraint source that has
 * not been read - denies the edit. Getting this wrong deletes a FIXED cell or resizes a clock gate,
 * and no metric is worth that. See docs/plans/10-21-cts-inst-editing-safety.md.
 */

#pragma once

#include <optional>
#include <string>
#include <vector>

#include "Inst.hh"

namespace icts {

class Clock;
class Pin;
// The action distinguishes strength, origin, and topology changes. Moving a cell
// preserves its master and connections but still consumes placement authority.
enum class InstEditAction
{
  kResize,
  kResizeClockGate,
  kRemove,
  kMove
};

// Why an edit was allowed or denied. Denials are enumerated rather than stringly typed so a report
// can count them: "we did not touch 400 cells" is only meaningful if it says which rule stopped it.
enum class InstEditReason
{
  kAllowed,
  kForbiddenPlacementFixed,
  kForbiddenPlacementCover,
  kForbiddenPlacementUnknown,
  kForbiddenTypeClockGate,
  kForbiddenTypeMux,
  kForbiddenTypeSequential,
  kForbiddenTypeLogic,
  kForbiddenTypeMacroOrPad,
  kForbiddenTypeUnknown,
  kForbiddenDontTouch,
  kForbiddenSizeOnly,
  kForbiddenLockedConnection,
  kForbiddenNotSingleInputOutput,
  kForbiddenMultipleDrivers,
  kForbiddenNamedNet,
  kForbiddenPolarityFlip,
  kForbiddenBreaksCapBound,
  kForbiddenBreaksSlewBound,
  kForbiddenParentNetOverBound,
  kForbiddenNotClockInput,
};

// A decision carries the reason so the caller can log it and the report can histogram it.
struct InstEditDecision
{
  bool allowed = false;
  InstEditReason reason = InstEditReason::kForbiddenPlacementUnknown;
};

// Facts about the surrounding tree that the decision needs and that the instance itself does not
// carry. All of them are supplied by the caller so this file stays a pure function of its inputs.
struct InstEditContext
{
  // Number of pins on the instance's own input net that drive it. More than one means the instance
  // is not a simple stage and rewiring it would merge two nets.
  std::size_t input_driver_count = 0U;
  // True when the instance's output net carries a name a constraint can attach to: a `set_clock`
  // target, a sink domain root, or a net named in the SDC. Removing such a cell would strand it.
  bool output_net_is_constrained = false;
  // True when the candidate master's load/slew point lands outside the liberty table, or the
  // candidate master's input capacitance pushes the net that drives this instance over its bound.
  bool breaks_cap_bound = false;
  bool breaks_slew_bound = false;
  bool parent_net_over_bound = false;
  // True when the candidate master is a different logical cell than the instance currently is:
  // a buffer for an inverter, or a cell whose pin set differs. Resizing across that boundary is a
  // netlist edit, not a strength change.
  bool function_family_mismatch = false;
  // True when applying the action would invert the clock's polarity. A single inverting stage may
  // not be removed, and a non-inverting cell may not be replaced by an inverting one.
  bool polarity_flip = false;
  // Removal only: an inverter on its own flips polarity; a matched pair removed together does not.
  bool inversion_paired = false;
  // True while the constraint source (SDC dont_touch / size_only) could not be read. Nothing may be
  // edited in that state, because "no constraint seen" and "no constraint exists" are different.
  bool constraints_unresolved = false;
  bool locked_connection = false;
};

// Decide whether `inst` may be edited. Pure: reads the instance and the context, touches nothing.
auto JudgeInstEdit(const Inst& inst, InstEditAction action, const InstEditContext& context) -> InstEditDecision;

// A stable name for a reason, for logs and reports.
auto ToString(InstEditReason reason) -> const char*;

}  // namespace icts

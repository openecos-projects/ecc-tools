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
 * @file InstEditAuthorityReport.cc
 * @brief Dry run of the instance-edit rules over one clock, and the reason histogram
 */

#include "InstEditAuthorityReport.hh"

#include <algorithm>

#include "Clock.hh"
#include "Design.hh"
#include "LogTable.hh"
#include "Net.hh"
#include "Pin.hh"

namespace icts {

namespace {

constexpr auto kReasonCount = static_cast<std::size_t>(InstEditReason::kForbiddenParentNetOverBound) + 1U;

// The facts the judge needs that the instance does not carry. Everything here is read from the
// traced topology; nothing is guessed, and anything that cannot be established is left at its
// deny-by-default value.
auto BuildContext(const Design& design, const Inst& inst) -> InstEditContext
{
  InstEditContext context;
  context.constraints_unresolved = !design.edit_constraints_resolved();
  const auto& pins = inst.get_pins();
  const Net* input_net = nullptr;
  const Net* output_net = nullptr;
  for (const auto* pin : pins) {
    if (pin == nullptr) {
      continue;
    }
    if (pin->get_type() == PinType::kIn) {
      input_net = pin->get_net();
    } else if (pin->get_type() == PinType::kOut) {
      output_net = pin->get_net();
    }
  }
  if (input_net != nullptr && input_net->get_driver() != nullptr) {
    // A net in this model names one driver. The count is therefore 1 or 0, and 0 means the net has no
    // driver at all - which the removal rule must treat as unsafe rather than as "one driver".
    context.input_driver_count = 1U;
  }
  if (output_net != nullptr) {
    context.output_net_is_constrained = design.constrained_nets().contains(output_net->get_name()) || design.dont_touch_nets().contains(output_net->get_name());
    for (const auto* clock : design.get_clocks()) {
      context.output_net_is_constrained |= clock->get_clock_source_net() == output_net || clock->get_clock_net_name() == output_net->get_name();
    }
  }
  return context;
}

}  // namespace

auto CollectInstEditAuthoritySummary(const Design& design, const Clock& clock, std::size_t name_limit) -> InstEditAuthoritySummary
{
  InstEditAuthoritySummary summary;
  summary.resize_reason_count.assign(kReasonCount, 0U);
  summary.remove_reason_count.assign(kReasonCount, 0U);
  summary.shape_resize_reason_count.assign(kReasonCount, 0U);
  for (const auto* inst : clock.get_insts()) {
    if (inst == nullptr) {
      continue;
    }
    ++summary.inst_count;
    const auto context = BuildContext(design, *inst);
    if (JudgeInstEdit(*inst, InstEditAction::kMove, context).allowed) {
      ++summary.move_allowed;
    }
    const auto resize = JudgeInstEdit(*inst, InstEditAction::kResize, context);
    const auto remove = JudgeInstEdit(*inst, InstEditAction::kRemove, context);
    if (resize.allowed) {
      ++summary.resize_allowed;
    }
    if (remove.allowed) {
      ++summary.remove_allowed;
    }
    const auto resize_slot = static_cast<std::size_t>(resize.reason);
    const auto remove_slot = static_cast<std::size_t>(remove.reason);
    if (resize_slot < summary.resize_reason_count.size()) {
      ++summary.resize_reason_count[resize_slot];
    }
    if (remove_slot < summary.remove_reason_count.size()) {
      ++summary.remove_reason_count[remove_slot];
    }
    // The shape verdict: the same question with the unread constraint source taken out of the way.
    auto shape_context = context;
    shape_context.constraints_unresolved = false;
    const auto shape = JudgeInstEdit(*inst, InstEditAction::kResize, shape_context);
    const auto shape_slot = static_cast<std::size_t>(shape.reason);
    if (shape_slot < summary.shape_resize_reason_count.size()) {
      ++summary.shape_resize_reason_count[shape_slot];
    }
    if (shape.allowed) {
      ++summary.shape_resize_allowed;
      if (summary.shape_resize_allowed_names.size() < name_limit) {
        summary.shape_resize_allowed_names.push_back(inst->get_name() + " (" + inst->get_cell_master() + ")");
      }
    }
  }
  return summary;
}

auto EmitInstEditAuthorityReport(const std::string& clock_name, const InstEditAuthoritySummary& summary) -> void
{
  EmitLogTable(Loc::current(), "CTS Instance Edit Authority (dry run)",
               {"Clock", "Clock Path Insts", "Move Allowed", "Resize Allowed", "Remove Allowed", "Note"},
               {{clock_name, ToLogTableCell(summary.inst_count), ToLogTableCell(summary.move_allowed), ToLogTableCell(summary.resize_allowed),
                 ToLogTableCell(summary.remove_allowed), "decisions only; nothing was edited"}});
  // One row per reason that actually fired. A reason with a zero count says nothing and would bury
  // the ones that matter.
  const auto emit_histogram = [&](const char* title, const std::vector<std::size_t>& counts) -> void {
    LogTableRows rows;
    for (std::size_t slot = 0; slot < counts.size(); ++slot) {
      if (counts[slot] == 0U) {
        continue;
      }
      rows.push_back({clock_name, ToString(static_cast<InstEditReason>(slot)), ToLogTableCell(counts[slot])});
    }
    if (rows.empty()) {
      return;
    }
    EmitLogTable(Loc::current(), title, {"Clock", "Reason", "Count"}, rows);
  };
  emit_histogram("CTS Instance Edit Authority - resize reasons (enforced)", summary.resize_reason_count);
  emit_histogram("CTS Instance Edit Authority - remove reasons (enforced)", summary.remove_reason_count);
  EmitLogTable(Loc::current(), "CTS Instance Edit Authority - shape verdict (placement + type only)", {"Clock", "Resize Allowed By Shape", "Note"},
               {{clock_name, ToLogTableCell(summary.shape_resize_allowed), "attribute rule excluded; not what the code enforces"}});
  emit_histogram("CTS Instance Edit Authority - shape resize reasons", summary.shape_resize_reason_count);
  LogTableRows name_rows;
  for (const auto& name : summary.shape_resize_allowed_names) {
    name_rows.push_back({clock_name, name});
  }
  if (!name_rows.empty()) {
    EmitLogTable(Loc::current(), "CTS Instance Edit Authority - shape-allowed instances (first N)", {"Clock", "Instance (Master)"}, name_rows);
  }
}

}  // namespace icts

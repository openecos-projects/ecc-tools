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
 * @file InstEditAuthorityReport.hh
 * @brief Dry run of the instance-edit rules: decide, count, change nothing
 *
 * Before any edit is implemented, the decision has to be shown to be sane on a real design. This
 * walks the clock-path instances of one clock, judges each one for both actions, and reports the
 * histogram of reasons. It touches no state: no instance is moved, resized, removed, or marked.
 *
 * The point is to read the report and check it against intuition - that the source mux is denied
 * because it is a mux, that fixed cells are denied as fixed, that the plain buffers along the tree
 * are the ones allowed. A rule set that silently denies everything would pass every unit test and
 * still be useless; a rule set that silently allows everything would be dangerous. Only a histogram
 * over a real netlist tells the two apart.
 */

#pragma once

#include <cstddef>
#include <string>
#include <vector>

#include "InstEditAuthority.hh"

namespace icts {

class Clock;
class Design;

// Decisions for one clock's instances.
struct InstEditAuthoritySummary
{
  std::size_t inst_count = 0U;
  std::size_t move_allowed = 0U;
  std::size_t resize_allowed = 0U;
  std::size_t remove_allowed = 0U;
  // Reason histogram, indexed by InstEditReason. resize and remove are counted separately because a
  // cell can be resizable and not removable, which is the whole point of the size_only flag.
  std::vector<std::size_t> resize_reason_count;
  std::vector<std::size_t> remove_reason_count;
  // The same tally with the attribute rule left out, i.e. what the placement and type rules alone say.
  // This exists because the constraint source is not read yet, so the strict verdict denies everything
  // and would hide whether the placement/type classification is even right. Reviewing the rule set
  // needs both: the strict one is what the code enforces today, the shape one is what it would enforce
  // once the reader lands.
  std::size_t shape_resize_allowed = 0U;
  std::vector<std::size_t> shape_resize_reason_count;
  // Names of the instances the shape rule would allow a resize on, capped so a large tree cannot
  // flood the log. Naming them is the only way to check that a specific cell landed in the intended
  // bucket.
  std::vector<std::string> shape_resize_allowed_names;
};

// Judge every instance of `clock`'s traced clock path and tally the outcomes. No side effects.
// `name_limit` bounds how many allowed instance names are kept for the report.
auto CollectInstEditAuthoritySummary(const Design& design, const Clock& clock, std::size_t name_limit = 20U) -> InstEditAuthoritySummary;

// Emit the summary as log tables: totals, then the reason histogram for each action. The table is
// only worth reading if it names the reasons, so a reason that never fires is omitted rather than
// printed as a zero row.
auto EmitInstEditAuthorityReport(const std::string& clock_name, const InstEditAuthoritySummary& summary) -> void;

}  // namespace icts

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
 * @file ClockCellDiagnostics.cc @brief Structured policy diagnostics. */
#include "ClockCellDiagnostics.hh"

#include "LogTable.hh"
#include "Logger.hh"

namespace icts {
namespace {

auto roleName(ClockCellRole role) -> const char*
{
  switch (role) {
    case ClockCellRole::kBuffer:
      return "buffer";
    case ClockCellRole::kInverter:
      return "inverter";
    case ClockCellRole::kClockGate:
      return "clock_gate";
  }
  return "unknown";
}

}  // namespace

void EmitClockCellPolicyDiagnostics(const ClockCellPolicyResult& result)
{
  LogTableRows rows;
  rows.reserve(result.discovered.size() + result.decisions.size());
  for (const auto& cell : result.discovered) {
    rows.push_back({cell.name, roleName(cell.role), cell.family_key, cell.source_class.empty() ? "unlabeled" : cell.source_class,
                    ToLogTableCell(cell.metrics.drive_limit), ToLogTableCell(cell.metrics.input_pin_cap_pf), ToLogTableCell(cell.metrics.area_um2),
                    ToLogTableCell(cell.metrics.delay_ns.front()), ToLogTableCell(cell.metrics.slew_ns.front()), ToLogTableCell(cell.metrics.leakage),
                    cell.dont_use ? "excluded_dont_use" : "discovered"});
  }
  for (const auto& decision : result.decisions) {
    rows.push_back({decision.name, "policy", decision.status, decision.reason, "", "", "", "", "", "", ""});
  }
  EmitLogTable(Loc::current(), "CTS Clock Cell Policy",
               {"Cell", "Role", "Family / Pool", "VT / Reason", "Drive", "Input Cap", "Area", "Delay (ns)", "Slew (ns)", "Leakage", "Status"}, rows);

  EmitLogTable(Loc::current(), "CTS Clock Cell Policy Pools", {"Pool", "Count"},
               {{"timing_active_pool_5d", ToLogTableCell(result.timing_active_pool.size())},
                {"leakage_recovery_pool_6d", ToLogTableCell(result.leakage_recovery_pool.size())},
                {"timing_frontier_5d", ToLogTableCell(result.timing_frontier.size())},
                {"recovery_frontier_6d", ToLogTableCell(result.recovery_frontier.size())}});
}

void EmitClockCellRecoveryDiagnostics(const ClockCellRecoverySummary& summary)
{
  EmitLogTable(Loc::current(), "CTS Clock Leakage Recovery", {"Metric", "Value"},
               {{"Attempted", ToLogTableCell(summary.attempted)},
                {"Accepted", ToLogTableCell(summary.accepted)},
                {"Rejected", ToLogTableCell(summary.rejected)},
                {"Leakage Before", ToLogTableCell(summary.leakage_before)},
                {"Leakage After", ToLogTableCell(summary.leakage_after)}});
}

}  // namespace icts

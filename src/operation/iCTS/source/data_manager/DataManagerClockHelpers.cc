// ***************************************************************************************
// Copyright (c) 2023-2025 Peng Cheng Laboratory
// Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip
//
// iEDA is licensed under Mulan PSL v2.
// You may use this software according to the terms and conditions of the Mulan PSL v2.
// You may obtain a copy of Mulan PSL v2 at:
// http://license.coscl.org.cn/MulanPSL2
//
// THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
// EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO, NON-INFRINGEMENT,
// FITNESS FOR A PARTICULAR PURPOSE.
//
// See the Mulan PSL v2 for more details.
// ***************************************************************************************
#include "DataManagerClockHelpers.hh"

#include "Logger.hh"

namespace icts {

auto clockKindName(SdcClockDecl::Kind kind) -> const char*
{
  return kind == SdcClockDecl::Kind::kGenerated ? "generated" : "primary";
}

auto hasTimingConstraints(const SdcClockData& constraints) -> bool
{
  return !constraints.clocks.empty() || !constraints.case_analyses.empty() || !constraints.clock_transitions.empty() || !constraints.propagated_clocks.empty();
}

auto tightenUndecidableClockPeriods(SdcClockData& data, const ClockTraceBuild& trace, std::map<std::string, double>& periods) -> void
{
  for (const auto& record : trace.summary.records) {
    if (record.status != "trace_stop" || record.target_kind != "clock_mux_select_undecidable_generated_clock" || record.net_name.empty()) {
      continue;
    }
    const auto candidate = periods.find(record.clock_name);
    if (candidate == periods.end() || candidate->second <= 0.0) {
      continue;
    }
    for (const auto& accepted : trace.summary.records) {
      if (accepted.status != "accepted" || accepted.net_name != record.net_name || accepted.clock_name == record.clock_name) {
        continue;
      }
      auto& owner_period = periods[accepted.clock_name];
      if (owner_period <= 0.0 || candidate->second >= owner_period) {
        continue;
      }
      for (auto& declaration : data.clocks) {
        if (declaration.clock_name == accepted.clock_name) {
          declaration.period_ns = candidate->second;
        }
      }
      CTSLOG.warn(Loc::current(), "CTS data input: clock \"", accepted.clock_name, "\" budget tightened to ", candidate->second, " ns by \"", record.clock_name,
                  "\" reaching \"", record.net_name, "\".");
      owner_period = candidate->second;
    }
  }
}

auto logUnacceptedTraceClocks(const ClockTraceBuild& trace, const std::set<std::string>& traceable, const std::set<std::string>& accepted) -> void
{
  for (const auto& clock_name : traceable) {
    if (accepted.contains(clock_name)) {
      continue;
    }
    for (const auto& record : trace.summary.records) {
      if (record.clock_name == clock_name) {
        CTSLOG.warn(Loc::current(), "  ", clock_name, " trace record: status=", record.status, " net=", record.net_name, " kind=", record.target_kind,
                    " reason=", record.reason);
      }
    }
    CTSLOG.warn(Loc::current(), "CTS data input found no target net for SDC clock \"", clock_name, "\"; it will not be synthesized.");
  }
}

}  // namespace icts

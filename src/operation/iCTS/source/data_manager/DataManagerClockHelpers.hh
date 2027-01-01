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
#pragma once

#include <map>
#include <set>
#include <string>

#include "adapter/sdc/clock_trace/ClockTrace.hh"

namespace icts {

auto tightenUndecidableClockPeriods(SdcClockData& data, const ClockTraceBuild& trace, std::map<std::string, double>& periods) -> void;
auto logUnacceptedTraceClocks(const ClockTraceBuild& trace, const std::set<std::string>& traceable, const std::set<std::string>& accepted) -> void;
auto clockKindName(SdcClockDecl::Kind kind) -> const char*;
auto hasTimingConstraints(const SdcClockData& constraints) -> bool;

}  // namespace icts

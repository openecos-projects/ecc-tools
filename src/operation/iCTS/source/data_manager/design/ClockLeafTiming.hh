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
#pragma once

#include <algorithm>
#include <cmath>
#include <limits>
#include <set>
#include <string>

#include "design/Clock.hh"
#include "design/Design.hh"

namespace icts {

// Gate inputs are observed clock points, but the forwarded clock is captured downstream.
inline auto gateInputs(const Clock& clock) -> std::set<std::string>
{
  std::set<std::string> gates;
  for (const auto& arc : clock.get_propagation_arcs()) {
    if (arc.kind == ClockPropagationKind::kClockGate && arc.input_pin && arc.output_pin) {
      gates.insert(Design::getPinFullName(arc.input_pin));
    }
  }
  return gates;
}

struct ClockLeafTiming
{
  std::size_t count = 0;
  std::size_t gate_count = 0;
  double earliest = std::numeric_limits<double>::infinity();
  double latest = -std::numeric_limits<double>::infinity();
  auto skew() const -> double { return count ? latest - earliest : 0.0; }
};

inline auto measureLeafTiming(const auto& arrivals, const std::set<std::string>& gates) -> ClockLeafTiming
{
  ClockLeafTiming result;
  for (const auto& sink : arrivals) {
    if (!std::isfinite(sink.arrival_ns)) {
      return {};
    }
    if (gates.contains(sink.sink_name)) {
      ++result.gate_count;
    }
    if (!sink.is_leaf) {
      continue;
    }
    ++result.count;
    result.earliest = std::min(result.earliest, sink.arrival_ns);
    result.latest = std::max(result.latest, sink.arrival_ns);
  }
  return result;
}
}  // namespace icts

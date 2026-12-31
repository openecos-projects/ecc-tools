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
 * @file FastSTAEvents.hh
 * @author Dawn Li (dawnli619215645@gmail.com)
 * @date 2026-09-05
 * @brief Clock-event pairing and ordered path-exception state, independent of electrical propagation.
 */
#pragma once

#include <optional>
#include <unordered_map>

#include "FastSTATypes.hh"

namespace icts {
struct FastStaTimingPoint;
}

namespace icts {
struct FastStaTimingCheck;
}

namespace icts {
struct FastStaContext;
}

namespace icts {

class FastStaEvents
{
 public:
  static auto startPath(const FastStaContext& context, FastStaTimingPoint& point, FastStaTransition transition) -> void;
  static auto sameTag(const FastStaTimingPoint& lhs, const FastStaTimingPoint& rhs) -> bool;
  static auto role(const FastStaContext& context, const FastStaTimingPoint& point) -> FastStaLaunchRole;
  struct Rule
  {
    bool exempt = false;
    std::optional<double> budget;
    double cycle_adjustment_ns = 0.0;
    std::size_t index = 0;
    const char* status = "sync";
  };
  static auto rule(const FastStaContext& context, const FastStaTimingCheck& check, FastStaTransition transition, const FastStaTimingPoint& data,
                   const FastStaTimingPoint& capture) -> Rule;
  struct RelationTiming
  {
    double arrival_ns;
    double required_ns;
    double slack_ns;
    double adverse_clock_skew_ns;
    double crpr_ns = 0.0;
  };
  static auto hasClockCrprDivergence(const FastStaContext& context) -> bool;
  static auto crpr(const FastStaContext& context, FastStaNodeId launch_clock_node_id, const std::string& launch_clock_name,
                   FastStaTransition launch_source_edge, std::optional<FastStaTransition> launch_pin_edge, FastStaNodeId capture_clock_node_id,
                   const std::string& capture_clock_name, FastStaTransition capture_source_edge, FastStaTransition capture_pin_edge, bool setup) -> double;
  static auto measure(const FastStaContext& context, const FastStaTimingCheck& check, const FastStaTimingPoint& data, const FastStaTimingPoint& capture,
                      double requirement_ns, double cycle_adjustment_ns, const std::unordered_map<FastStaNodeId, double>& clock_deltas,
                      std::optional<double> budget = {}) -> RelationTiming;
  static auto measure(const FastStaContext& context, const FastStaTimingCheck& check, const FastStaTimingPoint& data, const FastStaTimingPoint& capture,
                      double requirement_ns, const std::unordered_map<FastStaNodeId, double>& clock_deltas, std::optional<double> budget = {}) -> RelationTiming
  {
    return measure(context, check, data, capture, requirement_ns, 0.0, clock_deltas, budget);
  }
  static auto relationIdentity(const FastStaContext& context, const FastStaTimingCheck& check, FastStaTransition transition, const FastStaTimingPoint& data,
                               const FastStaTimingPoint& capture) -> std::string;
  static auto relation(const FastStaContext& context, const FastStaTimingCheck& check, FastStaTransition transition, const FastStaTimingPoint& data,
                       const FastStaTimingPoint& capture, double requirement_ns, const std::unordered_map<FastStaNodeId, double>& clock_deltas)
      -> std::optional<FastStaTimingRelationFact>;
};

}  // namespace icts

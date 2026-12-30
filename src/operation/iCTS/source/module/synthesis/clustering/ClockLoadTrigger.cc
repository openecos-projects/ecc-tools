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
// FITNESS FOR A PARTICULAR PURPOSE, OR NONINFRINGEMENT.
//
// See the Mulan PSL v2 for more details.
// ***************************************************************************************
#include "ClockTreeBuilder.hh"
#include "FastSTALiberty.hh"

namespace icts::clustering {

auto clockLoadTriggerEdge(const FastStaLibertyCell* receiver) -> TriggerEdge
{
  if (receiver == nullptr || receiver->clock_gate.has_value()) {
    return TriggerEdge::kRise;
  }
  bool has_rise = false;
  bool has_fall = false;
  const auto inspect = [&](const FastStaLibertyArc& arc) -> void {
    if (!arc.edge_triggered) {
      return;
    }
    if (arc.trigger_transition == FastStaTransition::kFall) {
      has_fall = true;
    } else {
      has_rise = true;
    }
  };
  inspect(receiver->timing_arc);
  for (const auto& arc : receiver->timing_arcs) {
    inspect(arc);
  }
  if (has_rise && has_fall) {
    return TriggerEdge::kBoth;
  }
  return has_fall ? TriggerEdge::kFall : TriggerEdge::kRise;
}

}  // namespace icts::clustering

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
#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "FastSTAClockTiming.hh"
#include "FastSTATypes.hh"
#include "design/CellPlacement.hh"

namespace icts {

struct FastStaContext;
struct FastStaTimingArc;
struct FastStaTimingLaunch;
struct FastStaTimingCheck;
enum class FastStaNodeKind : std::uint8_t;

struct FastStaStoredCheck
{
  double slack_ns;
  double arrival_ns;
  double required_ns;
  double requirement_ns;
  double adverse_clock_skew_ns;
  FastStaPointIndex launch_node_id;
  FastStaPointIndex capture_node_id;
  FastStaPointIndex launch_clock_node_id;
  FastStaPointIndex capture_clock_node_id;
  std::uint32_t clocks;
  FastStaTimingCheckKind check : 1;
  FastStaTransition data_transition : 1;
  FastStaTransition launch_clock_transition : 1;
  FastStaTransition capture_clock_transition : 1;
  FastStaTransition reference_transition : 1;
  bool clock_gating : 1;
  bool asynchronous : 1;
  bool output_delay : 1 = false;
  bool launch_clock_pin_fall : 1 = false;
  bool has_launch_clock_pin_transition : 1 = false;
  auto launchClock(const FastStaContext& context) const -> const std::string&;
  auto captureClock(const FastStaContext& context) const -> const std::string&;
  auto identity(const FastStaContext& context) const -> std::string;
  auto materialize(const FastStaContext& context) const -> FastStaTimingRelationFact;
};
static_assert(sizeof(FastStaStoredCheck) <= 64U);

struct FastStaRouteTerminal
{
  std::string name;
  std::string master;
  FastStaPoint location;
  std::optional<icts::CellOrientation> orientation;
  FastStaNodeKind kind;
};

struct FastStaLogicGraph
{
  std::vector<FastStaTimingArc> arcs;
  std::vector<FastStaTimingLaunch> launches;
  std::vector<FastStaTimingCheck> checks;
  std::vector<FastStaNodeId> signal_net_loads;
};

}  // namespace icts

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
 * @file ClockLayoutBuilder.hh
 * @author Dawn Li (dawnli619215645@gmail.com)
 * @date 2026-04-29
 * @brief CTS clock layout projection construction helper.
 */

#pragma once

#include <cstddef>
#include <vector>

#include "design/ClockLayout.hh"
#include "synthesis/topology/Topology.hh"

namespace icts {

class Clock;
class Net;
class Inst;
class Pin;
struct ClockDistributionContext;
namespace topology {
struct SourceTrunkBuild;
}  // namespace topology

class ClockLayoutBuilder
{
 public:
  ClockLayoutBuilder() = delete;

  static auto appendSinkInsts(ClockLayout& clock_layout, const Clock& clock, std::size_t clock_index, const std::vector<Pin*>& sinks,
                              SinkDomainKind sink_domain) -> void;
  static auto appendDirectSinkDomain(ClockLayout& clock_layout, const Clock& clock, std::size_t clock_index, const ClockDistributionContext& sink_domain)
      -> void;
  static auto makeSinkDomainLayout(const Clock& clock, std::size_t clock_index, const ClockDistributionContext& sink_domain,
                                   const Topology::Build& synthesis_build) -> ClockLayout;
  static auto makeSourceToRootLayout(const Clock& clock, std::size_t clock_index, const Net& source_net, const topology::SourceTrunkBuild& synthesis_build,
                                     ClockLayoutPhase synthesis_phase) -> ClockLayout;
  static auto appendBalanceStage(ClockLayout& layout, const Clock& clock, std::size_t index, const Net& parent, const Inst& buffer, const Net& child) -> bool;
  static auto merge(ClockLayout& target, const ClockLayout& source) -> void;
};

}  // namespace icts

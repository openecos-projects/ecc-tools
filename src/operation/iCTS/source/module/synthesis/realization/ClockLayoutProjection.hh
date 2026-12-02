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
 * @file ClockLayoutProjection.hh
 * @author Dawn Li (dawnli619215645@gmail.com)
 * @date 2026-04-29
 * @brief CTS clock layout projection construction helper.
 */

#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "design/ClockLayout.hh"
#include "synthesis/model/ClockBuildResult.hh"

namespace icts {

class Clock;
class Design;
class Net;
class Pin;
class Wrapper;

struct ClockLayoutGeometryStatus
{
  bool success = false;
  std::string failure_reason;

  auto ok() const -> bool { return success; }
};

class ClockLayoutProjection
{
 public:
  ClockLayoutProjection() = delete;

  // Rebuild projections from the current authoritative Pin coordinates. Failure
  // preserves the old projection; zero-length coincident nets remain valid.
  static auto refreshNetGeometry(ClockLayout& clock_layout, const Design& design) -> ClockLayoutGeometryStatus;
  // Project preserved input nets as well as the newly built trees. Missing
  // generated nets remain an error. The previous design can also contain synthesized nets.
  static auto appendPreservedInputNets(ClockLayout& layout, const Design& design, const Design& previous, const Wrapper& wrapper) -> ClockLayoutGeometryStatus;

  static auto appendSinkInsts(ClockLayout& clock_layout, const Clock& clock, std::size_t clock_index, const std::vector<Pin*>& sinks,
                              SinkDomainKind sink_domain) -> void;
  static auto makeMergeDomainLayout(const Clock& clock, std::size_t clock_index, SinkDomainKind sink_domain, const ClockBuildResult& synthesis_build)
      -> ClockLayout;
  static auto merge(ClockLayout& target, const ClockLayout& source) -> void;
};

}  // namespace icts

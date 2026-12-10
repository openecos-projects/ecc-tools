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
 * @file ClockTopology.hh
 * @author Dawn Li (dawnli619215645@gmail.com)
 * @date 2026-05-01
 * @brief CTS topology formation entry for sink branches and source trunk.
 */

#pragma once

#include <cstddef>
#include <functional>
#include <optional>
#include <span>
#include <vector>

#include "synthesis/model/ClockBuildResult.hh"

namespace icts {

class ClockLayout;
class Config;
class Design;
class FastSTA;
class SynthesisStatus;
class Wrapper;
struct SynthesisTraceSummary;

struct ClockTopologyInput;

class ClockTopology
{
 public:
  ClockTopology() = delete;

  static auto resetClockTopology(Design& design, Clock& clock) -> void;
  static auto formClock(const ClockTopologyInput& input) -> bool;
};

struct ClockTopologyInput
{
  const Config* config = nullptr;
  Design* design = nullptr;
  Wrapper* wrapper = nullptr;
  FastSTA* fast_sta = nullptr;
  std::optional<std::size_t> clock_timing_context;
  Clock* clock = nullptr;
  std::size_t clock_index = 0U;
  ClockLayout* clock_layout = nullptr;
  SynthesisTraceSummary* summary = nullptr;
  SynthesisStatus* synthesis_status = nullptr;
  std::size_t valid_sinks = 0U;
  std::span<const std::vector<Pin*>> net_sink_groups;
  const Clock* timing_owner = nullptr;
  std::function<ClockBuildResult(const ClockBuildRequest&)> build_shared_net;
  std::vector<ClockBuildRequest>* deferred_requests = nullptr;
  std::vector<ClockBuildResult>* deferred_builds = nullptr;
};

}  // namespace icts

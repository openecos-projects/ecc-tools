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
 * @file Topology.hh
 * @author Dawn Li (dawnli619215645@gmail.com)
 * @date 2026-05-01
 * @brief CTS topology formation entry for sink branches and source trunk.
 */

#pragma once

#include <cstddef>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "design/Clock.hh"
#include "design/Inst.hh"
#include "design/Net.hh"
#include "design/Pin.hh"

namespace icts {

class Config;
class Design;
class DomainStatusRecorder;
class FastSTA;
class ClockLayout;
class Wrapper;
struct SynthesisTraceSummary;

struct ClockTopologyInput;

class Topology
{
 public:
  struct InsertedInstLevel
  {
    Inst* inst = nullptr;
    int topology_level = -1;
    std::size_t index_in_level = 0U;
  };

  struct InsertedNetLevel
  {
    Net* net = nullptr;
    int topology_level = -1;
    std::size_t index_in_level = 0U;
  };

  struct TreeOutput
  {
    Inst* root_inst = nullptr;
    Pin* root_input_pin = nullptr;
    Pin* root_output_pin = nullptr;
    Net* root_net = nullptr;
    std::vector<Pin*> root_input_pins;
  };

  struct Output
  {
    TreeOutput tree_output;

    std::vector<std::unique_ptr<Inst>> inserted_insts;
    std::vector<std::unique_ptr<Pin>> inserted_pins;
    std::vector<std::unique_ptr<Net>> inserted_nets;
    std::vector<ClockPropagationArc> propagation_arcs;
    std::vector<InsertedInstLevel> inserted_inst_levels;
    std::vector<InsertedNetLevel> inserted_net_levels;
  };

  struct Summary
  {
    bool success = false;
    std::string failure_reason;
    std::size_t topology_level_count = 0;
    std::optional<unsigned> topology_depth = std::nullopt;
    std::size_t topology_inserted_buffer_count = 0;
    std::size_t topology_inserted_net_count = 0;
  };

  struct Build
  {
    Build() = default;

    Build(const Build&) = delete;
    auto operator=(const Build&) -> Build& = delete;

    Build(Build&& rhs) noexcept = default;
    auto operator=(Build&& rhs) noexcept -> Build& = default;

    Output output;
    Summary summary;
  };

  Topology() = delete;

  static auto resetClockTopology(Design& design, Clock& clock) -> void;
  static auto formClock(const ClockTopologyInput& input) -> bool;
};

struct ClockDomainBuildInput
{
  Wrapper* wrapper = nullptr;
  const Config* config = nullptr;
  const FastSTA* fast_sta = nullptr;
  std::optional<std::size_t> timing_context;
  const Clock* timing_owner = nullptr;
  Net* root_net = nullptr;
  std::span<Pin* const> sinks;
  std::string name_prefix;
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
  DomainStatusRecorder* status_recorder = nullptr;
  std::size_t valid_sinks = 0U;
  std::vector<std::vector<Pin*>> net_sink_groups;
  const Clock* timing_owner = nullptr;
  std::function<Topology::Build(const ClockDomainBuildInput&)> build_shared_net;
};

}  // namespace icts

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
 * @file ClockBuildResult.hh
 * @brief Shared clock-tree build request and result types.
 */

#pragma once

#include <cstddef>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <unordered_set>
#include <vector>

#include "design/Clock.hh"
#include "design/Inst.hh"
#include "design/Net.hh"
#include "design/Pin.hh"

namespace icts {

class Config;
class Design;
class FastSTA;
class Wrapper;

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

struct ClockTreeOutput
{
  Inst* root_inst = nullptr;
  Pin* root_input_pin = nullptr;
  Pin* root_output_pin = nullptr;
  Net* root_net = nullptr;
  std::vector<Pin*> root_input_pins;
};

struct ClockBuildOutput
{
  ClockTreeOutput tree_output;

  std::vector<std::unique_ptr<Inst>> inserted_insts;
  std::vector<std::unique_ptr<Pin>> inserted_pins;
  std::vector<std::unique_ptr<Net>> inserted_nets;
  // Propagation arcs borrow the inserted instances and pins.
  std::vector<ClockPropagationArc> propagation_arcs;
  std::vector<InsertedInstLevel> inserted_inst_levels;
  std::vector<InsertedNetLevel> inserted_net_levels;
};

struct ClockBuildSummary
{
  bool success = false;
  std::string failure_reason;
  std::size_t topology_level_count = 0;
  std::optional<unsigned> topology_depth = std::nullopt;
  std::size_t topology_inserted_buffer_count = 0;
  std::size_t topology_inserted_net_count = 0;
};

struct ClockBuildResult
{
  ClockBuildResult() = default;

  ClockBuildResult(const ClockBuildResult&) = delete;
  auto operator=(const ClockBuildResult&) -> ClockBuildResult& = delete;

  ClockBuildResult(ClockBuildResult&& rhs) noexcept = default;
  auto operator=(ClockBuildResult&& rhs) noexcept -> ClockBuildResult& = default;

  ClockBuildOutput output;
  ClockBuildSummary summary;
};

struct ClockBuildRequest
{
  Wrapper* wrapper = nullptr;
  const Config* config = nullptr;
  FastSTA* fast_sta = nullptr;
  std::optional<std::size_t> timing_context;
  const Clock* timing_owner = nullptr;
  const Design* design = nullptr;
  Net* root_net = nullptr;
  std::span<Pin* const> sinks;
  std::string name_prefix;
  bool concise = false;
  bool defer_connections = false;
  const std::unordered_set<const Net*>* pending_region_nets = nullptr;
};

}  // namespace icts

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
 * @file FastSTATiming.hh
 * @author Dawn Li (dawnli619215645@gmail.com)
 * @date 2026-05-18
 * @brief CTS fast STA timing propagation.
 */

#pragma once

#include <array>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "FastSTATypes.hh"

namespace icts {

struct FastStaContext;
struct FastStaDirtyRegion;
namespace fast_sta {
struct LogicAnalysis;
struct PendingLogicPublication;
}  // namespace fast_sta

// Only the clock facts consumed by sequential launch seeding. Driver-stage
// provenance is refreshed on the clock graph; it is not a data-path seed.
struct FastStaLaunchClockWaveform
{
  struct State
  {
    bool valid = false;
    double arrival_ns = 0.0;
    double slew_ns = 0.0;
    FastStaTransition source_transition = FastStaTransition::kRise;
    std::string clock_name;
    auto operator==(const State&) const -> bool = default;
  };
  bool active = false;
  bool scalar_valid = false;
  std::array<std::array<State, 2U>, 2U> states;
  auto operator==(const FastStaLaunchClockWaveform&) const -> bool = default;
};

struct FastStaLaunchClockSnapshot
{
  bool reusable = false;
  std::unordered_map<std::string, bool> case_values;
  std::unordered_map<FastStaNodeId, FastStaLaunchClockWaveform> clocks;
};

class FastStaTiming
{
 public:
  FastStaTiming() = delete;

  static auto update(FastStaContext& context, bool defer_logic_timing = false, const FastStaContext* shared_live_graph = nullptr,
                     bool compact_trial_timing = false) -> bool;
  static auto updateClockProjection(FastStaContext& context, const FastStaContext& complete_source, const FastStaContext* previous = nullptr,
                                    const std::unordered_set<std::string>* dirty_nets = nullptr, std::vector<bool>* updated_scopes = nullptr) -> bool;
  static auto captureLaunchClocks(const FastStaContext& context) -> FastStaLaunchClockSnapshot;
  static auto updateClockTopology(FastStaContext& context, const FastStaDirtyRegion& dirty_region,
                                  const FastStaLaunchClockSnapshot* previous_launch_clocks = nullptr,
                                  const std::function<void(const fast_sta::LogicAnalysis&)>& before_publish = {},
                                  std::span<FastStaClockPathCapture> inspect = {}, fast_sta::PendingLogicPublication* deferred = nullptr,
                                  bool defer_logic_timing = false, const std::function<const FastStaTimingSummary*()>& reuse_logic = {},
                                  bool compact_trial_timing = false, const std::function<bool()>& reject_clock_trial = {}, bool require_power = true) -> bool;
  static auto calcSkew(const FastStaContext& context) -> FastStaSkewSummary;

 private:
  static auto prepare(FastStaContext& context, const FastStaContext* complete_source = nullptr, const FastStaContext* shared_live_graph = nullptr) -> bool;
  static auto updatePrepared(FastStaContext& context, bool defer_logic_timing = false, bool compact_trial_timing = false) -> bool;
};

}  // namespace icts

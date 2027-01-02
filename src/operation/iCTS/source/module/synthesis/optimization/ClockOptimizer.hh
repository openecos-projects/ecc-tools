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
/** @file ClockOptimizer.hh @brief Optimize a legalized candidate clock tree. */
#pragma once

#include <functional>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

#include "design/ClockLayout.hh"
#include "design/Design.hh"
#include "summary/StageSummary.hh"

namespace icts {
struct ClockGateResizeBaseline;
struct FastStaGateBatch;
class Wrapper;
class DataManager;
class ScopedFastStaContext;
class ClockPlacementCache;
}  // namespace icts

namespace icts::optimization {

auto CollectRemainingGateResizeSources(const PreexistingClockEdits& edits) -> std::unordered_set<std::string>;

struct ClockCheckpointDelta;

struct ClockCheckpoint
{
  ClockCheckpoint() = default;
  ClockCheckpoint(unsigned pass, std::unique_ptr<Design> design, ClockLayout layout, bool rebuild_clock_dag = false);

  unsigned pass = 0U;
  std::unique_ptr<Design> design;
  ClockLayout layout;
  std::shared_ptr<const ClockCheckpointDelta> delta;
  bool rebuild_clock_dag = false;
};

auto finalCulpritClocks(std::span<const std::string> names, std::string_view from, std::string_view to) -> std::vector<std::size_t>;
auto applyFinalCulpritStep(std::vector<bool>& completed, std::vector<bool>& handled, std::span<const std::size_t> order, unsigned step) -> bool;

auto RunClockGateTrial(Design& design, ClockLayout& layout, const Design& input, Wrapper& wrapper, ClockPlacementCache* cache,
                       const ClockGateResizeBaseline* baseline, std::span<const std::string> allowed_buffers, FastStaGateBatch& batch,
                       const std::function<bool()>& capture) -> bool;
auto VerifyClockCheckpoints(std::unique_ptr<Design>& design, ClockLayout& layout, std::vector<ClockCheckpoint>& history, const std::function<bool()>& verify)
    -> bool;

auto OptimizeClockTree(DataManager& manager, std::unique_ptr<Design>& retained_design, ClockLayout& layout, bool track_sizing_edits = false,
                       ScopedFastStaContext* final_routes = nullptr, ClockPlacementCache* placement_cache = nullptr,
                       std::unordered_set<std::string>* balancing_cells = nullptr, ClockGateResizeBaseline* before_gate_resizes = nullptr,
                       std::vector<std::pair<std::string, std::string>>* resized_clocks = nullptr, ScopedFastStaContext* final_timing = nullptr)
    -> OptimizationSummary;

}  // namespace icts::optimization

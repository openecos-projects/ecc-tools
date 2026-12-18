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

#include <memory>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

#include "summary/StageSummary.hh"

namespace icts {
struct ClockGateResizeBaseline;
class ClockLayout;
class DataManager;
class Design;
class ScopedFastStaContext;
class ClockPlacementCache;
}  // namespace icts

namespace icts::optimization {

auto OptimizeClockTree(DataManager& manager, std::unique_ptr<Design>& retained_design, ClockLayout& layout, bool track_sizing_edits = false,
                       ScopedFastStaContext* final_routes = nullptr, ClockPlacementCache* placement_cache = nullptr,
                       std::unordered_set<std::string>* balancing_cells = nullptr, ClockGateResizeBaseline* before_gate_resizes = nullptr,
                       std::vector<std::pair<std::string, std::string>>* resized_clocks = nullptr, ScopedFastStaContext* final_timing = nullptr)
    -> OptimizationSummary;

}  // namespace icts::optimization

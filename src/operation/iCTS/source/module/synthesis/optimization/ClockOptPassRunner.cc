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
/** @file ClockOptimizer.cc @brief Optimize the clock tree and evaluate timing at each checkpoint. */
#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iterator>
#include <limits>
#include <map>
#include <numeric>
#include <optional>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#include "ClockEvalState.hh"
#include "ClockOptSession.hh"
#include "ClockOptimizer.hh"
#include "FastSTALiberty.hh"
#include "LogTable.hh"
#include "Logger.hh"
#include "Monitor.hh"
#include "Utility.hh"
#include "config/Config.hh"
#include "data_manager/DataManager.hh"
#include "design/Clock.hh"
#include "design/ClockLayout.hh"
#include "design/Design.hh"
#include "io/Wrapper.hh"
#include "routing/legalization/ClockCellPlacement.hh"
#include "synthesis/conditioning/ClockGateResize.hh"
#include "synthesis/realization/ClockLayoutProjection.hh"
#include "utility/Utility.hh"

namespace icts::optimization {
auto OptimizeClockTree(DataManager& manager, std::unique_ptr<Design>& retained_design, ClockLayout& layout, bool track_sizing_edits,
                       ScopedFastStaContext* final_routes, ClockPlacementCache* placement_cache, std::unordered_set<std::string>* balancing_cells,
                       ClockGateResizeBaseline* before_gate_resizes, std::vector<std::pair<std::string, std::string>>* resized_clocks,
                       ScopedFastStaContext* final_timing) -> OptimizationSummary
{
  return runOptimizeClockTree(manager, retained_design, layout, track_sizing_edits, final_routes, placement_cache, balancing_cells, before_gate_resizes,
                              resized_clocks, final_timing);
}

}  // namespace icts::optimization

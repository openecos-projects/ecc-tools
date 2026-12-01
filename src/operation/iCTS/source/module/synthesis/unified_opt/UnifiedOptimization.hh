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
/** @file UnifiedOptimization.hh @brief Optimize an unpublished, legalized unified tree. */
#pragma once

#include <memory>

#include "data_manager/summary/StageSummary.hh"

namespace icts {
class ClockLayout;
class DataManager;
class Design;
}  // namespace icts

namespace icts::unified_opt {

auto OptimizeUnifiedTree(DataManager& manager, std::unique_ptr<Design>& draft, ClockLayout& layout) -> OptimizationSummary;

}  // namespace icts::unified_opt

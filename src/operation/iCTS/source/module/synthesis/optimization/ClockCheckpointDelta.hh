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
/** @file ClockCheckpointDelta.hh @brief Reverse delta compression for clock optimization checkpoints. */
#pragma once

#include <cstddef>
#include <memory>
#include <optional>
#include <span>
#include <utility>

#include "ClockOptimizer.hh"
#include "design/ClockLayout.hh"
#include "design/Design.hh"

namespace icts::optimization {

struct ClockCheckpointDelta;

auto CaptureClockCheckpointDelta(const Design& before_design, const ClockLayout& before_layout, const Design& after_design, const ClockLayout& after_layout)
    -> std::shared_ptr<const ClockCheckpointDelta>;

auto ApplyClockCheckpointDelta(const Design& after_design, const ClockLayout& after_layout, const ClockCheckpointDelta& delta)
    -> std::optional<std::pair<std::unique_ptr<Design>, ClockLayout>>;

auto CompactClockCheckpoint(ClockCheckpoint& checkpoint, const Design& after_design, const ClockLayout& after_layout) -> bool;

auto ReconstructCheckpointSnapshot(const Design& current_design, const ClockLayout& current_layout, std::span<const ClockCheckpoint> history,
                                   std::size_t target_index) -> std::optional<std::pair<std::unique_ptr<Design>, ClockLayout>>;

}  // namespace icts::optimization

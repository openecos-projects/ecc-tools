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
 * @file FastStaTimingPolicy.hh
 * @brief Explicit policy identity for promotable FastSTA contexts.
 */

#pragma once

#include <cstddef>
#include <memory>

#include "adapter/fast_sta/state/FastSTATypes.hh"

namespace icts {

class ClockLayout;
struct FastStaBuildInput;
struct FastStaBuildResult;
struct FastStaContext;

auto CanPromoteTimingContext(TimingContextPolicy source, TimingContextPolicy candidate) -> bool;
auto OppositePowerPolicies(TimingContextPolicy lhs, TimingContextPolicy rhs) -> bool;
auto ClockLayoutDigest(const ClockLayout& layout) -> std::size_t;
auto RequestedTimingPolicy(const FastStaBuildInput& input) -> TimingContextPolicy;
auto MakeFastStaContextWithPolicy(FastStaContext context, TimingContextPolicy policy) -> std::shared_ptr<FastStaContext>;
auto WarnFastStaCombinationalLoop(const FastStaContext& context) -> void;
auto RecordSynchronizedTimingPolicy(FastStaContext& context, const FastStaBuildInput& input, FastStaBuildResult result) -> FastStaBuildResult;

}  // namespace icts

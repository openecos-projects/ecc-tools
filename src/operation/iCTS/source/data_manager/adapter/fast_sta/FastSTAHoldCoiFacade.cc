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
 * @file FastSTAHoldCoiFacade.cc
 * @brief FastSTA hold-cone facade methods.
 */
#include "FastSTA.hh"
#include "FastSTAContextStore.hh"
#include "timing/FastSTAHoldCoi.hh"

namespace icts {

auto FastSTA::collectHoldCoi(FastStaContextId context_id, std::span<const FastStaGateResizeTarget> targets,
                             std::span<const std::string> required_relations) const -> FastStaHoldCoiCertificate
{
  const auto* context = queryContext(context_id);
  return context == nullptr ? FastStaHoldCoiCertificate{.certified = false, .stats = {.fallback_reason = "coi_context_unavailable"}}
                            : BuildFastStaHoldCoi(*context, targets, required_relations);
}

auto FastSTA::contextRequiresPower(FastStaContextId context_id) const -> bool
{
  const auto* context = queryContext(context_id);
  return context != nullptr && context->power_valid;
}

auto FastSTA::contextTimingPolicy(FastStaContextId context_id) const -> std::optional<TimingContextPolicy>
{
  const auto* context = queryContext(context_id);
  return context == nullptr ? std::nullopt : context->built_timing_policy;
}

}  // namespace icts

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
 * @file ClockGateLeakageRecovery.cc @brief Certified monotonic leakage recovery. */
#include "ClockGateLeakageRecovery.hh"

#include <algorithm>
#include <vector>

namespace icts {

auto RecoverClockGateLeakage(const ClockCellCandidate& current, std::span<const ClockCellCandidate> candidates, const LeakageRecoveryMargins& margins,
                             const LeakageSwapCertifier& certify) -> LeakageRecoveryResult
{
  LeakageRecoveryResult result;
  if (!margins.positive() || !certify) {
    return result;
  }
  std::vector<const ClockCellCandidate*> ordered;
  for (const auto& candidate : candidates) {
    if (ClockCellPolicy::structurallyEquivalent(current, candidate) && candidate.metrics.leakage < current.metrics.leakage) {
      ordered.push_back(&candidate);
    }
  }
  std::ranges::sort(ordered, [](const auto* lhs, const auto* rhs) -> bool {
    return std::tie(lhs->metrics.leakage, lhs->metrics.area_um2, lhs->name) < std::tie(rhs->metrics.leakage, rhs->metrics.area_um2, rhs->name);
  });
  for (const auto* candidate : ordered) {
    ++result.attempted;
    if (certify(candidate->name)) {
      result.accepted = true;
      result.selected_master = candidate->name;
      return result;
    }
  }
  return result;
}

auto RunClockGateLeakageRecovery(std::span<const ClockGateLeakageRecoveryRequest> requests) -> ClockGateLeakageRecoveryStats
{
  ClockGateLeakageRecoveryStats stats;
  stats.total_gates = requests.size();
  for (const auto& request : requests) {
    stats.leakage_before += std::max(0.0, request.current.metrics.leakage);
    auto authority = ClockInstanceAuthority::kMutable;
    if (request.dont_touch) {
      authority = ClockInstanceAuthority::kDontTouch;
    } else if (request.size_only) {
      authority = ClockInstanceAuthority::kSizeOnly;
    }
    if (!ClockCellPolicy::mayEdit(authority, false)) {
      ++stats.skipped_dont_touch;
      stats.leakage_after += std::max(0.0, request.current.metrics.leakage);
      continue;
    }
    if (request.placement_locked) {
      ++stats.rejected_by_reason["placement_locked"];
      stats.leakage_after += std::max(0.0, request.current.metrics.leakage);
      continue;
    }
    const auto result = RecoverClockGateLeakage(request.current, request.candidates, request.margins, request.certify);
    stats.attempted += result.attempted;
    if (result.accepted) {
      ++stats.accepted;
      const auto found = std::ranges::find(request.candidates, result.selected_master, &ClockCellCandidate::name);
      stats.leakage_after += found == request.candidates.end() ? request.current.metrics.leakage : found->metrics.leakage;
    } else {
      const char* reason = "certifier_unavailable";
      if (!request.margins.available()) {
        reason = "measurement_unavailable";
      } else if (!request.margins.positive()) {
        reason = "margins_not_strictly_positive";
      } else if (request.candidates.empty()) {
        reason = "no_lower_leakage_candidate";
      } else if (request.certify) {
        reason = "certification_rejected";
      }
      ++stats.rejected_by_reason[reason];
      stats.leakage_after += std::max(0.0, request.current.metrics.leakage);
    }
  }
  return stats;
}

}  // namespace icts

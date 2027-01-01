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
#include <functional>
#include <string>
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
    if (!ClockCellPolicy::mayEdit(authority, false) || request.size_only) {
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

namespace {
void certifyBatches(std::span<const LeakageSwapProposal> proposals, const LeakageBatchCertifier& certify, ClockGateLeakageRecoveryStats& stats,
                    std::vector<bool>& accepted)
{
  constexpr std::size_t kMaxSplitDepth = 4U;
  constexpr std::size_t kMaxCertificationTrials = 31U;
  std::size_t certification_trials = 0U;
  struct Range
  {
    std::size_t begin;
    std::size_t end;
    std::size_t depth;
  };
  std::vector<Range> pending{{0U, proposals.size(), 0U}};
  while (!pending.empty()) {
    const auto [begin, end, depth] = pending.back();
    pending.pop_back();
    if (certification_trials >= kMaxCertificationTrials || depth > kMaxSplitDepth) {
      stats.rejected_by_reason["certification_budget"] += end - begin;
      continue;
    }
    ++certification_trials;
    const auto result = certify(proposals.subspan(begin, end - begin));
    if (result.accepted) {
      for (std::size_t i = begin; i < end; ++i)
        accepted[proposals[i].request_index] = true;
      continue;
    }
    if (end - begin == 1U) {
      ++stats.rejected_by_reason[result.reason.empty() ? "certification_rejected" : result.reason];
      continue;
    }
    const auto middle = begin + (end - begin) / 2U;
    // Visit the lower half first to preserve certification and acceptance order.
    pending.push_back({middle, end, depth + 1U});
    pending.push_back({begin, middle, depth + 1U});
  }
}
void recordBatchResults(std::span<const ClockGateLeakageRecoveryRequest> requests, std::span<const LeakageSwapProposal> proposals,
                        const std::vector<bool>& accepted, ClockGateLeakageRecoveryStats& stats)
{
  for (std::size_t index = 0U; index < requests.size(); ++index) {
    const auto& request = requests[index];
    if (accepted[index]) {
      ++stats.accepted;
      const auto proposal = std::ranges::find_if(proposals, [index](const auto& item) -> bool { return item.request_index == index; });
      const auto candidate = std::ranges::find(request.candidates, proposal->master, &ClockCellCandidate::name);
      stats.leakage_after += candidate == request.candidates.end() ? request.current.metrics.leakage : candidate->metrics.leakage;
    } else {
      stats.leakage_after += std::max(0.0, request.current.metrics.leakage);
    }
  }
}

auto recoveryCandidates(const ClockGateLeakageRecoveryRequest& request) -> std::vector<const ClockCellCandidate*>
{
  std::vector<const ClockCellCandidate*> candidates;
  for (const auto& candidate : request.candidates) {
    if (ClockCellPolicy::structurallyEquivalent(request.current, candidate) && candidate.metrics.leakage < request.current.metrics.leakage
        && (!request.candidate_filter || request.candidate_filter(candidate))) {
      candidates.push_back(&candidate);
    }
  }
  std::ranges::sort(candidates, [](const auto* lhs, const auto* rhs) -> bool {
    return std::tie(lhs->metrics.leakage, lhs->metrics.area_um2, lhs->name) < std::tie(rhs->metrics.leakage, rhs->metrics.area_um2, rhs->name);
  });
  return candidates;
}
}  // namespace
auto RunClockGateLeakageRecoveryBatch(std::span<const ClockGateLeakageRecoveryRequest> requests, const LeakageBatchCertifier& certify)
    -> ClockGateLeakageRecoveryStats
{
  ClockGateLeakageRecoveryStats stats;
  stats.total_gates = requests.size();
  std::vector<LeakageSwapProposal> proposals;
  std::vector<std::size_t> selected;
  selected.reserve(requests.size());
  for (std::size_t index = 0U; index < requests.size(); ++index) {
    const auto& request = requests[index];
    stats.leakage_before += std::max(0.0, request.current.metrics.leakage);
    if (request.dont_touch || request.size_only) {
      ++stats.skipped_dont_touch;
      continue;
    }
    if (request.placement_locked) {
      ++stats.rejected_by_reason["placement_locked"];
      continue;
    }
    const auto candidates = recoveryCandidates(request);
    if (!request.margins.positive()) {
      ++stats.rejected_by_reason[request.margins.available() ? "margins_not_strictly_positive" : "measurement_unavailable"];
      continue;
    }
    if (candidates.empty()) {
      ++stats.rejected_by_reason["no_lower_leakage_candidate"];
      continue;
    }
    const auto* candidate = candidates.front();
    proposals.push_back({index, request.clock_index, request.instance_name, candidate->name});
    selected.push_back(index);
  }
  stats.attempted = proposals.size();
  if (proposals.empty() || !certify) {
    for (std::size_t count = 0U; count < selected.size(); ++count)
      ++stats.rejected_by_reason["certifier_unavailable"];
  } else {
    std::vector<bool> accepted(requests.size(), false);
    certifyBatches(proposals, certify, stats, accepted);
    recordBatchResults(requests, proposals, accepted, stats);
  }
  if (proposals.empty() || !certify) {
    for (const auto& request : requests)
      stats.leakage_after += std::max(0.0, request.current.metrics.leakage);
  }
  return stats;
}

}  // namespace icts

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
 * @file DataManagerTimingCommit.cc
 * @brief Transactional timing-context publication for DataManager.
 */
#include "DataManager.hh"
#include "Logger.hh"
#include "Utility.hh"
#include "design/Clock.hh"

namespace icts {

auto DataManager::prepareVerifiedTimingContext(const Design& design, const ClockLayout& clock_layout, ScopedFastStaContext& verified_timing) -> bool
{
  const auto clocks = design.get_clocks();
  if (clocks.empty() || clocks.front() == nullptr) {
    return false;
  }
  const auto source = getClockTimingContext(clocks.front()->get_clock_name(), clocks.front()->get_clock_net_name());
  if (!source) {
    return false;
  }
  const auto pending = _fast_sta.beginContextTransaction(*source);
  if (!pending.ok() || !pending.context_id) {
    return false;
  }
  if (!_fast_sta
           .synchronizeClockContext(*pending.context_id,
                                    {.clock = clocks.front(),
                                     .constraints = &_timing_constraints,
                                     .require_power = getTimingContextPolicy().require_power,
                                     .committed_design = &design,
                                     .committed_layout = &clock_layout,
                                     .propagate_all_clocks = true,
                                     .optional_power = getTimingContextPolicy().optional_power},
                                    std::nullopt)
           .ok()) {
    (void) _fast_sta.discardContextTransaction(*pending.context_id);
    return false;
  }
  verified_timing = ScopedFastStaContext(&_fast_sta, *pending.context_id);
  _verified_timing_stamp = VerifiedTimingStamp{_design_generation, ClockLayoutDigest(clock_layout), getTimingContextPolicy()};
  return true;
}

auto DataManager::adoptVerifiedTimingContext(const Design& design, const ClockLayout& clock_layout, ScopedFastStaContext& verified_timing) -> bool
{
  const auto id = verified_timing.id();
  const auto policy = id ? _fast_sta.contextTimingPolicy(*id) : std::nullopt;
  if (!id || design.get_clocks().size() != 1U || _timing_contexts.clocks.size() != 1U || _timing_contexts.unclocked || !policy.has_value()
      || *policy != getTimingContextPolicy()) {
    return false;
  }
  _verified_timing_stamp = VerifiedTimingStamp{_design_generation, ClockLayoutDigest(clock_layout), getTimingContextPolicy()};
  return true;
}

auto DataManager::adoptOrPrepareVerifiedTimingContext(const Design& design, const ClockLayout& clock_layout, ScopedFastStaContext& verified_timing) -> bool
{
  if (adoptVerifiedTimingContext(design, clock_layout, verified_timing)) {
    CTSLOG.info(Loc::current(), "ClockOpt adopted final verified timing context without rebuild.");
    return true;
  }
  CTSLOG.warn(Loc::current(), "ClockOpt final timing context adoption rejected; rebuilding verified context.");
  verified_timing.reset();
  return prepareVerifiedTimingContext(design, clock_layout, verified_timing);
}

auto DataManager::commitPreparedTimingContexts(TimingContextSet& contexts) -> DataManagerStatus
{
  const auto pending_ids = contexts.uniqueIds();
  if (pending_ids.empty()) {
    return okStatus("CTS has no pending timing contexts to commit.");
  }
  PostIcgTransaction transaction(_design_generation, getTimingContextPolicy());
  if (!PreparePostIcgTimingTransaction(transaction, _timing_contexts.uniqueIds().size(), pending_ids.size())) {
    releaseTimingContexts(contexts);
    return failureStatus(DataManagerStatusCode::kCommitError, "post_icg_transaction_prepare_failed");
  }
  if (!_fast_sta.commitContextTransactions(pending_ids)) {
    releaseTimingContexts(contexts);
    CTSLOG.warn(Loc::current(), "FastSTA: validated synthesis transaction commit failed.");
    return failureStatus(DataManagerStatusCode::kCommitError, "fast_sta_synthesis_transaction_commit_failed");
  }
  if (!transaction.commit(getTimingContextPolicy())) {
    releaseTimingContexts(contexts);
    return failureStatus(DataManagerStatusCode::kCommitError, "post_icg_transaction_policy_mismatch");
  }
  (void) Utility::releaseMemory();
  return okStatus("CTS clock topology and affected timing committed.");
}

}  // namespace icts

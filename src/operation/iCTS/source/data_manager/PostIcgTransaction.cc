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
 * @file PostIcgTransaction.cc
 * @brief Value-only post-ICG transaction journal and generation handles.
 */

#include "PostIcgTransaction.hh"

#include <utility>

namespace icts {

auto PostIcgEditJournal::append(std::string key, std::string before, std::string after) -> std::uint64_t
{
  const auto sequence = _edits.size() + 1U;
  _edits.push_back({sequence, std::move(key), std::move(before), std::move(after)});
  return sequence;
}

auto PostIcgEditJournal::serialized() const -> std::string
{
  std::string result;
  for (const auto& edit : _edits) {
    result += std::to_string(edit.sequence);
    result.push_back('|');
    result += edit.key;
    result.push_back('|');
    result += edit.before;
    result.push_back('|');
    result += edit.after;
    result.push_back('\n');
  }
  return result;
}

PostIcgTransaction::PostIcgTransaction(std::uint64_t base_generation, TimingContextPolicy policy)
    : _base_generation(base_generation), _staged_generation(base_generation + 1U), _policy(policy)
{
}

PostIcgTransaction::~PostIcgTransaction()
{
  if (_state == State::kStaging) {
    (void) rollback();
  }
}

auto PostIcgTransaction::begin() -> bool
{
  if (_state != State::kIdle || _base_generation == 0U) {
    return false;
  }
  _state = State::kStaging;
  return true;
}

auto PostIcgTransaction::stage(std::string key, std::string before, std::string after) -> bool
{
  if (_state != State::kStaging || key.empty() || before == after) {
    return false;
  }
  _journal.append(std::move(key), std::move(before), std::move(after));
  return true;
}

auto PostIcgTransaction::validate() const -> bool
{
  if (_state != State::kStaging || _staged_generation <= _base_generation) {
    return false;
  }
  for (const auto& edit : _journal.edits()) {
    if (edit.sequence == 0U || edit.key.empty() || edit.before == edit.after) {
      return false;
    }
  }
  return true;
}

auto PostIcgTransaction::commit(TimingContextPolicy policy) -> bool
{
  if (!validate() || !CanPromoteTimingContext(_policy, policy)) {
    return false;
  }
  releaseStagedState();
  _state = State::kCommitted;
  return true;
}

auto PostIcgTransaction::rollback() -> bool
{
  if (_state == State::kRolledBack) {
    return true;
  }
  if (_state != State::kStaging) {
    return false;
  }
  if (_restore_action && !_restore_action()) {
    return false;
  }
  releaseStagedState();
  _journal.clear();
  _state = State::kRolledBack;
  return true;
}

auto PostIcgTransaction::stageIfChanged(std::string key, std::string before, std::string after) -> bool
{
  return before == after || stage(std::move(key), std::move(before), std::move(after));
}

auto PostIcgTransaction::stageRollbackActions(std::function<bool()> restore, std::function<void()> release) -> bool
{
  if (_state != State::kStaging || !restore || !release) {
    return false;
  }
  _restore_action = std::move(restore);
  _release_action = std::move(release);
  return true;
}

auto PostIcgTransaction::restoreStagedState() -> bool
{
  return _state == State::kStaging && (!_restore_action || _restore_action());
}

auto PostIcgTransaction::releaseStagedState() -> void
{
  if (_release_action) {
    _release_action();
  }
  _restore_action = {};
  _release_action = {};
}

auto PreparePostIcgTimingTransaction(PostIcgTransaction& transaction, std::size_t committed_context_count, std::size_t pending_context_count) -> bool
{
  if (!transaction.begin()) {
    return false;
  }
  const auto committed = std::to_string(committed_context_count);
  const auto pending = std::to_string(pending_context_count);
  return committed == pending || transaction.stage("fast_sta_contexts", committed, pending) ? transaction.validate() : false;
}

}  // namespace icts

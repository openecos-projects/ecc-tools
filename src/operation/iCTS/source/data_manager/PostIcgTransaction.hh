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
 * @file PostIcgTransaction.hh
 * @brief Value-only post-ICG transaction journal and generation handles.
 */

#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include "FastStaTimingPolicy.hh"

namespace icts {

enum class ObjectHandleKind : std::uint8_t
{
  kInstance,
  kPin,
  kNet,
  kLayout,
  kPlacement,
  kReceipt,
};

struct ObjectHandle
{
  ObjectHandleKind kind = ObjectHandleKind::kInstance;
  std::uint64_t stable_id = 0U;
  std::uint64_t generation = 0U;

  [[nodiscard]] auto valid() const -> bool { return stable_id != 0U && generation != 0U; }
  auto operator==(const ObjectHandle&) const -> bool = default;
};

struct PostIcgValueEdit
{
  std::uint64_t sequence = 0U;
  std::string key;
  std::string before;
  std::string after;

  auto operator==(const PostIcgValueEdit&) const -> bool = default;
};

class PostIcgEditJournal
{
 public:
  auto append(std::string key, std::string before, std::string after) -> std::uint64_t;
  auto edits() const -> const std::vector<PostIcgValueEdit>& { return _edits; }
  auto serialized() const -> std::string;
  void clear() { _edits.clear(); }

 private:
  std::vector<PostIcgValueEdit> _edits;
};

class PostIcgTransaction
{
 public:
  enum class State : std::uint8_t
  {
    kIdle,
    kStaging,
    kCommitted,
    kRolledBack,
  };

  PostIcgTransaction() = default;
  PostIcgTransaction(std::uint64_t base_generation, TimingContextPolicy policy);
  ~PostIcgTransaction();

  auto begin() -> bool;
  auto stage(std::string key, std::string before, std::string after) -> bool;
  auto validate() const -> bool;
  auto commit(TimingContextPolicy policy) -> bool;
  auto rollback() -> bool;
  auto stageIfChanged(std::string key, std::string before, std::string after) -> bool;
  auto stageRollbackActions(std::function<bool()> restore, std::function<void()> release) -> bool;
  auto restoreStagedState() -> bool;
  auto releaseStagedState() -> void;

  [[nodiscard]] auto state() const -> State { return _state; }
  [[nodiscard]] auto baseGeneration() const -> std::uint64_t { return _base_generation; }
  [[nodiscard]] auto stagedGeneration() const -> std::uint64_t { return _staged_generation; }
  [[nodiscard]] auto policy() const -> TimingContextPolicy { return _policy; }
  [[nodiscard]] auto journal() const -> const PostIcgEditJournal& { return _journal; }

 private:
  std::uint64_t _base_generation = 0U;
  std::uint64_t _staged_generation = 0U;
  TimingContextPolicy _policy;
  PostIcgEditJournal _journal;
  State _state = State::kIdle;
  std::function<bool()> _restore_action;
  std::function<void()> _release_action;
};

auto PreparePostIcgTimingTransaction(PostIcgTransaction& transaction, std::size_t committed_context_count, std::size_t pending_context_count) -> bool;

}  // namespace icts

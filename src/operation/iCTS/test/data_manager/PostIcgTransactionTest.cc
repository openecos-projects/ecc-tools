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
 * @file PostIcgTransactionTest.cc
 * @brief Value journal, generation, policy, and rollback contracts.
 */

#include "FastStaTimingPolicy.hh"
#include "PostIcgTransaction.hh"
#include "adapter/fast_sta/FastSTA.hh"
#include "adapter/fast_sta/session/FastSTAContextStore.hh"
#include "adapter/fast_sta/state/FastSTAClockState.hh"
#include "gtest/gtest.h"

namespace icts {
namespace {

TEST(PostIcgTransactionTest, StableHandleRequiresGeneration)
{
  EXPECT_FALSE(ObjectHandle{}.valid());
  const ObjectHandle handle{ObjectHandleKind::kInstance, 1U, 2U};
  EXPECT_TRUE(handle.valid());
}

TEST(PostIcgTransactionTest, JournalIsDeterministic)
{
  PostIcgEditJournal journal;
  EXPECT_EQ(journal.append("inst/u0/master", "A", "B"), 1U);
  EXPECT_EQ(journal.append("inst/u1/master", "A", "C"), 2U);
  EXPECT_EQ(journal.serialized(), "1|inst/u0/master|A|B\n2|inst/u1/master|A|C\n");
}

TEST(PostIcgTransactionTest, CommitRequiresMatchingPowerPolicy)
{
  const TimingContextPolicy power{true, false};
  const TimingContextPolicy timing_only{false, true};
  PostIcgTransaction transaction(4U, power);
  ASSERT_TRUE(transaction.begin());
  ASSERT_TRUE(transaction.stage("inst/u0/master", "A", "B"));
  EXPECT_FALSE(transaction.commit(timing_only));
  EXPECT_EQ(transaction.state(), PostIcgTransaction::State::kStaging);
  EXPECT_TRUE(transaction.commit(power));
  EXPECT_EQ(transaction.state(), PostIcgTransaction::State::kCommitted);
}

TEST(PostIcgTransactionTest, RollbackIsIdempotent)
{
  PostIcgTransaction transaction(1U, {});
  ASSERT_TRUE(transaction.begin());
  ASSERT_TRUE(transaction.stage("net/n0", "old", "new"));
  EXPECT_TRUE(transaction.rollback());
  EXPECT_TRUE(transaction.rollback());
  EXPECT_EQ(transaction.state(), PostIcgTransaction::State::kRolledBack);
  EXPECT_TRUE(transaction.journal().edits().empty());
}

TEST(PostIcgTransactionTest, InvalidStageDoesNotChangeJournal)
{
  PostIcgTransaction transaction(1U, {});
  ASSERT_TRUE(transaction.begin());
  EXPECT_FALSE(transaction.stage("", "a", "b"));
  EXPECT_FALSE(transaction.stage("x", "a", "a"));
  EXPECT_TRUE(transaction.journal().edits().empty());
}

TEST(PostIcgTransactionTest, RealRollbackActionRestoresAndReleasesOwnedState)
{
  PostIcgTransaction transaction(7U, {});
  int value = 9;
  bool released = false;
  ASSERT_TRUE(transaction.begin());
  ASSERT_TRUE(transaction.stageIfChanged("inst_delta", "3", "4"));
  ASSERT_TRUE(transaction.stageRollbackActions(
      [&value]() -> bool {
        value = 3;
        return true;
      },
      [&released]() -> void { released = true; }));
  value = 4;
  ASSERT_TRUE(transaction.rollback());
  EXPECT_EQ(value, 3);
  EXPECT_TRUE(released);
}

TEST(PostIcgTransactionTest, EqualDeltaIsARecordedNoOp)
{
  PostIcgTransaction transaction(2U, {});
  ASSERT_TRUE(transaction.begin());
  ASSERT_TRUE(transaction.stageIfChanged("layout_delta", "4", "4"));
  EXPECT_TRUE(transaction.journal().edits().empty());
  EXPECT_TRUE(transaction.commit({}));
}

TEST(PostIcgTransactionTest, OppositePowerPoliciesAreRejected)
{
  EXPECT_TRUE(OppositePowerPolicies({true, false}, {false, true}));
  EXPECT_FALSE(OppositePowerPolicies({true, false}, {true, false}));
  EXPECT_TRUE(CanPromoteTimingContext({true, false}, {true, false}));
  EXPECT_FALSE(CanPromoteTimingContext({true, false}, {false, true}));
}

TEST(PostIcgTransactionTest, VerifiedTimingAdoptionRejectsPolicyMismatch)
{
  EXPECT_FALSE(CanPromoteTimingContext({false, false}, {false, true}));
  EXPECT_FALSE(CanPromoteTimingContext({false, true}, {true, false}));
  EXPECT_TRUE(CanPromoteTimingContext({false, true}, {false, true}));
}

TEST(PostIcgTransactionTest, StoredBuiltPolicyControlsAdoption)
{
  FastSTA sta;
  EXPECT_FALSE(sta.contextTimingPolicy(0U).has_value());
  FastStaContext context;
  EXPECT_FALSE(context.built_timing_policy.has_value());
  context.built_timing_policy = TimingContextPolicy{.require_power = false, .optional_power = true};
  ASSERT_TRUE(context.built_timing_policy.has_value());
  EXPECT_TRUE(CanPromoteTimingContext(*context.built_timing_policy, {.require_power = false, .optional_power = true}));
  EXPECT_FALSE(CanPromoteTimingContext(*context.built_timing_policy, {.require_power = false, .optional_power = false}));
}

}  // namespace
}  // namespace icts

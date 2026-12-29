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
 * @file InstEditAuthorityTest.cc
 * @brief Each rule that can deny an edit, and the one case where the edit is allowed
 *
 * The interesting assertions here are the denials. A test that only checks "a plain buffer may be
 * resized" passes just as well on code that would happily delete a FIXED mux, so every forbidden
 * branch gets its own case.
 */

#include <gtest/gtest.h>

#include <memory>
#include <vector>

#include "InstEditAuthority.hh"
#include "Pin.hh"

namespace icts::test {
namespace {

// One buffer with one input and one output pin, placed and free to edit. Each test then breaks
// exactly one property, so a failure names the rule rather than the fixture.
class EditAuthorityTestInterface : public ::testing::Test
{
 protected:
  void SetUp() override
  {
    _inst = std::make_unique<Inst>("u_buf", "BUFX8_9TLVT", InstType::kBuffer, Point<int>(0, 0));
    _in = std::make_unique<Pin>("A", PinType::kIn);
    _out = std::make_unique<Pin>("Y", PinType::kOut);
    _inst->add_pin(_in.get());
    _inst->add_pin(_out.get());
    _inst->set_placement_status(PlacementStatus::kPlaced);
    _context.input_driver_count = 1U;
  }

  std::unique_ptr<Inst> _inst;
  std::unique_ptr<Pin> _in;
  std::unique_ptr<Pin> _out;
  InstEditContext _context;
};

TEST_F(EditAuthorityTestInterface, MovePreservesExistingPlacementAttributeAndTypeAuthorityWithoutDeletionRules)
{
  EXPECT_TRUE(JudgeInstEdit(*_inst, InstEditAction::kMove, _context).allowed);
  for (const auto status : {PlacementStatus::kFixed, PlacementStatus::kCover, PlacementStatus::kUnknown}) {
    _inst->set_placement_status(status);
    EXPECT_FALSE(JudgeInstEdit(*_inst, InstEditAction::kMove, _context).allowed);
  }
  _inst->set_placement_status(PlacementStatus::kPlaced);
  _inst->set_dont_touch(true);
  EXPECT_EQ(JudgeInstEdit(*_inst, InstEditAction::kMove, _context).reason, InstEditReason::kForbiddenDontTouch);
  _inst->set_dont_touch(false);
  _context.constraints_unresolved = true;
  EXPECT_FALSE(JudgeInstEdit(*_inst, InstEditAction::kMove, _context).allowed);
  _context.constraints_unresolved = false;
  _inst->set_size_only(true);  // Existing meaning: movement/resize allowed, deletion forbidden.
  EXPECT_TRUE(JudgeInstEdit(*_inst, InstEditAction::kMove, _context).allowed);
  EXPECT_FALSE(JudgeInstEdit(*_inst, InstEditAction::kRemove, _context).allowed);
  _inst->set_size_only(false);
  _context.input_driver_count = 0U;
  _context.output_net_is_constrained = true;
  EXPECT_TRUE(JudgeInstEdit(*_inst, InstEditAction::kMove, _context).allowed);  // No connectivity or master change.
  for (const auto type : {InstType::kClockGate, InstType::kFlipFlop, InstType::kMacroBlock, InstType::kUnknown}) {
    _inst->set_type(type);
    EXPECT_FALSE(JudgeInstEdit(*_inst, InstEditAction::kMove, _context).allowed);
  }
}

TEST_F(EditAuthorityTestInterface, PlainPlacedBufferIsEditable)
{
  EXPECT_TRUE(JudgeInstEdit(*_inst, InstEditAction::kResize, _context).allowed);
  EXPECT_TRUE(JudgeInstEdit(*_inst, InstEditAction::kRemove, _context).allowed);
}

TEST_F(EditAuthorityTestInterface, FixedIsNeverEditable)
{
  _inst->set_placement_status(PlacementStatus::kFixed);
  for (auto action : {InstEditAction::kResize, InstEditAction::kRemove}) {
    const auto decision = JudgeInstEdit(*_inst, action, _context);
    EXPECT_FALSE(decision.allowed);
    EXPECT_EQ(decision.reason, InstEditReason::kForbiddenPlacementFixed);
  }
}

TEST_F(EditAuthorityTestInterface, CoverIsNeverEditable)
{
  _inst->set_placement_status(PlacementStatus::kCover);
  EXPECT_EQ(JudgeInstEdit(*_inst, InstEditAction::kResize, _context).reason, InstEditReason::kForbiddenPlacementCover);
}

// An unresolved status is the dangerous one: reading it as "free" is how a fixed cell gets deleted.
TEST_F(EditAuthorityTestInterface, UnknownPlacementDenies)
{
  _inst->set_placement_status(PlacementStatus::kUnknown);
  EXPECT_EQ(JudgeInstEdit(*_inst, InstEditAction::kResize, _context).reason, InstEditReason::kForbiddenPlacementUnknown);
}

TEST_F(EditAuthorityTestInterface, UnplacedIsEditable)
{
  _inst->set_placement_status(PlacementStatus::kUnplaced);
  EXPECT_TRUE(JudgeInstEdit(*_inst, InstEditAction::kResize, _context).allowed);
}

TEST_F(EditAuthorityTestInterface, ClockGateIsNeverEditable)
{
  _inst->set_type(InstType::kClockGate);
  EXPECT_EQ(JudgeInstEdit(*_inst, InstEditAction::kResize, _context).reason, InstEditReason::kForbiddenTypeClockGate);
}

TEST_F(EditAuthorityTestInterface, MuxMayMoveAndResizeButNeverBeRemoved)
{
  _inst->set_type(InstType::kMux);
  EXPECT_EQ(JudgeInstEdit(*_inst, InstEditAction::kRemove, _context).reason, InstEditReason::kForbiddenTypeMux);
  for (const auto action : {InstEditAction::kMove, InstEditAction::kResize}) {
    _inst->set_placement_status(PlacementStatus::kPlaced);
    EXPECT_TRUE(JudgeInstEdit(*_inst, action, _context).allowed);
    for (const auto status : {PlacementStatus::kFixed, PlacementStatus::kCover}) {
      _inst->set_placement_status(status);
      EXPECT_FALSE(JudgeInstEdit(*_inst, action, _context).allowed);
    }
    _inst->set_placement_status(PlacementStatus::kPlaced);
    _inst->set_dont_touch(true);
    EXPECT_FALSE(JudgeInstEdit(*_inst, action, _context).allowed);
    _inst->set_dont_touch(false);
    auto context = _context;
    context.constraints_unresolved = true;
    EXPECT_FALSE(JudgeInstEdit(*_inst, action, context).allowed);
    context.constraints_unresolved = false;
    context.function_family_mismatch = true;
    EXPECT_FALSE(JudgeInstEdit(*_inst, action, context).allowed);
    context.function_family_mismatch = false;
    context.breaks_slew_bound = true;
    EXPECT_FALSE(JudgeInstEdit(*_inst, action, context).allowed);
  }
}

TEST_F(EditAuthorityTestInterface, InstanceTypesOutsideEditWhitelistRemainProtected)
{
  for (const auto type : {InstType::kClockGate, InstType::kFlipFlop, InstType::kLatch, InstType::kClockLogic, InstType::kBoundaryLoad, InstType::kMacroBlock,
                          InstType::kIoPad, InstType::kUnknown}) {
    _inst->set_type(type);
    for (const auto action : {InstEditAction::kMove, InstEditAction::kResize, InstEditAction::kRemove}) {
      EXPECT_FALSE(JudgeInstEdit(*_inst, action, _context).allowed);
    }
  }
}

TEST_F(EditAuthorityTestInterface, FlipFlopIsNeverEditable)
{
  _inst->set_type(InstType::kFlipFlop);
  EXPECT_EQ(JudgeInstEdit(*_inst, InstEditAction::kResize, _context).reason, InstEditReason::kForbiddenTypeSequential);
}

TEST_F(EditAuthorityTestInterface, MacroIsNeverEditable)
{
  _inst->set_type(InstType::kMacroBlock);
  EXPECT_EQ(JudgeInstEdit(*_inst, InstEditAction::kResize, _context).reason, InstEditReason::kForbiddenTypeMacroOrPad);
}

TEST_F(EditAuthorityTestInterface, UnknownTypeDenies)
{
  _inst->set_type(InstType::kUnknown);
  EXPECT_EQ(JudgeInstEdit(*_inst, InstEditAction::kResize, _context).reason, InstEditReason::kForbiddenTypeUnknown);
}

TEST_F(EditAuthorityTestInterface, DontTouchDeniesBothActions)
{
  _inst->set_dont_touch(true);
  for (auto action : {InstEditAction::kResize, InstEditAction::kRemove}) {
    EXPECT_EQ(JudgeInstEdit(*_inst, action, _context).reason, InstEditReason::kForbiddenDontTouch);
  }
}

// size_only means "you may move and resize me, but not delete me".
TEST_F(EditAuthorityTestInterface, SizeOnlyAllowsResizeButNotRemove)
{
  _inst->set_size_only(true);
  EXPECT_TRUE(JudgeInstEdit(*_inst, InstEditAction::kResize, _context).allowed);
  EXPECT_EQ(JudgeInstEdit(*_inst, InstEditAction::kRemove, _context).reason, InstEditReason::kForbiddenSizeOnly);
}

// "No constraint seen" and "no constraint exists" must not be the same state.
TEST_F(EditAuthorityTestInterface, UnresolvedConstraintsDeny)
{
  InstEditContext unresolved = _context;
  unresolved.constraints_unresolved = true;
  EXPECT_EQ(JudgeInstEdit(*_inst, InstEditAction::kResize, unresolved).reason, InstEditReason::kForbiddenDontTouch);
}

TEST_F(EditAuthorityTestInterface, TwoInputPinsCannotBeRemoved)
{
  auto enable = std::make_unique<Pin>("EN", PinType::kIn);
  _inst->add_pin(enable.get());
  EXPECT_EQ(JudgeInstEdit(*_inst, InstEditAction::kRemove, _context).reason, InstEditReason::kForbiddenNotSingleInputOutput);
}

// A single inverting stage removed on its own would flip the clock's polarity, which is functional.
TEST_F(EditAuthorityTestInterface, InverterCannotBeRemovedAlone)
{
  _inst->set_type(InstType::kInverter);
  EXPECT_TRUE(JudgeInstEdit(*_inst, InstEditAction::kResize, _context).allowed);
  EXPECT_EQ(JudgeInstEdit(*_inst, InstEditAction::kRemove, _context).reason, InstEditReason::kForbiddenPolarityFlip);
  _context.inversion_paired = true;
  EXPECT_TRUE(JudgeInstEdit(*_inst, InstEditAction::kRemove, _context).allowed);
}

TEST_F(EditAuthorityTestInterface, MultipleDriversBlockRemoval)
{
  _context.input_driver_count = 2U;
  EXPECT_EQ(JudgeInstEdit(*_inst, InstEditAction::kRemove, _context).reason, InstEditReason::kForbiddenMultipleDrivers);
}

TEST_F(EditAuthorityTestInterface, ConstrainedOutputNetBlocksRemoval)
{
  _context.output_net_is_constrained = true;
  EXPECT_EQ(JudgeInstEdit(*_inst, InstEditAction::kRemove, _context).reason, InstEditReason::kForbiddenNamedNet);
}

TEST_F(EditAuthorityTestInterface, ResizeAcrossFunctionFamilyDenies)
{
  _context.function_family_mismatch = true;
  EXPECT_FALSE(JudgeInstEdit(*_inst, InstEditAction::kResize, _context).allowed);
}

TEST_F(EditAuthorityTestInterface, BoundViolationsDeny)
{
  _context.breaks_cap_bound = true;
  EXPECT_EQ(JudgeInstEdit(*_inst, InstEditAction::kResize, _context).reason, InstEditReason::kForbiddenBreaksCapBound);

  InstEditContext slew = _context;
  slew.breaks_cap_bound = false;
  slew.breaks_slew_bound = true;
  EXPECT_EQ(JudgeInstEdit(*_inst, InstEditAction::kResize, slew).reason, InstEditReason::kForbiddenBreaksSlewBound);

  InstEditContext parent = _context;
  parent.breaks_cap_bound = false;
  parent.breaks_slew_bound = false;
  parent.parent_net_over_bound = true;
  EXPECT_EQ(JudgeInstEdit(*_inst, InstEditAction::kResize, parent).reason, InstEditReason::kForbiddenParentNetOverBound);
}

// A rule that fires earlier must be the one reported: a FIXED gate is reported as fixed, not as a gate,
// so the report tells the reader what to change.
TEST_F(EditAuthorityTestInterface, EarliestRuleWins)
{
  _inst->set_placement_status(PlacementStatus::kFixed);
  _inst->set_type(InstType::kClockGate);
  _context.breaks_cap_bound = true;
  EXPECT_EQ(JudgeInstEdit(*_inst, InstEditAction::kResize, _context).reason, InstEditReason::kForbiddenPlacementFixed);
}

TEST(InstEditReasonTest, EveryReasonHasAName)
{
  for (int raw = static_cast<int>(InstEditReason::kAllowed); raw <= static_cast<int>(InstEditReason::kForbiddenParentNetOverBound); ++raw) {
    const auto* name = ToString(static_cast<InstEditReason>(raw));
    ASSERT_NE(name, nullptr);
    EXPECT_STRNE(name, "forbidden_unknown") << "reason " << raw << " has no distinct name";
  }
}

}  // namespace
}  // namespace icts::test

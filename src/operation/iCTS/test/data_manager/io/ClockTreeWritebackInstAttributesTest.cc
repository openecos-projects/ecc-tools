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
 * @file ClockTreeWritebackInstAttributesTest.cc
 * @author Dawn Li (dawnli619215645@gmail.com)
 * @date 2026-10-20
 * @brief The clock writeback must not edit placement attributes the input DEF already decided.
 */

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <initializer_list>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "ClockTreeWritebackTestFixtures.hh"
#include "IdbCellMaster.h"
#include "IdbDesign.h"
#include "IdbEnum.h"
#include "IdbGeometry.h"
#include "IdbInstance.h"
#include "IdbLayer.h"
#include "IdbLayout.h"
#include "IdbNet.h"
#include "IdbPins.h"
#include "IdbRow.h"
#include "IdbSite.h"
#include "IdbSpecialNet.h"
#include "IdbTerm.h"
#include "IdbUnits.h"
#include "IdbVias.h"
#include "data_manager/adapter/fast_sta/FastSTA.hh"
#include "data_manager/adapter/fast_sta/builder/FastSTABuilder.hh"
#include "data_manager/adapter/fast_sta/clock_tree/FastSTAClockTree.hh"
#include "data_manager/adapter/fast_sta/liberty/FastSTALiberty.hh"
#include "data_manager/adapter/fast_sta/state/FastSTAClockState.hh"
#include "data_manager/adapter/sdc/clock_trace/ClockTrace.hh"
#include "data_manager/config/Config.hh"
#include "data_manager/constraints/ElectricalLimits.hh"
#include "data_manager/constraints/TimingConstraints.hh"
#include "data_manager/design/Clock.hh"
#include "data_manager/design/ClockLayout.hh"
#include "data_manager/design/Design.hh"
#include "data_manager/design/Inst.hh"
#include "data_manager/design/InstEditAuthority.hh"
#include "data_manager/design/Net.hh"
#include "data_manager/design/Pin.hh"
#include "data_manager/io/Wrapper.hh"
#include "dm_config.h"
#include "gtest/gtest.h"
#include "idm.h"
#include "module/synthesis/clustering/ClusterSynthesizer.hh"
#include "module/synthesis/conditioning/ClockConditioner.hh"
#include "module/synthesis/conditioning/ClockGateResize.hh"
#include "module/synthesis/model/RouteEstimator.hh"
#include "module/synthesis/optimization/ClockOptimizer.hh"
#include "module/synthesis/realization/ClockLayoutProjection.hh"
#include "routing/legalization/ClockCellPlacement.hh"

namespace icts_test {
namespace {

using namespace writeback_test_fixtures;

TEST_F(ClockTreeWritebackInstAttributesFixtureInterface, WritebackKeepsAFixedClockPathInstAttribute)
{
  buildPlacedClockPathDesign();
  auto* clock = readTraceClock();
  ASSERT_NE(clock, nullptr);
  ASSERT_TRUE(ownsInst(*clock, "i_mux")) << "the clock mux must be part of the clock model for this test to guard anything";

  const auto summary = _wrapper.writeClocksDetailed(_design, {clock});
  ASSERT_TRUE(summary.success) << summary.reason;

  auto* mux = _idb_design.get_instance_list()->find_instance("i_mux");
  ASSERT_NE(mux, nullptr);
  EXPECT_EQ(mux->get_status(), idb::IdbPlacementStatus::kFixed) << "a fixed cell must stay fixed";
  EXPECT_EQ(mux->get_orient(), idb::IdbOrient::kW_R90) << "the writeback must not rotate a placed cell";
  EXPECT_EQ(mux->get_type(), idb::IdbInstanceType::kNetlist) << "the writeback must not relabel an input cell";
  ASSERT_NE(mux->get_coordinate(), nullptr);
  EXPECT_EQ(mux->get_coordinate()->get_x(), 400) << "a fixed cell keeps the coordinate the floorplan gave it";
  EXPECT_EQ(mux->get_coordinate()->get_y(), 60);
}

TEST_F(ClockTreeWritebackInstAttributesFixtureInterface, WritebackKeepsAPlacedClockPathInstAttribute)
{
  buildPlacedClockPathDesign();
  ASSERT_NE(_mux, nullptr);
  _mux->set_status(idb::IdbPlacementStatus::kPlaced);
  _mux->set_orient(idb::IdbOrient::kFS_MX);

  auto* clock = readTraceClock();
  ASSERT_NE(clock, nullptr);
  ASSERT_TRUE(ownsInst(*clock, "i_mux"));

  const auto summary = _wrapper.writeClocksDetailed(_design, {clock});
  ASSERT_TRUE(summary.success) << summary.reason;

  auto* mux = _idb_design.get_instance_list()->find_instance("i_mux");
  ASSERT_NE(mux, nullptr);
  EXPECT_EQ(mux->get_status(), idb::IdbPlacementStatus::kPlaced);
  EXPECT_EQ(mux->get_orient(), idb::IdbOrient::kFS_MX) << "a mirrored clock-path cell must stay mirrored";
  EXPECT_EQ(mux->get_type(), idb::IdbInstanceType::kNetlist);
  ASSERT_NE(mux->get_coordinate(), nullptr);
  EXPECT_EQ(mux->get_coordinate()->get_x(), 400) << "a cell the clock path already owns keeps its placement";
  EXPECT_EQ(mux->get_coordinate()->get_y(), 60);
}

TEST_F(ClockTreeWritebackInstAttributesFixtureInterface, WritebackPlacesAPreexistingUnplacedClockPathInst)
{
  buildPlacedClockPathDesign();
  ASSERT_NE(_mux, nullptr);
  _mux->set_status(idb::IdbPlacementStatus::kUnplaced);
  _mux->set_orient(idb::IdbOrient::kNone);

  auto* clock = readTraceClock();
  ASSERT_NE(clock, nullptr);
  ASSERT_TRUE(ownsInst(*clock, "i_mux"));

  const auto summary = _wrapper.writeClocksDetailed(_design, {clock});
  ASSERT_TRUE(summary.success) << summary.reason;

  auto* mux = _idb_design.get_instance_list()->find_instance("i_mux");
  ASSERT_NE(mux, nullptr);
  // A cell the input left unplaced still has to carry the clock, so the writeback resolves its
  // placement rather than leaving a dangling object in the written DEF.
  EXPECT_EQ(mux->get_status(), idb::IdbPlacementStatus::kPlaced);
  EXPECT_EQ(mux->get_orient(), idb::IdbOrient::kN_R0) << "an unoriented cell gets the single legal fallback";
}

TEST_F(ClockTreeWritebackInstAttributesFixtureInterface, FailedWritebackRestoresAPreexistingUnplacedClockPathInst)
{
  buildPlacedClockPathDesign();
  _mux->set_status(idb::IdbPlacementStatus::kUnplaced);
  _mux->set_orient(idb::IdbOrient::kNone);
  auto* clock = readTraceClock();
  ASSERT_NE(clock, nullptr);
  auto* generated = addCanonicalBuffer(*clock);
  ASSERT_NE(generated, nullptr);
  generated->set_orientation(std::nullopt);

  const auto result = _wrapper.writeClocksDetailed(_design, {clock});
  EXPECT_FALSE(result.success);
  EXPECT_TRUE(result.idb_clock_tree_restored);
  EXPECT_EQ(_mux->get_status(), idb::IdbPlacementStatus::kUnplaced);
  EXPECT_EQ(_mux->get_orient(), idb::IdbOrient::kNone);
  EXPECT_EQ(_mux->get_coordinate()->get_x(), 400);
  EXPECT_EQ(_mux->get_coordinate()->get_y(), 60);
  EXPECT_EQ(instPin(_mux, "A1")->get_net()->get_net_name(), "clk");
  EXPECT_EQ(_idb_design.get_instance_list()->find_instance("cts_oriented"), nullptr);
}

TEST_F(ClockTreeWritebackInstAttributesFixtureInterface, WritebackPromotesUnroutedSignalClockNetToClockAndRestoresOnFailure)
{
  buildPlacedClockPathDesign();
  auto* root_net = _idb_design.get_net_list()->find_net("clk");
  ASSERT_NE(root_net, nullptr);
  root_net->set_connect_type(idb::IdbConnectType::kSignal);

  auto* clock = readTraceClock();
  ASSERT_NE(clock, nullptr);
  auto* generated = addCanonicalBuffer(*clock);
  ASSERT_NE(generated, nullptr);
  generated->set_orientation(std::nullopt);

  const auto failed = _wrapper.writeClocksDetailed(_design, {clock});
  EXPECT_FALSE(failed.success);
  EXPECT_TRUE(failed.idb_clock_tree_restored);
  EXPECT_EQ(root_net->get_connect_type(), idb::IdbConnectType::kSignal);

  generated->set_orientation(icts::CellOrientation::kFS);
  const auto succeeded = _wrapper.writeClocksDetailed(_design, {clock});
  ASSERT_TRUE(succeeded.success) << succeeded.reason;
  EXPECT_EQ(root_net->get_connect_type(), idb::IdbConnectType::kClock);
}

TEST_F(ClockTreeWritebackInstAttributesFixtureInterface, WritebackPublishesCanonicalMirroredPinsAndPreservesOriginalPose)
{
  buildPlacedClockPathDesign();
  auto* clock = readTraceClock();
  ASSERT_NE(clock, nullptr);
  ASSERT_NE(addCanonicalBuffer(*clock), nullptr);
  const auto summary = _wrapper.writeClocksDetailed(_design, {clock});
  ASSERT_TRUE(summary.success) << summary.reason;
  auto* written = _idb_design.get_instance_list()->find_instance("cts_oriented");
  ASSERT_NE(written, nullptr);
  EXPECT_EQ(written->get_orient(), idb::IdbOrient::kFS_MX);
  EXPECT_EQ(written->get_coordinate()->get_x(), 1000);
  EXPECT_EQ(written->get_coordinate()->get_y(), 2000);
  EXPECT_EQ(written->get_pin_by_term("A")->get_average_coordinate()->get_x(), 1020);
  EXPECT_EQ(written->get_pin_by_term("A")->get_average_coordinate()->get_y(), 2370);
  EXPECT_EQ(written->get_pin_by_term("Y")->get_average_coordinate()->get_y(), 2300);
  EXPECT_EQ(_mux->get_orient(), idb::IdbOrient::kW_R90);
  EXPECT_EQ(_mux->get_status(), idb::IdbPlacementStatus::kFixed);
  EXPECT_EQ(_mux->get_coordinate()->get_x(), 400);
  EXPECT_EQ(_mux->get_coordinate()->get_y(), 60);
}

TEST_F(ClockTreeWritebackInstAttributesFixtureInterface, MissingCanonicalOrientationRejectsWithoutPartialPublication)
{
  buildPlacedClockPathDesign();
  auto* clock = readTraceClock();
  ASSERT_NE(clock, nullptr);
  auto* inst = addCanonicalBuffer(*clock);
  ASSERT_NE(inst, nullptr);
  inst->set_orientation(std::nullopt);
  const auto summary = _wrapper.writeClocksDetailed(_design, {clock});
  EXPECT_FALSE(summary.success);
  EXPECT_EQ(_idb_design.get_instance_list()->find_instance("cts_oriented"), nullptr);
  EXPECT_EQ(_idb_design.get_net_list()->find_net("cts_oriented_net"), nullptr);
  EXPECT_EQ(_mux->get_orient(), idb::IdbOrient::kW_R90);
  EXPECT_EQ(_mux->get_status(), idb::IdbPlacementStatus::kFixed);
}

TEST_F(ClockTreeWritebackInstAttributesFixtureInterface, NormalizedMuxAndAbsorbedStageWriteWithBothNonClockPinsIntact)
{
  buildPlacedClockPathDesign();
  _mux->set_status(idb::IdbPlacementStatus::kPlaced);
  auto* clock = readTraceClock();
  ASSERT_NE(clock, nullptr);
  addInputBuffer(*clock);
  resolveEditConstraints();
  auto* buffer = _design.findInst("input_buffer");
  auto* retired = _design.findNet("mux_internal");
  ASSERT_NE(buffer, nullptr);
  ASSERT_NE(retired, nullptr);
  ASSERT_TRUE(_design.absorbPreexistingClockBuffer(*clock, *buffer, *retired, {.input_driver_count = 1}));
  ASSERT_TRUE(_design.rebuildClockDAG());
  ASSERT_TRUE(moveAndResizeMux(*clock));
  const auto copy = _design.clone();
  ASSERT_TRUE(copy->edit_constraints_resolved());
  EXPECT_TRUE(copy->preexisting_clock_edits().absorbsPin("input_buffer/A"));
  EXPECT_TRUE(copy->preexisting_clock_edits().absorbed_preexisting_net_names.contains("mux_internal"));
  EXPECT_EQ(icts::Design::getPinFullName(copy->findNet("mux_out")->get_driver()), "i_mux/Z");
  const auto result = _wrapper.writeClocksDetailed(_design, {clock});
  ASSERT_TRUE(result.success) << result.reason;
  EXPECT_EQ(_mux->get_cell_master()->get_name(), "MUX2_X2");
  EXPECT_EQ(_mux->get_coordinate()->get_x(), 900);
  EXPECT_EQ(_mux->get_coordinate()->get_y(), 200);
  EXPECT_EQ(_mux->get_orient(), idb::IdbOrient::kN_R0);
  EXPECT_EQ(instPin(_mux, "A2")->get_net()->get_net_name(), "clk_alt");
  EXPECT_EQ(instPin(_mux, "S")->get_net()->get_net_name(), "select");
  EXPECT_EQ(instPin(_mux, "Z")->get_net()->get_net_name(), "mux_out");
  EXPECT_EQ(_idb_design.get_net_list()->find_net("mux_internal"), nullptr);
  EXPECT_EQ(_idb_design.get_instance_list()->find_instance("input_buffer"), nullptr);
}

TEST_F(ClockTreeWritebackInstAttributesFixtureInterface, AbsorptionDeniesUnresolvedFixedProtectedAndConstrainedStages)
{
  buildPlacedClockPathDesign();
  auto* clock = readTraceClock();
  ASSERT_NE(clock, nullptr);
  addInputBuffer(*clock);
  auto* buffer = _design.findInst("input_buffer");
  auto* retired = _design.findNet("mux_internal");
  ASSERT_NE(buffer, nullptr);
  ASSERT_NE(retired, nullptr);
  const icts::InstEditContext context{.input_driver_count = 1};
  EXPECT_FALSE(_design.absorbPreexistingClockBuffer(*clock, *buffer, *retired, context));
  resolveEditConstraints();
  buffer->set_placement_status(icts::PlacementStatus::kFixed);
  EXPECT_FALSE(_design.absorbPreexistingClockBuffer(*clock, *buffer, *retired, context));
  buffer->set_placement_status(icts::PlacementStatus::kPlaced);
  buffer->set_dont_touch(true);
  EXPECT_FALSE(_design.absorbPreexistingClockBuffer(*clock, *buffer, *retired, context));
  buffer->set_dont_touch(false);
  buffer->set_type(icts::InstType::kInverter);
  EXPECT_FALSE(_design.absorbPreexistingClockBuffer(*clock, *buffer, *retired, context));
  buffer->set_type(icts::InstType::kBuffer);
  icts::SdcClockData constraints;
  constraints.edit_constraints_resolved = true;
  constraints.constrained_nets.insert("mux_internal");
  _design.applyEditConstraints(constraints);
  EXPECT_FALSE(_design.absorbPreexistingClockBuffer(*clock, *buffer, *retired, context));
  EXPECT_EQ(_design.findInst("input_buffer"), buffer);
  EXPECT_EQ(_design.findNet("mux_internal"), retired);
}

TEST_F(ClockTreeWritebackInstAttributesFixtureInterface, FailureAfterAuthorizedMuxEditRestoresMasterPoseAndConnections)
{
  buildPlacedClockPathDesign();
  _mux->set_status(idb::IdbPlacementStatus::kPlaced);
  auto* clock = readTraceClock();
  ASSERT_NE(clock, nullptr);
  resolveEditConstraints();
  ASSERT_TRUE(moveAndResizeMux(*clock));
  auto* generated = addCanonicalBuffer(*clock);
  ASSERT_NE(generated, nullptr);
  generated->set_orientation(std::nullopt);
  const auto result = _wrapper.writeClocksDetailed(_design, {clock});
  ASSERT_FALSE(result.success);
  EXPECT_TRUE(result.idb_clock_tree_restored);
  EXPECT_EQ(_mux->get_cell_master()->get_name(), "MUX2_X1");
  EXPECT_EQ(_mux->get_coordinate()->get_x(), 400);
  EXPECT_EQ(_mux->get_coordinate()->get_y(), 60);
  EXPECT_EQ(_mux->get_orient(), idb::IdbOrient::kW_R90);
  EXPECT_EQ(_mux->get_status(), idb::IdbPlacementStatus::kPlaced);
  EXPECT_EQ(instPin(_mux, "A1")->get_net()->get_net_name(), "clk");
  EXPECT_EQ(instPin(_mux, "A2")->get_net()->get_net_name(), "clk_alt");
  EXPECT_EQ(instPin(_mux, "S")->get_net()->get_net_name(), "select");
  EXPECT_EQ(instPin(_mux, "Z")->get_net()->get_net_name(), "mux_out");
}

TEST_F(ClockTreeWritebackInstAttributesFixtureInterface, RejectsMovingRoutedEndpointToEarlierUnroutedNetBeforeWriting)
{
  buildPlacedClockPathDesign();
  ASSERT_TRUE(_idb_design.renameNet(_idb_design.get_net_list()->find_net("clk"), "a"));
  ASSERT_TRUE(_idb_design.renameNet(_idb_design.get_net_list()->find_net("mux_out"), "z"));
  auto* clock = readTraceClock("a", "z");
  ASSERT_NE(clock, nullptr);
  auto* a = _design.findNet("a");
  auto* z = _design.findNet("z");
  auto* endpoint = _design.findPin("ff_a/CLK");
  ASSERT_NE(a, nullptr);
  ASSERT_NE(z, nullptr);
  ASSERT_NE(endpoint, nullptr);
  auto* idb_a = _idb_design.get_net_list()->find_net("a");
  auto* idb_z = _idb_design.get_net_list()->find_net("z");
  auto* idb_endpoint = instPin(_idb_design.get_instance_list()->find_instance("ff_a"), "CLK");
  ASSERT_NE(idb_endpoint, nullptr);
  auto* wire = idb_z->get_wire_list()->add_wire();
  ASSERT_NE(wire, nullptr);
  const auto original_a = idb_a->get_instance_pin_list()->get_pin_list();
  const auto original_z = idb_z->get_instance_pin_list()->get_pin_list();
  ASSERT_EQ(idb_endpoint->get_net(), idb_z);

  auto loads = z->get_loads();
  ASSERT_EQ(std::erase(loads, endpoint), 1U);
  z->set_loads(loads);
  a->add_load(endpoint);
  endpoint->set_net(a);

  const auto write = _wrapper.writeClocksDetailed(_design, {clock});
  EXPECT_FALSE(write.success);
  EXPECT_FALSE(write.idb_clock_tree_restored);
  EXPECT_EQ(write.reason, "clock_tree_routed_preexisting_net_rewire_forbidden");
  EXPECT_EQ(write.failed_net, "z");
  EXPECT_EQ(idb_a->get_instance_pin_list()->get_pin_list(), original_a);
  EXPECT_EQ(idb_z->get_instance_pin_list()->get_pin_list(), original_z);
  EXPECT_EQ(idb_endpoint->get_net(), idb_z);
  ASSERT_EQ(idb_z->get_wire_list()->get_wire_list().size(), 1U);
  EXPECT_EQ(idb_z->get_wire_list()->get_wire_list().front(), wire);
}

TEST_F(ClockTreeWritebackInstAttributesFixtureInterface, EarlierClockNetSplitRestoresSourcePinsOnFailureAndPreservesMembershipOrderOnRetry)
{
  buildPlacedClockPathDesign();
  auto* clock = readTraceClock();
  ASSERT_NE(clock, nullptr);
  ASSERT_NE(addCanonicalBuffer(*clock), nullptr);
  auto* input_net = _idb_design.get_net_list()->find_net("mux_out");
  auto* modeled_source = _design.findNet("mux_out");
  auto* first_sink = _idb_design.get_instance_list()->find_instance("ff_a");
  auto* first_clock_pin = instPin(first_sink, "CLK");
  auto* second_clock_pin = instPin(_idb_design.get_instance_list()->find_instance("ff_b"), "CLK");
  auto* kept_pin = first_sink->addPin("KEEP");
  auto* kept_term = first_sink->get_cell_master()->add_term("KEEP");
  kept_term->set_direction(idb::IdbConnectDirection::kInput);
  kept_pin->set_term(kept_term);
  ASSERT_TRUE(_idb_design.connectPinToNet(kept_pin, input_net));
  auto* modeled_sink = _design.findPin("ff_a/CLK")->get_inst();
  auto* modeled_kept = _design.commitPin(std::make_unique<icts::Pin>("KEEP", icts::PinType::kIn, icts::Point<int>{1200, 0}, modeled_sink));
  ASSERT_NE(modeled_kept, nullptr);
  modeled_sink->add_pin(modeled_kept);
  modeled_kept->set_net(modeled_source);
  modeled_source->add_ignore_load(modeled_kept);

  auto* data_net = _idb_design.createOrFindNet("unchanged_data", idb::IdbConnectType::kSignal);
  ASSERT_TRUE(_idb_design.connectPinToNet(second_clock_pin, data_net));
  const auto before_pins = input_net->get_instance_pin_list()->get_pin_list();
  const auto before_insts = input_net->get_instance_list()->get_instance_list();
  const auto data_pins = data_net->get_instance_pin_list()->get_pin_list();
  const auto data_insts = data_net->get_instance_list()->get_instance_list();
  const auto failed = _wrapper.writeClocksDetailed(_design, {clock});
  EXPECT_FALSE(failed.success);
  EXPECT_TRUE(failed.idb_clock_tree_restored);
  EXPECT_EQ(failed.failed_net, "mux_out");
  EXPECT_EQ(failed.reason, "clock_tree_pin_current_net_out_of_scope");
  EXPECT_EQ(input_net->get_instance_pin_list()->get_pin_list(), before_pins);
  EXPECT_EQ(input_net->get_instance_list()->get_instance_list(), before_insts);
  EXPECT_EQ(first_clock_pin->get_net(), input_net);
  EXPECT_EQ(kept_pin->get_net(), input_net);
  EXPECT_EQ(second_clock_pin->get_net(), data_net);
  EXPECT_EQ(data_net->get_instance_pin_list()->get_pin_list(), data_pins);
  EXPECT_EQ(data_net->get_instance_list()->get_instance_list(), data_insts);
  EXPECT_EQ(_idb_design.get_net_list()->find_net("cts_oriented_net"), nullptr);

  ASSERT_TRUE(_idb_design.connectPinToNet(second_clock_pin, input_net));
  const auto write = _wrapper.writeClocksDetailed(_design, {clock});
  ASSERT_TRUE(write.success) << write.reason;
  auto* buffer = _idb_design.get_instance_list()->find_instance("cts_oriented");
  auto* split = _idb_design.get_net_list()->find_net("cts_oriented_net");
  ASSERT_NE(buffer, nullptr);
  ASSERT_NE(split, nullptr);
  const auto split_pins = std::vector{instPin(buffer, "Y"), first_clock_pin};
  const auto retained_pins = std::vector{instPin(_mux, "Z"), second_clock_pin, instPin(buffer, "A"), kept_pin};
  const auto retained_insts = std::vector{_mux, second_clock_pin->get_instance(), buffer, first_sink};
  EXPECT_EQ(split->get_instance_pin_list()->get_pin_list(), split_pins);
  EXPECT_EQ(input_net->get_instance_pin_list()->get_pin_list(), retained_pins);
  EXPECT_EQ(input_net->get_instance_list()->get_instance_list(), retained_insts);
  EXPECT_EQ(kept_pin->get_net(), input_net);
  EXPECT_EQ(instPin(_mux, "S")->get_net()->get_net_name(), "select");
  EXPECT_TRUE(data_net->get_instance_pin_list()->get_pin_list().empty());

  const auto repeated = _wrapper.writeClocksDetailed(_design, {clock});
  ASSERT_TRUE(repeated.success) << repeated.reason;
  EXPECT_EQ(repeated.inserted_inst_count, 0U);
  EXPECT_EQ(repeated.inserted_net_count, 0U);
  EXPECT_EQ(split->get_instance_pin_list()->get_pin_list(), split_pins);
  EXPECT_EQ(input_net->get_instance_pin_list()->get_pin_list(), retained_pins);
  EXPECT_EQ(input_net->get_instance_list()->get_instance_list(), retained_insts);
}

TEST_F(ClockTreeWritebackInstAttributesFixtureInterface, MultipleClocksKeepMuxBranchAlternateInputAndControlOrder)
{
  buildPlacedClockPathDesign();
  ASSERT_NE(readTraceClock("clk", "mux_out", true), nullptr);
  const auto clocks = _design.get_clocks();
  ASSERT_EQ(clocks.size(), 2U);
  auto* branch = _idb_design.get_net_list()->find_net("mux_out");
  auto* alternate = _idb_design.get_net_list()->find_net("clk_alt");
  auto* select = _idb_design.get_net_list()->find_net("select");
  const auto branch_pins = branch->get_instance_pin_list()->get_pin_list();
  const auto branch_insts = branch->get_instance_list()->get_instance_list();
  const auto alternate_pins = alternate->get_instance_pin_list()->get_pin_list();
  const auto alternate_insts = alternate->get_instance_list()->get_instance_list();
  const auto control_pins = select->get_instance_pin_list()->get_pin_list();
  const auto control_insts = select->get_instance_list()->get_instance_list();
  const auto write = _wrapper.writeClocksDetailed(_design, clocks);
  ASSERT_TRUE(write.success) << write.reason;
  EXPECT_EQ(branch->get_instance_pin_list()->get_pin_list(), branch_pins);
  EXPECT_EQ(branch->get_instance_list()->get_instance_list(), branch_insts);
  EXPECT_EQ(alternate->get_instance_pin_list()->get_pin_list(), alternate_pins);
  EXPECT_EQ(alternate->get_instance_list()->get_instance_list(), alternate_insts);
  EXPECT_EQ(select->get_instance_pin_list()->get_pin_list(), control_pins);
  EXPECT_EQ(select->get_instance_list()->get_instance_list(), control_insts);
  EXPECT_EQ(instPin(_mux, "A2")->get_net(), alternate);
  EXPECT_EQ(instPin(_mux, "S")->get_net(), select);
}

TEST_F(ClockTreeWritebackInstAttributesFixtureInterface, RejectsAuthorizedMuxMasterAndPoseEditOnRoutedSelectNet)
{
  buildPlacedClockPathDesign();
  _mux->set_status(idb::IdbPlacementStatus::kPlaced);
  auto* clock = readTraceClock();
  ASSERT_NE(clock, nullptr);
  resolveEditConstraints();
  ASSERT_TRUE(moveAndResizeMux(*clock));
  auto* select = _idb_design.get_net_list()->find_net("select");
  ASSERT_NE(select->get_wire_list()->add_wire(), nullptr);
  auto* select_pin = instPin(_mux, "S");

  const auto write = _wrapper.writeClocksDetailed(_design, {clock});
  EXPECT_FALSE(write.success);
  EXPECT_FALSE(write.idb_clock_tree_restored);
  EXPECT_EQ(write.reason, "clock_tree_routed_preexisting_inst_edit_forbidden");
  EXPECT_EQ(write.failed_net, "select");
  EXPECT_EQ(_mux->get_cell_master()->get_name(), "MUX2_X1");
  EXPECT_EQ(_mux->get_coordinate()->get_x(), 400);
  EXPECT_EQ(_mux->get_coordinate()->get_y(), 60);
  EXPECT_EQ(_mux->get_orient(), idb::IdbOrient::kW_R90);
  EXPECT_EQ(instPin(_mux, "S"), select_pin);
  EXPECT_EQ(instPin(_mux, "S")->get_net(), select);
}

TEST_F(ClockTreeWritebackInstAttributesFixtureInterface, UnauthorizedMuxPoseChangeFails)
{
  buildPlacedClockPathDesign();
  _mux->set_status(idb::IdbPlacementStatus::kPlaced);
  auto* clock = readTraceClock();
  ASSERT_NE(clock, nullptr);
  _design.findInst("i_mux")->set_location({900, 200});
  EXPECT_FALSE(_wrapper.writeClocksDetailed(_design, {clock}).success);
  EXPECT_EQ(_mux->get_coordinate()->get_x(), 400);
}

TEST_F(ClockGateResizeFixture, FixedGateRejectsResizeAndUnauthorizedWriteback)
{
  ASSERT_NO_FATAL_FAILURE(buildGate(true));
  _gate->set_status(idb::IdbPlacementStatus::kFixed);
  _built->findInst("gate")->set_placement_status(icts::PlacementStatus::kFixed);
  EXPECT_EQ(resize(), 0U);
  EXPECT_TRUE(_built->preexisting_clock_edits().gate_resizes.empty());
  EXPECT_EQ(_built->findInst("gate")->get_cell_master(), _old_master);
  _built->findInst("gate")->set_cell_master(_new_master);
  EXPECT_FALSE(_wrapper.writeClocksDetailed(*_built, _built->get_clocks()).success);
  EXPECT_EQ(_gate->get_cell_master()->get_name(), _old_master);
  EXPECT_EQ(_gate->get_status(), idb::IdbPlacementStatus::kFixed);
}

TEST_F(ClockGateResizeFixture, CoverAndDontTouchGateRejectResize)
{
  ASSERT_NO_FATAL_FAILURE(buildGate(false));
  _gate->set_status(idb::IdbPlacementStatus::kCover);
  _built->findInst("gate")->set_placement_status(icts::PlacementStatus::kCover);
  EXPECT_EQ(resize(), 0U);
  _gate->set_status(idb::IdbPlacementStatus::kPlaced);
  _built->findInst("gate")->set_placement_status(icts::PlacementStatus::kPlaced);
  _built->findInst("gate")->set_dont_touch(true);
  EXPECT_EQ(resize(), 0U);
  EXPECT_TRUE(_built->preexisting_clock_edits().gate_resizes.empty());
  EXPECT_EQ(_built->findInst("gate")->get_cell_master(), _old_master);
}

TEST_F(ClockGateResizeFixture, CompatibilityRejectsWrongFootprintVtPinsFunctionAndDontUse)
{
  ASSERT_NO_FATAL_FAILURE(buildGate(false));
  EXPECT_EQ(_wrapper.queryClockResizeMasters(_old_master, "C", "Y"), std::vector<std::string>{_new_master});
}

TEST_F(ClockGateResizeFixture, AllowsInteriorRailTapsAndRejectsAnOffsetAbutment)
{
  ASSERT_NO_FATAL_FAILURE(buildGate(false));
  auto* layer = _layout.get_layers()->find_layer("M1");
  auto* masters = _layout.get_cell_master_list();
  auto* original = masters->find_cell_master(_old_master);
  auto* replacement = masters->find_cell_master(_new_master);
  const auto add_rail = [&](idb::IdbCellMaster& master, int rail_top) {
    auto* metal = master.findTerm("VP")->add_port()->add_layer_shape();
    metal->set_layer(layer);
    metal->add_rect(0, 5, static_cast<int>(master.get_width()), rail_top);
    return metal;
  };
  add_rail(*original, 10);
  auto* candidate_rail = add_rail(*replacement, 10);
  candidate_rail->add_rect(15, 8, 25, 20);
  EXPECT_EQ(_wrapper.queryClockResizeMasters(_old_master, "C", "Y"), std::vector<std::string>{_new_master});

  candidate_rail->add_rect(-15, 5, 15, 20);
  EXPECT_TRUE(_wrapper.queryClockResizeMasters(_old_master, "C", "Y").empty());
}

TEST_F(ClockGateResizeFixture, JointCombinationalGateResizeMeasuresComposedChecksAndWritesBack)
{
  ASSERT_NO_FATAL_FAILURE(buildGate(false));
  ASSERT_EQ(resize(), 1U);
  const auto& edits = _built->preexisting_clock_edits();
  ASSERT_EQ(edits.gate_resizes.size(), 1U);
  EXPECT_EQ(edits.gate_resizes.front().resized_instances, (std::vector<std::string>{"gate", "upstream"}));
  ASSERT_NO_FATAL_FAILURE(compareCold(false));
  ASSERT_NO_FATAL_FAILURE(writeAndCheck(false));
}

TEST_F(ClockGateResizeFixture, MixedControlSkipsUnconstrainedInputAndKeepsSynchronousChecks)
{
  ASSERT_NO_FATAL_FAILURE(buildGate(false, false, false, false, {}, MixedControl::kUnconstrained));
  ASSERT_EQ(resize(), 1U);
  ASSERT_NO_FATAL_FAILURE(compareCold(false));
  ASSERT_NO_FATAL_FAILURE(writeAndCheck(false));
}

TEST_F(ClockGateResizeFixture, MixedControlWithInputDelayRequiresTimingReference)
{
  ASSERT_NO_FATAL_FAILURE(buildGate(false, false, false, false, {}, MixedControl::kInputDelay));
  EXPECT_EQ(resize(), 0U);
  EXPECT_TRUE(_built->preexisting_clock_edits().inst_edits.empty());
}

TEST_F(ClockGateResizeFixture, MixedControlStillRejectsSynchronousHoldViolation)
{
  ASSERT_NO_FATAL_FAILURE(buildGate(false, false, false, false, {}, MixedControl::kHoldViolation));
  const icts::FastStaGateResizeTarget target{.clock_pin = "gate/C",
                                             .output_pin = "gate/Y",
                                             .control_pins = {"gate/E"},
                                             .combinational_active_clock_level = false,
                                             .combinational_active_control_level = false,
                                             .changed_instances = {"gate", "upstream"}};
  ASSERT_TRUE(_sta.hasCombinationalClockGateTiming(_source, target));
  EXPECT_FALSE(_sta.measureClockGateResize(_source, target));
  EXPECT_EQ(resize(), 0U);
  EXPECT_TRUE(_built->preexisting_clock_edits().inst_edits.empty());
}

TEST_F(ClockGateResizeFixture, GateOnlyResizeCanChangeInputLoadWithFixedUpstreamInverter)
{
  ASSERT_NO_FATAL_FAILURE(buildGate(false));
  _upstream->set_status(idb::IdbPlacementStatus::kFixed);
  _built->findInst("upstream")->set_placement_status(icts::PlacementStatus::kFixed);
  const auto original_master = _built->findInst("upstream")->get_cell_master();
  const auto origin = _built->findInst("upstream")->get_location();

  ASSERT_EQ(resize(), 1U);
  const auto& receipts = _built->preexisting_clock_edits().gate_resizes;
  ASSERT_EQ(receipts.size(), 1U);
  EXPECT_EQ(receipts.front().resized_instances, std::vector<std::string>{"gate"});
  const auto write = _wrapper.writeClocksDetailed(*_built, _built->get_clocks());
  ASSERT_TRUE(write.success) << write.reason;
  EXPECT_EQ(_gate->get_cell_master()->get_name(), _new_master);
  EXPECT_EQ(_upstream->get_cell_master()->get_name(), original_master);
  EXPECT_EQ(_upstream->get_status(), idb::IdbPlacementStatus::kFixed);
  EXPECT_EQ(_upstream->get_coordinate()->get_x(), origin.get_x());
  EXPECT_EQ(_upstream->get_coordinate()->get_y(), origin.get_y());
}

TEST_F(ClockGateResizeFixture, GateResizeCertifiesBaselineWithExtrapolatedClockArc)
{
  ASSERT_NO_FATAL_FAILURE(buildGate(false));
  // The original inverter delivers 0.08 ns. The original gate's C -> Y
  // delay and transition tables end at 0.02 ns on the input-slew axis.
  _upstream->set_status(idb::IdbPlacementStatus::kFixed);
  _built->findInst("upstream")->set_placement_status(icts::PlacementStatus::kFixed);
  ASSERT_EQ(resize(), 1U);
  const auto& receipts = _built->preexisting_clock_edits().gate_resizes;
  ASSERT_EQ(receipts.size(), 1U);
  EXPECT_EQ(receipts.front().resized_instances, std::vector<std::string>{"gate"});
  EXPECT_EQ(_built->findInst("gate")->get_cell_master(), _new_master);
  ASSERT_NO_FATAL_FAILURE(compareCold(false));
}

TEST_F(ClockGateResizeFixture, UpstreamOnlyResizeWritesBackWithGateUnchanged)
{
  ASSERT_NO_FATAL_FAILURE(buildGate(false, false, true));
  ASSERT_TRUE(_wrapper.queryClockResizeMasters(_old_master, "C", "Y").empty());
  ASSERT_EQ(resize(), 1U);
  const auto& receipts = _built->preexisting_clock_edits().gate_resizes;
  ASSERT_EQ(receipts.size(), 1U);
  EXPECT_EQ(receipts.front().gate, "gate");
  EXPECT_EQ(receipts.front().resized_instances, std::vector<std::string>{"upstream"});

  const auto write = _wrapper.writeClocksDetailed(*_built, _built->get_clocks());
  ASSERT_TRUE(write.success) << write.reason;
  EXPECT_EQ(_gate->get_cell_master()->get_name(), _old_master);
  EXPECT_EQ(_upstream->get_cell_master()->get_name(), "INV_FAST_REPLACEMENT");
  EXPECT_EQ(instPin(_upstream, "Y")->get_net()->get_net_name(), "pre_gate");
}

TEST_F(ClockGateResizeFixture, WritebackRejectsResizeOutsideTheGateChain)
{
  ASSERT_NO_FATAL_FAILURE(buildGate(false));
  ASSERT_EQ(resize(), 1U);
  ASSERT_TRUE(_built->preexisting_clock_edits().inst_edits.contains("upstream"));
  auto* gate_input = _built->findPin("gate/C");
  auto* old_net = gate_input->get_net();
  auto* root = _built->findNet("root");
  old_net->set_loads({});
  root->add_load(gate_input);
  gate_input->set_net(root);
  ASSERT_TRUE(_built->rebuildClockDAG());

  const auto write = _wrapper.writeClocksDetailed(*_built, _built->get_clocks());
  EXPECT_FALSE(write.success);
  EXPECT_EQ(write.reason, "clock_source_edit_manifest_conflict");
  EXPECT_EQ(_gate->get_cell_master()->get_name(), _old_master);
  EXPECT_EQ(_upstream->get_cell_master()->get_name(), "INV_ORIGINAL");
}

TEST_F(ClockGateResizeFixture, IntegratedGateUsesNativeChecksAndPreservesTestPin)
{
  ASSERT_NO_FATAL_FAILURE(buildGate(true));
  const auto compatible = _wrapper.queryClockResizeMasters(_old_master, "C", "Y");
  EXPECT_EQ(std::ranges::find(compatible, "ICG_BAD_STATE"), compatible.end());
  ASSERT_EQ(resize(), 1U);
  ASSERT_NO_FATAL_FAILURE(compareCold(true));
  ASSERT_NO_FATAL_FAILURE(writeAndCheck(true));
}

TEST_F(ClockGateResizeFixture, ExpandingGateLegalizesTheGeneratedFirstClockStage)
{
  ASSERT_NO_FATAL_FAILURE(buildGate(false, false, false, true));
  ASSERT_EQ(resize(), 1U);
  ASSERT_EQ(_built->preexisting_clock_edits().gate_resizes.size(), 1U);
  const auto& moves = _built->preexisting_clock_edits().gate_resizes.front().buffer_moves;
  ASSERT_EQ(moves.size(), 1U);
  EXPECT_EQ(moves.front().inst_name, "cts_stage");
  EXPECT_NE(moves.front().original_origin, moves.front().new_origin);
  ASSERT_NO_FATAL_FAILURE(compareCold(false));
  ASSERT_NO_FATAL_FAILURE(writeAndCheck(false));
}

TEST_F(ClockGateResizeFixture, RowDisplacementMovesOnlyConflictingPlacedStandardCells)
{
  ASSERT_NO_FATAL_FAILURE(buildGate(false, false, false, true));
  auto* stage = _built->findInst("cts_stage");
  const icts::Point<int> displacement{300, 0};
  stage->set_location(stage->get_location() + displacement);
  for (auto* pin : stage->get_pins()) {
    pin->set_location(pin->get_location() + displacement);
  }
  auto* master = _layout.get_cell_master_list()->find_cell_master("REPEATER");
  auto* neighbor = addInstance("neighbor", master, 900, 500);
  ASSERT_TRUE(_idb_design.placeInstance("neighbor", 900, 500, idb::IdbOrient::kN_R0, idb::IdbPlacementStatus::kPlaced));
  connect("neighbor_in", {instPin(neighbor, "A")});
  connect("neighbor_out", {instPin(neighbor, "Y")});
  const icts::PreexistingInstEdit target{.inst_name = "gate",
                                         .original_master = _old_master,
                                         .new_master = _new_master,
                                         .original_location = {500, 500},
                                         .new_location = {500, 500},
                                         .original_orientation = icts::CellOrientation::kN,
                                         .new_orientation = icts::CellOrientation::kN};
  icts::ClockPlacementCache cache;
  const auto plan = icts::PlanClockGateResizePlacement(*_built, _wrapper, std::span(&target, 1U), true, cache);
  ASSERT_TRUE(plan.has_value());
  ASSERT_EQ(plan->size(), 2U);
  EXPECT_EQ(plan->front().new_location, target.original_location);
  EXPECT_TRUE(plan->back().placement_only);
  EXPECT_EQ(plan->back().inst_name, "neighbor");
  EXPECT_EQ(plan->back().new_location, (icts::Point<int>{1000, 500}));
  EXPECT_EQ(neighbor->get_coordinate()->get_x(), 900);
  EXPECT_TRUE(_built->preexisting_clock_edits().inst_edits.empty());

  neighbor->set_status(idb::IdbPlacementStatus::kFixed);
  cache.release();
  EXPECT_FALSE(icts::PlanClockGateResizePlacement(*_built, _wrapper, std::span(&target, 1U), true, cache));
  EXPECT_EQ(neighbor->get_coordinate()->get_x(), 900);
  EXPECT_EQ(_gate->get_cell_master()->get_name(), _old_master);
  EXPECT_TRUE(_built->preexisting_clock_edits().inst_edits.empty());
}

TEST_F(ClockGateResizeFixture, ExpandsOpenSiteWindowForTwoWidenedClockCells)
{
  ASSERT_NO_FATAL_FAILURE(buildGate(false));
  auto* next_gate = _layout.get_cell_master_list()->find_cell_master(_new_master);
  next_gate->set_width(200);
  auto* next_inv = _layout.get_cell_master_list()->find_cell_master("INV_REPLACEMENT");
  next_inv->set_width(300);
  auto* occupied = _layout.get_cell_master_list()->find_cell_master("REPEATER");
  for (int y = 300; y <= 750; y += 50) {
    for (int x = 0; x <= 900; x += 100) {
      if (y == 500 && (x == 300 || x == 500 || x == 900)) {
        continue;
      }
      const auto name = "occupant_" + std::to_string(x) + "_" + std::to_string(y);
      addInstance(name, occupied, x, y);
      ASSERT_TRUE(_idb_design.placeInstance(name, x, y, idb::IdbOrient::kN_R0, idb::IdbPlacementStatus::kFixed));
    }
  }
  const std::array edits{icts::PreexistingInstEdit{.inst_name = "upstream",
                                                   .original_master = "INV_ORIGINAL",
                                                   .new_master = "INV_REPLACEMENT",
                                                   .original_location = {300, 500},
                                                   .new_location = {300, 500},
                                                   .original_orientation = icts::CellOrientation::kN,
                                                   .new_orientation = icts::CellOrientation::kN},
                         icts::PreexistingInstEdit{.inst_name = "gate",
                                                   .original_master = _old_master,
                                                   .new_master = _new_master,
                                                   .original_location = {500, 500},
                                                   .new_location = {500, 500},
                                                   .original_orientation = icts::CellOrientation::kN,
                                                   .new_orientation = icts::CellOrientation::kN}};
  icts::ClockPlacementCache cache;
  const auto plan = icts::PlanClockGateResizePlacement(*_built, _wrapper, edits, false, cache);
  ASSERT_TRUE(plan);
  ASSERT_EQ(plan->size(), edits.size());
  EXPECT_GT(std::abs(plan->back().new_location.get_y() - plan->back().original_location.get_y()), 200);
  EXPECT_TRUE(icts::ValidateClockGateResizePlacements(*_built, _wrapper, *plan, nullptr, &cache).valid);
}

TEST_F(ClockGateResizeFixture, JointRowPlacementMovesChainAroundAnImmovableClockSink)
{
  ASSERT_NO_FATAL_FAILURE(buildGate(false));
  auto* next_gate = _layout.get_cell_master_list()->find_cell_master(_new_master);
  next_gate->set_width(400);
  auto* next_inv = _layout.get_cell_master_list()->find_cell_master("INV_REPLACEMENT");
  next_inv->set_width(400);
  auto* sink = _idb_design.get_instance_list()->find_instance("receiver");
  ASSERT_TRUE(_idb_design.placeInstance("receiver", 800, 500, idb::IdbOrient::kN_R0, idb::IdbPlacementStatus::kFixed));
  const std::array edits{icts::PreexistingInstEdit{.inst_name = "upstream",
                                                   .original_master = "INV_ORIGINAL",
                                                   .new_master = "INV_REPLACEMENT",
                                                   .original_location = {300, 500},
                                                   .new_location = {300, 500},
                                                   .original_orientation = icts::CellOrientation::kN,
                                                   .new_orientation = icts::CellOrientation::kN},
                         icts::PreexistingInstEdit{.inst_name = "gate",
                                                   .original_master = _old_master,
                                                   .new_master = _new_master,
                                                   .original_location = {500, 500},
                                                   .new_location = {500, 500},
                                                   .original_orientation = icts::CellOrientation::kN,
                                                   .new_orientation = icts::CellOrientation::kN}};
  icts::ClockPlacementCache cache;
  const auto plan = icts::PlanClockGateResizePlacement(*_built, _wrapper, edits, true, cache);
  ASSERT_TRUE(plan);
  ASSERT_EQ(plan->size(), edits.size());
  EXPECT_EQ(plan->front().new_location, (icts::Point<int>{0, 500}));
  EXPECT_EQ(plan->back().new_location, (icts::Point<int>{400, 500}));
  EXPECT_EQ(sink->get_coordinate()->get_x(), 800);
  EXPECT_TRUE(icts::ValidateClockGateResizePlacements(*_built, _wrapper, *plan, nullptr, &cache).valid);
}

TEST_F(ClockGateResizeFixture, BypassesTheSingleGeneratedStageOnlyWhenRouteCertificationPasses)
{
  ASSERT_NO_FATAL_FAILURE(buildGate(true));
  bool offered = false;
  const auto certify = [&](const icts::Design& candidate, const icts::ClockLayout&, icts::ScopedFastStaContext&, const std::unordered_set<std::string>&) {
    offered = true;
    EXPECT_EQ(candidate.findInst("cts_stage"), nullptr);
    EXPECT_EQ(candidate.findNet("cts_leaf"), nullptr);
    EXPECT_EQ(candidate.findPin("receiver/C")->get_net(), candidate.findNet("gated"));
    return true;
  };
  EXPECT_EQ(
      icts::ClockGateResize::run(_wrapper, _sta, _source, _constraints, 1.0, "test_clock", "root", _built, _clock_layout, _routes, nullptr, nullptr, certify),
      1U);
  EXPECT_TRUE(offered);
  ASSERT_EQ(_built->findInst("cts_stage"), nullptr);
  ASSERT_EQ(_built->findNet("cts_leaf"), nullptr);
  EXPECT_EQ(_built->findPin("receiver/C")->get_net(), _built->findNet("gated"));
  ASSERT_NO_FATAL_FAILURE(compareCold(true));
  ASSERT_NO_FATAL_FAILURE(writeAndCheck(true));
}

TEST_F(ClockGateResizeFixture, RechecksGatingHoldOnTheConditionedTree)
{
  ASSERT_NO_FATAL_FAILURE(buildGate(false));
  icts::ClockGateResizeBaseline preceding;
  std::vector<icts::ClockGateHoldCheck> hold_checks;
  ASSERT_EQ(icts::ClockGateResize::run(_wrapper, _sta, _source, _constraints, 1.0, "test_clock", "root", _built, _clock_layout, _routes, &preceding, nullptr,
                                       {}, {}, {}, &hold_checks),
            1U);
  ASSERT_NE(preceding.design, nullptr);
  ASSERT_EQ(hold_checks.size(), 1U);
  ASSERT_FALSE(hold_checks.front().minimum_slack_ns.empty());
  EXPECT_EQ(preceding.design->findInst("gate")->get_cell_master(), _old_master);
  EXPECT_EQ(_built->findInst("gate")->get_cell_master(), _new_master);
  EXPECT_TRUE(icts::ClockGateResize::verifyHold(_sta, _source, _constraints, *_built, _clock_layout, "test_clock", "root", hold_checks, _routes.id()));
  hold_checks.front().minimum_slack_ns.begin()->second += 1.0;
  EXPECT_FALSE(icts::ClockGateResize::verifyHold(_sta, _source, _constraints, *_built, _clock_layout, "test_clock", "root", hold_checks, _routes.id()));
}

TEST_F(ClockGateResizeFixture, FailedBypassCertificationKeepsTheResizedGateAndStage)
{
  ASSERT_NO_FATAL_FAILURE(buildGate(true));
  int certifications = 0;
  const auto certify = [&](const icts::Design&, const icts::ClockLayout&, icts::ScopedFastStaContext&, const std::unordered_set<std::string>&) {
    ++certifications;
    return false;
  };
  EXPECT_EQ(
      icts::ClockGateResize::run(_wrapper, _sta, _source, _constraints, 1.0, "test_clock", "root", _built, _clock_layout, _routes, nullptr, nullptr, certify),
      1U);
  EXPECT_EQ(certifications, 1);
  ASSERT_NE(_built->findInst("cts_stage"), nullptr);
  ASSERT_NE(_built->findNet("cts_leaf"), nullptr);
  EXPECT_EQ(_built->findPin("receiver/C")->get_net(), _built->findNet("cts_leaf"));
  ASSERT_NO_FATAL_FAILURE(compareCold(true));
  ASSERT_NO_FATAL_FAILURE(writeAndCheck(true));
}

TEST_F(ClockGateResizeFixture, SameFootprintResizeRelocatesTwoDeeperClockStages)
{
  ASSERT_NO_FATAL_FAILURE(buildGate(false, false, false, false, {{500, 500}, {300, 500}}));
  ASSERT_EQ(_wrapper.queryClockResizeMasters(_old_master, "C", "Y"), std::vector<std::string>{_new_master});
  const auto stage_origin = _built->findInst("cts_stage")->get_location();
  ASSERT_EQ(resize(), 1U);
  const auto& edits = _built->preexisting_clock_edits();
  ASSERT_EQ(edits.gate_resizes.size(), 1U);
  EXPECT_EQ(edits.gate_resizes.front().resized_instances, (std::vector<std::string>{"gate", "upstream"}));
  const auto& moves = edits.gate_resizes.front().buffer_moves;
  ASSERT_EQ(moves.size(), 2U);
  EXPECT_EQ(moves.front().inst_name, "cts_stage_1");
  EXPECT_EQ(moves.back().inst_name, "cts_stage_2");
  for (const auto& move : moves) {
    EXPECT_NE(move.original_origin, move.new_origin);
    EXPECT_EQ(_built->findInst(move.inst_name)->get_location(), move.new_origin);
  }
  EXPECT_EQ(_built->findInst("cts_stage")->get_location(), stage_origin);
  ASSERT_NO_FATAL_FAILURE(compareCold(false));
  ASSERT_NO_FATAL_FAILURE(writeAndCheck(false));
  for (const auto& move : moves) {
    auto* written = _idb_design.get_instance_list()->find_instance(move.inst_name);
    ASSERT_NE(written, nullptr);
    EXPECT_EQ(written->get_coordinate()->get_x(), move.new_origin.get_x());
    EXPECT_EQ(written->get_coordinate()->get_y(), move.new_origin.get_y());
  }
}

TEST_F(ClockGateResizeFixture, WritebackRejectsMoveOfFixedSynthesizedBuffer)
{
  ASSERT_NO_FATAL_FAILURE(buildGate(false, false, false, false, {{500, 500}}));
  ASSERT_EQ(resize(), 1U);
  const auto& moves = _built->preexisting_clock_edits().gate_resizes.front().buffer_moves;
  ASSERT_EQ(moves.size(), 1U);
  _built->findInst(moves.front().inst_name)->set_placement_status(icts::PlacementStatus::kFixed);

  const auto write = _wrapper.writeClocksDetailed(*_built, _built->get_clocks());
  EXPECT_FALSE(write.success);
  EXPECT_EQ(write.reason, "clock_source_edit_manifest_conflict");
  EXPECT_EQ(_gate->get_cell_master()->get_name(), _old_master);
  EXPECT_EQ(_idb_design.get_instance_list()->find_instance(moves.front().inst_name), nullptr);
}

TEST_F(ClockGateResizeFixture, FixedDeeperClockStageBlocksAnOverlappingResize)
{
  ASSERT_NO_FATAL_FAILURE(buildGate(false, false, false, false, {{500, 500}}));
  auto* stage = _built->findInst("cts_stage_1");
  const auto origin = stage->get_location();
  stage->set_placement_status(icts::PlacementStatus::kFixed);

  EXPECT_EQ(resize(), 0U);
  EXPECT_EQ(_built->findInst("cts_stage_1")->get_location(), origin);
  EXPECT_EQ(_built->findInst("gate")->get_cell_master(), _old_master);
}

TEST_F(ClockGateResizeFixture, MissingComposedControlTimingDiscardsAllEdits)
{
  ASSERT_NO_FATAL_FAILURE(buildGate(false, true));
  const auto* baseline = _built.get();
  const auto* pin = baseline->findPin("gate/C");
  const auto source = _sta.collectClockGraph(_source);
  EXPECT_EQ(resize(), 0U);
  EXPECT_EQ(_built.get(), baseline);
  EXPECT_EQ(_built->findPin("gate/C"), pin);
  EXPECT_TRUE(_built->preexisting_clock_edits().inst_edits.empty());
  EXPECT_EQ(_gate->get_cell_master()->get_name(), _old_master);
  EXPECT_EQ(_sta.collectClockGraph(_source)->nodes.size(), source->nodes.size());
}

TEST_F(ClockGateResizeFixture, NativeGatingRegressionDiscardsAllEdits)
{
  ASSERT_NO_FATAL_FAILURE(buildGate(true, false, true));
  const auto* baseline = _built.get();
  EXPECT_EQ(resize(), 0U);
  EXPECT_EQ(_built.get(), baseline);
  EXPECT_TRUE(_built->preexisting_clock_edits().inst_edits.empty());
  EXPECT_EQ(_gate->get_cell_master()->get_name(), _old_master);
  EXPECT_EQ(instPin(_gate, "T")->get_net()->get_net_name(), "scan");
}

TEST_F(ClockSourceNormalizationFixtureInterface, BidirectionalPadDriverIncludesBothConditionalTimingVariants)
{
  buildDistribution({500, 1800});
  const auto driver = _wrapper.queryInstInputDriverNet("i_mux", "A1");
  if (!driver) {
    FAIL() << "Missing fixture pad driver";
  }
  EXPECT_EQ(driver->driver_input_ports, std::vector<std::string>{"PAD"});
  const auto cell = icts::FastStaLiberty::extractCellArc(_wrapper, driver->driver_master, "PAD", driver->driver_port);
  if (!cell) {
    FAIL() << "Missing fixture pad timing model";
  }
  EXPECT_DOUBLE_EQ(cell->input_cap_pf, 0.01);
  ASSERT_EQ(cell->timing_arcs.size(), 2U);
  for (const auto& arc : cell->timing_arcs) {
    EXPECT_TRUE(arc.conditional);
    EXPECT_EQ(arc.delay_tables.size(), 2U);
    EXPECT_EQ(arc.slew_tables.size(), 2U);
  }
  EXPECT_NE(cell->timing_arcs[0].when, cell->timing_arcs[1].when);
}

TEST_F(ClockSourceNormalizationFixtureInterface, EdgeMuxMovesToConvexOptimumAndUsesSmallestTargetDriveMaster)
{
  buildDistribution({500, 1800});
  auto* clock = readTraceClock();
  ASSERT_NE(clock, nullptr);
  ASSERT_EQ(_design.findNet("mux_out")->get_loads().size(), 5U);
  EXPECT_TRUE(icts::ConditionClockNetwork(_design, *clock, _wrapper, _config).empty());
  ASSERT_EQ(_design.preexisting_clock_edits().inst_edits.size(), 1U);
  const auto& edit = _design.preexisting_clock_edits().inst_edits.at("i_mux");
  // The radius envelopes meet at y=650 DBU when x=900 DBU. The test rows include that origin.
  EXPECT_EQ(edit.new_location, icts::Point<int>(900, 650));
  EXPECT_EQ(edit.new_master, "MUX2_X2");
}

TEST_F(ClockSourceNormalizationFixtureInterface, ActiveInputWithoutDriverArcsAllowsBoundaryReceiverResize)
{
  buildDistribution({500, 1800}, false);
  auto* clock = readTraceClock();
  ASSERT_NE(clock, nullptr);
  const auto driver = _wrapper.queryInstInputDriverNet("i_mux", "A1");
  ASSERT_TRUE(driver && driver->top_level && driver->driver_input_ports.empty());
  EXPECT_TRUE(icts::ConditionClockNetwork(_design, *clock, _wrapper, _config).empty());
  ASSERT_TRUE(_design.preexisting_clock_edits().inst_edits.contains("i_mux"));
  EXPECT_EQ(_design.preexisting_clock_edits().inst_edits.at("i_mux").new_master, "MUX2_X2");
}

TEST_F(ClockSourceNormalizationFixtureInterface, RoutedMuxInputsAndOutputPinTheMasterAndPose)
{
  buildDistribution({500, 1800});
  auto* clock = readTraceClock();
  ASSERT_NE(clock, nullptr);
  const auto* mux = _design.findInst("i_mux");
  ASSERT_NE(mux, nullptr);
  for (const auto* name : {"clk", "clk_alt", "select", "mux_out"}) {
    SCOPED_TRACE(name);
    auto* net = _idb_design.get_net_list()->find_net(name);
    ASSERT_NE(net, nullptr);
    ASSERT_NE(net->get_wire_list()->add_wire(), nullptr);
    EXPECT_TRUE(icts::ConditionClockNetwork(_design, *clock, _wrapper, _config).empty());
    EXPECT_TRUE(_design.preexisting_clock_edits().inst_edits.empty());
    EXPECT_EQ(mux->get_cell_master(), "MUX2_X1");
    EXPECT_EQ(mux->get_location(), (icts::Point<int>{500, 1800}));
    net->clear_wire_list();
  }
  EXPECT_TRUE(icts::ConditionClockNetwork(_design, *clock, _wrapper, _config).empty());
  EXPECT_TRUE(_design.preexisting_clock_edits().inst_edits.contains("i_mux"));
}

TEST_F(ClockSourceNormalizationFixtureInterface, WorstConditionalPadArcVetoesAnOtherwiseLegalMuxEdit)
{
  buildDistribution({500, 1800});
  auto* clock = readTraceClock();
  ASSERT_NE(clock, nullptr);
  _config.set_sdc_max_transition_ns(0.1);
  EXPECT_TRUE(icts::ConditionClockNetwork(_design, *clock, _wrapper, _config).empty());
  EXPECT_TRUE(_design.preexisting_clock_edits().inst_edits.empty());
}

TEST_F(ClockSourceNormalizationFixtureInterface, CenteredMultiStageMuxKeepsOriginalMasterAndPose)
{
  buildDistribution({900, 650});
  auto* clock = readTraceClock();
  ASSERT_NE(clock, nullptr);
  EXPECT_TRUE(icts::ConditionClockNetwork(_design, *clock, _wrapper, _config).empty());
  EXPECT_TRUE(_design.preexisting_clock_edits().inst_edits.empty());
}

TEST_F(ClockSourceNormalizationFixtureInterface, SingleStageMuxKeepsOriginalMasterAndPose)
{
  buildDistribution({500, 1800});
  auto* clock = readTraceClock();
  ASSERT_NE(clock, nullptr);
  _config.set_max_fanout(16);
  EXPECT_TRUE(icts::ConditionClockNetwork(_design, *clock, _wrapper, _config).empty());
  EXPECT_TRUE(_design.preexisting_clock_edits().inst_edits.empty());
}

TEST_F(ClockSourceNormalizationFixtureInterface, FixedAndDontTouchMuxesKeepOriginalMasterAndPose)
{
  buildDistribution({500, 1800});
  _mux->set_status(idb::IdbPlacementStatus::kFixed);
  auto* clock = readTraceClock();
  ASSERT_NE(clock, nullptr);
  EXPECT_TRUE(icts::ConditionClockNetwork(_design, *clock, _wrapper, _config).empty());
  EXPECT_TRUE(_design.preexisting_clock_edits().inst_edits.empty());
  auto* inst = _design.findInst("i_mux");
  ASSERT_NE(inst, nullptr);
  inst->set_placement_status(icts::PlacementStatus::kPlaced);
  inst->set_dont_touch(true);
  EXPECT_TRUE(icts::ConditionClockNetwork(_design, *clock, _wrapper, _config).empty());
  EXPECT_TRUE(_design.preexisting_clock_edits().inst_edits.empty());
}

TEST_F(ClockSourceNormalizationFixtureInterface, AbsorbsSerialBuffersAndRetainsDownstreamNet)
{
  buildDistribution({900, 650});
  auto* clock = readTraceClock();
  ASSERT_NE(clock, nullptr);
  addInputBuffer(*clock, "first", "mux_internal", "mux_out", "CTS_REPEATER");
  addInputBuffer(*clock, "second", "next_internal", "mux_out", "CTS_REPEATER");
  auto* survivor = _design.findNet("mux_out");
  const auto loads = survivor->get_loads();
  EXPECT_TRUE(icts::ConditionClockNetwork(_design, *clock, _wrapper, _config).empty());
  EXPECT_EQ(_design.findNet("mux_out"), survivor);
  EXPECT_EQ(survivor->get_loads(), loads);
  EXPECT_EQ(icts::Design::getPinFullName(survivor->get_driver()), "i_mux/Z");
  const auto& edits = _design.preexisting_clock_edits();
  EXPECT_TRUE(edits.absorbed_insts.contains("first"));
  EXPECT_TRUE(edits.absorbed_insts.contains("second"));
  EXPECT_TRUE(edits.absorbed_preexisting_net_names.contains("mux_internal"));
  EXPECT_TRUE(edits.absorbed_preexisting_net_names.contains("next_internal"));
}

TEST_F(ClockSourceNormalizationFixtureInterface, BufferNormalizerRejectsProtectedStagesNetsAndUntracedLoads)
{
  buildDistribution({900, 650});
  auto* clock = readTraceClock();
  ASSERT_NE(clock, nullptr);
  addInputBuffer(*clock, "stage", "mux_internal", "mux_out", "CTS_REPEATER");
  auto* stage = _design.findInst("stage");
  auto* retired = _design.findNet("mux_internal");
  auto* survivor = _design.findNet("mux_out");
  ASSERT_NE(stage, nullptr);
  ASSERT_NE(retired, nullptr);
  ASSERT_NE(survivor, nullptr);
  const auto stays = [&](std::string_view reason) -> void {
    SCOPED_TRACE(reason);
    EXPECT_TRUE(icts::ConditionClockNetwork(_design, *clock, _wrapper, _config).empty());
    EXPECT_TRUE(_design.preexisting_clock_edits().absorbed_insts.empty());
    EXPECT_TRUE(_design.preexisting_clock_edits().absorbed_preexisting_net_names.empty());
    EXPECT_EQ(_design.findInst("stage"), stage);
    EXPECT_EQ(_design.findNet("mux_internal"), retired);
    EXPECT_EQ(_design.findNet("mux_out"), survivor);
    EXPECT_EQ(icts::Design::getPinFullName(survivor->get_driver()), "stage/Y");
  };
  stage->set_dont_touch(true);
  stays("dont_touch");
  stage->set_dont_touch(false);
  stage->set_placement_status(icts::PlacementStatus::kFixed);
  stays("fixed");
  stage->set_placement_status(icts::PlacementStatus::kPlaced);
  stage->set_size_only(true);
  stays("size_only");
  stage->set_size_only(false);

  const auto next = clock->get_propagation_arcs();
  stage->set_type(icts::InstType::kInverter);
  clock->clearPropagationArcs();
  for (auto arc : next) {
    if (arc.inst == stage) {
      arc.kind = icts::ClockPropagationKind::kInverter;
    }
    ASSERT_TRUE(clock->addPropagationArc(arc).ok());
  }
  stays("inverter");
  stage->set_type(icts::InstType::kBuffer);
  clock->clearPropagationArcs();
  for (const auto& arc : next) {
    ASSERT_TRUE(clock->addPropagationArc(arc).ok());
  }

  icts::SdcClockData constraints;
  constraints.edit_constraints_resolved = true;
  constraints.constrained_nets = {"mux_internal", "mux_out"};
  _design.applyEditConstraints(constraints);
  stays("sdc_constrained");
  constraints.constrained_nets.clear();
  constraints.dont_touch_nets = {"mux_internal"};
  _design.applyEditConstraints(constraints);
  stays("dont_touch_net");
  resolveEditConstraints();

  using Direction = idb::IdbConnectDirection;
  auto* master = addMaster("SIDE_LOAD", {{"D", Direction::kInput}});
  auto* side = addInstance("untraced", master, 600, 1500);
  connect("mux_internal", {instPin(side, "D")});
  EXPECT_FALSE(_wrapper.hasOnlyClockDesignNetPins(_design, "mux_internal"));
  stays("untraced logic side pin");
}

TEST_F(ClockSourceNormalizationFixtureInterface, DissolvesInverterPairRewiresRootAndWritesBackCleanly)
{
  buildDistribution({900, 650});
  auto* clock = readTraceClock();
  ASSERT_NE(clock, nullptr);
  addInputBuffer(*clock, "inv_first", "inv_mid", "mux_out", "CTS_REPEATER");
  addInputBuffer(*clock, "inv_second", "inv_tail", "mux_out", "CTS_REPEATER");
  for (const auto* inst_name : {"inv_first", "inv_second"}) {
    auto* inst = _design.findInst(inst_name);
    ASSERT_NE(inst, nullptr);
    inst->set_type(icts::InstType::kInverter);
  }
  const auto arcs = clock->get_propagation_arcs();
  clock->clearPropagationArcs();
  for (auto arc : arcs) {
    if (arc.inst != nullptr && (arc.inst->get_name() == "inv_first" || arc.inst->get_name() == "inv_second")) {
      arc.kind = icts::ClockPropagationKind::kInverter;
    }
    ASSERT_TRUE(clock->addPropagationArc(arc).ok());
  }
  ASSERT_TRUE(_design.rebuildClockDAG());
  auto* survivor = _design.findNet("inv_mid");
  auto* child = _design.findNet("mux_out");
  ASSERT_NE(survivor, nullptr);
  ASSERT_NE(child, nullptr);
  const auto child_loads = child->get_loads();

  EXPECT_TRUE(icts::ConditionClockNetwork(_design, *clock, _wrapper, _config).empty());
  EXPECT_EQ(_design.findInst("inv_first"), nullptr);
  EXPECT_EQ(_design.findInst("inv_second"), nullptr);
  EXPECT_EQ(_design.findNet("inv_tail"), nullptr);
  EXPECT_EQ(_design.findNet("mux_out"), nullptr);
  EXPECT_EQ(_design.findNet("inv_mid"), survivor);
  EXPECT_EQ(survivor->get_loads(), child_loads);
  EXPECT_EQ(icts::Design::getPinFullName(survivor->get_driver()), "i_mux/Z");
  const auto& edits = _design.preexisting_clock_edits();
  EXPECT_TRUE(edits.absorbed_insts.contains("inv_first"));
  EXPECT_TRUE(edits.absorbed_insts.contains("inv_second"));
  EXPECT_TRUE(edits.absorbed_preexisting_net_names.contains("inv_tail"));
  EXPECT_TRUE(edits.absorbed_preexisting_net_names.contains("mux_out"));

  const auto write = _wrapper.writeClocksDetailed(_design, {clock});
  ASSERT_TRUE(write.success) << write.reason;
  EXPECT_EQ(_idb_design.get_instance_list()->find_instance("inv_first"), nullptr);
  EXPECT_EQ(_idb_design.get_instance_list()->find_instance("inv_second"), nullptr);
  EXPECT_EQ(_idb_design.get_net_list()->find_net("inv_tail"), nullptr);
  EXPECT_EQ(_idb_design.get_net_list()->find_net("mux_out"), nullptr);
  EXPECT_NE(_idb_design.get_net_list()->find_net("inv_mid"), nullptr);
}

TEST_F(ClockSourceNormalizationFixtureInterface, InverterPairWithFixedStageIsPreservedAsAWhole)
{
  buildDistribution({900, 650});
  auto* clock = readTraceClock();
  ASSERT_NE(clock, nullptr);
  addInputBuffer(*clock, "inv_first", "inv_mid", "mux_out", "CTS_REPEATER");
  addInputBuffer(*clock, "inv_second", "inv_tail", "mux_out", "CTS_REPEATER");
  for (const auto* inst_name : {"inv_first", "inv_second"}) {
    auto* inst = _design.findInst(inst_name);
    ASSERT_NE(inst, nullptr);
    inst->set_type(icts::InstType::kInverter);
  }
  const auto arcs = clock->get_propagation_arcs();
  clock->clearPropagationArcs();
  for (auto arc : arcs) {
    if (arc.inst != nullptr && (arc.inst->get_name() == "inv_first" || arc.inst->get_name() == "inv_second")) {
      arc.kind = icts::ClockPropagationKind::kInverter;
    }
    ASSERT_TRUE(clock->addPropagationArc(arc).ok());
  }
  _design.findInst("inv_second")->set_placement_status(icts::PlacementStatus::kFixed);
  ASSERT_TRUE(_design.rebuildClockDAG());

  EXPECT_TRUE(icts::ConditionClockNetwork(_design, *clock, _wrapper, _config).empty());
  EXPECT_TRUE(_design.preexisting_clock_edits().absorbed_insts.empty());
  EXPECT_NE(_design.findInst("inv_first"), nullptr);
  EXPECT_NE(_design.findInst("inv_second"), nullptr);
  EXPECT_NE(_design.findNet("inv_tail"), nullptr);
  EXPECT_NE(_design.findNet("mux_out"), nullptr);
}

TEST_F(ClockSourceNormalizationFixtureInterface, ClockProjectionExcludesMuxPinsOwnedByTheLogicGraph)
{
  buildDistribution({500, 1800});
  auto* clock = readTraceClock();
  ASSERT_NE(clock, nullptr);
  ASSERT_TRUE(icts::ConditionClockNetwork(_design, *clock, _wrapper, _config).empty());
  ASSERT_TRUE(_design.preexisting_clock_edits().inst_edits.contains("i_mux"));
  for (const auto* name : {"i_mux/A2", "i_mux/S"}) {
    const auto* pin = _design.findPin(name);
    ASSERT_NE(pin, nullptr);
    EXPECT_EQ(pin->get_net(), nullptr);
  }
  const auto graph = icts::FastStaClockTree::buildFromClock(*clock);
  EXPECT_TRUE(graph.node_id_by_name.contains("i_mux/A1"));
  EXPECT_TRUE(graph.node_id_by_name.contains("i_mux/Z"));
  EXPECT_FALSE(graph.node_id_by_name.contains("i_mux/A2"));
  EXPECT_FALSE(graph.node_id_by_name.contains("i_mux/S"));
}

TEST_F(ClockSourceNormalizationFixtureInterface, SpliceRefreshesEveryMuxPinAndLogicNetOnlyWithAuthorizedEdit)
{
  buildDistribution({500, 1800});
  const auto old_geometry = _wrapper.queryCellMasterGeometry("MUX2_X1");
  const auto new_geometry = _wrapper.queryCellMasterGeometry("MUX2_X2");
  if (!old_geometry || !new_geometry) {
    FAIL() << "Missing fixture geometry for splice";
  }
  icts::FastStaContext resident;
  resident.wrapper = &_wrapper;
  resident.dbu_per_um = 1000;
  icts::FastStaContext overlay = resident;
  const icts::Point<int> old_origin{500, 1800};
  const icts::Point<int> new_origin{900, 700};
  populateSpliceContexts(*old_geometry, *new_geometry, old_origin, new_origin, resident, overlay);
  const icts::SdcClockData constraints;
  auto move_only = overlay;
  for (auto& node : move_only.nodes) {
    node.setCellMaster("MUX2_X1");
  }
  EXPECT_EQ(icts::FastStaBuilder::spliceClockContext(resident, move_only, constraints), "clock_topology_changed_input_pin:i_mux/A1");
  auto master_only = overlay;
  master_only.nodes.at(0).location = resident.nodes.at(0).location;
  master_only.nodes.at(1).location = resident.nodes.at(3).location;
  EXPECT_EQ(icts::FastStaBuilder::spliceClockContext(resident, master_only, constraints), "clock_topology_incompatible_input_master:i_mux/A1");
  auto dropped = overlay;
  dropped.nodes.pop_back();
  dropped.node_id_by_name.erase("i_mux/Z");
  EXPECT_EQ(icts::FastStaBuilder::spliceClockContext(resident, dropped, constraints), "clock_topology_removed_input_pin:i_mux/Z");
  EXPECT_EQ(resident.nodes.at(0).cellMaster(), "MUX2_X1");
  EXPECT_EQ(resident.nodes.at(0).location.x_dbu, 510);
  icts::PreexistingClockEdits receipt;
  receipt.inst_edits.emplace("i_mux", icts::PreexistingInstEdit{.inst_name = "i_mux",
                                                                .original_master = "MUX2_X1",
                                                                .new_master = "MUX2_X2",
                                                                .original_location = old_origin,
                                                                .new_location = new_origin,
                                                                .original_orientation = icts::CellOrientation::kN,
                                                                .new_orientation = icts::CellOrientation::kN});
  const auto failure = icts::FastStaBuilder::spliceClockContext(resident, std::move(overlay), constraints, &receipt);
  ASSERT_FALSE(failure) << failure.value_or("");
  verifySpliceContext(*new_geometry, new_origin, resident);
}

TEST_F(ClockSourceNormalizationFixtureInterface, PreservesPreexistingClockBufferWhenCandidateNetsHavePreexistingRouting)
{
  buildDistribution({900, 650});
  auto* clock = readTraceClock();
  ASSERT_NE(clock, nullptr);
  addInputBuffer(*clock, "routed_buf", "routed_mid", "mux_out", "CTS_REPEATER");
  ASSERT_TRUE(_design.rebuildClockDAG());

  for (const auto* net_name : {"routed_mid", "mux_out"}) {
    auto* idb_net = _idb_design.get_net_list()->find_net(net_name);
    ASSERT_NE(idb_net, nullptr);
    ASSERT_NE(idb_net->get_wire_list()->add_wire(), nullptr);
  }

  EXPECT_TRUE(icts::ConditionClockNetwork(_design, *clock, _wrapper, _config).empty());
  EXPECT_NE(_design.findInst("routed_buf"), nullptr);
  EXPECT_TRUE(_design.preexisting_clock_edits().absorbed_insts.empty());
  EXPECT_TRUE(_design.preexisting_clock_edits().absorbed_preexisting_net_names.empty());

  const auto write = _wrapper.writeClocksDetailed(_design, {clock});
  EXPECT_TRUE(write.success) << write.reason;
  EXPECT_NE(_idb_design.get_instance_list()->find_instance("routed_buf"), nullptr);
  EXPECT_NE(_idb_design.get_net_list()->find_net("routed_mid"), nullptr);
  EXPECT_NE(_idb_design.get_net_list()->find_net("mux_out"), nullptr);
}

TEST_F(ClockSourceNormalizationFixtureInterface, NormalizesFencedMuxWithinOwnFenceAndRejectsWritebackOutsideFence)
{
  buildDistribution({500, 1800});
  auto* fence = _idb_design.get_region_list()->add_region("mux_fence");
  ASSERT_NE(fence, nullptr);
  fence->set_type(idb::IdbRegionType::kFence);
  fence->add_boundary(400, 1600, 900, 1900);
  fence->add_instance(_mux);
  _mux->set_region(fence);

  auto* clock = readTraceClock();
  ASSERT_NE(clock, nullptr);
  ASSERT_TRUE(icts::ConditionClockNetwork(_design, *clock, _wrapper, _config).empty());
  ASSERT_TRUE(_design.preexisting_clock_edits().inst_edits.contains("i_mux"));

  auto* mux = _design.findInst("i_mux");
  ASSERT_NE(mux, nullptr);
  const auto geometry = _wrapper.queryCellMasterGeometry(mux->get_cell_master());
  ASSERT_TRUE(geometry.has_value());
  ASSERT_TRUE(mux->get_orientation().has_value());
  const auto oriented = geometry->oriented(*mux->get_orientation());
  ASSERT_TRUE(oriented.has_value());
  const icts::Rect<int> normalized_bounds(mux->get_location().get_x(), mux->get_location().get_y(), mux->get_location().get_x() + oriented->footprint.width_dbu,
                                          mux->get_location().get_y() + oriented->footprint.height_dbu);
  const auto fence_rects = _wrapper.queryInstFenceRects("i_mux");
  ASSERT_TRUE(fence_rects.has_value());
  EXPECT_TRUE(icts::RectContainedInRectUnion(normalized_bounds, *fence_rects));

  const auto legal_write = _wrapper.writeClocksDetailed(_design, {clock});
  EXPECT_TRUE(legal_write.success) << legal_write.reason;
}

TEST_F(ClockSourceNormalizationFixtureInterface, WritebackRejectsAuthorizedMuxRelocationOutsideFence)
{
  buildDistribution({500, 1800});
  auto* fence = _idb_design.get_region_list()->add_region("mux_fence");
  ASSERT_NE(fence, nullptr);
  fence->set_type(idb::IdbRegionType::kFence);
  fence->add_boundary(400, 1600, 900, 1900);
  fence->add_instance(_mux);
  _mux->set_region(fence);

  auto* clock = readTraceClock();
  ASSERT_NE(clock, nullptr);
  auto* mux = _design.findInst("i_mux");
  ASSERT_NE(mux, nullptr);
  const auto geometry = _wrapper.queryCellMasterGeometry(mux->get_cell_master());
  ASSERT_TRUE(geometry.has_value());
  const auto oriented = geometry->oriented(icts::CellOrientation::kN);
  ASSERT_TRUE(oriented.has_value());

  const icts::Point<int> illegal_origin(100, 100);
  std::map<std::string, icts::Point<int>> pin_locations;
  for (const auto& [pin_name, offset] : oriented->signal_pin_offsets) {
    pin_locations.emplace(pin_name, illegal_origin + offset);
  }
  const icts::PreexistingInstEdit edit{.inst_name = "i_mux",
                                       .original_master = "MUX2_X1",
                                       .new_master = "MUX2_X1",
                                       .original_location = {500, 1800},
                                       .new_location = illegal_origin,
                                       .original_orientation = icts::CellOrientation::kN,
                                       .new_orientation = icts::CellOrientation::kN};
  ASSERT_TRUE(_design.editPreexistingClockMux(*clock, *mux, edit, pin_locations, {.input_driver_count = 1U, .constraints_unresolved = false}));
  EXPECT_FALSE(_wrapper.writeClocksDetailed(_design, {clock}).success);
  EXPECT_EQ(_mux->get_coordinate()->get_x(), 500);
  EXPECT_EQ(_mux->get_coordinate()->get_y(), 1800);
}

TEST_F(ClockSourceNormalizationFixtureInterface, PreservesPreexistingClockBufferWhenOnlyRetainedNetHasPreexistingRouting)
{
  buildDistribution({900, 650});
  auto* clock = readTraceClock();
  ASSERT_NE(clock, nullptr);
  addInputBuffer(*clock, "routed_buf", "unrouted_mid", "mux_out", "CTS_REPEATER");
  ASSERT_TRUE(_design.rebuildClockDAG());

  // Leave the retired upstream net ("unrouted_mid") completely unrouted, and route ONLY the
  // retained downstream net ("mux_out"). Normalization must still preserve "routed_buf".
  auto* retained_idb_net = _idb_design.get_net_list()->find_net("mux_out");
  ASSERT_NE(retained_idb_net, nullptr);
  ASSERT_NE(retained_idb_net->get_wire_list()->add_wire(), nullptr);
  ASSERT_TRUE(_wrapper.hasPreexistingNetRouting("mux_out"));
  EXPECT_FALSE(_wrapper.hasPreexistingNetRouting("unrouted_mid"));

  EXPECT_TRUE(icts::ConditionClockNetwork(_design, *clock, _wrapper, _config).empty());
  EXPECT_NE(_design.findInst("routed_buf"), nullptr);
  EXPECT_TRUE(_design.preexisting_clock_edits().absorbed_insts.empty());
  EXPECT_TRUE(_design.preexisting_clock_edits().rewired_preexisting_net_names.empty());

  const auto write = _wrapper.writeClocksDetailed(_design, {clock});
  EXPECT_TRUE(write.success) << write.reason;
  EXPECT_NE(_idb_design.get_instance_list()->find_instance("routed_buf"), nullptr);
  EXPECT_NE(_idb_design.get_net_list()->find_net("unrouted_mid"), nullptr);

  // Even if absorption is forced directly on a design whose retained net already has routing,
  // writeback manifest validation must reject modifying the routed net endpoints.
  auto* buf = _design.findInst("routed_buf");
  auto* retired = _design.findNet("unrouted_mid");
  ASSERT_NE(buf, nullptr);
  ASSERT_NE(retired, nullptr);
  ASSERT_TRUE(_design.absorbPreexistingClockBuffer(*clock, *buf, *retired, {.input_driver_count = 1U, .constraints_unresolved = false}));
  EXPECT_TRUE(_design.preexisting_clock_edits().rewired_preexisting_net_names.contains("mux_out"));
  const auto rejected_write = _wrapper.writeClocksDetailed(_design, {clock});
  EXPECT_FALSE(rejected_write.success);
  EXPECT_EQ(rejected_write.reason, "clock_source_edit_manifest_conflict");
}

TEST_F(ClockSourceNormalizationFixtureInterface, RejectsRewiringPreexistingRoutedClockNetDuringDirectWriteback)
{
  buildDistribution({900, 650});
  auto* clock = readTraceClock();
  ASSERT_NE(clock, nullptr);
  auto* mux_out_idb = _idb_design.get_net_list()->find_net("mux_out");
  ASSERT_NE(mux_out_idb, nullptr);
  ASSERT_NE(mux_out_idb->get_wire_list()->add_wire(), nullptr);
  ASSERT_TRUE(_wrapper.hasPreexistingNetRouting("mux_out"));

  auto* mux_out = _design.findNet("mux_out");
  ASSERT_NE(mux_out, nullptr);
  ASSERT_GE(mux_out->get_loads().size(), 2U);
  const auto original_load_count = mux_out_idb->get_load_pins().size();
  auto loads = mux_out->get_loads();
  auto* removed_load = loads.back();
  removed_load->set_net(nullptr);
  loads.pop_back();
  mux_out->set_loads(loads);
  clock->remove_load(removed_load);

  const auto write = _wrapper.writeClocksDetailed(_design, {clock});
  EXPECT_FALSE(write.success);
  EXPECT_EQ(write.reason, "clock_tree_routed_preexisting_net_rewire_forbidden");
  EXPECT_EQ(mux_out_idb->get_load_pins().size(), original_load_count);
}

TEST_F(ClockSourceNormalizationFixtureInterface, UnbufferedUpstreamInverterVetoesMuxMoveExceedingCapOrSlewAtMovedCoordinates)
{
  buildDistribution({500, 1800}, false);
  for (const auto* name : {"M1", "M2"}) {
    auto* layer = dynamic_cast<idb::IdbLayerRouting*>(_layout.get_layers()->find_layer(name));
    ASSERT_NE(layer, nullptr);
    layer->set_edge_capacitance(0.02);
  }
  using Direction = idb::IdbConnectDirection;
  auto* weak_inv = addMaster("WEAK_INV", {{"A", Direction::kInput}, {"Y", Direction::kOutput}});
  ASSERT_NE(weak_inv, nullptr);
  setGeometry(*weak_inv, 100, 10);
  auto* inv = addInstance("u_inv", weak_inv, 100, 1800);
  ASSERT_NE(inv, nullptr);
  inv->set_status(idb::IdbPlacementStatus::kPlaced);
  inv->set_orient(idb::IdbOrient::kN_R0);
  instPin(inv, "A")->set_average_coordinate(110, 1810);
  instPin(inv, "Y")->set_average_coordinate(120, 1810);

  auto* mux_in = instPin(_mux, "A1");
  ASSERT_TRUE(_idb_design.disconnectPinFromNet(mux_in));
  connect("clk", {instPin(inv, "A")});
  connect("inv_out", {instPin(inv, "Y"), mux_in});

  icts::ClockTraceClockTarget clock_target;
  clock_target.clock_name = "clk";
  clock_target.clock_net_name = "clk";
  clock_target.terminal_net_names = {"mux_out"};
  clock_target.propagation_steps = {{.clock_name = "clk",
                                     .inst_name = "u_inv",
                                     .input_pin_name = "A",
                                     .output_pin_name = "Y",
                                     .input_net_name = "clk",
                                     .output_net_name = "inv_out",
                                     .kind = icts::ClockTracePropagationKind::kInverter,
                                     .ownership_reason = "sdc_reachable_owned_transition"},
                                    {.clock_name = "clk",
                                     .inst_name = "i_mux",
                                     .input_pin_name = "A1",
                                     .output_pin_name = "Z",
                                     .input_net_name = "inv_out",
                                     .output_net_name = "mux_out",
                                     .kind = icts::ClockTracePropagationKind::kClockMux,
                                     .ownership_reason = "sdc_reachable_owned_transition"}};
  ASSERT_TRUE(_wrapper.readTraceClockTargets(_design, {clock_target}));
  ASSERT_EQ(_design.get_clocks().size(), 1U);
  auto* clock = _design.get_clocks().front();
  ASSERT_NE(clock, nullptr);

  EXPECT_TRUE(icts::ConditionClockNetwork(_design, *clock, _wrapper, _config).empty());
  EXPECT_TRUE(_design.preexisting_clock_edits().inst_edits.empty());
  EXPECT_EQ(_design.findInst("i_mux")->get_cell_master(), "MUX2_X1");
  EXPECT_EQ(_design.findInst("i_mux")->get_location(), (icts::Point<int>{500, 1800}));
}

TEST_F(ClockSourceNormalizationFixtureInterface, BufferedBoundaryStageUpstreamAllowsMuxMoveBeyondUnbufferedDriverReach)
{
  buildDistribution({500, 1800}, true);
  for (const auto* name : {"M1", "M2"}) {
    auto* layer = dynamic_cast<idb::IdbLayerRouting*>(_layout.get_layers()->find_layer(name));
    ASSERT_NE(layer, nullptr);
    layer->set_edge_capacitance(0.04);
  }
  _config.set_max_cap(0.25);

  auto* pad = _idb_design.get_instance_list()->find_instance("clock_pad");
  ASSERT_NE(pad, nullptr);
  pad->get_cell_master()->set_type(idb::CellMasterType::kPad);
  auto* pad_in = instPin(pad, "PAD");
  ASSERT_NE(pad_in, nullptr);
  pad_in->set_average_coordinate(0, 1800);
  connect("clk_pad_in", {addClockPort("clk_in", 0, 1800), pad_in});

  icts::ClockTraceClockTarget clock_target;
  clock_target.clock_name = "clk";
  clock_target.clock_net_name = "clk_pad_in";
  clock_target.terminal_net_names = {"mux_out"};
  clock_target.propagation_steps = {{.clock_name = "clk",
                                     .inst_name = "clock_pad",
                                     .input_pin_name = "PAD",
                                     .output_pin_name = "C",
                                     .input_net_name = "clk_pad_in",
                                     .output_net_name = "clk",
                                     .kind = icts::ClockTracePropagationKind::kIoPad,
                                     .ownership_reason = "sdc_reachable_owned_transition"},
                                    {.clock_name = "clk",
                                     .inst_name = "i_mux",
                                     .input_pin_name = "A1",
                                     .output_pin_name = "Z",
                                     .input_net_name = "clk",
                                     .output_net_name = "mux_out",
                                     .kind = icts::ClockTracePropagationKind::kClockMux,
                                     .ownership_reason = "sdc_reachable_owned_transition"}};
  ASSERT_TRUE(_wrapper.readTraceClockTargets(_design, {clock_target}));
  ASSERT_EQ(_design.get_clocks().size(), 1U);
  auto* clock = _design.get_clocks().front();
  ASSERT_NE(clock, nullptr);

  EXPECT_TRUE(icts::ConditionClockNetwork(_design, *clock, _wrapper, _config).empty());
  ASSERT_EQ(_design.preexisting_clock_edits().inst_edits.size(), 1U);
  const auto& edit = _design.preexisting_clock_edits().inst_edits.at("i_mux");
  EXPECT_EQ(edit.new_location, (icts::Point<int>{900, 650}));
  EXPECT_EQ(edit.new_master, "MUX2_X2");
}

TEST_F(ClockSourceNormalizationFixtureInterface, ReceiverPinMaxTransitionVetoesMoveEvenWhenDriverDefaultTransitionIsLooser)
{
  buildDistribution({500, 1800}, false);
  for (const auto* name : {"M1", "M2"}) {
    auto* layer = dynamic_cast<idb::IdbLayerRouting*>(_layout.get_layers()->find_layer(name));
    ASSERT_NE(layer, nullptr);
    layer->set_edge_capacitance(0.01);
  }
  _config.set_max_buf_tran(1.0);
  _config.set_max_sink_tran(1.0);

  using Direction = idb::IdbConnectDirection;
  auto* weak_inv = addMaster("WEAK_INV", {{"A", Direction::kInput}, {"Y", Direction::kOutput}});
  ASSERT_NE(weak_inv, nullptr);
  setGeometry(*weak_inv, 100, 10);
  auto* inv = addInstance("u_inv", weak_inv, 110, 1800);
  ASSERT_NE(inv, nullptr);
  inv->set_status(idb::IdbPlacementStatus::kPlaced);
  inv->set_orient(idb::IdbOrient::kN_R0);
  instPin(inv, "A")->set_average_coordinate(120, 1810);
  instPin(inv, "Y")->set_average_coordinate(130, 1810);

  auto* mux_in = instPin(_mux, "A1");
  ASSERT_TRUE(_idb_design.disconnectPinFromNet(mux_in));
  connect("clk", {instPin(inv, "A")});
  connect("inv_out", {instPin(inv, "Y"), mux_in});

  icts::ClockTraceClockTarget clock_target;
  clock_target.clock_name = "clk";
  clock_target.clock_net_name = "clk";
  clock_target.terminal_net_names = {"mux_out"};
  clock_target.propagation_steps = {{.clock_name = "clk",
                                     .inst_name = "u_inv",
                                     .input_pin_name = "A",
                                     .output_pin_name = "Y",
                                     .input_net_name = "clk",
                                     .output_net_name = "inv_out",
                                     .kind = icts::ClockTracePropagationKind::kInverter,
                                     .ownership_reason = "sdc_reachable_owned_transition"},
                                    {.clock_name = "clk",
                                     .inst_name = "i_mux",
                                     .input_pin_name = "A1",
                                     .output_pin_name = "Z",
                                     .input_net_name = "inv_out",
                                     .output_net_name = "mux_out",
                                     .kind = icts::ClockTracePropagationKind::kClockMux,
                                     .ownership_reason = "sdc_reachable_owned_transition"}};
  ASSERT_TRUE(_wrapper.readTraceClockTargets(_design, {clock_target}));
  ASSERT_EQ(_design.get_clocks().size(), 1U);
  auto* clock = _design.get_clocks().front();
  ASSERT_NE(clock, nullptr);

  EXPECT_TRUE(icts::ConditionClockNetwork(_design, *clock, _wrapper, _config).empty());
  EXPECT_TRUE(_design.preexisting_clock_edits().inst_edits.empty());
  EXPECT_EQ(_design.findInst("i_mux")->get_cell_master(), "MUX2_X1");
  EXPECT_EQ(_design.findInst("i_mux")->get_location(), (icts::Point<int>{500, 1800}));
}

}  // namespace
}  // namespace icts_test

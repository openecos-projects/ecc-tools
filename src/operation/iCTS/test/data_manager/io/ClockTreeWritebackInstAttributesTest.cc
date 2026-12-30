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

#include "ClockTreeWritebackTestFixtures.hh"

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

  const auto mux = _netlist.findInstance("i_mux");
  ASSERT_TRUE(mux);
  EXPECT_EQ(_netlist.instance(mux).placement_status, eccdb::DesignPlacementStatus::kFixed) << "a fixed cell must stay fixed";
  EXPECT_EQ(_netlist.instance(mux).orientation, eccdb::DesignOrientation::kW) << "the writeback must not rotate a placed cell";
  EXPECT_EQ(_netlist.instance(mux).source, eccdb::DesignInstanceSource::kNetlist) << "the writeback must not relabel an input cell";
  ASSERT_TRUE(_netlist.contains(mux));
  EXPECT_EQ(_netlist.instance(mux).origin.x, 400) << "a fixed cell keeps the coordinate the floorplan gave it";
  EXPECT_EQ(_netlist.instance(mux).origin.y, 60);
}

TEST_F(ClockTreeWritebackInstAttributesFixtureInterface, WritebackKeepsAPlacedClockPathInstAttribute)
{
  buildPlacedClockPathDesign();
  ASSERT_TRUE(_mux);
  setStatus(_mux, eccdb::DesignPlacementStatus::kPlaced);
  setOrientation(_mux, eccdb::DesignOrientation::kFS);

  auto* clock = readTraceClock();
  ASSERT_NE(clock, nullptr);
  ASSERT_TRUE(ownsInst(*clock, "i_mux"));

  const auto summary = _wrapper.writeClocksDetailed(_design, {clock});
  ASSERT_TRUE(summary.success) << summary.reason;

  const auto mux = _netlist.findInstance("i_mux");
  ASSERT_TRUE(mux);
  EXPECT_EQ(_netlist.instance(mux).placement_status, eccdb::DesignPlacementStatus::kPlaced);
  EXPECT_EQ(_netlist.instance(mux).orientation, eccdb::DesignOrientation::kFS) << "a mirrored clock-path cell must stay mirrored";
  EXPECT_EQ(_netlist.instance(mux).source, eccdb::DesignInstanceSource::kNetlist);
  ASSERT_TRUE(_netlist.contains(mux));
  EXPECT_EQ(_netlist.instance(mux).origin.x, 400) << "a cell the clock path already owns keeps its placement";
  EXPECT_EQ(_netlist.instance(mux).origin.y, 60);
}

TEST_F(ClockTreeWritebackInstAttributesFixtureInterface, WritebackPlacesAPreexistingUnplacedClockPathInst)
{
  buildPlacedClockPathDesign();
  ASSERT_TRUE(_mux);
  setStatus(_mux, eccdb::DesignPlacementStatus::kUnplaced);
  setOrientation(_mux, eccdb::DesignOrientation::kN);

  auto* clock = readTraceClock();
  ASSERT_NE(clock, nullptr);
  ASSERT_TRUE(ownsInst(*clock, "i_mux"));

  const auto summary = _wrapper.writeClocksDetailed(_design, {clock});
  ASSERT_TRUE(summary.success) << summary.reason;

  const auto mux = _netlist.findInstance("i_mux");
  ASSERT_TRUE(mux);
  // A cell the input left unplaced still has to carry the clock, so the writeback resolves its
  // placement rather than leaving a dangling object in the written DEF.
  EXPECT_EQ(_netlist.instance(mux).placement_status, eccdb::DesignPlacementStatus::kPlaced);
  EXPECT_EQ(_netlist.instance(mux).orientation, eccdb::DesignOrientation::kN);
  EXPECT_EQ(_netlist.instance(mux).origin, (eccdb::Point{400, 60}));
}

TEST_F(ClockTreeWritebackInstAttributesFixtureInterface, FailedWritebackRestoresAPreexistingUnplacedClockPathInst)
{
  buildPlacedClockPathDesign();
  setStatus(_mux, eccdb::DesignPlacementStatus::kUnplaced);
  setOrientation(_mux, eccdb::DesignOrientation::kN);  // Native unplaced instances carry the DEF default orientation.
  auto* clock = readTraceClock();
  ASSERT_NE(clock, nullptr);
  auto* generated = addCanonicalBuffer(*clock);
  ASSERT_NE(generated, nullptr);
  generated->set_orientation(std::nullopt);

  const auto result = _wrapper.writeClocksDetailed(_design, {clock});
  EXPECT_FALSE(result.success);
  EXPECT_TRUE(result.idb_clock_tree_restored);
  EXPECT_EQ(_netlist.instance(_mux).placement_status, eccdb::DesignPlacementStatus::kUnplaced);
  EXPECT_EQ(_netlist.instance(_mux).orientation, eccdb::DesignOrientation::kN);
  EXPECT_EQ(_netlist.instance(_mux).origin.x, 400);
  EXPECT_EQ(_netlist.instance(_mux).origin.y, 60);
  EXPECT_EQ(_netlist.net(_netlist.instanceTerm(instPin(_mux, "A1")).net).name, "clk");
  EXPECT_FALSE(_netlist.findInstance("cts_oriented"));
}

TEST_F(ClockTreeWritebackInstAttributesFixtureInterface, WritebackPromotesUnroutedSignalClockNetToClockAndRestoresOnFailure)
{
  buildPlacedClockPathDesign();
  const auto root_net = _netlist.findNet("clk");
  ASSERT_TRUE(root_net);
  const auto select = _netlist.findNet("select");
  ASSERT_TRUE(select);
  auto properties = _netlist.net(root_net);
  properties.use = eccdb::DesignSignalUse::kSignal;
  _connectivity.setNetProperties(root_net, properties);

  auto* clock = readTraceClock();
  ASSERT_NE(clock, nullptr);
  auto* generated = addCanonicalBuffer(*clock);
  ASSERT_NE(generated, nullptr);
  generated->set_orientation(std::nullopt);

  const auto failed = _wrapper.writeClocksDetailed(_design, {clock});
  EXPECT_FALSE(failed.success);
  EXPECT_TRUE(failed.idb_clock_tree_restored);
  EXPECT_EQ(_netlist.net(root_net).use, eccdb::DesignSignalUse::kSignal);
  EXPECT_EQ(_netlist.net(select).use, eccdb::DesignSignalUse::kSignal);

  generated->set_orientation(icts::CellOrientation::kFS);
  const auto succeeded = _wrapper.writeClocksDetailed(_design, {clock});
  ASSERT_TRUE(succeeded.success) << succeeded.reason;
  EXPECT_EQ(_netlist.net(root_net).use, eccdb::DesignSignalUse::kClock);
  EXPECT_EQ(_netlist.net(select).use, eccdb::DesignSignalUse::kSignal);
}

TEST_F(ClockTreeWritebackInstAttributesFixtureInterface, WritebackPublishesCanonicalMirroredPinsAndPreservesOriginalPose)
{
  buildPlacedClockPathDesign();
  auto* clock = readTraceClock();
  ASSERT_NE(clock, nullptr);
  ASSERT_NE(addCanonicalBuffer(*clock), nullptr);
  const auto summary = _wrapper.writeClocksDetailed(_design, {clock});
  ASSERT_TRUE(summary.success) << summary.reason;
  const auto written = _netlist.findInstance("cts_oriented");
  ASSERT_TRUE(written);
  EXPECT_EQ(_netlist.instance(written).orientation, eccdb::DesignOrientation::kFS);
  EXPECT_EQ(_netlist.instance(written).origin.x, 1000);
  EXPECT_EQ(_netlist.instance(written).origin.y, 2000);
  EXPECT_EQ(pinPosition(written, "A").x, 1020);
  EXPECT_EQ(pinPosition(written, "A").y, 2370);
  EXPECT_EQ(pinPosition(written, "Y").y, 2300);
  EXPECT_EQ(_netlist.instance(_mux).orientation, eccdb::DesignOrientation::kW);
  EXPECT_EQ(_netlist.instance(_mux).placement_status, eccdb::DesignPlacementStatus::kFixed);
  EXPECT_EQ(_netlist.instance(_mux).origin.x, 400);
  EXPECT_EQ(_netlist.instance(_mux).origin.y, 60);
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
  EXPECT_FALSE(_netlist.findInstance("cts_oriented"));
  EXPECT_FALSE(_netlist.findNet("cts_oriented_net"));
  EXPECT_EQ(_netlist.instance(_mux).orientation, eccdb::DesignOrientation::kW);
  EXPECT_EQ(_netlist.instance(_mux).placement_status, eccdb::DesignPlacementStatus::kFixed);
}

TEST_F(ClockTreeWritebackInstAttributesFixtureInterface, NormalizedMuxAndAbsorbedStageWriteWithBothNonClockPinsIntact)
{
  buildPlacedClockPathDesign();
  setStatus(_mux, eccdb::DesignPlacementStatus::kPlaced);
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

  // An endpoint detached after tracing invalidates the retirement proof.
  // Reject the entire edit, including the otherwise valid mux move and resize.
  const auto stage = _netlist.findInstance("input_buffer");
  const auto internal = _netlist.findNet("mux_internal");
  const auto retained = _netlist.findNet("mux_out");
  ASSERT_TRUE(stage && internal && retained);
  const auto input = instPin(stage, "A");
  ASSERT_TRUE(input);
  const auto prior_pins = pinList(retained);
  const auto prior_mux = _netlist.instance(_mux);
  ASSERT_NO_THROW(_connectivity.disconnect(input, internal));
  const auto stale = _wrapper.writeClocksDetailed(_design, {clock});
  EXPECT_FALSE(stale.success);
  ASSERT_EQ(_netlist.findInstance("input_buffer"), stage);
  ASSERT_EQ(_netlist.findNet("mux_internal"), internal);
  EXPECT_FALSE(_netlist.instanceTerm(input).net);
  EXPECT_EQ(pinList(retained), prior_pins);
  EXPECT_EQ(_netlist.instance(_mux).master, prior_mux.master);
  EXPECT_EQ(_netlist.instance(_mux).origin, prior_mux.origin);
  EXPECT_EQ(_netlist.instance(_mux).orientation, prior_mux.orientation);
  ASSERT_NO_THROW(_connectivity.connect(input, internal));
  const auto result = _wrapper.writeClocksDetailed(_design, {clock});
  ASSERT_TRUE(result.success) << result.reason;
  EXPECT_EQ(_masters.cellMaster(_netlist.instance(_mux).master).name, "MUX2_X2");
  EXPECT_EQ(_netlist.instance(_mux).origin.x, 900);
  EXPECT_EQ(_netlist.instance(_mux).origin.y, 200);
  EXPECT_EQ(_netlist.instance(_mux).orientation, eccdb::DesignOrientation::kN);
  EXPECT_EQ(_netlist.net(_netlist.instanceTerm(instPin(_mux, "A2")).net).name, "clk_alt");
  EXPECT_EQ(_netlist.net(_netlist.instanceTerm(instPin(_mux, "S")).net).name, "select");
  EXPECT_EQ(_netlist.net(_netlist.instanceTerm(instPin(_mux, "Z")).net).name, "mux_out");
  EXPECT_FALSE(_netlist.findNet("mux_internal"));
  EXPECT_FALSE(_netlist.findInstance("input_buffer"));
  EXPECT_FALSE(_netlist.contains(stage));
  EXPECT_FALSE(_netlist.contains(input));
  EXPECT_FALSE(_netlist.contains(internal));
  const auto select = _netlist.findNet("select");
  ASSERT_TRUE(select);
  EXPECT_EQ(_netlist.net(select).use, eccdb::DesignSignalUse::kSignal);
  EXPECT_EQ(_netlist.blockTerm(_netlist.findBlockTerm("select")).net, select);
  EXPECT_EQ(_netlist.blockTerm(_netlist.findBlockTerm("clk_alt")).net, _netlist.findNet("clk_alt"));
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
  setStatus(_mux, eccdb::DesignPlacementStatus::kPlaced);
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
  EXPECT_EQ(_masters.cellMaster(_netlist.instance(_mux).master).name, "MUX2_X1");
  EXPECT_EQ(_netlist.instance(_mux).origin.x, 400);
  EXPECT_EQ(_netlist.instance(_mux).origin.y, 60);
  EXPECT_EQ(_netlist.instance(_mux).orientation, eccdb::DesignOrientation::kW);
  EXPECT_EQ(_netlist.instance(_mux).placement_status, eccdb::DesignPlacementStatus::kPlaced);
  EXPECT_EQ(_netlist.net(_netlist.instanceTerm(instPin(_mux, "A1")).net).name, "clk");
  EXPECT_EQ(_netlist.net(_netlist.instanceTerm(instPin(_mux, "A2")).net).name, "clk_alt");
  EXPECT_EQ(_netlist.net(_netlist.instanceTerm(instPin(_mux, "S")).net).name, "select");
  EXPECT_EQ(_netlist.net(_netlist.instanceTerm(instPin(_mux, "Z")).net).name, "mux_out");
}

TEST_F(ClockTreeWritebackInstAttributesFixtureInterface, RejectsMovingRoutedEndpointToEarlierUnroutedNetBeforeWriting)
{
  buildPlacedClockPathDesign();
  ASSERT_NO_THROW(_connectivity.renameNet(_netlist.findNet("clk"), "a"));
  ASSERT_NO_THROW(_connectivity.renameNet(_netlist.findNet("mux_out"), "z"));
  auto* clock = readTraceClock("a", "z");
  ASSERT_NE(clock, nullptr);
  auto* a = _design.findNet("a");
  auto* z = _design.findNet("z");
  auto* endpoint = _design.findPin("ff_a/CLK");
  ASSERT_NE(a, nullptr);
  ASSERT_NE(z, nullptr);
  ASSERT_NE(endpoint, nullptr);
  const auto native_a = _netlist.findNet("a");
  const auto native_z = _netlist.findNet("z");
  const auto native_endpoint = instPin(_netlist.findInstance("ff_a"), "CLK");
  ASSERT_TRUE(native_endpoint);
  const auto wire = addWire(native_z);
  ASSERT_TRUE(wire);
  const auto original_a = pinList(native_a);
  const auto original_z = pinList(native_z);
  ASSERT_EQ(_netlist.instanceTerm(native_endpoint).net, native_z);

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
  EXPECT_EQ(write.failed_clock, clock->get_clock_name());
  EXPECT_EQ(pinList(native_a), original_a);
  EXPECT_EQ(pinList(native_z), original_z);
  EXPECT_EQ(_netlist.instanceTerm(native_endpoint).net, native_z);
  ASSERT_EQ(_db.design().routingStorage().wires(native_z).size(), 1U);
  EXPECT_EQ(_db.design().routingStorage().wires(native_z).front(), wire);
}

TEST_F(ClockTreeWritebackInstAttributesFixtureInterface, EarlierClockNetSplitRestoresSourcePinsOnFailureAndPreservesMembershipOrderOnRetry)
{
  buildPlacedClockPathDesign(true);
  auto* clock = readTraceClock();
  ASSERT_NE(clock, nullptr);
  ASSERT_NE(addCanonicalBuffer(*clock), nullptr);
  const auto input_net = _netlist.findNet("mux_out");
  auto* modeled_source = _design.findNet("mux_out");
  const auto first_sink = _netlist.findInstance("ff_a");
  const auto first_clock_pin = instPin(first_sink, "CLK");
  const auto second_clock_pin = instPin(_netlist.findInstance("ff_b"), "CLK");
  const auto kept_pin = instPin(first_sink, "KEEP");
  ASSERT_TRUE(kept_pin);
  ASSERT_NO_THROW(_connectivity.connect(kept_pin, input_net));
  auto* modeled_sink = _design.findPin("ff_a/CLK")->get_inst();
  auto* modeled_kept = _design.commitPin(std::make_unique<icts::Pin>("KEEP", icts::PinType::kIn, icts::Point<int>{1200, 0}, modeled_sink));
  ASSERT_NE(modeled_kept, nullptr);
  modeled_sink->add_pin(modeled_kept);
  modeled_kept->set_net(modeled_source);
  modeled_source->add_ignore_load(modeled_kept);

  const auto data_net = _connectivity.createNet({.name = "unchanged_data", .use = eccdb::DesignSignalUse::kSignal});
  ASSERT_NO_THROW(_connectivity.connect(second_clock_pin, data_net));
  const auto before_pins = pinList(input_net);
  const auto before_insts = instList(input_net);
  const auto data_pins = pinList(data_net);
  const auto data_insts = instList(data_net);
  const auto failed = _wrapper.writeClocksDetailed(_design, {clock});
  EXPECT_FALSE(failed.success);
  EXPECT_TRUE(failed.idb_clock_tree_restored);
  EXPECT_EQ(failed.failed_net, "mux_out");
  EXPECT_EQ(failed.failed_clock, clock->get_clock_name());
  EXPECT_EQ(failed.reason, "clock_tree_pin_current_net_out_of_scope");
  EXPECT_EQ(pinList(input_net), before_pins);
  EXPECT_EQ(instList(input_net), before_insts);
  EXPECT_EQ(_netlist.instanceTerm(first_clock_pin).net, input_net);
  EXPECT_EQ(_netlist.instanceTerm(kept_pin).net, input_net);
  EXPECT_EQ(_netlist.instanceTerm(second_clock_pin).net, data_net);
  EXPECT_EQ(pinList(data_net), data_pins);
  EXPECT_EQ(instList(data_net), data_insts);
  EXPECT_FALSE(_netlist.findNet("cts_oriented_net"));
  EXPECT_FALSE(_netlist.findInstance("cts_oriented"));
  EXPECT_FALSE(_design.isInputInst("cts_oriented"));
  EXPECT_FALSE(_design.isInputNet("cts_oriented_net"));

  ASSERT_NO_THROW(_connectivity.connect(second_clock_pin, input_net));
  const auto write = _wrapper.writeClocksDetailed(_design, {clock});
  ASSERT_TRUE(write.success) << write.reason;
  const auto buffer = _netlist.findInstance("cts_oriented");
  const auto split = _netlist.findNet("cts_oriented_net");
  ASSERT_TRUE(buffer);
  ASSERT_TRUE(split);
  const auto split_pins = std::vector{instPin(buffer, "Y"), first_clock_pin};
  const auto retained_pins = std::vector{instPin(_mux, "Z"), second_clock_pin, instPin(buffer, "A"), kept_pin};
  const auto retained_insts = std::vector{_mux, _netlist.instanceTerm(second_clock_pin).instance, buffer, first_sink};
  EXPECT_EQ(pinList(split), split_pins);
  EXPECT_EQ(pinList(input_net), retained_pins);
  EXPECT_EQ(instList(input_net), retained_insts);
  EXPECT_EQ(_netlist.instanceTerm(kept_pin).net, input_net);
  EXPECT_EQ(_netlist.net(_netlist.instanceTerm(instPin(_mux, "S")).net).name, "select");
  EXPECT_TRUE(pinList(data_net).empty());

  EXPECT_TRUE(_design.isInputInst("cts_oriented"));
  EXPECT_TRUE(_design.isInputNet("cts_oriented_net"));
  const auto repeated = _wrapper.writeClocksDetailed(_design, {clock});
  ASSERT_TRUE(repeated.success) << repeated.reason;
  EXPECT_EQ(repeated.inserted_inst_count, 0U);
  EXPECT_EQ(repeated.inserted_net_count, 0U);
  EXPECT_EQ(_netlist.findNet("cts_oriented_net"), split);
  EXPECT_EQ(_netlist.findInstance("cts_oriented"), buffer);
  EXPECT_EQ(pinList(split), split_pins);
  EXPECT_EQ(pinList(input_net), retained_pins);
  EXPECT_EQ(instList(input_net), retained_insts);
}

TEST_F(ClockTreeWritebackInstAttributesFixtureInterface, MultipleClocksKeepMuxBranchAlternateInputAndControlOrder)
{
  buildPlacedClockPathDesign();
  ASSERT_NE(readTraceClock("clk", "mux_out", true), nullptr);
  const auto clocks = _design.get_clocks();
  ASSERT_EQ(clocks.size(), 2U);
  const auto branch = _netlist.findNet("mux_out");
  const auto alternate = _netlist.findNet("clk_alt");
  const auto select = _netlist.findNet("select");
  const auto branch_pins = pinList(branch);
  const auto branch_insts = instList(branch);
  const auto alternate_pins = pinList(alternate);
  const auto alternate_insts = instList(alternate);
  const auto control_pins = pinList(select);
  const auto control_insts = instList(select);
  const auto write = _wrapper.writeClocksDetailed(_design, clocks);
  ASSERT_TRUE(write.success) << write.reason;
  EXPECT_EQ(pinList(branch), branch_pins);
  EXPECT_EQ(instList(branch), branch_insts);
  EXPECT_EQ(pinList(alternate), alternate_pins);
  EXPECT_EQ(instList(alternate), alternate_insts);
  EXPECT_EQ(pinList(select), control_pins);
  EXPECT_EQ(instList(select), control_insts);
  for (const auto id : {alternate, select}) {
    const auto port = _netlist.findBlockTerm(_netlist.net(id).name);
    ASSERT_TRUE(port);
    EXPECT_EQ(_netlist.blockTerm(port).net, id);
    ASSERT_EQ(_netlist.blockTerms(id).size(), 1U);
    EXPECT_EQ(_netlist.blockTerms(id).front(), port);
  }
  EXPECT_EQ(_netlist.instanceTerm(instPin(_mux, "A2")).net, alternate);
  EXPECT_EQ(_netlist.instanceTerm(instPin(_mux, "S")).net, select);
}

TEST_F(ClockTreeWritebackInstAttributesFixtureInterface, RejectsAuthorizedMuxMasterAndPoseEditOnRoutedSelectNet)
{
  buildPlacedClockPathDesign();
  setStatus(_mux, eccdb::DesignPlacementStatus::kPlaced);
  auto* clock = readTraceClock();
  ASSERT_NE(clock, nullptr);
  resolveEditConstraints();
  ASSERT_TRUE(moveAndResizeMux(*clock));
  const auto clock_wire = addWire(_netlist.findNet("clk"));
  ASSERT_TRUE(clock_wire);
  const auto routed_clock = _wrapper.writeClocksDetailed(_design, {clock});
  ASSERT_FALSE(routed_clock.success);
  EXPECT_EQ(routed_clock.reason, "clock_tree_routed_preexisting_inst_edit_forbidden");
  EXPECT_EQ(routed_clock.failed_net, "clk");
  EXPECT_EQ(routed_clock.failed_clock, clock->get_clock_name());
  ASSERT_TRUE(eccdb::RoutingService(_db.context()).destroyWire(clock_wire));

  const auto select = _netlist.findNet("select");
  ASSERT_TRUE(addWire(select));
  const auto select_pin = instPin(_mux, "S");

  const auto write = _wrapper.writeClocksDetailed(_design, {clock});
  EXPECT_FALSE(write.success);
  EXPECT_FALSE(write.idb_clock_tree_restored);
  EXPECT_EQ(write.reason, "clock_tree_routed_preexisting_inst_edit_forbidden");
  EXPECT_EQ(write.failed_net, "select");
  EXPECT_TRUE(write.failed_clock.empty());
  EXPECT_EQ(_masters.cellMaster(_netlist.instance(_mux).master).name, "MUX2_X1");
  EXPECT_EQ(_netlist.instance(_mux).origin.x, 400);
  EXPECT_EQ(_netlist.instance(_mux).origin.y, 60);
  EXPECT_EQ(_netlist.instance(_mux).orientation, eccdb::DesignOrientation::kW);
  EXPECT_EQ(instPin(_mux, "S"), select_pin);
  EXPECT_EQ(_netlist.instanceTerm(instPin(_mux, "S")).net, select);
}

TEST_F(ClockTreeWritebackInstAttributesFixtureInterface, UnauthorizedMuxPoseChangeFails)
{
  buildPlacedClockPathDesign();
  setStatus(_mux, eccdb::DesignPlacementStatus::kPlaced);
  auto* clock = readTraceClock();
  ASSERT_NE(clock, nullptr);
  _design.findInst("i_mux")->set_location({900, 200});
  EXPECT_FALSE(_wrapper.writeClocksDetailed(_design, {clock}).success);
  EXPECT_EQ(_netlist.instance(_mux).origin.x, 400);
}

TEST_F(ClockGateResizeFixture, FixedGateRejectsResizeAndUnauthorizedWriteback)
{
  ASSERT_NO_FATAL_FAILURE(buildGate(true));
  setStatus(_gate, eccdb::DesignPlacementStatus::kFixed);
  _built->findInst("gate")->set_placement_status(icts::PlacementStatus::kFixed);
  EXPECT_EQ(resize(), 0U);
  EXPECT_TRUE(_built->preexisting_clock_edits().gate_resizes.empty());
  EXPECT_EQ(_built->findInst("gate")->get_cell_master(), _old_master);
  _built->findInst("gate")->set_cell_master(_new_master);
  EXPECT_FALSE(_wrapper.writeClocksDetailed(*_built, _built->get_clocks()).success);
  EXPECT_EQ(currentMaster(_gate), _old_master);
  EXPECT_EQ(_netlist.instance(_gate).placement_status, eccdb::DesignPlacementStatus::kFixed);
}

TEST_F(ClockGateResizeFixture, CoverAndDontTouchGateRejectResize)
{
  ASSERT_NO_FATAL_FAILURE(buildGate(false));
  setStatus(_gate, eccdb::DesignPlacementStatus::kCover);
  _built->findInst("gate")->set_placement_status(icts::PlacementStatus::kCover);
  EXPECT_EQ(resize(), 0U);
  setStatus(_gate, eccdb::DesignPlacementStatus::kPlaced);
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

TEST_F(ClockGateResizeFixture, StateTableGatesMatchOnlyEquivalentInternalStateAndOutputBehavior)
{
  using Direction = eccdb::LibraryMasterTermDirection;
  const auto path = (std::filesystem::path(__FILE__).parent_path() / "ClockGateResize.lib").string();
  ASSERT_TRUE(_db.loadLiberty({path}));
  for (const auto* name : {"TABLE_BASE", "TABLE_EQUAL", "TABLE_ROW", "TABLE_ORDER", "TABLE_OUTPUT", "TABLE_BANK", "TABLE_ROLE", "TABLE_NODE", "TABLE_EXTRA"}) {
    const auto master = addMaster(name, {{"C", Direction::kInput}, {"E", Direction::kInput}, {"Y", Direction::kOutput}, {"T", Direction::kInput},
                                         {"VP", Direction::kInOut}, {"VG", Direction::kInOut}});
    setGeometry(master, 100, 10);
  }
  _wrapper.init(_db.source({}, "M1"));
  EXPECT_EQ(_wrapper.queryClockResizeMasters("TABLE_BASE", "C", "Y"), std::vector<std::string>{"TABLE_EQUAL"});
}

TEST_F(ClockGateResizeFixture, AllowsInteriorRailTapsAndRejectsAnOffsetAbutment)
{
  ASSERT_NO_FATAL_FAILURE(buildGate(false));
  const auto original = _masters.findCellMaster(_old_master);
  const auto replacement = _masters.findCellMaster(_new_master);
  const auto add_rail = [&](eccdb::LibraryCellMasterId cell) {
    return addMetal(_terms.findMasterTerm(cell, "VP"), {0, 5, static_cast<int>(_masters.cellMaster(cell).width), 10});
  };
  ASSERT_TRUE(add_rail(original));
  const auto candidate_rail = add_rail(replacement);
  ASSERT_TRUE(candidate_rail);
  const auto append_rail = [&](eccdb::Rect rect) {
    auto port = _ports.masterPort(candidate_rail);
    port.layer_clauses.at(0).geometry.rects.push_back(rect);
    _ports.updateMasterPort(candidate_rail, std::move(port));
  };
  append_rail({15, 8, 25, 20});
  EXPECT_EQ(_wrapper.queryClockResizeMasters(_old_master, "C", "Y"), std::vector<std::string>{_new_master});

  append_rail({-15, 5, 15, 20});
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
  setStatus(_upstream, eccdb::DesignPlacementStatus::kFixed);
  _built->findInst("upstream")->set_placement_status(icts::PlacementStatus::kFixed);
  const auto original_master = _built->findInst("upstream")->get_cell_master();
  const auto origin = _built->findInst("upstream")->get_location();

  ASSERT_EQ(resize(), 1U);
  const auto& receipts = _built->preexisting_clock_edits().gate_resizes;
  ASSERT_EQ(receipts.size(), 1U);
  EXPECT_EQ(receipts.front().resized_instances, std::vector<std::string>{"gate"});
  const auto write = _wrapper.writeClocksDetailed(*_built, _built->get_clocks());
  ASSERT_TRUE(write.success) << write.reason;
  EXPECT_EQ(currentMaster(_gate), _new_master);
  EXPECT_EQ(currentMaster(_upstream), original_master);
  EXPECT_EQ(_netlist.instance(_upstream).placement_status, eccdb::DesignPlacementStatus::kFixed);
  EXPECT_EQ(_netlist.instance(_upstream).origin.x, origin.get_x());
  EXPECT_EQ(_netlist.instance(_upstream).origin.y, origin.get_y());
}

TEST_F(ClockGateResizeFixture, GateResizeCertifiesBaselineWithExtrapolatedClockArc)
{
  ASSERT_NO_FATAL_FAILURE(buildGate(false));
  // The original inverter delivers 0.08 ns. The original gate's C -> Y
  // delay and transition tables end at 0.02 ns on the input-slew axis.
  setStatus(_upstream, eccdb::DesignPlacementStatus::kFixed);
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
  EXPECT_EQ(currentMaster(_gate), _old_master);
  EXPECT_EQ(currentMaster(_upstream), "INV_FAST_REPLACEMENT");
  EXPECT_EQ(_netlist.net(_netlist.instanceTerm(instPin(_upstream, "Y")).net).name, "pre_gate");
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
  EXPECT_EQ(currentMaster(_gate), _old_master);
  EXPECT_EQ(currentMaster(_upstream), "INV_ORIGINAL");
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
  const auto master = _masters.findCellMaster("REPEATER");
  const auto neighbor = addInstance("neighbor", master, 900, 500);
  ASSERT_EQ(_netlist.instance(neighbor).placement_status, eccdb::DesignPlacementStatus::kPlaced);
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
  EXPECT_EQ(_netlist.instance(neighbor).origin.x, 900);
  EXPECT_TRUE(_built->preexisting_clock_edits().inst_edits.empty());

  setStatus(neighbor, eccdb::DesignPlacementStatus::kFixed);
  cache.release();
  EXPECT_FALSE(icts::PlanClockGateResizePlacement(*_built, _wrapper, std::span(&target, 1U), true, cache));
  EXPECT_EQ(_netlist.instance(neighbor).origin.x, 900);
  EXPECT_EQ(currentMaster(_gate), _old_master);
  EXPECT_TRUE(_built->preexisting_clock_edits().inst_edits.empty());
}

TEST_F(ClockGateResizeFixture, ExpandsOpenSiteWindowForTwoWidenedClockCells)
{
  ASSERT_NO_FATAL_FAILURE(buildGate(false));
  const auto next_gate = _masters.findCellMaster(_new_master);
  setWidth(next_gate, 200);
  const auto next_inv = _masters.findCellMaster("INV_REPLACEMENT");
  setWidth(next_inv, 300);
  const auto occupied = _masters.findCellMaster("REPEATER");
  for (int y = 300; y <= 750; y += 50) {
    for (int x = 0; x <= 900; x += 100) {
      if (y == 500 && (x == 300 || x == 500 || x == 900)) {
        continue;
      }
      const auto name = "occupant_" + std::to_string(x) + "_" + std::to_string(y);
      const auto blocker = addInstance(name, occupied, x, y);
      setStatus(blocker, eccdb::DesignPlacementStatus::kFixed);
      ASSERT_EQ(_netlist.instance(blocker).placement_status, eccdb::DesignPlacementStatus::kFixed);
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
  const auto next_gate = _masters.findCellMaster(_new_master);
  setWidth(next_gate, 400);
  const auto next_inv = _masters.findCellMaster("INV_REPLACEMENT");
  setWidth(next_inv, 400);
  const auto sink = _netlist.findInstance("receiver");
  ASSERT_TRUE(sink);
  _instances.place(sink, {800, 500}, eccdb::DesignOrientation::kN, eccdb::DesignPlacementStatus::kFixed);
  ASSERT_EQ(_netlist.instance(sink).placement_status, eccdb::DesignPlacementStatus::kFixed);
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
  EXPECT_EQ(_netlist.instance(sink).origin.x, 800);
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
    const auto written = _netlist.findInstance(move.inst_name);
    ASSERT_TRUE(written);
    EXPECT_EQ(_netlist.instance(written).origin.x, move.new_origin.get_x());
    EXPECT_EQ(_netlist.instance(written).origin.y, move.new_origin.get_y());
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
  EXPECT_EQ(currentMaster(_gate), _old_master);
  EXPECT_FALSE(_netlist.findInstance(moves.front().inst_name));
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
  EXPECT_EQ(currentMaster(_gate), _old_master);
  EXPECT_EQ(_sta.collectClockGraph(_source)->nodes.size(), source->nodes.size());
}

TEST_F(ClockGateResizeFixture, NativeGatingRegressionDiscardsAllEdits)
{
  ASSERT_NO_FATAL_FAILURE(buildGate(true, false, true));
  const auto* baseline = _built.get();
  EXPECT_EQ(resize(), 0U);
  EXPECT_EQ(_built.get(), baseline);
  EXPECT_TRUE(_built->preexisting_clock_edits().inst_edits.empty());
  EXPECT_EQ(currentMaster(_gate), _old_master);
  EXPECT_EQ(_netlist.net(_netlist.instanceTerm(instPin(_gate, "T")).net).name, "scan");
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
    const auto net = _netlist.findNet(name);
    ASSERT_TRUE(net);
    const auto route = addWire(net);
    ASSERT_TRUE(route);
    EXPECT_TRUE(icts::ConditionClockNetwork(_design, *clock, _wrapper, _config).empty());
    EXPECT_TRUE(_design.preexisting_clock_edits().inst_edits.empty());
    EXPECT_EQ(mux->get_cell_master(), "MUX2_X1");
    EXPECT_EQ(mux->get_location(), (icts::Point<int>{500, 1800}));
    ASSERT_TRUE(eccdb::RoutingService(_db.context()).destroyWire(route));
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
  setStatus(_mux, eccdb::DesignPlacementStatus::kFixed);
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

  const auto retained = _netlist.findNet("mux_out");
  ASSERT_TRUE(retained);
  const auto first = _netlist.findInstance("first");
  const auto second = _netlist.findInstance("second");
  const auto upstream = _netlist.findNet("mux_internal");
  const auto downstream = _netlist.findNet("next_internal");
  ASSERT_TRUE(first && second && upstream && downstream);
  const auto write = _wrapper.writeClocksDetailed(_design, {clock});
  ASSERT_TRUE(write.success) << write.reason;
  EXPECT_FALSE(_netlist.contains(first));
  EXPECT_FALSE(_netlist.contains(second));
  EXPECT_FALSE(_netlist.contains(upstream));
  EXPECT_FALSE(_netlist.contains(downstream));
  EXPECT_FALSE(_netlist.findInstance("first"));
  EXPECT_FALSE(_netlist.findInstance("second"));
  EXPECT_FALSE(_netlist.findNet("mux_internal"));
  EXPECT_FALSE(_netlist.findNet("next_internal"));
  EXPECT_EQ(_netlist.findNet("mux_out"), retained);
  EXPECT_EQ(driver(retained), instPin(_mux, "Z"));
  EXPECT_EQ(loadCount(retained), loads.size());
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

  using Direction = eccdb::LibraryMasterTermDirection;
  const auto master = addMaster("SIDE_LOAD", {{"D", Direction::kInput}});
  const auto side = addInstance("untraced", master, 600, 1500);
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
  const auto first = _netlist.findInstance("inv_first");
  const auto second = _netlist.findInstance("inv_second");
  const auto tail = _netlist.findNet("inv_tail");
  const auto branch = _netlist.findNet("mux_out");
  ASSERT_TRUE(first && second && tail && branch);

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
  EXPECT_FALSE(_netlist.contains(first));
  EXPECT_FALSE(_netlist.contains(second));
  EXPECT_FALSE(_netlist.contains(tail));
  EXPECT_FALSE(_netlist.contains(branch));
  EXPECT_FALSE(_netlist.findInstance("inv_first"));
  EXPECT_FALSE(_netlist.findInstance("inv_second"));
  EXPECT_FALSE(_netlist.findNet("inv_tail"));
  EXPECT_FALSE(_netlist.findNet("mux_out"));
  const auto native_mid = _netlist.findNet("inv_mid");
  ASSERT_TRUE(native_mid);
  EXPECT_EQ(driver(native_mid), instPin(_mux, "Z"));
  EXPECT_EQ(loadCount(native_mid), child_loads.size());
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
  ASSERT_NO_FATAL_FAILURE(populateSpliceContexts(*old_geometry, *new_geometry, old_origin, new_origin, resident, overlay));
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
    const auto native_net = _netlist.findNet(net_name);
    ASSERT_TRUE(native_net);
    ASSERT_TRUE(addWire(native_net));
  }

  EXPECT_TRUE(icts::ConditionClockNetwork(_design, *clock, _wrapper, _config).empty());
  EXPECT_NE(_design.findInst("routed_buf"), nullptr);
  EXPECT_TRUE(_design.preexisting_clock_edits().absorbed_insts.empty());
  EXPECT_TRUE(_design.preexisting_clock_edits().absorbed_preexisting_net_names.empty());

  const auto write = _wrapper.writeClocksDetailed(_design, {clock});
  EXPECT_TRUE(write.success) << write.reason;
  EXPECT_TRUE(_netlist.findInstance("routed_buf"));
  EXPECT_TRUE(_netlist.findNet("routed_mid"));
  EXPECT_TRUE(_netlist.findNet("mux_out"));
}

TEST_F(ClockSourceNormalizationFixtureInterface, NormalizesFencedMuxWithinOwnFenceAndRejectsWritebackOutsideFence)
{
  buildDistribution({500, 1800});
  auto mux_data = _netlist.instance(_mux);
  mux_data.region
      = _db.design().constraintStorage().createRegion({.name = "mux_fence", .type = eccdb::DesignRegionType::kFence, .rectangles = {{400, 1600, 900, 1900}}});
  ASSERT_TRUE(mux_data.region);
  mux_data.flags |= eccdb::DesignInstanceFlag::kHasRegion;
  _instances.update(_mux, mux_data);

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
  auto mux_data = _netlist.instance(_mux);
  mux_data.region
      = _db.design().constraintStorage().createRegion({.name = "mux_fence", .type = eccdb::DesignRegionType::kFence, .rectangles = {{400, 1600, 900, 1900}}});
  ASSERT_TRUE(mux_data.region);
  mux_data.flags |= eccdb::DesignInstanceFlag::kHasRegion;
  _instances.update(_mux, mux_data);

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
  EXPECT_EQ(_netlist.instance(_mux).origin.x, 500);
  EXPECT_EQ(_netlist.instance(_mux).origin.y, 1800);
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
  const auto retained_native_net = _netlist.findNet("mux_out");
  ASSERT_TRUE(retained_native_net);
  const auto wire = addWire(retained_native_net);
  ASSERT_TRUE(wire);
  const auto prior_pins = pinList(retained_native_net);
  const auto prior_use = _netlist.net(retained_native_net).use;
  ASSERT_TRUE(_wrapper.hasPreexistingNetRouting("mux_out"));
  EXPECT_FALSE(_wrapper.hasPreexistingNetRouting("unrouted_mid"));

  EXPECT_TRUE(icts::ConditionClockNetwork(_design, *clock, _wrapper, _config).empty());
  EXPECT_NE(_design.findInst("routed_buf"), nullptr);
  EXPECT_TRUE(_design.preexisting_clock_edits().absorbed_insts.empty());
  EXPECT_TRUE(_design.preexisting_clock_edits().rewired_preexisting_net_names.empty());

  const auto write = _wrapper.writeClocksDetailed(_design, {clock});
  EXPECT_TRUE(write.success) << write.reason;
  EXPECT_TRUE(_netlist.findInstance("routed_buf"));
  EXPECT_TRUE(_netlist.findNet("unrouted_mid"));
  EXPECT_EQ(_netlist.findNet("mux_out"), retained_native_net);
  EXPECT_EQ(pinList(retained_native_net), prior_pins);
  EXPECT_EQ(_netlist.net(retained_native_net).use, prior_use);
  ASSERT_EQ(_db.design().routingStorage().wires(retained_native_net).size(), 1U);
  EXPECT_EQ(_db.design().routingStorage().wires(retained_native_net).front(), wire);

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
  EXPECT_EQ(pinList(retained_native_net), prior_pins);
  ASSERT_EQ(_db.design().routingStorage().wires(retained_native_net).size(), 1U);
  EXPECT_EQ(_db.design().routingStorage().wires(retained_native_net).front(), wire);
}

TEST_F(ClockSourceNormalizationFixtureInterface, RejectsRewiringPreexistingRoutedClockNetDuringDirectWriteback)
{
  buildDistribution({900, 650});
  auto* clock = readTraceClock();
  ASSERT_NE(clock, nullptr);
  const auto mux_out_native = _netlist.findNet("mux_out");
  ASSERT_TRUE(mux_out_native);
  ASSERT_TRUE(addWire(mux_out_native));
  ASSERT_TRUE(_wrapper.hasPreexistingNetRouting("mux_out"));

  auto* mux_out = _design.findNet("mux_out");
  ASSERT_NE(mux_out, nullptr);
  ASSERT_GE(mux_out->get_loads().size(), 2U);
  const auto original_load_count = loadCount(mux_out_native);
  auto loads = mux_out->get_loads();
  auto* removed_load = loads.back();
  removed_load->set_net(nullptr);
  loads.pop_back();
  mux_out->set_loads(loads);
  clock->remove_load(removed_load);

  const auto write = _wrapper.writeClocksDetailed(_design, {clock});
  EXPECT_FALSE(write.success);
  EXPECT_EQ(write.reason, "clock_tree_routed_preexisting_net_rewire_forbidden");
  EXPECT_EQ(write.failed_net, "mux_out");
  EXPECT_EQ(write.failed_clock, clock->get_clock_name());
  EXPECT_EQ(loadCount(mux_out_native), original_load_count);
}

TEST_F(ClockSourceNormalizationFixtureInterface, UnbufferedUpstreamInverterVetoesMuxMoveExceedingCapOrSlewAtMovedCoordinates)
{
  buildDistribution({500, 1800}, false);
  for (auto layer : {_m1, _m2}) {
    ASSERT_TRUE(layer);
    _db.technology().routingLayerStorage().routingLayer(layer).edge_capacitance = 0.02;
  }
  using Direction = eccdb::LibraryMasterTermDirection;
  const auto weak_inv = addMaster("WEAK_INV", {{"A", Direction::kInput}, {"Y", Direction::kOutput}});
  ASSERT_TRUE(weak_inv);
  setGeometry(weak_inv, 100, 10);
  const auto inv = addInstance("u_inv", weak_inv, 100, 1800);
  ASSERT_TRUE(inv);
  setStatus(inv, eccdb::DesignPlacementStatus::kPlaced);
  setOrientation(inv, eccdb::DesignOrientation::kN);
  ASSERT_EQ(pinPosition(inv, "A"), (eccdb::Point{110, 1810}));
  ASSERT_EQ(pinPosition(inv, "Y"), (eccdb::Point{120, 1810}));

  const auto mux_in = instPin(_mux, "A1");
  ASSERT_NO_THROW(_connectivity.disconnect(mux_in, _netlist.instanceTerm(mux_in).net));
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
  for (auto layer : {_m1, _m2}) {
    ASSERT_TRUE(layer);
    _db.technology().routingLayerStorage().routingLayer(layer).edge_capacitance = 0.04;
  }
  _config.set_max_cap(0.25);

  const auto pad = _netlist.findInstance("clock_pad");
  ASSERT_TRUE(pad);
  const auto pad_master = _netlist.instance(pad).master;
  auto pad_data = _masters.cellMaster(pad_master);
  pad_data.type = eccdb::LibraryCellMasterType::kPad;
  _masters.updateCellMaster(pad_master, pad_data);
  const auto pad_in = instPin(pad, "PAD");
  ASSERT_TRUE(pad_in);
  ASSERT_TRUE(addMetal(_netlist.instanceTerm(pad_in).master_term, {-1, -1, 1, 1}));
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
  for (auto layer : {_m1, _m2}) {
    ASSERT_TRUE(layer);
    _db.technology().routingLayerStorage().routingLayer(layer).edge_capacitance = 0.01;
  }
  _config.set_max_buf_tran(1.0);
  _config.set_max_sink_tran(1.0);

  using Direction = eccdb::LibraryMasterTermDirection;
  const auto weak_inv = addMaster("WEAK_INV", {{"A", Direction::kInput}, {"Y", Direction::kOutput}});
  ASSERT_TRUE(weak_inv);
  setGeometry(weak_inv, 100, 10);
  const auto inv = addInstance("u_inv", weak_inv, 110, 1800);
  ASSERT_TRUE(inv);
  setStatus(inv, eccdb::DesignPlacementStatus::kPlaced);
  setOrientation(inv, eccdb::DesignOrientation::kN);
  ASSERT_EQ(pinPosition(inv, "A"), (eccdb::Point{120, 1810}));
  ASSERT_EQ(pinPosition(inv, "Y"), (eccdb::Point{130, 1810}));

  const auto mux_in = instPin(_mux, "A1");
  ASSERT_NO_THROW(_connectivity.disconnect(mux_in, _netlist.instanceTerm(mux_in).net));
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

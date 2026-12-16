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
#include "IdbTerm.h"
#include "IdbUnits.h"
#include "data_manager/adapter/fast_sta/builder/FastSTABuilder.hh"
#include "data_manager/adapter/fast_sta/clock_tree/FastSTAClockTree.hh"
#include "data_manager/adapter/fast_sta/liberty/FastSTALiberty.hh"
#include "data_manager/adapter/fast_sta/state/FastSTAClockState.hh"
#include "data_manager/adapter/sdc/clock_trace/ClockTrace.hh"
#include "data_manager/config/Config.hh"
#include "data_manager/constraints/TimingConstraints.hh"
#include "data_manager/design/Clock.hh"
#include "data_manager/design/Design.hh"
#include "data_manager/design/Inst.hh"
#include "data_manager/design/InstEditAuthority.hh"
#include "data_manager/design/Net.hh"
#include "data_manager/design/Pin.hh"
#include "data_manager/io/Wrapper.hh"
#include "dm_config.h"
#include "gtest/gtest.h"
#include "idm.h"
#include "module/synthesis/conditioning/ClockConditioner.hh"

namespace idb {
class IdbNet;
}

namespace icts_test {
namespace {

using PortSpec = std::pair<std::string, idb::IdbConnectDirection>;

// A clock path that already exists in the input DEF is made of real cells (an I/O pad, a clock
// mux, clock buffers) and the clock tree is only built *around* them. Their orientation,
// placement status, instance type and coordinate are floorplan decisions the writeback has no
// business rewriting, yet it used to place every instance of the clock model with a hard-coded N
// orientation and PLACED status, which silently un-rotated and un-fixed those cells in the
// written DEF.
class ClockTreeWritebackInstAttributesFixtureInterface : public testing::Test
{
 protected:
  ClockTreeWritebackInstAttributesFixtureInterface() : _idb_design(&_layout) {}

  auto addMaster(const std::string& name, const std::vector<PortSpec>& ports) -> idb::IdbCellMaster*
  {
    auto* master = _layout.get_cell_master_list()->set_cell_master(name);
    EXPECT_NE(master, nullptr);
    if (master == nullptr) {
      return nullptr;
    }
    master->set_type(idb::CellMasterType::kCore);
    for (const auto& [port_name, direction] : ports) {
      auto* term = master->add_term(port_name);
      EXPECT_NE(term, nullptr);
      if (term != nullptr) {
        term->set_direction(direction);
        term->set_type(idb::IdbConnectType::kSignal);
      }
    }
    return master;
  }

  auto addInstance(const std::string& name, idb::IdbCellMaster* master, int32_t x, int32_t y) -> idb::IdbInstance*
  {
    auto* inst = _idb_design.get_instance_list()->add_instance(name);
    EXPECT_NE(inst, nullptr);
    if (inst != nullptr) {
      inst->set_cell_master(master);
      inst->set_coodinate(x, y, false);
    }
    return inst;
  }

  // A clock source has to be a top-level port for the trace to resolve a driver. The term is held
  // in a local because every set_term() call hands back a fresh term.
  auto addClockPort(const std::string& name, int32_t x, int32_t y) -> idb::IdbPin*
  {
    auto* pin = _idb_design.createOrFindIoPin(name);
    EXPECT_NE(pin, nullptr);
    if (pin == nullptr) {
      return nullptr;
    }
    auto* term = pin->set_term();
    term->set_name(name);
    term->set_direction(idb::IdbConnectDirection::kInput);
    term->set_type(idb::IdbConnectType::kSignal);
    pin->set_average_coordinate(x, y);
    return pin;
  }

  static auto instPin(idb::IdbInstance* inst, const std::string& name) -> idb::IdbPin* { return inst == nullptr ? nullptr : inst->get_pin_by_term(name); }

  auto connect(const std::string& name, const std::vector<idb::IdbPin*>& pins) -> idb::IdbNet*
  {
    auto* net = _idb_design.createOrFindNet(name, idb::IdbConnectType::kClock);
    EXPECT_NE(net, nullptr);
    for (auto* pin : pins) {
      EXPECT_TRUE(_idb_design.connectPinToNet(pin, net));
    }
    return net;
  }

  // clk_in/clk and clk_alt fall into the clock mux, whose output then clocks two flip-flops. The
  // mux already exists in the DEF, placed by the floorplan: it is exactly the cell the writeback
  // used to relocate and un-mirror.
  auto buildPlacedClockPathDesign() -> void
  {
    auto* mux_master = addMaster("MUX2_X1", {{"A1", idb::IdbConnectDirection::kInput},
                                             {"A2", idb::IdbConnectDirection::kInput},
                                             {"S", idb::IdbConnectDirection::kInput},
                                             {"Z", idb::IdbConnectDirection::kOutput}});
    auto* sink_master = addMaster("DFF_X1", {{"CLK", idb::IdbConnectDirection::kInput}});

    auto* primary_port = addClockPort("clk_in", 0, 0);
    auto* alternate_port = addClockPort("clk_alt", 0, 100);
    auto* select_port = addClockPort("select", 0, 200);
    _mux = addInstance("i_mux", mux_master, 400, 60);
    ASSERT_NE(primary_port, nullptr);
    ASSERT_NE(alternate_port, nullptr);
    ASSERT_NE(_mux, nullptr);

    _mux->set_status(idb::IdbPlacementStatus::kFixed);
    _mux->set_orient(idb::IdbOrient::kW_R90);
    _mux->set_type(idb::IdbInstanceType::kNetlist);

    auto* sink_a = addInstance("ff_a", sink_master, 1200, 0);
    auto* sink_b = addInstance("ff_b", sink_master, 1200, 600);
    ASSERT_NE(sink_a, nullptr);
    ASSERT_NE(sink_b, nullptr);
    for (auto* sink : {sink_a, sink_b}) {
      sink->set_as_flip_flop_flag();
      sink->set_status(idb::IdbPlacementStatus::kPlaced);
      sink->set_orient(idb::IdbOrient::kFS_MX);
    }

    connect("clk", {primary_port, instPin(_mux, "A1")});
    connect("clk_alt", {alternate_port, instPin(_mux, "A2")});
    connect("select", {select_port, instPin(_mux, "S")});
    connect("mux_out", {instPin(_mux, "Z"), instPin(sink_a, "CLK"), instPin(sink_b, "CLK")});
  }

  // The clock model only owns a pre-existing cell when the trace proved the transition through
  // it, so the test supplies the same propagation evidence the SDC trace hands over in a real
  // run instead of hand-building the model.
  auto readTraceClock(const std::string& root = "clk", const std::string& branch = "mux_out") -> icts::Clock*
  {
    icts::ClockTraceClockTarget clock_target;
    clock_target.clock_name = "clk";
    clock_target.clock_net_name = root;
    clock_target.terminal_net_names = {branch};
    clock_target.propagation_steps = {{.clock_name = "clk",
                                       .inst_name = "i_mux",
                                       .input_pin_name = "A1",
                                       .output_pin_name = "Z",
                                       .input_net_name = root,
                                       .output_net_name = branch,
                                       .kind = icts::ClockTracePropagationKind::kClockMux,
                                       .ownership_reason = "sdc_reachable_owned_transition"}};

    _wrapper.set_idb_layout(&_layout);
    _wrapper.set_idb_design(&_idb_design);
    if (!_wrapper.readTraceClockTargets(_design, {clock_target})) {
      return nullptr;
    }
    const auto clocks = _design.get_clocks();
    return clocks.empty() ? nullptr : clocks.front();
  }

  // The regression these tests guard only reproduces when the clock model really owns the
  // pre-existing cell, so that is asserted rather than assumed.
  static auto ownsInst(const icts::Clock& clock, const std::string& inst_name) -> bool
  {
    for (const auto* inst : clock.get_insts()) {
      if (inst != nullptr && inst->get_name() == inst_name) {
        return true;
      }
    }
    return false;
  }

  auto addCanonicalBuffer(icts::Clock& clock) -> icts::Inst*
  {
    auto* master = addMaster("CTS_BUF", {{"A", idb::IdbConnectDirection::kInput}, {"Y", idb::IdbConnectDirection::kOutput}});
    if (master == nullptr)
      return nullptr;
    master->set_width(200);
    master->set_height(400);
    master->set_symmetry_x(true);
    auto* layer = _layout.get_layers()->set_layer("CTS_TEST_M1", "ROUTING");
    if (layer == nullptr)
      return nullptr;
    for (auto* term : master->get_term_list()) {
      const bool input = term->get_name() == "A";
      const int x = input ? 20 : 140;
      const int y = input ? 30 : 100;
      term->set_average_position(x, y);
      term->set_bounding_box(x - 5, y - 5, x + 5, y + 5);
      auto* shape = term->add_port()->add_layer_shape();
      shape->set_layer(layer);
      shape->add_rect(x - 5, y - 5, x + 5, y + 5);
    }
    auto* inst = _design.commitInst(std::make_unique<icts::Inst>("cts_oriented", "CTS_BUF", icts::InstType::kBuffer, icts::Point<int>(1000, 2000)));
    auto* upstream = _design.findNet("mux_out");
    auto* sink = _design.findPin("ff_a/CLK");
    if (inst == nullptr || upstream == nullptr || sink == nullptr)
      return nullptr;
    inst->set_master_pin_geometry(icts::CellOrientation::kFS);
    auto* input = _design.commitPin(std::make_unique<icts::Pin>("A", icts::PinType::kIn, icts::Point<int>(1020, 2370), inst));
    auto* output = _design.commitPin(std::make_unique<icts::Pin>("Y", icts::PinType::kOut, icts::Point<int>(1140, 2300), inst));
    inst->add_pin(input);
    inst->add_pin(output);
    auto loads = upstream->get_loads();
    std::erase(loads, sink);
    loads.push_back(input);
    upstream->set_loads(loads);
    input->set_net(upstream);
    auto* downstream = _design.makeNet("cts_oriented_net");
    downstream->set_driver(output);
    output->set_net(downstream);
    downstream->add_load(sink);
    sink->set_net(downstream);
    clock.add_net(downstream);
    if (!clock.addPropagationArc({.inst = inst, .input_pin = input, .output_pin = output}).ok() || !_design.rebuildClockDAG())
      return nullptr;
    return inst;
  }

  auto addInputBuffer(icts::Clock& clock, const std::string& name = "input_buffer", const std::string& upstream_name = "mux_internal",
                      const std::string& downstream_name = "mux_out", const std::string& master_name = "INPUT_BUF") -> void
  {
    auto* master = _layout.get_cell_master_list()->find_cell_master(master_name);
    if (master == nullptr) {
      master = addMaster(master_name, {{"A", idb::IdbConnectDirection::kInput}, {"Y", idb::IdbConnectDirection::kOutput}});
    }
    auto* buffer = addInstance(name, master, 500, 100);
    ASSERT_NE(buffer, nullptr);
    buffer->set_status(idb::IdbPlacementStatus::kPlaced);
    buffer->set_orient(idb::IdbOrient::kN_R0);
    auto* downstream = _idb_design.get_net_list()->find_net(downstream_name);
    auto* prior_driver = downstream->get_driving_pin();
    ASSERT_NE(prior_driver, nullptr);
    ASSERT_TRUE(_idb_design.disconnectPinFromNet(prior_driver));
    ASSERT_TRUE(_idb_design.connectPinToNet(instPin(buffer, "Y"), downstream));
    connect(upstream_name, {prior_driver, instPin(buffer, "A")});
    auto* model = _design.makeInst(name);
    model->set_type(icts::InstType::kBuffer);
    model->set_cell_master(master_name);
    model->set_placement_status(icts::PlacementStatus::kPlaced);
    model->set_location({500, 100});
    auto* input = _design.commitPin(std::make_unique<icts::Pin>("A", icts::PinType::kIn, icts::Point<int>{500, 100}, model));
    auto* output = _design.commitPin(std::make_unique<icts::Pin>("Y", icts::PinType::kOut, icts::Point<int>{500, 100}, model));
    model->add_pin(input);
    model->add_pin(output);
    auto* child_net = _design.findNet(downstream_name);
    auto* parent_net = _design.makeNet(upstream_name);
    auto* driver = child_net->get_driver();
    driver->set_net(parent_net);
    parent_net->set_driver(driver);
    input->set_net(parent_net);
    parent_net->add_load(input);
    output->set_net(child_net);
    child_net->set_driver(output);
    clock.add_net(parent_net);
    ASSERT_TRUE(clock.addPropagationArc({.inst = model, .input_pin = input, .output_pin = output, .origin = icts::ClockPropagationOrigin::kTracedInput}).ok());
    ASSERT_TRUE(_design.rebuildClockDAG());
  }

  auto resolveEditConstraints() -> void
  {
    icts::SdcClockData constraints;
    constraints.edit_constraints_resolved = true;
    _design.applyEditConstraints(constraints);
  }

  auto moveAndResizeMux(icts::Clock& clock) -> bool
  {
    auto* master = addMaster("MUX2_X2", {{"A1", idb::IdbConnectDirection::kInput},
                                         {"A2", idb::IdbConnectDirection::kInput},
                                         {"S", idb::IdbConnectDirection::kInput},
                                         {"Z", idb::IdbConnectDirection::kOutput}});
    auto* site = _layout.get_sites()->add_site_list("cts_site");
    master->set_site(site);
    master->set_width(300);
    master->set_height(400);
    std::map<std::string, icts::Point<int>> pins;
    int x = 10;
    for (auto* term : master->get_term_list()) {
      term->set_bounding_box(x - 2, 18, x + 2, 22);
      term->set_average_position(x, 20);
      pins.emplace(term->get_name(), icts::Point<int>{900 + x, 220});
      x += 40;
    }
    auto* inst = _design.findInst("i_mux");
    return _design.editPreexistingClockMux(clock, *inst,
                                           {.inst_name = inst->get_name(),
                                            .original_master = inst->get_cell_master(),
                                            .new_master = "MUX2_X2",
                                            .original_location = inst->get_location(),
                                            .new_location = {900, 200},
                                            .original_orientation = inst->get_orientation(),
                                            .new_orientation = icts::CellOrientation::kN},
                                           pins, {});
  }

  idb::IdbLayout _layout;
  idb::IdbDesign _idb_design;
  icts::Wrapper _wrapper;
  icts::Design _design;
  idb::IdbInstance* _mux = nullptr;
};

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

class ClockSourceNormalizationFixtureInterface : public ClockTreeWritebackInstAttributesFixtureInterface
{
 protected:
  auto SetUp() -> void override
  {
    auto& db_config = dmInst->get_config();
    _old_lib_paths = db_config.get_lib_paths();
    _old_signal_layer = db_config.get_routing_layer_1st();
    const auto path = (std::filesystem::path(__FILE__).parent_path() / "ClockSourceNormalization.lib").string();
    db_config.set_lib_paths({path});
    db_config.set_routing_layer_1st("M1");
    ASSERT_TRUE(dmInst->readLib({path}));

    _layout.get_units()->set_microns_dbu(1000);
    _idb_design.get_units()->set_microns_dbu(1000);
    for (const auto* name : {"M1", "M2"}) {
      auto* layer = dynamic_cast<idb::IdbLayerRouting*>(_layout.get_layers()->set_layer(name, "ROUTING"));
      ASSERT_NE(layer, nullptr);
      layer->set_direction(std::string_view(name) == "M1" ? idb::IdbLayerDirection::kHorizontal : idb::IdbLayerDirection::kVertical);
      layer->set_width(100);
      layer->set_resistance(0.1);
      layer->set_capacitance(0.001);
      layer->set_edge_capacitance(0.0);
      _layout.get_layers()->add_routing_layer(layer);
    }
    _site = _layout.get_sites()->add_site_list("test_core");
    _site->set_type_core();
    _site->set_width(100);
    _site->set_height(50);
    for (int y = 0; y <= 2000; y += 50) {
      ASSERT_NE(_layout.get_rows()->createRow("test_row_" + std::to_string(y), _site, 0, y, idb::IdbOrient::kN_R0, 22, 1, 100, 0), nullptr);
    }

    _config.set_routing_layers({1, 2});
    _config.set_buffer_types({"CTS_REPEATER"});
    _config.set_max_cap(0.5);
    _config.set_max_buf_tran(0.5);
    _config.set_max_sink_tran(0.5);
    _config.set_max_fanout(2);
    _wrapper.set_idb_layout(&_layout);
    _wrapper.set_idb_design(&_idb_design);
  }

  auto TearDown() -> void override
  {
    auto& config = dmInst->get_config();
    config.set_lib_paths(_old_lib_paths);
    config.set_routing_layer_1st(_old_signal_layer);
  }

  auto setGeometry(idb::IdbCellMaster& master, unsigned width, int first_x) -> void
  {
    master.set_site(_site);
    master.set_width(width);
    master.set_height(50);
    auto x = first_x;
    for (auto* term : master.get_term_list()) {
      term->set_bounding_box(x - 2, 8, x + 2, 12);
      term->set_average_position(x, 10);
      auto* shape = term->add_port()->add_layer_shape();
      shape->set_layer(_layout.get_layers()->find_layer("M1"));
      shape->add_rect(x - 2, 8, x + 2, 12);
      x += 10;
    }
  }

  auto buildDistribution(const icts::Point<int>& origin, bool pad_driver = true) -> void
  {
    using Direction = idb::IdbConnectDirection;
    const std::vector<PortSpec> mux_ports{{"A1", Direction::kInput}, {"A2", Direction::kInput}, {"S", Direction::kInput}, {"Z", Direction::kOutput}};
    auto* weak = addMaster("MUX2_X1", mux_ports);
    auto* selected = addMaster("MUX2_X2", mux_ports);
    auto* stronger = addMaster("MUX2_X3", mux_ports);
    auto* repeater = addMaster("CTS_REPEATER", {{"A", Direction::kInput}, {"Y", Direction::kOutput}});
    for (auto* master : {weak, selected, stronger, repeater}) {
      ASSERT_NE(master, nullptr);
    }
    setGeometry(*weak, 100, 10);
    setGeometry(*selected, 200, 20);
    setGeometry(*stronger, 300, 30);
    setGeometry(*repeater, 100, 10);
    _mux = addInstance("i_mux", weak, origin.get_x(), origin.get_y());
    ASSERT_NE(_mux, nullptr);
    _mux->set_status(idb::IdbPlacementStatus::kPlaced);
    _mux->set_orient(idb::IdbOrient::kN_R0);
    const auto geometry = _wrapper.queryCellMasterGeometry("MUX2_X1");
    if (!geometry) {
      FAIL() << "Missing fixture mux geometry";
    }
    for (const auto& [port, offset] : geometry->signal_pin_offsets) {
      instPin(_mux, port)->set_average_coordinate(origin.get_x() + offset.get_x(), origin.get_y() + offset.get_y());
    }

    if (pad_driver) {
      auto* pad = addMaster("CLOCK_PAD", {{"PAD", Direction::kInOut}, {"MODE", Direction::kInput}, {"C", Direction::kOutput}});
      auto* source = addInstance("clock_pad", pad, 0, 1800);
      ASSERT_NE(source, nullptr);
      auto* output = instPin(source, "C");
      output->set_average_coordinate(0, 1800);
      connect("clk", {output, instPin(_mux, "A1")});
    } else {
      connect("clk", {addClockPort("clk_in", 0, 1800), instPin(_mux, "A1")});
    }
    connect("clk_alt", {addClockPort("clk_alt", 1200, 650), instPin(_mux, "A2")});
    connect("select", {addClockPort("select", 1500, 720), instPin(_mux, "S")});
    connect("mux_out", {instPin(_mux, "Z")});
    auto* sink_master = addMaster("DFF_X1", {{"CLK", Direction::kInput}});
    int index = 0;
    for (const auto& [x, y] : {std::pair{1100, 500}, {1300, 200}, {300, 400}, {1200, 200}, {1700, 700}}) {
      auto* sink = addInstance("sink_" + std::to_string(index++), sink_master, x, y);
      sink->set_as_flip_flop_flag();
      instPin(sink, "CLK")->set_average_coordinate(x, y);
      connect("mux_out", {instPin(sink, "CLK")});
    }
    resolveEditConstraints();
  }

  icts::Config _config;
  idb::IdbSite* _site = nullptr;
  std::vector<std::string> _old_lib_paths;
  std::string _old_signal_layer;
};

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
  const auto add_node = [](icts::FastStaContext& context, icts::FastStaNode node) -> void {
    context.node_id_by_name.emplace(node.name, context.nodes.size());
    context.node_id_by_location.emplace(std::pair{node.location.x_dbu, node.location.y_dbu}, context.nodes.size());
    context.nodes.push_back(std::move(node));
  };
  for (const auto* port : {"A1", "A2", "S", "Z"}) {
    const bool in = std::string_view(port) != "Z";
    const auto original = old_origin + old_geometry->signal_pin_offsets.at(port);
    add_node(resident, {.name = std::string("i_mux/") + port,
                        .inst_name = "i_mux",
                        .cell_master = "MUX2_X1",
                        .location = {.x_dbu = original.get_x(), .y_dbu = original.get_y()},
                        .physical_orientation = icts::CellOrientation::kN,
                        .output_net_ids = {},
                        .clock_worst_slew_timing = {},
                        .port_name = port,
                        .input = in,
                        .output = !in});
    if (std::string_view(port) == "A1" || !in) {
      auto node = resident.nodes.back();
      const auto location = new_origin + new_geometry->signal_pin_offsets.at(port);
      node.location = {.x_dbu = location.get_x(), .y_dbu = location.get_y()};
      node.cell_master = "MUX2_X2";
      add_node(overlay, std::move(node));
    }
  }
  for (const auto* name : {"alternate", "select"}) {
    const auto id = resident.nets.size();
    const auto load_id = id + 1;
    const auto driver_id = resident.nodes.size();
    add_node(resident, {.name = name, .location = {.x_dbu = 1200, .y_dbu = 650}, .output_net_ids = {id}, .clock_worst_slew_timing = {}, .output = true});
    resident.nodes.at(load_id).incoming_net_id = id;
    resident.nodes.at(load_id).domain = icts::FastStaNodeDomain::kLogic;
    resident.net_id_by_name.emplace(name, id);
    icts::FastStaNet net;
    net.name = name;
    net.driver_node_id = driver_id;
    net.load_node_ids = {load_id};
    net.domain = icts::FastStaNetDomain::kLogic;
    resident.nets.push_back(std::move(net));
  }
  for (const auto* port : {"A1", "A2", "S"}) {
    resident.timing_arcs.push_back({.from_node_id = resident.node_id_by_name.at(std::string("i_mux/") + port),
                                    .to_node_id = 3,
                                    .cell_master = "MUX2_X1",
                                    .from_port = port,
                                    .to_port = "Z"});
  }
  resident.input_node_count = resident.nodes.size();
  resident.input_net_count = resident.nets.size();
  resident.clock_overlay_node_ids = {0, 3};
  for (const auto& node : resident.nodes) {
    resident.initial_node_kinds.push_back(node.kind);
    resident.initial_node_domains.push_back(node.domain);
  }
  resident.initial_net_domains = {icts::FastStaNetDomain::kLogic, icts::FastStaNetDomain::kLogic};
  const auto old_model = icts::FastStaLiberty::extractCellArc(_wrapper, "MUX2_X1", "A1", "Z");
  const auto new_model = icts::FastStaLiberty::extractCellArc(_wrapper, "MUX2_X2", "A1", "Z");
  if (!old_model || !new_model) {
    FAIL() << "Missing fixture Liberty arc for splice";
  }
  resident.liberty_cell_by_master.emplace("MUX2_X1", *old_model);
  overlay.liberty_cell_by_master.emplace("MUX2_X2", *new_model);
  const icts::SdcClockData constraints;

  auto move_only = overlay;
  for (auto& node : move_only.nodes) {
    node.cell_master = "MUX2_X1";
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
  EXPECT_EQ(resident.nodes.at(0).cell_master, "MUX2_X1");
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
  for (const auto& [port, offset] : new_geometry->signal_pin_offsets) {
    const auto id = resident.node_id_by_name.at("i_mux/" + port);
    const auto& node = resident.nodes.at(id);
    EXPECT_EQ(node.cell_master, "MUX2_X2");
    EXPECT_EQ(node.location.x_dbu, new_origin.get_x() + offset.get_x());
    EXPECT_EQ(node.location.y_dbu, new_origin.get_y() + offset.get_y());
    EXPECT_EQ(node.physical_orientation, icts::CellOrientation::kN);
  }
  ASSERT_EQ(resident.timing_arcs.size(), 3U);
  const auto& variants = resident.liberty_cell_by_master.at("MUX2_X2").timing_arcs;
  for (const auto& arc : resident.timing_arcs) {
    EXPECT_EQ(arc.cell_master, "MUX2_X2");
    EXPECT_TRUE(std::ranges::any_of(variants, [&](const auto& variant) -> bool { return variant.from_port == arc.from_port && variant.to_port == "Z"; }));
  }
  for (const auto id : {0U, 1U}) {
    const auto& net = resident.nets.at(id);
    ASSERT_EQ(net.load_node_ids.size(), 1U);
    const auto load_id = net.load_node_ids.front();
    const auto& load = resident.nodes.at(load_id);
    const auto terminal = std::ranges::find_if(net.parasitic.rc_nodes, [load_id](const auto& rc_node) -> bool {
      return std::ranges::find(rc_node.terminal_node_ids, load_id) != rc_node.terminal_node_ids.end();
    });
    ASSERT_NE(terminal, net.parasitic.rc_nodes.end());
    EXPECT_EQ(terminal->location.x_dbu, load.location.x_dbu);
    EXPECT_EQ(terminal->location.y_dbu, load.location.y_dbu);
    EXPECT_EQ(net.total_wirelength_dbu, 1200 - load.location.x_dbu + load.location.y_dbu - 650);
    EXPECT_GT(net.wire_cap_pf, 0.0);
    EXPECT_GT(net.wire_resistance_ohm, 0.0);
    EXPECT_DOUBLE_EQ(load.input_cap_pf, 0.01);
  }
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

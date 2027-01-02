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
// SPDX-License-Identifier: MulanPSL-2.0
#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <filesystem>
#include <initializer_list>
#include <map>
#include <memory>
#include <optional>
#include <ranges>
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

namespace icts_test::writeback_test_fixtures {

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
  ClockTreeWritebackInstAttributesFixtureInterface() : _layout{}, _idb_design(&_layout), _wrapper{}, _design{}, _mux(nullptr) {}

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
  auto readTraceClock(const std::string& root = "clk", const std::string& branch = "mux_out", bool include_alternate = false) -> icts::Clock*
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
    auto targets = std::vector{clock_target};
    if (include_alternate) {
      auto alternate = clock_target;
      alternate.clock_name = "clk_alternate";
      alternate.clock_net_name = "clk_alt";
      alternate.terminal_net_names = {alternate.clock_net_name};
      alternate.propagation_steps.clear();
      targets.push_back(std::move(alternate));
    }
    if (!_wrapper.readTraceClockTargets(_design, targets)) {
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
  idb::IdbInstance* _mux;
};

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

  auto populateSpliceContexts(const auto& old_geometry, const auto& new_geometry, const icts::Point<int>& old_origin, const icts::Point<int>& new_origin,
                              icts::FastStaContext& base, icts::FastStaContext& moved) -> void
  {
    const auto add_node = [](icts::FastStaContext& context, icts::FastStaNode node) -> void {
      context.node_id_by_name.emplace(node.name(), context.nodes.size());
      context.nodes.push_back(std::move(node));
    };
    for (const auto* port : {"A1", "A2", "S", "Z"}) {
      const bool in = std::string_view(port) != "Z";
      const auto original = old_origin + old_geometry.signal_pin_offsets.at(port);
      add_node(base, icts::MakeFastStaNode({.name = std::string("i_mux/") + port,
                                            .inst_name = "i_mux",
                                            .cell_master = "MUX2_X1",
                                            .location = {.x_dbu = original.get_x(), .y_dbu = original.get_y()},
                                            .physical_orientation = icts::CellOrientation::kN,
                                            .output_net_ids = {},
                                            .port_name = port,
                                            .input = in,
                                            .output = !in}));
      if (std::string_view(port) == "A1" || !in) {
        auto node = base.nodes.back();
        const auto location = new_origin + new_geometry.signal_pin_offsets.at(port);
        node.location = icts::FastStaPoint{.x_dbu = location.get_x(), .y_dbu = location.get_y()};
        node.setCellMaster("MUX2_X2");
        add_node(moved, std::move(node));
      }
    }
    for (const auto* port : {"A1", "A2", "S"}) {
      base.editLogicGraph().arcs.push_back({.from_node_id = icts::FastStaPointIndexOf(base.node_id_by_name.at(std::string("i_mux/") + port)),
                                            .to_node_id = 3,
                                            .cell_master = base.intern("MUX2_X1"),
                                            .from_port = base.intern(port),
                                            .to_port = base.intern("Z")});
    }
    base.input_node_count = base.nodes.size();
    base.input_net_count = base.nets.size();
    base.clock_overlay_node_ids = {0, 3};
    base.clock_domain_initialized = true;
    const auto old_model = icts::FastStaLiberty::extractCellArc(_wrapper, "MUX2_X1", "A1", "Z");
    const auto new_model = icts::FastStaLiberty::extractCellArc(_wrapper, "MUX2_X2", "A1", "Z");
    if (!old_model || !new_model) {
      FAIL() << "Missing fixture Liberty arc for splice";
      return;
    }
    base.liberty_cell_by_master.emplace("MUX2_X1", *old_model);
    moved.liberty_cell_by_master.emplace("MUX2_X2", *new_model);
  }

  auto verifySpliceContext(const auto& new_geometry, const icts::Point<int>& new_origin, const auto& context) -> void
  {
    for (const auto& [port, offset] : new_geometry.signal_pin_offsets) {
      const auto id = context.node_id_by_name.at("i_mux/" + port);
      const auto& node = context.nodes.at(id);
      EXPECT_EQ(node.cellMaster(), "MUX2_X2");
      EXPECT_EQ(node.location.x_dbu, new_origin.get_x() + offset.get_x());
      EXPECT_EQ(node.location.y_dbu, new_origin.get_y() + offset.get_y());
      EXPECT_EQ(node.physical_orientation, icts::CellOrientation::kN);
    }
    ASSERT_EQ(context.logicGraph().arcs.size(), 3U);
    const auto& variants = context.liberty_cell_by_master.at("MUX2_X2").timing_arcs;
    for (const auto& arc : context.logicGraph().arcs) {
      EXPECT_EQ(context.symbol(arc.cell_master), "MUX2_X2");
      EXPECT_TRUE(std::ranges::any_of(
          variants, [&](const auto& variant) -> bool { return variant.from_port == context.symbol(arc.from_port) && variant.to_port == "Z"; }));
    }
  }

  icts::Config _config{};
  idb::IdbSite* _site = nullptr;
  std::vector<std::string> _old_lib_paths{};
  std::string _old_signal_layer{};
};

class ClockGateResizeFixture : public ClockSourceNormalizationFixtureInterface
{
 protected:
  enum class MixedControl
  {
    kAbsent,
    kUnconstrained,
    kInputDelay,
    kHoldViolation
  };

  auto configureGateLayers() -> idb::IdbLayerRouting*
  {
    auto* horizontal = dynamic_cast<idb::IdbLayerRouting*>(_layout.get_layers()->find_layer("M1"));
    auto* vertical = dynamic_cast<idb::IdbLayerRouting*>(_layout.get_layers()->find_layer("M2"));
    if (horizontal == nullptr || vertical == nullptr) {
      return nullptr;
    }
    for (auto* layer : {horizontal, vertical}) {
      layer->set_width(4);
      layer->set_pitch({idb::IdbLayerOrientType::kBothXY, 10, 10});
      layer->set_offset({idb::IdbLayerOrientType::kBothXY, 0, 0});
      auto spacing = std::make_unique<idb::IdbLayerSpacing>();
      spacing->set_spacing_type(idb::IdbLayerSpacingType::kSpacingDefault);
      spacing->set_min_spacing(4);
      layer->get_spacing_list()->add_spacing(spacing.release());
    }
    auto* via = _layout.get_via_list()->add_via("test_via")->get_instance();
    via->set_resistance(1.0);
    via->get_bottom_layer_shape()->set_layer(horizontal);
    via->get_top_layer_shape()->set_layer(vertical);
    via->get_bottom_layer_shape()->add_rect(-2, -2, 2, 2);
    via->get_top_layer_shape()->add_rect(-2, -2, 2, 2);
    return horizontal;
  }

  auto buildGateCore(bool integrated, bool missing_control, bool regression_only, bool expand_gate, MixedControl mixed_control, bool add_high_cap_inverter)
      -> void
  {
    using Direction = idb::IdbConnectDirection;
    const auto path = (std::filesystem::path(__FILE__).parent_path() / "ClockGateResize.lib").string();
    dmInst->get_config().set_lib_paths({path});
    ASSERT_TRUE(dmInst->readLib({path}));

    auto* horizontal = configureGateLayers();
    ASSERT_NE(horizontal, nullptr);

    const auto master = [&](const std::string& name, const std::vector<PortSpec>& signal, bool pg) -> idb::IdbCellMaster* {
      auto ports = signal;
      if (pg) {
        ports.emplace_back("VP", Direction::kInOut);
        ports.emplace_back("VG", Direction::kInOut);
      }
      auto* cell = addMaster(name, ports);
      if (pg) {
        cell->findTerm("VP")->set_type(idb::IdbConnectType::kPower);
        cell->findTerm("VG")->set_type(idb::IdbConnectType::kGround);
      }
      setGeometry(*cell, 100, 10);
      return cell;
    };
    const auto place = [&](const std::string& name, idb::IdbCellMaster* cell, int x, int y) -> idb::IdbInstance* {
      auto* inst = addInstance(name, cell, x, y);
      EXPECT_TRUE(_idb_design.placeInstance(name, x, y, idb::IdbOrient::kN_R0, idb::IdbPlacementStatus::kPlaced));
      return inst;
    };
    const std::vector<PortSpec> inv_ports{{"A", Direction::kInput}, {"Y", Direction::kOutput}};
    const std::vector<PortSpec> ff_ports{{"C", Direction::kInput}, {"D", Direction::kInput}, {"Q", Direction::kOutput}};
    std::vector<PortSpec> gate_ports{{"C", Direction::kInput}, {"E", Direction::kInput}, {"Y", Direction::kOutput}};
    if (integrated) {
      gate_ports.emplace_back("T", Direction::kInput);
    }
    auto* inverter = master("INV_ORIGINAL", inv_ports, true);
    master(regression_only && !integrated ? "INV_FAST_REPLACEMENT" : "INV_REPLACEMENT", inv_ports, true);
    if (add_high_cap_inverter) {
      master("INV_HIGH_CAP_REPLACEMENT", inv_ports, true);
    }
    master("REPEATER", inv_ports, false);
    auto* ff = master(mixed_control == MixedControl::kHoldViolation ? "FAST_CONTROL_FF" : "CONTROL_FF", ff_ports, false);
    auto* receiver = master("CLOCK_RECEIVER", {{"C", Direction::kInput}}, false);
    _old_master = integrated ? "ICG_ORIGINAL" : "COMB_ORIGINAL";
    _new_master = integrated ? "ICG_REPLACEMENT" : "COMB_REPLACEMENT";
    auto* original = master(_old_master, gate_ports, true);
    if (!regression_only) {
      auto* replacement = master(_new_master, gate_ports, true);
      if (expand_gate) {
        replacement->set_width(500);
      }
    }
    if (integrated) {
      master("ICG_REGRESSION", gate_ports, true);
      master("ICG_BAD_STATE", gate_ports, true);
    } else {
      for (const auto* wrong : {"COMB_BAD_FOOTPRINT", "COMB_BAD_FUNCTION", "COMB_DONT_USE"}) {
        master(wrong, gate_ports, true);
      }
      auto wrong_pins = gate_ports;
      wrong_pins.front().first = "different_clock_pin";
      master("COMB_PIN_MISMATCH", wrong_pins, true);
    }
    _gate = place("gate", original, 500, 500);
    _upstream = integrated ? nullptr : place("upstream", inverter, 300, 500);
    auto* control = place("storage", ff, 300, 300);
    auto* test = integrated ? place("scan_storage", ff, 500, 300) : nullptr;
    auto* sink = place("receiver", receiver, 1500, 500);
    auto* clock_port = addClockPort("clk_in", 20, 510);
    auto* source_metal = new idb::IdbLayerShape();
    source_metal->set_layer(horizontal);
    source_metal->add_rect(10, 500, 30, 520);
    clock_port->get_port_box_list().push_back(source_metal);
    ASSERT_TRUE(_wrapper.queryClockPinAccess({}, {}, "clk_in", {20, 510}, std::nullopt).has_value());
    auto* control_clk = missing_control ? addClockPort("unconstrained_input", 0, 310) : clock_port;
    if (!missing_control) {
      connect("root", {clock_port, instPin(control, "C")});
    } else {
      connect("unconstrained", {control_clk, instPin(control, "C")})->set_connect_type(idb::IdbConnectType::kSignal);
    }
    if (integrated) {
      connect("root", {clock_port, instPin(_gate, "C"), instPin(test, "C")});
      connect("scan", {instPin(test, "Q"), instPin(_gate, "T")})->set_connect_type(idb::IdbConnectType::kSignal);
      connect("scan_input", {addClockPort("scan_in", 500, 200), instPin(test, "D")})->set_connect_type(idb::IdbConnectType::kSignal);
    } else {
      connect("root", {clock_port, instPin(_upstream, "A")});
      connect("pre_gate", {instPin(_upstream, "Y"), instPin(_gate, "C")});
    }
    if (mixed_control == MixedControl::kAbsent) {
      connect("enable", {instPin(control, "Q"), instPin(_gate, "E")})->set_connect_type(idb::IdbConnectType::kSignal);
    } else {
      auto* control_or
          = place("control_or", master("CONTROL_OR", {{"A", Direction::kInput}, {"B", Direction::kInput}, {"Y", Direction::kOutput}}, false), 500, 350);
      connect("sync_control", {instPin(control, "Q"), instPin(control_or, "A")})->set_connect_type(idb::IdbConnectType::kSignal);
      connect("external_control", {addClockPort("external_enable", 0, 350), instPin(control_or, "B")})->set_connect_type(idb::IdbConnectType::kSignal);
      connect("enable", {instPin(control_or, "Y"), instPin(_gate, "E")})->set_connect_type(idb::IdbConnectType::kSignal);
      if (mixed_control == MixedControl::kInputDelay) {
        _constraints.input_delay_ports.insert("external_enable");
      }
    }
    connect("control_input", {addClockPort("enable_in", 300, 200), instPin(control, "D")})->set_connect_type(idb::IdbConnectType::kSignal);
    connect("gated", {instPin(_gate, "Y"), instPin(sink, "C")});
    for (auto* inst : {_gate, _upstream}) {
      if (inst == nullptr) {
        continue;
      }
      auto* supply = _idb_design.createOrFindSpecialNet("supply", idb::IdbConnectType::kPower);
      auto* ground = _idb_design.createOrFindSpecialNet("ground", idb::IdbConnectType::kGround);
      ASSERT_TRUE(_idb_design.connectPinToSpecialNet(instPin(inst, "VP"), supply));
      ASSERT_TRUE(_idb_design.connectPinToSpecialNet(instPin(inst, "VG"), ground));
    }
  }

  auto finishGateBuild(bool integrated, const std::vector<icts::Point<int>>& deeper_stages) -> void
  {
    icts::ClockTraceClockTarget trace;
    trace.clock_name = "test_clock";
    trace.clock_net_name = "root";
    trace.terminal_net_names = {"root", "gated"};
    if (!integrated) {
      trace.propagation_steps.push_back({.clock_name = "test_clock",
                                         .inst_name = "upstream",
                                         .input_pin_name = "A",
                                         .output_pin_name = "Y",
                                         .input_net_name = "root",
                                         .output_net_name = "pre_gate",
                                         .kind = icts::ClockTracePropagationKind::kInverter,
                                         .ownership_reason = "fixture"});
    }
    trace.propagation_steps.push_back({.clock_name = "test_clock",
                                       .inst_name = "gate",
                                       .input_pin_name = "C",
                                       .output_pin_name = "Y",
                                       .input_net_name = integrated ? "root" : "pre_gate",
                                       .output_net_name = "gated",
                                       .kind = integrated ? icts::ClockTracePropagationKind::kClockGate : icts::ClockTracePropagationKind::kClockMux,
                                       .ownership_reason = "fixture"});
    ASSERT_TRUE(_wrapper.readTraceClockTargets(_design, {trace}));
    ASSERT_NE(_design.findInst("gate"), nullptr);
    _constraints.edit_constraints_resolved = true;
    _constraints.clocks.push_back({.clock_name = "test_clock",
                                   .targets = {{.kind = icts::SdcObjectKind::kPort, .name = "clk_in"}},
                                   .generated_sources = {},
                                   .period_ns = 4,
                                   .period_resolved = true,
                                   .waveform_ns = {0, 2},
                                   .generated_edges = {},
                                   .generated_edge_shifts_ns = {},
                                   .waveform_resolved = true});
    _design.applyEditConstraints(_constraints);
    auto* clock = _design.findClock("test_clock", "root");
    ASSERT_NE(clock, nullptr);
    clock->set_clock_period_ns(4);
    _sta.bindEnvironment({.wrapper = &_wrapper,
                          .dbu_per_um = 1000,
                          .routing_layer = 1,
                          .root_input_slew_ns = .08,
                          .max_cap_pf = 1,
                          .max_fanout_count = 16U,
                          .max_buf_tran_ns = 2,
                          .max_sink_tran_ns = 2,
                          .sdc_max_transition_ns = 2,
                          .max_fanout = 16,
                          .worker_count = 1U});
    _graph = _wrapper.collectTimingGraph();
    ASSERT_TRUE(_graph.complete()) << _graph.diagnostic;
    const auto initial = _sta.buildContext({.clock = clock,
                                            .timing_graph = &_graph,
                                            .constraints = &_constraints,
                                            .require_power = true,
                                            .committed_design = &_design,
                                            .propagate_all_clocks = true});
    ASSERT_TRUE(initial.ok()) << initial.failure_reason;
    _source = *initial.context_id;

    _built = _design.clone();
    auto* built_clock = _built->findClock("test_clock", "root");
    auto* upstream_net = _built->findNet("gated");
    auto* leaf = _built->findPin("receiver/C");
    ASSERT_NE(leaf, nullptr);
    _clock_layout.set_design_dbu_per_um(1000);
    _clock_layout.ensureClock("test_clock", "root", 0U);
    std::vector<icts::Point<int>> origins{{900, 500}};
    origins.insert(origins.end(), deeper_stages.begin(), deeper_stages.end());
    const auto geometry = _wrapper.queryClockBufferGeometry("REPEATER", "A", "Y");
    ASSERT_TRUE(geometry.has_value());
    for (std::size_t index = 0U; index < origins.size(); ++index) {
      const auto suffix = index == 0U ? std::string{} : "_" + std::to_string(index);
      auto* stage = _built->makeInst("cts_stage" + suffix);
      stage->set_type(icts::InstType::kBuffer);
      stage->set_cell_master("REPEATER");
      stage->set_location(origins[index]);
      stage->set_placement_status(icts::PlacementStatus::kPlaced);
      stage->set_master_pin_geometry(icts::CellOrientation::kN);
      auto* input = _built->commitPin(std::make_unique<icts::Pin>("A", icts::PinType::kIn, origins[index] + geometry->input_offset_dbu, stage));
      auto* output = _built->commitPin(std::make_unique<icts::Pin>("Y", icts::PinType::kOut, origins[index] + geometry->output_offset_dbu, stage));
      stage->add_pin(input);
      stage->add_pin(output);
      upstream_net->set_loads({input});
      input->set_net(upstream_net);
      const auto net_name = "cts_leaf" + suffix;
      upstream_net = _built->makeNet(net_name);
      upstream_net->set_driver(output);
      output->set_net(upstream_net);
      built_clock->add_net(upstream_net);
      ASSERT_TRUE(built_clock->addPropagationArc({.inst = stage, .input_pin = input, .output_pin = output}).ok());
      _clock_layout.addNet({.clock_name = "test_clock", .net_name = net_name, .routed_segments = {}, .flyline_segments = {}});
    }
    upstream_net->add_load(leaf);
    leaf->set_net(upstream_net);
    ASSERT_TRUE(_built->rebuildClockDAG());
    ASSERT_TRUE(icts::ClockLayoutProjection::appendPreservedInputNets(_clock_layout, *_built, _design, _wrapper).ok());
    ASSERT_TRUE(icts::ClockLayoutProjection::refreshNetGeometry(_clock_layout, *_built).ok());
  }

  auto buildGate(bool integrated, bool missing_control = false, bool regression_only = false, bool expand_gate = false,
                 const std::vector<icts::Point<int>>& deeper_stages = {}, MixedControl mixed_control = MixedControl::kAbsent,
                 bool add_high_cap_inverter = false) -> void
  {
    buildGateCore(integrated, missing_control, regression_only, expand_gate, mixed_control, add_high_cap_inverter);
    finishGateBuild(integrated, deeper_stages);
  }

  auto resize() -> std::size_t
  {
    return icts::ClockGateResize::run(_wrapper, _sta, _source, _constraints, 1.0, "test_clock", "root", _built, _clock_layout, _routes);
  }

  auto writeAndCheck(bool integrated) -> void
  {
    const auto write = _wrapper.writeClocksDetailed(*_built, _built->get_clocks());
    ASSERT_TRUE(write.success) << write.reason;
    EXPECT_EQ(_gate->get_cell_master()->get_name(), _new_master);
    EXPECT_EQ(instPin(_gate, "E")->get_net()->get_net_name(), "enable");
    EXPECT_EQ(instPin(_gate, "VP")->get_special_net()->get_net_name(), "supply");
    EXPECT_EQ(instPin(_gate, "VG")->get_special_net()->get_net_name(), "ground");
    EXPECT_EQ(instPin(_gate, "Y")->get_net()->get_net_name(), "gated");
    if (integrated) {
      EXPECT_EQ(instPin(_gate, "T")->get_net()->get_net_name(), "scan");
    } else {
      EXPECT_EQ(_upstream->get_cell_master()->get_name(), "INV_REPLACEMENT");
      EXPECT_EQ(instPin(_upstream, "Y")->get_net()->get_net_name(), "pre_gate");
    }
  }

  auto compareCold(bool integrated) -> void
  {
    const auto* clock = _built->findClock("test_clock", "root");
    const auto pending = _sta.beginContextTransaction(_source);
    ASSERT_TRUE(pending.ok()) << pending.failure_reason;
    const icts::ScopedFastStaContext transaction(&_sta, *pending.context_id);
    const icts::FastStaBuildInput input{.clock = clock,
                                        .timing_graph = &_graph,
                                        .constraints = &_constraints,
                                        .require_power = true,
                                        .committed_design = _built.get(),
                                        .committed_layout = &_clock_layout,
                                        .propagate_all_clocks = true};
    const auto incremental = _sta.synchronizeClockContext(*pending.context_id, input);
    ASSERT_TRUE(incremental.ok()) << incremental.failure_reason;
    const auto cold = _sta.buildContext(input);
    ASSERT_TRUE(cold.ok()) << cold.failure_reason;
    icts::FastStaGateResizeTarget target{.clock_pin = "gate/C", .output_pin = "gate/Y", .control_pins = {"gate/E"}, .changed_instances = {"gate"}};
    for (const auto& receipt : _built->preexisting_clock_edits().gate_resizes) {
      for (const auto& move : receipt.buffer_moves) {
        target.changed_instances.push_back(move.inst_name);
      }
    }
    if (integrated) {
      target.control_pins.push_back("gate/T");
    } else {
      target.changed_instances.push_back("upstream");
      target.combinational_active_clock_level = false;
      target.combinational_active_control_level = false;
    }
    const auto updated = _sta.measureClockGateResize(*incremental.context_id, target);
    const auto rebuilt = _sta.measureClockGateResize(*cold.context_id, target);
    if (!updated || !rebuilt) {
      FAIL() << "Missing incremental or rebuilt gate measurements";
    }
    EXPECT_EQ(*updated, *rebuilt);
    const auto coi = _sta.evaluateHoldCoi(_source, target, _constraints, *_built, _clock_layout, incremental.context_id);
    if (!coi) {
      FAIL() << "Missing hold cone measurements";
    }
    for (const auto& [relation, slack] : updated->hold_slack_ns) {
      const auto found = coi->hold_slack_ns.find(relation);
      ASSERT_NE(found, coi->hold_slack_ns.end());
      EXPECT_LE(std::abs(found->second - slack), 1.0e-12);
    }
    EXPECT_TRUE(std::ranges::any_of(
        updated->relations, [](const auto& item) -> bool { return item.first.clock_gating && item.first.check == icts::FastStaTimingCheckKind::kSetup; }));
    EXPECT_TRUE(std::ranges::any_of(
        updated->relations, [](const auto& item) -> bool { return item.first.clock_gating && item.first.check == icts::FastStaTimingCheckKind::kHold; }));
    if (!integrated) {
      EXPECT_EQ(
          std::ranges::count_if(updated->hold_slack_ns,
                                [](const auto& item) { return item.first.find("|storage/Q|gate/E|gating_hold|") != std::string::npos && item.second >= 0.0; }),
          2);
    }
    target.changed_instances.push_back("unmodeled_neighbor");
    EXPECT_FALSE(_sta.measureClockGateResize(*incremental.context_id, target).has_value());
  }

  idb::IdbInstance* _gate = nullptr;
  idb::IdbInstance* _upstream = nullptr;
  std::string _old_master{};
  std::string _new_master{};
  icts::SdcClockData _constraints{};
  icts::WrapperTimingGraph _graph{};
  icts::FastSTA _sta{};
  icts::FastStaContextId _source = icts::kInvalidFastStaContextId;
  icts::ClockLayout _clock_layout{};
  icts::ScopedFastStaContext _routes{};
  std::unique_ptr<icts::Design> _built{};
};

}  // namespace icts_test::writeback_test_fixtures

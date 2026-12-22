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
#include <array>
#include <cstdint>
#include <filesystem>
#include <initializer_list>
#include <map>
#include <memory>
#include <numeric>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "EccdbFixture.hh"
#include "data_manager/adapter/fast_sta/FastSTA.hh"
#include "data_manager/adapter/fast_sta/builder/FastSTABuilder.hh"
#include "data_manager/adapter/fast_sta/clock_tree/FastSTAClockTree.hh"
#include "data_manager/adapter/fast_sta/liberty/FastSTALiberty.hh"
#include "data_manager/adapter/fast_sta/state/FastSTAClockState.hh"
#include "data_manager/adapter/sdc/clock_trace/ClockTrace.hh"
#include "data_manager/config/Config.hh"
#include "data_manager/constraints/TimingConstraints.hh"
#include "data_manager/design/Clock.hh"
#include "data_manager/design/ClockLayout.hh"
#include "data_manager/design/Design.hh"
#include "data_manager/design/Inst.hh"
#include "data_manager/design/InstEditAuthority.hh"
#include "data_manager/design/Net.hh"
#include "data_manager/design/Pin.hh"
#include "data_manager/io/Wrapper.hh"
#include "design/constraint/model/ConstraintComponents.h"
#include "design/floorplan/model/FloorplanComponents.h"
#include "design/global/model/DesignGlobalComponents.h"
#include "design/netlist/model/NetlistComponents.h"
#include "design/routing/component/RoutingComponents.h"
#include "gtest/gtest.h"
#include "library/cell_master/model/CellMasterComponents.h"
#include "library/master_port/model/MasterPortComponents.h"
#include "library/master_term/model/MasterTermComponents.h"
#include "library/site/model/SiteComponents.h"
#include "module/synthesis/conditioning/ClockConditioner.hh"
#include "module/synthesis/conditioning/ClockGateResize.hh"
#include "module/synthesis/model/RouteEstimator.hh"
#include "module/synthesis/realization/ClockLayoutProjection.hh"
#include "routing/legalization/ClockCellPlacement.hh"
#include "service/connectivity/ConnectivityService.h"
#include "service/floorplan/FloorplanService.h"
#include "service/geometry/PhysicalDesignService.h"
#include "service/instance/InstanceService.h"
#include "service/routing/RoutingService.h"
#include "session/ChipSession.h"
#include "tech/routing_layer/model/RoutingLayerComponents.h"
#include "tech/routing_layer/model/RoutingRuleComponents.h"
#include "tech/via_master/storage/ViaMasterInput.h"

namespace icts_test {
namespace {

using PortSpec = std::pair<std::string, eccdb::LibraryMasterTermDirection>;
using Endpoint = std::variant<eccdb::DesignBlockTermId, eccdb::DesignInstanceTermId>;

class ClockTreeWritebackInstAttributesFixtureInterface : public testing::Test
{
 protected:
  ClockTreeWritebackInstAttributesFixtureInterface()
  {
    _db.setDbUnit(1000);
    auto& tech = _db.technology();
    tech.globalStorage().setManufacturingGrid(1);
    _m1 = tech.createRoutingLayer({.name = "M1"},
                                  {.direction = eccdb::TechRoutingDirection::kHorizontal, .width = 100, .resistance = 0.1, .capacitance = 0.001});
    _cut = tech.createCutLayer({.name = "V1"}, {.width = 2});
    _m2 = tech.createRoutingLayer({.name = "M2"}, {.direction = eccdb::TechRoutingDirection::kVertical, .width = 100, .resistance = 0.1, .capacitance = 0.001});
  }

  auto addMaster(const std::string& name, const std::vector<PortSpec>& ports) -> eccdb::LibraryCellMasterId
  {
    const auto result = _masters.createCellMaster({.name = name, .type = eccdb::LibraryCellMasterType::kCore, .width = 1, .height = 1});
    EXPECT_TRUE(result);
    for (const auto& [port, direction] : ports) {
      using Use = eccdb::LibraryMasterTermUse;
      auto use = Use::kSignal;
      if (port == "VP") {
        use = Use::kPower;
      } else if (port == "VG") {
        use = Use::kGround;
      } else if (name == "DFF_X1" && port == "CLK") {
        // Without a Liberty sequential model the native source uses the clock terminal.
        use = Use::kClock;
      }
      EXPECT_TRUE(_terms.createMasterTerm(result, {.name = port, .direction = direction, .use = use}));
    }
    return result;
  }

  auto setWidth(eccdb::LibraryCellMasterId id, unsigned width) -> void
  {
    auto master = _masters.cellMaster(id);
    master.width = width;
    _masters.updateCellMaster(id, master);
  }

  auto addMetal(eccdb::LibraryMasterTermId term, eccdb::Rect box) -> eccdb::LibraryMasterPortId
  {
    return _ports.createMasterPort(term, {.layer_clauses = {{.layer = eccdb::TechLayerId{_m1.entity()}, .geometry = {.rects = {box}}}}});
  }

  auto addInstance(const std::string& name, eccdb::LibraryCellMasterId master, int32_t x, int32_t y) -> eccdb::DesignInstanceId
  {
    const auto id = _instances.create({.name = name,
                                       .master = master,
                                       .origin = {x, y},
                                       .orientation = eccdb::DesignOrientation::kN,
                                       .placement_status = eccdb::DesignPlacementStatus::kPlaced,
                                       .source = eccdb::DesignInstanceSource::kNetlist});
    EXPECT_TRUE(id);
    return id;
  }

  auto setStatus(eccdb::DesignInstanceId id, eccdb::DesignPlacementStatus status) -> void
  {
    const auto& inst = _netlist.instance(id);
    _instances.place(id, inst.origin, inst.orientation, status);
  }

  auto setOrientation(eccdb::DesignInstanceId id, eccdb::DesignOrientation orientation) -> void
  {
    const auto& inst = _netlist.instance(id);
    _instances.place(id, inst.origin, orientation, inst.placement_status);
  }

  auto addClockPort(const std::string& name, int32_t x, int32_t y, int radius = 1) -> eccdb::DesignBlockTermId
  {
    const auto pin
        = _connectivity.createBlockTerm({.name = name, .direction = eccdb::DesignBlockTermDirection::kInput, .use = eccdb::DesignSignalUse::kSignal},
                                        {{.flags = eccdb::DesignBlockPinFlag::kExplicit | eccdb::DesignBlockPinFlag::kHasPlacement,
                                          .placement_status = eccdb::DesignPlacementStatus::kFixed,
                                          .origin = {x, y},
                                          .rectangles = {{.layer = eccdb::TechLayerId{_m1.entity()}, .rectangle = {-radius, -radius, radius, radius}}}}});
    EXPECT_TRUE(pin);
    return pin;
  }

  auto instPin(eccdb::DesignInstanceId inst, const std::string& name) const -> eccdb::DesignInstanceTermId { return _netlist.findInstanceTerm(inst, name); }

  auto pinPosition(eccdb::DesignInstanceId inst, const std::string& name) const -> eccdb::Point
  {
    const auto term = _netlist.instanceTerm(instPin(inst, name)).master_term;
    const auto box = _ports.boundingBox(_ports.masterPorts(term).at(0)).value();
    return eccdb::PhysicalDesignService{_db.context()}.placeInstanceMasterPoint(inst, {std::midpoint(box.ll_x, box.ur_x), std::midpoint(box.ll_y, box.ur_y)});
  }

  auto connect(const std::string& name, std::initializer_list<Endpoint> pins, eccdb::DesignSignalUse use = eccdb::DesignSignalUse::kClock) -> eccdb::DesignNetId
  {
    auto net = _netlist.findNet(name);
    if (!net) {
      net = _connectivity.createNet({.name = name, .use = use});
    }
    EXPECT_TRUE(net);
    for (const auto& pin : pins) {
      std::visit([&](auto id) { _connectivity.connect(id, net); }, pin);
    }
    return net;
  }

  auto pinList(eccdb::DesignNetId net) const -> std::vector<eccdb::DesignInstanceTermId>
  {
    const auto terms = _netlist.instanceTerms(net);
    return {terms.begin(), terms.end()};
  }

  auto instList(eccdb::DesignNetId net) const -> std::vector<eccdb::DesignInstanceId>
  {
    std::vector<eccdb::DesignInstanceId> result;
    for (const auto term : _netlist.instanceTerms(net)) {
      const auto id = _netlist.instanceTerm(term).instance;
      if (std::ranges::find(result, id) == result.end()) {
        result.push_back(id);
      }
    }
    return result;
  }

  auto driver(eccdb::DesignNetId net) const -> eccdb::DesignInstanceTermId
  {
    for (const auto id : _netlist.instanceTerms(net)) {
      if (_terms.masterTerm(_netlist.instanceTerm(id).master_term).direction == eccdb::LibraryMasterTermDirection::kOutput) {
        return id;
      }
    }
    return {};
  }

  auto loadCount(eccdb::DesignNetId net) const -> std::size_t
  {
    const auto output = driver(net);
    return std::ranges::count_if(_netlist.instanceTerms(net), [&](const auto pin) { return pin != output; });
  }

  auto addWire(eccdb::DesignNetId net) -> eccdb::DesignWireId
  {
    eccdb::RoutingService routing{_db.context()};
    const auto wire = routing.createWire({.net = net, .status = eccdb::DesignWireStatus::kRouted});
    EXPECT_TRUE(routing.createShape(
        wire, {.wire = wire, .layer = _m1, .geometry = eccdb::DesignRouteSegment{.begin = {.position = {10, 10}}, .end = {.position = {50, 10}}}}));
    return wire;
  }

  // clk_in/clk and clk_alt fall into the clock mux, whose output then clocks two flip-flops. The
  // mux already exists in the DEF, placed by the floorplan: it is exactly the cell the writeback
  // used to relocate and un-mirror.
  auto buildPlacedClockPathDesign(bool keep_input = false) -> void
  {
    const auto mux_master = addMaster("MUX2_X1", {{"A1", eccdb::LibraryMasterTermDirection::kInput},
                                                  {"A2", eccdb::LibraryMasterTermDirection::kInput},
                                                  {"S", eccdb::LibraryMasterTermDirection::kInput},
                                                  {"Z", eccdb::LibraryMasterTermDirection::kOutput}});
    std::vector<PortSpec> sink_terms{{"CLK", eccdb::LibraryMasterTermDirection::kInput}};
    if (keep_input) {
      sink_terms.emplace_back("KEEP", eccdb::LibraryMasterTermDirection::kInput);
    }
    const auto sink_master = addMaster("DFF_X1", sink_terms);

    const auto primary_port = addClockPort("clk_in", 0, 0);
    const auto alternate_port = addClockPort("clk_alt", 0, 100);
    const auto select_port = addClockPort("select", 0, 200);
    _mux = addInstance("i_mux", mux_master, 400, 60);
    ASSERT_TRUE(primary_port);
    ASSERT_TRUE(alternate_port);
    ASSERT_TRUE(_mux);

    setStatus(_mux, eccdb::DesignPlacementStatus::kFixed);
    setOrientation(_mux, eccdb::DesignOrientation::kW);
    ASSERT_EQ(_netlist.instance(_mux).source, eccdb::DesignInstanceSource::kNetlist);

    const auto sink_a = addInstance("ff_a", sink_master, 1200, 0);
    const auto sink_b = addInstance("ff_b", sink_master, 1200, 600);
    ASSERT_TRUE(sink_a);
    ASSERT_TRUE(sink_b);
    for (auto sink : {sink_a, sink_b}) {
      ASSERT_EQ(_terms.masterTerm(_netlist.instanceTerm(instPin(sink, "CLK")).master_term).use, eccdb::LibraryMasterTermUse::kClock);
      setStatus(sink, eccdb::DesignPlacementStatus::kPlaced);
      setOrientation(sink, eccdb::DesignOrientation::kFS);
    }

    connect("clk", {primary_port, instPin(_mux, "A1")});
    connect("clk_alt", {alternate_port, instPin(_mux, "A2")});
    connect("select", {select_port, instPin(_mux, "S")}, eccdb::DesignSignalUse::kSignal);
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

    _wrapper.init(_db.source({}, "M1"));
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
    const auto master = addMaster("CTS_BUF", {{"A", eccdb::LibraryMasterTermDirection::kInput}, {"Y", eccdb::LibraryMasterTermDirection::kOutput}});
    if (!master) {
      return nullptr;
    }
    auto shape = _masters.cellMaster(master);
    shape.width = 200;
    shape.height = 400;
    shape.symmetry_x = true;
    _masters.updateCellMaster(master, shape);
    for (const auto term : _terms.masterTerms(master)) {
      const bool input = _terms.masterTerm(term).name == "A";
      const int x = input ? 20 : 140;
      const int y = input ? 30 : 100;
      EXPECT_TRUE(addMetal(term, {x - 5, y - 5, x + 5, y + 5}));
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
    auto master = _masters.findCellMaster(master_name);
    if (!master) {
      master = addMaster(master_name, {{"A", eccdb::LibraryMasterTermDirection::kInput}, {"Y", eccdb::LibraryMasterTermDirection::kOutput}});
    }
    const auto buffer = addInstance(name, master, 500, 100);
    ASSERT_TRUE(buffer);
    setStatus(buffer, eccdb::DesignPlacementStatus::kPlaced);
    setOrientation(buffer, eccdb::DesignOrientation::kN);
    const auto downstream = _netlist.findNet(downstream_name);
    const auto prior_driver = driver(downstream);
    ASSERT_TRUE(prior_driver);
    ASSERT_NO_THROW(_connectivity.disconnect(prior_driver, _netlist.instanceTerm(prior_driver).net));
    ASSERT_NO_THROW(_connectivity.connect(instPin(buffer, "Y"), downstream));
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
    // This fixture appends input stages after tracing. Record them just as the reader would.
    icts::Design::InputStagePins stages;
    for (const auto& arc : clock.get_propagation_arcs()) {
      if (!arc.inst || arc.origin != icts::ClockPropagationOrigin::kTracedInput
          || (arc.inst->get_type() != icts::InstType::kBuffer && arc.inst->get_type() != icts::InstType::kInverter))
        continue;
      const auto instance = _netlist.findInstance(arc.inst->get_name());
      ASSERT_TRUE(instance);
      for (const auto* pin : {arc.input_pin, arc.output_pin}) {
        ASSERT_NE(pin, nullptr);
        const auto term = instPin(instance, pin->get_name());
        ASSERT_TRUE(term);
        ASSERT_TRUE(_netlist.instanceTerm(term).net);
        stages[icts::Design::getPinFullName(pin)] = {_netlist.instanceTerm(term).net.packed(), term.packed(), true};
      }
    }
    _design.rememberInputObjects(_design.inputNetBypass(), std::move(stages));
    ASSERT_TRUE(_design.isInputInst(name));
    ASSERT_TRUE(_design.isInputNet(upstream_name));
  }

  auto resolveEditConstraints() -> void
  {
    icts::SdcClockData constraints;
    constraints.edit_constraints_resolved = true;
    _design.applyEditConstraints(constraints);
  }

  auto moveAndResizeMux(icts::Clock& clock) -> bool
  {
    const auto master = addMaster("MUX2_X2", {{"A1", eccdb::LibraryMasterTermDirection::kInput},
                                              {"A2", eccdb::LibraryMasterTermDirection::kInput},
                                              {"S", eccdb::LibraryMasterTermDirection::kInput},
                                              {"Z", eccdb::LibraryMasterTermDirection::kOutput}});
    auto value = _masters.cellMaster(master);
    value.site = _db.library().siteStorage().createSite({.name = "cts_site", .width = 100, .height = 400, .site_class = eccdb::LibrarySiteClass::kCore});
    value.width = 300;
    value.height = 400;
    _masters.updateCellMaster(master, value);
    std::map<std::string, icts::Point<int>> pins;
    int x = 10;
    for (const auto term : _terms.masterTerms(master)) {
      EXPECT_TRUE(addMetal(term, {x - 2, 18, x + 2, 22}));
      pins.emplace(_terms.masterTerm(term).name, icts::Point<int>{900 + x, 220});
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

  icts::test::EccdbFixture _db;
  eccdb::InstanceService _instances{_db.context()};
  eccdb::ConnectivityService _connectivity{_db.context()};
  const eccdb::DesignNetlistStorage& _netlist = _db.design().netlistStorage();
  eccdb::LibraryCellMasterStorage& _masters = _db.library().cellMasterStorage();
  eccdb::LibraryMasterTermStorage& _terms = _db.library().masterTermStorage();
  eccdb::LibraryMasterPortStorage& _ports = _db.library().masterPortStorage();
  eccdb::TechRoutingLayerId _m1;
  eccdb::TechCutLayerId _cut;
  eccdb::TechRoutingLayerId _m2;
  icts::Wrapper _wrapper;
  icts::Design _design;
  eccdb::DesignInstanceId _mux;
};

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

class ClockSourceNormalizationFixtureInterface : public ClockTreeWritebackInstAttributesFixtureInterface
{
 protected:
  auto SetUp() -> void override
  {
    const auto path = (std::filesystem::path(__FILE__).parent_path() / "ClockSourceNormalization.lib").string();
    ASSERT_TRUE(_db.loadLiberty({path}));
    _site = _db.library().siteStorage().createSite({.name = "test_core", .width = 100, .height = 50, .site_class = eccdb::LibrarySiteClass::kCore});
    eccdb::FloorplanService floorplan{_db.context()};
    floorplan.setDieArea({.boundary = {{0, 0}, {2200, 0}, {2200, 2050}, {0, 2050}}});
    floorplan.setCoreArea({.boundary = {{0, 0}, {2200, 0}, {2200, 2050}, {0, 2050}}});
    for (int y = 0; y <= 2000; y += 50) {
      ASSERT_TRUE(floorplan.createRow({.name = "test_row_" + std::to_string(y),
                                       .site = _site,
                                       .origin = {0, y},
                                       .orientation = eccdb::DesignOrientation::kN,
                                       .repeat_count_x = 22,
                                       .repeat_count_y = 1,
                                       .step_x = 100,
                                       .step_y = 0,
                                       .flags = eccdb::DesignRowFlag::kHasDo | eccdb::DesignRowFlag::kHasStep}));
    }
    _config.set_routing_layers({1, 2});
    _config.set_buffer_types({"CTS_REPEATER"});
    _config.set_max_cap(0.5);
    _config.set_max_buf_tran(0.5);
    _config.set_max_sink_tran(0.5);
    _config.set_max_fanout(2);
    _wrapper.init(_db.source({}, "M1"));
  }

  auto setGeometry(eccdb::LibraryCellMasterId id, unsigned width, int first_x) -> void
  {
    auto master = _masters.cellMaster(id);
    master.site = _site;
    master.width = width;
    master.height = 50;
    _masters.updateCellMaster(id, master);
    auto x = first_x;
    for (const auto term : _terms.masterTerms(id)) {
      ASSERT_TRUE(addMetal(term, {x - 2, 8, x + 2, 12}));
      x += 10;
    }
  }

  auto buildDistribution(const icts::Point<int>& origin, bool pad_driver = true) -> void
  {
    using Direction = eccdb::LibraryMasterTermDirection;
    const std::vector<PortSpec> mux_ports{{"A1", Direction::kInput}, {"A2", Direction::kInput}, {"S", Direction::kInput}, {"Z", Direction::kOutput}};
    const auto weak = addMaster("MUX2_X1", mux_ports);
    const auto selected = addMaster("MUX2_X2", mux_ports);
    const auto stronger = addMaster("MUX2_X3", mux_ports);
    const auto repeater = addMaster("CTS_REPEATER", {{"A", Direction::kInput}, {"Y", Direction::kOutput}});
    for (auto master : {weak, selected, stronger, repeater}) {
      ASSERT_TRUE(master);
    }
    setGeometry(weak, 100, 10);
    setGeometry(selected, 200, 20);
    setGeometry(stronger, 300, 30);
    setGeometry(repeater, 100, 10);
    _mux = addInstance("i_mux", weak, origin.get_x(), origin.get_y());
    ASSERT_TRUE(_mux);
    setStatus(_mux, eccdb::DesignPlacementStatus::kPlaced);
    setOrientation(_mux, eccdb::DesignOrientation::kN);
    const auto geometry = _wrapper.queryCellMasterGeometry("MUX2_X1");
    if (!geometry) {
      FAIL() << "Missing fixture mux geometry";
    }
    for (const auto& [port, offset] : geometry->signal_pin_offsets) {
      ASSERT_EQ(pinPosition(_mux, port), (eccdb::Point{origin.get_x() + offset.get_x(), origin.get_y() + offset.get_y()}));
    }

    if (pad_driver) {
      const auto pad = addMaster("CLOCK_PAD", {{"PAD", Direction::kInOut}, {"MODE", Direction::kInput}, {"C", Direction::kOutput}});
      const auto source = addInstance("clock_pad", pad, 0, 1800);
      ASSERT_TRUE(source);
      const auto output = instPin(source, "C");
      ASSERT_TRUE(addMetal(_netlist.instanceTerm(output).master_term, {-1, -1, 1, 1}));
      connect("clk", {output, instPin(_mux, "A1")});
    } else {
      connect("clk", {addClockPort("clk_in", 0, 1800), instPin(_mux, "A1")});
    }
    connect("clk_alt", {addClockPort("clk_alt", 1200, 650), instPin(_mux, "A2")});
    connect("select", {addClockPort("select", 1500, 720), instPin(_mux, "S")}, eccdb::DesignSignalUse::kSignal);
    connect("mux_out", {instPin(_mux, "Z")});
    const auto sink_master = addMaster("DFF_X1", {{"CLK", Direction::kInput}});
    ASSERT_TRUE(addMetal(_terms.findMasterTerm(sink_master, "CLK"), {-1, -1, 1, 1}));
    int index = 0;
    for (const auto& [x, y] : {std::pair{1100, 500}, {1300, 200}, {300, 400}, {1200, 200}, {1700, 700}}) {
      const auto sink = addInstance("sink_" + std::to_string(index++), sink_master, x, y);
      ASSERT_EQ(_terms.masterTerm(_netlist.instanceTerm(instPin(sink, "CLK")).master_term).use, eccdb::LibraryMasterTermUse::kClock);
      ASSERT_EQ(pinPosition(sink, "CLK"), (eccdb::Point{x, y}));
      connect("mux_out", {instPin(sink, "CLK")});
    }
    resolveEditConstraints();
  }

  icts::Config _config;
  eccdb::LibrarySiteId _site;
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

  auto buildGate(bool integrated, bool missing_control = false, bool regression_only = false, bool expand_gate = false,
                 const std::vector<icts::Point<int>>& deeper_stages = {}, MixedControl mixed_control = MixedControl::kAbsent,
                 bool add_high_cap_inverter = false) -> void
  {
    using Direction = eccdb::LibraryMasterTermDirection;
    const auto path = (std::filesystem::path(__FILE__).parent_path() / "ClockGateResize.lib").string();
    ASSERT_TRUE(_db.loadLiberty({path}));
    auto& routing = _db.technology().routingLayerStorage();
    for (auto id : {_m1, _m2}) {
      ASSERT_TRUE(id);
      auto& layer = routing.routingLayer(id);
      layer.width = 4;
      layer.pitch_x = layer.pitch_y = 10;
      layer.offset_x = layer.offset_y = 0;
      ASSERT_TRUE(routing.addSpacingRule(id, {.min_spacing = 4}));
    }
    ASSERT_TRUE(
        _db.technology().viaMasterStorage().createFixedViaMaster({.name = "test_via", .resistance = 1.0}, {.bottom_layer = _m1,
                                                                                                           .bottom_geometry = {.rects = {{-2, -2, 2, 2}}},
                                                                                                           .cut_layer = _cut,
                                                                                                           .cut_geometry = {.rects = {{-1, -1, 1, 1}}},
                                                                                                           .top_layer = _m2,
                                                                                                           .top_geometry = {.rects = {{-2, -2, 2, 2}}}}));
    _wrapper.init(_db.source({}, "M1"));

    const auto master = [&](const std::string& name, const std::vector<PortSpec>& signal, bool pg) -> eccdb::LibraryCellMasterId {
      auto ports = signal;
      if (pg) {
        ports.emplace_back("VP", Direction::kInOut);
        ports.emplace_back("VG", Direction::kInOut);
      }
      const auto cell = addMaster(name, ports);
      setGeometry(cell, 100, 10);
      return cell;
    };
    const std::vector<PortSpec> inv_ports{{"A", Direction::kInput}, {"Y", Direction::kOutput}};
    const std::vector<PortSpec> ff_ports{{"C", Direction::kInput}, {"D", Direction::kInput}, {"Q", Direction::kOutput}};
    std::vector<PortSpec> gate_ports{{"C", Direction::kInput}, {"E", Direction::kInput}, {"Y", Direction::kOutput}};
    if (integrated) {
      gate_ports.emplace_back("T", Direction::kInput);
    }
    const auto inverter = master("INV_ORIGINAL", inv_ports, true);
    master(regression_only && !integrated ? "INV_FAST_REPLACEMENT" : "INV_REPLACEMENT", inv_ports, true);
    if (add_high_cap_inverter) {
      master("INV_HIGH_CAP_REPLACEMENT", inv_ports, true);
    }
    master("REPEATER", inv_ports, false);
    const auto ff = master(mixed_control == MixedControl::kHoldViolation ? "FAST_CONTROL_FF" : "CONTROL_FF", ff_ports, false);
    const auto receiver = master("CLOCK_RECEIVER", {{"C", Direction::kInput}}, false);
    _old_master = integrated ? "ICG_ORIGINAL" : "COMB_ORIGINAL";
    _new_master = integrated ? "ICG_REPLACEMENT" : "COMB_REPLACEMENT";
    const auto original = master(_old_master, gate_ports, true);
    if (!regression_only) {
      const auto replacement = master(_new_master, gate_ports, true);
      if (expand_gate) {
        setWidth(replacement, 500);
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
    _gate = addInstance("gate", original, 500, 500);
    _upstream = integrated ? eccdb::DesignInstanceId{} : addInstance("upstream", inverter, 300, 500);
    const auto control = addInstance("storage", ff, 300, 300);
    const auto test = integrated ? addInstance("scan_storage", ff, 500, 300) : eccdb::DesignInstanceId{};
    const auto sink = addInstance("receiver", receiver, 1500, 500);
    const auto clock_port = addClockPort("clk_in", 20, 510, 10);
    ASSERT_TRUE(_wrapper.queryClockPinAccess({}, {}, "clk_in", {20, 510}, std::nullopt).has_value());
    const auto control_clk = missing_control ? addClockPort("unconstrained_input", 0, 310) : clock_port;
    if (!missing_control) {
      connect("root", {clock_port, instPin(control, "C")});
    } else {
      connect("unconstrained", {control_clk, instPin(control, "C")}, eccdb::DesignSignalUse::kSignal);
    }
    if (integrated) {
      connect("root", {clock_port, instPin(_gate, "C"), instPin(test, "C")});
      connect("scan", {instPin(test, "Q"), instPin(_gate, "T")}, eccdb::DesignSignalUse::kSignal);
      connect("scan_input", {addClockPort("scan_in", 500, 200), instPin(test, "D")}, eccdb::DesignSignalUse::kSignal);
    } else {
      connect("root", {clock_port, instPin(_upstream, "A")});
      connect("pre_gate", {instPin(_upstream, "Y"), instPin(_gate, "C")});
    }
    if (mixed_control == MixedControl::kAbsent) {
      connect("enable", {instPin(control, "Q"), instPin(_gate, "E")}, eccdb::DesignSignalUse::kSignal);
    } else {
      const auto control_or
          = addInstance("control_or", master("CONTROL_OR", {{"A", Direction::kInput}, {"B", Direction::kInput}, {"Y", Direction::kOutput}}, false), 500, 350);
      connect("sync_control", {instPin(control, "Q"), instPin(control_or, "A")}, eccdb::DesignSignalUse::kSignal);
      connect("external_control", {addClockPort("external_enable", 0, 350), instPin(control_or, "B")}, eccdb::DesignSignalUse::kSignal);
      connect("enable", {instPin(control_or, "Y"), instPin(_gate, "E")}, eccdb::DesignSignalUse::kSignal);
      if (mixed_control == MixedControl::kInputDelay) {
        _constraints.input_delay_ports.insert("external_enable");
      }
    }
    connect("control_input", {addClockPort("enable_in", 300, 200), instPin(control, "D")}, eccdb::DesignSignalUse::kSignal);
    connect("gated", {instPin(_gate, "Y"), instPin(sink, "C")});
    const auto supply = _connectivity.createNet({.name = "supply", .use = eccdb::DesignSignalUse::kPower}, true);
    const auto ground = _connectivity.createNet({.name = "ground", .use = eccdb::DesignSignalUse::kGround}, true);
    ASSERT_TRUE(supply && ground);
    for (const auto inst : {_gate, _upstream}) {
      if (!inst) {
        continue;
      }
      _connectivity.connect(instPin(inst, "VP"), supply);
      _connectivity.connect(instPin(inst, "VG"), ground);
      ASSERT_EQ(_netlist.specialNetForInstanceTerm(instPin(inst, "VP")), supply);
      ASSERT_EQ(_netlist.specialNetForInstanceTerm(instPin(inst, "VG")), ground);
    }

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

  auto resize() -> std::size_t
  {
    return icts::ClockGateResize::run(_wrapper, _sta, _source, _constraints, 1.0, "test_clock", "root", _built, _clock_layout, _routes);
  }

  auto currentMaster(eccdb::DesignInstanceId inst) const -> const std::string& { return _masters.cellMaster(_netlist.instance(inst).master).name; }

  auto writeAndCheck(bool integrated) -> void
  {
    const auto write = _wrapper.writeClocksDetailed(*_built, _built->get_clocks());
    ASSERT_TRUE(write.success) << write.reason;
    EXPECT_EQ(currentMaster(_gate), _new_master);
    EXPECT_EQ(_netlist.net(_netlist.instanceTerm(instPin(_gate, "E")).net).name, "enable");
    EXPECT_EQ(_netlist.net(_netlist.specialNetForInstanceTerm(instPin(_gate, "VP"))).name, "supply");
    EXPECT_EQ(_netlist.net(_netlist.specialNetForInstanceTerm(instPin(_gate, "VG"))).name, "ground");
    EXPECT_EQ(_netlist.net(_netlist.instanceTerm(instPin(_gate, "Y")).net).name, "gated");
    if (integrated) {
      EXPECT_EQ(_netlist.net(_netlist.instanceTerm(instPin(_gate, "T")).net).name, "scan");
    } else {
      EXPECT_EQ(currentMaster(_upstream), "INV_REPLACEMENT");
      EXPECT_EQ(_netlist.net(_netlist.instanceTerm(instPin(_upstream, "Y")).net).name, "pre_gate");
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
    ASSERT_TRUE(updated.has_value());
    ASSERT_TRUE(rebuilt.has_value());
    EXPECT_EQ(*updated, *rebuilt);
    EXPECT_TRUE(std::ranges::any_of(updated->relations, [](const auto& item) -> bool { return item.first.find("gating_setup") != std::string::npos; }));
    EXPECT_TRUE(std::ranges::any_of(updated->relations, [](const auto& item) -> bool { return item.first.find("gating_hold") != std::string::npos; }));
    if (!integrated) {
      EXPECT_EQ(
          std::ranges::count_if(updated->hold_slack_ns,
                                [](const auto& item) { return item.first.find("|storage/Q|gate/E|gating_hold|") != std::string::npos && item.second >= 0.0; }),
          2);
    }
    target.changed_instances.push_back("unmodeled_neighbor");
    EXPECT_FALSE(_sta.measureClockGateResize(*incremental.context_id, target).has_value());
  }

  eccdb::DesignInstanceId _gate;
  eccdb::DesignInstanceId _upstream;
  std::string _old_master;
  std::string _new_master;
  icts::SdcClockData _constraints;
  icts::WrapperTimingGraph _graph;
  icts::FastSTA _sta;
  icts::FastStaContextId _source = icts::kInvalidFastStaContextId;
  icts::ClockLayout _clock_layout;
  icts::ScopedFastStaContext _routes;
  std::unique_ptr<icts::Design> _built;
};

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

TEST_F(ClockGateResizeFixture, SelectsTheFastestChainWithinTheUpstreamFullTrackCap)
{
  ASSERT_NO_FATAL_FAILURE(buildGate(false, false, false, false, {}, MixedControl::kAbsent, true));
  icts::ClockWireTechnology technology;
  technology.dbu_per_um = 1000;
  auto& layer = technology.layers.emplace_back();
  layer.horizontal = true;
  layer.preferred_pitch_dbu = 20;
  layer.edge_capacitance_pf_per_um = 0.015;
  const std::array signal_bounds{icts::ClockWireRect{1700, 1700, 1800, 1800}};
  const auto occupancy = icts::ClockWireOccupancyMap::build({0, 0, 2000, 2000}, signal_bounds, technology);
  ASSERT_TRUE(occupancy);
  const icts::RouteEstimator routing({.dbu_per_um = 1000, .coupling_layer = icts::DescribeClockWireCoupling(technology, 0), .metal_width_um = 0.1}, {}, {},
                                     std::make_shared<const icts::ClockWireOccupancyMap>(*occupancy));
  const auto baseline = _built.get();
  constexpr double cap_limit_pf = 0.18;
  bool rejected_fast_chain = false;
  const auto certify
      = [&](const icts::Design& candidate, const icts::ClockLayout&, icts::ScopedFastStaContext&, const std::unordered_set<std::string>&, bool&) -> bool {
    EXPECT_EQ(_built.get(), baseline);
    EXPECT_TRUE(_built->preexisting_clock_edits().gate_resizes.empty());
    const auto* root = candidate.findNet("root");
    std::vector<icts::ClockLoad> loads;
    for (const auto* pin : root->get_loads()) {
      const auto cap = _wrapper.queryPinCapacitance(pin);
      EXPECT_TRUE(cap);
      loads.push_back({.access_geom = {.point = pin->get_location()}, .pin_cap_pf = cap.value_or(0.0)});
    }
    const auto route = routing.measure(root->get_driver()->get_location(), loads);
    EXPECT_TRUE(route);
    if (!route) {
      return false;
    }
    if (candidate.findInst("upstream")->get_cell_master() == "INV_HIGH_CAP_REPLACEMENT") {
      EXPECT_LT(route->timing_load_pf, cap_limit_pf);
      EXPECT_GT(route->fullTrackLoadPf(), cap_limit_pf);
      rejected_fast_chain = true;
    }
    return route->fullTrackLoadPf() <= cap_limit_pf;
  };
  ASSERT_EQ(icts::ClockGateResize::run(_wrapper, _sta, _source, _constraints, 1.0, "test_clock", "root", _built, _clock_layout, _routes, nullptr, nullptr, {},
                                       {}, certify),
            1U);
  EXPECT_TRUE(rejected_fast_chain);
  EXPECT_EQ(_built->findInst("upstream")->get_cell_master(), "INV_REPLACEMENT");
  EXPECT_EQ(_built->findInst("gate")->get_cell_master(), _new_master);
  ASSERT_NO_FATAL_FAILURE(compareCold(false));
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
  const auto add_node = [](icts::FastStaContext& context, icts::FastStaNode node) -> void {
    context.node_id_by_name.emplace(node.name(), context.nodes.size());
    context.nodes.push_back(std::move(node));
  };
  for (const auto* port : {"A1", "A2", "S", "Z"}) {
    const bool in = std::string_view(port) != "Z";
    const auto original = old_origin + old_geometry->signal_pin_offsets.at(port);
    add_node(resident, icts::MakeFastStaNode({.name = std::string("i_mux/") + port,
                                              .inst_name = "i_mux",
                                              .cell_master = "MUX2_X1",
                                              .location = {.x_dbu = original.get_x(), .y_dbu = original.get_y()},
                                              .physical_orientation = icts::CellOrientation::kN,
                                              .output_net_ids = {},
                                              .port_name = port,
                                              .input = in,
                                              .output = !in}));
    if (std::string_view(port) == "A1" || !in) {
      auto node = resident.nodes.back();
      const auto location = new_origin + new_geometry->signal_pin_offsets.at(port);
      node.location = {.x_dbu = location.get_x(), .y_dbu = location.get_y()};
      node.setCellMaster("MUX2_X2");
      add_node(overlay, std::move(node));
    }
  }
  for (const auto* name : {"alternate", "select"}) {
    const auto id = resident.nets.size();
    const auto load_id = id + 1;
    const auto driver_id = resident.nodes.size();
    add_node(resident, icts::MakeFastStaNode({.name = name, .location = {.x_dbu = 1200, .y_dbu = 650}, .output_net_ids = {id}, .output = true}));
    resident.nodes.at(load_id).incoming_net_id = id;
    resident.nodes.at(load_id).domain = icts::FastStaNodeDomain::kLogic;
    resident.net_id_by_name.emplace(name, id);
    icts::FastStaNet net;
    net.setName(name);
    net.setDriver(driver_id);
    net.mutableLoads() = {load_id};
    net.domain = icts::FastStaNetDomain::kLogic;
    resident.nets.push_back(std::move(net));
  }
  for (const auto* port : {"A1", "A2", "S"}) {
    resident.editLogicGraph().arcs.push_back({.from_node_id = icts::FastStaPointIndexOf(resident.node_id_by_name.at(std::string("i_mux/") + port)),
                                              .to_node_id = 3,
                                              .cell_master = resident.intern("MUX2_X1"),
                                              .from_port = resident.intern(port),
                                              .to_port = resident.intern("Z")});
  }
  resident.input_node_count = resident.nodes.size();
  resident.input_net_count = resident.nets.size();
  resident.clock_overlay_node_ids = {0, 3};
  resident.clock_domain_initialized = true;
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
  for (const auto& [port, offset] : new_geometry->signal_pin_offsets) {
    const auto id = resident.node_id_by_name.at("i_mux/" + port);
    const auto& node = resident.nodes.at(id);
    EXPECT_EQ(node.cellMaster(), "MUX2_X2");
    EXPECT_EQ(node.location.x_dbu, new_origin.get_x() + offset.get_x());
    EXPECT_EQ(node.location.y_dbu, new_origin.get_y() + offset.get_y());
    EXPECT_EQ(node.physical_orientation, icts::CellOrientation::kN);
  }
  ASSERT_EQ(resident.logicGraph().arcs.size(), 3U);
  const auto& variants = resident.liberty_cell_by_master.at("MUX2_X2").timing_arcs;
  for (const auto& arc : resident.logicGraph().arcs) {
    EXPECT_EQ(resident.symbol(arc.cell_master), "MUX2_X2");
    EXPECT_TRUE(std::ranges::any_of(
        variants, [&](const auto& variant) -> bool { return variant.from_port == resident.symbol(arc.from_port) && variant.to_port == "Z"; }));
  }
  for (const auto id : {0U, 1U}) {
    const auto& net = resident.nets.at(id);
    ASSERT_EQ(net.loads({}).size(), 1U);
    const auto load_id = net.loads({}).front();
    const auto& load = resident.nodes.at(load_id);
    const auto terminal = std::ranges::find_if(net.parasitic().rc_nodes, [load_id](const auto& rc_node) -> bool {
      return std::ranges::find(rc_node.details().terminals, load_id) != rc_node.details().terminals.end();
    });
    ASSERT_NE(terminal, net.parasitic().rc_nodes.end());
    EXPECT_EQ(terminal->location.x_dbu, load.location.x_dbu);
    EXPECT_EQ(terminal->location.y_dbu, load.location.y_dbu);
    EXPECT_EQ(net.totalWirelengthDbu(), 1200 - load.location.x_dbu + load.location.y_dbu - 650);
    EXPECT_GT(net.wire_cap_pf, 0.0);
    EXPECT_GT(net.wireResistanceOhm(), 0.0);
    EXPECT_DOUBLE_EQ(load.inputCapPf(), 0.01);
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

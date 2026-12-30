// SPDX-License-Identifier: MulanPSL-2.0
#pragma once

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

namespace icts_test::writeback_test_fixtures {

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

  auto populateSpliceContexts(const auto& old_geometry, const auto& new_geometry, const icts::Point<int>& old_origin, const icts::Point<int>& new_origin,
                              icts::FastStaContext& resident, icts::FastStaContext& overlay) -> void
  {
    const auto add_node = [](icts::FastStaContext& context, icts::FastStaNode node) -> void {
      context.node_id_by_name.emplace(node.name(), context.nodes.size());
      context.nodes.push_back(std::move(node));
    };
    for (const auto* port : {"A1", "A2", "S", "Z"}) {
      const bool in = std::string_view(port) != "Z";
      const auto original = old_origin + old_geometry.signal_pin_offsets.at(port);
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
        const auto location = new_origin + new_geometry.signal_pin_offsets.at(port);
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
  }

  auto verifySpliceContext(const auto& new_geometry, const icts::Point<int>& new_origin, const icts::FastStaContext& resident) -> void
  {
    for (const auto& [port, offset] : new_geometry.signal_pin_offsets) {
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

}  // namespace icts_test::writeback_test_fixtures

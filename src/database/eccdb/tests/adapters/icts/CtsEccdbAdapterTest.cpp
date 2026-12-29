// SPDX-License-Identifier: MulanPSL-2.0

#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <memory>
#include <span>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include "CtsEccdbAdapter.hh"
#include "adapter/fast_sta/state/FastSTATypes.hh"
#include "wire/ClockWireTechnology.hh"
#include "CTSAPI.hh"
#include "Lib.hh"
#include "Wrapper.hh"
#include "adapter/sdc/clock_trace/ClockTrace.hh"
#include "connectivity/ConnectivityService.h"
#include "context/DatabaseContext.h"
#include "design/routing/storage/DesignRoutingStorage.h"
#include "design/Clock.hh"
#include "design/Design.hh"
#include "design/Inst.hh"
#include "design/InstEditAuthority.hh"
#include "design/DesignStore.h"
#include "design/netlist/storage/DesignNetlistStorage.h"
#include "library/LibraryStore.h"
#include "tech/TechStore.h"
#include "service/instance/InstanceService.h"

namespace eccdb {
namespace {

class TemporaryDirectory
{
 public:
  explicit TemporaryDirectory(std::string label)
  {
    const auto suffix = std::chrono::steady_clock::now().time_since_epoch().count();
    _path = std::filesystem::temp_directory_path() / ("eccdb-icts-" + std::move(label) + "-" + std::to_string(suffix));
    std::filesystem::create_directories(_path);
  }

  ~TemporaryDirectory()
  {
    std::error_code error;
    std::filesystem::remove_all(_path, error);
  }

  [[nodiscard]] const std::filesystem::path& path() const { return _path; }

 private:
  std::filesystem::path _path;
};

auto writeTextFile(const std::filesystem::path& path, const std::string& text) -> bool
{
  std::ofstream stream(path);
  stream << text;
  return stream.good();
}

auto makeClockData() -> ::icts::SdcClockData
{
  ::icts::SdcClockData data;
  data.clocks.push_back(::icts::SdcClockDecl{
      .kind = ::icts::SdcClockDecl::Kind::kPrimary,
      .clock_name = "CLK",
      .targets = {{.kind = ::icts::SdcObjectKind::kPort, .name = "clk"}},
      .period_ns = 1.0,
      .period_resolved = true,
  });
  return data;
}

auto appendClockBuffer(::icts::Design& cts_design, ::icts::Clock* clock, ::icts::Net* source, const std::string& buffer_name) -> ::icts::Clock*
{
  const auto original_loads = source->get_loads();
  if (original_loads.size() != 2U) {
    return nullptr;
  }

  auto* buffer = cts_design.makeInst(buffer_name);
  auto* buffer_input = cts_design.makePin("A");
  auto* buffer_output = cts_design.makePin("Y");
  if (buffer == nullptr || buffer_input == nullptr || buffer_output == nullptr) {
    return nullptr;
  }
  buffer->set_cell_master("BUF_X1");
  buffer->set_type(::icts::InstType::kBuffer);
  buffer->set_location(::icts::Point<int>{300, 100});
  buffer_input->set_inst(buffer);
  buffer_input->set_type(::icts::PinType::kIn);
  buffer_input->set_location(::icts::Point<int>{300, 100});
  buffer_output->set_inst(buffer);
  buffer_output->set_type(::icts::PinType::kOut);
  buffer_output->set_location(::icts::Point<int>{400, 100});
  if (!cts_design.indexPin(buffer_input) || !cts_design.indexPin(buffer_output)) {
    return nullptr;
  }
  buffer->add_pin(buffer_input);
  buffer->add_pin(buffer_output);

  source->set_loads({buffer_input});
  buffer_input->set_net(source);
  auto* buffered_net = cts_design.makeNet("clk_" + buffer_name);
  if (buffered_net == nullptr) {
    return nullptr;
  }
  buffered_net->set_driver(buffer_output);
  buffered_net->set_loads(original_loads);
  buffer_output->set_net(buffered_net);
  for (auto* load : original_loads) {
    load->set_net(buffered_net);
  }
  clock->set_loads(original_loads);
  clock->add_net(buffered_net);
  return clock;
}

auto makeBufferedClockTree(::icts::Wrapper& wrapper, ::icts::Design& cts_design, const std::string& buffer_name) -> ::icts::Clock*
{
  const auto clock_data = makeClockData();
  const auto trace = wrapper.traceSdcClocks(::icts::SdcClockTraceInput{.clock_data = &clock_data, .max_fanout = 32U});
  if (!trace.ok() || !wrapper.readTraceClockTargets(cts_design, trace.output.clock_targets)) {
    return nullptr;
  }
  auto* clock = cts_design.findClock("CLK", "clk_src");
  if (clock == nullptr || clock->get_clock_source_net() == nullptr) {
    return nullptr;
  }
  auto* source = clock->get_clock_source_net();
  return appendClockBuffer(cts_design, clock, source, buffer_name);
}

template <typename Id>
auto containsId(std::span<const Id> values, Id id) -> bool
{
  return std::ranges::find(values, id) != values.end();
}

class NativeCtsEccdbAdapterTest : public testing::Test
{
 protected:
  auto makeSource(std::string sdc_path = {}, adapter::icts::CtsLibertyCellLookup liberty_cell_lookup = {}) const
      -> std::shared_ptr<adapter::icts::CtsEccdbAdapter>
  {
    return std::make_shared<adapter::icts::CtsEccdbAdapter>(*context, std::move(liberty_cell_lookup), std::move(sdc_path));
  }

  void SetUp() override
  {
    static_cast<void>(technology.createRoutingLayer(TechLayerInfo{.name = "M1"},
                                                    TechRoutingLayer{.direction = TechRoutingDirection::kHorizontal,
                                                                     .width = 100,
                                                                     .resistance = 0.1,
                                                                     .capacitance = 0.001,
                                                                     .edge_capacitance = 0.0001}));
    // Keep the technology layer sequence realistic: CUT layers occupy a
    // sequence position but do not consume a routing level.
    static_cast<void>(technology.createCutLayer(TechLayerInfo{.name = "VIA0"}, TechCutLayer{.width = 90}));
    static_cast<void>(technology.createRoutingLayer(TechLayerInfo{.name = "M2"},
                                                    TechRoutingLayer{.direction = TechRoutingDirection::kVertical,
                                                                     .width = 100,
                                                                     .resistance = 0.1,
                                                                     .capacitance = 0.001,
                                                                     .edge_capacitance = 0.0001}));
    design.globalStorage().setInfo(DesignInfo{.name = "native_cts", .database_units_per_micron = 1000});

    const auto site = library.siteStorage().createSite(LibrarySite{.name = "CORE", .width = 100, .height = 100});
    buffer_master = library.cellMasterStorage().createCellMaster(
        LibraryCellMaster{.name = "BUF_X1", .type = LibraryCellMasterType::kCore, .site = site, .width = 100, .height = 100});
    static_cast<void>(library.masterTermStorage().createMasterTerm(
        buffer_master, LibraryMasterTerm{.name = "A", .direction = LibraryMasterTermDirection::kInput}));
    static_cast<void>(library.masterTermStorage().createMasterTerm(
        buffer_master, LibraryMasterTerm{.name = "Y", .direction = LibraryMasterTermDirection::kOutput}));
    static_cast<void>(library.masterTermStorage().createMasterTerm(
        buffer_master, LibraryMasterTerm{.name = "P_SUPPLY", .direction = LibraryMasterTermDirection::kInOut, .use = LibraryMasterTermUse::kPower}));
    static_cast<void>(library.masterTermStorage().createMasterTerm(
        buffer_master, LibraryMasterTerm{.name = "G_RETURN", .direction = LibraryMasterTermDirection::kInOut, .use = LibraryMasterTermUse::kGround}));

    sink_master = library.cellMasterStorage().createCellMaster(
        LibraryCellMaster{.name = "DFF_X1", .type = LibraryCellMasterType::kCore, .site = site, .width = 200, .height = 100});
    static_cast<void>(library.masterTermStorage().createMasterTerm(
        sink_master, LibraryMasterTerm{.name = "CK", .direction = LibraryMasterTermDirection::kInput, .use = LibraryMasterTermUse::kClock}));
    static_cast<void>(library.masterTermStorage().createMasterTerm(
        sink_master, LibraryMasterTerm{.name = "D", .direction = LibraryMasterTermDirection::kInput}));

    auto& netlist = design.netlistStorage();
    source_net = netlist.createNet(DesignNet{.name = "clk_src", .use = DesignSignalUse::kClock});
    unrelated_net = netlist.createNet(DesignNet{.name = "data_keep"});
    power_net = netlist.createSpecialNet(DesignNet{.name = "supply_alpha"});
    ground_net = netlist.createSpecialNet(DesignNet{.name = "return_beta"});
    clock_port = netlist.createBlockTerm(
        DesignBlockTerm{.name = "clk", .direction = DesignBlockTermDirection::kInput, .use = DesignSignalUse::kClock});
    sink_one = netlist.createInstance(DesignInstance{.name = "sink_one",
                                                      .master = sink_master,
                                                      .origin = {500, 100},
                                                      .orientation = DesignOrientation::kN,
                                                      .placement_status = DesignPlacementStatus::kPlaced,
                                                      .source = DesignInstanceSource::kNetlist});
    sink_two = netlist.createInstance(DesignInstance{.name = "sink_two",
                                                      .master = sink_master,
                                                      .origin = {700, 100},
                                                      .orientation = DesignOrientation::kN,
                                                      .placement_status = DesignPlacementStatus::kPlaced,
                                                      .source = DesignInstanceSource::kNetlist});
    unrelated_instance = netlist.createInstance(DesignInstance{.name = "unrelated",
                                                                 .master = sink_master,
                                                                 .origin = {900, 100},
                                                                 .orientation = DesignOrientation::kN,
                                                                 .placement_status = DesignPlacementStatus::kPlaced,
                                                                 .source = DesignInstanceSource::kNetlist});
    pg_seed = netlist.createInstance(DesignInstance{.name = "pg_seed",
                                                     .master = buffer_master,
                                                     .origin = {100, 100},
                                                     .orientation = DesignOrientation::kN,
                                                     .placement_status = DesignPlacementStatus::kPlaced,
                                                     .source = DesignInstanceSource::kNetlist});
    sink_one_clock = netlist.findInstanceTerm(sink_one, "CK");
    sink_two_clock = netlist.findInstanceTerm(sink_two, "CK");
    unrelated_data = netlist.findInstanceTerm(unrelated_instance, "D");
    pg_seed_power = netlist.findInstanceTerm(pg_seed, "P_SUPPLY");
    pg_seed_ground = netlist.findInstanceTerm(pg_seed, "G_RETURN");
    ASSERT_TRUE(sink_one_clock);
    ASSERT_TRUE(sink_two_clock);
    ASSERT_TRUE(unrelated_data);
    ASSERT_TRUE(pg_seed_power);
    ASSERT_TRUE(pg_seed_ground);
    netlist.connect(clock_port, source_net);
    netlist.connect(sink_one_clock, source_net);
    netlist.connect(sink_two_clock, source_net);
    netlist.connect(unrelated_data, unrelated_net);
    netlist.connect(pg_seed_power, power_net);
    netlist.connect(pg_seed_ground, ground_net);

    context = std::make_unique<DatabaseContext>(technology, library, design);
  }

  void addClockGate(eccdb::LibCell& gate, const char* enable = nullptr)
  {
    gate.set_is_clock_gating_integrated_cell(true);
    auto arc = std::make_unique<eccdb::LibArc>();
    arc->set_src_port("CK");
    arc->set_snk_port("Q");
    arc->set_timing_type("combinational");
    arc->set_timing_sense("positive_unate");
    if (enable) arc->set_when(enable);
    gate.addLibertyArc(std::move(arc));

    const auto master = library.cellMasterStorage().createCellMaster({.name = "ICG", .type = LibraryCellMasterType::kCore,
                                                                     .width = 100, .height = 100});
    static_cast<void>(library.masterTermStorage().createMasterTerm(
        master, {.name = "CK", .direction = LibraryMasterTermDirection::kInput, .use = LibraryMasterTermUse::kClock}));
    static_cast<void>(library.masterTermStorage().createMasterTerm(master, {.name = "Q", .direction = LibraryMasterTermDirection::kOutput}));
    if (enable) {
      static_cast<void>(library.masterTermStorage().createMasterTerm(master, {.name = enable, .direction = LibraryMasterTermDirection::kInput}));
    }
    auto& netlist = design.netlistStorage();
    const auto inst = InstanceService(*context).create({.name = "u_top/u_clk/u_gate", .master = master,
                                                        .placement_status = DesignPlacementStatus::kPlaced});
    const auto gated = netlist.createNet({.name = "gated"});
    netlist.connect(netlist.findInstanceTerm(inst, "CK"), source_net);
    netlist.connect(netlist.findInstanceTerm(inst, "Q"), gated);
    netlist.disconnect(sink_two_clock);
    netlist.connect(sink_two_clock, gated);
    const auto output = netlist.createBlockTerm({.name = "clock_observer", .direction = DesignBlockTermDirection::kOutput});
    netlist.connect(output, gated);
  }

  TechStore technology;
  LibraryStore library{technology.techRegistry()};
  DesignStore design{technology.techRegistry(), library.libraryRegistry()};
  std::unique_ptr<DatabaseContext> context;
  LibraryCellMasterId buffer_master;
  LibraryCellMasterId sink_master;
  DesignNetId source_net;
  DesignNetId unrelated_net;
  DesignNetId power_net;
  DesignNetId ground_net;
  DesignBlockTermId clock_port;
  DesignInstanceId sink_one;
  DesignInstanceId sink_two;
  DesignInstanceId unrelated_instance;
  DesignInstanceId pg_seed;
  DesignInstanceTermId sink_one_clock;
  DesignInstanceTermId sink_two_clock;
  DesignInstanceTermId unrelated_data;
  DesignInstanceTermId pg_seed_power;
  DesignInstanceTermId pg_seed_ground;
};

TEST_F(NativeCtsEccdbAdapterTest, SelectedMuxKeepsUnselectedPhysicalLoadAndRejectsStaleTrace)
{
  eccdb::LibCell cell("ICG", nullptr);
  addClockGate(cell, "ALT");
  auto& netlist = design.netlistStorage();
  const auto inst = netlist.findInstance("u_top/u_clk/u_gate");
  netlist.connect(netlist.findInstanceTerm(inst, "ALT"), source_net);
  auto source = makeSource();
  ::icts::Design local;
  ::icts::ClockTraceClockTarget target{.clock_name = "CLK",
                                       .clock_net_name = "clk_src",
                                       .terminal_net_names = {"clk_src", "gated"},
                                       .propagation_steps = {{.clock_name = "CLK",
                                                              .inst_name = "u_top/u_clk/u_gate",
                                                              .input_pin_name = "CK",
                                                              .output_pin_name = "Q",
                                                              .input_net_name = "clk_src",
                                                              .output_net_name = "gated",
                                                              .kind = ::icts::ClockTracePropagationKind::kModeSelectedMux}}};
  ASSERT_TRUE(source->readTraceClockTargets(local, {target}));
  const auto* clock = local.findClock("CLK", "clk_src");
  ASSERT_NE(clock, nullptr);
  ASSERT_EQ(clock->get_propagation_arcs().size(), 1U);
  EXPECT_TRUE(clock->get_propagation_arcs().front().mode_selected_mux);
  EXPECT_TRUE(clock->get_propagation_arcs().front().inst->is_mux());
  ASSERT_EQ(clock->get_loads().size(), 2U);
  EXPECT_TRUE(clock->containsLoad(local.findPin("sink_one/CK")));
  EXPECT_TRUE(clock->containsLoad(local.findPin("sink_two/CK")));
  EXPECT_EQ(clock->get_clock_source_net()->get_loads().size(), 3U);

  target.terminal_net_names = {"gated"};
  ASSERT_TRUE(source->readTraceClockTargets(local, {target}));
  ASSERT_NE(local.findNet("clk_src"), nullptr);
  EXPECT_EQ(local.findNet("clk_src")->get_loads().size(), 1U);
  EXPECT_EQ(local.findPin("sink_one/CK"), nullptr);
  EXPECT_EQ(local.findPin("u_top/u_clk/u_gate/ALT"), nullptr);

  auto& step = target.propagation_steps.front();
  step.clock_name = "other";
  EXPECT_FALSE(source->readTraceClockTargets(local, {target}));
  EXPECT_EQ(local.findClock("CLK", "clk_src"), nullptr);
  EXPECT_EQ(local.findNet("clk_src"), nullptr);
  step.clock_name = "CLK";
  step.output_net_name = "clk_src";
  EXPECT_FALSE(source->readTraceClockTargets(local, {target}));
  EXPECT_EQ(local.findInst("u_top/u_clk/u_gate"), nullptr);
  step.output_net_name = "gated";
  target.terminal_net_names.clear();
  EXPECT_FALSE(source->readTraceClockTargets(local, {target}));
}

TEST_F(NativeCtsEccdbAdapterTest, TracesSdcPortAndMaterializesWithoutIdbDesign)
{
  ::icts::Wrapper wrapper;
  wrapper.init(makeSource());
  ASSERT_TRUE(wrapper.is_design_ready());

  const auto clock_data = makeClockData();
  const auto trace = wrapper.traceSdcClocks(::icts::SdcClockTraceInput{.clock_data = &clock_data, .max_fanout = 32U});
  ASSERT_TRUE(trace.ok()) << trace.message;
  ASSERT_EQ(trace.output.clock_targets.size(), 1U);
  EXPECT_EQ(trace.output.clock_targets.front().clock_name, "CLK");
  EXPECT_EQ(trace.output.clock_targets.front().clock_net_name, "clk_src");

  ::icts::Design cts_design;
  ASSERT_TRUE(wrapper.readTraceClockTargets(cts_design, trace.output.clock_targets));
  ASSERT_TRUE(cts_design.rebuildClockDAG());
  auto* clock = cts_design.findClock("CLK", "clk_src");
  ASSERT_NE(clock, nullptr);
  ASSERT_NE(clock->get_clock_source(), nullptr);
  ASSERT_NE(clock->get_clock_source_net(), nullptr);
  EXPECT_EQ(clock->get_clock_source()->get_name(), "clk");
  EXPECT_EQ(clock->get_clock_source_net()->get_name(), "clk_src");
  EXPECT_EQ(clock->get_loads().size(), 2U);
}

TEST_F(NativeCtsEccdbAdapterTest, ProtectsUnmodeledRoutingEvenAlongsideEditableTrunk)
{
  auto& nets = design.netlistStorage();
  auto& routes = design.routingStorage();
  ::icts::Wrapper wrapper;
  wrapper.init(makeSource());
  const auto trunk = nets.createSpecialNet(DesignNet{.name = "clk_src", .use = DesignSignalUse::kClock});
  ASSERT_TRUE(routes.createWire(DesignWire{.net = trunk}));
  EXPECT_FALSE(wrapper.isPreexistingRoutedNet("clk_src"));
  auto special = nets.net(trunk);
  special.flags |= DesignNetFlag::kUnmodeledRouting;
  nets.updateNet(trunk, special);
  EXPECT_TRUE(wrapper.isPreexistingRoutedNet("clk_src"));
  const auto data_trunk = nets.createSpecialNet(DesignNet{.name = "data_keep", .use = DesignSignalUse::kClock});
  ASSERT_TRUE(routes.createWire(DesignWire{.net = data_trunk}));
  ASSERT_TRUE(routes.createWire(DesignWire{.net = unrelated_net, .status = DesignWireStatus::kRouted}));
  ASSERT_TRUE(wrapper.hasSignalTrunk("data_keep"));
  EXPECT_FALSE(wrapper.isPreexistingRoutedNet("data_keep"));
  auto regular = nets.net(unrelated_net);
  regular.flags |= DesignNetFlag::kUnmodeledRouting;
  nets.updateNet(unrelated_net, regular);
  EXPECT_TRUE(wrapper.hasPreexistingRoutedInstConnection("unrelated"));
  EXPECT_TRUE(wrapper.hasPreexistingNetRouting("data_keep"));
  EXPECT_TRUE(wrapper.isPreexistingRoutedNet("data_keep"));
}

TEST_F(NativeCtsEccdbAdapterTest, MatchesPlacedPadPolygonsAndSkipsUnplacedPortGeometry)
{
  auto& nets = design.netlistStorage();
  nets.disconnect(sink_two_clock);
  const auto layer = technology.findLayer("M1");
  ASSERT_TRUE(layer);
  const auto term = nets.instanceTerm(sink_one_clock).master_term;
  const Polygon pad{{{0, 0}, {40, 0}, {40, 10}, {10, 10}, {10, 40}, {0, 40}}};
  ASSERT_TRUE(library.masterPortStorage().createMasterPort(term, {.layer_clauses = {{.layer = layer, .geometry = {.polygons = {pad}}}}}));
  DesignBlockPin port{.polygons = {{.layer = layer, .points = {{1, 1}, {6, 1}, {6, 6}, {1, 6}}}}};
  const auto check = [&](Point expected, bool overlap) {
    ::icts::Wrapper wrapper;
    wrapper.init(makeSource());
    const auto data = makeClockData();
    const auto trace = wrapper.traceSdcClocks(::icts::SdcClockTraceInput{.clock_data = &data, .max_fanout = 32U});
    ASSERT_TRUE(trace.ok()) << trace.message;
    ::icts::Design cts_design;
    ASSERT_TRUE(wrapper.readTraceClockTargets(cts_design, trace.output.clock_targets));
    const auto* clock = cts_design.findClock("CLK", "clk_src");
    ASSERT_NE(clock, nullptr);
    ASSERT_NE(clock->get_clock_source(), nullptr);
    EXPECT_EQ(clock->get_clock_source()->get_location(), (::icts::Point<int>{expected.x, expected.y}));
    EXPECT_EQ(clock->get_clock_source_net()->has_external_pad_terminal_overlap(), overlap);
  };
  const auto unplaced = nets.createBlockPin(clock_port, port);
  ASSERT_TRUE(unplaced);
  check({-1, -1}, false);
  port.flags = DesignBlockPinFlag::kExplicit | DesignBlockPinFlag::kHasPlacement;
  port.placement_status = DesignPlacementStatus::kFixed;
  port.origin = {520, 120};
  nets.updateBlockPin(unplaced, port);
  check(port.origin, false);
  port.origin = {500, 100};
  nets.updateBlockPin(unplaced, port);
  check(port.origin, true);
}

TEST_F(NativeCtsEccdbAdapterTest, MaterializesClockPortAndPolygonLeafAtIdbTimingAnchors)
{
  auto& netlist = design.netlistStorage();
  const auto m1 = technology.findLayer("M1");
  ASSERT_TRUE(m1);
  DesignBlockPin port{.flags = DesignBlockPinFlag::kExplicit | DesignBlockPinFlag::kHasPlacement,
                      .placement_status = DesignPlacementStatus::kFixed,
                      .origin = {100, 200},
                      .orientation = DesignOrientation::kW,
                      .rectangles = {{.layer = m1, .rectangle = {2, 4, 6, 8}}}};
  ASSERT_TRUE(netlist.createBlockPin(clock_port, port));
  port.origin = {800, 400};
  ASSERT_TRUE(netlist.createBlockPin(clock_port, port));
  const auto term = netlist.instanceTerm(sink_one_clock).master_term;
  const Polygon shape{{{0, 0}, {10, 0}, {10, 4}, {4, 4}, {4, 12}, {0, 12}}};
  ASSERT_TRUE(library.masterPortStorage().createMasterPort(term, {.layer_clauses = {{.layer = m1, .geometry = {.polygons = {shape}}}}}));

  ::icts::Wrapper wrapper;
  wrapper.init(makeSource());
  const auto clock_data = makeClockData();
  const auto trace = wrapper.traceSdcClocks(::icts::SdcClockTraceInput{.clock_data = &clock_data, .max_fanout = 32U});
  ASSERT_TRUE(trace.ok()) << trace.message;
  ::icts::Design cts_design;
  ASSERT_TRUE(wrapper.readTraceClockTargets(cts_design, trace.output.clock_targets));
  const auto* clock = cts_design.findClock("CLK", "clk_src");
  ASSERT_NE(clock, nullptr);
  ASSERT_NE(clock->get_clock_source(), nullptr);
  EXPECT_EQ(clock->get_clock_source()->get_location(), (::icts::Point<int>{100, 200}));
  const auto* leaf = cts_design.findPin("sink_one/CK");
  ASSERT_NE(leaf, nullptr);
  EXPECT_EQ(leaf->get_location(), (::icts::Point<int>{504, 104}));
}

TEST_F(NativeCtsEccdbAdapterTest, HonorsWildcardGateEnableAndExplicitCaseOverride)
{
  eccdb::LibCell gate("ICG", nullptr);
  addClockGate(gate, "EN");
  auto& netlist = design.netlistStorage();
  const auto ground = netlist.createSpecialNet({.name = "VSS", .use = DesignSignalUse::kGround});
  netlist.addSpecialNetWildcard(ground, "EN");

  auto source = makeSource({}, [&](const std::string& name) { return name == "ICG" ? &gate : nullptr; });
  auto data = makeClockData();
  const auto stopped = source->traceSdcClocks({.clock_data = &data});
  ASSERT_TRUE(stopped.ok()) << stopped.message;
  ASSERT_EQ(stopped.output.clock_targets.size(), 1);
  EXPECT_TRUE(stopped.output.clock_targets.front().propagation_steps.empty());

  data.case_analyses.push_back({.value = ::icts::SdcCaseValue::kOne,
      .objects = {{.kind = ::icts::SdcObjectKind::kPin, .name = "u_top/u_clk/u_gate/EN"}}});
  const auto enabled = source->traceSdcClocks({.clock_data = &data});
  ASSERT_TRUE(enabled.ok()) << enabled.message;
  ASSERT_EQ(enabled.output.clock_targets.size(), 1);
  EXPECT_EQ(enabled.output.clock_targets.front().propagation_steps.size(), 1);
}

TEST_F(NativeCtsEccdbAdapterTest, TracesIcgAndMaterializesGatedSinks)
{
  eccdb::LibCell gate("ICG", nullptr);
  addClockGate(gate);
  auto source = makeSource({}, [&](const std::string& name) { return name == "ICG" ? &gate : nullptr; });
  const auto data = makeClockData();
  const auto trace = source->traceSdcClocks({.clock_data = &data});
  ASSERT_TRUE(trace.ok()) << trace.message;
  ASSERT_EQ(trace.output.clock_targets.size(), 1);
  const auto& target = trace.output.clock_targets.front();
  EXPECT_EQ(target.terminal_net_names, (std::vector<std::string>{"clk_src", "gated"}));
  ASSERT_EQ(target.propagation_steps.size(), 1);
  EXPECT_EQ(target.propagation_steps.front().kind, ::icts::ClockTracePropagationKind::kClockGate);

  ::icts::Design materialized;
  ASSERT_TRUE(source->readTraceClockTargets(materialized, trace.output.clock_targets));
  ASSERT_TRUE(materialized.rebuildClockDAG());
  const auto* clock = materialized.findClock("CLK", "clk_src");
  ASSERT_NE(clock, nullptr);
  ASSERT_EQ(clock->get_propagation_arcs().size(), 1);
  EXPECT_EQ(clock->get_propagation_arcs().front().inst->get_name(), "u_top/u_clk/u_gate");
  EXPECT_EQ(clock->get_loads().size(), 3);
  ASSERT_EQ(clock->get_nets().size(), 1);
  EXPECT_EQ(clock->get_nets().front()->get_ignore_loads().size(), 1);

  auto stopped = data;
  stopped.case_analyses.push_back({.value = ::icts::SdcCaseValue::kZero,
      .objects = {{.kind = ::icts::SdcObjectKind::kPin, .name = "u_top/u_clk/u_gate/CK"}}});
  const auto stopped_trace = source->traceSdcClocks({.clock_data = &stopped});
  ASSERT_TRUE(stopped_trace.ok());
  ASSERT_EQ(stopped_trace.output.clock_targets.size(), 1);
  EXPECT_TRUE(stopped_trace.output.clock_targets.front().propagation_steps.empty());

  auto generated = data;
  generated.clocks.push_back({.kind = ::icts::SdcClockDecl::Kind::kGenerated, .clock_name = "GATED",
      .targets = {{.kind = ::icts::SdcObjectKind::kPin, .name = "u_top/u_clk/u_gate/Q"}},
      .master_clock_name = "CLK"});
  const auto boundary = source->traceSdcClocks({.clock_data = &generated});
  ASSERT_TRUE(boundary.ok());
  ASSERT_EQ(boundary.output.clock_targets.size(), 2);
  EXPECT_TRUE(boundary.output.clock_targets[0].propagation_steps.empty());
  EXPECT_EQ(boundary.output.clock_targets[1].clock_net_name, "gated");

}

TEST_F(NativeCtsEccdbAdapterTest, TimingGraphKeepsHierarchicalNameAndSkipsDisconnectedAndSupplyArcs)
{
  eccdb::LibLibrary liberty("test");
  liberty.set_time_unit(eccdb::TimeUnit::kNS);
  liberty.set_cap_unit(eccdb::CapacitiveUnit::kPF);
  eccdb::LibCell buffer("BUF_X1", &liberty);
  for (const auto* input : {"A", "P_SUPPLY", "G_RETURN"}) {
    auto arc = std::make_unique<eccdb::LibArc>();
    arc->set_src_port(input);
    arc->set_snk_port("Y");
    arc->set_timing_type("combinational");
    arc->set_owner_cell(&buffer);
    buffer.addLibertyArc(std::move(arc));
  }
  auto add_port = [&](const char* name, const char* direction) {
    auto port = std::make_unique<eccdb::LibPort>(name);
    port->set_port_type(direction);
    port->set_port_cap(0.001);
    port->set_ower_cell(&buffer);
    buffer.addLibertyPort(std::move(port));
  };
  add_port("A", "input");
  add_port("Y", "output");
  add_port("P_SUPPLY", "inout");
  add_port("G_RETURN", "inout");

  auto& netlist = design.netlistStorage();
  netlist.disconnect(sink_one_clock);
  netlist.disconnect(sink_two_clock);
  const auto inst = InstanceService(*context).create({.name = "u_core/u_alu/u_buffer", .master = buffer_master,
                                                      .placement_status = DesignPlacementStatus::kPlaced});
  netlist.connect(netlist.findInstanceTerm(inst, "A"), source_net);
  netlist.connect(netlist.findInstanceTerm(inst, "P_SUPPLY"), power_net);
  netlist.connect(netlist.findInstanceTerm(inst, "G_RETURN"), ground_net);
  auto source = std::make_shared<adapter::icts::CtsEccdbAdapter>(
      *context, [&](const std::string& name) { return name == "BUF_X1" ? &buffer : nullptr; }, "", std::vector<eccdb::LibLibrary*>{}, "M1");
  // Other singleton nets still contribute a timing node on the live path.
  netlist.disconnect(unrelated_data);
  netlist.connect(netlist.findInstanceTerm(inst, "Y"), unrelated_net);
  const auto regular_supply = netlist.createNet(DesignNet{.name = "vdd_regular", .use = DesignSignalUse::kPower});
  netlist.connect(netlist.findInstanceTerm(inst, "P_SUPPLY"), regular_supply);
  ::icts::Wrapper wrapper;
  wrapper.init(source);
  const auto graph = wrapper.collectTimingGraph();
  ASSERT_EQ(graph.status, ::icts::WrapperTimingGraphStatus::kComplete) << graph.diagnostic;
  const auto node = std::ranges::find(graph.nodes, "u_core/u_alu/u_buffer/A", &::icts::WrapperTimingNode::pin_name);
  ASSERT_NE(node, graph.nodes.end());
  EXPECT_EQ(node->inst_name, "u_core/u_alu/u_buffer");
  EXPECT_EQ(graph.unsupported_arc_count, 0U);
  ASSERT_EQ(graph.arcs.size(), 1U);
  EXPECT_EQ(graph.arcs.front().input_port, "A");
  EXPECT_EQ(graph.arcs.front().output_port, "Y");
  ASSERT_EQ(graph.nets.size(), 1U);

  const ::icts::CtsTimingPin* live_pin = nullptr;
  const ::icts::CtsTimingNet* live_net = nullptr;
  std::vector<std::string> streamed;
  const auto live = wrapper.collectTimingGraph([&](const ::icts::WrapperTimingGraph& batch) {
    for (const auto& pin : batch.nodes) {
      streamed.push_back(::icts::Wrapper::timingPinName(pin.source_pin));
      if (pin.pin_name == node->pin_name) {
        live_pin = pin.source_pin;
      }
    }
    for (const auto& net : batch.nets) {
      live_net = net.source_net;
      EXPECT_EQ(net.wire_cap_pf, graph.nets.front().wire_cap_pf);
      EXPECT_EQ(net.wire_resistance_ohm, graph.nets.front().wire_resistance_ohm);
      EXPECT_EQ(net.source_driver, batch.snapshot->findPin(net.driver_pin));
      EXPECT_EQ(net.source_loads.size(), 1U);
      if (!net.source_loads.empty()) {
        EXPECT_EQ(net.source_loads.front(), live_pin);
      }
    }
    return true;
  });
  ASSERT_TRUE(live.complete()) << live.diagnostic;
  ASSERT_NE(live.snapshot, nullptr);
  ASSERT_NE(live_pin, nullptr);
  ASSERT_NE(live_net, nullptr);
  EXPECT_EQ(live.snapshot->findPin(node->pin_name), live_pin);
  EXPECT_EQ(live.snapshot->findNet("clk_src"), live_net);
  EXPECT_TRUE(std::ranges::equal(streamed, graph.nodes, {}, std::identity{}, &::icts::WrapperTimingNode::pin_name));

  // A second import must not replace the first context's identity table.
  netlist.disconnect(netlist.findInstanceTerm(inst, "A"));
  const auto next = wrapper.collectTimingGraph([](const auto&) { return true; });
  ASSERT_TRUE(next.complete()) << next.diagnostic;
  ASSERT_NE(next.snapshot, nullptr);
  EXPECT_NE(next.snapshot, live.snapshot);
  EXPECT_EQ(next.snapshot->findNet("clk_src")->pins.size(), 1U);
  EXPECT_EQ(live_net->pins.size(), 2U);
  EXPECT_EQ(::icts::Wrapper::timingPinInstance(live_pin), "u_core/u_alu/u_buffer");
  EXPECT_EQ(::icts::Wrapper::timingNetName(live_net), "clk_src");
  EXPECT_FALSE(wrapper.collectTimingGraph([](const auto&) { return false; }).complete());
}

TEST_F(NativeCtsEccdbAdapterTest, MixedSupplyNetKeepsOnlySignalEndpointsWithAValidDriver)
{
  auto& store = design.netlistStorage();
  store.disconnect(pg_seed_power, power_net);
  store.connect(pg_seed_power, unrelated_net);
  const auto source = makeSource();
  std::string reason;
  auto snapshot = source->timingSnapshot(reason);
  ASSERT_NE(snapshot, nullptr) << reason;
  EXPECT_EQ(snapshot->findNet("data_keep"), nullptr);

  const auto port = store.createBlockTerm({.name = "data_in", .direction = DesignBlockTermDirection::kInput});
  store.connect(port, unrelated_net);
  snapshot = source->timingSnapshot(reason);
  ASSERT_NE(snapshot, nullptr) << reason;
  const auto* net = snapshot->findNet("data_keep");
  ASSERT_NE(net, nullptr);
  EXPECT_EQ(net->driver, snapshot->findPin("data_in"));
  ASSERT_EQ(net->pins.size(), 2U);
  EXPECT_EQ(net->pins.back(), snapshot->findPin("unrelated/D"));
  ASSERT_NE(snapshot->findPin("pg_seed/P_SUPPLY"), nullptr);
  EXPECT_FALSE(snapshot->findPin("pg_seed/P_SUPPLY")->connected);

  store.disconnect(port);
  store.connect(store.findInstanceTerm(pg_seed, "Y"), unrelated_net);
  snapshot = source->timingSnapshot(reason);
  ASSERT_NE(snapshot, nullptr) << reason;
  net = snapshot->findNet("data_keep");
  ASSERT_NE(net, nullptr);
  EXPECT_EQ(net->driver, snapshot->findPin("pg_seed/Y"));
  EXPECT_EQ(net->pins.size(), 2U);
}

TEST_F(NativeCtsEccdbAdapterTest, TimingDriverRanksAndConnectionGuards)
{
  auto& store = design.netlistStorage();
  auto source = makeSource();
  ::icts::Wrapper wrapper;
  EXPECT_FALSE(wrapper.isPreexistingRoutedNet("clk_src"));
  EXPECT_TRUE(wrapper.hasPreexistingRoutedInstConnection("sink_one"));
  EXPECT_TRUE(wrapper.hasNonPgSpecialNetConnection("sink_one"));
  DatabaseContext detached(design);
  wrapper.init(std::make_shared<adapter::icts::CtsEccdbAdapter>(detached));
  EXPECT_TRUE(wrapper.isPreexistingRoutedNet("clk_src"));
  EXPECT_TRUE(wrapper.hasPreexistingRoutedInstConnection("sink_one"));
  EXPECT_TRUE(wrapper.hasNonPgSpecialNetConnection("sink_one"));
  wrapper.init(source);
  EXPECT_FALSE(wrapper.hasPreexistingRoutedInstConnection("new_buffer"));
  EXPECT_TRUE(wrapper.hasPreexistingRoutedInstConnection(""));
  EXPECT_TRUE(wrapper.hasNonPgSpecialNetConnection(""));
  EXPECT_TRUE(wrapper.hasPreexistingNetRouting("unknown"));
  EXPECT_FALSE(wrapper.isPreexistingRoutedNet("unknown"));
  EXPECT_FALSE(wrapper.hasSignalTrunk("clk_src"));
  EXPECT_TRUE(wrapper.hasPreexistingClockEditName("pg_seed", "unknown"));
  EXPECT_TRUE(wrapper.hasPreexistingClockEditName("unknown", "supply_alpha"));
  EXPECT_EQ(wrapper.countClockNetDrivers("clk_src"), 1U);
  EXPECT_EQ(wrapper.countClockNetDrivers("data_keep"), 0U);
  const auto in = source->clockInputConnections("sink_one", "CK");
  ASSERT_TRUE(in);
  EXPECT_TRUE(in->driver.top_level);
  EXPECT_EQ(in->driver.driver_port, "clk");
  ASSERT_EQ(in->other_loads.size(), 1U);
  EXPECT_EQ(in->other_loads.front().master, "DFF_X1");
  const auto check_reads = [&] {
    EXPECT_EQ(source->countClockNetDrivers("clk_src"), 1U);
    EXPECT_TRUE(source->clockInputConnections("sink_one", "CK"));
    EXPECT_TRUE(source->clockNetPinNames("clk_src"));
    EXPECT_TRUE(source->clockInstanceConnections("sink_one"));
    EXPECT_FALSE(source->isPreexistingRoutedNet("clk_src"));
    EXPECT_TRUE(source->hasPreexistingClockEditName("pg_seed", "unknown"));
  };
  {
    const auto freeze = context->freezeReads();
    check_reads();
  }
  {
    const auto write = context->writeGuard();
    check_reads();
  }
  const auto driver = [&](const std::string& net) -> std::string {
    std::string reason;
    const auto data = source->timingSnapshot(reason);
    if (!data || !data->findNet(net) || !data->findNet(net)->driver) {
      ADD_FAILURE() << reason;
      return {};
    }
    return std::string(data->findNet(net)->driver->name);
  };
  EXPECT_EQ(driver("data_keep"), "unrelated/D");
  const auto add_port = [&](const char* name, DesignBlockTermDirection direction) {
    const auto id = store.createBlockTerm(DesignBlockTerm{.name = name, .direction = direction});
    store.connect(id, unrelated_net);
  };
  add_port("alias", DesignBlockTermDirection::kOutput);
  EXPECT_EQ(driver("data_keep"), "alias");
  add_port("bidirectional", DesignBlockTermDirection::kInOut);
  EXPECT_EQ(driver("data_keep"), "bidirectional");
  add_port("primary", DesignBlockTermDirection::kInput);
  EXPECT_EQ(driver("data_keep"), "primary");
  store.connect(store.findInstanceTerm(pg_seed, "Y"), unrelated_net);
  EXPECT_EQ(driver("data_keep"), "pg_seed/Y");
  EXPECT_EQ(wrapper.countClockNetDrivers("data_keep"), 2U);
  EXPECT_FALSE(source->clockInputConnections("unrelated", "D"));
  const auto trunk = store.createSpecialNet(DesignNet{.name = "clk_src", .use = DesignSignalUse::kClock});
  auto& routing = design.routingStorage();
  ASSERT_TRUE(routing.createWire(DesignWire{.net = trunk}));
  ASSERT_TRUE(routing.createWire(DesignWire{.net = source_net}));
  EXPECT_TRUE(wrapper.hasSignalTrunk("clk_src"));
  EXPECT_TRUE(wrapper.hasPreexistingNetRouting("clk_src"));
  EXPECT_FALSE(wrapper.isPreexistingRoutedNet("clk_src"));
  EXPECT_TRUE(wrapper.hasNonPgSpecialNetConnection("sink_one"));
  EXPECT_TRUE(wrapper.hasPreexistingRoutedInstConnection("sink_two"));
  ASSERT_TRUE(routing.createWire(DesignWire{.net = source_net, .status = DesignWireStatus::kFixed}));
  EXPECT_TRUE(wrapper.isPreexistingRoutedNet("clk_src"));
}

TEST_F(NativeCtsEccdbAdapterTest, ClockConnectionGuardsRejectIncompleteReverseMembership)
{
  const auto source = makeSource();
  ::icts::Wrapper wrapper;
  wrapper.init(source);
  EXPECT_TRUE(source->clockInstanceConnections("pg_seed"));
  EXPECT_FALSE(wrapper.hasPreexistingRoutedInstConnection("pg_seed"));
  // Simulate a damaged reverse index inside this disposable fixture. A
  // missing index must not make an existing instance look newly inserted.
  auto& registry = design.designRegistry().registry();
  ASSERT_EQ(registry.remove<DesignNetInstanceTerms>(power_net.entity()), 1U);
  EXPECT_FALSE(source->clockInstanceConnections("pg_seed"));
  EXPECT_TRUE(wrapper.hasPreexistingRoutedInstConnection("pg_seed"));
  EXPECT_TRUE(wrapper.hasNonPgSpecialNetConnection("pg_seed"));
}

TEST_F(NativeCtsEccdbAdapterTest, ClockConnectionCaptureKeepsEffectiveWildcardPowerBindings)
{
  auto& store = design.netlistStorage();
  auto& routes = design.routingStorage();
  for (const auto& [id, use] : {std::pair{power_net, DesignSignalUse::kPower}, std::pair{ground_net, DesignSignalUse::kGround}}) {
    auto data = store.net(id);
    data.use = use;
    store.updateNet(id, data);
  }
  store.disconnect(pg_seed_power, power_net);
  store.addSpecialNetWildcard(power_net, "P_SUPPLY");
  store.connect(store.findInstanceTerm(pg_seed, "A"), source_net);
  store.connect(store.findInstanceTerm(pg_seed, "Y"), unrelated_net);
  const auto stronger = library.cellMasterStorage().createCellMaster(
      {.name = "BUF_X2", .type = LibraryCellMasterType::kCore, .width = 200, .height = 100});
  for (const auto id : library.cellMasterStorage().cellMaster(buffer_master).terms) {
    const auto& port = library.masterTermStorage().masterTerm(id);
    static_cast<void>(library.masterTermStorage().createMasterTerm(
        stronger, {.name = port.name, .direction = port.direction, .use = port.use}));
  }
  ::icts::Wrapper wrapper;
  wrapper.init(makeSource());
  ::icts::PreexistingInstEdit edit{.inst_name = "pg_seed", .original_master = "BUF_X1", .new_master = "BUF_X2",
                                 .original_location = {100, 100}, .new_location = {100, 100},
                                 .original_orientation = wrapper.queryInstOrientation("pg_seed")};
  ASSERT_TRUE(wrapper.captureClockResizePinBindings(edit));
  const auto saved = edit.resize_pin_bindings;
  ASSERT_EQ(saved.size(), 4U);
  EXPECT_EQ(saved.at("P_SUPPLY").special_net, "supply_alpha");
  EXPECT_EQ(saved.at("G_RETURN").special_net, "return_beta");
  EXPECT_EQ(saved.at("A").net, "clk_src");
  EXPECT_EQ(saved.at("Y").net, "data_keep");
  EXPECT_FALSE(store.instanceTerm(pg_seed_power).special_net);
  edit.original_location = {105, 100};
  EXPECT_FALSE(wrapper.captureClockResizePinBindings(edit));
  EXPECT_EQ(edit.resize_pin_bindings, saved);
  edit.original_location = {100, 100};
  const auto wire = routes.createWire(DesignWire{.net = source_net});
  EXPECT_FALSE(wrapper.captureClockResizePinBindings(edit));
  EXPECT_EQ(edit.resize_pin_bindings, saved);
  ASSERT_TRUE(routes.destroyWire(wire));
  ASSERT_TRUE(wrapper.captureClockResizePinBindings(edit));
  const auto supply_wire = routes.createWire(DesignWire{.net = power_net});
  ASSERT_TRUE(supply_wire);
  EXPECT_FALSE(wrapper.captureClockResizePinBindings(edit));
  EXPECT_EQ(edit.resize_pin_bindings, saved);
  ASSERT_TRUE(routes.destroyWire(supply_wire));
  ASSERT_TRUE(wrapper.captureClockResizePinBindings(edit));

  // A wildcard PG connection with unmodeled routing must retain the same
  // access checks even though no explicit wire or net shape was decoded.
  auto supply = store.net(power_net);
  supply.flags |= DesignNetFlag::kUnmodeledRouting;
  store.updateNet(power_net, supply);
  ASSERT_TRUE(routes.wireIds(power_net).empty());
  ASSERT_TRUE(routes.netShapes(power_net).empty());
  EXPECT_FALSE(wrapper.captureClockResizePinBindings(edit));
  EXPECT_EQ(edit.resize_pin_bindings, saved);
  EXPECT_FALSE(store.instanceTerm(pg_seed_power).special_net);
}

TEST_F(NativeCtsEccdbAdapterTest, TimingGraphRejectsAmbiguousHierarchicalAliases)
{
  auto& store = design.netlistStorage();
  const auto alias = store.createBlockTerm(DesignBlockTerm{.name = "sink_one/CK", .direction = DesignBlockTermDirection::kInput});
  store.connect(alias, unrelated_net);
  const auto source = makeSource();
  EXPECT_FALSE(source->clockNetPinNames("data_keep"));
  EXPECT_FALSE(source->clockNetPinNames("clk_src"));
  store.disconnect(alias);
  store.connect(alias, source_net);
  EXPECT_FALSE(source->clockNetPinNames("clk_src"));
  ::icts::Wrapper wrapper;
  wrapper.init(source);
  const auto result = wrapper.collectTimingGraph();
  EXPECT_EQ(result.status, ::icts::WrapperTimingGraphStatus::kConnectivityInvalid);
  EXPECT_NE(result.diagnostic.find("sink_one/CK"), std::string::npos);
}

TEST_F(NativeCtsEccdbAdapterTest, ReportsRotatedLogicGeometry)
{
  auto source = makeSource();
  auto instances = InstanceService(*context);
  for (const auto orientation : {DesignOrientation::kE, DesignOrientation::kW, DesignOrientation::kFE, DesignOrientation::kFW}) {
    instances.place(sink_one, {500, 100}, orientation, DesignPlacementStatus::kPlaced);
    const auto geometry = source->queryInstGeometry("sink_one");
    ASSERT_TRUE(geometry);
    EXPECT_EQ(geometry->width_dbu, 100);
    EXPECT_EQ(geometry->height_dbu, 200);
    instances.place(unrelated_instance, {900, 100}, orientation, DesignPlacementStatus::kPlaced);
    const auto cells = source->collectLogicCellGeometries();
    const auto found = std::ranges::find(cells, "unrelated", &::icts::WrapperCellGeometry::name);
    ASSERT_NE(found, cells.end());
    EXPECT_EQ(found->width_dbu, 100);
    EXPECT_EQ(found->height_dbu, 200);
  }
}

TEST_F(NativeCtsEccdbAdapterTest, LogicBackgroundFollowsClockConnectivityAndMasterTerms)
{
  auto instances = InstanceService(*context);
  auto& netlist = design.netlistStorage();
  const auto add = [&](const char* name, LibraryCellMasterId master, DesignInstanceSource source) {
    return instances.create({.name = name, .master = master, .placement_status = DesignPlacementStatus::kPlaced, .source = source});
  };
  add("physical", buffer_master, DesignInstanceSource::kDist);
  add("data_buffer", buffer_master, DesignInstanceSource::kTiming);
  const auto clk = add("clock_buffer", buffer_master, DesignInstanceSource::kTiming);
  netlist.connect(netlist.findInstanceTerm(clk, "A"), source_net);

  const auto pg = library.cellMasterStorage().createCellMaster({.name = "PG", .type = LibraryCellMasterType::kCore, .width = 10, .height = 10});
  static_cast<void>(library.masterTermStorage().createMasterTerm(
      pg, {.name = "SUPPLY", .direction = LibraryMasterTermDirection::kInOut, .use = LibraryMasterTermUse::kPower}));
  add("pg_only", pg, DesignInstanceSource::kNetlist);
  const auto macro = library.cellMasterStorage().createCellMaster({.name = "MACRO", .type = LibraryCellMasterType::kBlock, .width = 10, .height = 10});
  static_cast<void>(library.masterTermStorage().createMasterTerm(macro, {.name = "D", .direction = LibraryMasterTermDirection::kInput}));
  add("logic_macro", macro, DesignInstanceSource::kUser);

  const auto cells = makeSource()->collectLogicCellGeometries();
  const auto visible = [&](const char* name) { return std::ranges::find(cells, name, &::icts::WrapperCellGeometry::name) != cells.end(); };
  EXPECT_TRUE(visible("unrelated"));
  EXPECT_TRUE(visible("data_buffer"));
  EXPECT_TRUE(visible("logic_macro"));
  EXPECT_FALSE(visible("physical"));
  EXPECT_FALSE(visible("clock_buffer"));
  EXPECT_FALSE(visible("sink_one"));
  EXPECT_FALSE(visible("pg_only"));
}

TEST_F(NativeCtsEccdbAdapterTest, NamedSignalRoutingAnchorOverridesNumericCtsLayer)
{
  // The CTS model layer need not identify the lowest signal metal.  In a
  // technology with local interconnect, treating it as the named platform
  // anchor changes the signal RC model even though all layers are valid.
  static_cast<void>(technology.createRoutingLayer(TechLayerInfo{.name = "M3"},
                                                  TechRoutingLayer{.direction = TechRoutingDirection::kHorizontal,
                                                                   .width = 100,
                                                                   .resistance = 1.0,
                                                                   .capacitance = 0.001,
                                                                   .edge_capacitance = 0.0001}));
  static_cast<void>(technology.createRoutingLayer(TechLayerInfo{.name = "M4"},
                                                  TechRoutingLayer{.direction = TechRoutingDirection::kVertical,
                                                                   .width = 100,
                                                                   .resistance = 1.0,
                                                                   .capacitance = 0.001,
                                                                   .edge_capacitance = 0.0001}));
  const auto source = makeSource();
  const auto authority = source->signalRoutingAuthority("M1", 4U);
  ASSERT_TRUE(authority.complete()) << authority.diagnostic;
  EXPECT_EQ(authority.anchor_name, "M1");
  EXPECT_EQ(authority.horizontal->name, "M1");
  EXPECT_EQ(authority.vertical->name, "M2");

  EXPECT_EQ(authority.anchor_id, 0);
  EXPECT_EQ(authority.horizontal->id, 0);
  EXPECT_EQ(authority.vertical->id, 1);
  EXPECT_EQ(authority.vertical->order, 2U);
  EXPECT_EQ(source->signalRoutingAuthority({}).status, ::icts::WrapperSignalRoutingStatus::kAnchorUnavailable);
  const auto cut = source->signalRoutingAuthority("VIA0", 1U);
  EXPECT_EQ(cut.status, ::icts::WrapperSignalRoutingStatus::kAnchorNotRouting);
  const auto invalid = source->signalRoutingAuthority("missing-metal", 1U);
  EXPECT_FALSE(invalid.complete());
  EXPECT_EQ(invalid.status, ::icts::WrapperSignalRoutingStatus::kAnchorUnavailable);
}

TEST_F(NativeCtsEccdbAdapterTest, NumericRoutingAnchorUsesStackSequenceIncludingCuts)
{
  // The third interconnect layer is M2 when the cut between M1 and M2 is included.
  static_cast<void>(technology.createCutLayer(TechLayerInfo{.name = "VIA1"}, TechCutLayer{.width = 90}));
  static_cast<void>(technology.createRoutingLayer(TechLayerInfo{.name = "M3"},
                                                  TechRoutingLayer{.direction = TechRoutingDirection::kHorizontal,
                                                                   .width = 100,
                                                                   .resistance = 1.0,
                                                                   .capacitance = 0.001,
                                                                   .edge_capacitance = 0.0001}));
  static_cast<void>(technology.createRoutingLayer(TechLayerInfo{.name = "M4"},
                                                  TechRoutingLayer{.direction = TechRoutingDirection::kVertical,
                                                                   .width = 100,
                                                                   .resistance = 1.0,
                                                                   .capacitance = 0.001,
                                                                   .edge_capacitance = 0.0001}));

  const auto authority = makeSource()->signalRoutingAuthority({}, 3U);
  ASSERT_TRUE(authority.complete()) << authority.diagnostic;
  EXPECT_EQ(authority.anchor_name, "M2");
  EXPECT_EQ(authority.anchor_order, 2U);
  EXPECT_EQ(authority.horizontal->name, "M3");
  EXPECT_EQ(authority.vertical->name, "M2");
}

TEST_F(NativeCtsEccdbAdapterTest, TracesOverlappingSdcReferencesOnceWithoutManufacturingSeparateClocks)
{
  auto& nets = design.netlistStorage();
  const auto extra_clock_net = nets.createNet(DesignNet{.name = "clk_aux", .use = DesignSignalUse::kClock});
  nets.disconnect(sink_two_clock);
  nets.connect(sink_two_clock, extra_clock_net);
  ::icts::Wrapper wrapper;
  wrapper.init(makeSource());

  auto data = makeClockData();
  auto& targets = data.clocks.front().targets;
  targets = {
      {.kind = ::icts::SdcObjectKind::kNet, .name = "clk_src"},
      {.kind = ::icts::SdcObjectKind::kPort, .name = "clk"},
      {.kind = ::icts::SdcObjectKind::kNet, .name = "clk_src"},
  };
  const auto one = wrapper.traceSdcClocks({.clock_data = &data, .max_fanout = 32U});
  ASSERT_TRUE(one.ok()) << one.message;
  ASSERT_EQ(one.output.clock_targets.size(), 1U);
  EXPECT_EQ(one.output.clock_targets.front().clock_name, "CLK");
  EXPECT_EQ(one.output.clock_targets.front().clock_net_name, "clk_src");
  ASSERT_EQ(one.summary.records.size(), 1U);
  EXPECT_EQ(one.summary.records.front().status, "accepted");
  ASSERT_EQ(one.summary.unowned_clock_like_records.size(), 1U);
  EXPECT_EQ(one.summary.unowned_clock_like_records.front().net_name, "clk_aux");

  // The mainline resolver keeps both diagnostic records but cannot publish
  // one unique ownership root for a declaration with two physical seeds.
  targets.push_back({.kind = ::icts::SdcObjectKind::kNet, .name = "clk_aux"});
  const auto both = wrapper.traceSdcClocks({.clock_data = &data, .max_fanout = 32U});
  ASSERT_TRUE(both.ok()) << both.message;
  EXPECT_TRUE(both.output.clock_targets.empty());
  EXPECT_TRUE(both.summary.unowned_clock_like_records.empty());
  ASSERT_EQ(both.summary.records.size(), 2U);
  EXPECT_EQ(both.summary.records[0].net_name, "clk_aux");
  EXPECT_EQ(both.summary.records[0].status, "accepted");
  EXPECT_EQ(both.summary.records[1].net_name, "clk_src");
  EXPECT_EQ(both.summary.records[1].status, "accepted");
}

TEST_F(NativeCtsEccdbAdapterTest, PublishesClockNetsInDagOrderWithoutReorderingBuffers)
{
  ::icts::Wrapper wrapper;
  wrapper.init(makeSource());
  ::icts::Design local;
  auto* clock = makeBufferedClockTree(wrapper, local, "icg_1_buf");
  ASSERT_NE(clock, nullptr);
  auto* first = local.findNet("clk_icg_1_buf");
  ASSERT_NE(first, nullptr);
  ASSERT_EQ(appendClockBuffer(local, clock, first, "icg_10_buf"), clock);
  auto* second = local.findNet("clk_icg_10_buf");
  ASSERT_NE(second, nullptr);
  for (auto* net : {first, second}) {
    auto* output = net->get_driver();
    auto* input = output->get_inst()->get_pins().front();
    ASSERT_TRUE(clock->addPropagationArc({.inst = output->get_inst(), .input_pin = input, .output_pin = output}).ok());
  }
  ASSERT_TRUE(local.rebuildClockDAG());
  const auto expected = local.get_clock_dag().reachableNets(clock);
  ASSERT_EQ(expected, (std::vector<::icts::Net*>{second, first, clock->get_clock_source_net()}));

  const auto result = wrapper.writeClocksDetailed(local, {clock});
  ASSERT_TRUE(result.success) << result.reason;
  ASSERT_EQ(result.inserted_inst_count, 2U);
  ASSERT_EQ(result.inserted_net_count, 2U);
  const auto& graph = design.netlistStorage();
  // Native component views return newest first. Reverse as in DEF export.
  auto nets = graph.regularNets();
  std::ranges::reverse(nets);
  ASSERT_GE(nets.size(), 2U);
  EXPECT_EQ(graph.net(nets[nets.size() - 2]).name, second->get_name());
  EXPECT_EQ(graph.net(nets.back()).name, first->get_name());
  auto instances = graph.instances();
  std::ranges::reverse(instances);
  ASSERT_GE(instances.size(), 2U);
  EXPECT_EQ(graph.instance(instances[instances.size() - 2]).name, "icg_1_buf");
  EXPECT_EQ(graph.instance(instances.back()).name, "icg_10_buf");
  EXPECT_EQ(graph.instanceTerm(sink_one_clock).net, graph.findRegularNet(second->get_name()));
  EXPECT_EQ(graph.instanceTerm(sink_two_clock).net, graph.findRegularNet(second->get_name()));
}

TEST_F(NativeCtsEccdbAdapterTest, WritesBufferTreeThroughServicesAndPreservesFanout)
{
  ::icts::Wrapper wrapper;
  wrapper.init(makeSource());
  const auto clock_data = makeClockData();
  const auto trace = wrapper.traceSdcClocks(::icts::SdcClockTraceInput{.clock_data = &clock_data, .max_fanout = 32U});
  ASSERT_TRUE(trace.ok()) << trace.message;

  ::icts::Design cts_design;
  ASSERT_TRUE(wrapper.readTraceClockTargets(cts_design, trace.output.clock_targets));
  auto* clock = cts_design.findClock("CLK", "clk_src");
  ASSERT_NE(clock, nullptr);
  auto* source = clock->get_clock_source_net();
  ASSERT_NE(source, nullptr);
  const auto original_loads = source->get_loads();
  ASSERT_EQ(original_loads.size(), 2U);

  auto* buffer = cts_design.makeInst("cts_buf_0");
  ASSERT_NE(buffer, nullptr);
  buffer->set_cell_master("BUF_X1");
  buffer->set_type(::icts::InstType::kBuffer);
  buffer->set_location(::icts::Point<int>{300, 100});
  auto* buffer_input = cts_design.makePin("A");
  auto* buffer_output = cts_design.makePin("Y");
  ASSERT_NE(buffer_input, nullptr);
  ASSERT_NE(buffer_output, nullptr);
  buffer_input->set_inst(buffer);
  buffer_input->set_type(::icts::PinType::kIn);
  buffer_input->set_location(::icts::Point<int>{300, 100});
  buffer_output->set_inst(buffer);
  buffer_output->set_type(::icts::PinType::kOut);
  buffer_output->set_location(::icts::Point<int>{400, 100});
  ASSERT_TRUE(cts_design.indexPin(buffer_input));
  ASSERT_TRUE(cts_design.indexPin(buffer_output));
  buffer->add_pin(buffer_input);
  buffer->add_pin(buffer_output);

  source->set_loads({buffer_input});
  buffer_input->set_net(source);
  auto* buffered_net = cts_design.makeNet("clk_buf_0");
  ASSERT_NE(buffered_net, nullptr);
  buffered_net->set_driver(buffer_output);
  buffered_net->set_loads(original_loads);
  buffer_output->set_net(buffered_net);
  for (auto* load : original_loads) {
    ASSERT_NE(load, nullptr);
    load->set_net(buffered_net);
  }
  clock->set_loads(original_loads);
  clock->add_net(buffered_net);

  const auto summary = wrapper.writeClocksDetailed(cts_design, {clock});
  ASSERT_TRUE(summary.success) << summary.reason;
  EXPECT_EQ(summary.inserted_inst_count, 1U);
  EXPECT_EQ(summary.inserted_net_count, 1U);

  auto& netlist = design.netlistStorage();
  const auto buffer_id = netlist.findInstance("cts_buf_0");
  const auto buffered_net_id = netlist.findRegularNet("clk_buf_0");
  ASSERT_TRUE(buffer_id);
  ASSERT_TRUE(buffered_net_id);
  EXPECT_EQ(netlist.instance(buffer_id).source, DesignInstanceSource::kTiming);
  EXPECT_EQ(netlist.instance(buffer_id).origin, (Point{300, 100}));
  EXPECT_EQ(netlist.net(buffered_net_id).source, DesignNetSource::kTiming);
  EXPECT_EQ(netlist.net(buffered_net_id).use, DesignSignalUse::kClock);
  EXPECT_EQ(netlist.net(source_net).use, DesignSignalUse::kClock);

  const auto buffer_input_term = netlist.findInstanceTerm(buffer_id, "A");
  const auto buffer_output_term = netlist.findInstanceTerm(buffer_id, "Y");
  const auto buffer_power_term = netlist.findInstanceTerm(buffer_id, "P_SUPPLY");
  const auto buffer_ground_term = netlist.findInstanceTerm(buffer_id, "G_RETURN");
  ASSERT_TRUE(buffer_input_term);
  ASSERT_TRUE(buffer_output_term);
  ASSERT_TRUE(buffer_power_term);
  ASSERT_TRUE(buffer_ground_term);
  EXPECT_EQ(netlist.blockTerm(clock_port).net, source_net);
  EXPECT_EQ(netlist.instanceTerm(buffer_input_term).net, source_net);
  EXPECT_EQ(netlist.instanceTerm(buffer_output_term).net, buffered_net_id);
  EXPECT_EQ(netlist.instanceTerm(buffer_power_term).special_net, power_net);
  EXPECT_EQ(netlist.instanceTerm(buffer_ground_term).special_net, ground_net);
  EXPECT_EQ(netlist.instanceTerm(sink_one_clock).net, buffered_net_id);
  EXPECT_EQ(netlist.instanceTerm(sink_two_clock).net, buffered_net_id);
  EXPECT_EQ(netlist.instanceTerm(unrelated_data).net, unrelated_net);
  EXPECT_TRUE(containsId(netlist.blockTerms(source_net), clock_port));
  EXPECT_TRUE(containsId(netlist.instanceTerms(source_net), buffer_input_term));
  EXPECT_TRUE(containsId(netlist.instanceTerms(buffered_net_id), buffer_output_term));
  EXPECT_TRUE(containsId(netlist.instanceTerms(buffered_net_id), sink_one_clock));
  EXPECT_TRUE(containsId(netlist.instanceTerms(buffered_net_id), sink_two_clock));
}

TEST_F(NativeCtsEccdbAdapterTest, RefusesClockRoutingAddedBetweenReadAndWrite)
{
  const auto source = makeSource();
  ::icts::Wrapper wrapper;
  wrapper.init(source);
  ::icts::Design local;
  auto* clock = makeBufferedClockTree(wrapper, local, "cts_late_route");
  ASSERT_NE(clock, nullptr);
  EXPECT_FALSE(source->isPreexistingRoutedNet("clk_src"));
  const auto wire = design.routingStorage().createWire(DesignWire{.net = source_net, .status = DesignWireStatus::kFixed});
  ASSERT_TRUE(wire);
  EXPECT_TRUE(source->isPreexistingRoutedNet("clk_src"));
  const auto result = wrapper.writeClocksDetailed(local, {clock});
  EXPECT_FALSE(result.success);
  EXPECT_EQ(result.reason, "preexisting_routed_clock_net_unsupported:clk_src");
  EXPECT_FALSE(design.netlistStorage().findInstance("cts_late_route"));
  EXPECT_EQ(design.netlistStorage().instanceTerm(sink_one_clock).net, source_net);
  EXPECT_TRUE(design.routingStorage().contains(wire));
}

TEST_F(NativeCtsEccdbAdapterTest, DetectsDirectNetGeometryAndIgnoresUnrelatedRouting)
{
  const auto source = makeSource();
  const auto wire = design.routingStorage().createWire(DesignWire{.net = unrelated_net});
  ASSERT_TRUE(wire);
  EXPECT_TRUE(source->isPreexistingRoutedNet("data_keep"));
  EXPECT_FALSE(source->isPreexistingRoutedNet("clk_src"));
  const auto layer = technology.createRoutingLayer(TechLayerInfo{.name = "M3"}, TechRoutingLayer{.width = 100});
  const auto trunk = design.netlistStorage().createSpecialNet(DesignNet{.name = "clk_src"});
  static_cast<void>(design.routingStorage().appendNetShape(trunk, DesignNetRectangle{.layer = layer, .rectangle = {100, 100, 200, 200}}));
  EXPECT_TRUE(source->isPreexistingRoutedNet("clk_src"));
}

TEST_F(NativeCtsEccdbAdapterTest, ProtectedInputSurvivesCloneAndCannotBeSplit)
{
  ::icts::Wrapper wrapper;
  wrapper.init(makeSource());
  ::icts::Design local;
  auto* clock = makeBufferedClockTree(wrapper, local, "cts_protected");
  ASSERT_NE(clock, nullptr);
  auto constraints = makeClockData();
  constraints.dont_touch_nets.insert("clk_src");
  local.applyEditConstraints(constraints);
  auto copy = local.clone();
  const auto result = wrapper.writeClocksDetailed(*copy, copy->get_clocks());
  EXPECT_FALSE(result.success);
  EXPECT_NE(result.reason.find("protected_cts_connection_edit:"), std::string::npos);
  EXPECT_EQ(result.inserted_inst_count, 0U);
  EXPECT_EQ(result.inserted_net_count, 0U);
  EXPECT_FALSE(design.netlistStorage().findInstance("cts_protected"));
  EXPECT_EQ(design.netlistStorage().instanceTerm(sink_one_clock).net, source_net);
  EXPECT_EQ(design.netlistStorage().instanceTerm(sink_two_clock).net, source_net);
}

TEST_F(NativeCtsEccdbAdapterTest, PreservesUnchangedProtectedNetWithoutRewritingItsUse)
{
  auto& netlist = design.netlistStorage();
  auto properties = netlist.net(source_net);
  properties.use = DesignSignalUse::kSignal;
  ConnectivityService{*context}.setNetProperties(source_net, properties);
  ::icts::Wrapper wrapper;
  wrapper.init(makeSource());
  auto constraints = makeClockData();
  constraints.dont_touch_nets.insert("clk_src");
  auto trace = wrapper.traceSdcClocks({.clock_data = &constraints});
  ASSERT_TRUE(trace.ok());
  ::icts::Design local;
  ASSERT_TRUE(wrapper.readTraceClockTargets(local, trace.output.clock_targets));
  local.applyEditConstraints(constraints);
  const auto result = wrapper.writeClocksDetailed(local, local.get_clocks());
  EXPECT_TRUE(result.success) << result.reason;
  EXPECT_EQ(netlist.net(source_net).use, DesignSignalUse::kSignal);
  EXPECT_EQ(netlist.instanceTerms(source_net).size(), 2U);
}

TEST_F(NativeCtsEccdbAdapterTest, ProtectedAndSizeOnlySinkCannotBeRewired)
{
  ::icts::Wrapper wrapper;
  wrapper.init(makeSource());
  ::icts::Design local;
  auto* clock = makeBufferedClockTree(wrapper, local, "cts_rewire");
  ASSERT_NE(clock, nullptr);
  for (const bool size_only : {false, true}) {
    auto constraints = makeClockData();
    (size_only ? constraints.size_only_insts : constraints.dont_touch_insts).insert("sink_one");
    local.applyEditConstraints(constraints);
    const auto result = wrapper.writeClocksDetailed(local, {clock});
    EXPECT_FALSE(result.success);
    EXPECT_NE(result.reason.find("protected_cts_connection_edit:"), std::string::npos);
    EXPECT_FALSE(design.netlistStorage().findInstance("cts_rewire"));
    EXPECT_EQ(design.netlistStorage().instanceTerm(sink_one_clock).net, source_net);
  }
}

TEST_F(NativeCtsEccdbAdapterTest, RejectsGeneratedNameCollisionWithUnrelatedNet)
{
  ::icts::Wrapper wrapper;
  wrapper.init(makeSource());
  ::icts::Design local;
  auto* clock = makeBufferedClockTree(wrapper, local, "cts_collision");
  ASSERT_NE(clock, nullptr);
  const auto collision = design.netlistStorage().createNet(DesignNet{.name = "clk_cts_collision"});
  ASSERT_TRUE(collision);
  const auto result = wrapper.writeClocksDetailed(local, {clock});
  EXPECT_FALSE(result.success);
  EXPECT_EQ(result.reason, "cts_net_input_changed_or_name_collision:clk_cts_collision");
  EXPECT_FALSE(design.netlistStorage().findInstance("cts_collision"));
  EXPECT_EQ(design.netlistStorage().net(collision).use, DesignSignalUse::kNone);
  EXPECT_EQ(design.netlistStorage().instanceTerm(sink_one_clock).net, source_net);
}

TEST_F(NativeCtsEccdbAdapterTest, CannotStealPinFromAnUntracedNetAfterMaterialization)
{
  ::icts::Wrapper wrapper;
  wrapper.init(makeSource());
  ::icts::Design local;
  auto* clock = makeBufferedClockTree(wrapper, local, "cts_stale");
  ASSERT_NE(clock, nullptr);
  auto& netlist = design.netlistStorage();
  netlist.disconnect(sink_one_clock);
  netlist.connect(sink_one_clock, unrelated_net);
  const auto result = wrapper.writeClocksDetailed(local, {clock});
  EXPECT_FALSE(result.success);
  EXPECT_EQ(result.reason, "cts_cannot_detach_from_input_net:data_keep");
  EXPECT_FALSE(netlist.findInstance("cts_stale"));
  EXPECT_EQ(netlist.instanceTerm(sink_one_clock).net, unrelated_net);
  EXPECT_EQ(netlist.instanceTerm(sink_two_clock).net, source_net);
}

TEST_F(NativeCtsEccdbAdapterTest, CannotDropNewFanoutAddedAfterMaterialization)
{
  ::icts::Wrapper wrapper;
  wrapper.init(makeSource());
  ::icts::Design local;
  auto* clock = makeBufferedClockTree(wrapper, local, "cts_extra_load");
  ASSERT_NE(clock, nullptr);
  auto& netlist = design.netlistStorage();
  const auto monitor = netlist.createBlockTerm({.name = "new_monitor", .direction = DesignBlockTermDirection::kOutput});
  netlist.connect(monitor, source_net);
  const auto result = wrapper.writeClocksDetailed(local, {clock});
  EXPECT_FALSE(result.success);
  EXPECT_EQ(result.reason, "cts_unclaimed_input_connection:clk_src");
  EXPECT_FALSE(netlist.findInstance("cts_extra_load"));
  EXPECT_EQ(netlist.blockTerm(monitor).net, source_net);
  EXPECT_EQ(netlist.instanceTerm(sink_one_clock).net, source_net);
}

TEST_F(NativeCtsEccdbAdapterTest, CannotMoveTimingInstanceOnProtectedNetEvenWhenConnectivityMatches)
{
  auto& netlist = design.netlistStorage();
  auto cell = netlist.instance(sink_one);
  cell.source = DesignInstanceSource::kTiming;
  netlist.updateInstance(sink_one, cell);
  ::icts::Wrapper wrapper;
  wrapper.init(makeSource());
  auto constraints = makeClockData();
  constraints.dont_touch_nets.insert("clk_src");
  auto trace = wrapper.traceSdcClocks({.clock_data = &constraints});
  ASSERT_TRUE(trace.ok());
  ::icts::Design local;
  ASSERT_TRUE(wrapper.readTraceClockTargets(local, trace.output.clock_targets));
  local.applyEditConstraints(constraints);
  ASSERT_NE(local.findInst("sink_one"), nullptr);
  local.findInst("sink_one")->set_location({900, 200});
  const auto result = wrapper.writeClocksDetailed(local, local.get_clocks());
  EXPECT_FALSE(result.success);
  EXPECT_EQ(result.reason, "protected_cts_instance_connection:sink_one/clk_src");
  EXPECT_EQ(netlist.instance(sink_one).origin, cell.origin);
  EXPECT_EQ(netlist.instanceTerm(sink_one_clock).net, source_net);
}

TEST_F(NativeCtsEccdbAdapterTest, RejectsMovingClockCellWithRoutedNonClockPin)
{
  auto& netlist = design.netlistStorage();
  auto cell = netlist.instance(sink_one);
  cell.source = DesignInstanceSource::kTiming;
  netlist.updateInstance(sink_one, cell);
  netlist.connect(netlist.findInstanceTerm(sink_one, "D"), unrelated_net);
  const auto wire = design.routingStorage().createWire(DesignWire{.net = unrelated_net});
  ASSERT_TRUE(wire);
  ::icts::Wrapper wrapper;
  wrapper.init(makeSource());
  ::icts::Design local;
  auto* clock = makeBufferedClockTree(wrapper, local, "cts_routed_data");
  ASSERT_NE(clock, nullptr);
  ASSERT_NE(local.findInst("sink_one"), nullptr);
  local.findInst("sink_one")->set_location({900, 200});
  const auto result = wrapper.writeClocksDetailed(local, {clock});
  EXPECT_FALSE(result.success);
  EXPECT_EQ(result.reason, "protected_cts_instance_connection:sink_one/data_keep");
  EXPECT_FALSE(netlist.findInstance("cts_routed_data"));
  EXPECT_EQ(netlist.instance(sink_one).origin, cell.origin);
  EXPECT_TRUE(design.routingStorage().contains(wire));
}

TEST_F(NativeCtsEccdbAdapterTest, CannotReconnectDetachedClockPinAfterMaterialization)
{
  ::icts::Wrapper wrapper;
  wrapper.init(makeSource());
  ::icts::Design local;
  auto* clock = makeBufferedClockTree(wrapper, local, "cts_detached");
  ASSERT_NE(clock, nullptr);
  auto& netlist = design.netlistStorage();
  netlist.disconnect(sink_one_clock);
  const auto result = wrapper.writeClocksDetailed(local, {clock});
  EXPECT_FALSE(result.success);
  EXPECT_EQ(result.reason, "cts_input_pin_disconnected:sink_one/CK");
  EXPECT_FALSE(netlist.findInstance("cts_detached"));
  EXPECT_FALSE(netlist.instanceTerm(sink_one_clock).net);
  EXPECT_EQ(netlist.instanceTerm(sink_two_clock).net, source_net);
}

TEST_F(NativeCtsEccdbAdapterTest, RejectsDetachingFromOmittedInputNet)
{
  ::icts::Wrapper wrapper;
  wrapper.init(makeSource());
  ::icts::Design local;
  auto* clock = makeBufferedClockTree(wrapper, local, "cts_replacement");
  ASSERT_NE(clock, nullptr);
  clock->get_clock_source_net()->set_name("new_root");
  const auto result = wrapper.writeClocksDetailed(local, {clock});
  EXPECT_FALSE(result.success);
  EXPECT_EQ(result.reason, "cts_cannot_detach_from_input_net:clk_src");
  EXPECT_FALSE(design.netlistStorage().findRegularNet("new_root"));
  EXPECT_FALSE(design.netlistStorage().findInstance("cts_replacement"));
  EXPECT_EQ(design.netlistStorage().blockTerm(clock_port).net, source_net);
}

TEST_F(NativeCtsEccdbAdapterTest, SizingEligibilityMatchesPhysicalInputAndSurvivesClone)
{
  auto& netlist = design.netlistStorage();
  auto timing = netlist.instance(sink_two);
  timing.source = DesignInstanceSource::kTiming;
  const auto source = makeSource();
  const auto data = makeClockData();
  const auto trace = source->traceSdcClocks({.clock_data = &data});
  ASSERT_TRUE(trace.ok());
  for (const auto status : {DesignPlacementStatus::kPlaced, DesignPlacementStatus::kFixed, DesignPlacementStatus::kCover}) {
    timing.placement_status = status;
    netlist.updateInstance(sink_two, timing);
    ::icts::Design local;
    ASSERT_TRUE(source->readTraceClockTargets(local, trace.output.clock_targets));
    const auto copy = local.clone();
    using ::icts::InstEditReason;
    using ::icts::PlacementStatus;
    for (const auto* view : {&local, copy.get()}) {
      const auto* first = view->findInst("sink_one");
      const auto* second = view->findInst("sink_two");
      ASSERT_NE(first, nullptr);
      ASSERT_NE(second, nullptr);
      EXPECT_EQ(first->get_placement_status(), PlacementStatus::kPlaced);
      const auto decision = ::icts::JudgeInstEdit(*second, ::icts::InstEditAction::kResize, {});
      if (status == DesignPlacementStatus::kPlaced) {
        EXPECT_EQ(second->get_placement_status(), PlacementStatus::kPlaced);
        EXPECT_NE(decision.reason, InstEditReason::kForbiddenPlacementFixed);
        EXPECT_NE(decision.reason, InstEditReason::kForbiddenPlacementCover);
        EXPECT_NE(decision.reason, InstEditReason::kForbiddenPlacementUnknown);
      } else {
        const bool fixed = status == DesignPlacementStatus::kFixed;
        EXPECT_EQ(second->get_placement_status(), fixed ? PlacementStatus::kFixed : PlacementStatus::kCover);
        EXPECT_FALSE(decision.allowed);
        EXPECT_EQ(decision.reason, fixed ? InstEditReason::kForbiddenPlacementFixed : InstEditReason::kForbiddenPlacementCover);
      }
    }
  }
}

TEST_F(NativeCtsEccdbAdapterTest, RollsBackClockWritebackAfterInvalidEndpoint)
{
  ::icts::Wrapper wrapper;
  wrapper.init(makeSource());
  ::icts::Design cts_design;
  auto* clock = makeBufferedClockTree(wrapper, cts_design, "rollback_buffer");
  ASSERT_NE(clock, nullptr);
  auto* nonexistent = cts_design.makePin("nonexistent_port");
  ASSERT_NE(nonexistent, nullptr);
  clock->get_nets().front()->add_load(nonexistent);

  const auto result = makeSource()->writeClocks(cts_design, {clock});
  EXPECT_FALSE(result.success);
  auto& netlist = design.netlistStorage();
  EXPECT_FALSE(netlist.findInstance("rollback_buffer"));
  EXPECT_FALSE(netlist.findRegularNet("clk_rollback_buffer"));
  EXPECT_EQ(netlist.instanceTerm(sink_one_clock).net, source_net);
  EXPECT_EQ(netlist.instanceTerm(sink_two_clock).net, source_net);
  EXPECT_EQ(netlist.blockTerm(clock_port).net, source_net);
}

TEST_F(NativeCtsEccdbAdapterTest, ResolvesWildcardSupplyPinsWithMultiplePowerAndGroundNets)
{
  auto& netlist = design.netlistStorage();
  netlist.disconnect(pg_seed_power, power_net);
  netlist.disconnect(pg_seed_ground, ground_net);
  netlist.updateNet(power_net, DesignNet{.name = "supply_alpha", .use = DesignSignalUse::kPower});
  netlist.updateNet(ground_net, DesignNet{.name = "return_beta", .use = DesignSignalUse::kGround});
  const auto pad_power = netlist.createSpecialNet(DesignNet{.name = "pad_supply", .use = DesignSignalUse::kPower});
  const auto pad_ground = netlist.createSpecialNet(DesignNet{.name = "pad_return", .use = DesignSignalUse::kGround});
  netlist.addSpecialNetWildcard(power_net, "P_SUPPLY");
  netlist.addSpecialNetWildcard(ground_net, "G_RETURN");
  netlist.addSpecialNetWildcard(pad_power, "PAD_POWER");
  netlist.addSpecialNetWildcard(pad_ground, "PAD_GROUND");
  ASSERT_TRUE(netlist.instanceTerms(power_net).empty());
  ASSERT_TRUE(netlist.instanceTerms(ground_net).empty());

  ::icts::Wrapper wrapper;
  wrapper.init(makeSource());
  ::icts::Design cts_design;
  auto* clock = makeBufferedClockTree(wrapper, cts_design, "cts_buf_wildcard");
  ASSERT_NE(clock, nullptr);
  const auto summary = wrapper.writeClocksDetailed(cts_design, {clock});
  ASSERT_TRUE(summary.success) << summary.reason;
  const auto buffer = netlist.findInstance("cts_buf_wildcard");
  ASSERT_TRUE(buffer);
  EXPECT_EQ(netlist.instanceTerm(netlist.findInstanceTerm(buffer, "P_SUPPLY")).special_net, power_net);
  EXPECT_EQ(netlist.instanceTerm(netlist.findInstanceTerm(buffer, "G_RETURN")).special_net, ground_net);
}

TEST_F(NativeCtsEccdbAdapterTest, RejectsAmbiguousPowerRailBindingsBeforeWritingClockTree)
{
  auto& netlist = design.netlistStorage();
  const auto alternate_supply = netlist.createSpecialNet(DesignNet{.name = "supply_gamma"});
  const auto conflicting_seed = netlist.createInstance(DesignInstance{.name = "pg_conflicting_seed",
                                                                        .master = buffer_master,
                                                                        .origin = {200, 100},
                                                                        .orientation = DesignOrientation::kN,
                                                                        .placement_status = DesignPlacementStatus::kPlaced,
                                                                        .source = DesignInstanceSource::kNetlist});
  const auto conflicting_power = netlist.findInstanceTerm(conflicting_seed, "P_SUPPLY");
  ASSERT_TRUE(conflicting_power);
  netlist.connect(conflicting_power, alternate_supply);

  ::icts::Wrapper wrapper;
  wrapper.init(makeSource());
  ::icts::Design cts_design;
  auto* clock = makeBufferedClockTree(wrapper, cts_design, "cts_buf_ambiguous");
  ASSERT_NE(clock, nullptr);

  const auto summary = wrapper.writeClocksDetailed(cts_design, {clock});
  EXPECT_FALSE(summary.success);
  EXPECT_EQ(summary.reason, "ambiguous_cts_pg_binding:cts_buf_ambiguous/P_SUPPLY");
  EXPECT_FALSE(netlist.findInstance("cts_buf_ambiguous"));
  EXPECT_EQ(netlist.instanceTerm(sink_one_clock).net, source_net);
  EXPECT_EQ(netlist.instanceTerm(sink_two_clock).net, source_net);
}

TEST_F(NativeCtsEccdbAdapterTest, MaterializesRectOnlyClockPinLocationsWithIdbCompatibleAnchorArithmetic)
{
  // This is the real H7CR DFF CK geometry reduced to DBU coordinates.  VIA1
  // is deliberately a cut-layer RECT, rather than a VIA placement: iDB's
  // anchor arithmetic includes all three RECTs.
  const auto m1 = technology.findLayer("M1");
  ASSERT_TRUE(m1);
  const auto via1 = technology.createCutLayer(TechLayerInfo{.name = "VIA1"}, TechCutLayer{.width = 90});
  const auto m2 = technology.createRoutingLayer(TechLayerInfo{.name = "M3"}, TechRoutingLayer{.width = 100});
  const auto site = library.siteStorage().createSite(LibrarySite{.name = "WITNESS_SITE", .width = 100, .height = 100});
  const auto master = library.cellMasterStorage().createCellMaster(
      LibraryCellMaster{.name = "DFFQX1H7R_WITNESS", .type = LibraryCellMasterType::kCore, .site = site, .width = 4400, .height = 1400});
  const auto clock_term = library.masterTermStorage().createMasterTerm(
      master, LibraryMasterTerm{.name = "CK", .direction = LibraryMasterTermDirection::kInput, .use = LibraryMasterTermUse::kClock});
  const auto clock_pin = library.masterPortStorage().createMasterPort(
      clock_term,
      LibraryMasterPort{.layer_clauses = {{.layer = m1, .geometry = {.rects = {{250, 570, 350, 840}}}},
                                                 {.layer = TechLayerId{m2.entity()}, .geometry = {.rects = {{250, 425, 350, 960}}}},
                                                 {.layer = TechLayerId{via1.entity()}, .geometry = {.rects = {{255, 655, 345, 745}}}}}});
  ASSERT_TRUE(clock_pin);

  struct Witness
  {
    std::string name;
    DesignOrientation orientation;
    Point expected;
  };
  const std::vector<Witness> witnesses{
      {"anchor_n", DesignOrientation::kN, {258100, 374499}},
      {"anchor_w", DesignOrientation::kW, {258501, 374100}},
      {"anchor_s", DesignOrientation::kS, {261900, 374501}},
      {"anchor_e", DesignOrientation::kE, {258499, 377900}},
      {"anchor_fn", DesignOrientation::kFN, {261900, 374499}},
      {"anchor_fs", DesignOrientation::kFS, {258100, 374501}},
      {"anchor_fw", DesignOrientation::kFW, {258499, 374100}},
      {"anchor_fe", DesignOrientation::kFE, {258501, 377900}},
  };

  auto& netlist = design.netlistStorage();
  for (const auto& witness : witnesses) {
    const auto instance = netlist.createInstance(DesignInstance{.name = witness.name,
                                                                  .master = master,
                                                                  .origin = {257800, 373800},
                                                                  .orientation = witness.orientation,
                                                                  .placement_status = DesignPlacementStatus::kPlaced,
                                                                  .source = DesignInstanceSource::kNetlist});
    const auto pin = netlist.findInstanceTerm(instance, "CK");
    ASSERT_TRUE(pin);
    netlist.connect(pin, source_net);
  }

  ::icts::Wrapper wrapper;
  wrapper.init(makeSource());
  const auto clock_data = makeClockData();
  const auto trace = wrapper.traceSdcClocks(::icts::SdcClockTraceInput{.clock_data = &clock_data, .max_fanout = 32U});
  ASSERT_TRUE(trace.ok()) << trace.message;

  ::icts::Design cts_design;
  ASSERT_TRUE(wrapper.readTraceClockTargets(cts_design, trace.output.clock_targets));
  for (const auto& witness : witnesses) {
    const auto* pin = cts_design.findPin(witness.name + "/CK");
    ASSERT_NE(pin, nullptr) << witness.name;
    EXPECT_EQ(pin->get_location(), (::icts::Point<int>{witness.expected.x, witness.expected.y})) << witness.name;
  }
}

TEST_F(NativeCtsEccdbAdapterTest, DestroyReleasesDesignSourceAndAllowsRestart)
{
  TemporaryDirectory files{"abort-restart"};
  const auto config_path = files.path() / "cts.json";
  const auto work_dir = files.path() / "work";
  ASSERT_TRUE(writeTextFile(config_path, R"json({"buffer_type":["BUF_X1"],"routing_layer":[1]})json"));
  // This lifecycle test intentionally does not provide a Liberty model.  Keep
  // timing initialization out of scope; native timing-graph coverage is
  // exercised by the real paired flow and must require Liberty data.

  auto& api = ::icts::CTSAPI::getInst();
  (void) ::icts::CTSAPI::abortCTS();
  auto first_source = makeSource();
  std::weak_ptr<adapter::icts::CtsEccdbAdapter> first_source_observer = first_source;
  api.setDesignSource(first_source);
  first_source.reset();
  const auto first = ::icts::CTSAPI::init(config_path.string(), work_dir.string());
  ASSERT_TRUE(first.ok()) << first.message;
  EXPECT_FALSE(first_source_observer.expired());
  EXPECT_TRUE(::icts::CTSAPI::destroyCTS().ok());
  EXPECT_TRUE(first_source_observer.expired());
  EXPECT_EQ(::icts::CTSAPI::runCTS().code, ::icts::CTSStatusCode::kNotInitialized);

  auto second_source = makeSource();
  api.setDesignSource(second_source);
  const auto second = ::icts::CTSAPI::init(config_path.string(), work_dir.string());
  EXPECT_TRUE(second.ok()) << second.message;
  EXPECT_TRUE(::icts::CTSAPI::destroyCTS().ok());
}

#include "CtsWritebackTest.inc"

}  // namespace
}  // namespace eccdb

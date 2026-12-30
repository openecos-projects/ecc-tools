// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2026 Peng Cheng Laboratory

#include <gtest/gtest.h>
#include <unistd.h>

#include <any>
#include <array>
#include <filesystem>
#include <fstream>
#include <memory>
#include <stdexcept>
#include <string>
#include <tuple>
#include <vector>

#include "DataManager.hpp"
#include "Lib.hh"
#include "LibParserCpp.hh"
#include "Logger.hpp"
#include "STAInterface.hpp"
#include "SpefParser.hh"
#include "adapters/ista/STAInterfaceEccdb.h"
#include "context/DatabaseContext.h"
#include "design/DesignStore.h"
#include "design/netlist/model/NetlistComponents.h"
#include "json.hpp"
#include "library/LibraryStore.h"
#include "library/cell_master/model/CellMasterComponents.h"
#include "library/master_term/model/MasterTermComponents.h"
#include "service/connectivity/ConnectivityService.h"
#include "service/geometry/PhysicalDesignService.h"
#include "service/instance/InstanceService.h"
#include "tech/TechStore.h"

namespace {

class TemporarySpef
{
 public:
  explicit TemporarySpef(const std::string& contents)
  {
    auto directory = (std::filesystem::temp_directory_path() / "eccdb-ista-native-adapter-XXXXXX").string();
    if (mkdtemp(directory.data()) == nullptr) {
      throw std::runtime_error("failed to create native iSTA fixture directory");
    }
    _path = std::filesystem::path(directory) / "input.spef";
    std::ofstream output(_path);
    if (!output) {
      throw std::runtime_error("failed to create native iSTA SPEF fixture");
    }
    output << contents;
  }

  ~TemporarySpef()
  {
    std::error_code error;
    std::filesystem::remove_all(_path.parent_path(), error);
  }

  [[nodiscard]] const std::filesystem::path& path() const noexcept { return _path; }

 private:
  std::filesystem::path _path;
};

constexpr auto kEscapedSpef = R"SPEF(*SPEF "IEEE 1481-1998"
*DIVIDER /
*DELIMITER :
*T_UNIT 1 NS
*C_UNIT 1 PF
*R_UNIT 1 OHM
*NAME_MAP
*1 bus\[0\]
*2 u_src\[0\]
*3 u_sink\[0\]
*D_NET *1 0.03
*CONN
*I *2:Q O *D BUF
*I *3:A I *D BUF
*CAP
1 *2:Q 0.01
2 *1:1 0.02
*RES
1 *2:Q *1:1 10.0
2 *1:1 *3:A 20.0
*END
)SPEF";

constexpr auto kLiteralBackslashSpef = R"SPEF(*SPEF "IEEE 1481-1998"
*DIVIDER /
*DELIMITER :
*T_UNIT 1 NS
*C_UNIT 1 PF
*R_UNIT 1 OHM
*D_NET literal\\leaf 0.01
*CONN
*I literal\\driver:Q O *D BUF
*END
)SPEF";

constexpr auto kMixedTermSpef = R"SPEF(*SPEF "IEEE 1481-1998"
*DIVIDER /
*DELIMITER :
*T_UNIT 1 NS
*C_UNIT 1 PF
*R_UNIT 1 OHM
*D_NET mixed_terms 0.01
*CONN
*I u_plain:A I *D BUF
*I u_plain:B\[0\] I *D BUF
*END
)SPEF";

class StaNativeAdapterTest : public testing::Test
{
 protected:
  StaNativeAdapterTest()
      : library(technology.techRegistry()),
        design(technology.techRegistry(), library.libraryRegistry()),
        context(technology, library, design)
  {
  }

  void SetUp() override
  {
    master = library.cellMasterStorage().createCellMaster({.name = "BUF", .type = eccdb::LibraryCellMasterType::kCore});
    input = library.masterTermStorage().createMasterTerm(
        master, {.name = "A", .direction = eccdb::LibraryMasterTermDirection::kInput, .use = eccdb::LibraryMasterTermUse::kSignal});
    escaped_input = library.masterTermStorage().createMasterTerm(
        master, {.name = R"(B\[0\])", .direction = eccdb::LibraryMasterTermDirection::kInput, .use = eccdb::LibraryMasterTermUse::kSignal});
    output = library.masterTermStorage().createMasterTerm(
        master, {.name = "Q", .direction = eccdb::LibraryMasterTermDirection::kOutput, .use = eccdb::LibraryMasterTermUse::kSignal});

    eccdb::InstanceService instances{context};
    source = instances.create({.name = R"(u_src\[0\])", .master = master});
    sink = instances.create({.name = R"(u_sink\[0\])", .master = master});

    eccdb::ConnectivityService connectivity{context};
    net = connectivity.createNet({.name = R"(bus\[0\])", .use = eccdb::DesignSignalUse::kSignal});
    connectivity.connect(design.netlistStorage().findInstanceTerm(source, output), net);
    connectivity.connect(design.netlistStorage().findInstanceTerm(sink, input), net);

    ista::DataManager::initInst();
    eccdb::adapters::bindStaSource(ista::STAInterface::getInst(), &context);
  }

  void checkDistinctSpefNets(char divider, bool mapped);

  void TearDown() override
  {
    ista::STAInterface::setSdcTraceEnabled(false);
    auto& interface = ista::STAInterface::getInst();
    eccdb::adapters::bindStaSource(interface, nullptr);
    ista::STAInterface::destroyInst();
    ista::DataManager::destroyInst();
    ista::Logger::destroyInst();
  }

  eccdb::TechStore technology;
  eccdb::LibraryStore library;
  eccdb::DesignStore design;
  eccdb::DatabaseContext context;
  eccdb::LibraryCellMasterId master;
  eccdb::LibraryMasterTermId input;
  eccdb::LibraryMasterTermId escaped_input;
  eccdb::LibraryMasterTermId output;
  eccdb::DesignInstanceId source;
  eccdb::DesignInstanceId sink;
  eccdb::DesignNetId net;
};

TEST_F(StaNativeAdapterTest, UsesIdbMasterPinAveragesBeforePlacementTransform)
{
  using namespace eccdb;
  const auto layer = technology.createRoutingLayer(TechLayerInfo{.name = "M1"}, TechRoutingLayer{.width = 1});
  const TechLayerId m1{layer.entity()};
  const auto cell
      = library.cellMasterStorage().createCellMaster({.name = "MULTI", .type = LibraryCellMasterType::kCore, .width = 40, .height = 40});
  const auto a = library.masterTermStorage().createMasterTerm(
      cell, {.name = "A", .direction = LibraryMasterTermDirection::kInput, .use = LibraryMasterTermUse::kSignal});
  const auto b = library.masterTermStorage().createMasterTerm(
      cell, {.name = "B", .direction = LibraryMasterTermDirection::kInput, .use = LibraryMasterTermUse::kSignal});
  auto& ports = library.masterPortStorage();
  ASSERT_TRUE(ports.createMasterPort(a, {.layer_clauses = {{.layer = m1, .geometry = {.rects = {{2, 5, 4, 10}}}}}}));
  ASSERT_TRUE(ports.createMasterPort(a, {.layer_clauses = {{.layer = m1, .geometry = {.rects = {{12, 18, 20, 25}}}}}}));
  const Polygon shape{{{0, 0}, {10, 0}, {10, 4}, {4, 4}, {4, 12}, {0, 12}}};
  ASSERT_TRUE(ports.createMasterPort(b, {.layer_clauses = {{.layer = m1, .geometry = {.polygons = {shape}}}}}));
  auto& netlist = design.netlistStorage();
  ASSERT_TRUE(netlist.createInstance({.name = "normal",
                                      .master = cell,
                                      .origin = {100, 200},
                                      .orientation = DesignOrientation::kN,
                                      .placement_status = DesignPlacementStatus::kPlaced}));
  ASSERT_TRUE(netlist.createInstance({.name = "rotated",
                                      .master = cell,
                                      .origin = {100, 200},
                                      .orientation = DesignOrientation::kS,
                                      .placement_status = DesignPlacementStatus::kPlaced}));

  ASSERT_NO_THROW(ista::STAInterface::getInst().wrapDatabase());
  const auto& pins = ista::DataManager::getInst().getDatabase().network().pins();
  // iDB truncates the local average (9.5, 14.5) before rotating the pin.
  EXPECT_EQ(pins.at("normal:A").get_x(), 109);
  EXPECT_EQ(pins.at("normal:A").get_y(), 214);
  EXPECT_EQ(pins.at("rotated:A").get_x(), 131);
  EXPECT_EQ(pins.at("rotated:A").get_y(), 226);
  // The equivalent vertical rectangles are (0,0)-(4,12) and (4,0)-(10,4).
  EXPECT_EQ(pins.at("normal:B").get_x(), 104);
  EXPECT_EQ(pins.at("normal:B").get_y(), 204);
  EXPECT_EQ(pins.at("rotated:B").get_x(), 136);
  EXPECT_EQ(pins.at("rotated:B").get_y(), 236);
}

TEST_F(StaNativeAdapterTest, InfersUnmarkedSupplyOnlyFromConsistentPowerPins)
{
  using namespace eccdb;
  const auto cell = library.cellMasterStorage().createCellMaster({.name = "MACRO", .type = LibraryCellMasterType::kCore});
  const auto pg = library.masterTermStorage().createMasterTerm(cell, {.name = "VP", .use = LibraryMasterTermUse::kPower});
  const auto macro = InstanceService(context).create({.name = "macro", .master = cell});
  ConnectivityService connectivity(context);
  const auto rail = connectivity.createNet({.name = "rail", .use = DesignSignalUse::kSignal});
  const auto port = connectivity.createBlockTerm({.name = "supply_in", .direction = DesignBlockTermDirection::kInput});
  auto& netlist = design.netlistStorage();
  connectivity.connect(netlist.findInstanceTerm(macro, pg), rail);
  connectivity.connect(port, rail);
  STAI.wrapDatabase();
  const auto& network = STADM.getDatabase().network();
  EXPECT_FALSE(network.nets().contains("rail"));
  EXPECT_FALSE(network.pins().contains("supply_in"));
  connectivity.connect(netlist.findInstanceTerm(source, input), rail);
  STAI.wrapDatabase();
  EXPECT_TRUE(network.nets().contains("rail"));
  EXPECT_TRUE(network.pins().contains("supply_in"));
}

TEST_F(StaNativeAdapterTest, IncrementalSizingMatchesFullProjectionForRotatedRectanglesAndPolygons)
{
  using namespace eccdb;
  const auto layer = technology.createRoutingLayer(TechLayerInfo{.name = "M1"}, TechRoutingLayer{.width = 1});
  const TechLayerId m1{layer.entity()};
  const auto create_cell = [&](const std::string& name, uint32_t width) {
    const auto cell
        = library.cellMasterStorage().createCellMaster({.name = name, .type = LibraryCellMasterType::kCore, .width = width, .height = 40});
    for (const auto* pin : {"A", R"(B\[0\])"}) {
      EXPECT_TRUE(library.masterTermStorage().createMasterTerm(
          cell, {.name = pin, .direction = LibraryMasterTermDirection::kInput, .use = LibraryMasterTermUse::kSignal}));
    }
    return cell;
  };
  const auto small = create_cell("SMALL", 20);
  const auto large = create_cell("LARGE", 40);
  const auto a = library.masterTermStorage().findMasterTerm(large, "A");
  const auto b = library.masterTermStorage().findMasterTerm(large, R"(B\[0\])");
  auto& ports = library.masterPortStorage();
  ASSERT_TRUE(ports.createMasterPort(a, {.layer_clauses = {{.layer = m1, .geometry = {.rects = {{2, 5, 4, 10}, {12, 18, 20, 25}}}}}}));
  const Polygon shape{{{0, 0}, {10, 0}, {10, 4}, {4, 4}, {4, 12}, {0, 12}}};
  ASSERT_TRUE(ports.createMasterPort(b, {.layer_clauses = {{.layer = m1, .geometry = {.polygons = {shape}}}}}));
  InstanceService instances{context};
  const auto id = instances.create({.name = "resize",
                                    .master = small,
                                    .origin = {100, 200},
                                    .orientation = DesignOrientation::kS,
                                    .placement_status = DesignPlacementStatus::kPlaced});
  TemporarySpef fixture{R"(*SPEF "IEEE 1481-1998"
*DIVIDER /
*DELIMITER :
*T_UNIT 1 NS
*C_UNIT 1 PF
*R_UNIT 1 OHM
*D_NET mixed_terms 0.01
*CONN
*I resize:A I *D SMALL
*I resize:B[0] I *D SMALL
*END
)"};
  spef::SpefReader reader;
  ASSERT_TRUE(reader.read(fixture.path().string()));
  reader.expandName();
  STAI.setTimingInputs({.spef_reader = &reader, .spef_path = fixture.path().string()});
  STAI.wrapDatabase();
  auto incremental = std::move(STADM.getDatabase().network());
  auto& inst = incremental.instances().at("resize");
  // LinkNetwork normally records these names after the initial projection.
  inst.set_pin_name_list({"resize:A", "resize:B[0]"});
  instances.swapMasterCompatible(id, large);
  adapters::refreshSizedStaInstance(PhysicalDesignService{context}, incremental, inst);
  EXPECT_EQ(inst.get_cell_name(), "LARGE");
  STAI.wrapDatabase();
  const auto& full = STADM.getDatabase().network().pins();
  for (const auto* name : {"resize:A", "resize:B[0]"}) {
    SCOPED_TRACE(name);
    EXPECT_EQ(incremental.pins().at(name).get_x(), full.at(name).get_x());
    EXPECT_EQ(incremental.pins().at(name).get_y(), full.at(name).get_y());
  }
}

TEST_F(StaNativeAdapterTest, DistinguishesExplicitPortOriginsFromImplicitPinRectangles)
{
  using namespace eccdb;
  const auto layer = technology.createRoutingLayer(TechLayerInfo{.name = "M1"}, TechRoutingLayer{.width = 1});
  const TechLayerId m1{layer.entity()};
  auto& netlist = design.netlistStorage();
  DesignBlockPin first{.flags = DesignBlockPinFlag::kExplicit | DesignBlockPinFlag::kHasPlacement,
                       .placement_status = DesignPlacementStatus::kFixed,
                       .origin = {100, 200},
                       .orientation = DesignOrientation::kW,
                       .rectangles = {{.layer = m1, .rectangle = {2, 4, 6, 8}}}};
  auto second = first;
  second.origin = {800, 400};
  ASSERT_TRUE(netlist.createBlockTerm({.name = "ports", .direction = DesignBlockTermDirection::kInput}, {first, second}));
  first.flags = DesignBlockPinFlag::kHasPlacement;
  first.rectangles = {{.layer = m1, .rectangle = {-4, 5, -2, 10}}, {.layer = m1, .rectangle = {-20, 18, -12, 25}}};
  ASSERT_TRUE(netlist.createBlockTerm({.name = "implicit", .direction = DesignBlockTermDirection::kInput}, {first}));

  ASSERT_NO_THROW(ista::STAInterface::getInst().wrapDatabase());
  const auto& pins = ista::DataManager::getInst().getDatabase().network().pins();
  EXPECT_EQ(pins.at("ports").get_x(), 100);
  EXPECT_EQ(pins.at("ports").get_y(), 200);
  // Truncate (-9.5, 14.5) locally, then apply W and translate.
  EXPECT_EQ(pins.at("implicit").get_x(), 86);
  EXPECT_EQ(pins.at("implicit").get_y(), 191);
}

TEST_F(StaNativeAdapterTest, ProjectsSupplyAndTieDriverConstants)
{
  const auto tie = library.cellMasterStorage().createCellMaster(
      {.name = "TIEHI", .type = eccdb::LibraryCellMasterType::kCoreTieHigh});
  const auto tie_output = library.masterTermStorage().createMasterTerm(
      tie, {.name = "H", .direction = eccdb::LibraryMasterTermDirection::kOutput});
  auto& netlist = design.netlistStorage();
  eccdb::InstanceService instances(context);
  eccdb::ConnectivityService connectivity(context);
  const auto driver = instances.create({.name = "tie", .master = tie});
  const auto load = instances.create({.name = "load", .master = master});
  const auto tied = connectivity.createNet({.name = "tied", .use = eccdb::DesignSignalUse::kTieOff});
  const auto ground = connectivity.createNet({.name = "ground", .use = eccdb::DesignSignalUse::kGround});
  connectivity.connect(netlist.findInstanceTerm(driver, tie_output), tied);
  connectivity.connect(netlist.findInstanceTerm(load, input), tied);
  connectivity.connect(netlist.findInstanceTerm(load, escaped_input), ground);
  STAI.wrapDatabase();
  const auto& pins = STADM.getDatabase().network().pins();
  EXPECT_EQ(pins.at("tie:H").get_constant_value(), ista::TimingCaseValue::kOne);
  EXPECT_EQ(pins.at("load:A").get_constant_value(), ista::TimingCaseValue::kOne);
  EXPECT_EQ(pins.at(R"(load:B\[0\])").get_constant_value(), ista::TimingCaseValue::kZero);
}

TEST_F(StaNativeAdapterTest, ResolvesWildcardSupplyConstantsAfterRegularAndExplicitConnections)
{
  auto& netlist = design.netlistStorage();
  const auto power = netlist.createSpecialNet({.name = "VDD", .use = eccdb::DesignSignalUse::kPower});
  const auto ground = netlist.createSpecialNet({.name = "VSS", .use = eccdb::DesignSignalUse::kGround});
  netlist.addSpecialNetWildcard(ground, "A");
  netlist.addSpecialNetWildcard(power, "A");
  const auto load = eccdb::InstanceService(context).create({.name = "load", .master = master});
  const auto override_load = eccdb::InstanceService(context).create({.name = "override_load", .master = master});
  netlist.connect(netlist.findInstanceTerm(override_load, input), ground);
  STAI.wrapDatabase();
  const auto& pins = STADM.getDatabase().network().pins();
  EXPECT_EQ(pins.at("load:A").get_constant_value(), ista::TimingCaseValue::kOne);
  EXPECT_EQ(pins.at("override_load:A").get_constant_value(), ista::TimingCaseValue::kZero);
  EXPECT_EQ(pins.at(R"(u_sink\[0\]:A)").get_constant_value(), ista::TimingCaseValue::kNone);
  EXPECT_FALSE(netlist.instanceTerm(netlist.findInstanceTerm(load, input)).special_net);
}

TEST_F(StaNativeAdapterTest, LinksHierarchyVerilogToFlatEccdbNames)
{
  design.globalStorage().setInfo({.name = "top", .database_units_per_micron = 1000});
  auto& netlist = design.netlistStorage();
  eccdb::InstanceService instances(context);
  eccdb::ConnectivityService connectivity(context);
  const auto leaf = instances.create({.name = "u/leaf", .master = master});
  const auto external = connectivity.createBlockTerm({.name = "A", .direction = eccdb::DesignBlockTermDirection::kInput});
  const auto input_net = connectivity.createNet({.name = "top_in", .use = eccdb::DesignSignalUse::kSignal});
  connectivity.connect(netlist.findInstanceTerm(leaf, input), input_net);
  connectivity.connect(external, input_net);
  TemporarySpef source(R"(
    module child(input A); BUF leaf(.A(A)); endmodule
    module top(input A); child u(.A(A)); endmodule
  )");
  STAI.setTimingInputs({.hierarchy_verilog = source.path().string()});
  STAI.wrapDatabase();
  auto& network = STADM.getDatabase().network();
  ASSERT_TRUE(network.hierarchyPins().contains("u:A"));
  EXPECT_EQ(network.hierarchyPins().at("u:A").net, "top_in");
}

TEST_F(StaNativeAdapterTest, EscapedDefNamesMatchActualSpefConnections)
{
  TemporarySpef fixture{kEscapedSpef};
  spef::SpefReader reader;
  ASSERT_TRUE(reader.read(fixture.path().string()));
  reader.expandName();

  auto& interface = ista::STAInterface::getInst();
  // SetUp installed the source callback before the SPEF became available. The
  // callback must use the current operation inputs rather than a captured copy.
  interface.setTimingInputs({.spef_reader = &reader, .spef_path = fixture.path().string()});
  ASSERT_NO_THROW(interface.wrapDatabase());

  // The source database remains faithful to DEF spelling for a later export.
  EXPECT_EQ(design.netlistStorage().net(net).name, R"(bus\[0\])");
  EXPECT_EQ(design.netlistStorage().instance(source).name, R"(u_src\[0\])");

  auto& database = ista::DataManager::getInst().getDatabase();
  ASSERT_TRUE(database.network().instances().contains("u_src[0]"));
  ASSERT_TRUE(database.network().pins().contains("u_src[0]:Q"));
  ASSERT_TRUE(database.network().pins().contains("u_sink[0]:A"));
  ASSERT_TRUE(database.network().nets().contains("bus[0]"));
  EXPECT_FALSE(database.network().nets().contains(R"(bus\[0\])"));

  auto& timing_net = database.network().nets().at("bus[0]");
  ASSERT_EQ(timing_net.get_pin_name_list().size(), 2u);
  EXPECT_EQ(timing_net.get_pin_name_list()[0], "u_src[0]:Q");
  EXPECT_EQ(timing_net.get_pin_name_list()[1], "u_sink[0]:A");

  auto& parasitics = database.parasitics().nets();
  ASSERT_TRUE(parasitics.contains("bus[0]"));
  auto& parasitic_net = parasitics.at("bus[0]");
  const auto driver = parasitic_net.pinNode("u_src[0]:Q");
  const auto sink = parasitic_net.pinNode("u_sink[0]:A");
  ASSERT_LT(driver, parasitic_net.node_count());
  ASSERT_LT(sink, parasitic_net.node_count());
  EXPECT_NE(driver, sink);
  ASSERT_EQ(parasitic_net.resistors().size(), 2u);
  EXPECT_EQ(parasitic_net.resistors()[0].u, driver);
  EXPECT_EQ(parasitic_net.resistors()[0].v, parasitic_net.resistors()[1].u);
  EXPECT_EQ(parasitic_net.resistors()[1].v, sink);
}

void checkSlackExport(ista::STAInterface& sta)
{
  using ista::AnalysisType;
  using ista::TimingCheckType;
  auto& groups = STADM.getDatabase().pathGroups();
  auto& group = groups.emplace_back();
  group.setName("async");
  auto& paths = group.endpointPaths()["ff:RN"];
  for (const auto check :
       {TimingCheckType::kRecovery, TimingCheckType::kRemoval, TimingCheckType::kClockGatingSetup, TimingCheckType::kClockGatingHold}) {
    auto& path = paths.emplace_back();
    path.set_start_point("in");
    path.set_end_point("ff:RN");
    path.set_clock_name("launch");
    path.set_capture_clock_name("capture");
    path.set_check_type(check);
    const bool is_max = check == TimingCheckType::kRecovery || check == TimingCheckType::kClockGatingSetup;
    path.set_analysis_type(is_max ? AnalysisType::kMax : AnalysisType::kMin);
    path.set_path_delay(2.5);
    path.set_required_time(3.0);
    path.set_slack(is_max ? 0.5 : -0.5);
  }
  paths.front().set_clock_name("");
  auto storage = std::make_shared<ista::TimingPathStorage>(std::make_shared<ista::StringTable>());
  ista::TimingPathNode node;
  node.arrival = 2.5;
  node.arc_delay = 0.75;
  paths.front().setTrace(storage, storage->append(node));

  const auto rows = sta.exportSlackData();
  EXPECT_TRUE(paths.front().hasDeferredPoints());
  const auto count = paths.size();
  groups.pop_back();

  ASSERT_GE(rows.size(), count);
  const auto offset = rows.size() - count;
  EXPECT_TRUE(rows[offset].launch_clock.empty());
  EXPECT_EQ(rows[offset].check, "recovery");
  EXPECT_EQ(rows[offset + 1].check, "removal");
  EXPECT_EQ(rows[offset + 2].check, "clock_gating_setup");
  EXPECT_EQ(rows[offset + 3].check, "clock_gating_hold");
  EXPECT_EQ(rows.back().analysis_type, "hold");
  EXPECT_EQ(rows.back().path_group, "async");
  EXPECT_EQ(rows.back().startpoint, "in");
  EXPECT_EQ(rows.back().endpoint, "ff:RN");
  EXPECT_EQ(rows.back().launch_clock, "launch");
  EXPECT_EQ(rows.back().capture_clock, "capture");
  EXPECT_DOUBLE_EQ(rows.back().arrival, 2.5);
  EXPECT_DOUBLE_EQ(rows.back().required, 3.0);
  EXPECT_DOUBLE_EQ(rows.back().slack, -0.5);
  EXPECT_TRUE(rows.back().points.empty());
  ASSERT_EQ(rows[offset].points.size(), 1u);
  EXPECT_DOUBLE_EQ(rows[offset].points.front().arc_delay, 0.75);
}

TEST_F(StaNativeAdapterTest, RunsTimingAfterLibertyAndSpefInputsAreDestroyed)
{
  TemporarySpef fixture{kEscapedSpef};
  const auto run_dir = fixture.path().parent_path() / "sta";
  const auto sdc_path = fixture.path().parent_path() / "clocks.sdc";
  std::ofstream(sdc_path) << "create_clock -name root -period 10 [get_nets bus*]\n"
                            "create_clock -name virtual -period 20\n";
  const auto lib_path = fixture.path().parent_path() / "cells.lib";
  std::ofstream(lib_path) << R"(
library(test) {
  time_unit : "1ns";
  capacitive_load_unit(1, pf);
  cell(BUF) {
    area : 1;
    pin(A) { direction : input; capacitance : 0.001; }
    pin(Q) { direction : output; function : "A"; }
  }
}
)";

  auto& interface = ista::STAInterface::getInst();
  {
    eccdb::LibertyReader liberty(lib_path.c_str());
    ASSERT_TRUE(liberty.readLib());
    ASSERT_TRUE(liberty.linkLib());
    const auto owned_lib = liberty.takeLib();
    ASSERT_NE(owned_lib, nullptr);
    spef::SpefReader spef;
    ASSERT_TRUE(spef.read(fixture.path().string()));
    spef.expandName();
    interface.setTimingInputs({.liberty_libraries = {owned_lib.get()}, .spef_reader = &spef,
                               .sdc_path = sdc_path.string(), .spef_path = fixture.path().string()});
    for (const auto& [key, value, expected] : std::vector<std::tuple<std::string, std::any, bool>>{
             {"-input_pins", int32_t{0}, false}, {"-input_pins", int32_t{1}, true}, {"-include_input_pins", std::string{"true"}, true}}) {
      ASSERT_TRUE(interface.initSTA({{"-temp_directory_path", run_dir.string()}, {"-thread_number", 1}, {key, value}}));
      EXPECT_EQ(STADM.getConfig().input_pins, expected);
      interface.destroySTA();
    }
    ista::STAInterface::setSdcTraceEnabled(true);
    ASSERT_TRUE(interface.initSTA({{"-temp_directory_path", run_dir.string()}, {"-thread_number", 1}}));
    EXPECT_FALSE(STADM.getConfig().input_pins);
    interface.releaseTransientInputs();
  }

  const auto trace = nlohmann::json::parse(interface.exportSdcTraceJson());
  EXPECT_EQ(trace.at("enabled"), true);
  EXPECT_EQ(trace.at("mode"), "normal");
  EXPECT_EQ(trace.at("aborted"), false);
  ASSERT_EQ(trace.at("records").size(), 2u);
  for (const auto& record : trace.at("records")) {
    EXPECT_EQ(record.at("command"), "create_clock");
    EXPECT_EQ(record.at("execution_status"), "APPLIED");
  }
  const auto model = nlohmann::json::parse(interface.exportSdcModelJson());
  EXPECT_EQ(model.at("clocks").at("root").at("period"), 10.0);
  EXPECT_EQ(model.at("clocks").at("virtual").at("period"), 20.0);
  EXPECT_THROW(interface.exportSlackData(), std::runtime_error);

  ASSERT_NO_THROW(interface.runSTA());
  EXPECT_TRUE(interface.isTimingReady());
  checkSlackExport(interface);
  for (const auto* key : {"-input_pins", "-include_input_pins", "-output_sdf", "-check_constant_capacitance"}) {
    EXPECT_THROW(interface.initSTA({{key, int32_t{2}}}), std::invalid_argument);
    EXPECT_TRUE(interface.isTimingReady());
  }
  EXPECT_THROW(interface.initSTA({{"-input_pins", true}, {"-include_input_pins", false}}), std::invalid_argument);
  EXPECT_TRUE(interface.isTimingReady());
  const auto timing = interface.exportTimingData();
  EXPECT_NO_THROW((void)interface.exportClockTreeGraph());
  EXPECT_EQ(STADM.getDatabase().parasitics().nets().at("bus[0]").resistors().size(), 2u);
  interface.destroySTA();
  EXPECT_EQ(timing.clock_source_net_names, std::vector<std::string>{"bus[0]"});
}

void StaNativeAdapterTest::checkDistinctSpefNets(char divider, bool mapped)
{
  eccdb::ConnectivityService connectivity{context};
  static_cast<void>(connectivity.createNet({.name = "bus[0]", .use = eccdb::DesignSignalUse::kSignal}));
  for (const auto* name : {R"(u\[0\]/bus\[1\])", R"(u\[0\]/bus[1])", "u[0]/bus[1]"}) {
    static_cast<void>(connectivity.createNet({.name = name, .use = eccdb::DesignSignalUse::kSignal}));
  }
  const std::string prefix = R"(u\[0\])" + std::string(1, divider);
  const std::array<std::string, 4> names = {R"(bus\[0\])", "bus[0]", prefix + R"(bus\[1\])", prefix + "bus[1]"};
  std::string text = std::string("*SPEF \"IEEE 1481-1998\"\n*DIVIDER ") + divider
                     + "\n*DELIMITER :\n*T_UNIT 1 NS\n*C_UNIT 1 PF\n*R_UNIT 1 OHM\n";
  if (mapped) {
    text += "*NAME_MAP\n";
    for (size_t i = 0; i < names.size(); ++i) {
      text += "*" + std::to_string(i + 1) + " " + names[i] + "\n";
    }
  }
  for (size_t i = 0; i < names.size(); ++i) {
    const auto ref = mapped ? "*" + std::to_string(i + 1) : names[i];
    const auto cap = " 0.0" + std::to_string(i + 3);
    text += "*D_NET " + ref + cap + "\n*CAP\n1 " + ref + ":1" + cap + "\n*END\n";
  }
  TemporarySpef fixture{text};
  spef::SpefReader reader;
  ASSERT_TRUE(reader.read(fixture.path().string()));
  reader.expandName();
  STAI.setTimingInputs({.spef_reader = &reader, .spef_path = fixture.path().string()});
  ASSERT_NO_THROW(STAI.wrapDatabase());
  const auto& nets = STADM.getDatabase().parasitics().nets();
  ASSERT_EQ(nets.size(), 4u);
  EXPECT_FALSE(nets.contains("u[0]/bus[1]"));
  EXPECT_DOUBLE_EQ(nets.at(R"(bus\[0\])").get_lumped_capacitance(), 0.03);
  EXPECT_DOUBLE_EQ(nets.at("bus[0]").get_lumped_capacitance(), 0.04);
  EXPECT_DOUBLE_EQ(nets.at(R"(u\[0\]/bus\[1\])").get_lumped_capacitance(), 0.05);
  EXPECT_DOUBLE_EQ(nets.at(R"(u\[0\]/bus[1])").get_lumped_capacitance(), 0.06);
}

TEST_F(StaNativeAdapterTest, DistinctSpefDeclarationsPreserveLiteralScalarAndBusBit)
{
  checkDistinctSpefNets('/', false);
}

TEST_F(StaNativeAdapterTest, MappedSpefNamesPreserveLiteralHierarchy)
{
  checkDistinctSpefNets('/', true);
}

TEST_F(StaNativeAdapterTest, AlternateSpefDividerPreservesLiteralHierarchy)
{
  checkDistinctSpefNets('.', false);
}

TEST_F(StaNativeAdapterTest, MappedSpefNamesWithAlternateDividerPreserveLiteralHierarchy)
{
  checkDistinctSpefNets('.', true);
}

TEST_F(StaNativeAdapterTest, SpefResolvedNetAliasCollisionFailsBeforeObjectsAreDropped)
{
  eccdb::ConnectivityService connectivity{context};
  static_cast<void>(connectivity.createNet({.name = "bus[0]", .use = eccdb::DesignSignalUse::kSignal}));

  TemporarySpef fixture{kEscapedSpef};
  spef::SpefReader reader;
  ASSERT_TRUE(reader.read(fixture.path().string()));
  reader.expandName();
  auto& interface = ista::STAInterface::getInst();
  eccdb::adapters::bindStaSource(interface, &context, {.spef_reader = &reader, .spef_path = fixture.path().string()});

  EXPECT_THROW(interface.wrapDatabase(), std::runtime_error);
}

TEST_F(StaNativeAdapterTest, BlockTerminalCannotOverwriteAnInstancePinProjection)
{
  eccdb::ConnectivityService connectivity{context};
  static_cast<void>(connectivity.createBlockTerm({.name = "u_src[0]:Q", .use = eccdb::DesignSignalUse::kSignal}));

  TemporarySpef fixture{kEscapedSpef};
  spef::SpefReader reader;
  ASSERT_TRUE(reader.read(fixture.path().string()));
  reader.expandName();
  auto& interface = ista::STAInterface::getInst();
  eccdb::adapters::bindStaSource(interface, &context, {.spef_reader = &reader, .spef_path = fixture.path().string()});

  EXPECT_THROW(interface.wrapDatabase(), std::runtime_error);
}

TEST_F(StaNativeAdapterTest, SemanticLiteralBackslashWinsOverEscapeAliasWhenSpefMatchesExactly)
{
  eccdb::ConnectivityService connectivity{context};
  eccdb::InstanceService instances{context};
  const auto literal_source = instances.create({.name = R"(literal\driver)", .master = master});
  const auto literal_net = connectivity.createNet({.name = R"(literal\leaf)", .use = eccdb::DesignSignalUse::kSignal});
  connectivity.connect(design.netlistStorage().findInstanceTerm(literal_source, output), literal_net);

  TemporarySpef fixture{kLiteralBackslashSpef};
  spef::SpefReader reader;
  ASSERT_TRUE(reader.read(fixture.path().string()));
  reader.expandName();
  auto& interface = ista::STAInterface::getInst();
  eccdb::adapters::bindStaSource(interface, &context, {.spef_reader = &reader, .spef_path = fixture.path().string()});
  ASSERT_NO_THROW(interface.wrapDatabase());

  const auto& timing_nets = ista::DataManager::getInst().getDatabase().network().nets();
  EXPECT_TRUE(timing_nets.contains(R"(literal\leaf)"));
  EXPECT_FALSE(timing_nets.contains("literalleaf"));
  const auto& timing_instances = ista::DataManager::getInst().getDatabase().network().instances();
  EXPECT_TRUE(timing_instances.contains(R"(literal\driver)"));
  EXPECT_FALSE(timing_instances.contains("literaldriver"));
  const auto& timing_pins = ista::DataManager::getInst().getDatabase().network().pins();
  EXPECT_TRUE(timing_pins.contains(R"(literal\driver:Q)"));
}

TEST_F(StaNativeAdapterTest, MixedTermSpellingsDoNotRejectAnUnescapedInstance)
{
  eccdb::InstanceService instances{context};
  static_cast<void>(instances.create({.name = "u_plain", .master = master}));

  TemporarySpef fixture{kMixedTermSpef};
  spef::SpefReader reader;
  ASSERT_TRUE(reader.read(fixture.path().string()));
  reader.expandName();
  auto& interface = ista::STAInterface::getInst();
  eccdb::adapters::bindStaSource(interface, &context, {.spef_reader = &reader, .spef_path = fixture.path().string()});
  ASSERT_NO_THROW(interface.wrapDatabase());

  auto& database = ista::DataManager::getInst().getDatabase();
  EXPECT_TRUE(database.network().instances().contains("u_plain"));
  EXPECT_TRUE(database.network().pins().contains("u_plain:A"));
  EXPECT_TRUE(database.network().pins().contains("u_plain:B[0]"));
}

TEST_F(StaNativeAdapterTest, MissingSpefPreservesRawDefSpellings)
{
  ASSERT_NO_THROW(ista::STAInterface::getInst().wrapDatabase());

  auto& database = ista::DataManager::getInst().getDatabase();
  EXPECT_TRUE(database.network().instances().contains(R"(u_src\[0\])"));
  EXPECT_TRUE(database.network().pins().contains(R"(u_src\[0\]:Q)"));
  EXPECT_TRUE(database.network().nets().contains(R"(bus\[0\])"));
  EXPECT_FALSE(database.network().nets().contains("bus[0]"));
}

}  // namespace

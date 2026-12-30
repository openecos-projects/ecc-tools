// SPDX-License-Identifier: MulanPSL-2.0

#include "RoutedViaFixture.h"

#include <array>
#include <map>
#include <set>
#include <tuple>

#include "DataManager.hpp"
#include "EntityChecker.hpp"
#include "LVSInterface.hpp"
#include "Logger.hpp"
#include "RoutingChecker.hpp"
#include "adapters/ilvs/LVSInterfaceEccdb.h"

namespace ilvs {

struct DataManagerTestAccess
{
  static void buildPhysicalGraph(DataManager& manager) { manager.buildPhysicalGraph(); }
};

}  // namespace ilvs

namespace eccdb::test {

TEST_F(RoutedViaFixture, LvsExpandsRotatedSpecialNetViaArray)
{
  addRoute(true, 2, 3);
  const auto reference = adapters::wrapLvsNetlist(context);
  ilvs::Logger::initInst();
  ilvs::DataManager::initInst();
  struct Cleanup
  {
    ~Cleanup() { LVSI.abortLVS(); }
  } cleanup;
  adapters::bindLvsSource(LVSI, &context, &reference);
  LVSI.wrapDatabase();

  const auto* route = LVSDM.getDatabase().get_def_data().get_physical_graph().getNetRoutingGraph("VDD");
  ASSERT_NE(route, nullptr);
  EXPECT_EQ(route->get_via_shape_idx_pair_list().size(), 6);
  EXPECT_EQ(route->get_routing_shape_list().size(), 12);
}

TEST_F(RoutedViaFixture, LvsRestoresOnlyCollidingWireNamesAndKeepsReferenceTerminals)
{
  addRoute(false, 1, 1);
  auto& netlist = design.netlistStorage();
  const auto output = netlist.createNet({.name = "buffered"});
  netlist.connect(netlist.createBlockTerm({.name = "signal", .direction = DesignBlockTermDirection::kOutput}), output);
  auto reference = adapters::wrapLvsNetlist(context);
  auto& nets = reference.get_net_map();
  nets.erase("signal");
  nets["signal_internal"].set_terminal_name_list({"wrong_inst/A"});
  nets["unrelated_internal"].set_terminal_name_list({"U1/B"});

  ilvs::Logger::initInst();
  ilvs::DataManager::initInst();
  struct Cleanup
  {
    ~Cleanup() { LVSI.abortLVS(); }
  } cleanup;
  adapters::bindLvsSource(LVSI, &context, &reference);
  LVSI.wrapDatabase();

  const auto& logical = LVSDM.getDatabase().get_netlist_data().get_net_map();
  ASSERT_TRUE(logical.contains("signal"));
  EXPECT_EQ(logical.at("signal").get_terminal_name_list(), (std::vector<std::string>{"wrong_inst/A"}));
  EXPECT_TRUE(logical.contains("unrelated_internal"));
  EXPECT_FALSE(logical.contains("signal_internal"));
  EXPECT_TRUE(nets.contains("signal_internal"));
}

TEST_F(RoutedViaFixture, LvsPadRootKeepsExplicitMetalAndClassifiesOnlyIoSupplies)
{
  addRoute(true, 1, 1);
  auto& nl = design.netlistStorage();
  const auto m1 = TechLayerId{tech.findLayer("M1").entity()};
  const auto pad = library.cellMasterStorage().createCellMaster(
      {.name = "IO", .type = LibraryCellMasterType::kPadInOut, .width = 100, .height = 100});
  const auto signal = library.masterTermStorage().createMasterTerm(
      pad, {.name = "P", .direction = LibraryMasterTermDirection::kInOut, .use = LibraryMasterTermUse::kSignal});
  static_cast<void>(library.masterPortStorage().createMasterPort(
      signal, {.layer_clauses = {{.layer = m1, .geometry = {.rects = {{0, 0, 20, 20}}}}}}));
  const auto power = library.masterTermStorage().createMasterTerm(
      pad, {.name = "SUP", .direction = LibraryMasterTermDirection::kInOut, .use = LibraryMasterTermUse::kPower});
  const auto vdd = nl.findSpecialNet("VDD");
  for (const std::string name : {"explicit", "portless"}) {
    const auto id = nl.createInstance({.name = name, .master = pad, .placement_status = DesignPlacementStatus::kFixed});
    const auto net = nl.createNet({.name = name});
    nl.connect(nl.findInstanceTerm(id, signal), net);
    nl.connect(nl.findInstanceTerm(id, power), vdd);
    const auto port = nl.createBlockTerm({.name = name, .direction = DesignBlockTermDirection::kOutput});
    nl.connect(port, net);
    if (name == "explicit") {
      static_cast<void>(nl.createBlockPin(port, {.flags = DesignBlockPinFlag::kHasPlacement,
          .placement_status = DesignPlacementStatus::kFixed, .origin = {200, 200}, .rectangles = {{m1, {0, 0, 10, 10}}}}));
    }
  }
  for (const auto site_class : {LibrarySiteClass::kPad, LibrarySiteClass::kCore}) {
    const std::string name = site_class == LibrarySiteClass::kPad ? "corner" : "core";
    const auto site = library.siteStorage().createSite({.name = name, .width = 10, .height = 10, .site_class = site_class});
    const auto cell = library.cellMasterStorage().createCellMaster(
        {.name = name, .type = LibraryCellMasterType::kEndcapTopLeft, .site = site, .width = 10, .height = 10});
    const auto term = library.masterTermStorage().createMasterTerm(
        cell, {.name = "SUP", .direction = LibraryMasterTermDirection::kInOut, .use = LibraryMasterTermUse::kPower});
    const auto id = nl.createInstance({.name = name, .master = cell, .placement_status = DesignPlacementStatus::kFixed});
    nl.connect(nl.findInstanceTerm(id, term), vdd);
  }
  const auto reference = adapters::wrapLvsNetlist(context);
  ilvs::Logger::initInst();
  ilvs::DataManager::initInst();
  struct Cleanup
  {
    ~Cleanup() { LVSI.abortLVS(); }
  } cleanup;
  adapters::bindLvsSource(LVSI, &context, &reference);
  LVSI.wrapDatabase();
  auto& graph = LVSDM.getDatabase().get_def_data().get_physical_graph();
  EXPECT_EQ(graph.get_io_supply_terminal_set(), (std::set<std::string>{"corner/SUP", "explicit/SUP", "portless/SUP"}));
  for (const std::string name : {"explicit", "portless"}) {
    const auto* route = graph.getNetRoutingGraph(name);
    ASSERT_NE(route, nullptr);
    EXPECT_EQ(route->get_driver_terminal_name(), name + "/P");
    const auto& indices = route->get_terminal_shape_idx_map();
    EXPECT_EQ(indices.at("PIN/" + name) == indices.at(name + "/P"), name == "portless");
  }
}

TEST_F(RoutedViaFixture, LvsPortlessIoRequiresExactlyOneExternalPadPin)
{
  addRoute(true, 1, 1);
  auto& nl = design.netlistStorage();
  const auto m1 = TechLayerId{tech.findLayer("M1").entity()};
  const auto m2 = TechLayerId{tech.findLayer("M2").entity()};
  using PortClass = LibraryMasterPortClass;
  using Use = LibraryMasterTermUse;
  const auto add_pad = [&](const std::string& name, PortClass port_class, Use use, Use upper_use) {
    const auto pad = library.cellMasterStorage().createCellMaster(
        {.name = name, .type = LibraryCellMasterType::kPadInOut, .width = 100, .height = 100});
    const auto add_pin = [&](std::string pin, TechLayerId layer, PortClass kind, Use pin_use) {
      const auto term = library.masterTermStorage().createMasterTerm(
          pad, {.name = pin, .direction = LibraryMasterTermDirection::kInOut, .use = pin_use});
      static_cast<void>(library.masterPortStorage().createMasterPort(
          term, {.port_class = kind, .layer_clauses = {{.layer = layer, .geometry = {.rects = {{0, 0, 20, 20}}}}}}));
      return term;
    };
    const auto signal = add_pin("P", m1, port_class, use);
    const auto other = add_pin("Q", m2, PortClass::kNone, upper_use);
    const auto id = nl.createInstance({.name = name, .master = pad, .placement_status = DesignPlacementStatus::kFixed});
    const auto net = nl.createNet({.name = name});
    nl.connect(nl.findInstanceTerm(id, signal), net);
    nl.connect(nl.createBlockTerm({.name = name, .direction = DesignBlockTermDirection::kOutput}), net);
    if (name == "two_io") {
      nl.connect(nl.createBlockTerm({.name = "extra", .direction = DesignBlockTermDirection::kInput}), net);
    } else if (name == "two_pins") {
      nl.connect(nl.findInstanceTerm(id, other), net);
    }
  };
  add_pad("core", PortClass::kCore, Use::kSignal, Use::kPower);
  add_pad("lower", PortClass::kNone, Use::kSignal, Use::kSignal);
  add_pad("supply", PortClass::kBump, Use::kPower, Use::kSignal);
  add_pad("two_io", PortClass::kBump, Use::kSignal, Use::kSignal);
  add_pad("two_pins", PortClass::kBump, Use::kSignal, Use::kSignal);
  add_pad("bump", PortClass::kBump, Use::kSignal, Use::kSignal);
  add_pad("external", PortClass::kNone, Use::kSignal, Use::kPower);
  const auto reference = adapters::wrapLvsNetlist(context);
  ilvs::Logger::initInst();
  ilvs::DataManager::initInst();
  struct Cleanup
  {
    ~Cleanup() { LVSI.abortLVS(); }
  } cleanup;
  adapters::bindLvsSource(LVSI, &context, &reference);
  LVSI.wrapDatabase();
  auto& graph = LVSDM.getDatabase().get_def_data().get_physical_graph();
  for (const std::string name : {"core", "lower", "supply", "two_io", "two_pins", "bump", "external"}) {
    const auto* route = graph.getNetRoutingGraph(name);
    ASSERT_NE(route, nullptr);
    EXPECT_EQ(route->get_terminal_shape_idx_map().contains("PIN/" + name), name == "bump" || name == "external") << name;
  }
}

TEST_F(RoutedViaFixture, LvsPlacedObstructionsExcludePinMetalAndDetectUnconnectedSignalPinShorts)
{
  addRoute(true, 1, 1);
  auto& nl = design.netlistStorage();
  const auto m1 = TechLayerId{tech.findLayer("M1").entity()};
  const auto cell = library.cellMasterStorage().createCellMaster({.name = "BUF", .width = 100, .height = 100});
  library.cellMasterStorage().setObs(cell, {.layer_clauses = {{.layer = m1, .geometry = {.rects = {{0, 0, 100, 20}}}}}});
  const auto add_pin = [&](std::string name, int x, LibraryMasterTermUse use) {
    const auto pin = library.masterTermStorage().createMasterTerm(
        cell, {.name = name, .direction = LibraryMasterTermDirection::kInput, .use = use});
    static_cast<void>(library.masterPortStorage().createMasterPort(
        pin, {.layer_clauses = {{.layer = m1, .geometry = {.rects = {{x, 0, x + 20, 20}}}}}}));
    return pin;
  };
  const auto connected = add_pin("A", 0, LibraryMasterTermUse::kSignal);
  add_pin("B", 20, LibraryMasterTermUse::kSignal);
  add_pin("VDD", 40, LibraryMasterTermUse::kPower);
  const auto id = nl.createInstance({.name = "U", .master = cell, .origin = {1000, 2000}, .orientation = DesignOrientation::kS,
                                     .placement_status = DesignPlacementStatus::kFixed});
  static_cast<void>(nl.createInstance({.name = "unplaced", .master = cell}));
  nl.connect(nl.findInstanceTerm(id, connected), nl.createNet({.name = "A"}));
  const auto intruder = nl.findSpecialNet("VDD");
  auto& routing = design.routingStorage();
  for (const int x : {1005, 1065}) {
    static_cast<void>(routing.appendNetShape(intruder, DesignNetRectangle{
        .layer = TechRoutingLayerId{m1.entity()}, .rectangle = {x, 2085, x + 5, 2095}}));
  }
  const auto reference = adapters::wrapLvsNetlist(context);
  ilvs::Logger::initInst();
  ilvs::DataManager::initInst();
  struct Cleanup
  {
    ~Cleanup() { LVSI.abortLVS(); }
  } cleanup;
  adapters::bindLvsSource(LVSI, &context, &reference);
  LVSI.wrapDatabase();
  auto& graph = LVSDM.getDatabase().get_def_data().get_physical_graph();
  std::set<std::pair<int, int>> ranges;
  for (const auto& obs : graph.get_obstacle_shape_list()) {
    EXPECT_EQ(graph.get_obs_instance_name(obs.obs_instance_id), "U");
    EXPECT_EQ(obs.shape.get_layer_idx(), static_cast<int32_t>(m1.packed()));
    EXPECT_EQ(obs.shape.get_ll_y(), 2080);
    EXPECT_EQ(obs.shape.get_ur_y(), 2100);
    ranges.emplace(obs.shape.get_ll_x(), obs.shape.get_ur_x());
  }
  EXPECT_EQ(ranges, (std::set<std::pair<int, int>>{{1000, 1040}, {1060, 1080}}));
  LVSDM.getConfig().thread_number = 1;
  ilvs::DataManagerTestAccess::buildPhysicalGraph(LVSDM);
  const auto& markers = graph.get_short_marker_list();
  ASSERT_EQ(markers.size(), 2);
  for (const auto& marker : markers) {
    EXPECT_TRUE(marker.is_obstacle_short());
  }
}

class LvsSplitNetTest : public RoutedViaFixture, public testing::WithParamInterface<std::tuple<DesignSignalUse, DesignSignalUse>>
{
};

TEST_P(LvsSplitNetTest, KeepsRegularMetalVisibleToObstacleChecks)
{
  addRoute(true, 1, 1);
  const auto [regular_use, special_use] = GetParam();
  auto& nets = design.netlistStorage();
  const auto layer = TechLayerId{tech.findLayer("M1").entity()};
  const auto cell = library.cellMasterStorage().createCellMaster({.name = "MACRO", .width = 100, .height = 100});
  library.cellMasterStorage().setObs(cell, {.layer_clauses = {{.layer = layer, .geometry = {.rects = {{0, 0, 100, 100}}}}}});
  static_cast<void>(nets.createInstance({.name = "U", .master = cell, .origin = {1000, 1000},
                                         .placement_status = DesignPlacementStatus::kPlaced}));
  const auto regular = nets.createNet({.name = "split", .use = regular_use});
  const auto special = nets.createSpecialNet({.name = "split", .use = special_use});
  const auto input = nets.createBlockTerm({.name = "I", .direction = DesignBlockTermDirection::kInput});
  nets.connect(input, special);
  static_cast<void>(nets.createBlockPin(input, {.flags = DesignBlockPinFlag::kHasPlacement,
                                               .placement_status = DesignPlacementStatus::kFixed,
                                               .origin = {800, 1050},
                                               .rectangles = {{layer, {0, 0, 10, 10}}}}));
  RoutingService routing(context);
  const auto wire = routing.createWire({.net = regular});
  static_cast<void>(routing.createShape(wire, {.wire = wire, .layer = TechRoutingLayerId{layer.entity()},
      .geometry = DesignRouteSegment{.begin = {.position = {800, 1050}}, .end = {.position = {1200, 1050}}}}));

  const auto reference = adapters::wrapLvsNetlist(context);
  ilvs::Logger::initInst();
  ilvs::DataManager::initInst();
  struct Cleanup
  {
    ~Cleanup() { LVSI.abortLVS(); }
  } cleanup;
  adapters::bindLvsSource(LVSI, &context, &reference);
  LVSI.wrapDatabase();
  auto& graph = LVSDM.getDatabase().get_def_data().get_physical_graph();
  const auto* route = graph.getNetRoutingGraph("split");
  ASSERT_NE(route, nullptr);
  EXPECT_EQ(route->get_routing_shape_list().size(), 2U);
  EXPECT_EQ(route->get_terminal_routing_shape_num(), 1);
  LVSDM.getConfig().thread_number = 1;
  ilvs::DataManagerTestAccess::buildPhysicalGraph(LVSDM);
  ASSERT_EQ(graph.get_short_marker_list().size(), 1U);
  EXPECT_TRUE(graph.get_short_marker_list().front().is_obstacle_short());
}

INSTANTIATE_TEST_SUITE_P(SignalAndPower, LvsSplitNetTest,
                         testing::Combine(testing::Values(DesignSignalUse::kSignal, DesignSignalUse::kPower),
                                          testing::Values(DesignSignalUse::kSignal, DesignSignalUse::kPower)));

TEST_F(RoutedViaFixture, LvsConcaveObstructionPreservesTheRoutingChannel)
{
  addRoute(true, 1, 1);
  auto& nl = design.netlistStorage();
  const auto m1 = TechLayerId{tech.findLayer("M1").entity()};
  const auto cell = library.cellMasterStorage().createCellMaster({.name = "MACRO", .width = 100, .height = 100});
  const Polygon outline{.points = {{0, 0}, {100, 0}, {100, 20}, {20, 20}, {20, 100}, {0, 100}}};
  library.cellMasterStorage().setObs(cell, {.layer_clauses = {{.layer = m1, .geometry = {.polygons = {outline}}}}});
  static_cast<void>(nl.createInstance({.name = "U", .master = cell, .origin = {1000, 2000},
                                      .placement_status = DesignPlacementStatus::kPlaced}));
  static_cast<void>(design.routingStorage().appendNetShape(
      nl.findSpecialNet("VDD"), DesignNetRectangle{.layer = TechRoutingLayerId{m1.entity()}, .rectangle = {1050, 2050, 1060, 2060}}));
  const auto reference = adapters::wrapLvsNetlist(context);
  ilvs::Logger::initInst();
  ilvs::DataManager::initInst();
  struct Cleanup
  {
    ~Cleanup() { LVSI.abortLVS(); }
  } cleanup;
  adapters::bindLvsSource(LVSI, &context, &reference);
  LVSI.wrapDatabase();
  auto& graph = LVSDM.getDatabase().get_def_data().get_physical_graph();
  ASSERT_EQ(graph.get_obstacle_shape_list().size(), 2U);
  LVSDM.getConfig().thread_number = 1;
  ilvs::DataManagerTestAccess::buildPhysicalGraph(LVSDM);
  EXPECT_TRUE(graph.get_short_marker_list().empty());
}

TEST_F(RoutedViaFixture, LvsUnmodeledRoutingCannotCertifySignalConnectivity)
{
  addRoute(true, 1, 1);
  auto& nets = design.netlistStorage();
  const auto layer = TechLayerId{tech.findLayer("M1").entity()};
  const auto add_io = [&](DesignNetId net, std::string name, DesignBlockTermDirection direction, int x) {
    const auto port = nets.createBlockTerm({.name = name, .direction = direction});
    nets.connect(port, net);
    static_cast<void>(nets.createBlockPin(port, {.flags = DesignBlockPinFlag::kHasPlacement,
                                                 .placement_status = DesignPlacementStatus::kFixed,
                                                 .origin = {x, 1000},
                                                 .rectangles = {{layer, {0, 0, 10, 10}}}}));
  };
  constexpr auto unmodeled = DesignNetFlag::kUnmodeledRouting;
  static_cast<void>(nets.createNet({.name = "empty", .flags = unmodeled}));
  static_cast<void>(nets.createNet({.name = "supply", .use = DesignSignalUse::kPower, .flags = unmodeled}));
  static_cast<void>(nets.createSpecialNet({.name = "special", .use = DesignSignalUse::kSignal, .flags = unmodeled}));
  const auto single = nets.createNet({.name = "single", .flags = unmodeled});
  add_io(single, "SINGLE", DesignBlockTermDirection::kInput, 100);
  int x = 200;
  for (const std::string name : {"connected", "unmodeled", "partial"}) {
    const auto net = nets.createNet({.name = name, .flags = name == "connected" ? 0U : unmodeled});
    add_io(net, name + "_source", DesignBlockTermDirection::kInput, x);
    add_io(net, name + "_load", DesignBlockTermDirection::kOutput, x);
    if (name == "partial") add_io(net, "isolated", DesignBlockTermDirection::kOutput, x + 50);
    x += 100;
  }
  static_cast<void>(nets.createSpecialNet({.name = R"(ground\[0\])", .use = DesignSignalUse::kGround, .flags = unmodeled}));
  // A terminal can be bound to both NETS and SPECIALNETS. LVS must report it exactly once.
  const auto shared = nets.createNet({.name = "shared"});
  const auto trunk = nets.createSpecialNet({.name = "shared", .use = DesignSignalUse::kSignal, .flags = unmodeled});
  add_io(shared, "SHARED", DesignBlockTermDirection::kInput, 700);
  nets.connect(nets.findBlockTerm("SHARED"), trunk);
  // The DEF bus escape must resolve to the same physical net in both sections.
  const auto escaped = nets.createNet({.name = R"(shared\[0\])"});
  const auto escaped_trunk = nets.createSpecialNet({.name = R"(shared\[0\])", .use = DesignSignalUse::kSignal, .flags = unmodeled});
  add_io(escaped, "BUS", DesignBlockTermDirection::kInput, 800);
  nets.connect(nets.findBlockTerm("BUS"), escaped_trunk);
  const auto modeled = nets.createNet({.name = "modeled"});
  const auto modeled_trunk = nets.createSpecialNet({.name = "modeled", .use = DesignSignalUse::kSignal});
  add_io(modeled, "REGULAR", DesignBlockTermDirection::kInput, 900);
  add_io(modeled_trunk, "SPECIAL", DesignBlockTermDirection::kOutput, 900);
  static_cast<void>(nets.createSpecialNet({.name = "decoration", .use = DesignSignalUse::kSignal}));
  const auto floating = nets.createNet({.name = "floating", .flags = unmodeled});
  for (const std::string name : {"A", "B"}) {
    nets.connect(nets.createBlockTerm({.name = name, .direction = DesignBlockTermDirection::kOutput}), floating);
  }
  const auto cell = library.cellMasterStorage().createCellMaster({.name = "BUF", .width = 100, .height = 100});
  const auto pin = library.masterTermStorage().createMasterTerm(
      cell, {.name = "A", .direction = LibraryMasterTermDirection::kInput, .use = LibraryMasterTermUse::kSignal});
  const auto instance = nets.createInstance({.name = "U", .master = cell, .placement_status = DesignPlacementStatus::kFixed});
  const auto special_pin = nets.createSpecialNet({.name = "special_pin", .use = DesignSignalUse::kSignal, .flags = unmodeled});
  nets.connect(nets.findInstanceTerm(instance, pin), special_pin);
  // Supply the corresponding logical names and connections independently of DEF sections.
  auto reference = adapters::wrapLvsNetlist(context);
  auto& logical = reference.get_net_map();
  logical.erase(R"(shared\[0\])");
  logical["shared[0]"].set_terminal_name_list({"PIN/BUS"});
  logical["modeled"].set_terminal_name_list({"PIN/REGULAR", "PIN/SPECIAL"});
  logical["special_pin"].set_terminal_name_list({"U/A"});
  logical.try_emplace("special");
  ilvs::Logger::initInst();
  ilvs::DataManager::initInst();
  struct Cleanup
  {
    ~Cleanup() { LVSI.abortLVS(); }
  } cleanup;
  adapters::bindLvsSource(LVSI, &context, &reference);
  LVSI.wrapDatabase();
  auto& def_data = LVSDM.getDatabase().get_def_data();
  EXPECT_EQ(def_data.get_net_map().at("shared").get_terminal_name_list(), (std::vector<std::string>{"PIN/SHARED"}));
  EXPECT_EQ(def_data.get_net_map().at("shared[0]").get_terminal_name_list(), (std::vector<std::string>{"PIN/BUS"}));
  EXPECT_FALSE(def_data.get_net_map().contains(R"(shared\[0\])"));
  auto& graph = def_data.get_physical_graph();
  EXPECT_TRUE(graph.get_ground_net_name_set().contains(R"(ground\[0\])"));
  EXPECT_EQ(graph.getNetRoutingGraph(R"(shared\[0\])"), nullptr);
  ASSERT_NE(graph.getNetRoutingGraph("shared[0]"), nullptr);
  EXPECT_TRUE(graph.getNetRoutingGraph("shared[0]")->has_unmodeled_routing());
  EXPECT_FALSE(def_data.get_net_map().contains("decoration"));
  ilvs::EntityChecker::initInst();
  LVSEC.check();
  EXPECT_EQ(LVSDM.getDatabase().get_summary().ec_summary.net_difference_num, 0);
  LVSDM.getConfig().thread_number = 2;
  ilvs::DataManagerTestAccess::buildPhysicalGraph(LVSDM);
  ilvs::RoutingChecker::initInst();
  LVSRC.check();
  const auto& summary = LVSDM.getDatabase().get_summary().rc_summary;
  EXPECT_EQ(summary.open_net_num, 9);
  std::map<std::string, std::vector<std::string>> opens;
  for (const auto& violation : summary.violation_list) {
    EXPECT_EQ(violation.get_violation_type(), ilvs::ViolationType::kRoutingOpen);
    opens.emplace(violation.get_net_name(), violation.get_terminal_name_list());
  }
  EXPECT_EQ(opens, (std::map<std::string, std::vector<std::string>>{
                       {"empty", {"UNMODELED_DEF_ROUTING"}}, {"special", {"UNMODELED_DEF_ROUTING"}}, {"single", {"PIN/SINGLE"}},
                       {"unmodeled", {"PIN/unmodeled_load"}}, {"partial", {"PIN/isolated"}},
                       {"shared", {"PIN/SHARED"}}, {"shared[0]", {"PIN/BUS"}},
                       {"floating", {"PIN/A", "PIN/B"}}, {"special_pin", {"U/A"}}}));
}

TEST_F(RoutedViaFixture, LvsSkipsOnlyTheJumpIntoVirtualPoints)
{
  addRoute(true, 1, 1);
  const auto layer = TechRoutingLayerId{tech.findLayer("M1").entity()};
  RoutingService routing(context);
  for (const int y : {500, 1500}) {
    const auto net = design.netlistStorage().createNet({.name = y == 500 ? "horizontal" : "diagonal"});
    const auto wire = routing.createWire({.net = net});
    const auto segment = [&](DesignWirePoint begin, DesignWirePoint end) {
      static_cast<void>(routing.createShape(wire, {.wire = wire, .layer = layer, .geometry = DesignRouteSegment{begin, end}}));
    };
    const DesignWirePoint jump{.position = {2000, y}, .flags = DesignWirePointFlag::kVirtual};
    const int start_y = y == 500 ? y : 1000;
    segment({.position = {100, start_y}}, {.position = {300, start_y}});
    if (y != start_y) {
      const DesignWirePoint detour{.position = {2500, y}, .flags = DesignWirePointFlag::kVirtual};
      static_cast<void>(routing.createShape(wire, {.wire = wire, .layer = layer, .geometry = DesignRoutePoint{detour}}));
    }
    static_cast<void>(routing.createShape(wire, {.wire = wire, .layer = layer, .geometry = DesignRoutePoint{jump}}));
    segment(jump, {.position = {2200, y}});
    static_cast<void>(routing.createShape(wire, {.wire = wire, .layer = layer, .geometry = DesignRoutePatch{
        .anchor = {.position = {2200, y}}, .rectangle = {2180, y - 20, 2220, y + 20}}}));
  }
  // A real conductor in the gap must not short to the virtual horizontal span.
  static_cast<void>(design.routingStorage().appendNetShape(
      design.netlistStorage().findSpecialNet("VDD"), DesignNetRectangle{.layer = layer, .rectangle = {950, 480, 1050, 520}}));
  const auto reference = adapters::wrapLvsNetlist(context);
  ilvs::Logger::initInst();
  ilvs::DataManager::initInst();
  struct Cleanup
  {
    ~Cleanup() { LVSI.abortLVS(); }
  } cleanup;
  adapters::bindLvsSource(LVSI, &context, &reference);
  LVSI.wrapDatabase();
  for (const int y : {500, 1500}) {
    const auto* route = LVSDM.getDatabase().get_def_data().get_physical_graph().getNetRoutingGraph(y == 500 ? "horizontal" : "diagonal");
    ASSERT_NE(route, nullptr);
    ASSERT_EQ(route->get_routing_shape_list().size(), 3U);
    std::set<std::array<int, 4>> boxes;
    for (const auto& shape : route->get_routing_shape_list()) {
      const auto& box = shape.get_shape();
      boxes.insert({box.get_ll_x(), box.get_ll_y(), box.get_ur_x(), box.get_ur_y()});
    }
    const int start_y = y == 500 ? y : 1000;
    EXPECT_EQ(boxes, (std::set<std::array<int, 4>>{{80, start_y - 20, 320, start_y + 20},
                                                   {1980, y - 20, 2220, y + 20}, {2180, y - 20, 2220, y + 20}}));
  }
  LVSDM.getConfig().thread_number = 2;
  ilvs::DataManagerTestAccess::buildPhysicalGraph(LVSDM);
  ilvs::RoutingChecker::initInst();
  LVSRC.check();
  const auto& summary = LVSDM.getDatabase().get_summary().rc_summary;
  EXPECT_EQ(summary.open_net_num, 0);
  EXPECT_EQ(summary.short_net_num, 0);
}

TEST_F(RoutedViaFixture, LvsStillRejectsPhysicalDiagonalsAfterVirtualPoints)
{
  addRoute(true, 1, 1);
  const auto layer = TechRoutingLayerId{tech.findLayer("M1").entity()};
  RoutingService routing(context);
  const auto wire = routing.createWire({.net = design.netlistStorage().createNet({.name = "diagonal"})});
  static_cast<void>(routing.createShape(wire, {.wire = wire, .layer = layer, .geometry = DesignRouteSegment{
      .begin = {.position = {0, 0}, .flags = DesignWirePointFlag::kVirtual}, .end = {.position = {100, 100}}}}));
  const auto reference = adapters::wrapLvsNetlist(context);
  ilvs::Logger::initInst();
  ilvs::DataManager::initInst();
  struct Cleanup
  {
    ~Cleanup() { LVSI.abortLVS(); }
  } cleanup;
  adapters::bindLvsSource(LVSI, &context, &reference);
  EXPECT_THROW(LVSI.wrapDatabase(), std::invalid_argument);
}

TEST_F(RoutedViaFixture, LvsReferenceExcludesConstantAndInferredSuppliesButPreservesMixedSignalNets)
{
  auto& nets = design.netlistStorage();
  const auto cell = library.cellMasterStorage().createCellMaster({.name = "BUF", .width = 100, .height = 100});
  const auto add_term = [&](const std::string& name, LibraryMasterTermUse use) {
    return library.masterTermStorage().createMasterTerm(cell, {.name = name, .direction = LibraryMasterTermDirection::kInput, .use = use});
  };
  const auto a = add_term("A", LibraryMasterTermUse::kSignal);
  const auto vdd = add_term("VDD", LibraryMasterTermUse::kPower);
  const auto bad = add_term("VDD_BAD", LibraryMasterTermUse::kPower);
  const auto u = nets.createInstance({.name = "u0", .master = cell});
  const auto zero = nets.createNet({.name = "__ecc_verilog_constant_0", .use = DesignSignalUse::kGround});
  const auto one = nets.createNet({.name = "__ecc_verilog_constant_1", .use = DesignSignalUse::kPower});
  nets.connect(nets.createBlockTerm({.name = "OUT_CONST", .direction = DesignBlockTermDirection::kOutput, .use = DesignSignalUse::kSignal}), zero);
  nets.connect(nets.createBlockTerm({.name = "OUT_ONE", .direction = DesignBlockTermDirection::kOutput}), one);
  const auto external = nets.createNet({.name = "VDD_EXT", .use = DesignSignalUse::kSignal});
  nets.connect(nets.createBlockTerm({.name = "VDD_EXT", .direction = DesignBlockTermDirection::kInOut, .use = DesignSignalUse::kSignal}), external);
  nets.connect(nets.findInstanceTerm(u, vdd), external);
  const auto mixed = nets.createNet({.name = "n_mixed_bad", .use = DesignSignalUse::kSignal});
  nets.connect(nets.findInstanceTerm(u, a), mixed);
  nets.connect(nets.findInstanceTerm(u, bad), mixed);
  const auto reference = adapters::wrapLvsNetlist(context);
  const auto& logical = reference.get_net_map();
  EXPECT_FALSE(logical.contains("__ecc_verilog_constant_0"));
  EXPECT_FALSE(logical.contains("__ecc_verilog_constant_1"));
  EXPECT_FALSE(logical.contains("VDD_EXT"));
  EXPECT_TRUE(logical.contains("n_mixed_bad"));
  const auto& types = reference.get_terminal_connect_type_map();
  EXPECT_FALSE(types.contains("PIN/OUT_CONST"));
  EXPECT_FALSE(types.contains("PIN/OUT_ONE"));
  EXPECT_EQ(types.at("PIN/VDD_EXT"), ilvs::ConnectType::kPower);
  EXPECT_EQ(types.at("u0/VDD"), ilvs::ConnectType::kPower);
  EXPECT_EQ(reference.get_pg_terminal_net_map().at("u0/VDD"), "VDD_EXT");
}

TEST_F(RoutedViaFixture, LvsDefFiltersRegularRailsAndRespectsSpecialNetUse)
{
  addRoute(true, 1, 1);
  auto& nets = design.netlistStorage();
  const auto cell = library.cellMasterStorage().createCellMaster({.name = "BUF", .width = 100, .height = 100});
  const auto add_term = [&](const std::string& name, LibraryMasterTermUse use) {
    return library.masterTermStorage().createMasterTerm(cell, {.name = name, .direction = LibraryMasterTermDirection::kInput, .use = use});
  };
  const auto vdd = add_term("VDD", LibraryMasterTermUse::kPower);
  const auto vss = add_term("VSS", LibraryMasterTermUse::kGround);
  const auto tap = add_term("TAP", LibraryMasterTermUse::kPower);
  const auto untyped = add_term("UNTYPED", LibraryMasterTermUse::kPower);
  const auto u = nets.createInstance({.name = "u0", .master = cell, .placement_status = DesignPlacementStatus::kFixed});
  const auto supply = nets.createNet({.name = "VDD_REG", .use = DesignSignalUse::kPower});
  nets.connect(nets.createBlockTerm({.name = "VDD_REG", .direction = DesignBlockTermDirection::kInput}), supply);
  nets.connect(nets.findInstanceTerm(u, vdd), supply);
  nets.connect(nets.findInstanceTerm(u, vss), nets.createNet({.name = "VSS_REG", .use = DesignSignalUse::kGround}));
  nets.connect(nets.findInstanceTerm(u, tap), nets.createSpecialNet({.name = "control", .use = DesignSignalUse::kSignal}));
  nets.connect(nets.findInstanceTerm(u, untyped), nets.createSpecialNet({.name = "VDD_REG", .flags = DesignNetFlag::kUnmodeledRouting}));
  const auto reference = adapters::wrapLvsNetlist(context);
  ilvs::Logger::initInst();
  ilvs::DataManager::initInst();
  struct Cleanup
  {
    ~Cleanup() { LVSI.abortLVS(); }
  } cleanup;
  adapters::bindLvsSource(LVSI, &context, &reference);
  LVSI.wrapDatabase();
  auto& physical = LVSDM.getDatabase().get_def_data();
  EXPECT_FALSE(physical.get_net_map().contains("VDD_REG"));
  EXPECT_FALSE(physical.get_net_map().contains("VSS_REG"));
  EXPECT_TRUE(physical.get_net_map().contains("control"));
  EXPECT_EQ(physical.get_terminal_connect_type_map().at("PIN/VDD_REG"), ilvs::ConnectType::kPower);
  EXPECT_EQ(physical.get_terminal_connect_type_map().at("u0/VDD"), ilvs::ConnectType::kPower);
  EXPECT_EQ(physical.get_terminal_connect_type_map().at("u0/UNTYPED"), ilvs::ConnectType::kPower);
  auto& graph = physical.get_physical_graph();
  EXPECT_TRUE(graph.get_power_net_name_set().contains("VDD_REG"));
  EXPECT_TRUE(graph.get_ground_net_name_set().contains("VSS_REG"));
  EXPECT_EQ(graph.get_power_instance_pin_net_map().at("u0/VDD"), "VDD_REG");
  EXPECT_EQ(graph.get_ground_instance_pin_net_map().at("u0/VSS"), "VSS_REG");
  EXPECT_FALSE(graph.get_power_instance_pin_net_map().contains("u0/TAP"));
  const auto* route = graph.getNetRoutingGraph("VDD_REG");
  ASSERT_NE(route, nullptr);
  EXPECT_TRUE(route->get_driver_terminal_name().empty());
  EXPECT_FALSE(route->has_unmodeled_routing());
}

TEST_F(RoutedViaFixture, LvsAcceptsOnlyUnambiguousSupplyAliasesWithTheSameInstancePins)
{
  addRoute(true, 1, 1);
  const auto cell = library.cellMasterStorage().createCellMaster({.name = "BUF", .width = 100, .height = 100});
  const auto term = library.masterTermStorage().createMasterTerm(
      cell, {.name = "VDD", .direction = LibraryMasterTermDirection::kInput, .use = LibraryMasterTermUse::kPower});
  DesignStore reference_design{tech.techRegistry(), library.libraryRegistry()};
  DatabaseContext reference_context{tech, library, reference_design};
  auto& logical = reference_design.netlistStorage();
  auto& physical = design.netlistStorage();
  const auto a = logical.createNet({.name = "rail", .use = DesignSignalUse::kPower});
  logical.setNetAliases(a, {{"rail", "VDD[0]", "split"}});
  static_cast<void>(physical.createNet({.name = R"(VDD\[0\])", .use = DesignSignalUse::kPower}));
  const auto b = physical.createSpecialNet({.name = R"(VDD\[0\])", .use = DesignSignalUse::kPower});
  for (const std::string name : {"U1", "U2"}) {
    const auto l = logical.createInstance({.name = name, .master = cell});
    const auto p = physical.createInstance({.name = name, .master = cell});
    logical.connect(logical.findInstanceTerm(l, term), a);
    physical.connect(physical.findInstanceTerm(p, term), b);
  }
  const auto reference = adapters::wrapLvsNetlist(reference_context);
  ilvs::Logger::initInst();
  ilvs::DataManager::initInst();
  struct Cleanup
  {
    ~Cleanup() { LVSI.abortLVS(); }
  } cleanup;
  adapters::bindLvsSource(LVSI, &context, &reference);
  LVSI.wrapDatabase();
  auto& db = LVSDM.getDatabase();
  auto& def = db.get_def_data();
  auto& bindings = def.get_pg_terminal_net_map();
  EXPECT_TRUE(def.get_physical_graph().get_power_net_name_set().contains(R"(VDD\[0\])"));
  EXPECT_EQ(def.get_physical_graph().getNetRoutingGraph("VDD[0]"), nullptr);
  EXPECT_EQ(bindings.at("U1/VDD"), "VDD[0]");
  ilvs::EntityChecker::initInst();
  const auto differences = [&] {
    LVSEC.check();
    return db.get_summary().ec_summary.net_difference_num;
  };
  EXPECT_EQ(differences(), 0);
  bindings["U2/VDD"] = "split";
  EXPECT_EQ(differences(), 1);
  bindings["U2/VDD"] = "rail";
  EXPECT_EQ(differences(), 1);
  bindings["U2/VDD"] = "VDD[0]";
  bindings["EXTRA/VDD"] = "VDD[0]";
  EXPECT_EQ(differences(), 1);
  bindings.erase("EXTRA/VDD");
  def.get_terminal_connect_type_map()["U2/VDD"] = ilvs::ConnectType::kGround;
  EXPECT_EQ(differences(), 1);
  def.get_terminal_connect_type_map()["U2/VDD"] = ilvs::ConnectType::kPower;
  db.get_netlist_data().get_net_alias_map()["unrelated"] = {"VDD[0]"};
  EXPECT_EQ(differences(), 1);
}

TEST_F(RoutedViaFixture, LvsComparesInstanceMastersAndReferenceSupplyBindings)
{
  addRoute(true, 1, 1);
  const auto gate = [&](std::string name) {
    const auto cell = library.cellMasterStorage().createCellMaster({.name = name, .width = 100, .height = 100});
    const auto pin = library.masterTermStorage().createMasterTerm(
        cell, {.name = "VDD", .direction = LibraryMasterTermDirection::kInOut, .use = LibraryMasterTermUse::kPower});
    return std::pair{cell, pin};
  };
  const auto nand = gate("NAND2");
  const auto nor = gate("NOR2");
  DesignStore reference_design{tech.techRegistry(), library.libraryRegistry()};
  DatabaseContext reference_context{tech, library, reference_design};
  auto& logical = reference_design.netlistStorage();
  auto& physical = design.netlistStorage();
  const auto a = logical.createNet({.name = "VDD_A", .use = DesignSignalUse::kPower});
  const auto b = physical.createSpecialNet({.name = "VDD_B", .use = DesignSignalUse::kPower});
  for (const std::string name : {"U1", "U2", "U3"}) {
    const auto& master = name == "U1" ? nor : nand;
    const auto ls = logical.createInstance({.name = name, .master = nand.first});
    const auto ps = physical.createInstance({.name = name, .master = master.first});
    if (name != "U3") logical.connect(logical.findInstanceTerm(ls, nand.second), a);
    if (name != "U2") physical.connect(physical.findInstanceTerm(ps, master.second), b);
  }
  logical.connect(logical.createBlockTerm({.name = "VDD"}), a);
  physical.connect(physical.createBlockTerm({.name = "VDD"}), b);
  const auto reference = adapters::wrapLvsNetlist(reference_context);
  ilvs::Logger::initInst();
  ilvs::DataManager::initInst();
  struct Cleanup
  {
    ~Cleanup() { LVSI.abortLVS(); }
  } cleanup;
  adapters::bindLvsSource(LVSI, &context, &reference);
  LVSI.wrapDatabase();
  ilvs::EntityChecker::initInst();
  LVSEC.check();
  const auto& summary = LVSDM.getDatabase().get_summary().ec_summary;
  EXPECT_EQ(summary.instance_difference_num, 1);
  EXPECT_EQ(summary.net_difference_num, 1);
  ASSERT_EQ(summary.violation_list.size(), 2U);
  const auto& master = summary.violation_list[0];
  EXPECT_EQ(master.get_violation_type(), ilvs::ViolationType::kInstance);
  EXPECT_EQ(master.get_instance_name(), "U1");
  EXPECT_EQ(master.get_terminal_name_list(), (std::vector<std::string>{"NETLIST/NAND2", "DEF/NOR2"}));
  const auto& pg = summary.violation_list[1];
  EXPECT_EQ(pg.get_violation_type(), ilvs::ViolationType::kNet);
  EXPECT_EQ(pg.get_net_name(), "VDD_A");
  EXPECT_EQ(pg.get_terminal_name_list(), (std::vector<std::string>{"NETLIST/U1/VDD", "DEF/U1/VDD:VDD_B", "NETLIST/U2/VDD"}));
  LVSDM.getDatabase().get_def_data().get_pg_terminal_net_map().clear();
  LVSEC.check();
  EXPECT_EQ(summary.net_difference_num, 0);
}

TEST_F(RoutedViaFixture, LvsSupplyClassificationHonorsClockAndSpecialUseBeforePinInference)
{
  addRoute(true, 1, 1);
  auto& nets = design.netlistStorage();
  const auto cell = library.cellMasterStorage().createCellMaster({.name = "BUF", .width = 100, .height = 100});
  const auto add_term = [&](const std::string& name, LibraryMasterTermUse use) {
    return library.masterTermStorage().createMasterTerm(cell, {.name = name, .direction = LibraryMasterTermDirection::kInput, .use = use});
  };
  const auto clock = add_term("CLK", LibraryMasterTermUse::kPower);
  add_term("VSS", LibraryMasterTermUse::kGround);
  const auto vdd = add_term("SUP", LibraryMasterTermUse::kPower);
  const auto tap = add_term("TAP", LibraryMasterTermUse::kGround);
  const auto u = nets.createInstance({.name = "u0", .master = cell});
  nets.connect(nets.findInstanceTerm(u, clock), nets.createNet({.name = "clk", .use = DesignSignalUse::kClock}));
  nets.addSpecialNetWildcard(nets.createSpecialNet({.name = "return"}), "VSS");
  const auto rail = nets.createNet({.name = "VDD", .use = DesignSignalUse::kSignal});
  nets.connect(nets.findInstanceTerm(u, vdd), rail);
  nets.connect(nets.createBlockTerm({.name = "UNTYPED"}), rail);
  const auto mixed = nets.createSpecialNet({.name = "mixed"});
  nets.connect(nets.findInstanceTerm(u, tap), mixed);
  nets.connect(nets.createBlockTerm({.name = "DATA", .use = DesignSignalUse::kSignal}), mixed);
  const auto reference = adapters::wrapLvsNetlist(context);
  EXPECT_TRUE(reference.get_net_map().contains("clk"));
  EXPECT_TRUE(reference.get_net_map().contains("mixed"));
  EXPECT_FALSE(reference.get_net_map().contains("return"));
  EXPECT_FALSE(reference.get_net_map().contains("VDD"));
  EXPECT_EQ(reference.get_terminal_connect_type_map().at("u0/VSS"), ilvs::ConnectType::kGround);
  EXPECT_EQ(reference.get_pg_terminal_net_map().at("PIN/UNTYPED"), "VDD");
}

TEST_F(RoutedViaFixture, LvsRefusesDistinctRawSignalAndPowerNamesThatDecodeToOneGraph)
{
  addRoute(true, 1, 1);
  auto& nets = design.netlistStorage();
  static_cast<void>(nets.createNet({.name = R"(a\/b)"}));
  static_cast<void>(nets.createSpecialNet({.name = "a/b", .use = DesignSignalUse::kPower}));
  const auto reference = adapters::wrapLvsNetlist(context);
  ilvs::Logger::initInst();
  ilvs::DataManager::initInst();
  struct Cleanup
  {
    ~Cleanup() { LVSI.abortLVS(); }
  } cleanup;
  adapters::bindLvsSource(LVSI, &context, &reference);
  EXPECT_THROW(LVSI.wrapDatabase(), std::runtime_error);
}

TEST_F(RoutedViaFixture, LvsPinlessRailStillBlocksAliasCollapseAndWildcardSignalKeepsItsIdentity)
{
  addRoute(true, 1, 1);
  const auto cell = library.cellMasterStorage().createCellMaster({.name = "BUF", .width = 100, .height = 100});
  const auto pin = library.masterTermStorage().createMasterTerm(
      cell, {.name = "VDD", .direction = LibraryMasterTermDirection::kInput, .use = LibraryMasterTermUse::kPower});
  auto& physical = design.netlistStorage();
  const auto net = physical.createSpecialNet({.name = "connected", .use = DesignSignalUse::kPower});
  const auto u = physical.createInstance({.name = "U", .master = cell});
  physical.connect(physical.findInstanceTerm(u, pin), net);
  static_cast<void>(physical.createSpecialNet({.name = R"(split\[1\])", .use = DesignSignalUse::kPower}));
  const auto control = physical.createSpecialNet({.name = "control", .use = DesignSignalUse::kSignal});
  physical.addSpecialNetWildcard(control, "NO_MATCH");
  ilvs::NetlistData reference;
  reference.get_instance_name_set().insert("U");
  reference.get_terminal_connect_type_map()["U/VDD"] = ilvs::ConnectType::kPower;
  reference.get_pg_terminal_net_map()["U/VDD"] = "rail";
  reference.get_net_alias_map()["rail"] = {"connected", "split[1]"};
  reference.get_net_map().try_emplace("control");
  ilvs::Logger::initInst();
  ilvs::DataManager::initInst();
  struct Cleanup
  {
    ~Cleanup() { LVSI.abortLVS(); }
  } cleanup;
  adapters::bindLvsSource(LVSI, &context, &reference);
  LVSI.wrapDatabase();
  EXPECT_TRUE(LVSDM.getDatabase().get_def_data().get_net_map().contains("control"));
  ilvs::EntityChecker::initInst();
  LVSEC.check();
  const auto& summary = LVSDM.getDatabase().get_summary().ec_summary;
  ASSERT_EQ(summary.violation_list.size(), 1U);
  EXPECT_EQ(summary.violation_list.front().get_net_name(), "rail");
}

}  // namespace eccdb::test

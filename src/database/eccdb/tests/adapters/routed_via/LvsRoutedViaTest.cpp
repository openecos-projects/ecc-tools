// SPDX-License-Identifier: MulanPSL-2.0

#include "RoutedViaFixture.h"

#include <set>

#include "DataManager.hpp"
#include "LVSInterface.hpp"
#include "Logger.hpp"
#include "adapters/ilvs/LVSInterfaceEccdb.h"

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

}  // namespace eccdb::test

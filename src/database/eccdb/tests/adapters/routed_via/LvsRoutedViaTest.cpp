// SPDX-License-Identifier: MulanPSL-2.0

#include "RoutedViaFixture.h"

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

}  // namespace eccdb::test

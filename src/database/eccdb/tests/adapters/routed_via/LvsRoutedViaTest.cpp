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

}  // namespace eccdb::test

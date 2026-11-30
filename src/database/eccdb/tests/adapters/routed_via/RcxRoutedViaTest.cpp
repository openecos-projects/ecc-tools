// SPDX-License-Identifier: MulanPSL-2.0

#include "RoutedViaFixture.h"

#include "DataManager.hpp"
#include "RCXInterface.hpp"
#include "adapters/ircx/RCXInterfaceEccdb.h"

namespace eccdb::test {

TEST_F(RoutedViaFixture, RcxPreservesMulticutSignalVia)
{
  addRoute(false, 1, 1);
  ircx::DataManager::initInst();
  struct Cleanup
  {
    ~Cleanup() { RCXI.abortRCX(); }
  } cleanup;
  adapters::bindRcxSource(RCXI, &context);
  RCXI.wrapDatabase();
  auto& nets = RCXDM.getDatabase().get_layout_data().get_net_list();
  ASSERT_EQ(nets.size(), 1);
  auto& vias = nets.front().get_via_list();
  ASSERT_EQ(vias.size(), 1);
  const auto& cut = vias.front().get_cut_layer_shape().get_shape();
  EXPECT_EQ(boost::polygon::xl(cut), 95);
  EXPECT_EQ(boost::polygon::xh(cut), 105);
  EXPECT_EQ(boost::polygon::yl(cut), 180);
  EXPECT_EQ(boost::polygon::yh(cut), 220);
}

}  // namespace eccdb::test

// SPDX-License-Identifier: MulanPSL-2.0

#include "RoutedViaFixture.h"

#include "DataManager.hpp"
#include "EMIRInterface.hpp"
#include "Logger.hpp"
#include "adapters/iemir/EMIRInterfaceEccdb.h"

namespace eccdb::test {

TEST_F(RoutedViaFixture, EmirExpandsRotatedPowerViaArray)
{
  addRoute(true, 2, 3);
  iemir::Logger::initInst();
  iemir::DataManager::initInst();
  struct Cleanup
  {
    ~Cleanup() { EMIRI.abortEMIR(); }
  } cleanup;
  adapters::bindEmirSource(EMIRI, &context);
  EMIRI.wrapDatabase();
  auto& vias = EMIRDM.getDatabase().get_power_net_map().at("VDD").get_via_list();
  ASSERT_EQ(vias.size(), 6);
  for (size_t i = 0; i < vias.size(); ++i) {
    auto& via = vias[i];
    const auto x = 100 + 300 * static_cast<int>(i % 3);
    const auto y = 200 + 400 * static_cast<int>(i / 3);
    EXPECT_EQ(via.get_x(), x);
    EXPECT_EQ(via.get_y(), y);
    EXPECT_EQ(via.get_cut_num(), 2);
    EXPECT_EQ(via.get_cut_high_x() - via.get_cut_low_x(), 10);
    EXPECT_EQ(via.get_cut_high_y() - via.get_cut_low_y(), 40);
  }
}

}  // namespace eccdb::test

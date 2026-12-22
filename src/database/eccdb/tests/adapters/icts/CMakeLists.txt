# SPDX-License-Identifier: MulanPSL-2.0

add_executable(icts_eccdb_adapter_test CtsEccdbAdapterTest.cpp CtsEccdbPlacementTest.cpp CtsEccdbGeometryTest.cpp)
target_link_libraries(icts_eccdb_adapter_test PRIVATE
  icts_test_main
  eccdb_icts_adapter
  eccdb_core
  liberty
)

include(GoogleTest)
gtest_discover_tests(icts_eccdb_adapter_test)

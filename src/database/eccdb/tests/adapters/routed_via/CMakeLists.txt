# SPDX-License-Identifier: MulanPSL-2.0

find_package(GTest REQUIRED)

add_executable(eccdb_emir_routed_via_test EmirRoutedViaTest.cpp)
target_link_libraries(eccdb_emir_routed_via_test PRIVATE eccdb_iemir_adapter eccdb_core iemir_source GTest::gtest_main)

add_executable(eccdb_lvs_routed_via_test LvsRoutedViaTest.cpp)
target_link_libraries(eccdb_lvs_routed_via_test PRIVATE eccdb_ilvs_adapter eccdb_core ilvs_source ilvs_interface GTest::gtest_main)

add_executable(eccdb_rcx_routed_via_test RcxRoutedViaTest.cpp)
target_link_libraries(eccdb_rcx_routed_via_test PRIVATE eccdb_ircx_adapter eccdb_core ircx_source GTest::gtest_main)

include(GoogleTest)
foreach(target IN ITEMS eccdb_emir_routed_via_test eccdb_lvs_routed_via_test eccdb_rcx_routed_via_test)
  gtest_discover_tests(${target})
endforeach()

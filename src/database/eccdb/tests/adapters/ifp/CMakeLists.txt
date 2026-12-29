# SPDX-License-Identifier: MulanPSL-2.0
# Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences; Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

find_package(GTest REQUIRED)
include(GoogleTest)

add_executable(ifp_native_adapter_test
  IfpNativeAdapterTest.cpp
)

target_compile_features(ifp_native_adapter_test PUBLIC cxx_std_20)
target_compile_definitions(ifp_native_adapter_test PRIVATE
    IFP_TEST_IO_DEFINITION="${CMAKE_CURRENT_SOURCE_DIR}/io_cells.json"
    IFP_TEST_CONFIG="${CMAKE_SOURCE_DIR}/test/fixtures/gcd/v2/config/floorplan_ecc.json")


target_link_libraries(ifp_native_adapter_test
  PRIVATE
    ifp_interface
    ifp_pdn_generator
    ifp_die_builder
    eccdb_ifp_adapter
    ifp_source
    eccdb_core
    eccdb_database_owner
    eccdb_def_export
    GTest::gtest_main
)

gtest_discover_tests(ifp_native_adapter_test
  PROPERTIES
    RUN_SERIAL TRUE
)

add_executable(test_ifp_pdn_generator
  pdn/Mesh.cpp
  pdn/Ring.cpp
  pdn/Repair.cpp
  pdn/Vias.cpp
  pdn/IOCore.cpp
  pdn/Technology.cpp
)
target_compile_features(test_ifp_pdn_generator PRIVATE cxx_std_20)
target_link_libraries(test_ifp_pdn_generator PRIVATE
  ifp_interface ifp_pdn_generator ifp_toolkit eccdb_ifp_adapter eccdb_core eccdb_database_owner
  eccdb_lef_import eccdb_def_import eccdb_def_export
)
file(MAKE_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/test_pdn_generator)
add_test(NAME test_ifp_pdn_generator
  COMMAND test_ifp_pdn_generator ${CMAKE_CURRENT_BINARY_DIR}/test_pdn_generator/pdn_generator
  WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/test_pdn_generator
)

add_executable(test_ifp_io_placer IOPlacerTest.cpp)
target_link_libraries(test_ifp_io_placer PRIVATE
  ifp_interface ifp_io_placer ifp_toolkit eccdb_ifp_adapter eccdb_core eccdb_database_owner
)
add_test(NAME test_ifp_io_placer COMMAND test_ifp_io_placer ${CMAKE_CURRENT_BINARY_DIR}/io_placer)

add_executable(test_ifp_config ConfigTest.cpp)
target_link_libraries(test_ifp_config PRIVATE
  ifp_interface ifp_toolkit eccdb_ifp_adapter eccdb_core eccdb_database_owner
  eccdb_lef_import eccdb_def_import eccdb_def_export
)
add_test(NAME test_ifp_config COMMAND test_ifp_config ${CMAKE_CURRENT_BINARY_DIR}/config)

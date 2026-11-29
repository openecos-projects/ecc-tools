# SPDX-License-Identifier: MulanPSL-2.0
find_package(GTest REQUIRED)
include(GoogleTest)
add_executable(PlaceSessionTest PlaceSessionTest.cpp)
set_target_properties(PlaceSessionTest PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
target_link_libraries(PlaceSessionTest PRIVATE eccdb_place_adapter eccdb_lef_import eccdb_def_import GTest::gtest_main)
gtest_discover_tests(PlaceSessionTest PROPERTIES RUN_SERIAL TRUE)

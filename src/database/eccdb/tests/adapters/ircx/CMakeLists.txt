# SPDX-License-Identifier: MulanPSL-2.0
find_package(GTest REQUIRED)
find_package(ZLIB REQUIRED)
include(GoogleTest)

add_executable(ircx_adapter_differential_test IrcxAdapterDifferentialTest.cpp)
target_compile_features(ircx_adapter_differential_test PRIVATE cxx_std_20)
target_compile_definitions(ircx_adapter_differential_test PRIVATE
  RCX_FIXTURES="${CMAKE_SOURCE_DIR}/test/fixtures/rcx")
target_link_libraries(ircx_adapter_differential_test PRIVATE
  eccdb_ircx_adapter eccdb_scripting eccdb_database_owner ircx_source idm ZLIB::ZLIB GTest::gtest_main)
gtest_discover_tests(ircx_adapter_differential_test PROPERTIES RUN_SERIAL TRUE)

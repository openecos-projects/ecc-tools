# SPDX-License-Identifier: MulanPSL-2.0
# Copyright (c) 2026 Beijing Institute of Open Source Chip

find_package(GTest REQUIRED)
include(GoogleTest)

add_executable(ipw_native_adapter_test PwPeakAdapterTest.cpp)
target_compile_features(ipw_native_adapter_test PRIVATE cxx_std_20)
target_link_libraries(ipw_native_adapter_test PRIVATE eccdb_scripting GTest::gtest_main)
gtest_discover_tests(ipw_native_adapter_test PROPERTIES RUN_SERIAL TRUE)

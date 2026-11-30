# SPDX-License-Identifier: MulanPSL-2.0
# Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences; Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

find_package(GTest REQUIRED)
include(GoogleTest)

add_executable(imj_native_adapter_test
  IzhNativeAdapterTest.cpp
)

target_compile_features(imj_native_adapter_test PUBLIC cxx_std_20)
target_compile_definitions(imj_native_adapter_test PRIVATE
    IMJ_DESIGN_TOOLS_FIXTURES="${CMAKE_SOURCE_DIR}/src/operation/iMJ/test/test_design_tools/data"
    IMJ_FLATTEN_FIXTURES="${CMAKE_SOURCE_DIR}/src/operation/iMJ/test/test_def_flattener/data"
    IMJ_NATIVE_FIXTURES="${CMAKE_CURRENT_SOURCE_DIR}/data")


target_link_libraries(imj_native_adapter_test
  PRIVATE
    imj_interface
    eccdb_imj_adapter
    eccdb_scripting
    imj_source
    idrc_interface
    eccdb_core
    GTest::gtest_main
)

gtest_discover_tests(imj_native_adapter_test
  PROPERTIES
    RUN_SERIAL TRUE
)

# Exercise the common graph-level antenna kernel.
add_executable(imj_antenna_kernel_test
  ${CMAKE_SOURCE_DIR}/test/native/imj_antenna_kernel_test.cpp
)
target_link_libraries(imj_antenna_kernel_test PRIVATE imj_antenna_checker imj_data_manager)
target_include_directories(imj_antenna_kernel_test PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}
  ${CMAKE_SOURCE_DIR}/src/operation/iMJ/source/module/antenna_checker/ac_data_manager)
set_target_properties(imj_antenna_kernel_test PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)

# Test the native fill planner without changing the upstream iMJ test source.
add_executable(imj_metal_kernel_test
  ${CMAKE_SOURCE_DIR}/test/native/imj_metal_kernel_test.cpp
)
target_link_libraries(imj_metal_kernel_test PRIVATE imj_metal_inserter)
target_include_directories(imj_metal_kernel_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
set_target_properties(imj_metal_kernel_test PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)

add_test(NAME ImjAntennaKernel COMMAND imj_antenna_kernel_test)
add_test(NAME ImjMetalKernel COMMAND imj_metal_kernel_test)

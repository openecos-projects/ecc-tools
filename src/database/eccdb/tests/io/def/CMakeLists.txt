# SPDX-License-Identifier: MulanPSL-2.0
# Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences; Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

find_package(GTest REQUIRED)
include(GoogleTest)

add_executable(eccdb_def_design_roundtrip_test
  DefDesignRoundTripTest.cpp
)
eccdb_storage_target(eccdb_def_design_roundtrip_test)
target_link_libraries(eccdb_def_design_roundtrip_test
  PRIVATE
    eccdb_def_import
    eccdb_def_export
    def
    GTest::gtest_main
)

gtest_discover_tests(eccdb_def_design_roundtrip_test)

add_executable(eccdb_def_import_callback_test
  DefImportCallbackTest.cpp
  $<TARGET_OBJECTS:eccdb_def_import_objects>
)
eccdb_storage_target(eccdb_def_import_callback_test)
target_link_libraries(eccdb_def_import_callback_test PRIVATE eccdb_def_import def ZLIB::ZLIB GTest::gtest_main)
gtest_discover_tests(eccdb_def_import_callback_test)

add_executable(eccdb_def_gzip_roundtrip_test DefGzipRoundTripTest.cpp)
eccdb_storage_target(eccdb_def_gzip_roundtrip_test)
target_link_libraries(eccdb_def_gzip_roundtrip_test
  PRIVATE
    eccdb_def_import
    eccdb_def_export
    GTest::gtest_main
    ZLIB::ZLIB
)
gtest_discover_tests(eccdb_def_gzip_roundtrip_test)

if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  add_executable(eccdb_def_gzip_output_failure_test
    DefGzipOutputFailureTest.cpp
    $<TARGET_OBJECTS:eccdb_def_export_objects>
  )
  eccdb_storage_target(eccdb_def_gzip_output_failure_test)
  target_link_libraries(eccdb_def_gzip_output_failure_test PRIVATE eccdb_def_export GTest::gtest_main ZLIB::ZLIB)
  foreach(call IN ITEMS fcntl fstat fchown fchmod fgetxattr fsetxattr flistxattr fremovexattr gzdopen)
    target_link_options(eccdb_def_gzip_output_failure_test PRIVATE "LINKER:--wrap=${call}")
  endforeach()
  gtest_discover_tests(eccdb_def_gzip_output_failure_test)
endif()

if(TARGET eccdb_lef_import)
  add_executable(eccdb_def58_extensions_test Def58ExtensionsTest.cpp)
  target_link_libraries(eccdb_def58_extensions_test PRIVATE eccdb_database_owner eccdb_def_export GTest::gtest_main)
  find_program(WP06B2_OPENROAD NAMES openroad)
  if(WP06B2_OPENROAD)
    target_compile_definitions(eccdb_def58_extensions_test PRIVATE WP06B2_OPENROAD="${WP06B2_OPENROAD}")
  endif()
  find_program(WP06B2_SIZER NAMES Sizer HINTS "$ENV{HOME}/.local/bin")
  if(WP06B2_SIZER)
    target_compile_definitions(eccdb_def58_extensions_test PRIVATE WP06B2_SIZER="${WP06B2_SIZER}")
  endif()
  gtest_discover_tests(eccdb_def58_extensions_test PROPERTIES TIMEOUT 30)
endif()

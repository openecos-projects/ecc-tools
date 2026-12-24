# SPDX-License-Identifier: MulanPSL-2.0
# Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences; Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

find_package(GTest REQUIRED)

add_executable(eccdb_library_value_archive_test LibraryValueArchiveTest.cpp)
eccdb_storage_target(eccdb_library_value_archive_test)
target_link_libraries(eccdb_library_value_archive_test PRIVATE eccdb_binary_export eccdb_binary_import eccdb_binary_v3 GTest::gtest_main)

add_executable(eccdb_binary_database_archive_test
  BinaryDatabaseArchiveTest.cpp
)
eccdb_storage_target(eccdb_binary_database_archive_test)
target_include_directories(eccdb_binary_database_archive_test PRIVATE
  "${CMAKE_CURRENT_LIST_DIR}/../../differential"
)
target_compile_definitions(eccdb_binary_database_archive_test
  PRIVATE
    ECC_TOOLS_SOURCE_DIR="${ECCDB_TEST_DATA_ROOT}"
)
target_link_libraries(eccdb_binary_database_archive_test
  PRIVATE
    eccdb_binary_export
    eccdb_binary_import
    eccdb_lef_export
    eccdb_lef_import
    eccdb_test_fixtures
    GTest::gtest_main
)

include(GoogleTest)
gtest_discover_tests(eccdb_library_value_archive_test)
gtest_discover_tests(eccdb_binary_database_archive_test)

if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  add_executable(eccdb_binary_writer_failure_test BinaryWriterFailureTest.cpp)
  eccdb_storage_target(eccdb_binary_writer_failure_test)
  target_include_directories(eccdb_binary_writer_failure_test PRIVATE ../def)
  target_link_libraries(eccdb_binary_writer_failure_test PRIVATE
    eccdb_binary_v3_objects eccdb_binary_v3 ZLIB::ZLIB GTest::gtest_main)
  foreach(call IN ITEMS compress2 XXH3_createState XXH3_128bits_reset XXH3_128bits_update)
    target_link_options(eccdb_binary_writer_failure_test PRIVATE "LINKER:--wrap=${call}")
  endforeach()
  gtest_discover_tests(eccdb_binary_writer_failure_test PROPERTIES TIMEOUT 30)
endif()

add_executable(eccdb_antenna_binary_archive_test
  AntennaBinaryArchiveTest.cpp
)
eccdb_storage_target(eccdb_antenna_binary_archive_test)
target_link_libraries(eccdb_antenna_binary_archive_test
  PRIVATE
    eccdb_binary_export
    eccdb_binary_import
    eccdb_service
    GTest::gtest_main
)
gtest_discover_tests(eccdb_antenna_binary_archive_test)

add_executable(eccdb_antenna_owner_model_test
  AntennaOwnerModelTest.cpp
)
eccdb_storage_target(eccdb_antenna_owner_model_test)
target_link_libraries(eccdb_antenna_owner_model_test
  PRIVATE
    eccdb_service
    GTest::gtest_main
)
gtest_discover_tests(eccdb_antenna_owner_model_test)

if(TARGET eccdb_def_import AND TARGET eccdb_def_export)
  add_executable(eccdb_design_binary_database_archive_test
    DesignBinaryDatabaseArchiveTest.cpp
  )
  eccdb_storage_target(eccdb_design_binary_database_archive_test)
  target_include_directories(eccdb_design_binary_database_archive_test PRIVATE
    "${CMAKE_CURRENT_LIST_DIR}/../../differential"
  )
  target_link_libraries(eccdb_design_binary_database_archive_test
    PRIVATE
      eccdb_binary_export
      eccdb_binary_import
      eccdb_binary_v3
      eccdb_def_export
      eccdb_def_import
      eccdb_lef_import
      eccdb_test_fixtures
      GTest::gtest_main
  )
  gtest_discover_tests(eccdb_design_binary_database_archive_test)
endif()

if(TARGET eccdb_def_import AND TARGET eccdb_def_export)
  add_executable(eccdb_binary_v3_archive_test BinaryV3ArchiveTest.cpp)
  eccdb_storage_target(eccdb_binary_v3_archive_test)
  target_include_directories(eccdb_binary_v3_archive_test PRIVATE ../def ../../differential)
  target_link_libraries(eccdb_binary_v3_archive_test PRIVATE eccdb_test_fixtures eccdb_binary_v3 eccdb_hierarchy
    eccdb_lef_import eccdb_lef_export eccdb_def_import eccdb_def_export GTest::gtest_main)
  gtest_discover_tests(eccdb_binary_v3_archive_test DISCOVERY_MODE PRE_TEST)
endif()

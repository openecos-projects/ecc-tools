# SPDX-License-Identifier: MulanPSL-2.0
# Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences; Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

find_package(GTest REQUIRED)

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
    GTest::gtest_main
)

include(GoogleTest)
gtest_discover_tests(eccdb_binary_database_archive_test)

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

if(TARGET eccdb_idb_import)
  add_executable(eccdb_idb_antenna_import_test
    IdbAntennaImportTest.cpp
  )
  eccdb_storage_target(eccdb_idb_antenna_import_test)
  target_link_libraries(eccdb_idb_antenna_import_test
    PRIVATE
      eccdb_idb_import
      eccdb_service
      idb
      GTest::gtest_main
  )
  gtest_discover_tests(eccdb_idb_antenna_import_test)
endif()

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
      eccdb_def_export
      eccdb_def_import
      eccdb_lef_import
      GTest::gtest_main
  )
  gtest_discover_tests(eccdb_design_binary_database_archive_test)
endif()

if(TARGET eccdb_def_import AND TARGET eccdb_def_export)
  add_executable(eccdb_binary_v3_archive_test BinaryV3ArchiveTest.cpp)
  eccdb_storage_target(eccdb_binary_v3_archive_test)
  target_include_directories(eccdb_binary_v3_archive_test PRIVATE ../def ../../../benchmarks)
  target_link_libraries(eccdb_binary_v3_archive_test PRIVATE eccdb_binary_v3 eccdb_hierarchy
    eccdb_lef_import eccdb_lef_export eccdb_def_import eccdb_def_export ZLIB::ZLIB GTest::gtest_main)
  gtest_discover_tests(eccdb_binary_v3_archive_test DISCOVERY_MODE PRE_TEST)
endif()

# SPDX-License-Identifier: MulanPSL-2.0
# Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences; Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

# Focused tests for the native unified Geometry proxy and persistence.
# The broader design, DEF and binary suites are separate targets.
set(ECCDB_VIEWER_CPP_DIR "${ECCDB_ECC_TOOLS_ROOT}/../ecos-studio/ecos/chip-viewer/crates/chip-view-backend/cpp")
find_package(GTest REQUIRED)
include(GoogleTest)

add_executable(eccdb_unified_geometry_test
  UnifiedGeometryTest.cpp
  OwnerGeometryEditTest.cpp
  DesignModelServiceTest.cpp
  "${ECCDB_ECC_TOOLS_ROOT}/src/interface/python/py_eccdb/DesignModelAdapter.cpp"
)
target_compile_features(eccdb_unified_geometry_test PRIVATE cxx_std_20)
target_include_directories(eccdb_unified_geometry_test PRIVATE
  "${CMAKE_CURRENT_LIST_DIR}/../unit/design"
  "${ECCDB_ECC_TOOLS_ROOT}/src/interface/python/py_eccdb"
)
target_link_libraries(eccdb_unified_geometry_test
  PRIVATE
    eccdb_database_owner
    eccdb_core
    GTest::gtest_main
)

if(EXISTS "${ECCDB_VIEWER_CPP_DIR}/DesignGeometrySpatialIndex.cpp")
  target_sources(eccdb_unified_geometry_test PRIVATE GeometryQueryFilterTest.cpp)
  target_include_directories(eccdb_unified_geometry_test PRIVATE "${ECCDB_VIEWER_CPP_DIR}")
  target_sources(eccdb_unified_geometry_test PRIVATE "${ECCDB_VIEWER_CPP_DIR}/DesignGeometrySpatialIndex.cpp")
  target_compile_definitions(eccdb_unified_geometry_test PRIVATE ECCDB_TEST_VIEWER_SHAPE_INDEX)
endif()
gtest_discover_tests(eccdb_unified_geometry_test)

if(TARGET def AND TARGET lef AND TARGET eccdb_def_import AND TARGET eccdb_lef_import)
  add_executable(eccdb_geometry_persistence_test
    GeometryPersistenceTest.cpp
  )
  eccdb_storage_target(eccdb_geometry_persistence_test)
  target_link_libraries(eccdb_geometry_persistence_test
    PRIVATE
      eccdb_binary_export
      eccdb_binary_import
      eccdb_binary_v3
      eccdb_def_export
      eccdb_def_import
      eccdb_lef_import
      GTest::gtest_main
  )
  gtest_discover_tests(eccdb_geometry_persistence_test)
endif()

find_package(Threads REQUIRED)
add_executable(eccdb_spatial_query_test SpatialQueryTest.cpp)
eccdb_storage_target(eccdb_spatial_query_test)
target_include_directories(eccdb_spatial_query_test PRIVATE "${CMAKE_CURRENT_LIST_DIR}/../unit/design")
if(EXISTS "${ECCDB_VIEWER_CPP_DIR}/DesignGeometrySpatialIndex.cpp")
  target_include_directories(eccdb_spatial_query_test PRIVATE "${ECCDB_VIEWER_CPP_DIR}")
  target_sources(eccdb_spatial_query_test PRIVATE "${ECCDB_VIEWER_CPP_DIR}/DesignGeometrySpatialIndex.cpp")
  target_compile_definitions(eccdb_spatial_query_test PRIVATE ECCDB_TEST_VIEWER_SHAPE_INDEX)
endif()
target_link_libraries(eccdb_spatial_query_test PRIVATE eccdb_core GTest::gtest_main Threads::Threads)
gtest_discover_tests(eccdb_spatial_query_test DISCOVERY_MODE PRE_TEST)

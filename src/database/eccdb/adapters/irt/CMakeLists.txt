# SPDX-License-Identifier: MulanPSL-2.0

# EccDB supplies the routing data source for iRT.
add_library(eccdb_irt_adapter STATIC
  RTInterfaceEccdb.cpp
  RTInterfaceEccdbTech.cpp
  RTInterfaceEccdbObstacles.cpp
  RTInterfaceEccdbNets.cpp
  NativeEarlyRoute.cpp
  NativeFastEgr.cpp
  NativeExactEgr.cpp
  NativeRudyEval.cpp
)

target_compile_features(eccdb_irt_adapter PUBLIC cxx_std_20)

target_include_directories(
  eccdb_irt_adapter
  PUBLIC
    ${ECCDB_SOURCE_DIR}
    ${CMAKE_CURRENT_LIST_DIR}
)

target_link_libraries(
  eccdb_irt_adapter
  PUBLIC
    irt_interface
  PRIVATE
    irt_data_manager
    irt_early_router
    irt_source
    idrc_interface
    eccdb_idrc_adapter
    eccdb_polygon_decomposition
    eccdb_core
)

if(ECCDB_BUILD_TESTS)
  add_subdirectory(
    ${ECCDB_SOURCE_DIR}/tests/adapters/irt
    ${CMAKE_CURRENT_BINARY_DIR}/tests
  )
endif()

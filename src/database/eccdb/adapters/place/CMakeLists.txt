# SPDX-License-Identifier: MulanPSL-2.0
add_library(eccdb_place_adapter
    PlaceSession.cpp
    PhysicalColumnarBuilder.cpp
    RoutabilityColumnarBuilder.cpp
    TimingColumnarBuilder.cpp
    NativePlaceTiming.cpp
    HoldTimingColumns.cpp
    SparseTimingColumns.cpp
    BufferMaster.cpp
    BufferInsertPlan.cpp
    PlaceMutationEngine.cpp
)
target_compile_features(eccdb_place_adapter PUBLIC cxx_std_20)
target_link_libraries(eccdb_place_adapter PUBLIC eccdb_core
    PRIVATE eccdb_ista_adapter eccdb_irt_adapter eccdb_polygon_decomposition ista_data_manager liberty spef)
if(NOT TARGET Boost::polygon)
    add_library(Boost::polygon INTERFACE IMPORTED)
    target_link_libraries(Boost::polygon INTERFACE Boost::headers)
endif()
target_link_libraries(eccdb_place_adapter PRIVATE Boost::polygon)
if(ECCDB_BUILD_TESTS)
    add_subdirectory(${ECCDB_SOURCE_DIR}/tests/adapters/place ${CMAKE_CURRENT_BINARY_DIR}/tests)
endif()

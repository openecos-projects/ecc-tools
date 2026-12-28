set(PLACEDB_DIR ${CMAKE_CURRENT_SOURCE_DIR}/../../python/py_imp/idb_to_imp_db)

# Geometry and timing snapshots (PlaceDB, PlaceDBTiming) shared with PyPlaceDB.
add_library(ecc_placedb
    ${PLACEDB_DIR}/PlaceDB.cpp
    ${PLACEDB_DIR}/PlaceDBGeometry.cpp
    ${PLACEDB_DIR}/PlaceDBTiming.cpp
    ${PLACEDB_DIR}/PlaceDBRoutability.cpp
    ${PLACEDB_DIR}/PlaceDBMinTiming.cpp
    ${PLACEDB_DIR}/PlaceDBSparseTiming.cpp
    ${PLACEDB_DIR}/PlaceDBMutation.cpp
)
target_link_libraries(ecc_placedb PUBLIC idm ista_timing_data ecc_logger)
target_include_directories(ecc_placedb PUBLIC
    ${PLACEDB_DIR}
    ${HOME_PLATFORM}/data_manager
    ${HOME_DATABASE}/data/design)

# iSTA config map (JSON "STA" section / key-value dict), shared with ecc_py's init_sta.
add_library(ecc_sta_config StaConfigMap.cpp)
target_link_libraries(ecc_sta_config PUBLIC ecc_logger)
target_include_directories(ecc_sta_config
    PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}
    PRIVATE ${HOME_UTILITY}/json ${HOME_THIRDPARTY}/json)

# Design I/O, placement timing session and write-back without pybind11.
add_library(ecc_placeopt_native PlaceoptSession.cpp)
target_link_libraries(ecc_placeopt_native PUBLIC ecc_placedb ieco idm PRIVATE ista_interface icts_interface irt_interface ecc_sta_config)
target_include_directories(ecc_placeopt_native
    PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}
    PRIVATE ${HOME_UTILITY}/json ${HOME_THIRDPARTY}/json)

# Dumps the geometry snapshot of a design for comparison with PyPlaceDB.
add_executable(placedb_dump placedb_dump.cpp)
target_link_libraries(placedb_dump PRIVATE ecc_placeopt_native)

# Package config for ecc-placeopt: find_package(EccToolsPlaceopt) with
# EccToolsPlaceopt_DIR=<ECC-Tools build>/EccToolsPlaceopt. The link closure is
# taken from the resolved link of placedb_dump (same dependencies as
# ecc_placeopt_native + ieco), recorded by cmake/WritePlaceoptPackage.cmake.
add_custom_command(TARGET placedb_dump POST_BUILD
  COMMAND ${CMAKE_COMMAND}
          -DNINJA_FILE=${CMAKE_BINARY_DIR}/build.ninja
          -DBUILD_DIR=${CMAKE_BINARY_DIR}
          -DTEMPLATE=${PROJECT_SOURCE_DIR}/cmake/EccToolsPlaceoptConfig.cmake.in
          -DOUTPUT=${CMAKE_BINARY_DIR}/EccToolsPlaceopt/EccToolsPlaceoptConfig.cmake
          "-DINCLUDE_DIRS=${CMAKE_CURRENT_SOURCE_DIR}|${PLACEDB_DIR}|${HOME_PLATFORM}/data_manager|${HOME_DATABASE}/data/design|${HOME_OPERATION}/iECO/include|${HOME_OPERATION}/iRT/source/module/early_router"
          -P ${PROJECT_SOURCE_DIR}/cmake/WritePlaceoptPackage.cmake
  VERBATIM)

if(BUILD_TESTING AND UNIX)
    add_executable(test_placedb_sparse_timing test_placedb_sparse_timing.cpp)
    target_link_libraries(test_placedb_sparse_timing PRIVATE ecc_placedb)
    add_test(NAME placedb_sparse_timing COMMAND test_placedb_sparse_timing)
endif()

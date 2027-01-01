set(PLACEDB_DIR ${CMAKE_CURRENT_SOURCE_DIR}/../../python/py_imp/idb_to_imp_db)

# Geometry and timing snapshots (PlaceDB, PlaceDBTiming) shared with PyPlaceDB.
add_library(ecc_placedb
    ${PLACEDB_DIR}/BufferMaster.cpp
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
target_link_libraries(ecc_placeopt_native PUBLIC ecc_placedb ieco idm
    PRIVATE ista_interface icts_interface irt_interface ecc_sta_config geometry_builder)
target_include_directories(ecc_placeopt_native
    PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}
        ${HOME_OPERATION}/iRT/source/module/early_router
        ${HOME_OPERATION}/iRCX/source/module/preroute_rc/types
    PRIVATE ${HOME_UTILITY}/json ${HOME_THIRDPARTY}/json)

# Dumps the geometry snapshot of a design for comparison with PyPlaceDB.
add_executable(placedb_dump placedb_dump.cpp)
target_link_libraries(placedb_dump PRIVATE ecc_placeopt_native)

if(BUILD_TESTING)
  add_executable(test_placeopt_session_sdk test_placeopt_session_sdk.cpp)
  target_link_libraries(test_placeopt_session_sdk PRIVATE ecc_placeopt_native geometry_builder)
  target_compile_options(test_placeopt_session_sdk PRIVATE -UNDEBUG)
  add_test(NAME test_placeopt_session_sdk COMMAND test_placeopt_session_sdk)
endif()

# Package config for ecc-placeopt: find_package(EccToolsPlaceopt) with
# EccToolsPlaceopt_DIR=<ECC-Tools build>/EccToolsPlaceopt. The link closure is
# taken from the resolved link of placedb_dump (same dependencies as
# ecc_placeopt_native + ieco), recorded by cmake/WritePlaceoptPackage.cmake.
set_property(TARGET placedb_dump APPEND PROPERTY LINK_DEPENDS
    ${PROJECT_SOURCE_DIR}/cmake/WritePlaceoptPackage.cmake
    ${PROJECT_SOURCE_DIR}/cmake/EccToolsPlaceoptConfig.cmake.in)
if(IECO_HAS_OPENSTA)
  set(_placeopt_opensta_license "${IECO_OPENSTA_RESOLVED_SOURCE_DIR}/LICENSE")
  if(NOT EXISTS "${_placeopt_opensta_license}")
    message(FATAL_ERROR "Missing OpenSTA license: ${_placeopt_opensta_license}")
  endif()
else()
  set(_placeopt_opensta_license "")
endif()

add_custom_command(TARGET placedb_dump POST_BUILD
  COMMAND ${CMAKE_COMMAND}
          "-DECC_TOOLS_GIT_COMMIT=${ECC_TOOLS_GIT_COMMIT}"
          -DECC_TOOLS_PLACEOPT_API_VERSION=2
          -DIECO_HAS_OPENSTA=${IECO_HAS_OPENSTA}
          "-DOPENSTA_LICENSE_FILE=${_placeopt_opensta_license}"
          "-DTARGET_FILE=$<TARGET_FILE:placedb_dump>"
          -DNINJA_FILE=${CMAKE_BINARY_DIR}/build.ninja
          -DBUILD_DIR=${CMAKE_BINARY_DIR}
          -DTEMPLATE=${PROJECT_SOURCE_DIR}/cmake/EccToolsPlaceoptConfig.cmake.in
          -DOUTPUT=${CMAKE_BINARY_DIR}/EccToolsPlaceopt/EccToolsPlaceoptConfig.cmake
          "-DINCLUDE_DIRS=${CMAKE_CURRENT_SOURCE_DIR}|${PLACEDB_DIR}|${HOME_PLATFORM}/data_manager|${HOME_DATABASE}/data/design|${HOME_OPERATION}/iECO/include|${HOME_OPERATION}/iRT/source/module/early_router|${HOME_OPERATION}/iRCX/source/module/preroute_rc/types"
          -P ${PROJECT_SOURCE_DIR}/cmake/WritePlaceoptPackage.cmake
  VERBATIM)

if(BUILD_TESTING AND UNIX)
    add_executable(test_placedb_pin_direct test_placedb_pin_direct.cpp)
    target_link_libraries(test_placedb_pin_direct PRIVATE ecc_placeopt_native)
    add_test(NAME placedb_pin_direct COMMAND test_placedb_pin_direct)

    add_executable(test_placeopt_writeback_double test_placeopt_writeback_double.cpp)
    target_link_libraries(test_placeopt_writeback_double PRIVATE ecc_placeopt_native)
    add_test(NAME placeopt_writeback_double COMMAND test_placeopt_writeback_double)

    add_executable(test_placedb_sparse_timing test_placedb_sparse_timing.cpp)
    target_link_libraries(test_placedb_sparse_timing PRIVATE ecc_placedb)
    add_test(NAME placedb_sparse_timing COMMAND test_placedb_sparse_timing)

    add_executable(test_placedb_mutation test_placedb_mutation.cpp)
    target_link_libraries(test_placedb_mutation PRIVATE ecc_placedb)
    add_test(NAME placedb_mutation COMMAND test_placedb_mutation)
endif()

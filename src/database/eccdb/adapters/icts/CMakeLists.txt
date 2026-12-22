# SPDX-License-Identifier: MulanPSL-2.0

# iCTS keeps its algorithm and query interfaces in Operation. This target
# supplies the EccDB implementation of its backend-neutral CtsDesignSource.
add_library(eccdb_icts_adapter STATIC
  CtsEccdbAdapter.cpp
  CtsEccdbClockMaster.cpp
  CtsEccdbClockCell.cpp
  CtsEccdbConnections.cpp
  CtsEccdbGeometry.cpp
  CtsEccdbGeometryPlacement.cpp
  CtsEccdbGeometryRouting.cpp
  CtsEccdbDesign.cpp
  CtsEccdbTiming.cpp
  CtsEccdbWriteback.cpp
  CtsClockTraceEccdb.cpp
)

target_compile_features(eccdb_icts_adapter PUBLIC cxx_std_20)

target_include_directories(
  eccdb_icts_adapter
  PUBLIC
    ${ECCDB_SOURCE_DIR}
    ${CMAKE_CURRENT_LIST_DIR}
  PRIVATE
    ${HOME_DATABASE}/parsers/liberty
    ${HOME_DATABASE}/parsers
    ${HOME_THIRDPARTY}
    ${HOME_OPERATION}/iCTS/source/toolkit
    ${HOME_OPERATION}/iSTA/source
    ${ECCDB_SOURCE_DIR}/adapters/ista
)

target_link_libraries(
  eccdb_icts_adapter
  PUBLIC
    icts_interface
    icts_source_data_manager_adapter_fast_sta_liberty_model
    icts_source_data_manager_io
    icts_source_data_manager_adapter_sdc
  PRIVATE
    eccdb_polygon_decomposition
    eccdb_core
    ecc_replay_capture
    eccdb_ista_adapter
    ista_data_manager
    icts_source_data_manager_design
    icts_source_toolkit_logger
    liberty
    flute
)

if(ECCDB_BUILD_TESTS AND NOT ECCDB_STANDALONE)
  add_subdirectory(
    ${ECCDB_SOURCE_DIR}/tests/adapters/icts
    ${CMAKE_CURRENT_BINARY_DIR}/adapter_tests
  )
endif()

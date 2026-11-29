# SPDX-License-Identifier: MulanPSL-2.0
# Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences; Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

add_library(eccdb_viewer SHARED
  "${ECCDB_SOURCE_DIR}/viewer/DesignModelAdapter.cpp"
  "${ECCDB_SOURCE_DIR}/viewer/ViewerLibrary.cpp"
)
add_library(EccDB::viewer ALIAS eccdb_viewer)
set_target_properties(eccdb_viewer PROPERTIES
  EXPORT_NAME viewer
  OUTPUT_NAME eccdb_viewer
  VERSION "0.1.0"
  SOVERSION "0"
  POSITION_INDEPENDENT_CODE ON
)
target_compile_features(eccdb_viewer PUBLIC cxx_std_20)
target_include_directories(eccdb_viewer
  PUBLIC
    $<BUILD_INTERFACE:${ECCDB_SOURCE_DIR}>
    $<INSTALL_INTERFACE:include>
    $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}/eccdb>
  PRIVATE
    "${ECCDB_SOURCE_DIR}/storage"
    "${ECCDB_SOURCE_DIR}/io"
    "${ECCDB_SOURCE_DIR}/service"
    "${ECCDB_ECC_TOOLS_ROOT}/src/third_party/entt"
)
target_link_libraries(eccdb_viewer
  PRIVATE
    EccDB::database
  PUBLIC
    eccdb_core
)
if(UNIX AND NOT APPLE)
  set_target_properties(eccdb_viewer PROPERTIES INSTALL_RPATH "$ORIGIN")
endif()

# The full Python runtime loads the same adapter library as native clients.
# SDK installs already export this target from the EccDB root.
if(NOT ECCDB_INSTALL_SDK)
  install(TARGETS eccdb_viewer
    LIBRARY DESTINATION ecc_tools_bin/lib
    RUNTIME DESTINATION ecc_tools_bin/lib)
endif()

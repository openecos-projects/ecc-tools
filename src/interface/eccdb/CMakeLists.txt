# SPDX-License-Identifier: MulanPSL-2.0
# Copyright (c) 2026 Peng Cheng Laboratory

# Python bindings use these native Database commands and Operation adapters.
add_library(eccdb_scripting EccdbCommands.cpp ClockTreePackBuilder.cpp StepReports.cpp)
target_compile_features(eccdb_scripting PUBLIC cxx_std_20)
target_include_directories(eccdb_scripting
  PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${PROJECT_SOURCE_DIR}/src/database/eccdb
  PRIVATE
    ${PROJECT_SOURCE_DIR}/src
)
target_link_libraries(eccdb_scripting
  PUBLIC
    eccdb_database_owner
  PRIVATE
    ifp_interface
    icts_interface
    irt_interface
    idrc_interface
    eccdb_adapters
    ista_interface
    ipw_interface
    iemir_interface
    imj_interface
    ilvs_interface
    ilvs_source
    eccdb_verilog_import
    liberty
    spef
    vcd
)

# SPDX-License-Identifier: MulanPSL-2.0
# Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences; Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

function(eccdb_add_standalone_lef_def_dependencies)
  if(NOT TARGET lef OR NOT TARGET def)
    add_subdirectory(
      "${ECCDB_ECC_TOOLS_ROOT}/src/third_party/lefdef"
      "${CMAKE_BINARY_DIR}/standalone/lefdef"
      EXCLUDE_FROM_ALL
    )
  endif()

  # The direct importer currently has no logger calls, but its normal project
  # target links ecc_logger. Keep that target contract in standalone builds.
  if(NOT TARGET ecc_logger)
    add_library(ecc_logger
      "${ECCDB_ECC_TOOLS_ROOT}/src/utility/logger/Logger.cpp"
    )
    target_include_directories(ecc_logger
      PUBLIC
        "${ECCDB_ECC_TOOLS_ROOT}/src"
    )
  endif()
endfunction()

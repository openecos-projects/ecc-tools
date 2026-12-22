# SPDX-License-Identifier: MulanPSL-2.0
# Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences; Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

if(TARGET eccdb_lef_import AND TARGET eccdb_def_import)
  function(eccdb_benchmark target source)
    add_executable(${target} ${source})
    eccdb_storage_target(${target})
    target_link_libraries(${target} PRIVATE eccdb_lef_import eccdb_def_import ${ARGN})
  endfunction()

  eccdb_benchmark(eccdb_ispd18_import_benchmark IspdImportBenchmark.cpp)
  eccdb_benchmark(eccdb_db_only_benchmark DbOnlyEccdbBenchmark.cpp)

  if(TARGET eccdb_def_export AND TARGET eccdb_binary_export AND TARGET eccdb_binary_import)
    eccdb_benchmark(eccdb_binary_archive_benchmark BinaryArchiveBenchmark.cpp
      eccdb_binary_export eccdb_binary_import eccdb_def_export)
  endif()
endif()
